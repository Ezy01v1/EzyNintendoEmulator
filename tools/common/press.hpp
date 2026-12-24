#pragma once

// --press FIELD:NAME[+NAME...][:FIELDS] for the runners: buttons held for some fields.

#include <charconv>
#include <cstdint>
#include <optional>
#include <span>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace ezy::tools {

struct Press {
    int from = 0, fields = 6;
    std::uint32_t buttons = 0;
};

using ButtonName = std::pair<std::string_view, std::uint32_t>;

inline std::optional<int> parse_field(std::string_view text) {
    int value = 0;
    const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
    if (text.empty() || error != std::errc{} || end != text.data() + text.size() || value < 0) return std::nullopt;
    return value;
}

inline std::optional<Press> parse_press(std::string_view text, std::span<const ButtonName> names) {
    Press press;
    const auto colon = text.find(':');
    if (colon == std::string_view::npos) return std::nullopt;
    const auto from = parse_field(text.substr(0, colon));
    if (!from) return std::nullopt;
    press.from = *from;
    text.remove_prefix(colon + 1);
    if (const auto more = text.find(':'); more != std::string_view::npos) {
        const auto fields = parse_field(text.substr(more + 1));
        if (!fields) return std::nullopt;
        press.fields = *fields;
        text = text.substr(0, more);
    }
    for (;;) {
        const auto plus = text.find('+');
        bool known = false;
        for (const auto& [name, bit] : names) {
            if (name == text.substr(0, plus)) press.buttons |= bit, known = true;
        }
        if (!known) return std::nullopt;
        if (plus == std::string_view::npos) return press;
        text.remove_prefix(plus + 1);
    }
}

// Everything held in `field`.
inline std::uint32_t held(std::span<const Press> presses, int field) {
    std::uint32_t buttons = 0;
    for (const Press& press : presses) {
        if (field >= press.from && field < press.from + press.fields) buttons |= press.buttons;
    }
    return buttons;
}

}  // namespace ezy::tools
