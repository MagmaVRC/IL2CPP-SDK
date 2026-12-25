#pragma once
#ifndef UNIX_USE
#  error "<unix/command.hpp> is included by <unix/module.hpp>; include that instead"
#endif

#include <charconv>

namespace UNIx {

/// <summary>What UNIX_COMMAND says about a console command.</summary>
struct CommandInfo {
    /// <summary>The word to type. Without one it is the name of the function.</summary>
    const char* Name = nullptr;
    const char* Help = nullptr;
};

namespace detail {

template <class T> struct IsOptional : std::false_type {};
template <class T> struct IsOptional<std::optional<T>> : std::true_type { using Value = T; };

template <class T> constexpr const char* ArgumentName() {
    if constexpr (std::same_as<T, bool>) return "on|off";
    else if constexpr (std::is_integral_v<T>) return "whole number";
    else if constexpr (std::is_floating_point_v<T>) return "number";
    else return "text";
}

template <class T> [[nodiscard]] bool ParseArgument(std::string_view text, T& out) {
    if constexpr (std::same_as<T, bool>) {
        if (text == "on" || text == "true" || text == "1" || text == "yes") { out = true; return true; }
        if (text == "off" || text == "false" || text == "0" || text == "no") { out = false; return true; }
        return false;
    } else if constexpr (std::is_arithmetic_v<T>) {
        const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), out);
        return error == std::errc{} && end == text.data() + text.size();
    } else {
        static_assert(std::is_constructible_v<T, std::string_view>, "a command takes bool, numbers, std::string and std::optional of these");
        out = T(text);
        return true;
    }
}

template <class... A> struct CommandCall {
    using Values = std::tuple<std::remove_cvref_t<A>...>;
    static constexpr std::size_t kCount = sizeof...(A);

    static std::string Usage(std::string_view name) {
        std::string text(name);
        ([&] {
            using V = std::remove_cvref_t<A>;
            if constexpr (IsOptional<V>::value) text += std::string(" [") + ArgumentName<typename IsOptional<V>::Value>() + "]";
            else text += std::string(" <") + ArgumentName<V>() + ">";
        }(), ...);
        return text;
    }
    template <std::size_t I> static bool Read(const CommandEvent& ev, Values& values) {
        using V = std::tuple_element_t<I, Values>;
        V& value = std::get<I>(values);
        if (I >= ev.argc) return IsOptional<V>::value;
        std::string_view text = View(ev.argv[I]);
        if constexpr (IsOptional<V>::value) return ParseArgument(text, value.emplace());
        else return ParseArgument(text, value);
    }
    static bool Read(const CommandEvent& ev, Values& values) {
        if (ev.argc > kCount) return false;
        return [&]<std::size_t... I>(std::index_sequence<I...>) { return (Read<I>(ev, values) && ...); }(std::index_sequence_for<A...>{});
    }
};

template <auto Fn, class F = decltype(Fn)> struct CommandOf;
template <auto Fn, class R, class... A> struct CommandOf<Fn, R (*)(A...)> {
    static std::string Usage(std::string_view name) { return CommandCall<A...>::Usage(name); }
    static void Run(std::string_view name, const CommandEvent& ev) {
        if constexpr (std::same_as<void(A...), void(const CommandEvent&)>) {
            Fn(ev);
        } else {
            typename CommandCall<A...>::Values values{};
            if (CommandCall<A...>::Read(ev, values)) std::apply(Fn, std::move(values));
            else Host::Get().Console().Write("Usage: " + Usage(name) + "\n");
        }
    }
};

template <auto Fn> class Command final : public StartupItem {
public:
    Command(const char* function, const CommandInfo& info) : m_name(info.Name ? info.Name : function), m_help(info.Help ? info.Help : "") {}
    bool Begin() override {
        std::string help = m_help;
        if constexpr (!std::same_as<decltype(Fn), void (*)(const CommandEvent&)>) help += (help.empty() ? "" : "  ") + CommandOf<Fn>::Usage(m_name);
        m_subscription = Host::Get().Console().RegisterCommand(m_name, help, [name = m_name](const CommandEvent& ev) { CommandOf<Fn>::Run(name, ev); });
        if (!m_subscription) Host::Get().Log().Warn("the command '{}' was refused: the name is taken", m_name);
        return true;
    }
private:
    std::string  m_name, m_help;
    Subscription m_subscription;
};

}   // namespace detail
}   // namespace UNIx

/// <summary>Makes a free function a console command: UNIX_COMMAND(Greet, .Help = "Says hello"). Its parameters are read from the
/// line: bool, numbers, std::string, and std::optional of these at the end. Namespace scope.</summary>
#define UNIX_COMMAND(FUNCTION, ...)                                            \
    static ::UNIx::detail::Command<&FUNCTION> UNIX_CAT(ux_cmd_, __COUNTER__){ #FUNCTION, ::UNIx::CommandInfo{ __VA_ARGS__ } }
