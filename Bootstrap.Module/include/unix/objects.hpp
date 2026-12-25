#pragma once

#include <unix/module.hpp>
#include <unix/ref.hpp>

namespace UNIx {

/// <summary>Every living object of one Unity class, without searching the scene: SceneObjects&lt;Unity::Component&gt; pickups{ "VRC.SDKBase.VRC_Pickup" }.
/// UNIx keeps one list per class for all mods and follows the objects as they come and go. Unity main thread only.</summary>
template <GameObjectWrapper T> class SceneObjects {
public:
    /// <param name="type">Full name of the class. Objects of derived classes count too.</param>
    explicit SceneObjects(const char* type) noexcept : m_type(type) {}
    SceneObjects(const SceneObjects&) = delete;
    SceneObjects& operator=(const SceneObjects&) = delete;

    /// <summary>All of them, on inactive GameObjects too, the longest known first. The first call after a world was loaded searches once.</summary>
    [[nodiscard]] std::vector<T> All() {
        UNIX_USE(objects, list);
        std::vector<T> all;
        if (!Watch()) return all;
        std::array<void*, 256> few;
        const uint32_t count = detail::g_d.objects_list(detail::g_self, m_watch.Handle(), few.data(), static_cast<uint32_t>(few.size()));
        all.reserve(count);
        if (count <= few.size()) {
            for (uint32_t i = 0; i < count; ++i) all.emplace_back(few[i]);
            return all;
        }
        std::vector<void*> many(count);
        many.resize(std::min(count, detail::g_d.objects_list(detail::g_self, m_watch.Handle(), many.data(), count)));
        for (void* object : many) all.emplace_back(object);
        return all;
    }
    /// <summary>Those on active GameObjects, which is what FindObjectsOfType returns.</summary>
    [[nodiscard]] std::vector<T> Active() {
        std::vector<T> all = All();
        std::erase_if(all, [](const T& object) {
            const Unity::GameObject owner = Unity::Component{ object.raw() }.GetGameObject();
            return !owner.raw() || !owner.GetActiveInHierarchy();
        });
        return all;
    }

    /// <summary>Called when an object woke up (`added`), and right before one is destroyed. Set it before the first All.</summary>
    void OnChange(std::function<void(const T& object, bool added)> fn) {
        m_changed = std::move(fn);
        m_watch.Release();
    }
    /// <summary>Starts to follow the class. All does it too.</summary>
    /// <returns>False on another thread, or while the game has no such class.</returns>
    bool Watch() {
        UNIX_USE(objects, watch);
        if (m_watch) return true;
        detail::Node* node = m_changed ? detail::NodeFor<Event>([this](const Event& ev) { m_changed(T{ ev.object }, ev.added); }) : nullptr;
        const unix_handle handle = detail::g_d.objects_watch(detail::g_self, Sv(m_type), node ? &Tramp : nullptr, node);
        if (handle == unix_null) { detail::FreeNode(node); return false; }
        m_watch = Subscription{ handle, node };
        return true;
    }
    void Stop() noexcept { m_watch.Release(); }

private:
    struct Event { void* object; bool added; };
    static void UNIX_CC Tramp(void* ud, void* object, bool added) {
        const Event ev{ object, added };
        detail::Tramp<Event>(ud, &ev);
    }
    const char*                         m_type;
    std::function<void(const T&, bool)> m_changed;
    Subscription                        m_watch;
};

}   // namespace UNIx
