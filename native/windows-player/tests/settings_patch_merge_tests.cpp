#include "SettingsPatchMerge.h"
#include <cstring>
#include <iostream>
#include <random>
#include <stdexcept>
#include <string>

namespace {
constexpr std::size_t Capacity = 16 * 1024 + 1;
using Patch = char[Capacity];

void require(bool condition, const char* why) {
    if (!condition) throw std::runtime_error(why);
}

// Freeze the original object parse/update/dump transformation. Caller
// length validation is an independent guard in NativePluginWorker, unchanged.
void reference(Patch& destination, const std::string& input) noexcept {
    try {
        auto values = nlohmann::json::parse(input);
        if (!values.is_object()) return;
        auto prior = destination[0] ? nlohmann::json::parse(destination) : nlohmann::json::object();
        prior.update(values);
        auto merged = prior.dump();
        if (merged.size() < sizeof(destination))
            std::memcpy(destination, merged.c_str(), merged.size() + 1);
    } catch (...) {
    }
}

void cases() {
    using action75::worker::mergeSettingsPatch;
    Patch actual{};
    mergeSettingsPatch(actual, R"({ "z": 1, "a": 2, "z": 3 })");
    require(std::string(actual) == R"({"a":2,"z":3})", "First callback must stay canonical");
    mergeSettingsPatch(actual, R"({"a":{"x":4},"z":null})");
    mergeSettingsPatch(actual, R"({"a":{"y":5},"b":true})");
    require(std::string(actual) == R"({"a":{"y":5},"b":true,"z":null})", "Later commits must overwrite top-level values in order");
    const std::string accepted = actual;
    for (auto bad : {"", "{", "[1,2]", "null", "true", "4"})
        mergeSettingsPatch(actual, bad);
    require(actual == accepted, "Malformed or nonobject input changed accepted settings");
    // The input itself is below the wire bound, but its combination with the
    // existing patch would exceed that bound. Preserve the previous result.
    actual[0] = 0;
    const std::string nearLimit = "{\"a\":\"" + std::string(Capacity - 9, 'x') + "\"}";
    require(nearLimit.size() == Capacity - 1, "Fixture must be exactly at wire limit");
    mergeSettingsPatch(actual, nearLimit);
    require(actual == nearLimit, "Largest valid canonical patch was rejected");
    mergeSettingsPatch(actual, R"({"b":1})");
    require(actual == nearLimit, "Oversized merge changed accepted patch");
    mergeSettingsPatch(actual, R"({"a":null})");
    require(std::string(actual) == R"({"a":null})", "Small overwrite after overflow must still work");
}

void differential() {
    using action75::worker::mergeSettingsPatch;
    Patch actual{}, expected{};
    std::mt19937 rng{75124};
    for (unsigned i = 0; i < 100000; ++i) {
        if (rng() % 5 == 0) actual[0] = expected[0] = 0;
        std::string patch;
        switch (rng() % 8) {
        case 0: patch = "not JSON"; break;
        case 1: patch = R"(["array",1])"; break;
        case 2: patch = R"({"dup":1,"dup":2,"nested":{"old":false},"unicode":"\u58c1\u7eb8"})"; break;
        case 3: patch = R"({"nested":{"new":true},"dup":null})"; break;
        case 4: patch = "{\"huge\":\"" + std::string(Capacity - 12, 'a') + "\"}"; break;
        default:
            patch = nlohmann::json{{"x", rng() % 100},
                                    {"k" + std::to_string(rng() % 20), bool(rng() % 2)}}.dump();
            break;
        }
        reference(expected, patch);
        mergeSettingsPatch(actual, patch);
        require(std::strcmp(actual, expected) == 0, "Randomized callback merge parity");
    }
}
} // namespace

int main() {
    try {
        cases();
        differential();
        std::cout << "Settings patch merge parity passed (100,000 randomized callbacks)\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
