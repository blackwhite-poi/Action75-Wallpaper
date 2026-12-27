#include "RecentInputEdges.h"
#include <algorithm>
#include <array>
#include <cstdint>
#include <iostream>
#include <random>
#include <stdexcept>

namespace {
void check(bool result, const char* why) {
    if (!result) throw std::runtime_error(why);
}

// Frozen reference for the original RawKeyboard ring. Keep the original
// record layout, physical index iteration, overwrite behavior and reset.
class Reference {
public:
    bool consume(std::uint16_t usage, bool down, std::uint32_t time, bool byHook) {
        const auto duplicate = std::find_if(edges_.begin(), edges_.end(), [&](const auto& item) {
            const auto delta = static_cast<std::int32_t>(item.edge.time - time);
            return item.pending && item.byHook != byHook && item.edge.usage == usage &&
                   item.edge.down == down && delta >= -16 && delta <= 16;
        });
        if (duplicate == edges_.end()) return false;
        duplicate->pending = false;
        return true;
    }

    void push(std::uint16_t usage, bool down, std::uint32_t time, bool byHook) {
        edges_[next_] = {{usage, down, time}, byHook, true};
        next_ = (next_ + 1) % edges_.size();
    }

    void clear() {
        edges_ = {};
        next_ = 0;
    }

private:
    struct ShortcutKey { std::uint16_t usage; bool down; std::uint32_t time; };
    struct RoutedEdge { ShortcutKey edge{}; bool byHook = false; bool pending = false; };
    std::array<RoutedEdge, 32> edges_{};
    std::size_t next_ = 0;
};

void cases() {
    action75::RecentInputEdges ring;
    check(!ring.consume(4, true, 3, false), "Ordinary input must pass when no shortcut edge waits");
    ring.push(4, true, 20, false);
    check(!ring.consume(4, true, 20, false), "Same source cannot consume its own edge");
    check(!ring.consume(5, true, 20, true), "Other usage cannot consume pending edge");
    check(!ring.consume(4, false, 20, true), "Release cannot consume press");
    check(!ring.consume(4, true, 37, true), "17 ms separation must not match");
    check(ring.consume(4, true, 36, true), "16 ms late cross-source edge must match");
    check(!ring.consume(4, true, 36, true), "Pending record is consumed exactly once");

    ring.push(5, false, 100, true);
    check(!ring.consume(5, false, 83, false), "17 ms early cross-source edge must not match");
    check(ring.consume(5, false, 84, false), "16 ms early cross-source edge must match");
    ring.push(5, false, 0xfffffff8u, true);
    check(ring.consume(5, false, 8, false), "Late duplicate across DWORD rollover");
    ring.push(5, false, 8, false);
    check(ring.consume(5, false, 0xfffffff8u, true), "Early duplicate across DWORD rollover");

    ring.clear();
    ring.push(4, true, 20, false);
    ring.push(4, true, 35, false);
    check(ring.consume(4, true, 25, true), "Both slots are candidates");
    check(!ring.consume(4, true, 4, true), "First physical slot must have been consumed");
    check(ring.consume(4, true, 51, true), "Second candidate stays pending");

    ring.clear();
    ring.push(4, true, 20, false);
    ring.push(4, true, 20, false);
    for (unsigned i = 2; i < 32; ++i) ring.push(5, true, i, false);
    ring.push(4, true, 35, false); // overwrite slot zero, but do not remove slot one
    check(ring.consume(4, true, 25, true), "Overwritten slot zero is still first");
    check(ring.consume(4, true, 4, true), "Slot one retained earlier edge");
    check(!ring.consume(4, true, 25, true), "No stale overwritten record survives");
    ring.clear();
    check(!ring.consume(5, true, 7, true), "Reset drops all old shortcut edges");
}

void differential() {
    action75::RecentInputEdges actual;
    Reference expected;
    std::mt19937 rng{123475};
    std::uint32_t clock = 0xfffffff0u;
    for (unsigned i = 0; i < 1000000; ++i) {
        clock += static_cast<std::uint32_t>(rng() % 9);
        const auto usage = static_cast<std::uint16_t>(rng() % 10 + 4);
        const auto time = clock - static_cast<std::uint32_t>(rng() % 64);
        const bool down = rng() % 2 != 0;
        const bool hook = rng() % 2 != 0;
        const auto op = rng() % 100;
        if (op < 54) {
            actual.push(usage, down, time, hook);
            expected.push(usage, down, time, hook);
        } else if (op < 99) {
            check(actual.consume(usage, down, time, hook) == expected.consume(usage, down, time, hook),
                  "Differential shortcut trace mismatch");
        } else {
            actual.clear();
            expected.clear();
        }
    }
}
} // namespace

int main() {
    try {
        cases();
        differential();
        std::cout << "Recent input edge parity passed (1,000,000 randomized operations)\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
