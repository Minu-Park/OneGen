// Plugin SDK v1 discovery against the synthetic GenTL producer: the Interface/camera tree,
// stable ids, exclusive keys, partial producer failure and total search failure.
// Usage: test_plugin_devices <SyntheticGenTL.cti> <FailingInitProducer.cti>
#include "OneGenDevices.h"

#include <cassert>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <string>

namespace {

struct TestPlugin final : onegen::sdkplugin::OneGenPlugin {
    using onegen::sdkplugin::OneGenPlugin::createDevice;
    using onegen::sdkplugin::OneGenPlugin::findDevices;
    using onegen::sdkplugin::OneGenPlugin::setSearchFiles;
};

struct Scopes : onegen::sdkplugin::GenApiDevice {
    using onegen::sdkplugin::GenApiDevice::scopeOf;
};

bool hasDetail(const playground::DeviceInfo& info, const std::string& name, const std::string& value)
{
    for (const auto& detail : info.details)
        if (detail.first == name && detail.second == value) return true;
    return false;
}

}  // namespace

int main(int argc, char** argv)
{
    assert(argc == 3);
    const auto synthetic = std::filesystem::canonical(argv[1]).string();
    const auto failing = std::filesystem::canonical(argv[2]).string();
    const char* interfaceType = std::getenv("ONEGEN_SYNTHETIC_INTERFACE_TYPE");
    const bool gev = interfaceType && std::string(interfaceType) == "GEV";

    // Scripts and favorites keep these names, so no session and no stream selection may change them.
    const char* const scopes[] = {"RemoteDevice", "DataStream", "Device", "Interface", "System/TL"};
    for (int module = 0; module < 5; ++module)
        assert(Scopes::scopeOf(module) == scopes[module]);

    TestPlugin plugin;
    plugin.setSearchFiles({synthetic});
    const auto found = plugin.findDevices();
    assert(found.size() == 2);

    const playground::DeviceInfo* interfaceInfo = nullptr;
    const playground::DeviceInfo* cameraInfo = nullptr;
    for (const auto& info : found)
    {
        if (!info.canCapture) interfaceInfo = &info;
        else cameraInfo = &info;
    }
    assert(interfaceInfo && cameraInfo);
    assert(!interfaceInfo->id.empty() && !cameraInfo->id.empty());
    assert(cameraInfo->parentId == interfaceInfo->id);
    assert(hasDetail(*cameraInfo, "Serial number", "SYNTH-0001"));
    assert(hasDetail(*cameraInfo, "Model", "Synthetic Camera"));
    if (gev)
    {
        // A GigE camera is claimed per serial; its Interface stays shared.
        assert(interfaceInfo->exclusiveKey.empty());
        assert(cameraInfo->exclusiveKey == playground::cameraKey("SYNTH-0001"));
    }
    else
    {
        // The synthetic CXP board carries no SN_ token, so neither device takes a claim key.
        assert(interfaceInfo->exclusiveKey.empty());
        assert(cameraInfo->exclusiveKey.empty());
        assert(hasDetail(*interfaceInfo, "Claim", "Exclusive board"));
    }

    assert(plugin.createDevice(*interfaceInfo) != nullptr);
    assert(plugin.createDevice(*cameraInfo) != nullptr);

    // One failing producer does not lose the devices of the other.
    plugin.setSearchFiles({synthetic, failing});
    const auto partial = plugin.findDevices();
    assert(partial.size() == 2);

    // When every producer fails, the search itself fails.
    plugin.setSearchFiles({failing});
    bool refused = false;
    try {
        (void)plugin.findDevices();
    } catch (const std::exception& error) {
        refused = std::string(error.what()).find("Producer inactive") != std::string::npos;
    }
    assert(refused);

    std::cout << "Plugin SDK v1 discovery passed.\n";
    return 0;
}
