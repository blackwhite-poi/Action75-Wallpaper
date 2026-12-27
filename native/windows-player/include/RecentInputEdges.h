#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#if defined(_MSC_VER)
#include <intrin.h>
#endif

namespace action75 {
// Match the other source's duplicate edge, not a new event from that same
// source. Keep the old physical slot order when several entries could match.
// This bounded ring retains records only for duplicate matching; no input is logged.
class RecentInputEdges {
public:
    bool consume(std::uint16_t usage, bool down, std::uint32_t time, bool byHook) noexcept {
        auto& candidates = pending_[bucket(usage, !byHook)];
        auto remaining = candidates;
        while (remaining) {
            const auto i = firstSetBit(remaining);
            remaining &= remaining - 1;
            const auto& item = edges_[i];
            // The DWORD message clock wraps at 2^32 milliseconds.
            const std::uint32_t delta = item.time - time;
            if (item.byHook != byHook && item.usage == usage && item.down == down &&
                (delta <= 16u || delta >= std::uint32_t(0) - 16u)) {
                candidates &= ~(std::uint32_t(1) << i);
                return true;
            }
        }
        return false;
    }

    void push(std::uint16_t usage, bool down, std::uint32_t time, bool byHook) noexcept {
        const auto bit = std::uint32_t(1) << next_;
        auto& slot = edges_[next_];
        pending_[bucket(slot.usage, slot.byHook)] &= ~bit;
        slot = {time, usage, down, byHook};
        pending_[bucket(usage, byHook)] |= bit;
        next_ = (next_ + 1) % edges_.size();
    }

    void clear() noexcept {
        edges_ = {};
        pending_ = {};
        next_ = 0;
    }

private:
    // Called only with a nonzero mask. Enumerate valid slots in ascending
    // index order without examining the unused slots.
    static unsigned firstSetBit(std::uint32_t mask) noexcept {
#if defined(_MSC_VER)
        unsigned long index = 0;
        _BitScanForward(&index, mask);
        return static_cast<unsigned>(index);
#elif defined(__GNUC__) || defined(__clang__)
        return static_cast<unsigned>(__builtin_ctz(mask));
#else
        unsigned index = 0;
        while (!(mask & 1u)) { mask >>= 1; ++index; }
        return index;
#endif
    }

    struct Edge {
        std::uint32_t time;
        std::uint16_t usage;
        bool down, byHook;
    };
    std::array<Edge, 32> edges_{};
    // Partition by source and low usage bits. Collisions still go through
    // the full comparison, in the same physical slot order as before.
    static constexpr unsigned bucket(std::uint16_t usage, bool hook) noexcept {
        return (usage & 15u) + (hook ? 16u : 0u);
    }
    std::array<std::uint32_t, 32> pending_{};
    std::size_t next_ = 0;
};
} // namespace action75
