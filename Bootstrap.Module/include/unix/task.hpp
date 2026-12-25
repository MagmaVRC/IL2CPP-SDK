#pragma once
#ifndef UNIX_USE
#  error "<unix/task.hpp> is included by <unix/module.hpp>; include that instead"
#endif

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <coroutine>
#include <exception>
#include <mutex>
#include <new>
#include <source_location>
#include <stdexcept>
#include <stop_token>
#include <variant>

namespace UNIx {

namespace detail {

struct PromiseBase;

/// <summary>One running task tree. Everything here happens on the Unity main thread.</summary>
struct TaskRoot : std::enable_shared_from_this<TaskRoot> {
    std::coroutine_handle<>        frame;
    PromiseBase*                   promise = nullptr;
    std::shared_ptr<TaskRoot>      owner;            // the task that awaits this one inside a WhenAll or WhenAny
    std::function<void(TaskRoot&)> onDone;
    std::source_location           where;
    // Counts resumes that have not come back. A fault never comes back, so the frame is then never touched again.
    int  running = 0;
    bool done = false, stop = false, ownsFrame = true, started = false;

    void Start();
    void Stop() {
        stop = true;
        if (running == 0) Destroy();
    }
    void Destroy() {
        done = true;
        onDone = nullptr;
        const auto last = std::exchange(frame, {});
        if (last && ownsFrame) last.destroy();
    }
    void Settle();
};

/// <summary>Memory for a coroutine, which the game's garbage collector searches for objects.</summary>
void* AllocFrame(std::size_t size) noexcept;
void  FreeFrame(void* frame) noexcept;
/// <summary>The block that AllocFrame made last on this thread, when `inside` lies in it.</summary>
void* FrameOf(const void* inside) noexcept;
void  LogTaskError(const std::source_location& where, const std::exception_ptr& error) noexcept;

struct PromiseBase {
    std::coroutine_handle<> next;                    // the coroutine that awaits this one
    PromiseBase*            up = nullptr;
    TaskRoot*               root = nullptr;
    std::exception_ptr      error;
    void*                   frame = FrameOf(this);

    static void* operator new(std::size_t size) noexcept { return AllocFrame(size); }
    static void  operator delete(void* block, std::size_t) noexcept { FreeFrame(block); }

    void Touch() const { if (frame) g_d.task_touch(g_self, frame); }

    struct Final {
        [[nodiscard]] bool await_ready() const noexcept { return false; }
        template <class P> std::coroutine_handle<> await_suspend(std::coroutine_handle<P> self) const noexcept {
            PromiseBase& promise = self.promise();
            if (promise.next) {
                promise.up->Touch();
                return promise.next;
            }
            if (promise.root) promise.root->done = true;
            return std::noop_coroutine();
        }
        void await_resume() const noexcept {}
    };
    [[nodiscard]] std::suspend_always initial_suspend() const noexcept { return {}; }
    [[nodiscard]] Final final_suspend() const noexcept { return {}; }
    void unhandled_exception() noexcept { error = std::current_exception(); }
};

/// <summary>Continues a waiting coroutine. Its task may be gone when this returns.</summary>
inline void Resume(PromiseBase& promise, std::coroutine_handle<> at) {
    const std::shared_ptr<TaskRoot> root = promise.root->shared_from_this();
    for (TaskRoot* r = root.get(); r; r = r->owner.get()) ++r->running;
    promise.Touch();
    at.resume();
    for (TaskRoot* r = root.get(); r; r = r->owner.get()) --r->running;
    for (std::shared_ptr<TaskRoot> r = root; r; r = r->owner) r->Settle();
}

inline void TaskRoot::Start() {
    if (started || !frame) return;
    started = true;
    promise->root = this;
    Resume(*promise, frame);
}

inline void TaskRoot::Settle() {
    if (running != 0 || !frame) return;
    if (stop) { Destroy(); return; }
    if (!done) return;
    if (onDone) std::exchange(onDone, nullptr)(*this);
    else if (promise->error) LogTaskError(where, promise->error);
    if (ownsFrame) Destroy();
}

template <class T> struct Promise;

}   // namespace detail

/// <summary>A coroutine: `Task<int> F() { co_await Seconds(2); co_return 1; }`. It begins when it is awaited or given to
/// Run, and always runs on the Unity main thread. It ends early when its owner goes away: its locals are destroyed.</summary>
template <class T> class [[nodiscard("a task does nothing until it is awaited or given to Run")]] Task {
    static_assert(!std::is_reference_v<T>, "a task cannot return a reference");
public:
    using promise_type = detail::Promise<T>;
    using Result = T;

    Task() = default;
    explicit Task(std::coroutine_handle<promise_type> frame) noexcept : m_frame(frame) {}
    Task(Task&& other) noexcept : m_frame(std::exchange(other.m_frame, {})) {}
    Task& operator=(Task&& other) noexcept {
        if (this != &other) {
            if (m_frame) m_frame.destroy();
            m_frame = std::exchange(other.m_frame, {});
        }
        return *this;
    }
    ~Task() { if (m_frame) m_frame.destroy(); }

    [[nodiscard]] explicit operator bool() const noexcept { return static_cast<bool>(m_frame); }

    struct Awaiter {
        std::coroutine_handle<promise_type> child;
        [[nodiscard]] bool await_ready() const noexcept { return !child || child.done(); }
        template <class P> std::coroutine_handle<> await_suspend(std::coroutine_handle<P> parent) const {
            detail::PromiseBase& promise = child.promise();
            detail::PromiseBase& above = parent.promise();
            promise.next = parent;
            promise.up = &above;
            promise.root = above.root;
            above.Touch();
            promise.Touch();
            return child;
        }
        T await_resume() const {
            if (!child) throw std::bad_alloc();
            return child.promise().Take();
        }
    };
    [[nodiscard]] Awaiter operator co_await() const noexcept { return Awaiter{ m_frame }; }

    /// <summary>For the SDK: the coroutine, without and with its ownership.</summary>
    [[nodiscard]] std::coroutine_handle<promise_type> Frame() const noexcept { return m_frame; }
    [[nodiscard]] std::coroutine_handle<promise_type> Release() noexcept { return std::exchange(m_frame, {}); }

private:
    std::coroutine_handle<promise_type> m_frame;
};

namespace detail {

template <class T> struct Promise : PromiseBase {
    std::optional<T> value;
    static Task<T> get_return_object_on_allocation_failure() noexcept { return {}; }
    Task<T> get_return_object() noexcept { return Task<T>{ std::coroutine_handle<Promise>::from_promise(*this) }; }
    template <class U = T> void return_value(U&& result) { value.emplace(std::forward<U>(result)); }
    T Take() {
        if (error) std::rethrow_exception(error);
        return std::move(*value);
    }
};
template <> struct Promise<void> : PromiseBase {
    static Task<void> get_return_object_on_allocation_failure() noexcept { return {}; }
    Task<void> get_return_object() noexcept { return Task<void>{ std::coroutine_handle<Promise>::from_promise(*this) }; }
    void return_void() const noexcept {}
    void Take() const { if (error) std::rethrow_exception(error); }
};

}   // namespace detail

/// <summary>Names a task given to Run. Does not keep it alive.</summary>
class TaskHandle {
public:
    TaskHandle() = default;
    explicit TaskHandle(const std::shared_ptr<detail::TaskRoot>& root) noexcept : m_root(root) {}
    [[nodiscard]] bool IsRunning() const {
        const auto root = m_root.lock();
        return root && !root->done && !root->stop;
    }
    /// <summary>Ends the task where it waits. A task that stops itself ends at its next await.</summary>
    void Stop() const { if (const auto root = m_root.lock()) root->Stop(); }
private:
    std::weak_ptr<detail::TaskRoot> m_root;
};

/// <summary>Owns tasks. They end when it is destroyed, and when the module is unloaded.</summary>
class TaskScope {
public:
    TaskScope();
    ~TaskScope();
    TaskScope(const TaskScope&) = delete;
    TaskScope& operator=(const TaskScope&) = delete;

    /// <summary>Starts a task: at once on the Unity main thread, else in the next frame. An exception that leaves it is logged.</summary>
    template <class T> TaskHandle Run(Task<T> task, const std::source_location& where = std::source_location::current()) {
        UNIX_USE(task, wait);
        UNIX_USE(task, on_end);
        UNIX_USE(task, alloc);
        if (!task) return {};
        auto root = std::make_shared<detail::TaskRoot>();
        root->promise = &task.Frame().promise();
        root->where = where;
        root->frame = task.Release();
        return Add(root) ? TaskHandle{ root } : TaskHandle{};
    }
    void StopAll();
    /// <summary>For the SDK: lets go of every task without running anything.</summary>
    void Abandon() noexcept;

private:
    bool Add(const std::shared_ptr<detail::TaskRoot>& root);
    std::mutex                                     m_mutex;
    std::vector<std::shared_ptr<detail::TaskRoot>> m_tasks;
    std::size_t                                    m_prune = 16;
};

namespace detail {

/// <summary>Base of everything that waits for one callback.</summary>
struct Waiter {
    PromiseBase*            promise = nullptr;
    std::coroutine_handle<> at;

    Waiter() = default;
    Waiter(Waiter&& other) noexcept { if (other.promise) std::terminate(); }    // only before it is awaited
    Waiter& operator=(Waiter&&) = delete;

    template <class P> void Park(std::coroutine_handle<P> self) {
        promise = &self.promise();
        at = self;
        promise->Touch();
    }
    void Continue() { Resume(*promise, at); }
};

template <class Dummy = void> class TimeWait : Waiter {
public:
    TimeWait(unix_wait_kind kind, double amount) noexcept : m_kind(kind), m_amount(amount > 0 ? amount : 0) {}
    TimeWait(TimeWait&& other) noexcept = default;
    ~TimeWait() { if (m_token) g_d.task_unwait(g_self, m_token); }

    [[nodiscard]] bool await_ready() const noexcept { return false; }
    template <class P> void await_suspend(std::coroutine_handle<P> self) {
        UNIX_USE(task, wait);
        Park(self);
        m_token = g_d.task_wait(g_self, m_kind, m_amount, [](void* ud) {
            auto* wait = static_cast<TimeWait*>(ud);
            wait->m_token = 0;
            wait->Continue();
        }, this);
    }
    void await_resume() const noexcept {}
private:
    unix_wait_kind m_kind;
    double         m_amount;
    uint64_t       m_token = 0;
};

template <class Condition> class UntilWait : Waiter {
public:
    explicit UntilWait(Condition condition) : m_condition(std::move(condition)) {}
    UntilWait(UntilWait&& other) noexcept = default;
    ~UntilWait() { if (m_token) g_d.task_unwait(g_self, m_token); }

    [[nodiscard]] bool await_ready() { return static_cast<bool>(m_condition()); }
    template <class P> void await_suspend(std::coroutine_handle<P> self) {
        UNIX_USE(task, wait);
        Park(self);
        Ask();
    }
    void await_resume() const { if (m_error) std::rethrow_exception(m_error); }
private:
    void Ask() {
        m_token = g_d.task_wait(g_self, unix_wait_update, 0, [](void* ud) {
            auto* wait = static_cast<UntilWait*>(ud);
            wait->m_token = 0;
            bool met = true;
            try { met = static_cast<bool>(wait->m_condition()); } catch (...) { wait->m_error = std::current_exception(); }
            if (met) wait->Continue(); else wait->Ask();
        }, this);
    }
    Condition          m_condition;
    std::exception_ptr m_error;
    uint64_t           m_token = 0;
};

struct Unit {};
template <class T> using Stored = std::conditional_t<std::is_void_v<T>, Unit, T>;

/// <summary>One function on a worker thread, seen from both sides.</summary>
struct JobState {
    std::atomic<bool>       stop{ false }, begun{ false }, done{ false };
    std::atomic<float>      progress{ 0 };
    std::source_location    where;
    std::mutex              mutex;
    std::condition_variable changed;
    std::stop_source        source;

    void Stop() {
        { std::lock_guard<std::mutex> lock(mutex); stop = true; }
        changed.notify_all();
        source.request_stop();
    }
    void Finish() {
        { std::lock_guard<std::mutex> lock(mutex); done = true; }
        changed.notify_all();
    }
    /// <returns>True when it is over. A stopped job that has not begun never will.</returns>
    template <class Time> bool WaitDone(const Time& until) {
        std::unique_lock<std::mutex> lock(mutex);
        return changed.wait_until(lock, until, [this] { return done || (stop && !begun); });
    }
};
/// <summary>Remembers a job for the unload, which stops it and waits for it.</summary>
/// <returns>False when the module is being unloaded.</returns>
bool AddJob(const std::shared_ptr<JobState>& job);

}   // namespace detail

/// <summary>What a function on a worker thread sees of its own job, when it takes one: `[](const JobControl& job) { ... }`.</summary>
class JobControl {
public:
    explicit JobControl(std::shared_ptr<detail::JobState> job) noexcept : m_job(std::move(job)) {}
    /// <summary>True once nobody wants the result any more, or the module is being unloaded. Ask in every long loop.</summary>
    [[nodiscard]] bool Stopped() const noexcept { return m_job->stop; }
    /// <summary>The same as a std::stop_token, for std::stop_callback and std::condition_variable_any.</summary>
    [[nodiscard]] std::stop_token Token() const noexcept { return m_job->source.get_token(); }
    /// <summary>Waits that many seconds, or until the job is stopped.</summary>
    /// <returns>False when it was stopped.</returns>
    bool Sleep(double seconds) const {
        std::unique_lock<std::mutex> lock(m_job->mutex);
        return !m_job->changed.wait_for(lock, std::chrono::duration<double>(seconds), [this] { return m_job->stop.load(); });
    }
    /// <summary>How far it is, from 0 to 1, for JobHandle::Progress.</summary>
    void Report(float progress) const noexcept { m_job->progress = progress; }
private:
    std::shared_ptr<detail::JobState> m_job;
};

namespace detail {

template <class F> decltype(auto) CallJob(F& fn, const JobControl& job) {
    if constexpr (std::is_invocable_v<F&, const JobControl&>) return fn(job); else return fn();
}
template <class F> using JobResult = decltype(CallJob(std::declval<F&>(), std::declval<const JobControl&>()));

template <class F> class WorkerWait : Waiter {
    using R = JobResult<F>;
    struct State {
        F                         fn;
        std::shared_ptr<JobState> job;
        std::optional<Stored<R>>  value;
        std::exception_ptr        error;
        WorkerWait*               wait = nullptr;     // null once nobody waits any more
    };
public:
    explicit WorkerWait(F fn) : m_state(new State{ std::move(fn), std::make_shared<JobState>(), {}, {}, nullptr }) {}
    WorkerWait(WorkerWait&& other) noexcept : Waiter(std::move(other)), m_state(std::exchange(other.m_state, nullptr)) {}
    ~WorkerWait() {
        if (!m_state) return;
        if (!m_state->wait) { delete m_state; return; }
        m_state->job->Stop();
        m_state->wait = nullptr;
    }

    [[nodiscard]] bool await_ready() const noexcept { return false; }
    template <class P> void await_suspend(std::coroutine_handle<P> self) {
        UNIX_USE(task, worker);
        Park(self);
        if (!AddJob(m_state->job)) return;    // the module is being unloaded: this task never continues
        m_state->wait = this;
        const Status sent = g_d.task_worker(g_self, 0, [](void* ud) {
            auto* state = static_cast<State*>(ud);
            const std::shared_ptr<JobState> job = state->job;
            job->begun = true;
            if (!job->stop) try {
                if constexpr (std::is_void_v<R>) { CallJob(state->fn, JobControl(job)); state->value.emplace(); }
                else state->value.emplace(CallJob(state->fn, JobControl(job)));
            } catch (...) { state->error = std::current_exception(); }
            job->Finish();
        }, [](void* ud) {
            const std::unique_ptr<State> state(static_cast<State*>(ud));
            state->job->Finish();                        // a crash skipped it
            if (WorkerWait* wait = std::exchange(state->wait, nullptr)) {
                wait->m_result = state.get();
                wait->m_state = nullptr;
                wait->Continue();
            }
        }, m_state);
        if (sent != unix_ok) { m_state->wait = nullptr; m_state->job->Finish(); }
    }
    R await_resume() {
        if (m_result->error) std::rethrow_exception(m_result->error);
        if (!m_result->value) throw std::runtime_error("the function given to OnWorker crashed");
        if constexpr (!std::is_void_v<R>) return std::move(*m_result->value);
    }
private:
    State* m_state = nullptr;
    State* m_result = nullptr;
};

template <class Ev> class EventWait : Waiter {
public:
    using Callback = std::function<void(const Ev&)>;
    EventWait(std::function<Subscription(Callback)> subscribe, std::function<bool(const Ev&)> wanted)
        : m_subscribe(std::move(subscribe)), m_wanted(std::move(wanted)) {}
    EventWait(EventWait&& other) noexcept
        : Waiter(std::move(other)), m_subscribe(std::move(other.m_subscribe)), m_wanted(std::move(other.m_wanted)) {}

    [[nodiscard]] bool await_ready() const noexcept { return false; }
    template <class P> bool await_suspend(std::coroutine_handle<P> self) {
        Park(self);
        m_entering = true;
        m_subscription = m_subscribe([this](const Ev& ev) {
            if (m_value || (m_wanted && !m_wanted(ev))) return;
            m_value.emplace(ev);
            if (!m_entering) Continue();
        });
        m_entering = false;
        return !m_value;
    }
    Ev await_resume() {
        m_subscription.Release();
        return std::move(*m_value);
    }
private:
    std::function<Subscription(Callback)> m_subscribe;
    std::function<bool(const Ev&)>        m_wanted;
    std::optional<Ev>                     m_value;
    Subscription                          m_subscription;
    bool                                  m_entering = false;
};

template <class T> struct IsTask : std::false_type {};
template <class T> struct IsTask<Task<T>> : std::true_type {};

template <class A> auto AsTask(A awaitable) {
    if constexpr (IsTask<A>::value) return awaitable;
    else return [](A inner) -> Task<decltype(inner.await_resume())> { co_return co_await inner; }(std::move(awaitable));
}
template <class A> using TaskOf = decltype(AsTask(std::declval<A>()));

/// <summary>Runs several tasks at once inside the task that awaits it.</summary>
template <bool Any, class... T> class Group : Waiter {
public:
    explicit Group(Task<T>... tasks) : m_tasks(std::move(tasks)...) {}
    Group(Group&& other) noexcept : Waiter(std::move(other)), m_tasks(std::move(other.m_tasks)) {}
    ~Group() {
        for (const auto& root : m_roots) if (root) { root->onDone = nullptr; root->done = true; root->frame = {}; }
    }

    [[nodiscard]] bool await_ready() const noexcept { return sizeof...(T) == 0; }
    template <class P> bool await_suspend(std::coroutine_handle<P> self) {
        Park(self);
        const std::shared_ptr<TaskRoot> owner = self.promise().root->shared_from_this();
        m_left = sizeof...(T);
        m_entering = true;
        [&]<std::size_t... I>(std::index_sequence<I...>) { (StartOne<I>(owner), ...); }(std::index_sequence_for<T...>{});
        m_entering = false;
        return !Finished();
    }
    std::size_t await_resume() const noexcept { return m_first; }
    template <std::size_t I> decltype(auto) Take() {
        const auto& task = std::get<I>(m_tasks);
        if (!task) throw std::bad_alloc();
        return task.Frame().promise().Take();
    }
private:
    static constexpr std::size_t kNone = ~std::size_t{ 0 };
    [[nodiscard]] bool Finished() const noexcept { return Any ? m_first != kNone : m_left == 0; }
    void One(std::size_t index) {
        const bool before = Finished();
        --m_left;
        if (m_first == kNone) m_first = index;
        if (!before && Finished() && !m_entering) Continue();
    }
    template <std::size_t I> void StartOne(const std::shared_ptr<TaskRoot>& owner) {
        if (Any && m_first != kNone) return;
        const auto& task = std::get<I>(m_tasks);
        if (!task) { One(I); return; }
        auto root = std::make_shared<TaskRoot>();
        root->frame = task.Frame();
        root->promise = &task.Frame().promise();
        root->ownsFrame = false;
        root->owner = owner;
        root->onDone = [this](TaskRoot&) { One(I); };
        m_roots[I] = root;
        root->Start();
    }
    std::tuple<Task<T>...>                              m_tasks;
    std::array<std::shared_ptr<TaskRoot>, sizeof...(T)> m_roots;
    std::size_t                                         m_left = 0, m_first = kNone;
    bool                                                m_entering = false;
};

template <std::size_t I, class G> auto TakeStored(G& group) {
    using R = decltype(group.template Take<I>());
    if constexpr (std::is_void_v<R>) { group.template Take<I>(); return std::monostate{}; }
    else return R(group.template Take<I>());
}

template <class... T> Task<std::tuple<std::conditional_t<std::is_void_v<T>, std::monostate, T>...>> All(Task<T>... tasks) {
    Group<false, T...> group(std::move(tasks)...);
    co_await group;
    co_return [&]<std::size_t... I>(std::index_sequence<I...>) {
        return std::tuple<std::conditional_t<std::is_void_v<T>, std::monostate, T>...>{ TakeStored<I>(group)... };
    }(std::index_sequence_for<T...>{});
}

template <class... T> Task<std::size_t> Any(Task<T>... tasks) {
    Group<true, T...> group(std::move(tasks)...);
    const std::size_t first = co_await group;
    [&]<std::size_t... I>(std::index_sequence<I...>) { ((I == first ? void(TakeStored<I>(group)) : void()), ...); }(std::index_sequence_for<T...>{});
    co_return first;
}

/// <summary>Set by a callback that nobody can take back, so it outlives the task that waits for it.</summary>
struct Signal {
    bool    set = false;
    Waiter* waiter = nullptr;
};
class SignalWait : Waiter {
public:
    explicit SignalWait(std::shared_ptr<Signal> signal) : m_signal(std::move(signal)) {}
    ~SignalWait() { if (m_signal) m_signal->waiter = nullptr; }
    [[nodiscard]] bool await_ready() const noexcept { return m_signal->set; }
    template <class P> void await_suspend(std::coroutine_handle<P> self) {
        Park(self);
        m_signal->waiter = this;
    }
    void await_resume() const noexcept {}
    static void Set(const std::shared_ptr<Signal>& signal) {
        signal->set = true;
        if (Waiter* waiter = std::exchange(signal->waiter, nullptr)) waiter->Continue();
    }
private:
    std::shared_ptr<Signal> m_signal;
};

}   // namespace detail

/// <summary>Continues in the next Update.</summary>
template <class = void> [[nodiscard]] auto NextFrame() { return detail::TimeWait<>(unix_wait_update, 0); }
/// <summary>Continues in the next LateUpdate, which can be in this frame.</summary>
template <class = void> [[nodiscard]] auto NextLateUpdate() { return detail::TimeWait<>(unix_wait_late_update, 0); }
/// <summary>Continues after the next LateUpdate, when the game has placed everything for this frame.</summary>
template <class = void> [[nodiscard]] auto NextPostLateUpdate() { return detail::TimeWait<>(unix_wait_post_late_update, 0); }
/// <summary>Continues in the next FixedUpdate.</summary>
template <class = void> [[nodiscard]] auto NextFixedUpdate() { return detail::TimeWait<>(unix_wait_fixed_update, 0); }
/// <summary>Continues after that many frames.</summary>
template <class = void> [[nodiscard]] auto Frames(uint32_t count) { return detail::TimeWait<>(unix_wait_frames, count); }
/// <summary>Continues in the first Update after that many seconds of real time.</summary>
template <class = void> [[nodiscard]] auto Seconds(double seconds) { return detail::TimeWait<>(unix_wait_seconds, seconds); }
/// <summary>Asks once per frame, and continues when the answer is true.</summary>
template <class Condition> [[nodiscard]] auto Until(Condition condition) { return detail::UntilWait<Condition>(std::move(condition)); }

/// <summary>Runs a function on a worker thread and continues on the main thread with its result. The function must not use the
/// game or the SDK, and must bring its own copies of what it needs. When it takes a `const JobControl&amp;`, it learns that the task
/// has ended. An unload waits for it only briefly.</summary>
template <class F> [[nodiscard]] auto OnWorker(F fn) { return detail::WorkerWait<F>(std::move(fn)); }

/// <summary>Waits for one event: `co_await Next<PlayerLifecycleEvent>([](auto fn) { return PlayerManager().OnJoined(fn); })`.</summary>
/// <param name="subscribe">Registers the callback it is given and returns the Subscription.</param>
/// <param name="wanted">Optional. Events it refuses are skipped.</param>
template <class Ev, class F> [[nodiscard]] auto Next(F subscribe, std::function<bool(const Ev&)> wanted = {}) {
    return detail::EventWait<Ev>(std::move(subscribe), std::move(wanted));
}

/// <summary>Runs several tasks or waits at once and returns all results as a tuple, with std::monostate for void.</summary>
template <class... A> [[nodiscard]] auto WhenAll(A... awaitables) { return detail::All(detail::AsTask(std::move(awaitables))...); }
/// <summary>Returns the position of the first one that ends. The others are stopped.</summary>
template <class... A> [[nodiscard]] auto WhenAny(A... awaitables) { return detail::Any(detail::AsTask(std::move(awaitables))...); }

namespace detail {
template <class T> Task<std::conditional_t<std::is_void_v<T>, bool, std::optional<T>>> Timed(Task<T> task, double seconds) {
    Group<true, T, void> group(std::move(task), AsTask(TimeWait<>(unix_wait_seconds, seconds)));
    const bool inTime = (co_await group) == 0;
    if constexpr (std::is_void_v<T>) {
        if (inTime) group.template Take<0>();
        co_return inTime;
    } else {
        if (!inTime) co_return std::nullopt;
        co_return std::optional<T>(group.template Take<0>());
    }
}
}   // namespace detail

/// <summary>Stops a task or wait that takes too long.</summary>
/// <returns>The result, or nullopt after the time. Without a result: true when it ended in time.</returns>
template <class A> [[nodiscard]] auto WithTimeout(A awaitable, double seconds) { return detail::Timed(detail::AsTask(std::move(awaitable)), seconds); }

/// <summary>Calls a function again and again, that many seconds apart, for as long as its task lives: `Run(Every(2, [] { ... }))`.
/// The first call comes after the first wait. A function that returns bool ends it with false.</summary>
template <class F> Task<> Every(double seconds, F fn) {
    for (;;) {
        co_await Seconds(seconds);
        if constexpr (std::is_same_v<std::invoke_result_t<F&>, bool>) { if (!fn()) co_return; }
        else fn();
    }
}

template <class T> TaskHandle Module::Run(Task<T> task, const std::source_location& where) {
    if (!m_tasks) m_tasks = std::make_shared<TaskScope>();
    return m_tasks->Run(std::move(task), where);
}
template <class T> TaskHandle UIPage::Run(Task<T> task, const std::source_location& where) {
    if (!m_tasks) m_tasks = std::make_shared<TaskScope>();
    return m_tasks->Run(std::move(task), where);
}

template <class> Task<LeaveReason> Player::Left() const {
    const Player self = *this;
    if (!self || Host::Get().PlayerManager().StageOf(self) == PlayerStage::None) co_return LeaveReason::Unknown;
    const PlayerLifecycleEvent ev = co_await Next<PlayerLifecycleEvent>(
        [](std::function<void(const PlayerLifecycleEvent&)> fn) { return Host::Get().PlayerManager().OnLeft(std::move(fn)); },
        [self](const PlayerLifecycleEvent& e) { return e.player == self; });
    co_return ev.reason;
}

template <class> Task<> Menu::Ready() {
    auto signal = std::make_shared<detail::Signal>();
    Host::Get().Menu().OnReady([signal] { detail::SignalWait::Set(signal); });
    co_await detail::SignalWait(signal);
}
template <class> Task<> MainMenu::Ready() {
    auto signal = std::make_shared<detail::Signal>();
    Host::Get().MainMenu().OnReady([signal] { detail::SignalWait::Set(signal); });
    co_await detail::SignalWait(signal);
}

}   // namespace UNIx
