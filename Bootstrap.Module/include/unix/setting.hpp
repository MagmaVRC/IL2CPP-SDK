#pragma once
#ifndef UNIX_USE
#  error "<unix/setting.hpp> is included by <unix/module.hpp>; include that instead"
#endif

#include <cmath>
#include <limits>

namespace UNIx {

/// <summary>What UNIX_SETTING says about a value. Everything is optional.</summary>
struct SettingInfo {
    /// <summary>Text of its control. Without one the control shows the name.</summary>
    const char* Label = nullptr;
    const char* Tooltip = nullptr;
    /// <summary>Config key, when it must differ from the name.</summary>
    const char* Key = nullptr;
    /// <summary>Range of a number. Equal values mean no range.</summary>
    double Min = 0, Max = 0;
    /// <summary>A number snaps to multiples of this, counted from Min.</summary>
    double Step = 0;
    /// <summary>How the slider prints the value, for example "{:.1f} m".</summary>
    const char* Format = nullptr;
    /// <summary>Names of the choices of an int32_t or enum that counts from 0.</summary>
    std::array<const char*, 16> Options{};
};

namespace detail {

class SettingBase {
public:
    SettingBase(const SettingBase&) = delete;
    SettingBase& operator=(const SettingBase&) = delete;
    /// <summary>Reads the stored value. The SDK calls it once the module is bound.</summary>
    virtual void Load() = 0;
protected:
    SettingBase() = default;
    ~SettingBase() { RemoveSetting(this); }
    /// <summary>Loads now, or when the module is bound.</summary>
    void Register() { AddSetting(this); }
private:
    static void AddSetting(SettingBase* setting);
    static void RemoveSetting(SettingBase* setting) noexcept;
};

}   // namespace detail

/// <summary>A value that is stored in the module's config. Declare it with UNIX_SETTING. Unity main thread only.</summary>
template <class T> class Setting final : public detail::SettingBase {
    static_assert(ConfigScalar<T> || std::is_enum_v<T>, "a setting is bool, a number, an enum, std::string, Color or a vector");
public:
    Setting(const SettingInfo& info, const char* name, T fallback)
        : m_info(info), m_key(info.Key ? info.Key : name), m_label(info.Label ? info.Label : name),
          m_default(std::move(fallback)) {
        m_value = m_default = Fit(m_default);
        Register();
    }
    [[nodiscard]] const T& Get() const noexcept { return m_value; }
    operator const T&() const noexcept { return m_value; }
    // Numbers compare through the conversion above. The others need this.
    friend bool operator==(const Setting& setting, const T& value) requires (!std::is_arithmetic_v<T>) { return Same(setting.m_value, value); }
    /// <summary>Changes the value, saves it and tells OnChange.</summary>
    void Set(T value) {
        value = Fit(std::move(value));
        if (Same(value, m_stored)) { m_value = std::move(value); return; }
        m_value = value;
        m_stored = std::move(value);
        Store();
        if (m_changed) m_changed(m_value);
    }
    Setting& operator=(T value) { Set(std::move(value)); return *this; }
    void Reset() { Set(m_default); }
    [[nodiscard]] const T& Default() const noexcept { return m_default; }
    /// <summary>Called after every change, by code or by its control.</summary>
    void OnChange(std::function<void(const T&)> fn) { m_changed = std::move(fn); }

    [[nodiscard]] const SettingInfo& Info() const noexcept { return m_info; }
    [[nodiscard]] const char* Key() const noexcept { return m_key; }
    [[nodiscard]] const char* Label() const noexcept { return m_label; }
    /// <summary>For the SDK: the value itself, which a control shows and writes.</summary>
    [[nodiscard]] T* Storage() noexcept { return &m_value; }

    void Load() override {
        if constexpr (std::is_enum_v<T>)
            m_value = Fit(static_cast<T>(Host::Get().Config().template Get<int32_t>(m_key, static_cast<int32_t>(m_default))));
        else
            m_value = Fit(Host::Get().Config().template Get<T>(m_key, m_default));
        m_stored = m_value;
    }

private:
    [[nodiscard]] static bool Same(const T& a, const T& b) {
        if constexpr (std::is_arithmetic_v<T> || std::is_enum_v<T> || std::same_as<T, std::string>) return a == b;
        else return std::memcmp(&a, &b, sizeof(T)) == 0;
    }
    [[nodiscard]] T Fit(T value) const {
        if constexpr (std::is_arithmetic_v<T> && !std::same_as<T, bool>) {
            double v = static_cast<double>(value);
            if constexpr (std::is_floating_point_v<T>) if (!std::isfinite(v)) return m_default;
            if (m_info.Step > 0) v = m_info.Min + std::round((v - m_info.Min) / m_info.Step) * m_info.Step;
            if (m_info.Min < m_info.Max) v = v < m_info.Min ? m_info.Min : v > m_info.Max ? m_info.Max : v;
            // Without a rule the value itself: a large int64_t does not survive the way through double.
            if (m_info.Step > 0 || m_info.Min < m_info.Max) return static_cast<T>(std::is_integral_v<T> ? std::round(v) : v);
        }
        return value;
    }
    void Store() {
        UNIX_USE(config, save_soon);
        if constexpr (std::is_enum_v<T>) Host::Get().Config().template Set<int32_t>(m_key, static_cast<int32_t>(m_value));
        else Host::Get().Config().template Set<T>(m_key, m_value);
        detail::g_d.config_save_soon(detail::g_self);
    }

    const SettingInfo&             m_info;
    const char*                    m_key;
    const char*                    m_label;
    T                              m_value{};
    T                              m_default{};
    T                              m_stored{};
    std::function<void(const T&)>  m_changed;
};

namespace detail {

template <class T> void AddSettingTo(unix_handle parent, Setting<T>& setting) {
    const SettingInfo& info = setting.Info();
    const std::string_view label = setting.Label(), tooltip = info.Tooltip ? info.Tooltip : "";
    Setting<T>* const target = &setting;
    if constexpr (std::same_as<T, bool>) {
        UNIX_USE(menu, add_toggle);
        ToggleDesc desc;
        desc.Tooltip = tooltip;
        desc.OnChange = [target](bool on) { target->Set(on); };
        AddToggleTo(parent, label, false, target->Storage(), desc);
    } else if constexpr (std::is_enum_v<T> || std::same_as<T, int32_t>) {
        std::size_t count = 0;
        while (count < info.Options.size() && info.Options[count]) ++count;
        if (count || std::is_enum_v<T>) {
            UNIX_USE(menu, add_enum);
            EnumDesc desc;
            desc.Options = std::span<const char* const>(info.Options.data(), count);
            desc.Tooltip = tooltip;
            desc.OnChange = [target](int32_t index) { target->Set(static_cast<T>(index)); };
            int32_t* bound = nullptr;
            if constexpr (sizeof(T) == sizeof(int32_t)) bound = reinterpret_cast<int32_t*>(target->Storage());
            desc.Value = static_cast<int32_t>(target->Get());
            AddEnumTo(parent, label, bound, desc);
            return;
        }
        UNIX_USE(menu, add_slider);
        SliderDesc desc;
        desc.Min = static_cast<float>(info.Min);
        desc.Max = static_cast<float>(info.Max > info.Min ? info.Max : info.Min + 100);
        desc.Value = static_cast<float>(target->Get());
        desc.Format = info.Format ? info.Format : "{:.0f}";
        desc.Tooltip = tooltip;
        desc.OnChange = [target](float value) { target->Set(static_cast<T>(std::lround(value))); };
        AddSliderTo(parent, label, nullptr, desc);
    } else if constexpr (std::same_as<T, float>) {
        UNIX_USE(menu, add_slider);
        SliderDesc desc;
        desc.Min = static_cast<float>(info.Min);
        desc.Max = static_cast<float>(info.Max > info.Min ? info.Max : info.Min + 1);
        if (info.Format) desc.Format = info.Format;
        desc.Tooltip = tooltip;
        desc.OnChange = [target](float value) { target->Set(value); };
        AddSliderTo(parent, label, target->Storage(), desc);
    } else if constexpr (std::same_as<T, std::string>) {
        UNIX_USE(menu, add_text_input);
        TextInputDesc desc;
        desc.Value = target->Get();
        desc.Tooltip = tooltip;
        desc.OnChange = [target](std::string_view text) { target->Set(std::string(text)); };
        AddTextInputTo(parent, label, desc);
    } else {
        static_assert(::UNIx::abi::unix_always_false<T>, "the menu has no control for a setting of this type: build one and call Set from it");
    }
}

}   // namespace detail

template <class T> void UISurface::AddSetting(Setting<T>& setting) { detail::AddSettingTo(m_handle, setting); }
template <class T> void UIFoldout::AddSetting(Setting<T>& setting) { detail::AddSettingTo(m_handle, setting); }

}   // namespace UNIx

/// <summary>Declares a stored value inside a class: UNIX_SETTING(float, Size, 1.5f, .Min = 0.5, .Max = 3). It reads and assigns
/// like a float, saves itself, and page.AddSetting(Size) makes its control. The name is the config key.</summary>
#define UNIX_SETTING(TYPE, NAME, DEFAULT, ...)                                 \
    static constexpr ::UNIx::SettingInfo NAME##Info{ __VA_ARGS__ };            \
    ::UNIx::Setting<TYPE> NAME{ NAME##Info, #NAME, DEFAULT }
