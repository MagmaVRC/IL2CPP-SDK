#pragma once
#ifndef UNIX_USE
#  error "<unix/job.hpp> is included by <unix/module.hpp>; include that instead"
#endif

namespace UNIx {

/// <summary>Names a job of a JobScope. Does not keep it alive. Any thread.</summary>
class JobHandle {
public:
    JobHandle() = default;
    explicit JobHandle(const std::shared_ptr<detail::JobState>& job) noexcept : m_job(job) {}
    [[nodiscard]] bool IsRunning() const {
        const auto job = m_job.lock();
        return job && !job->done;
    }
    /// <summary>What the job reported last, from 0 to 1. 1 when it is over.</summary>
    [[nodiscard]] float Progress() const {
        const auto job = m_job.lock();
        return job && !job->done ? job->progress.load() : 1.0f;
    }
    /// <summary>Asks the job to end. It ends when it looks at JobControl::Stopped.</summary>
    void Stop() const { if (const auto job = m_job.lock()) job->Stop(); }
    /// <summary>Waits until the job is over. Never call it from the job itself.</summary>
    /// <returns>True when it is over, false after that many seconds.</returns>
    bool Wait(double seconds) const {
        const auto job = m_job.lock();
        return !job || job->WaitDone(std::chrono::steady_clock::now() + std::chrono::duration_cast<std::chrono::steady_clock::duration>(std::chrono::duration<double>(seconds)));
    }
    /// <summary>True when this names a job, also one that is over.</summary>
    [[nodiscard]] explicit operator bool() const noexcept {
        const std::weak_ptr<detail::JobState> none;
        return m_job.owner_before(none) || none.owner_before(m_job);
    }
private:
    std::weak_ptr<detail::JobState> m_job;
};

namespace detail {
struct NoDone {};
void LogJobError(const std::source_location& where, const std::exception_ptr& error) noexcept;
}

/// <summary>Owns functions that run on worker threads, in place of std::thread(...).detach(). They are asked to stop when it is
/// destroyed and when the module is unloaded, which then waits for them for a moment. Any thread.</summary>
class JobScope {
public:
    JobScope() = default;
    ~JobScope() {
        StopAll();
        (void)Wait(2);
    }
    JobScope(const JobScope&) = delete;
    JobScope& operator=(const JobScope&) = delete;

    /// <summary>Runs a function on a pooled worker thread. An exception that leaves it is logged.</summary>
    /// <param name="fn">May take a `const JobControl&amp;` to learn that it should stop and to report progress.</param>
    /// <param name="done">Optional. Gets the result on the Unity main thread, unless the job was stopped or failed.</param>
    template <class F, class Done = detail::NoDone>
    JobHandle Start(F fn, Done done = {}, const std::source_location& where = std::source_location::current()) {
        return Launch(0, std::move(fn), std::move(done), where);
    }
    /// <summary>Start on a thread of its own, for file dialogs, COM apartments and work that waits for the user.</summary>
    template <class F, class Done = detail::NoDone>
    JobHandle StartThread(F fn, Done done = {}, const std::source_location& where = std::source_location::current()) {
        return Launch(unix_worker_own_thread, std::move(fn), std::move(done), where);
    }

    /// <summary>Asks every job to end and does not wait.</summary>
    void StopAll() {
        std::lock_guard<std::mutex> lock(m_mutex);
        for (const auto& job : m_jobs) job->Stop();
    }
    /// <returns>True when every job is over, false after that many seconds.</returns>
    bool Wait(double seconds) {
        std::vector<std::shared_ptr<detail::JobState>> jobs;
        { std::lock_guard<std::mutex> lock(m_mutex); jobs = m_jobs; }
        const auto until = std::chrono::steady_clock::now() + std::chrono::duration_cast<std::chrono::steady_clock::duration>(std::chrono::duration<double>(seconds));
        bool all = true;
        for (const auto& job : jobs) all &= job->WaitDone(until);
        return all;
    }

private:
    template <class F, class Done> JobHandle Launch(uint32_t flags, F fn, Done done, const std::source_location& where) {
        UNIX_USE(task, worker);
        UNIX_USE(task, on_end);
        using R = detail::JobResult<F>;
        struct Box {
            std::optional<F>                  fn;
            Done                              done;
            std::shared_ptr<detail::JobState> job;
            std::optional<detail::Stored<R>>  value;
        };
        const auto job = std::make_shared<detail::JobState>();
        job->where = where;
        if (!detail::AddJob(job)) return {};
        auto box = std::make_unique<Box>(Box{ std::move(fn), std::move(done), job, {} });
        const Status sent = detail::g_d.task_worker(detail::g_self, flags, [](void* ud) {
            Box& own = *static_cast<Box*>(ud);
            const std::shared_ptr<detail::JobState> state = own.job;
            state->begun = true;
            if (!state->stop) try {
                if constexpr (std::is_void_v<R>) { detail::CallJob(*own.fn, JobControl(state)); own.value.emplace(); }
                else own.value.emplace(detail::CallJob(*own.fn, JobControl(state)));
            } catch (...) { detail::LogJobError(state->where, std::current_exception()); }
            own.fn.reset();
            state->Finish();
        }, [](void* ud) {
            const std::unique_ptr<Box> own(static_cast<Box*>(ud));
            own->job->Finish();                          // a crash skipped it
            if constexpr (!std::same_as<Done, detail::NoDone>) {
                if (!own->value || own->job->stop) return;
                if constexpr (std::is_void_v<R>) own->done(); else own->done(std::move(*own->value));
            }
        }, box.get());
        if (sent != unix_ok) { job->Finish(); return {}; }
        (void)box.release();
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            std::erase_if(m_jobs, [](const auto& each) { return each->done.load(); });
            m_jobs.push_back(job);
        }
        return JobHandle{ job };
    }

    std::mutex                                     m_mutex;
    std::vector<std::shared_ptr<detail::JobState>> m_jobs;
};

/// <summary>A worker thread with its own queue: `JobQueue&lt;std::string&gt; Loads{ [](std::string&amp; url, const JobControl&amp; job) { ... } };`.
/// The thread starts with the first item and sleeps while nothing waits. An exception that leaves the function is logged and the
/// next item goes on. Any thread.</summary>
template <class T> class JobQueue {
public:
    /// <param name="work">Handles one item, off the main thread. May take a `const JobControl&amp;` as its second parameter.</param>
    /// <param name="limit">How many items may wait. The oldest is dropped for a new one. 0 is no limit.</param>
    /// <param name="threads">With more than one, `work` runs several times at once.</param>
    template <class F> explicit JobQueue(F work, std::size_t limit = 0, std::size_t threads = 1, const std::source_location& where = std::source_location::current())
        : m_state(std::make_shared<State>()), m_workers(threads ? threads : 1) {
        m_state->limit = limit;
        m_state->where = where;
        if constexpr (std::is_invocable_v<F&, T&, const JobControl&>) m_state->work = std::move(work);
        else m_state->work = [work = std::move(work)](T& item, const JobControl&) mutable { work(item); };
    }
    ~JobQueue() { Stop(); }
    JobQueue(const JobQueue&) = delete;
    JobQueue& operator=(const JobQueue&) = delete;

    /// <param name="priority">Higher ones go first, equal ones in the order they came.</param>
    void Add(T item, int priority = 0) { Put(std::move(item), nullptr, priority); }
    /// <summary>Adds an item in place of the waiting ones that it makes obsolete.</summary>
    /// <param name="same">`bool(const T&amp;)`: true for a waiting item that is not needed any more. It must not use the queue.</param>
    template <class Same> void Replace(T item, Same same, int priority = 0) {
        const std::function<bool(const T&)> obsolete(std::move(same));
        Put(std::move(item), &obsolete, priority);
    }
    /// <summary>Drops everything that waits. What is being worked on goes on.</summary>
    void Clear() {
        std::deque<Entry> dropped;
        std::lock_guard<std::mutex> lock(m_state->mutex);
        dropped.swap(m_state->waiting);
    }
    [[nodiscard]] std::size_t Waiting() const {
        std::lock_guard<std::mutex> lock(m_state->mutex);
        return m_state->waiting.size();
    }
    /// <summary>Drops everything that waits, stops the current item through its JobControl and waits up to 2 seconds for it. A
    /// later Add starts again. Never call it from the function of the queue.</summary>
    void Stop() {
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            for (JobHandle& worker : m_workers) worker = {};
        }
        m_jobs.StopAll();
        Clear();
        (void)m_jobs.Wait(2);
    }

private:
    struct Entry { T item; int priority; };
    struct State {
        std::mutex                  mutex;
        std::condition_variable_any wake;
        std::deque<Entry>           waiting;
        std::move_only_function<void(T&, const JobControl&)> work;
        std::source_location        where;
        std::size_t                 limit = 0;
    };

    void Put(T item, const std::function<bool(const T&)>* obsolete, int priority) {
        std::deque<Entry> dropped;          // destroyed outside the lock
        {
            std::lock_guard<std::mutex> lock(m_state->mutex);
            auto& waiting = m_state->waiting;
            if (obsolete)
                for (auto at = waiting.begin(); at != waiting.end();) {
                    if (!(*obsolete)(at->item)) { ++at; continue; }
                    dropped.push_back(std::move(*at));
                    at = waiting.erase(at);
                }
            waiting.push_back(Entry{ std::move(item), priority });
            while (m_state->limit && waiting.size() > m_state->limit) {
                dropped.push_back(std::move(waiting.front()));
                waiting.pop_front();
            }
        }
        {
            // A worker also ends when the function crashes.
            std::lock_guard<std::mutex> lock(m_mutex);
            for (JobHandle& worker : m_workers)
                if (!worker.IsRunning()) worker = m_jobs.StartThread([state = m_state](const JobControl& job) { Serve(*state, job); }, {}, m_state->where);
        }
        m_state->wake.notify_one();
    }
    static void Serve(State& state, const JobControl& job) {
        while (!job.Stopped()) {
            std::optional<T> item;
            {
                std::unique_lock<std::mutex> lock(state.mutex);
                state.wake.wait(lock, job.Token(), [&state] { return !state.waiting.empty(); });
                if (job.Stopped()) return;
                auto best = state.waiting.begin();
                for (auto at = best; at != state.waiting.end(); ++at) if (at->priority > best->priority) best = at;
                item.emplace(std::move(best->item));
                state.waiting.erase(best);
            }
            try { state.work(*item, job); }
            catch (...) { detail::LogJobError(state.where, std::current_exception()); }
        }
    }

    const std::shared_ptr<State> m_state;
    std::mutex                   m_mutex;
    std::vector<JobHandle>       m_workers;
    JobScope                     m_jobs;
};

}   // namespace UNIx
