#include <unix/module.hpp>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <deque>
#include <mutex>
#include <unordered_map>
#include <vector>

// A module's own statics can hold Subscriptions, so this state has to outlive all of them.
#pragma warning(disable : 4073)
#pragma init_seg(lib)

namespace UNIx::detail {
namespace {

struct RowId { uint64_t id; uint64_t name_id; };

constexpr RowId kRowIds[kSymCount] = {
#define UNIX_EXPORT(ns, n, r, a, ...) \
    { ::UNIx::abi::sym_id<r (UNIX_CC*) a>(#ns "." #n), ::UNIx::abi::fnv(#ns "." #n) },
#define UNIX_REMOVED(ns, n, r, a, ...)
#define UNIX_ALIAS(ns, n, r, a, ...)
#include <unix/unix_exports.inc>
};

std::mutex         g_nodeMutex;
std::deque<Node>   g_nodePool;
std::vector<Node*> g_nodeFree;
std::unordered_multimap<unix_handle, Node*> g_nodeOwners;

struct PageLive { uint32_t live = 0; bool settled = false; };
std::mutex g_pageMutex;
std::unordered_map<unix_handle, PageLive> g_pageLive;

std::mutex g_loadMutex;
struct LoadReg { const void* value; std::function<void()> writeback; };
std::vector<LoadReg> g_loads;

std::mutex   g_settingMutex;
std::vector<SettingBase*> g_settings;
bool         g_settingsLoad = false;

std::mutex   g_scopeMutex;
std::vector<TaskScope*> g_scopes;
std::vector<EndItem*>   g_endItems;
std::vector<std::shared_ptr<JobState>> g_jobs;
bool         g_endKnown = false, g_ended = false;

struct LastFrame { void* block; std::size_t size; };
thread_local LastFrame t_lastFrame{};

std::atomic<uint64_t> g_seen[64];

bool MarkOnce(uint64_t id) noexcept {
    if (id == 0) return false;
    const std::size_t base = static_cast<std::size_t>(id) & 63u;
    for (std::size_t i = 0; i < 64; ++i) {
        std::atomic<uint64_t>& slot = g_seen[(base + i) & 63u];
        const uint64_t cur = slot.load(std::memory_order_relaxed);
        if (cur == id) return false;
        if (cur == 0) {
            uint64_t expected = 0;
            if (slot.compare_exchange_strong(expected, id, std::memory_order_relaxed)) return true;
            if (expected == id) return false;
        }
    }
    return false;
}

void Report(LogLevel level, const char* what, uint64_t id) noexcept {
    if (!g_bound.test(kSym_log_write)) return;
    char buf[80];
    const int n = std::snprintf(buf, sizeof(buf), "unix: %s export %016llx", what,
                                static_cast<unsigned long long>(id));
    if (n > 0)
        g_d.log_write(g_self, static_cast<uint32_t>(level),
                      unix_str{ buf, static_cast<uint32_t>(n) });
}

struct BindState {
    uint32_t denied[kSymCount];
    uint32_t denied_count;
    uint32_t notes;
};

void UNIX_CC NoteSink(void* ud, const unix_bind_note* note) {
    auto* st = static_cast<BindState*>(ud);
    if (!st || !note) return;
    ++st->notes;
    if (note->kind == unix_note_denied && note->req_index < kSymCount &&
        st->denied_count < kSymCount)
        st->denied[st->denied_count++] = note->req_index;
}

} // namespace

void MissingOnce(uint64_t sym_id) noexcept {
    if (MarkOnce(sym_id)) Report(LogLevel::Warning, "unbound", sym_id);
}

void DeniedOnce(uint64_t sym_id) noexcept {
    if (MarkOnce(sym_id)) Report(LogLevel::Warning, "denied", sym_id);
}

Node* AllocNodeRaw() {
    std::lock_guard<std::mutex> lock(g_nodeMutex);
    if (!g_nodeFree.empty()) {
        Node* n = g_nodeFree.back();
        g_nodeFree.pop_back();
        return n;
    }
    return &g_nodePool.emplace_back();
}

void FreeNode(Node* n) noexcept {
    if (!n) return;
    std::function<void(const void*)> fn;
    std::function<bool(const void*)> ret;
    {
        std::lock_guard<std::mutex> lock(g_nodeMutex);
        n->owner = unix_null;
        if (n->busy) { n->dead = true; return; }
        fn.swap(n->fn);
        ret.swap(n->ret);
        n->dead = false;
        g_nodeFree.push_back(n);
    }
}

bool EnterNode(Node* n) noexcept {
    std::lock_guard<std::mutex> lock(g_nodeMutex);
    ++n->busy;
    return !n->dead;
}

void LeaveNode(Node* n) noexcept {
    bool release = false;
    {
        std::lock_guard<std::mutex> lock(g_nodeMutex);
        if (n->busy) --n->busy;
        release = n->busy == 0 && n->dead;
    }
    if (release) FreeNode(n);
}

void PageTrack(unix_handle page) {
    if (page == unix_null) return;
    std::lock_guard<std::mutex> lock(g_pageMutex);
    ++g_pageLive[page].live;
}

void PageSettle(unix_handle page) noexcept {
    std::lock_guard<std::mutex> lock(g_pageMutex);
    const auto it = g_pageLive.find(page);
    if (it != g_pageLive.end()) it->second.settled = true;
}

bool PageUntrack(unix_handle page) noexcept {
    std::lock_guard<std::mutex> lock(g_pageMutex);
    const auto it = g_pageLive.find(page);
    if (it == g_pageLive.end()) return false;
    if (it->second.live > 1) { --it->second.live; return false; }
    const bool orphan = !it->second.settled;
    g_pageLive.erase(it);
    return orphan;
}

void OwnNode(unix_handle h, Node* n) {
    if (!n) return;
    if (h == unix_null) { FreeNode(n); return; }
    std::lock_guard<std::mutex> lock(g_nodeMutex);
    n->owner = h;
    g_nodeOwners.emplace(h, n);
}

void ReleaseOwned(unix_handle h) noexcept {
    if (h == unix_null) return;
    for (;;) {
        Node* n = nullptr;
        {
            std::lock_guard<std::mutex> lock(g_nodeMutex);
            const auto it = g_nodeOwners.find(h);
            if (it == g_nodeOwners.end()) return;
            n = it->second;
            g_nodeOwners.erase(it);
        }
        FreeNode(n);
    }
}

void ForgetNode(Node* n) noexcept {
    if (!n) return;
    bool release = false;
    {
        std::lock_guard<std::mutex> lock(g_nodeMutex);
        if (n->owner == unix_null) {
            release = static_cast<bool>(n->fn) || static_cast<bool>(n->ret);
        } else {
            const auto [first, last] = g_nodeOwners.equal_range(n->owner);
            for (auto it = first; it != last; ++it) {
                if (it->second != n) continue;
                g_nodeOwners.erase(it);
                release = true;
                break;
            }
        }
    }
    if (release) FreeNode(n);
}

void Cancel(unix_handle h) {
    UNIX_USE(core, cancel);
    if (h == unix_null) return;
    g_d.core_cancel(g_self, h);
    ReleaseOwned(h);
}

void UNIX_CC TrampTask(void* ud) {
    auto* n = static_cast<Node*>(ud);
    if (!n) return;
    NodeScope s(n);
    if (s && n->fn) n->fn(nullptr);
}

bool UNIX_CC TrampPhoton(void* ud, const unix_photon_ev* ev) {
    auto* n = static_cast<Node*>(ud);
    if (!n) return true;
    NodeScope s(n);
    return (s && n->ret) ? n->ret(ev) : true;
}

bool UNIX_CC TrampAvail(void* ud) {
    auto* n = static_cast<Node*>(ud);
    if (!n) return true;
    NodeScope s(n);
    return (s && n->ret) ? n->ret(nullptr) : true;
}

void RegisterLoad(const void* value, std::function<void()> writeback) {
    if (!value) return;
    std::lock_guard<std::mutex> lock(g_loadMutex);
    for (LoadReg& r : g_loads) {
        if (r.value == value) { r.writeback = std::move(writeback); return; }
    }
    g_loads.push_back(LoadReg{ value, std::move(writeback) });
}

void UnregisterLoad(const void* value) noexcept {
    std::lock_guard<std::mutex> lock(g_loadMutex);
    for (std::size_t i = 0; i < g_loads.size(); ++i) {
        if (g_loads[i].value != value) continue;
        g_loads[i] = std::move(g_loads.back());
        g_loads.pop_back();
        return;
    }
}

void RunLoadWriteback() {
    std::vector<std::function<void()>> pending;
    {
        std::lock_guard<std::mutex> lock(g_loadMutex);
        pending.reserve(g_loads.size());
        for (const LoadReg& r : g_loads) pending.push_back(r.writeback);
    }
    for (const std::function<void()>& fn : pending) if (fn) fn();
}

// ---- settings ----

void SettingBase::AddSetting(SettingBase* setting) {
    {
        std::lock_guard<std::mutex> lock(g_settingMutex);
        g_settings.push_back(setting);
        if (!g_settingsLoad) return;
    }
    setting->Load();
}

void SettingBase::RemoveSetting(SettingBase* setting) noexcept {
    std::lock_guard<std::mutex> lock(g_settingMutex);
    std::erase(g_settings, setting);
}

static void LoadSettings() {
    std::vector<SettingBase*> settings;
    {
        std::lock_guard<std::mutex> lock(g_settingMutex);
        g_settingsLoad = true;
        settings = g_settings;
    }
    for (SettingBase* setting : settings) setting->Load();
}

// ---- startup ----

namespace {
constinit StartupItem*  g_startup = nullptr;
constinit bool          g_startupRan = false;
// An image can hold several modules.
struct Wrapped { unix_module_desc desc; bool (UNIX_CC* load)(void*, const unix_context*); };
std::deque<Wrapped>     g_wrapped;
}

StartupItem::StartupItem() noexcept {
    // Oldest first, which is the order of the declarations in a file.
    StartupItem** at = &g_startup;
    while (*at) at = &(*at)->m_next;
    *at = this;
}

bool RunStartup() {
    if (std::exchange(g_startupRan, true)) return true;
    bool ok = true;
    for (StartupItem* item = g_startup; item; item = item->m_next) ok &= item->Begin();
    return ok;
}

const unix_module_desc* WithStartup(const unix_module_desc* desc) {
    if (!desc || !g_startup) return desc;
    Wrapped& own = g_wrapped.emplace_back(Wrapped{ {}, desc->on_load });
    std::memcpy(&own.desc, desc, desc->size < sizeof(own.desc) ? desc->size : sizeof(own.desc));
    own.desc.on_load = [](void* user, const unix_context* ctx) -> bool {
        if (!RunStartup()) return false;
        for (const Wrapped& one : g_wrapped)
            if (one.desc.user == user && one.load) return one.load(user, ctx);
        return true;
    };
    return &own.desc;
}

// ---- tasks ----

void* AllocFrame(std::size_t size) noexcept {
    void* block = g_d.task_alloc(g_self, static_cast<uint32_t>(size));
    if (block) t_lastFrame = { block, size };
    return block;
}

void FreeFrame(void* frame) noexcept { g_d.task_free(g_self, frame); }

void* FrameOf(const void* inside) noexcept {
    const auto at = reinterpret_cast<uintptr_t>(inside), begin = reinterpret_cast<uintptr_t>(t_lastFrame.block);
    return at >= begin && at < begin + t_lastFrame.size ? t_lastFrame.block : nullptr;
}

static void LogEscaped(const char* kind, const std::source_location& where, const std::exception_ptr& error) noexcept {
    try {
        std::string what = "an exception of another type";
        try { std::rethrow_exception(error); }
        catch (const std::exception& e) { what = e.what(); }
        catch (...) {}
        std::string_view file = where.file_name();
        file.remove_prefix(file.find_last_of("/\\") + 1);
        Host::Get().Log().Error("the {} started at {}:{} ended with: {}", kind, file, where.line(), what);
    } catch (...) {}
}
void LogTaskError(const std::source_location& where, const std::exception_ptr& error) noexcept { LogEscaped("task", where, error); }
void LogJobError(const std::source_location& where, const std::exception_ptr& error) noexcept { LogEscaped("job", where, error); }

bool AddJob(const std::shared_ptr<JobState>& job) {
    if (!KnowEnd()) return false;
    std::lock_guard<std::mutex> lock(g_scopeMutex);
    std::erase_if(g_jobs, [](const auto& each) { return each->done.load(); });
    g_jobs.push_back(job);
    return true;
}

EndItem::EndItem() {
    std::lock_guard<std::mutex> lock(g_scopeMutex);
    g_endItems.push_back(this);
}
EndItem::~EndItem() {
    std::lock_guard<std::mutex> lock(g_scopeMutex);
    std::erase(g_endItems, this);
}

static void UNIX_CC EndAll(void*, bool destroy) {
    std::vector<EndItem*> items;
    std::vector<TaskScope*> scopes;
    std::vector<std::shared_ptr<JobState>> jobs;
    {
        std::lock_guard<std::mutex> lock(g_scopeMutex);
        g_ended = true;
        items = g_endItems;
        scopes = g_scopes;
        jobs = g_jobs;
    }
    for (const auto& job : jobs) job->Stop();
    // Newest first, because a later one can build on an earlier one.
    for (auto item = items.rbegin(); item != items.rend(); ++item) {
        {
            std::lock_guard<std::mutex> lock(g_scopeMutex);
            if (std::find(g_endItems.begin(), g_endItems.end(), *item) == g_endItems.end()) continue;
        }
        (*item)->OnEnd(destroy);
    }
    for (TaskScope* scope : scopes) {
        {
            // Destroying one task can take another scope with it.
            std::lock_guard<std::mutex> lock(g_scopeMutex);
            if (std::find(g_scopes.begin(), g_scopes.end(), scope) == g_scopes.end()) continue;
        }
        if (destroy) scope->StopAll(); else scope->Abandon();
    }
    if (!destroy) {
        // The process ends its threads before the destructors of statics run. Nobody may wait for a job then.
        for (const auto& job : jobs) job->Finish();
        return;
    }
    const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(1500);
    std::size_t busy = 0;
    for (const auto& job : jobs) busy += !job->WaitDone(until);
    if (busy) Host::Get().Log().Warn("{} jobs did not stop in time", busy);
}

bool KnowEnd() {
    std::lock_guard<std::mutex> lock(g_scopeMutex);
    if (g_ended) return false;
    if (!g_endKnown) g_endKnown = g_d.task_on_end(g_self, &EndAll, nullptr) == unix_ok;
    return true;
}

bool BindAll(const unix_context* ctx, unix_self self) {
    if (!ctx || !ctx->bind) return false;

    // Function-local statics, never automatics: the VM path range-checks reqs and every out
    // against the guest's own data blob or its stack.
    static unix_bind_req reqs[kSymCount];
    static void*         outs[kSymCount];
    static BindState     st;

    for (uint32_t i = 0; i < kSymCount; ++i) {
        outs[i] = nullptr;
        reqs[i].id      = kRowIds[i].id;
        reqs[i].name_id = kRowIds[i].name_id;
        reqs[i].flags   = static_cast<uint32_t>(unix_req_optional)
                        | (g_required.test(i)  ? static_cast<uint32_t>(unix_req_required) : 0u)
                        | (g_used_syms.test(i) ? static_cast<uint32_t>(unix_req_report)   : 0u)
                        | (g_silent.test(i)    ? static_cast<uint32_t>(unix_req_silent)   : 0u);
        reqs[i]._pad    = 0;
        reqs[i].out     = &outs[i];
    }
    st.denied_count = 0;
    st.notes = 0;

    g_ctx  = ctx;
    g_self = self ? self : ctx->self;

    const uint32_t bound = ctx->bind(g_self, reqs, kSymCount,
                                     static_cast<uint32_t>(sizeof(unix_bind_req)),
                                     &NoteSink, &st);

    bool ok = bound != 0;
    for (uint32_t i = 0; i < kSymCount; ++i) {
        const bool live = outs[i] != nullptr;
        g_bound.set(i, live);
        if (!live && g_required.test(i)) ok = false;
    }
    for (uint32_t i = 0; i < st.denied_count; ++i) {
        const uint32_t k = st.denied[i];
        if (!outs[k]) outs[k] = kDeniedStubs[k];
    }

    // g_d last: a slot is callable from another thread the instant it stops being a stub.
    uint32_t slot = 0;
#define UNIX_EXPORT(ns, n, r, a, ...)                                             \
    if (outs[slot]) g_d.ns##_##n = reinterpret_cast<r (UNIX_CC*) a>(outs[slot]);  \
    ++slot;
#define UNIX_REMOVED(ns, n, r, a, ...)
#define UNIX_ALIAS(ns, n, r, a, ...)
#include <unix/unix_exports.inc>

    if (g_bound.test(kSym_log_write)) {
        char buf[128];
        const int n = std::snprintf(buf, sizeof(buf),
                                    "unix: bound %u/%u exports, %u bind notes",
                                    bound, static_cast<unsigned>(kSymCount), st.notes);
        if (n > 0)
            g_d.log_write(g_self, static_cast<uint32_t>(ok ? LogLevel::Log : LogLevel::Error),
                          unix_str{ buf, static_cast<uint32_t>(n) });
    }
    if (ok) LoadSettings();
    return ok;
}

} // namespace UNIx::detail

namespace UNIx {

TaskScope::TaskScope() {
    std::lock_guard<std::mutex> lock(detail::g_scopeMutex);
    detail::g_scopes.push_back(this);
}

TaskScope::~TaskScope() {
    {
        std::lock_guard<std::mutex> lock(detail::g_scopeMutex);
        std::erase(detail::g_scopes, this);
    }
    StopAll();
}

bool TaskScope::Add(const std::shared_ptr<detail::TaskRoot>& root) {
    if (!detail::KnowEnd()) { root->Destroy(); return false; }
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_tasks.size() >= m_prune) {
            std::erase_if(m_tasks, [](const auto& task) { return task->done && !task->frame; });
            m_prune = m_tasks.size() * 2 + 16;
        }
        m_tasks.push_back(root);
    }
    if (detail::g_d.core_thread(detail::g_self) == unix_thread_unity_main) {
        root->Start();
        return true;
    }
    auto* later = new std::shared_ptr<detail::TaskRoot>(root);
    return detail::g_d.core_run_on_main(detail::g_self, [](void* ud) {
        const std::unique_ptr<std::shared_ptr<detail::TaskRoot>> held(static_cast<std::shared_ptr<detail::TaskRoot>*>(ud));
        (*held)->Start();
    }, later) == unix_ok;
}

void TaskScope::StopAll() {
    std::vector<std::shared_ptr<detail::TaskRoot>> tasks;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        tasks.swap(m_tasks);
    }
    for (const auto& task : tasks) task->Stop();
}

void TaskScope::Abandon() noexcept {
    std::lock_guard<std::mutex> lock(m_mutex);
    for (const auto& task : m_tasks) { task->frame = {}; task->done = true; }
    m_tasks.clear();
}

} // namespace UNIx
