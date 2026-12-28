#pragma once

/** @file OneGenDeviceIds.h @brief Path-independent public device ids and catalog checks. */

#include "OneGenTypes.h"

#include <Playground/DevicePlugin.h>

#include <map>
#include <string>
#include <vector>

namespace onegen::sdkplugin::device_ids {

/** Canonical producer path, retained for internal routing, claims and producer details. */
std::string producerKeyOf(const std::string& cti);

/** File name of the canonical producer path, the path-independent public id component. */
std::string producerFileNameOf(const std::string& cti);

/** Escapes '%' and the id separators so public ids stay readable unique text. */
std::string escapeIdPart(const std::string& part);
std::string interfaceIdOf(const std::string& producerFileName, const std::string& interfaceId);
std::string cameraIdOf(const std::string& producerFileName, const std::string& interfaceId,
                       const std::string& deviceId);

/** Public entries and lookup maps built together so an ambiguous id publishes nothing. */
struct PublicDeviceCatalog {
    std::vector<playground::DeviceInfo> entries;
    std::map<std::string, InterfaceInfo> interfacesById;
    std::map<std::string, DeviceInfo> devicesById;
};

/**
 * Builds public entries and lookup maps from discovered producers.
 * Throws DeviceError when different canonical producer paths yield the same public id.
 */
PublicDeviceCatalog buildPublicDeviceCatalog(const std::vector<InterfaceInfo>& interfaces,
                                             const std::vector<DeviceInfo>& devices);

}  // namespace onegen::sdkplugin::device_ids
