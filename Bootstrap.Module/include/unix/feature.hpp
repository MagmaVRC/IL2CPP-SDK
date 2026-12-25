#pragma once

#include <unix/module.hpp>
#include <unix/patch.hpp>

#include <chrono>
#include <deque>

namespace UNIx {

namespace detail {

template <class T> bool SameValue(const T& a, const T& b) {
    if constexpr (requires { { a == b } -> std::convertible_to<bool>; }) return a == b;
    else {
        static_assert(std::is_trivially_copyable_v<T>, "a held value needs operator==");
        return std::memcmp(&a, &b, sizeof(T)) == 0;
    }
}

inline bool GuardCxx(void (*thunk)(void*), void* ud, std::string* what) {
    try { thunk(ud); return true; }
    catch (const std::exception& e) { *what = e.what(); }
    catch (...) { *what = "it threw an exception"; }
    return false;
}
inline void NoteCrash(std::string* what) { *what = "it crashed"; }
/// <summary>Runs module code so that a fault or exception in it does not reach what comes after it.</summary>
__declspec(noinline) inline bool GuardRun(void (*thunk)(void*), void* ud, std::string* what) {
    __try { return GuardCxx(thunk, ud, what); }
    __except (GetExceptionCode() == 0xC0000005u || GetExceptionCode() == 0xC000001Du || GetExceptionCode() == 0xC0000094u) {
        NoteCrash(what);
        return false;
    }
}
template <class Fn> bool GuardCall(std::string& what, Fn&& fn) {
    using F = std::remove_reference_t<Fn>;
    return GuardRun([](void* ud) { (*static_cast<F*>(ud))(); }, const_cast<void*>(static_cast<const void*>(&fn)), &what);
}

}   // namespace detail

/// <summary>One value of the game that a mod can take over for a while, by its getter and setter. Give it to Changes::Set.</summary>
template <class T> class Held {
public:
    /// <param name="get">Reads the value from the game. Called on every Set and once more when it is given back.</param>
    /// <param name="set">Writes it. Both have to cope with an object of the game that is gone.</param>
    Held(std::function<T()> get, std::function<void(const T&)> set) : m_state(std::make_shared<State>(State{ std::move(get), std::move(set) })) {}
    [[nodiscard]] bool IsHeld() const noexcept { return m_state->held; }
    /// <summary>The value that comes back in the end: what the game had, or wrote itself in the meantime.</summary>
    [[nodiscard]] const T& Before() const noexcept { return m_state->before; }

private:
    friend class Changes;
    struct State {
        std::function<T()>            get;
        std::function<void(const T&)> set;
        T    before{}, ours{};
        bool held = false;

        void Put(const T& value) {
            const T now = get();
            if (!held || !detail::SameValue(now, ours)) before = now;
            held = true;
            ours = now;
            if (detail::SameValue(now, value)) return;
            set(value);
            ours = get();
        }
        void GiveBack() {
            // Somebody else has written it since. Theirs stays.
            if (std::exchange(held, false) && detail::SameValue(get(), ours)) set(before);
        }
    };
    std::shared_ptr<State> m_state;
};

/// <summary>What a mod changed in the game, and how to put it back. Undo runs newest first. Unity main thread only.</summary>
class Changes {
public:
    Changes() = default;
    ~Changes() { Undo(); }
    Changes(const Changes&) = delete;
    Changes& operator=(const Changes&) = delete;

    /// <summary>Writes a value of the game, and remembers the one that was there. Call it every frame to keep the value: when the
    /// game writes its own meanwhile, that one comes back later.</summary>
    template <class T> void Set(Held<T>& held, const std::type_identity_t<T>& value) {
        if (!held.IsHeld()) m_undo.push_back([state = held.m_state] { state->GiveBack(); });
        held.m_state->Put(value);
    }
    /// <summary>Remembers how to undo something.</summary>
    void Add(std::function<void()> undo) { m_undo.push_back(std::move(undo)); }

    void Undo() {
        while (!m_abandoned && !m_undo.empty()) {
            const std::function<void()> undo = std::move(m_undo.back());
            m_undo.pop_back();
            std::string what;
            if (!detail::GuardCall(what, undo)) Host::Get().Log().Error("a change could not be undone: {}", what);
        }
    }
    /// <summary>Keeps everything as it is now.</summary>
    void Forget() noexcept { m_undo.clear(); }
    [[nodiscard]] bool IsEmpty() const noexcept { return m_undo.empty(); }
    /// <summary>For the SDK: the game is quitting, so nothing is undone any more. Any thread.</summary>
    void Abandon() noexcept { m_abandoned = true; }

private:
    std::atomic<bool>                  m_abandoned{ false };
    std::vector<std::function<void()>> m_undo;
};

enum class FeatureScope : uint8_t {
    Always,
    /// <summary>Runs only while you are in an instance.</summary>
    World,
};

namespace detail {
struct OwnPatch {
    PatchResult (*on)(const char*, const PatchInfo&);
    void        (*off)();
    const PatchState* code;
    PatchInfo   info;
    std::atomic<PatchResult> state{ PatchResult::Off };
    bool        reported = false;
};
}   // namespace detail

/// <summary>One patch of a Feature. Valid as long as the feature exists.</summary>
class FeaturePatch {
public:
    FeaturePatch() = default;
    explicit FeaturePatch(const detail::OwnPatch* patch) noexcept : m_patch(patch) {}
    /// <summary>True while the game's method is patched. False again once the patch was turned off because it kept failing. Any
    /// thread.</summary>
    [[nodiscard]] bool IsOn() const noexcept { return m_patch && m_patch->state == detail::PatchResult::On && !m_patch->code->off; }
private:
    const detail::OwnPatch* m_patch = nullptr;
};

/// <summary>A part of a mod that can be on or off. Derive from it, write OnEnable, OnDisable and the updates you need, all public,
/// and add it with Module::AddFeature. While it is off none of its code runs. Everything it does through Run, Keep, Changes and
/// its patches ends when it stops. Unity main thread only, except SetOn.</summary>
class Feature : protected Services, private detail::EndItem {
public:
    /// <param name="name">For the log.</param>
    explicit Feature(const char* name, FeatureScope scope = FeatureScope::Always) : m_name(name), m_scope(scope) { UNIX_USE(task, on_end); }
    virtual ~Feature() { Stop(false); }
    Feature(const Feature&) = delete;
    Feature& operator=(const Feature&) = delete;

    /// <summary>Switches it. It starts or stops at the next update. Any thread.</summary>
    void SetOn(bool on) noexcept { m_on = on; }
    /// <summary>True when it should run. Override it to follow a value of your own. Asked once per frame, so keep it cheap.</summary>
    [[nodiscard]] virtual bool Wanted() const { return m_on; }
    /// <summary>True from OnEnable until OnDisable has returned.</summary>
    [[nodiscard]] bool IsRunning() const noexcept { return m_running; }
    [[nodiscard]] const char* Name() const noexcept { return m_name; }

    virtual void OnEnable() {}
    /// <summary>Also called when the module is unloaded. Changes are undone after it.</summary>
    virtual void OnDisable() {}
    virtual void OnUpdate(float /*dt*/) {}
    virtual void OnLateUpdate() {}
    /// <summary>After every LateUpdate of the game, before the frame is drawn.</summary>
    virtual void OnPostLateUpdate() {}
    virtual void OnFixedUpdate() {}

    /// <summary>Starts or stops it when that is due. Module::AddFeature does this; only a list of your own has to call it, once
    /// per frame.</summary>
    void Refresh(bool inWorld, bool paused = false) {
        const bool entered = !std::exchange(m_inWorld, inWorld) && inWorld;
        if (m_ended) return;
        const bool want = !paused && Wanted() && (m_scope == FeatureScope::Always || inWorld);
        if (!want) m_failed = false;
        if (want && !m_running && !m_failed) Start();
        else if (!want && m_running) Stop(true);
        else if (m_running && entered) SetPatches(true);
    }
    /// <summary>Stops it for good. A list of your own calls it before it deletes the feature.</summary>
    void End() {
        Stop(true);
        m_ended = true;
    }
    /// <summary>For the SDK: stops it after a fault, until it is switched off and on again.</summary>
    void Fail(const std::string& what) {
        Log().Error("{} is off because {}. Switch it off and on to try again", m_name, what);
        Stop(true);
        m_failed = true;
    }

protected:
    /// <summary>Starts a task that ends when the feature stops. Does nothing while it is off.</summary>
    template <class T> TaskHandle Run(Task<T> task, const std::source_location& where = std::source_location::current()) {
        if (!m_running) return {};
        if (!m_tasks) m_tasks = std::make_unique<TaskScope>();
        return m_tasks->Run(std::move(task), where);
    }
    /// <summary>Calls a function again and again, that many seconds apart, until the feature stops. Call it from OnEnable. A function
    /// that returns bool ends it with false.</summary>
    template <class F> TaskHandle Every(double seconds, F fn, const std::source_location& where = std::source_location::current()) {
        return Run(::UNIx::Every(seconds, std::move(fn)), where);
    }
    /// <summary>Keeps an event subscription, or anything else that ends in its destructor, until the feature stops.</summary>
    template <class S> void Keep(S kept) { m_kept.push_back(std::make_shared<S>(std::move(kept))); }
    /// <summary>What the feature changed in the game. Undone when it stops.</summary>
    [[nodiscard]] class Changes& Changes() noexcept { return m_changes; }

    /// <summary>Patches a method of the game while the feature runs: `PatchBefore&lt;&amp;Fn&gt;({ .Type = "...", .Method = "..." })` in the
    /// constructor. The function follows the rules of UNIX_PATCH. When .Find returns null it is asked again on every world join and
    /// by RetryPatches.</summary>
    template <auto Fn> FeaturePatch PatchBefore(const PatchInfo& info) { return AddPatch<Fn, PatchKind::Before>(info); }
    template <auto Fn> FeaturePatch PatchAfter(const PatchInfo& info) { return AddPatch<Fn, PatchKind::After>(info); }
    template <auto Fn> FeaturePatch PatchReplace(const PatchInfo& info) { return AddPatch<Fn, PatchKind::Replace>(info); }
    /// <summary>Asks .Find now for the patches whose method was not there yet. Does nothing while the feature is off.</summary>
    void RetryPatches() { if (m_running) SetPatches(true); }

private:
    template <auto Fn, PatchKind Kind> FeaturePatch AddPatch(const PatchInfo& info) {
        using S = detail::PatchSwitch<Fn, Kind>;
        return FeaturePatch{ &m_patches.emplace_back(&S::On, &S::Off, &S::D::state, info) };
    }
    void SetPatches(bool on) {
        for (detail::OwnPatch& patch : m_patches) {
            if (!on) {
                if (patch.state == detail::PatchResult::On) patch.off();
                // The host has said why it refused. Asking again changes nothing.
                if (patch.state != detail::PatchResult::Refused) patch.state = detail::PatchResult::Off;
                continue;
            }
            if (patch.state == detail::PatchResult::On || patch.state == detail::PatchResult::Refused) continue;
            patch.state = patch.on(m_name, patch.info);
            if (patch.state == detail::PatchResult::NotFound && m_inWorld && !std::exchange(patch.reported, true))
                Log().Warn("{}: a method that it patches was not found in this build of the game", m_name);
        }
    }
    void Start() {
        (void)detail::KnowEnd();
        m_running = true;
        std::string what;
        if (!detail::GuardCall(what, [this] { OnEnable(); SetPatches(true); })) Fail(what);
    }
    void Stop(bool tell) {
        if (!m_running) return;
        SetPatches(false);
        std::string what;
        if (tell && !detail::GuardCall(what, [this] { OnDisable(); })) Log().Error("{}: OnDisable failed: {}", m_name, what);
        if (m_tasks) m_tasks->StopAll();
        while (!m_kept.empty()) m_kept.pop_back();
        m_changes.Undo();
        m_running = false;
    }
    void OnEnd(bool destroy) noexcept override {
        if (destroy) { End(); return; }
        // Not the main thread, which can be inside this feature right now.
        m_changes.Abandon();
        m_ended = true;
        m_running = false;
    }

    const char*                m_name;
    FeatureScope               m_scope;
    std::atomic<bool>          m_on{ false };
    std::atomic<bool>          m_running{ false }, m_ended{ false };
    bool                       m_failed = false, m_inWorld = false;
    std::deque<detail::OwnPatch> m_patches;
    std::unique_ptr<TaskScope> m_tasks;
    std::vector<std::shared_ptr<void>> m_kept;
    class Changes              m_changes;
};

/// <summary>For the SDK: the features of one module and their updates.</summary>
class FeatureSet final : public detail::FeatureHost, public std::enable_shared_from_this<FeatureSet> {
public:
    ~FeatureSet() override {
        m_tasks.StopAll();
        while (!m_rows.empty()) { m_rows.back().feature->End(); m_rows.pop_back(); }
    }

    template <class T, class... A> T& Add(A&&... arguments) {
        static_assert(std::is_base_of_v<Feature, T>, "AddFeature takes a class that derives from UNIx::Feature");
        auto made = std::make_unique<T>(std::forward<A>(arguments)...);
        T& feature = *made;
        Row row{ std::move(made) };
        if constexpr (!std::is_same_v<decltype(&T::OnUpdate), void (Feature::*)(float)>) row.update = true;
        if constexpr (!std::is_same_v<decltype(&T::OnLateUpdate), void (Feature::*)()>) row.late = true;
        if constexpr (!std::is_same_v<decltype(&T::OnPostLateUpdate), void (Feature::*)()>) row.post = true;
        if constexpr (!std::is_same_v<decltype(&T::OnFixedUpdate), void (Feature::*)()>) row.fixed = true;
        bool first;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            m_new.push_back(std::move(row));
            first = !std::exchange(m_started, true);
        }
        if (first) m_tasks.Run(Frames());
        return feature;
    }

    void SetPaused(bool paused) override {
        m_paused = paused;
        if (detail::g_d.core_thread(detail::g_self) == unix_thread_unity_main) { Refresh(); return; }
        auto* self = new std::weak_ptr<FeatureSet>(weak_from_this());
        (void)detail::g_d.core_run_on_main(detail::g_self, [](void* ud) {
            const std::unique_ptr<std::weak_ptr<FeatureSet>> held(static_cast<std::weak_ptr<FeatureSet>*>(ud));
            if (const auto set = held->lock()) set->Refresh();
        }, self);
    }

private:
    struct Row {
        std::unique_ptr<Feature> feature;
        bool update = false, late = false, post = false, fixed = false;
    };

    template <class Fn> static void Call(Feature& feature, Fn&& fn) {
        std::string what;
        if (!detail::GuardCall(what, fn)) feature.Fail(what);
    }
    void Refresh() {
        UNIX_USE(photon, in_room);
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            for (Row& row : m_new) m_rows.push_back(std::move(row));
            m_new.clear();
        }
        const bool inWorld = detail::g_d.photon_in_room(detail::g_self);
        bool late = false, post = false, fixed = false;
        for (std::size_t i = 0; i < m_rows.size(); ++i) {
            Feature& feature = *m_rows[i].feature;
            feature.Refresh(inWorld, m_paused);
            late |= m_rows[i].late && feature.IsRunning();
            post |= m_rows[i].post && feature.IsRunning();
            fixed |= m_rows[i].fixed && feature.IsRunning();
        }
        if (late && !m_late.IsRunning()) m_late = m_tasks.Run(LateFrames());
        if (post && !m_post.IsRunning()) m_post = m_tasks.Run(PostLateFrames());
        if (fixed && !m_fixed.IsRunning()) m_fixed = m_tasks.Run(FixedFrames());
    }
    Task<> Frames() {
        auto last = std::chrono::steady_clock::now();
        for (;;) {
            const auto now = std::chrono::steady_clock::now();
            const float dt = std::chrono::duration<float>(now - std::exchange(last, now)).count();
            Refresh();
            for (std::size_t i = 0; i < m_rows.size(); ++i)
                if (Feature& feature = *m_rows[i].feature; m_rows[i].update && feature.IsRunning()) Call(feature, [&] { feature.OnUpdate(dt); });
            co_await NextFrame();
        }
    }
    Task<> LateFrames() {
        for (bool any = true; any;) {
            co_await NextLateUpdate();
            any = false;
            for (std::size_t i = 0; i < m_rows.size(); ++i)
                if (Feature& feature = *m_rows[i].feature; m_rows[i].late && feature.IsRunning()) { any = true; Call(feature, [&] { feature.OnLateUpdate(); }); }
        }
    }
    Task<> PostLateFrames() {
        for (bool any = true; any;) {
            co_await NextPostLateUpdate();
            any = false;
            for (std::size_t i = 0; i < m_rows.size(); ++i)
                if (Feature& feature = *m_rows[i].feature; m_rows[i].post && feature.IsRunning()) { any = true; Call(feature, [&] { feature.OnPostLateUpdate(); }); }
        }
    }
    Task<> FixedFrames() {
        for (bool any = true; any;) {
            co_await NextFixedUpdate();
            any = false;
            for (std::size_t i = 0; i < m_rows.size(); ++i)
                if (Feature& feature = *m_rows[i].feature; m_rows[i].fixed && feature.IsRunning()) { any = true; Call(feature, [&] { feature.OnFixedUpdate(); }); }
        }
    }

    std::mutex        m_mutex;
    std::vector<Row>  m_new, m_rows;
    std::atomic<bool> m_paused{ false };
    bool              m_started = false;
    TaskHandle        m_late, m_post, m_fixed;
    TaskScope         m_tasks;
};

template <class> UIFeature UICard::AddFeature(Feature& feature, FeatureTile look) {
    return AddFeature(feature.Name(), Bind<bool>([f = &feature] { return f->Wanted(); }, [f = &feature](bool on) { f->SetOn(on); }), std::move(look));
}

template <class T, class... A> T& Module::AddFeature(A&&... arguments) {
    if (!m_features) m_features = std::make_shared<FeatureSet>();
    return static_cast<FeatureSet*>(m_features.get())->Add<T>(std::forward<A>(arguments)...);
}

}   // namespace UNIx
