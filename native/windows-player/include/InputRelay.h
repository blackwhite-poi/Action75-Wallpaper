#pragma once

#include "InputRelayWire.h"
#include <array>
#include <bitset>
#include <functional>
#include <future>
#include <memory>
#include <string>
#include <utility>

namespace action75 {

// Only admit matching pairs from the current source since the last reset.
// Both processes use the message clock so a queued press keeps its original time.
class InputRoute {
public:
    enum class Source { Local, Game };
    bool game() const noexcept { return source_ == Source::Game; }
    void reset(Source source, ULONGLONG now) noexcept {
        // Local Raw Input stays attached across helper lifetimes. A second
        // helper can also see an autorepeat before the physical release.
        source_ = source;
        resetAt_ = now;
        inherited_ = held_;
        down_.reset();
    }
    // A capture gap (lock, sleep, device group change) can hide the last
    // break. Forget the old physical union and fence off its queued edges.
    void resetCapture(ULONGLONG now) noexcept {
        captureAt_ = now;
        held_.reset();
        reset(source_, now);
    }
    void suspend(bool value, ULONGLONG now) noexcept {
        if (suspended_ == value) return;
        suspended_ = value;
        reset(source_, now);
    }
    bool accept(Source source, std::uint16_t usage, bool down, DWORD messageTime,
                ULONGLONG now = GetTickCount64(), bool sharedLocalHold = false) noexcept {
        // Message times wrap every 49.7 days. Compare ages, not absolute DWORDs.
        // Same-tick edges cannot prove they were captured after the reset.
        const DWORD age = static_cast<DWORD>(now) - messageTime;
        if (usage >= down_.size() || age > now || (source == Source::Game && !game()))
            return false;
        const auto captured = now - age;
        if (captured <= captureAt_) return false;
        // A helper that joined midway can see one keyboard's release while
        // the ordinary receiver still owns the other half of a shared hold.
        if (source == Source::Game && !down && inherited_[usage] && sharedLocalHold)
            return false;
        // Both feeds can observe a hold, but only the selected one dispatches.
        // Keep the original make time across repeats. A delayed break may
        // rearm an inherited key without forwarding an orphan release.
        if (captured >= edgeAt_[usage] && held_[usage] != down) {
            edgeAt_[usage] = captured;
            held_[usage] = down;
            if (!down && inherited_[usage])
                eligibleAt_[usage] = captured + (source != source_);
            inherited_[usage] = down && captured <= resetAt_;
        }
        if (suspended_ || source != source_ || down_[usage] == down || captured <= resetAt_ ||
            inherited_[usage] || captured < eligibleAt_[usage])
            return false;
        // Preserve order within the selected feed without rejecting same-tick
        // Fn taps. A break from the other feed must precede a make strictly.
        eligibleAt_[usage] = captured;
        down_[usage] = down;
        return true;
    }

private:
    Source source_ = Source::Local;
    ULONGLONG resetAt_ = 0, captureAt_ = 0;
    bool suspended_ = false;
    std::bitset<256> down_, held_, inherited_;
    std::array<ULONGLONG, 256> edgeAt_{}, eligibleAt_{};
};

// Owned and pumped by the ordinary player's window thread.
class InputRelay {
public:
    using LaunchResult = std::promise<std::shared_ptr<input_relay::Handle>>;
    using Launcher = std::function<void(const std::wstring&, LaunchResult)>;
    InputRelay() = default;
    // Injectable asynchronous launch adapter for safe protocol tests. Production
    // callers use the default constructor and the bundled elevated executable.
    explicit InputRelay(Launcher launcher) : launcher_(std::move(launcher)) {}
    ~InputRelay();
    static bool helperAvailable();
    bool start();
    void stop();
    bool active() const noexcept { return route_.game(); }
    bool pending() const noexcept { return pipe_ && !active(); }
    void suspend(bool value) noexcept { route_.suspend(value, GetTickCount64()); }
    void resetEdges() noexcept {
        route_.reset(active() ? InputRoute::Source::Game : InputRoute::Source::Local, GetTickCount64());
    }
    void resetCapture() noexcept { route_.resetCapture(GetTickCount64()); }
    bool accept(InputRoute::Source source, std::uint16_t usage, bool down, DWORD messageTime,
                bool sharedLocalHold = false) noexcept {
        return route_.accept(source, usage, down, messageTime, GetTickCount64(), sharedLocalHold);
    }
    const std::string& error() const noexcept { return error_; }
    HANDLE event() const noexcept;
    // A timeout is needed only during startup, before the helper connects.
    DWORD timeout() const noexcept { return pending() ? 100 : INFINITE; }
    using Dispatch = std::function<void(input_relay::Packet)>;
    void pump(const Dispatch& dispatch);
private:
    enum class Step { Idle, Connecting, Reading };
    void fail(const char* error);
    bool nextRead();
    input_relay::Handle pipe_, event_;
    OVERLAPPED operation_{};
    std::future<std::shared_ptr<input_relay::Handle>> launch_;
    Launcher launcher_;
    std::shared_ptr<input_relay::Handle> child_;
    input_relay::Packet packet_{};
    Step step_ = Step::Idle;
    ULONGLONG deadline_ = 0;
    std::string error_;
    InputRoute route_;
    bool connectCompleted_ = false;
};

} // namespace action75
