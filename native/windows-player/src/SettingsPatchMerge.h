#pragma once

#include <cstring>
#include <string_view>
#include <nlohmann/json.hpp>

namespace action75::worker {
// The caller has bounded the plugin's null-terminated input against the
// destination capacity. Parse and canonicalize even the first callback;
// later commits merge top-level fields in callback order.
template<std::size_t N>
void mergeSettingsPatch(char (&destination)[N], std::string_view patch) noexcept {
    if (patch.empty()) return;
    try {
        auto values = nlohmann::json::parse(patch.begin(), patch.end());
        if (!values.is_object()) return;
        if (destination[0]) {
            auto prior = nlohmann::json::parse(destination);
            prior.update(values);
            values.swap(prior);
        }
        const auto merged = values.dump();
        if (merged.size() < N)
            std::memcpy(destination, merged.c_str(), merged.size() + 1);
    } catch (...) {
        // Invalid input or an oversized merge must not replace the last patch.
    }
}
} // namespace action75::worker
