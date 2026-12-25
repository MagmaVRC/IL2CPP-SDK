#pragma once

#include <unix/module.hpp>
#include <unix/connect.hpp>

#ifdef GetObject
#undef GetObject
#endif

namespace UNIx {

/// <summary>Typed wrappers of the game's Unity classes.</summary>
namespace Unity = ::IL2CPP::Module::Unity;

template <class T> concept GameObjectWrapper =
    std::is_constructible_v<T, void*> && requires(const T& wrapper) { { wrapper.raw() } -> std::convertible_to<void*>; };

/// <summary>Holds an object of the game and keeps the garbage collector from freeing it. Use it for every game object in a
/// member, a static or a container. A Unity object can still be destroyed by the game: ask IsAlive before you use it.</summary>
template <GameObjectWrapper T> class Ref {
public:
    Ref() = default;
    Ref(const T& object) { Hold(object); }
    Ref(const Ref& other) { Hold(other.m_object); }
    Ref(Ref&& other) noexcept : m_object(std::exchange(other.m_object, T{ nullptr })), m_handle(std::exchange(other.m_handle, 0)) {}
    Ref& operator=(const T& object) { Reset(); Hold(object); return *this; }
    Ref& operator=(const Ref& other) { if (this != &other) { Reset(); Hold(other.m_object); } return *this; }
    Ref& operator=(Ref&& other) noexcept {
        if (this != &other) {
            Reset();
            m_object = std::exchange(other.m_object, T{ nullptr });
            m_handle = std::exchange(other.m_handle, 0);
        }
        return *this;
    }
    ~Ref() { Reset(); }

    void Reset() noexcept {
        if (m_handle) ::IL2CPP::Module::GCHandleFree(std::exchange(m_handle, 0));
        m_object = T{ nullptr };
    }
    /// <summary>True when it holds an object. A destroyed Unity object still counts.</summary>
    [[nodiscard]] explicit operator bool() const noexcept { return m_object.raw() != nullptr; }
    /// <summary>True when it holds an object that the game has not destroyed.</summary>
    [[nodiscard]] bool IsAlive() const noexcept {
        if constexpr (std::is_base_of_v<Unity::Object, T>) return m_object.raw() && m_object.IsValid();
        else return m_object.raw() != nullptr;
    }
    [[nodiscard]] const T& Get() const noexcept { return m_object; }
    [[nodiscard]] T* operator->() noexcept { return &m_object; }
    [[nodiscard]] const T* operator->() const noexcept { return &m_object; }
    [[nodiscard]] T& operator*() noexcept { return m_object; }
    [[nodiscard]] const T& operator*() const noexcept { return m_object; }
    friend bool operator==(const Ref& a, const Ref& b) noexcept { return a.m_object.raw() == b.m_object.raw(); }

private:
    // The game never moves objects, so the address stays right for as long as the handle holds it.
    void Hold(const T& object) {
        if (!object.raw()) return;
        m_handle = ::IL2CPP::Module::GCHandleNew(static_cast<::IL2CPP::il2cppObject*>(object.raw()));
        if (m_handle) m_object = object;
    }
    T                          m_object{ nullptr };
    ::IL2CPP::Module::GCHandle m_handle = 0;
};
template <class T> Ref(T) -> Ref<T>;

/// <summary>Remembers an object of the game without keeping it from being freed.</summary>
template <GameObjectWrapper T> class WeakRef {
public:
    WeakRef() = default;
    explicit WeakRef(const T& object) {
        using New = ::IL2CPP::Module::GCHandle (*)(void*, uint8_t);
        static const New make = reinterpret_cast<New>(::IL2CPP::Module::ResolveExport("il2cpp_gchandle_new_weakref"));
        if (make && object.raw()) m_handle = make(object.raw(), 0);
    }
    WeakRef(WeakRef&& other) noexcept : m_handle(std::exchange(other.m_handle, 0)) {}
    WeakRef& operator=(WeakRef&& other) noexcept { if (this != &other) std::swap(m_handle, other.m_handle); return *this; }
    ~WeakRef() { if (m_handle) ::IL2CPP::Module::GCHandleFree(m_handle); }

    /// <summary>The object, held, or an empty Ref when it is gone.</summary>
    [[nodiscard]] Ref<T> Lock() const {
        void* object = m_handle ? ::IL2CPP::Module::GCHandleGetTarget(m_handle) : nullptr;
        return object ? Ref<T>(T{ object }) : Ref<T>();
    }
private:
    ::IL2CPP::Module::GCHandle m_handle = 0;
};

}   // namespace UNIx
