#pragma once

#include <windows.h>
#include <cstdint>
#include <string_view>

namespace action75::input_relay {

inline constexpr wchar_t PipePrefix[] = LR"(\\.\pipe\Action75-Input-v2-)";
inline constexpr char DeviceGroup[] = "VID_1CA6&PID_1A0B";
inline constexpr wchar_t Executable[] = L"Action75GameInput.exe";

enum class Kind : std::uint8_t { Ready = 1, Down, Up, Reset };
// Usage 0 represents the firmware's standalone Fn release report.
struct Packet {
    Kind kind{};
    std::uint8_t usage{};
    std::uint16_t reserved{};
    DWORD messageTime{}; // GetMessageTime / low-level hook time, not delivery time.
};
static_assert(sizeof(Packet) == 8);

inline bool validPipe(std::wstring_view pipe) noexcept {
    constexpr std::wstring_view prefix = PipePrefix;
    return pipe.size() == prefix.size() + 32 && pipe.substr(0, prefix.size()) == prefix &&
           pipe.find_first_not_of(L"0123456789abcdef", prefix.size()) == std::wstring_view::npos;
}

struct Handle {
    HANDLE value = nullptr;
    ~Handle() { reset(); }
    Handle() = default;
    explicit Handle(HANDLE handle) : value(handle == INVALID_HANDLE_VALUE ? nullptr : handle) {}
    Handle(const Handle&) = delete;
    Handle& operator=(const Handle&) = delete;
    explicit operator bool() const noexcept { return value != nullptr; }
    void reset(HANDLE handle = nullptr) noexcept {
        if (value) CloseHandle(value);
        value = handle == INVALID_HANDLE_VALUE ? nullptr : handle;
    }
};

inline void cancel(HANDLE pipe, OVERLAPPED& operation) noexcept {
    CancelIoEx(pipe, &operation);
    DWORD ignored{};
    GetOverlappedResult(pipe, &operation, &ignored, TRUE);
}

} // namespace action75::input_relay
