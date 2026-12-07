#pragma once

#include "InputRelayWire.h"
#include <functional>
#include <future>
#include <memory>
#include <string>

namespace action75 {

// Owned and pumped by the ordinary player's window thread.
class InputRelay {
public:
    ~InputRelay();
    static bool helperAvailable();
    bool start();
    void stop();
    bool active() const noexcept { return active_; }
    bool pending() const noexcept { return pipe_ && !active_; }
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
    std::shared_ptr<input_relay::Handle> child_;
    input_relay::Packet packet_{};
    Step step_ = Step::Idle;
    ULONGLONG deadline_ = 0;
    std::string error_;
    bool active_ = false;
    bool connectCompleted_ = false;
};

} // namespace action75
