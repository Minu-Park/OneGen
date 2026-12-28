// Plugin SDK v1 discovery against the synthetic GenTL producer: the Interface/camera tree,
// stable ids, exclusive keys, partial producer failure and total search failure.
// Usage: test_plugin_devices <SyntheticGenTL.cti> <FailingInitProducer.cti>
#include "OneGenDevices.h"
#include "Internal/NodeMap.h"

#include <cassert>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
#include <dlfcn.h>
#include <unistd.h>
#endif

namespace {

struct TestPlugin final : onegen::sdkplugin::OneGenPlugin {
    using onegen::sdkplugin::OneGenPlugin::createDevice;
    using onegen::sdkplugin::OneGenPlugin::findDevices;
    using onegen::sdkplugin::OneGenPlugin::setSearchFiles;
};

struct Scopes : onegen::sdkplugin::GenApiDevice {
    using onegen::sdkplugin::GenApiDevice::scopeOf;
    using onegen::sdkplugin::GenApiDevice::editorOf;
};

void featureEditors()
{
    const char* xml = R"XML(<?xml version="1.0" encoding="utf-8"?>
<RegisterDescription ModelName="EditorTest" VendorName="OneGen" StandardNameSpace="None"
    SchemaMajorVersion="1" SchemaMinorVersion="1" SchemaSubMinorVersion="0"
    MajorVersion="1" MinorVersion="0" SubMinorVersion="0"
    ProductGuid="2D932CC6-EB68-4df9-8D9D-7D2DA4A0D108"
    VersionGuid="02A80B24-C52C-45f6-B295-72B2167D71A9"
    xmlns="http://www.genicam.org/GenApi/Version_1_1">
  <Category Name="Root">
    <pFeature>HexValue</pFeature><pFeature>IpValue</pFeature>
    <pFeature>MacValue</pFeature><pFeature>DecimalValue</pFeature>
    <pFeature>LinearValue</pFeature>
  </Category>
  <Integer Name="HexValue"><Value>17</Value><Representation>HexNumber</Representation></Integer>
  <Integer Name="IpValue"><Value>17</Value><Representation>IPV4Address</Representation></Integer>
  <Integer Name="MacValue"><Value>17</Value><Representation>MACAddress</Representation></Integer>
  <Integer Name="DecimalValue"><Value>17</Value><Representation>PureNumber</Representation></Integer>
  <Float Name="LinearValue"><Value>1.5</Value><Representation>Linear</Representation></Float>
</RegisterDescription>)XML";
    onegen::NodeMap map;
    onegen::load_string_nodemap(map, xml);
    const char* names[] = {"HexValue", "IpValue", "MacValue", "DecimalValue", "LinearValue"};
    const char* representations[] = {"Hexadecimal", "IPv4", "MAC address", "Decimal", "Linear"};
    int failures = 0;
    for (int i = 0; i < 5; ++i)
    {
        const auto feature = onegen::snapshot(map.find(names[i]));
        assert(feature.representation == representations[i]);
        assert(feature.kind == (i == 4 ? onegen::NodeKind::Float : onegen::NodeKind::Integer));
        if (i == 4) assert(feature.float_value == 1.5);
        else assert(feature.int_value == 17);
        const auto expected = i < 3 ? playground::ParameterEditor::Text
                                    : playground::ParameterEditor::Automatic;
        if (Scopes::editorOf(feature) != expected)
        {
            std::cerr << "Unexpected editor hint for " << representations[i] << '\n';
            ++failures;
        }
    }
    assert(failures == 0);
}

bool hasDetail(const playground::DeviceInfo& info, const std::string& name, const std::string& value)
{
    for (const auto& detail : info.details)
        if (detail.first == name && detail.second == value) return true;
    return false;
}

}  // namespace

int main(int argc, char** argv)
{
    featureEditors();
    if (argc == 2 && std::string(argv[1]) == "--feature-editors")
    {
        std::cout << "Feature editor hints passed.\n";
        return 0;
    }
    assert(argc == 4);
    const auto synthetic = std::filesystem::canonical(argv[1]).string();
    const auto failing = std::filesystem::canonical(argv[2]).string();
    const auto guardProbe = std::filesystem::canonical(argv[3]);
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

    // A ModuleGuard refusal is reported as a partial search problem with an empty list
    // instead of failing the plugin search.
#ifdef _WIN32
    const auto root = std::filesystem::temp_directory_path()
        / ("onegen-plugin-guard-" + std::to_string(GetCurrentProcessId()));
#else
    const auto root = std::filesystem::temp_directory_path()
        / ("onegen-plugin-guard-" + std::to_string(getpid()));
#endif
    std::filesystem::remove_all(root);
    std::filesystem::create_directories(root);
    const auto refusedCti = root / "Refused.cti";
    {
        std::ofstream(refusedCti, std::ios::binary) << "not a library";
        std::ofstream(root / guardProbe.filename(), std::ios::binary) << "different build";
    }
#ifdef _WIN32
    const auto probeModule = LoadLibraryW(guardProbe.wstring().c_str());
    assert(probeModule);
#else
    void* const probeModule = dlopen(guardProbe.c_str(), RTLD_NOW);
    assert(probeModule);
#endif
    TestPlugin refusedPlugin;
    refusedPlugin.setSearchFiles({refusedCti.string()});
    assert(refusedPlugin.findDevices().empty());
    // A real initialization failure next to a refused producer still fails hard.
    refusedPlugin.setSearchFiles({failing, refusedCti.string()});
    bool hardFailure = false;
    try {
        (void)refusedPlugin.findDevices();
    } catch (const std::exception& error) {
        hardFailure = std::string(error.what()).find("Producer inactive") != std::string::npos;
    }
    assert(hardFailure);
#ifdef _WIN32
    FreeLibrary(probeModule);
#else
    dlclose(probeModule);
#endif
    std::filesystem::remove_all(root);

    std::cout << "Plugin SDK v1 discovery passed.\n";
    return 0;
}
