#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <string_view>

namespace action75 {
struct ScanKey {
    std::string_view code;
    std::uint16_t usage = 0;
};
namespace scan_detail {
struct ScanEntry { std::uint16_t scan; const char* code; std::uint16_t usage; };
inline constexpr ScanEntry normal[] = {
    {1,"Escape",41},{2,"Digit1",30},{3,"Digit2",31},{4,"Digit3",32},{5,"Digit4",33},
    {6,"Digit5",34},{7,"Digit6",35},{8,"Digit7",36},{9,"Digit8",37},{10,"Digit9",38},
    {11,"Digit0",39},{12,"Minus",45},{13,"Equal",46},{14,"Backspace",42},{15,"Tab",43},
    {16,"KeyQ",20},{17,"KeyW",26},{18,"KeyE",8},{19,"KeyR",21},{20,"KeyT",23},
    {21,"KeyY",28},{22,"KeyU",24},{23,"KeyI",12},{24,"KeyO",18},{25,"KeyP",19},
    {26,"BracketLeft",47},{27,"BracketRight",48},{28,"Enter",40},{29,"ControlLeft",224},
    {30,"KeyA",4},{31,"KeyS",22},{32,"KeyD",7},{33,"KeyF",9},{34,"KeyG",10},
    {35,"KeyH",11},{36,"KeyJ",13},{37,"KeyK",14},{38,"KeyL",15},{39,"Semicolon",51},
    {40,"Quote",52},{41,"Backquote",53},{42,"ShiftLeft",225},{43,"Backslash",49},
    {44,"KeyZ",29},{45,"KeyX",27},{46,"KeyC",6},{47,"KeyV",25},{48,"KeyB",5},
    {49,"KeyN",17},{50,"KeyM",16},{51,"Comma",54},{52,"Period",55},{53,"Slash",56},
    {54,"ShiftRight",229},{55,"NumpadMultiply",85},{56,"AltLeft",226},{57,"Space",44},
    {58,"CapsLock",57},{59,"F1",58},{60,"F2",59},{61,"F3",60},{62,"F4",61},{63,"F5",62},
    {64,"F6",63},{65,"F7",64},{66,"F8",65},{67,"F9",66},{68,"F10",67},{69,"NumLock",83},
    {70,"ScrollLock",71},{71,"Numpad7",95},{72,"Numpad8",96},{73,"Numpad9",97},
    {74,"NumpadSubtract",86},{75,"Numpad4",92},{76,"Numpad5",93},{77,"Numpad6",94},
    {78,"NumpadAdd",87},{79,"Numpad1",89},{80,"Numpad2",90},{81,"Numpad3",91},
    {82,"Numpad0",98},{83,"NumpadDecimal",99},{86,"IntlBackslash",100},{87,"F11",68},{88,"F12",69}
};
inline constexpr ScanEntry extended[] = {
    {28,"NumpadEnter",88},{29,"ControlRight",228},{53,"NumpadDivide",84},
    {55,"PrintScreen",70},{56,"AltRight",230},{71,"Home",74},{72,"ArrowUp",82},
    {73,"PageUp",75},{75,"ArrowLeft",80},{77,"ArrowRight",79},{79,"End",77},
    {80,"ArrowDown",81},{81,"PageDown",78},{82,"Insert",73},{83,"Delete",76},
    {91,"MetaLeft",227},{92,"MetaRight",231},{93,"ContextMenu",101}
};

// Build a fixed lookup at compile time. Holes and out-of-range scans remain
// invalid; the mapping names refer only to static string literals.
template <std::size_t N>
constexpr auto indexed(const ScanEntry (&entries)[N]) noexcept {
    std::array<ScanKey, 128> result{};
    for (const auto& entry : entries)
        result[entry.scan] = {entry.code, entry.usage};
    return result;
}
inline constexpr auto normalIndex = indexed(normal);
inline constexpr auto extendedIndex = indexed(extended);
} // namespace scan_detail

inline std::optional<ScanKey> translateScan(std::uint16_t scan, bool isExtended, bool e1,
                                          std::uint16_t virtualKey) noexcept {
    if (virtualKey == 255 || scan == 0xFF) return std::nullopt;
    // Win32 VK_PAUSE and VK_SNAPSHOT, also tested without the Windows SDK.
    if (virtualKey == 0x13) return ScanKey{"Pause",72};
    if (virtualKey == 0x2c) return ScanKey{"PrintScreen",70};
    // Pause's E1 sequence must not become a spurious ControlLeft event.
    if (e1) return std::nullopt;
    if (scan >= scan_detail::normalIndex.size()) return std::nullopt;
    const auto& key = (isExtended ? scan_detail::extendedIndex : scan_detail::normalIndex)[scan];
    return key.usage ? std::optional<ScanKey>{key} : std::nullopt;
}

} // namespace action75
