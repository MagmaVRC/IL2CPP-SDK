#pragma once
#ifndef UNIX_USE
#  error "<unix/kit.hpp> is included by <unix/module.hpp>; include that instead"
#endif

namespace UNIx {

class Feature;

/// <summary>The value a control shows and changes: a variable of yours, a UNIX_SETTING, or two functions. It must outlive the page.</summary>
template <class T> class Bind {
public:
    Bind(T* value) : m_get([value] { return *value; }), m_set([value](T now) { *value = std::move(now); }) {}
    Bind(Setting<T>& setting) : m_get([s = &setting] { return s->Get(); }), m_set([s = &setting](T now) { s->Set(std::move(now)); }) {}
    /// <summary>A number or enum of another type.</summary>
    template <class U> requires (!std::same_as<U, T> && std::is_arithmetic_v<T> && (std::is_arithmetic_v<U> || std::is_enum_v<U>))
    Bind(U* value) : m_get([value] { return static_cast<T>(*value); }), m_set([value](T now) { *value = To<U>(now); }) {}
    template <class U> requires (!std::same_as<U, T> && std::is_arithmetic_v<T> && (std::is_arithmetic_v<U> || std::is_enum_v<U>))
    Bind(Setting<U>& setting) : m_get([s = &setting] { return static_cast<T>(s->Get()); }), m_set([s = &setting](T now) { s->Set(To<U>(now)); }) {}
    template <class G, class S> requires (std::is_invocable_r_v<T, G&> && std::is_invocable_v<S&, T>)
    Bind(G get, S set) : m_get(std::move(get)), m_set(std::move(set)) {}

    [[nodiscard]] T Get() const { return m_get(); }
    void Set(T value) const { m_set(std::move(value)); }
private:
    template <class U> static U To(T value) {
        if constexpr (std::is_floating_point_v<T> && !std::is_floating_point_v<U>) return static_cast<U>(std::lround(value));
        else return static_cast<U>(value);
    }
    std::function<T()>     m_get;
    std::function<void(T)> m_set;
};

/// <summary>Options of UICard::AddFeature.</summary>
struct FeatureTile {
    Sprite Icon = Sprite::Bundle_PuzzlePiece;
    /// <summary>A short text under the name. Without it the tile says on or off.</summary>
    std::function<std::string()> Text{};
    /// <summary>Why it cannot be used now. An empty text means that it can.</summary>
    std::function<std::string()> Blocked{};
};
/// <summary>Range and look of a slider on a card.</summary>
struct SliderLook {
    float Min = 0, Max = 1;
    /// <summary>std::format text for the value, such as "{:.1f} m".</summary>
    std::string_view Format = "{:.1f}";
    /// <summary>Above 1 the low end of the track gets finer steps.</summary>
    float Curve = 1;
};
struct ButtonLook {
    Sprite Icon = Sprite::Bundle_HandPointing;
    /// <summary>Red, for something that cannot be undone.</summary>
    bool Danger = false;
};
/// <summary>One line of UICard::SetRows.</summary>
struct CardRow {
    std::string Name, Detail;
    /// <summary>Address of a picture. With a picture or Buttons the row looks like a person.</summary>
    std::string Picture{};
    /// <summary>Up to four small buttons.</summary>
    std::vector<std::string> Buttons{};
    /// <summary>Colour of the name. Without opacity it keeps its normal colour.</summary>
    Color Tint{ 0, 0, 0, 0 };
};

namespace detail {

template <std::size_t N> void CopyText(char (&to)[N], std::string_view text) noexcept {
    std::size_t size = (std::min)(text.size(), N - 1);
    while (size && size < text.size() && (static_cast<unsigned char>(text[size]) & 0xC0) == 0x80) --size;       // never half a letter
    if (size) std::memcpy(to, text.data(), size);
    to[size] = '\0';
}

using KitFn = std::function<void(unix_kit_state&)>;

inline void UNIX_CC TrampKit(void* ud, unix_kit_state* state) {
    auto* node = static_cast<Node*>(ud);
    if (!node || !state) return;
    if (state->op == unix_kit_released) { ForgetNode(node); return; }
    NodeScope scope(node);
    if (scope && node->fn) node->fn(state);
}
[[nodiscard]] inline Node* NodeForKit(KitFn fn) {
    return AllocNode([fn = std::move(fn)](const void* state) { fn(*static_cast<unix_kit_state*>(const_cast<void*>(state))); });
}

inline unix_kit_part PartOf(unix_kit_kind kind, std::string_view label) {
    unix_kit_part part{};
    part.size = sizeof(part);
    part.kind = kind;
    part.label = Sv(label);
    return part;
}
inline unix_icon IconOf(Sprite sprite) {
    unix_icon icon{};
    icon.kind = unix_icon_vrc_id;
    icon.vrc_id = static_cast<int32_t>(sprite);
    return icon;
}
template <class = void> uint32_t AddKitPart(uint32_t parent, const unix_kit_part& part, KitFn fn) {
    UNIX_USE(kit, add_part);
    if (!parent) return 0;
    Node* node = fn ? NodeForKit(std::move(fn)) : nullptr;
    const uint32_t id = g_d.kit_add_part(g_self, parent, &part, node ? &TrampKit : nullptr, node);
    if (!id && node) FreeNode(node);
    return id;
}

}   // namespace detail

/// <summary>A tab, card or part of a page of cards. Copies name the same one.</summary>
class CardItem {
public:
    CardItem() = default;
    explicit CardItem(uint32_t id) noexcept : m_id(id) {}
    [[nodiscard]] explicit operator bool() const noexcept { return m_id != 0; }
    /// <summary>Changes the label, or the title of a card. `note` is the note of a card and the text of a value.</summary>
    template <class = void> void SetText(std::string_view label, std::string_view note = "") const {
        UNIX_USE(kit, set_text);
        (void)detail::g_d.kit_set_text(detail::g_self, m_id, Sv(label), Sv(note));
    }
    template <class = void> void SetVisible(bool visible) const {
        UNIX_USE(kit, set_visible);
        (void)detail::g_d.kit_set_visible(detail::g_self, m_id, visible);
    }
    /// <summary>Takes it off the page with everything in it.</summary>
    template <class = void> void Remove() {
        UNIX_USE(kit, remove);
        (void)detail::g_d.kit_remove(detail::g_self, std::exchange(m_id, 0));
    }
protected:
    uint32_t m_id = 0;
};

/// <summary>What takes switches, sliders and choices: a card, or the settings behind the arrow of a feature.</summary>
class CardControls : public CardItem {
public:
    using CardItem::CardItem;
    template <class = void> CardItem AddSwitch(std::string_view label, Bind<bool> value) {
        return CardItem(detail::AddKitPart(m_id, detail::PartOf(unix_kit_switch, label), [value](unix_kit_state& state) {
            if (state.op == unix_kit_change) value.Set(state.on);
            else state.on = value.Get();
        }));
    }
    template <class = void> CardItem AddSlider(std::string_view label, Bind<float> value, const SliderLook& look = {}) {
        unix_kit_part part = detail::PartOf(unix_kit_slider, label);
        part.min = look.Min;
        part.max = look.Max;
        part.curve = look.Curve;
        part.format = Sv(look.Format);
        return CardItem(detail::AddKitPart(m_id, part, [value](unix_kit_state& state) {
            if (state.op == unix_kit_change) value.Set(state.number);
            else state.number = value.Get();
        }));
    }
    /// <param name="options">The names of 0, 1, 2 and so on.</param>
    template <class = void> CardItem AddChoice(std::string_view label, Bind<int32_t> value, std::span<const char* const> options) {
        const std::vector<unix_str> names = detail::StrList(options);
        unix_kit_part part = detail::PartOf(unix_kit_choice, label);
        part.options = names.data();
        part.option_count = static_cast<uint32_t>(names.size());
        return CardItem(detail::AddKitPart(m_id, part, [value](unix_kit_state& state) {
            if (state.op == unix_kit_change) value.Set(state.choice);
            else state.choice = value.Get();
        }));
    }
    template <class = void> CardItem AddChoice(std::string_view label, Bind<int32_t> value, std::initializer_list<const char*> options) {
        return AddChoice(label, std::move(value), std::span<const char* const>(options.begin(), options.size()));
    }
    /// <summary>A row that opens something.</summary>
    template <class = void> CardItem AddLink(std::string_view label, std::function<void()> onPress) {
        return CardItem(detail::AddKitPart(m_id, detail::PartOf(unix_kit_link, label), [onPress = std::move(onPress)](unix_kit_state& state) {
            if (state.op == unix_kit_pressed && onPress) onPress();
        }));
    }
    /// <summary>The control that fits a UNIX_SETTING, with its label and range.</summary>
    template <class T> CardItem AddSetting(Setting<T>& setting) {
        const SettingInfo& info = setting.Info();
        if constexpr (std::same_as<T, bool>) return AddSwitch(setting.Label(), setting);
        else if constexpr (std::is_enum_v<T> || std::is_arithmetic_v<T>) {
            std::size_t count = 0;
            while (count < info.Options.size() && info.Options[count]) ++count;
            if (count) return AddChoice(setting.Label(), setting, std::span<const char* const>(info.Options.data(), count));
            static_assert(!std::is_enum_v<T> || sizeof(T) <= sizeof(int32_t), "an enum setting has at most 32 bits");
            SliderLook look{ static_cast<float>(info.Min), static_cast<float>(info.Max > info.Min ? info.Max : info.Min + 1) };
            look.Format = info.Format ? info.Format : std::is_floating_point_v<T> ? "{:.1f}" : "{:.0f}";
            return AddSlider(setting.Label(), setting, look);
        } else static_assert(::UNIx::abi::unix_always_false<T>, "there is no control for a setting of this type here; a Color goes on a card with AddColor");
    }
};

/// <summary>A tile that switches something on and off. Controls that you add to it open from its arrow.</summary>
class UIFeature : public CardControls {
public:
    using CardControls::CardControls;
};

/// <summary>A card of a page, see UISurface::AddCard. Features stand in three columns, other parts in two, in the order you add them.</summary>
class UICard : public CardControls {
public:
    using CardControls::CardControls;

    template <class = void> UIFeature AddFeature(std::string_view label, Bind<bool> on, FeatureTile look = {}) {
        unix_kit_part part = detail::PartOf(unix_kit_feature, label);
        part.icon = detail::IconOf(look.Icon);
        return UIFeature(detail::AddKitPart(m_id, part, [on = std::move(on), look = std::move(look)](unix_kit_state& state) {
            if (state.op == unix_kit_change) { on.Set(state.on); return; }
            state.on = on.Get();
            if (look.Text) detail::CopyText(state.text, look.Text());
            if (look.Blocked) detail::CopyText(state.blocked, look.Blocked());
        }));
    }
    /// <summary>A tile for a Feature, with its name. It switches SetOn. Needs unix/feature.hpp.</summary>
    template <class = void> UIFeature AddFeature(Feature& feature, FeatureTile look = {});

    template <class = void> CardItem AddButton(std::string_view label, std::function<void()> onPress, const ButtonLook& look = {}) {
        unix_kit_part part = detail::PartOf(unix_kit_button, label);
        part.icon = detail::IconOf(look.Icon);
        if (look.Danger) part.flags |= unix_kit_danger;
        return CardItem(detail::AddKitPart(m_id, part, [onPress = std::move(onPress)](unix_kit_state& state) {
            if (state.op == unix_kit_pressed && onPress) onPress();
        }));
    }
    /// <summary>A label with a text that is read whenever the page is refreshed.</summary>
    /// <param name="onPress">Makes the text a button.</param>
    template <class = void> CardItem AddValue(std::string_view label, std::function<std::string()> text, std::function<void()> onPress = {}) {
        unix_kit_part part = detail::PartOf(unix_kit_value, label);
        if (onPress) part.flags |= unix_kit_press;
        return CardItem(detail::AddKitPart(m_id, part, [text = std::move(text), onPress = std::move(onPress)](unix_kit_state& state) {
            if (state.op == unix_kit_pressed) { if (onPress) onPress(); }
            else if (text) detail::CopyText(state.text, text());
        }));
    }
    /// <summary>A label with a fixed text. SetText changes it.</summary>
    template <class = void> CardItem AddValue(std::string_view label, std::string_view text) {
        unix_kit_part part = detail::PartOf(unix_kit_value, label);
        part.detail = Sv(text);
        return CardItem(detail::AddKitPart(m_id, part, {}));
    }
    template <class = void> CardItem AddNote(std::string_view text) { return CardItem(detail::AddKitPart(m_id, detail::PartOf(unix_kit_note, text), {})); }
    /// <summary>A small tile with a number or short text over its name. The tiles of a card stand at its top.</summary>
    template <class = void> CardItem AddStat(std::string_view label, std::function<std::string()> text) {
        return CardItem(detail::AddKitPart(m_id, detail::PartOf(unix_kit_stat, label), [text = std::move(text)](unix_kit_state& state) {
            if (state.op == unix_kit_read && text) detail::CopyText(state.text, text());
        }));
    }
    template <class = void> CardItem AddColor(std::string_view label, Bind<Color> value) {
        return CardItem(detail::AddKitPart(m_id, detail::PartOf(unix_kit_color, label), [value](unix_kit_state& state) {
            if (state.op == unix_kit_change) value.Set(Color{ state.color.r, state.color.g, state.color.b, state.color.a });
            else { const Color now = value.Get(); state.color = { now.r, now.g, now.b, now.a }; }
        }));
    }
    /// <summary>Shows a list, in place of the last one that you gave. It stands under the other parts. The same rows again cost
    /// little, so you can call it whenever something may have changed.</summary>
    /// <param name="onPress">Gets the index of the row and of its button, or -1 for the row itself.</param>
    template <class = void> void SetRows(const std::vector<CardRow>& rows, std::function<void(std::size_t row, int button)> onPress = {}) {
        UNIX_USE(kit, set_rows);
        if (!m_id) return;
        std::vector<std::vector<unix_str>> buttons(rows.size());
        std::vector<unix_kit_part> parts;
        parts.reserve(rows.size());
        for (std::size_t i = 0; i < rows.size(); ++i) {
            const CardRow& row = rows[i];
            const bool person = !row.Picture.empty() || !row.Buttons.empty() || row.Tint.a > 0;
            unix_kit_part part = detail::PartOf(person ? unix_kit_person : unix_kit_value, row.Name);
            part.detail = Sv(row.Detail);
            part.picture = Sv(row.Picture);
            part.color = { row.Tint.r, row.Tint.g, row.Tint.b, row.Tint.a };
            if (onPress) part.flags |= unix_kit_press;
            for (const std::string& button : row.Buttons) buttons[i].push_back(Sv(button));
            part.options = buttons[i].data();
            part.option_count = static_cast<uint32_t>(buttons[i].size());
            parts.push_back(part);
        }
        detail::Node* node = onPress && !rows.empty() ? detail::NodeForKit([onPress = std::move(onPress)](unix_kit_state& state) {
            if (state.op == unix_kit_pressed) onPress(state.row, state.choice);
        }) : nullptr;
        if (detail::g_d.kit_set_rows(detail::g_self, m_id, parts.data(), static_cast<uint32_t>(parts.size()), sizeof(unix_kit_part),
                                     node ? &detail::TrampKit : nullptr, node) != unix_ok && node) detail::FreeNode(node);
    }
};

/// <summary>A tab of a page, see UISurface::AddTab. With one tab the page shows no tab strip.</summary>
class UITab : public CardItem {
public:
    using CardItem::CardItem;
    /// <param name="note">A line under the title.</param>
    template <class = void> UICard AddCard(std::string_view title, std::string_view note = "") { return Make(title, note, 0); }
    /// <summary>A card on an amber background.</summary>
    template <class = void> UICard AddWarning(std::string_view title, std::string_view note = "") { return Make(title, note, unix_kit_warn); }
    /// <summary>Brings the tab to the front of its page.</summary>
    template <class = void> void Show() const {
        UNIX_USE(kit, show_tab);
        (void)detail::g_d.kit_show_tab(detail::g_self, m_id);
    }
private:
    template <class = void> UICard Make(std::string_view title, std::string_view note, uint32_t flags) {
        UNIX_USE(kit, add_card);
        if (!m_id) return {};
        const unix_kit_card card{ sizeof(unix_kit_card), flags, Sv(title), Sv(note) };
        return UICard(detail::g_d.kit_add_card(detail::g_self, m_id, &card));
    }
};

template <class> UITab UISurface::AddTab(std::string_view label, Sprite icon) {
    UNIX_USE(kit, add_tab);
    const unix_kit_tab tab{ sizeof(unix_kit_tab), 0, Sv(label), detail::IconOf(icon) };
    return UITab(detail::g_d.kit_add_tab(detail::g_self, m_handle, &tab));
}
template <class> UICard UISurface::AddCard(std::string_view title, std::string_view note) {
    UNIX_USE(kit, add_tab);
    const unix_kit_tab tab{ sizeof(unix_kit_tab), unix_kit_main, Sv("General"), detail::IconOf(Sprite::Bundle_PuzzlePiece) };
    return UITab(detail::g_d.kit_add_tab(detail::g_self, m_handle, &tab)).AddCard(title, note);
}
template <class> void UISurface::Refresh() {
    UNIX_USE(kit, refresh);
    (void)detail::g_d.kit_refresh(detail::g_self, m_handle);
}

}   // namespace UNIx
