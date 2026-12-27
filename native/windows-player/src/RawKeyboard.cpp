#include "RawKeyboard.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <future>
#include <system_error>
#include <thread>
#include <cwctype>
#include <utility>

namespace action75 {
namespace {

constexpr std::uint16_t LeftAltUsage = 226;
// Left/right Ctrl, Alt and Win are tracked separately for device matching.
constexpr std::array<std::uint16_t, 6> ShortcutModifiers{224, 228, 226, 230, 227, 231};
constexpr auto ShortcutSource = KeyboardState::ShortcutSource;
constexpr UINT ShortcutMessage = WM_APP + 0x75;
constexpr UINT_PTR AltReleaseTimer = 0xA75;
constexpr DWORD AltReleasePollMs = 16;
constexpr LONG ShortcutMatchMs = 50;
constexpr char Action75Group[] = "VID_1CA6&PID_1A0B";

std::optional<size_t> shortcutModifier(std::uint16_t usage) {
    const auto found = std::find(ShortcutModifiers.begin(), ShortcutModifiers.end(), usage);
    if (found == ShortcutModifiers.end()) return std::nullopt;
    return static_cast<size_t>(found - ShortcutModifiers.begin());
}

bool closeInputTimes(DWORD a, DWORD b, LONG tolerance = ShortcutMatchMs) {
    const auto delta = static_cast<LONG>(a - b);
    return delta >= -tolerance && delta <= tolerance;
}

std::wstring devicePath(HANDLE handle) {
    UINT characters = 0;
    if (GetRawInputDeviceInfoW(handle, RIDI_DEVICENAME, nullptr, &characters) == UINT(-1) || !characters)
        return {};
    std::wstring path(characters, L'\0');
    if (GetRawInputDeviceInfoW(handle, RIDI_DEVICENAME, path.data(), &characters) == UINT(-1))
        return {};
    while (!path.empty() && path.back() == L'\0') path.pop_back();
    return path;
}

} // namespace

bool matchesDeviceGroup(const std::wstring& path, const std::string& group) {
    if (group.empty()) return true;
    std::wstring folded = path;
    std::transform(folded.begin(), folded.end(), folded.begin(),
                    [](wchar_t c) { return static_cast<wchar_t>(std::towupper(c)); });
    std::wstring needle(group.begin(), group.end());
    std::transform(needle.begin(), needle.end(), needle.begin(),
                    [](wchar_t c) { return static_cast<wchar_t>(std::towupper(c)); });
    const auto found = folded.find(needle);
    if (found == std::wstring::npos) return false;
    const auto end = found + needle.size();
    return end == folded.size() || folded[end] == L'&' || folded[end] == L'#' ||
           folded[end] == L'\\';
}

bool connectedKeyboardGroup(const std::string& group, const std::vector<KeyboardDevice>& devices) {
    return !group.empty() && std::any_of(devices.begin(), devices.end(), [&](const auto& device) {
        return !device.path.empty() && matchesDeviceGroup(device.path, group);
    });
}

bool Action75FnReport::acceptsDevice(const std::wstring& path, const std::string& group) {
    return matchesDeviceGroup(path, "VID_1CA6&PID_1A0B&MI_01&COL02") && matchesDeviceGroup(path, group);
}

bool Action75FnReport::releasedFn(const std::uint8_t* report, std::size_t size) noexcept {
    if (size != ReportBytes || report[0] != 2) return false;
    const bool mediaPressed = report[1] != 0 || report[2] != 0;
    // Action75 emits a neutral Consumer Control report when Fn is released.
    // A neutral report after a nonzero media usage is that media key's release.
    const bool fn = !mediaPressed && !mediaPressed_;
    mediaPressed_ = mediaPressed;
    return fn;
}

bool KeyboardState::transition(std::uintptr_t device, std::uint16_t usage, bool down) {
    if (single_.active) {
        const bool same = single_.device == device && single_.usage == usage;
        if (!down) {
            if (same) single_ = {};
            return same;
        }
        if (same) return false;
        // Replay the first make into the ordinary multi-source state before
        // computing overlap, including hook + hardware for the same usage.
        held_[single_.device].insert(single_.usage);
        counts_[single_.usage] = Hold{1, false};
        single_ = {};
    } else if (down && held_.empty()) {
        single_ = {device, usage, true};
        return true;
    }
    if (down) {
        if (!held_[device].insert(usage).second) return false;
        auto &hold = counts_[usage];
        if (++hold.count == 1) return true;
        // Device zero is the low-level shortcut hook, never a second keyboard.
        if (device != ShortcutSource && !hold.shared) {
            const auto hook = held_.find(ShortcutSource);
            hold.shared = hold.count > 2 || hook == held_.end() || !hook->second.count(usage);
        }
        return false;
    }
    const auto found = held_.find(device);
    if (found == held_.end() || !found->second.erase(usage)) return false;
    if (found->second.empty()) held_.erase(found);
    const auto count = counts_.find(usage);
    if (count == counts_.end()) return false;
    if (--count->second.count) return false;
    counts_.erase(count);
    return true;
}

bool KeyboardState::held(std::uint16_t usage) const {
    if (single_.active) return single_.usage == usage;
    return counts_.find(usage) != counts_.end();
}

bool KeyboardState::sharedHold(std::uint16_t usage) const {
    const auto held = counts_.find(usage);
    return held != counts_.end() && held->second.shared;
}

bool KeyboardState::heldWithout(std::uintptr_t device, std::uint16_t usage) const {
    if (single_.active) return single_.usage == usage && single_.device != device;
    const auto count = counts_.find(usage);
    if (count == counts_.end()) return false;
    const auto excluded = held_.find(device);
    const bool heldByExcluded = excluded != held_.end() && excluded->second.count(usage) != 0;
    return count->second.count > unsigned(heldByExcluded);
}

bool KeyboardState::releaseUsage(std::uint16_t usage) {
    if (single_.active) return transition(single_.device, usage, false);
    if (!counts_.erase(usage)) return false;
    for (auto it = held_.begin(); it != held_.end();) {
        it->second.erase(usage);
        if (it->second.empty()) it = held_.erase(it);
        else ++it;
    }
    return true;
}

std::vector<std::uint16_t> KeyboardState::removeDevice(std::uintptr_t device) {
    std::vector<std::uint16_t> released;
    if (single_.active && single_.device == device) return clear();
    const auto found = held_.find(device);
    if (found == held_.end()) return released;
    for (const auto usage : found->second) {
        auto count = counts_.find(usage);
        if (count != counts_.end() && --count->second.count == 0) {
            released.push_back(usage);
            counts_.erase(count);
        }
    }
    held_.erase(found);
    return released;
}

std::vector<std::uint16_t> KeyboardState::clear() {
    std::vector<std::uint16_t> released;
    if (single_.active) {
        released.push_back(single_.usage);
        single_ = {};
        return released;
    }
    released.reserve(counts_.size());
    for (const auto& pair : counts_) released.push_back(pair.first);
    held_.clear();
    counts_.clear();
    return released;
}

class ShortcutHook {
public:
    explicit ShortcutHook(HWND window) : window_(window) {}
    ~ShortcutHook() {
        if (!thread_.joinable()) return;
        if (threadId_) PostThreadMessageW(threadId_, WM_QUIT, 0, 0);
        thread_.join();
    }

    bool start() {
        std::promise<DWORD> ready;
        auto result = ready.get_future();
        thread_ = std::thread([this, ready = std::move(ready)]() mutable {
            MSG message{};
            PeekMessageW(&message, nullptr, 0, 0, PM_NOREMOVE);
            current_ = this;
            const auto hook = SetWindowsHookExW(WH_KEYBOARD_LL, callback,
                                                 GetModuleHandleW(nullptr), 0);
            ready.set_value(hook ? GetCurrentThreadId() : 0);
            if (!hook) return;
            while (GetMessageW(&message, nullptr, 0, 0) > 0) {
                DispatchMessageW(&message);
            }
            UnhookWindowsHookEx(hook);
        });
        threadId_ = result.get();
        return threadId_ != 0;
    }

private:
    static LRESULT CALLBACK callback(int code, WPARAM wParam, LPARAM lParam) {
        if (code == HC_ACTION) {
            const auto& event = *reinterpret_cast<const KBDLLHOOKSTRUCT*>(lParam);
            if ((event.flags & (LLKHF_INJECTED | LLKHF_LOWER_IL_INJECTED)) == 0)
                current_->observe(event);
        }
        return CallNextHookEx(nullptr, code, wParam, lParam);
    }

    void observe(const KBDLLHOOKSTRUCT& event) {
        const auto scan = static_cast<std::uint16_t>(event.scanCode);
        const bool starterScan = scan == 29 || scan == 56 || scan == 91 || scan == 92;
        if (!starterScan && std::none_of(modifiersHeld_.begin(), modifiersHeld_.end(),
                                        [](bool held) { return held; }))
            return;
        const auto key = translateScan(scan, (event.flags & LLKHF_EXTENDED) != 0, false,
                                       static_cast<std::uint16_t>(event.vkCode));
        if (!key) return;
        const bool down = (event.flags & LLKHF_UP) == 0;
        if (const auto slot = shortcutModifier(key->usage)) {
            if (modifiersHeld_[*slot] == down) return;
            modifiersHeld_[*slot] = down;
        }
        post(key->usage, down, event.time);
    }

    void post(std::uint16_t usage, bool down, DWORD time) {
        PostMessageW(window_, ShortcutMessage, WPARAM(usage) | (down ? 0x10000u : 0u),
                     static_cast<LPARAM>(time));
    }

    static thread_local ShortcutHook* current_;
    const HWND window_;
    std::array<bool, ShortcutModifiers.size()> modifiersHeld_{};
    std::thread thread_;
    DWORD threadId_ = 0;
};
thread_local ShortcutHook* ShortcutHook::current_ = nullptr;

RawKeyboard::RawKeyboard(const PlayerConfig& config, Callback callback, DeviceEnumerator devices)
    : config_(config), callback_(std::move(callback)), enumerateDevices_(std::move(devices)) {}

RawKeyboard::~RawKeyboard() { detach(); }

RawKeyboard::Devices RawKeyboard::enumerate(const std::string& group) {
    // A composite keyboard can publish several collections while it connects.
    // Retry if the inventory grows between the size query and the actual read.
    std::vector<RAWINPUTDEVICELIST> raw;
    UINT actual = UINT(-1);
    for (unsigned attempt = 0; attempt < 3; ++attempt) {
        UINT count = 0;
        if (GetRawInputDeviceList(nullptr, &count, sizeof(RAWINPUTDEVICELIST)) == UINT(-1)) return std::nullopt;
        if (!count) return std::vector<KeyboardDevice>{};
        raw.resize(count);
        actual = GetRawInputDeviceList(raw.data(), &count, sizeof(RAWINPUTDEVICELIST));
        if (actual != UINT(-1)) break;
        if (GetLastError() != ERROR_INSUFFICIENT_BUFFER) return std::nullopt;
    }
    if (actual == UINT(-1)) return std::nullopt;
    std::vector<KeyboardDevice> devices;
    for (UINT index = 0; index < actual; ++index) {
        if (raw[index].dwType != RIM_TYPEKEYBOARD) continue;
        auto path = devicePath(raw[index].hDevice);
        const bool selected = !path.empty() && matchesDeviceGroup(path, group);
        devices.push_back({raw[index].hDevice, std::move(path), selected});
    }
    return devices;
}

bool RawKeyboard::attach(HWND window, bool requireConsumerControl) {
    if (!window) { error_ = "Raw Input requires a window"; return false; }
    detach();
    const RAWINPUTDEVICE devices[] = {
        {0x01, 0x06, RIDEV_INPUTSINK | RIDEV_DEVNOTIFY, window},
        {0x0C, 0x01, RIDEV_INPUTSINK | RIDEV_DEVNOTIFY, window},
    };
    if (!RegisterRawInputDevices(devices, 2, sizeof(RAWINPUTDEVICE)) &&
        (requireConsumerControl || !RegisterRawInputDevices(devices, 1, sizeof(RAWINPUTDEVICE)))) {
        error_ = "RegisterRawInputDevices failed: " + std::to_string(GetLastError());
        return false;
    }
    window_ = window;
    error_.clear();
    refreshDevices();
    try {
        auto hook = std::make_unique<ShortcutHook>(window_);
        if (hook->start()) shortcutHook_ = std::move(hook);
    } catch (const std::system_error&) {
        // Standard Raw Input stays available if a hook thread cannot start.
    }
    return true;
}

void RawKeyboard::detach() {
    shortcutHook_.reset();
    releaseAll();
    if (window_) {
        const RAWINPUTDEVICE devices[] = {
            {0x01, 0x06, RIDEV_REMOVE, nullptr},
            {0x0C, 0x01, RIDEV_REMOVE, nullptr},
        };
        for (const auto& device : devices) RegisterRawInputDevices(&device, 1, sizeof(device));
        window_ = nullptr;
    }
    selected_.clear();
    rejected_.clear();
    fnCollections_.clear();
}

RawKeyboard::Devices RawKeyboard::refreshDevices() {
    auto devices = enumerateDevices_(config_.deviceGroup);
    if (!devices) return std::nullopt;
    std::unordered_set<std::uintptr_t> selected, rejected;
    for (auto& device : *devices) {
        const auto handle = reinterpret_cast<std::uintptr_t>(device.handle);
        // A collection may be listed before its name is available. Keep
        // known classifications and let input retry unresolved collections.
        if (device.path.empty()) device.selected = selected_.count(handle) != 0;
        if (device.selected) selected.insert(handle);
        else if (!device.path.empty() || rejected_.count(handle)) rejected.insert(handle);
    }
    for (const auto handle : selected_)
        if (!selected.count(handle))
            for (const auto usage : state_.removeDevice(handle)) release(usage);
    selected_ = std::move(selected);
    rejected_ = std::move(rejected);
    updateShortcut();
    return devices;
}

void RawKeyboard::release(std::uint16_t usage) {
    if (const auto* key = config_.findUsage(usage)) emit(*key, false, GetTickCount());
}

void RawKeyboard::emit(const KeyMapping& key, bool down, DWORD messageTime) {
    if (!callback_) return;
    LARGE_INTEGER now{};
    QueryPerformanceCounter(&now);
    callback_({key.code, key.usage, down, key.x, key.y, static_cast<std::uint64_t>(now.QuadPart), messageTime});
}

void RawKeyboard::releaseAll(bool emitReleases) {
    if (altTimer_) KillTimer(window_, AltReleaseTimer);
    altTimer_ = false;
    shortcutStarts_ = {};
    pendingShortcut_.clear();
    recentEdges_.clear();
    shortcutMatched_ = false;
    const auto held = state_.clear();
    if (emitReleases)
        for (const auto usage : held) release(usage);
    updateAltTimer();
}

void RawKeyboard::resetInput(bool emitReleases) {
    releaseAll(emitReleases);
    fnCollections_.clear();
}

void RawKeyboard::updateAltTimer() {
    const bool held = state_.held(LeftAltUsage);
    if (held && !altTimer_)
        altTimer_ = SetTimer(window_, AltReleaseTimer, AltReleasePollMs, nullptr) != 0;
    else if (!held && altTimer_) {
        KillTimer(window_, AltReleaseTimer);
        altTimer_ = false;
    }
}

void RawKeyboard::routeKey(std::uintptr_t device, const KeyMapping& key, bool down, DWORD time) {
    const bool byHook = device == ShortcutSource;
    const bool changed = state_.transition(device, key.usage, down);
    // Posted messages and WM_INPUT are separate queues. The other source can
    // deliver a complete press after this source has already emitted it.
    if (recentEdges_.consume(key.usage, down, time, byHook)) {
        if (key.usage == LeftAltUsage) updateAltTimer();
        return;
    }
    if (!changed) return;
    if (shortcutMatched_)
        recentEdges_.push(key.usage, down, time, byHook);
    if (down) {
        ++diagnostics_.downEvents;
        if (byHook) ++diagnostics_.shortcutDownEvents;
    } else {
        ++diagnostics_.upEvents;
    }
    emit(key, down, time);
    if (key.usage == LeftAltUsage) updateAltTimer();
}

void RawKeyboard::updateShortcut() {
    const auto aligned = [](const ShortcutStart& start) {
        return start.raw && start.hook && closeInputTimes(*start.raw, *start.hook);
    };
    for (size_t slot = 0; slot < ShortcutModifiers.size(); ++slot) {
        if (!state_.heldWithout(ShortcutSource, ShortcutModifiers[slot]))
            shortcutStarts_[slot].raw.reset();
    }
    const bool matched = std::any_of(shortcutStarts_.begin(), shortcutStarts_.end(), aligned);
    if (matched == shortcutMatched_) return;
    shortcutMatched_ = matched;
    if (matched) {
        for (const auto& event : pendingShortcut_) {
            const bool followsStart = std::any_of(shortcutStarts_.begin(), shortcutStarts_.end(),
                [&](const auto& start) {
                    return aligned(start) && static_cast<LONG>(event.time - *start.hook) >= 0;
                });
            if (const auto* key = followsStart ? config_.findUsage(event.usage) : nullptr)
                routeKey(ShortcutSource, *key, event.down, event.time);
        }
        pendingShortcut_.clear();
    } else {
        for (const auto usage : state_.removeDevice(ShortcutSource)) {
            ++diagnostics_.upEvents;
            release(usage);
        }
        updateAltTimer();
    }
}

void RawKeyboard::processShortcut(std::uint16_t usage, bool down, DWORD time) {
    if (config_.deviceGroup != Action75Group) return;
    if (const auto slot = shortcutModifier(usage)) {
        const bool wasMatched = shortcutMatched_;
        shortcutStarts_[*slot].hook = down ? std::optional<DWORD>(time) : std::nullopt;
        if (std::none_of(shortcutStarts_.begin(), shortcutStarts_.end(),
                         [](const auto& start) { return start.hook.has_value(); }))
            pendingShortcut_.clear();
        updateShortcut();
        // The initial modifier is attributed through Raw Input. Additional
        // modifiers can be routed while a matched shortcut is already held.
        if (!wasMatched || !shortcutMatched_) return;
    }
    if (shortcutMatched_) {
        if (const auto* key = config_.findUsage(usage)) routeKey(ShortcutSource, *key, down, time);
    } else if (pendingShortcut_.size() < 32 &&
               std::any_of(shortcutStarts_.begin(), shortcutStarts_.end(), [&](const auto& start) {
                   return start.hook && closeInputTimes(time, *start.hook);
               })) {
        // Posted hook messages can be taken from the queue before the matching WM_INPUT.
        pendingShortcut_.push_back({usage, down, time});
    }
}

void RawKeyboard::setConfig(const PlayerConfig& config) {
    // Rechecking the same keyboard or moving calibrated key centres must
    // not turn a held key into an up followed by an autorepeat down.
    const bool deviceChanged = config_.deviceGroup != config.deviceGroup;
    if (deviceChanged || std::any_of(config_.keys().begin(), config_.keys().end(), [&](const auto& key) {
            const auto* replacement = config.findUsage(key.usage);
            return !replacement || replacement->code != key.code;
        }))
        releaseAll();
    if (deviceChanged) {
        selected_.clear();
        rejected_.clear();
        fnCollections_.clear();
    }
    config_ = config;
    if (window_) refreshDevices();
}

void RawKeyboard::processFnReports(HANDLE device, const std::uint8_t* payload, std::size_t size) {
    constexpr auto reportOffset = offsetof(RAWHID, bRawData);
    if (!device || size < reportOffset) return;
    DWORD layout[2];
    std::memcpy(layout, payload, sizeof(layout));
    const auto [reportSize, reportCount] = layout;
    if (reportSize != Action75FnReport::ReportBytes || !reportCount ||
        reportCount > (size - reportOffset) / reportSize)
        return;

    auto found = fnCollections_.find(device);
    if (found == fnCollections_.end()) {
        if (!Action75FnReport::acceptsDevice(devicePath(device), config_.deviceGroup)) return;
        found = fnCollections_.try_emplace(device).first;
    }
    ++diagnostics_.selectedPackets;
    auto report = payload + reportOffset;
    for (DWORD index = 0; index < reportCount; ++index, report += reportSize) {
        if (!found->second.releasedFn(report, reportSize)) continue;
        if (const auto key = config_.fnKey()) {
            ++diagnostics_.downEvents;
            const auto time = static_cast<DWORD>(GetMessageTime());
            emit(*key, true, time);
            ++diagnostics_.upEvents;
            emit(*key, false, time);
        }
    }
}

bool RawKeyboard::process(UINT message, WPARAM wParam, LPARAM lParam) {
    if (!window_) return false;
    if (message == ShortcutMessage) {
        processShortcut(static_cast<std::uint16_t>(wParam), (wParam & 0x10000u) != 0,
                        static_cast<DWORD>(lParam));
        return true;
    }
    if (message == WM_TIMER && wParam == AltReleaseTimer) {
        if (altTimer_ && GetAsyncKeyState(VK_LMENU) >= 0 && state_.releaseUsage(LeftAltUsage)) {
            ++diagnostics_.upEvents;
            ++diagnostics_.recoveredAltReleases;
            release(LeftAltUsage);
            updateShortcut();
        }
        updateAltTimer();
        return true;
    }
    if (message == WM_INPUT_DEVICE_CHANGE) {
        if (wParam == GIDC_REMOVAL) {
            const auto handle = static_cast<std::uintptr_t>(lParam);
            for (const auto usage : state_.removeDevice(handle)) release(usage);
            selected_.erase(handle);
            rejected_.erase(handle);
            fnCollections_.erase(reinterpret_cast<HANDLE>(lParam));
            updateShortcut();
            updateAltTimer();
        } else if (wParam == GIDC_ARRIVAL) refreshDevices();
        return true;
    }
    if (message != WM_INPUT) return false;
    ++diagnostics_.packets;
    diagnostics_.lastPacketMs = GetTickCount64();
    // A single keyboard or Consumer Control report fits in the stack buffer.
    // Windows can deliver multiple HID reports in the same message.
    const auto handle = reinterpret_cast<HRAWINPUT>(lParam);
    alignas(RAWINPUT) std::array<std::uint8_t, sizeof(RAWINPUT)> packet;
    std::vector<std::uint8_t> batch;
    auto* data = packet.data();
    UINT capacity = static_cast<UINT>(packet.size());
    UINT copied = GetRawInputData(handle, RID_INPUT, data, &capacity, sizeof(RAWINPUTHEADER));
    if (copied == UINT(-1) && GetLastError() == ERROR_INSUFFICIENT_BUFFER) {
        capacity = 0;
        if (GetRawInputData(handle, RID_INPUT, nullptr, &capacity, sizeof(RAWINPUTHEADER)) == 0 &&
            capacity > packet.size() && capacity <= 64 * 1024) {
            batch.resize(capacity);
            data = batch.data();
            copied = GetRawInputData(handle, RID_INPUT, data, &capacity, sizeof(RAWINPUTHEADER));
        }
    }
    constexpr auto payloadOffset = offsetof(RAWINPUT, data);
    const auto bufferSize = batch.empty() ? packet.size() : batch.size();
    if (copied == UINT(-1) || copied > bufferSize || copied < payloadOffset) {
        ++diagnostics_.readErrors;
        return true;
    }
    RAWINPUTHEADER header;
    std::memcpy(&header, data, sizeof(header));
    const auto* payload = data + payloadOffset;
    const auto payloadBytes = copied - payloadOffset;
    if (header.dwType == RIM_TYPEHID) {
        processFnReports(header.hDevice, payload, payloadBytes);
        return true;
    }
    if (header.dwType != RIM_TYPEKEYBOARD || payloadBytes < sizeof(RAWKEYBOARD)) {
        ++diagnostics_.readErrors;
        return true;
    }
    const auto device = reinterpret_cast<std::uintptr_t>(header.hDevice);
    if (!selected_.count(device)) {
        if (!device || rejected_.count(device)) return true;
        const auto path = devicePath(header.hDevice);
        if (path.empty()) return true;
        if (!matchesDeviceGroup(path, config_.deviceGroup)) {
            rejected_.insert(device);
            return true;
        }
        selected_.insert(device);
    }
    ++diagnostics_.selectedPackets;
    RAWKEYBOARD input;
    std::memcpy(&input, payload, sizeof(input));
    auto scan = input.MakeCode;
    if (!scan) scan = static_cast<USHORT>(MapVirtualKeyW(input.VKey, MAPVK_VK_TO_VSC));
    const auto flags = input.Flags;
    const auto key = translateScan(scan, (flags & RI_KEY_E0) != 0,
                                    (flags & RI_KEY_E1) != 0, input.VKey);
    const auto* mapping = key ? config_.findUsage(key->usage) : nullptr;
    if (!mapping) return true;
    const bool down = (flags & RI_KEY_BREAK) == 0;
    const auto slot = shortcutModifier(key->usage);
    const bool wasRawHeld = slot && state_.heldWithout(ShortcutSource, key->usage);
    const auto inputTime = static_cast<DWORD>(GetMessageTime());
    routeKey(device, *mapping, down, inputTime);
    if (slot) {
        if (down && !wasRawHeld) shortcutStarts_[*slot].raw = inputTime;
        updateShortcut();
    }
    return true;
}

} // namespace action75
