#include "PlayerConfig.h"
#include "ScanTranslation.h"

#include <algorithm>
#include <cstdint>
#include <iostream>
#include <stdexcept>
#include <type_traits>
#include <utility>

namespace {
void require(bool condition, const char* why) {
    if (!condition) throw std::runtime_error(why);
}

void scanParity() {
    static_assert(std::is_trivially_copyable<action75::ScanKey>::value,
                  "Translation must not construct an owning key-name string");
    // Frozen from d1c2b11's original table and precedence, including all
    // out-of-range scans and each special virtual key with both E0/E1 flags.
    std::uint64_t hash = 14695981039346656037ull;
    const auto add = [&](std::uint8_t value) { hash = (hash ^ value) * 1099511628211ull; };
    for (unsigned scan = 0; scan <= 65535; ++scan)
        for (bool extended : {false, true})
            for (bool e1 : {false, true})
                for (auto vk : {0u, 0x13u, 0x2cu, 255u}) {
                    const auto key = action75::translateScan(static_cast<std::uint16_t>(scan), extended, e1,
                                                             static_cast<std::uint16_t>(vk));
                    add(bool(key));
                    if (key) {
                        add(key->usage & 255);
                        add(key->usage >> 8);
                        for (unsigned char c : key->code) add(c);
                        add(0);
                    }
                }
    require(hash == 0xfdb17a49f1000e84ull, "Scan translation differs from frozen baseline");
}

void verifyUsage(const action75::PlayerConfig& config) {
    const auto& keys = config.keys();
    for (unsigned usage = 0; usage <= 65535; ++usage) {
        const auto expected = std::find_if(keys.begin(), keys.end(),
            [usage](const auto& key) { return key.usage == usage; });
        const auto* actual = config.findUsage(static_cast<std::uint16_t>(usage));
        require(actual == (expected == keys.end() ? nullptr : &*expected),
                "Usage lookup differs from linear reference");
    }
}

void configParity(const std::filesystem::path& root) {
    verifyUsage(action75::PlayerConfig{});
    const auto original = action75::PlayerConfig::load(root);
    require(original.keys().size() == 83, "Actual default map must have 83 keys");
    verifyUsage(original);
    const auto relay = action75::PlayerConfig::captureMapping("VID_1CA6&PID_1A0B");
    require(relay.keys().size() == 228 &&
            relay.deviceGroup == "VID_1CA6&PID_1A0B", "Relay identity/config changed");
    for (const auto& key : relay.keys()) {
        require(key.x == 0 && key.y == 0 && key.usage >= 4 && key.usage <= 0xe7,
                "Relay must contain only its bounded usage range");
        if (key.usage != 0xe4 && key.usage != 0xe6)
            require(key.code.empty(), "Relay must not introduce key names beyond Fn anchors");
    }
    const auto fn = relay.fnKey();
    require(fn && fn->usage == 0 && fn->code == "Fn" &&
            relay.findUsage(0) == nullptr, "Fn remains a synthetic release with no USB usage");
    verifyUsage(relay);
    auto copy = relay;
    verifyUsage(copy);
    auto moved = std::move(copy);
    verifyUsage(moved);
    moved = original;
    verifyUsage(moved);
    // Ports with sparse maps and the largest legal wire usage.
    const nlohmann::json sparse = {{"coordinateSpace", {1920, 555}}, {"keys", {
        {{"code", "Last"}, {"usage", 255}, {"x", 1920}, {"y", 555}},
        {{"code", "First"}, {"usage", 1}, {"x", 0}, {"y", 0}},
        {{"code", "Middle"}, {"usage", 44}, {"x", 960}, {"y", 270}}
    }}};
    const auto candidate = action75::PlayerConfig::fromDocuments(sparse, nullptr);
    verifyUsage(candidate);
    moved = candidate;
    verifyUsage(moved);
    std::string error;
    require(!moved.tryReload(root / "__missing_input_lookup_test_root__", error), "Reload failure not reported");
    verifyUsage(moved);
    require(moved.keys().size() == 3, "Failed reload changed mapping");
    require(moved.tryReload(root, error), "Valid reload failed");
    verifyUsage(moved);
    require(moved.keys().size() == 83, "Reload did not replace mapping");
}
} // namespace

int main(int argc, char** argv) {
    try {
        require(argc == 2, "Expected project root");
        scanParity();
        configParity(argv[1]);
        std::cout << "Input lookup parity passed: 1,048,576 scan cases and exhaustive usage maps\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
