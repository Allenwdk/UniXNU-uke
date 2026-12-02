// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "../UkeGlesDiscovery.h"
#include <cassert>
#include <map>
#include <string>
#include <variant>

using Property = std::variant<std::string, bool>;
struct Accelerator {
    std::map<std::string, Property> properties;
    unsigned calls = 0, failAt = 0;
    bool setProperty(const char *key, const char *value) {
        if (++calls == failAt) return false;
        properties[key] = std::string(value); return true;
    }
    bool setProperty(const char *key, bool value) {
        if (++calls == failAt) return false;
        properties[key] = value; return true;
    }
};

// Replay the property decision in 24A446 gfxInitializeLibrary at
// 0x24b180be4..0x24b180ce4. A missing native name uses the Metal name; with
// both names present an explicit preference overrides the device default.
static std::string selected(const Accelerator &a, int userMetal = -1) {
    auto string = [&](const char *key) {
        auto it = a.properties.find(key);
        return it == a.properties.end() ? std::string() : std::get<std::string>(it->second);
    };
    auto native = string("IOGLESBundleName"), metal = string("IOGLESMetalBundleName");
    if (metal.empty()) return native;
    if (native.empty()) return metal;
    bool useMetal = userMetal >= 0 ? userMetal != 0 :
        std::get<bool>(a.properties.at("IOGLESDefaultUseMetal"));
    return useMetal ? metal : native;
}

int main() {
    Accelerator before;
    before.setProperty("MetalPluginName", "NativeAdrenoMetal");
    assert(selected(before).empty());
    Accelerator fixed = before;
    assert(ukePublishGlesRenderer(&fixed));
    for (int preference : {-1, 0, 1}) assert(selected(fixed, preference) == "AppleMetalGLRenderer");
    assert(std::get<std::string>(fixed.properties.at("MetalPluginName")) == "NativeAdrenoMetal");
    assert(std::holds_alternative<bool>(fixed.properties.at("IOGLESDefaultUseMetal")));
    for (unsigned at = 1; at <= 3; ++at) {
        Accelerator failure; failure.failAt = at;
        assert(!ukePublishGlesRenderer(&failure));
        assert(failure.calls == at);
    }
}
