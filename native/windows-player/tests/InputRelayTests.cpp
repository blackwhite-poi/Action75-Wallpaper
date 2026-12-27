#include "InputRelay.h"
#include <iostream>
#include <stdexcept>
#include <vector>

using namespace action75;
void require(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}

static void handoff() {
    InputRoute route;
    using Source = InputRoute::Source;
    require(route.accept(Source::Local, 4, true, 100, 101), "Ordinary input before consent");
    route.reset(Source::Game, 105);
    require(!route.accept(Source::Local, 4, false, 106, 120), "No local edge while helper active");
    require(!route.accept(Source::Game, 4, true, 102, 120), "No replay from helper startup backlog");
    require(!route.accept(Source::Game, 4, false, 107, 120), "No unmatched helper release");
    require(route.accept(Source::Game, 5, true, 110, 120), "New game key down");
    route.reset(Source::Local, 111);
    require(!route.accept(Source::Game, 6, true, 112, 120), "Late helper input after disconnect");
    require(!route.accept(Source::Local, 5, true, 111, 120), "Drop ambiguous same-tick duplicate");
    require(!route.accept(Source::Local, 5, false, 113, 120), "No orphan local key up");
    require(route.accept(Source::Local, 5, true, 114, 120), "Normal input resumes after disconnect");
    require(route.accept(Source::Local, 5, false, 115, 120), "Normal input releases after disconnect");
}

static void heldDuringConsent() {
    InputRoute route;
    using Source = InputRoute::Source;
    require(route.accept(Source::Local, 4, true, 10, 11), "Local down before helper launch");
    route.reset(Source::Game, 12);
    require(!route.accept(Source::Game, 4, true, 50, 51),
            "Helper receiving its first autorepeat must not replay a held local key");
    require(!route.accept(Source::Game, 4, false, 55, 56), "Swallow release of reset press");
    require(route.accept(Source::Game, 4, true, 60, 61), "Fresh helper down after release");
    route.reset(Source::Local, 65);
    require(route.accept(Source::Local, 5, true, 70, 71), "New local hold");
    route.reset(Source::Game, 72);
    require(!route.accept(Source::Local, 5, false, 80, 81), "Local release cannot reach scene");
    require(!route.accept(Source::Game, 5, true, 75, 82),
            "A delayed helper repeat must not overtake a local release");
    require(route.accept(Source::Game, 5, true, 86, 87),
            "Local release rearms a key even if helper missed the original press");
    route.reset(Source::Local, 90);
    require(route.accept(Source::Local, 6, true, 95, 96), "Local hold across handoff and pause");
    route.reset(Source::Game, 100);
    route.suspend(true, 105);
    route.suspend(false, 115);
    require(!route.accept(Source::Game, 6, false, 110, 116), "Old release cannot reach scene");
    require(route.accept(Source::Game, 6, true, 120, 121), "Queued break while paused rearms next press");
}

static void repeatedHandoff() {
    using Source = InputRoute::Source;
    InputRoute route;
    require(route.accept(Source::Local, 4, true, 10, 11), "Local key starts held");
    route.reset(Source::Game, 20);
    require(!route.accept(Source::Game, 4, true, 50, 51), "First helper saw an autorepeat");
    route.reset(Source::Local, 60);
    route.reset(Source::Game, 70);
    require(!route.accept(Source::Game, 4, true, 80, 81), "Second helper replayed a held local key");
    require(!route.accept(Source::Local, 4, false, 90, 91), "Inherited release reached the scene");
    require(route.accept(Source::Game, 4, true, 100, 101) &&
            route.accept(Source::Game, 4, false, 110, 111), "Fresh pair after the inherited release");
}

static void gameHoldAcrossRestarts() {
    using Source = InputRoute::Source;
    for (bool localAlsoObserved : {true, false}) {
        InputRoute route;
        route.reset(Source::Game, 10);
        if (localAlsoObserved)
            require(!route.accept(Source::Local, 4, true, 20, 21), "Game mode must not dispatch local down");
        require(route.accept(Source::Game, 4, true, 20, 22), "First game press");
        route.reset(Source::Local, 30);
        route.reset(Source::Game, 40);
        require(!route.accept(Source::Game, 4, true, 50, 51), "New helper replayed a game hold");
        require(!route.accept(Source::Local, 4, false, 60, 61), "Silent cross-source release");
        require(!route.accept(Source::Game, 4, true, 55, 62), "Delayed repeat after cross-source release");
        require(route.accept(Source::Game, 4, true, 70, 71), "Fresh game press after release");
        require(route.accept(Source::Game, 4, false, 75, 76), "Fresh game release");
    }
}

static void handoffAfterLocalReset() {
    using Source = InputRoute::Source;
    for (bool pause : {true, false}) {
        InputRoute route;
        require(route.accept(Source::Local, 4, true, 10, 11), "Local hold before reset");
        if (pause) {
            route.suspend(true, 12);
            route.suspend(false, 18);
        } else {
            route.reset(Source::Local, 12); // queue overflow
        }
        route.reset(Source::Game, 20);
        require(!route.accept(Source::Game, 4, true, 30, 31),
                pause ? "Helper replayed pre-pause hold" : "Helper replayed pre-overflow hold");
        require(!route.accept(Source::Local, 4, false, 35, 36), "Inherited release is silent");
        require(route.accept(Source::Game, 4, true, 40, 41) &&
                route.accept(Source::Game, 4, false, 45, 46), "Fresh game pair after local break");
    }
}

static void captureInterrupted() {
    using Source = InputRoute::Source;
    for (auto source : {Source::Local, Source::Game}) {
        InputRoute route;
        route.reset(source, 10);
        require(route.accept(source, 4, true, 20, 21), "Key held before session lock");
        route.suspend(true, 30);
        route.resetCapture(40); // physical release during lost capture was never observed
        route.suspend(false, 50);
        require(!route.accept(source, 4, true, 35, 51), "Old make crossed a capture gap");
        route.reset(source, 55);
        require(route.accept(source, 4, true, 60, 61) && route.accept(source, 4, false, 70, 71),
                "Missing physical break blocked first pair after capture restarted");
    }
}

static void delayedLocalBreak() {
    using Source = InputRoute::Source;
    InputRoute route;
    require(route.accept(Source::Local, 4, true, 10, 11), "Ordinary key before Ready");
    route.reset(Source::Game, 20);
    auto stale = route;
    require(!stale.accept(Source::Local, 4, false, 8, 21) &&
            !stale.accept(Source::Game, 4, true, 22, 23), "A break older than the hold cannot rearm it");
    require(!route.accept(Source::Local, 4, false, 18, 24), "Late local break is silent");
    require(route.accept(Source::Game, 4, true, 30, 31) &&
            route.accept(Source::Game, 4, false, 35, 36), "Late pre-Ready break must rearm a fresh game pair");
    require(route.accept(Source::Game, 4, true, 50, 51), "Second press after rearming");
    require(!route.accept(Source::Game, 4, false, 45, 52),
            "Late release from an earlier pair cancelled the fresh press");
    require(route.accept(Source::Game, 4, false, 55, 56), "Fresh release after a delayed older release");
}

static void pauseAndOverflow() {
    InputRoute route;
    using Source = InputRoute::Source;
    constexpr ULONGLONG wrap = 1ULL << 32;
    route.reset(Source::Game, wrap - 10);
    require(route.accept(Source::Game, 4, true, 0xfffffff9, wrap - 6), "Game down before wrap");
    route.suspend(true, wrap - 4);
    require(!route.accept(Source::Game, 5, true, 0xfffffffe, wrap), "Paused keys are not accepted");
    route.suspend(false, wrap + 2);
    require(!route.accept(Source::Game, 5, true, 0xfffffffe, wrap + 3), "Stale key across clock wrap");
    require(!route.accept(Source::Game, 4, false, 4, wrap + 5), "No pre-pause release");
    require(route.accept(Source::Game, 4, true, 6, wrap + 7), "Fresh key after resume");
    route.reset(Source::Game, wrap + 8);
    require(!route.accept(Source::Game, 4, false, 9, wrap + 10), "No release after overflow");
    require(!route.accept(Source::Game, 5, true, 7, wrap + 10), "No backlog after overflow");
    require(route.accept(Source::Game, 0, true, 11, wrap + 12) &&
            route.accept(Source::Game, 0, false, 11, wrap + 12), "Fn tap can share one tick");
}

int main() {
    try {
        handoff();
        heldDuringConsent();
        repeatedHandoff();
        gameHoldAcrossRestarts();
        captureInterrupted();
        handoffAfterLocalReset();
        delayedLocalBreak();
        pauseAndOverflow();
        std::vector<InputRelay::LaunchResult> launches;
        std::vector<std::wstring> arguments;
        InputRelay relay([&](const std::wstring& args, InputRelay::LaunchResult result) {
            arguments.push_back(args);
            launches.push_back(std::move(result));
        });
        require(relay.start() && relay.pending() && launches.size() == 1, "First request starts one pending consent");
        relay.stop();
        require(!relay.pending() && !relay.active(), "Disable immediately restores ordinary input");
        require(!relay.start() && launches.size() == 1, "Retry while old consent pending must not open a second prompt");
        const auto cancelledPipe = arguments[0].substr(0, arguments[0].find(L' '));
        input_relay::Handle lateConnection(CreateFileW(cancelledPipe.c_str(), GENERIC_READ, 0, nullptr,
                                                     OPEN_EXISTING, 0, nullptr));
        require(!lateConnection && GetLastError() == ERROR_FILE_NOT_FOUND, "Cancelled pipe is closed before consent resolves");
        auto lateChild = std::make_shared<input_relay::Handle>(OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, GetCurrentProcessId()));
        require(bool(*lateChild), "Fixture can hold a valid process handle");
        launches[0].set_value(std::move(lateChild));
        relay.pump([](auto) { throw std::runtime_error("Cancelled request dispatched input"); });
        require(!relay.active(), "Late completion does not reactivate relay");
        require(relay.start() && relay.pending() && launches.size() == 2, "Explicit retry after consent settles creates fresh request");
        require(arguments[0] != arguments[1], "Retry has a fresh unique pipe nonce");
        require(relay.accept(InputRoute::Source::Local, 4, true, GetTickCount()), "Local down during consent");
        launches[1].set_exception(std::make_exception_ptr(DWORD{ERROR_CANCELLED}));
        relay.pump([](auto) { throw std::runtime_error("Denied request dispatched input"); });
        require(!relay.pending() && !relay.active() && relay.error() == "cancelled", "Denial leaves ordinary input available");
        require(launches.size() == 2, "Denial does not automatically retry");
        require(relay.accept(InputRoute::Source::Local, 4, false, GetTickCount()) &&
                relay.accept(InputRoute::Source::Local, 4, true, GetTickCount()),
                "Denial must preserve ordinary key-up and the next press");
        std::cout << "PASS: source handoff, pause, clock wrap, consent denial and ordinary input recovery\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "FAIL: " << error.what() << '\n';
        return 1;
    }
}
