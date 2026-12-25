#pragma once

#include <unix/module.hpp>

#include <atomic>
#include <bit>
#include <exception>

#include <excpt.h>
#include <intrin.h>

namespace UNIx {

enum class PatchKind : uint8_t {
    /// <summary>bool F(self, args...): runs first. Returning false skips the game's method.</summary>
    Before,
    /// <summary>void F(self, args..., Result&lt;R&gt;&amp;): runs last.</summary>
    After,
    /// <summary>R F(Original&lt;R(Self, Args...)&gt;, self, args...): runs instead, and calls the original when it wants to.</summary>
    Replace,
};

/// <summary>What UNIX_PATCH says about a patch.</summary>
struct PatchInfo {
    /// <summary>Full name of the game's class.</summary>
    const char* Type = nullptr;
    const char* Method = nullptr;
    /// <summary>Parameter type names, comma separated. Only needed when two overloads look the same to machine code.</summary>
    const char* Args = nullptr;
    PatchKind Kind = PatchKind::Before;
    /// <summary>Refuse to load the module when the patch cannot be made.</summary>
    bool Required = false;
    /// <summary>Accept a method whose code other methods share. The patch then runs for all of them.</summary>
    bool AcceptShared = false;
    /// <summary>Never turn the patch off because it keeps failing. For a guard, which somebody could make fail on purpose.</summary>
    bool KeepOn = false;
    /// <summary>Finds the method itself, in place of Type and Method, for a name that changes between builds of the game. Returns
    /// its MethodInfo (IL2CPP::Module::Method::raw()), or null while it cannot be found.</summary>
    void* (*Find)() = nullptr;
};

/// <summary>The result of the patched method, as the last parameter of a Before or After patch. A method that returns something
/// needs it, because the patch has to hand the result on.</summary>
template <class R> class Result {
public:
    [[nodiscard]] R& operator*() noexcept { return value; }
    [[nodiscard]] R* operator->() noexcept { return &value; }
    Result& operator=(R replacement) { value = std::move(replacement); return *this; }
    R value{};
};

/// <summary>The game's own method inside a Replace patch.</summary>
template <class Signature> class Original;

namespace detail {

/// <summary>Plain bytes with the calling convention that the game uses for a struct.</summary>
template <std::size_t Size, std::size_t Align> struct Block { alignas(Align) unsigned char bytes[Size]; };

template <class T> concept GameReference = std::is_class_v<T> && sizeof(T) == sizeof(void*) && std::is_constructible_v<T, void*> &&
    requires(const T& object) { { object.raw() } -> std::convertible_to<void*>; };

// The game passes its values as plain data. A C++ class with constructors would travel in another way.
template <class T> struct Wire {
    static_assert(std::is_trivially_copyable_v<T> && std::is_standard_layout_v<T>, "a patch takes game objects, numbers, enums, pointers and plain structs");
    using Type = std::conditional_t<std::is_class_v<T>, Block<sizeof(T), alignof(T)>, T>;
    static constexpr uint32_t kShape = (std::is_class_v<T> ? unix_shape_block : std::is_floating_point_v<T> ? unix_shape_real
                                        : std::is_pointer_v<T> ? unix_shape_pointer : unix_shape_integer) << 24 | uint32_t(sizeof(T));
    static T In(const Type& wire) { return std::bit_cast<T>(wire); }
    static Type Out(const T& value) { return std::bit_cast<Type>(value); }
};
template <GameReference T> struct Wire<T> {
    using Type = void*;
    static constexpr uint32_t kShape = unix_shape_object << 24 | uint32_t(sizeof(void*));
    static T In(void* wire) { return T{ wire }; }
    static void* Out(const T& value) { return value.raw(); }
};
template <> struct Wire<void> {
    using Type = void;
    static constexpr uint32_t kShape = unix_shape_void << 24;
};

template <class T> using WireType = typename Wire<std::remove_cvref_t<T>>::Type;

struct PatchState {
    void*    original = nullptr;
    int32_t* active = nullptr;
    uint32_t id = 0;
    mutable std::atomic<bool> off{ false };     // the host has turned it off after too many failures
};

inline void PatchFailed(const PatchState& state, std::string_view what) { if (!g_d.patch_fault(g_self, state.id, Sv(what))) state.off = true; }

using PatchThunk = void (*)(void*);
inline bool RunPatchCxx(const PatchState& state, PatchThunk thunk, void* ud, const bool* passOn) {
    try { thunk(ud); return true; }
    catch (const std::exception& e) { if (*passOn) throw; PatchFailed(state, e.what()); }
    catch (...) { if (*passOn) throw; PatchFailed(state, "it threw an exception"); }
    return false;
}
/// <summary>Runs the module's function. Its faults and exceptions end here.</summary>
/// <param name="passOn">Set while an exception of the game's own method is on its way to the game.</param>
__declspec(noinline) inline bool RunPatch(const PatchState& state, PatchThunk thunk, void* ud, const bool* passOn) {
    __try { return RunPatchCxx(state, thunk, ud, passOn); }
    __except (GetExceptionCode() == 0xC0000005u || GetExceptionCode() == 0xC000001Du || GetExceptionCode() == 0xC0000094u) {
        PatchFailed(state, "it crashed");
        return false;
    }
}
inline constexpr bool kKeep = false;
template <class Fn> bool GuardPatch(const PatchState& state, Fn&& fn, const bool* passOn = &kKeep) {
    using F = std::remove_reference_t<Fn>;
    return RunPatch(state, [](void* ud) { (*static_cast<F*>(ud))(); }, const_cast<void*>(static_cast<const void*>(&fn)), passOn);
}

template <class T> struct ResultOf { using Type = void; };
template <class R> struct ResultOf<Result<R>&> { using Type = R; };

template <class... T> struct List {};
/// <summary>Splits the parameters into those of the game's method and a Result at the end.</summary>
template <class Done, class... Rest> struct Split;
template <class... D> struct Split<List<D...>> { using Args = List<D...>; using R = void; static constexpr bool kResult = false; };
template <class... D, class Last> struct Split<List<D...>, Last> {
    static constexpr bool kResult = !std::is_void_v<typename ResultOf<Last>::Type>;
    using Args = std::conditional_t<kResult, List<D...>, List<D..., Last>>;
    using R = typename ResultOf<Last>::Type;
};
template <class... D, class Next, class More, class... Rest> struct Split<List<D...>, Next, More, Rest...> : Split<List<D..., Next>, More, Rest...> {};

template <auto Fn, PatchKind Kind, class R, bool HasResult, class ArgList> struct Detour;

template <auto Fn, PatchKind Kind, class R, bool HasResult, class... A> struct Detour<Fn, Kind, R, HasResult, List<A...>> {
    using Native = WireType<R> (*)(WireType<A>..., void*);
    static inline PatchState state;
    static constexpr uint32_t kShape[] = { Wire<R>::kShape, Wire<std::remove_cvref_t<A>>::kShape... };

    struct Inside {
        ~Inside() { _InterlockedDecrement(reinterpret_cast<volatile long*>(state.active)); }
    };

    static WireType<R> Entry(WireType<A>... wire, void* method) {
        const Inside inside;
        std::tuple<std::remove_cvref_t<A>...> args{ Wire<std::remove_cvref_t<A>>::In(wire)... };
        const auto original = [&]() -> R {
            return std::apply([&](auto&... value) -> R {
                const auto code = reinterpret_cast<Native>(state.original);
                if constexpr (std::is_void_v<R>) code(Wire<std::remove_cvref_t<A>>::Out(value)..., method);
                else return Wire<R>::In(code(Wire<std::remove_cvref_t<A>>::Out(value)..., method));
            }, args);
        };
        const auto call = [&](auto&... extra) { return std::apply([&](auto&... value) { return Fn(value..., extra...); }, args); };

        if constexpr (std::is_void_v<R>) {
            if constexpr (Kind == PatchKind::After) original();
            bool go = true;
            GuardPatch(state, [&] { if constexpr (std::same_as<decltype(call()), bool>) go = call(); else call(); });
            if constexpr (Kind == PatchKind::Before) if (go) original();
        } else {
            Result<R> result;
            if constexpr (Kind == PatchKind::After) result.value = original();
            bool go = true;
            GuardPatch(state, [&] { if constexpr (std::same_as<decltype(call(result)), bool>) go = call(result); else call(result); });
            if constexpr (Kind == PatchKind::Before) if (go) return Wire<R>::Out(original());
            return Wire<R>::Out(result.value);
        }
    }
};

template <class Signature> struct OriginalOf;
template <class R, class... A> struct OriginalOf<Original<R(A...)>> {
    using Result = R;
    using Args = List<A...>;
    using Native = WireType<R> (*)(WireType<A>..., void*);
};

template <auto Fn, class R, class First, class... A> struct Detour<Fn, PatchKind::Replace, R, false, List<First, A...>> {
    static_assert(std::same_as<First, Original<R(std::remove_cvref_t<A>...)>>, "a Replace patch is: R F(Original<R(Self, Args...)> original, Self self, Args... args)");
    using Native = WireType<R> (*)(WireType<A>..., void*);
    static inline PatchState state;
    static constexpr uint32_t kShape[] = { Wire<R>::kShape, Wire<std::remove_cvref_t<A>>::kShape... };

    struct Inside {
        ~Inside() { _InterlockedDecrement(reinterpret_cast<volatile long*>(state.active)); }
    };

    static WireType<R> Entry(WireType<A>... wire, void* method) {
        const Inside inside;
        bool called = false, threw = false;
        const First original(state.original, method, &called, &threw);
        if constexpr (std::is_void_v<R>) {
            if (!GuardPatch(state, [&] { Fn(original, Wire<std::remove_cvref_t<A>>::In(wire)...); }, &threw) && !called)
                original(Wire<std::remove_cvref_t<A>>::In(wire)...);
        } else {
            std::optional<R> result;
            if (!GuardPatch(state, [&] { result.emplace(Fn(original, Wire<std::remove_cvref_t<A>>::In(wire)...)); }, &threw)) result.reset();
            if (!result) result.emplace(called ? R{} : original(Wire<std::remove_cvref_t<A>>::In(wire)...));
            return Wire<R>::Out(*result);
        }
    }
};

template <auto Fn, PatchKind Kind, class F = decltype(Fn)> struct PatchOf;
template <auto Fn, PatchKind Kind, class R, class... A> struct PatchOf<Fn, Kind, R (*)(A...)> {
    using Parts = Split<List<>, A...>;
    static_assert(Kind != PatchKind::Before || std::same_as<R, bool> || std::is_void_v<R>, "a Before patch returns bool, or void to always go on");
    static_assert(Kind != PatchKind::After || std::is_void_v<R>, "an After patch returns void: change the Result instead");
    using Type = Detour<Fn, Kind, typename Parts::R, Parts::kResult, typename Parts::Args>;
};
template <auto Fn, class R, class... A> struct PatchOf<Fn, PatchKind::Replace, R (*)(A...)> {
    using Type = Detour<Fn, PatchKind::Replace, R, false, List<A...>>;
};

enum class PatchResult : uint8_t { Off, On, Refused, NotFound };

template <auto Fn, PatchKind Kind> struct PatchSwitch {
    using D = typename PatchOf<Fn, Kind>::Type;
    static PatchResult On(const char* name, const PatchInfo& info) {
        UNIX_USE(patch, create);
        if (D::state.id) return PatchResult::Refused;    // one function patches one method
        unix_patch_desc desc{};
        desc.size = sizeof(desc);
        if (info.Find && !(desc.target = info.Find())) return PatchResult::NotFound;
        desc.name = Sv(name);
        desc.type = Sv(info.Type ? info.Type : "");
        desc.method = Sv(info.Method ? info.Method : "");
        desc.args = Sv(info.Args ? info.Args : "");
        desc.shape = D::kShape;
        desc.shape_count = static_cast<uint32_t>(std::size(D::kShape));
        desc.flags = (info.AcceptShared ? unix_patch_accept_shared : 0u) | (info.KeepOn ? unix_patch_keep_on : 0u);
        desc.detour = reinterpret_cast<void*>(&D::Entry);
        D::state.off = false;
        D::state.id = g_d.patch_create(g_self, &desc, &D::state.original, &D::state.active);
        return D::state.id ? PatchResult::On : PatchResult::Refused;
    }
    static void Off() {
        UNIX_USE(patch, remove);
        // The rest of the state stays: a call can still be inside.
        if (D::state.id) g_d.patch_remove(g_self, std::exchange(D::state.id, 0u));
    }
};

template <auto Fn, PatchKind Kind> class Patch final : public StartupItem {
public:
    Patch(const char* name, const PatchInfo& info) noexcept : m_name(name), m_info(info) {}
    bool Begin() override {
        const PatchResult made = PatchSwitch<Fn, Kind>::On(m_name, m_info);
        if (made == PatchResult::NotFound) Host::Get().Log().Error("the patch {} is off: its method was not found", m_name);
        return made == PatchResult::On || !m_info.Required;
    }
private:
    const char* m_name;
    PatchInfo   m_info;
};

}   // namespace detail

template <class R, class... A> class Original<R(A...)> {
public:
    Original(void* code, void* method, bool* called, bool* threw) noexcept : m_code(code), m_method(method), m_called(called), m_threw(threw) {}
    R operator()(A... args) const {
        *m_called = true;
        struct Watch {
            bool* threw;
            int   before = std::uncaught_exceptions();
            ~Watch() { *threw = std::uncaught_exceptions() > before; }
        } const watch{ m_threw };
        const auto code = reinterpret_cast<detail::WireType<R> (*)(detail::WireType<A>..., void*)>(m_code);
        if constexpr (std::is_void_v<R>) code(detail::Wire<A>::Out(args)..., m_method);
        else return detail::Wire<R>::In(code(detail::Wire<A>::Out(args)..., m_method));
    }
private:
    void* m_code;
    void* m_method;
    bool* m_called;
    bool* m_threw;
};

}   // namespace UNIx

/// <summary>Patches a method of the game with a free function, when the module loads:
/// UNIX_PATCH(NoShake, .Type = "VRC.SDKBase.VRC_Pickup", .Method = "GenerateHapticEvent"). The function's parameters have to fit
/// the method, `self` first unless it is static, or the patch stays off and the log shows both signatures. A parameter taken by
/// reference changes what the game's method receives. A patch that keeps failing is turned off. Namespace scope.</summary>
#define UNIX_PATCH(FUNCTION, ...)                                              \
    static ::UNIx::detail::Patch<&FUNCTION, ::UNIx::PatchInfo{ __VA_ARGS__ }.Kind> UNIX_CAT(ux_patch_, __COUNTER__){ #FUNCTION, ::UNIx::PatchInfo{ __VA_ARGS__ } }
