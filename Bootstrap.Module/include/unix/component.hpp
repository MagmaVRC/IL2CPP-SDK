#pragma once

#include <unix/module.hpp>
#include <unix/ref.hpp>

namespace UNIx {

/// <summary>What UNIX_COMPONENT says about a class. Everything is optional.</summary>
struct ComponentInfo {
    /// <summary>Class name inside the game. Without one it is the C++ name.</summary>
    const char* Name = nullptr;
    /// <summary>Without one it is the name of the module.</summary>
    const char* Namespace = nullptr;
};

template <class T> class Component;
namespace detail { struct ComponentAccess; }

/// <summary>Base of a real Unity component written in C++. Derive from it, put UNIX_COMPONENT(Type, Behaviour) in the class, and
/// write the Unity messages you need: Awake, OnEnable, Start, Update, LateUpdate, FixedUpdate, OnDisable, OnDestroy,
/// OnTriggerEnter and so on. They can be private. Update can take the frame time as float.</summary>
class Behaviour : protected Services {
public:
    Behaviour() = default;
    Behaviour(const Behaviour&) = delete;
    Behaviour& operator=(const Behaviour&) = delete;

    /// <summary>The game's side of this component. Empty inside the constructor.</summary>
    [[nodiscard]] Unity::Behaviour Native() const { return Unity::Behaviour{ m_native }; }
    [[nodiscard]] Unity::GameObject GetGameObject() const { return Native().GetGameObject(); }
    [[nodiscard]] Unity::Transform GetTransform() const { return Native().GetTransform(); }
    [[nodiscard]] bool IsAlive() const { return m_native && Native().IsValid(); }
    [[nodiscard]] bool IsEnabled() const { return Native().GetEnabled(); }
    void SetEnabled(bool on) const { Native().SetEnabled(on); }
    /// <summary>Removes the component at the end of the frame, like Object.Destroy. This object goes away with it.</summary>
    void Destroy() const { Native().Destroy(); }

    /// <summary>The first component of a C++ class on the same GameObject, or null.</summary>
    template <class T> [[nodiscard]] T* GetComponent() const { return Component<T>::Get(GetGameObject()); }

    /// <summary>Starts a task that ends with this component.</summary>
    template <class T> TaskHandle Run(Task<T> task, const std::source_location& where = std::source_location::current()) {
        if (!m_tasks) m_tasks = std::make_shared<TaskScope>();
        return m_tasks->Run(std::move(task), where);
    }

private:
    friend struct detail::ComponentAccess;
    void*                      m_native = nullptr;
    std::shared_ptr<TaskScope> m_tasks;
};

namespace detail {

template <std::size_t N> struct FixedText {
    char text[N];
    consteval FixedText(const char (&from)[N]) { for (std::size_t i = 0; i < N; ++i) text[i] = from[i]; }
};

template <class F> struct MessageArgument;
template <class R, class C, class A> struct MessageArgument<R (C::*)(A)> { using Type = std::remove_cvref_t<A>; };
template <class R, class C, class A> struct MessageArgument<R (C::*)(A) const> { using Type = std::remove_cvref_t<A>; };
template <class R, class C, class A> struct MessageArgument<R (C::*)(A) noexcept> { using Type = std::remove_cvref_t<A>; };

#define UNIX_PLAIN_MESSAGES(X) \
    X(Awake) X(OnEnable) X(OnDisable) X(Start) X(OnDestroy) X(OnBecameVisible) X(OnBecameInvisible) X(OnWillRenderObject) \
    X(OnRenderObject) X(OnPreCull) X(OnPreRender) X(OnPostRender) X(OnTransformParentChanged) X(OnTransformChildrenChanged) \
    X(OnBeforeTransformParentChanged) X(OnRectTransformDimensionsChange) X(OnCanvasGroupChanged) X(OnCanvasHierarchyChanged) \
    X(OnAnimatorMove) X(OnParticleSystemStopped) X(OnApplicationQuit)
#define UNIX_OBJECT_MESSAGES(X) \
    X(OnTriggerEnter) X(OnTriggerStay) X(OnTriggerExit) X(OnCollisionEnter) X(OnCollisionStay) X(OnCollisionExit) \
    X(OnControllerColliderHit) X(OnParticleCollision)
#define UNIX_OTHER_MESSAGES(X) \
    X(OnApplicationFocus) X(OnApplicationPause) X(OnAnimatorIK) X(OnRenderImage) X(OnGUI) X(OnAudioFilterRead) X(OnValidate) X(Reset)

/// <summary>A friend of every component class, so messages can be private.</summary>
struct ComponentAccess {
    static void* Peer(Behaviour* self) noexcept { return self; }
    template <class T> static T* From(void* peer) noexcept { return static_cast<T*>(static_cast<Behaviour*>(peer)); }

    template <class T> static consteval void Check() {
        static_assert(std::is_base_of_v<Behaviour, T>, "a component derives from UNIx::Behaviour");
        static_assert(std::same_as<typename T::UnixSelf, T>, "UNIX_COMPONENT(Type, Base) is missing in this class: it still has the one of its base");
        static_assert(std::is_base_of_v<typename T::UnixBase, T> && !std::same_as<typename T::UnixBase, T>, "the second argument of UNIX_COMPONENT is the C++ base class");
        static_assert(std::is_default_constructible_v<T>, "Unity makes copies of components, so the class needs a constructor without parameters");
#define X(NAME) static_assert(!requires { &T::NAME; }, "a component does not receive " #NAME);
        UNIX_OTHER_MESSAGES(X)
#undef X
    }

    /// <summary>The messages that the class or one of its bases has.</summary>
    template <class T> static std::vector<unix_component_msg> Messages() {
        std::vector<unix_component_msg> list;
#define X(NAME)                                                                                                             \
        if constexpr (requires { &T::NAME; } || requires(T& t) { t.NAME(); }) {                                             \
            static_assert(requires(T& t) { t.NAME(); }, #NAME " takes no parameters");                                      \
            list.push_back({ Sv(#NAME), [](void* peer, void*) { From<T>(peer)->NAME(); } });                                \
        }
        UNIX_PLAIN_MESSAGES(X)
#undef X
#define X(NAME)                                                                                                             \
        if constexpr (requires { &T::NAME; }) {                                                                             \
            using Argument = typename MessageArgument<decltype(&T::NAME)>::Type;                                            \
            static_assert(std::is_constructible_v<Argument, void*>, #NAME " takes one object of the game");                 \
            list.push_back({ Sv(#NAME), [](void* peer, void* argument) { From<T>(peer)->NAME(Argument(argument)); } });     \
        }
        UNIX_OBJECT_MESSAGES(X)
#undef X
        return list;
    }

#define X(NAME)                                                                                                             \
    template <class T> static unix_cb_component_tick NAME##Of() {                                                           \
        if constexpr (requires(T& t) { t.NAME(1.0f); }) return [](void* peer, float dt) { From<T>(peer)->NAME(dt); };       \
        else if constexpr (requires(T& t) { t.NAME(); }) return [](void* peer, float) { From<T>(peer)->NAME(); };           \
        else {                                                                                                              \
            static_assert(!requires { &T::NAME; }, #NAME " takes nothing, or the frame time as float");                     \
            return nullptr;                                                                                                 \
        }                                                                                                                   \
    }
    X(Update) X(LateUpdate) X(FixedUpdate)
#undef X

    template <class T> static void Attach(void* peer, void* native, void* original) {
        static_cast<Behaviour*>(peer)->m_native = native;
        if constexpr (requires(T& t, const T& o) { t.OnCloned(o); }) if (original) From<T>(peer)->OnCloned(*From<T>(original));
    }
    template <class T> static void Drop(void* peer) {
        T* self = From<T>(peer);
        // While the members that its tasks use still exist.
        if (const auto tasks = std::exchange(self->Behaviour::m_tasks, nullptr)) tasks->StopAll();
        delete self;
    }
    template <class T> static T* Make() { return new T(); }
};

/// <summary>The class inside the game, made when it is first used.</summary>
template <class T> uint32_t ComponentClass() {
    UNIX_USE(component, define);
    static uint32_t id = 0;
    if (id) return id;
    ComponentAccess::Check<T>();
    if (!ConnectGame()) return 0;
    const std::vector<unix_component_msg> messages = ComponentAccess::Messages<T>();
    unix_component_desc desc{};
    desc.size = sizeof(desc);
    desc.name = Sv(T::kUnixInfo.Name ? T::kUnixInfo.Name : T::kUnixName);
    desc.name_space = Sv(T::kUnixInfo.Namespace ? T::kUnixInfo.Namespace : "");
    if constexpr (requires { T::UnixBase::kGameType; }) desc.base_type = Sv(T::UnixBase::kGameType);
    else if constexpr (!std::same_as<typename T::UnixBase, Behaviour>) {
        desc.base = ComponentClass<typename T::UnixBase>();
        if (!desc.base) return 0;
    }
    desc.messages = messages.data();
    desc.message_count = static_cast<uint32_t>(messages.size());
    desc.make = [](void*) -> void* { return ComponentAccess::Peer(ComponentAccess::Make<T>()); };
    desc.attach = &ComponentAccess::Attach<T>;
    desc.drop = &ComponentAccess::Drop<T>;
    desc.update = ComponentAccess::UpdateOf<T>();
    desc.late_update = ComponentAccess::LateUpdateOf<T>();
    desc.fixed_update = ComponentAccess::FixedUpdateOf<T>();
    return id = g_d.component_define(g_self, &desc);
}

}   // namespace detail

/// <summary>Base for a component that extends a class of the game:
/// class Station : public GameBehaviour&lt;"VRC.SDKBase.VRCStation"&gt; { UNIX_COMPONENT(Station, GameBehaviour); }. The game class's own Awake,
/// Start and other messages run before yours.</summary>
template <detail::FixedText Name> class GameBehaviour : public Behaviour {
public:
    static constexpr const char* kGameType = Name.text;
};

/// <summary>Adds and finds components of one C++ class. Unity main thread only. Pointers stay valid until OnDestroy.</summary>
template <class T> class Component {
public:
    /// <summary>False when this build of the game does not support C++ components.</summary>
    [[nodiscard]] static bool IsSupported() {
        UNIX_USE(component, available);
        return detail::g_d.component_available(detail::g_self);
    }
    /// <summary>The class inside the game, for GetComponent calls of your own.</summary>
    [[nodiscard]] static ::IL2CPP::Module::Class Class() {
        UNIX_USE(component, il2cpp_class);
        const uint32_t id = detail::ComponentClass<T>();
        return ::IL2CPP::Module::Class{ id ? detail::g_d.component_il2cpp_class(detail::g_self, id) : nullptr };
    }
    /// <returns>The new component, or null with the reason in the log. Awake has run, unless the object is inactive.</returns>
    static T* Add(const Unity::GameObject& object) {
        UNIX_USE(component, add);
        const uint32_t id = detail::ComponentClass<T>();
        if (!id || !object.raw()) return nullptr;
        T* const made = detail::ComponentAccess::Make<T>();
        return detail::g_d.component_add(detail::g_self, id, object.raw(), detail::ComponentAccess::Peer(made)) ? made : nullptr;
    }
    /// <summary>The first component of this class, or of one derived from it, on the object. Null when there is none.</summary>
    [[nodiscard]] static T* Get(const Unity::GameObject& object) {
        if (!object.raw()) return nullptr;
        const auto klass = Class();
        return klass ? From(object.GetComponent(klass)) : nullptr;
    }
    /// <summary>The C++ object behind a component of the game, or null when it is not one of this class.</summary>
    [[nodiscard]] static T* From(const Unity::Component& component) {
        UNIX_USE(component, peer);
        const uint32_t id = detail::ComponentClass<T>();
        void* peer = id && component.raw() ? detail::g_d.component_peer(detail::g_self, id, component.raw()) : nullptr;
        return peer ? detail::ComponentAccess::From<T>(peer) : nullptr;
    }
    /// <summary>Every living component of this class and of classes derived from it, oldest first.</summary>
    [[nodiscard]] static std::vector<T*> All() {
        UNIX_USE(component, list);
        const uint32_t id = detail::ComponentClass<T>();
        std::vector<void*> peers(id ? detail::g_d.component_list(detail::g_self, id, nullptr, 0) : 0);
        if (!peers.empty()) peers.resize(std::min<std::size_t>(peers.size(), detail::g_d.component_list(detail::g_self, id, peers.data(), static_cast<uint32_t>(peers.size()))));
        std::vector<T*> all;
        for (void* peer : peers) all.push_back(detail::ComponentAccess::From<T>(peer));
        return all;
    }
    /// <summary>Copies the GameObject of a component, like Object.Instantiate. The copy starts from the constructor's values;
    /// give the class `void OnCloned(const T&amp; original)` to take over more.</summary>
    /// <returns>The component on the copy, or null.</returns>
    static T* Instantiate(const T& original) {
        const Unity::Object copy = original.GetGameObject().Instantiate();
        return Get(Unity::GameObject{ copy.raw() });
    }
};

}   // namespace UNIx

/// <summary>Stands once in every component class: UNIX_COMPONENT(Spinner, Behaviour). The second argument is the C++ base class.
/// Options: .Name, .Namespace.</summary>
#define UNIX_COMPONENT(TYPE, BASE, ...)                                        \
    friend struct ::UNIx::detail::ComponentAccess;                             \
public:                                                                        \
    using UnixSelf = TYPE;                                                     \
    using UnixBase = BASE;                                                     \
    static constexpr const char* kUnixName = #TYPE;                            \
    static constexpr ::UNIx::ComponentInfo kUnixInfo{ __VA_ARGS__ };           \
private:
