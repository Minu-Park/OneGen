#include "OneGenDevices.h"
#include "OneGenDeviceIds.h"

#include "Internal/FixedBufferSink.h"
#include "OneGen.h"
#include "OneGenLog.h"
#include "OneGenNode.h"
#include "ProducerCoordinator.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <limits>
#include <sstream>
#include <utility>

using namespace playground;

namespace onegen::sdkplugin {
namespace device_ids {

std::string producerKeyOf(const std::string& cti)
{
    const std::filesystem::path path(cti);
    std::error_code error;
    const auto canonical = std::filesystem::weakly_canonical(path, error);
    return (error ? path.lexically_normal() : canonical).string();
}

std::string producerFileNameOf(const std::string& cti)
{
    return std::filesystem::path(producerKeyOf(cti)).filename().string();
}

std::string escapeIdPart(const std::string& part)
{
    std::string result;
    result.reserve(part.size());
    for (const char character : part)
    {
        if (character == '%') result += "%25";
        else if (character == '/') result += "%2F";
        else if (character == '\\') result += "%5C";
        else result.push_back(character);
    }
    return result;
}

std::string interfaceIdOf(const std::string& producerFileName, const std::string& interfaceId)
{
    return "iface:" + escapeIdPart(producerFileName) + "/" + escapeIdPart(interfaceId);
}

std::string cameraIdOf(const std::string& producerFileName, const std::string& interfaceId,
                       const std::string& deviceId)
{
    return "cam:" + escapeIdPart(producerFileName) + "/" + escapeIdPart(interfaceId) + "/"
         + escapeIdPart(deviceId);
}

}  // namespace device_ids

namespace {

constexpr std::array<const char*, 5> kModuleNames{
    "RemoteDevice", "DataStream", "Device", "Interface", "System/TL"};
constexpr std::uint32_t kDirectSlots = 64;

std::string joinKey(const std::string& first, const std::string& second)
{
    return first + '\0' + second;
}

/** Last `SN_<serial>` token of a producer InterfaceID, as the board claim key source. */
std::string boardSerialToken(const std::string& interfaceId)
{
    std::string found;
    for (std::size_t index = 0; index + 2U < interfaceId.size(); ++index)
    {
        if (index != 0U && interfaceId[index - 1U] != ' ' && interfaceId[index - 1U] != '\t') continue;
        const char first = interfaceId[index];
        const char second = interfaceId[index + 1U];
        if (!((first == 'S' || first == 's') && (second == 'N' || second == 'n')
              && interfaceId[index + 2U] == '_')) continue;
        const auto end = interfaceId.find_first_of(" \t\r\n", index);
        found = interfaceId.substr(index, end == std::string::npos ? std::string::npos : end - index);
    }
    return found;
}

std::optional<ParameterType> parameterTypeOf(NodeKind kind)
{
    switch (kind)
    {
    case NodeKind::Integer: return ParameterType::Integer;
    case NodeKind::Float: return ParameterType::Real;
    case NodeKind::Boolean: return ParameterType::Boolean;
    case NodeKind::String: return ParameterType::Text;
    case NodeKind::Enumeration: return ParameterType::Choice;
    default: return std::nullopt;
    }
}

std::optional<ParameterValue> scalarOf(const FeatureNode& node)
{
    if (!node.readable || !node.observation_error.empty()) return std::nullopt;
    switch (node.kind)
    {
    case NodeKind::Integer: return ParameterValue{node.int_value};
    case NodeKind::Float:
        if (!std::isfinite(node.float_value)) return std::nullopt;
        return ParameterValue{node.float_value};
    case NodeKind::Boolean: return ParameterValue{node.bool_value};
    case NodeKind::String: return ParameterValue{node.string_value};
    case NodeKind::Enumeration: return ParameterValue{node.enum_value};
    default: return std::nullopt;
    }
}

/** Builds the live state of one node; `writable` may be tightened by the endpoint. */
ParameterState stateFromNode(const FeatureNode& node, bool writable)
{
    if (!node.observation_error.empty())
        throw DeviceError(node.observation_error, DeviceErrorKind::Failed);
    ParameterState state;
    state.readable = node.readable;
    state.writable = writable;
    if (node.kind == NodeKind::Float
        && (node.readable && !std::isfinite(node.float_value)
            || !std::isfinite(node.float_min) || !std::isfinite(node.float_max)
            || !std::isfinite(node.float_inc)))
        throw DeviceError("Non-finite numeric observation.", DeviceErrorKind::Failed);
    state.value = scalarOf(node);
    if (node.kind == NodeKind::Integer)
    {
        state.minimum = ParameterValue{node.int_min};
        state.maximum = ParameterValue{node.int_max};
        state.step = ParameterValue{node.int_inc};
    }
    else if (node.kind == NodeKind::Float)
    {
        state.minimum = ParameterValue{node.float_min};
        state.maximum = ParameterValue{node.float_max};
        if (node.float_inc > 0.0) state.step = ParameterValue{node.float_inc};
    }
    else if (node.kind == NodeKind::Enumeration)
    {
        state.choices = node.enum_entries;
    }
    if (!state.readable && !state.writable)
        state.unavailableReason = "Node is not currently accessible.";
    return state;
}

/** Converts one validated parameter value to the GenApi setter operation and text. */
std::pair<std::string, std::string> setterOf(ParameterType type, const ParameterValue& value)
{
    switch (type)
    {
    case ParameterType::Integer:
        if (!std::holds_alternative<std::int64_t>(value))
            throw DeviceError("An integer value is required.", DeviceErrorKind::InvalidValue);
        return {"int", std::to_string(std::get<std::int64_t>(value))};
    case ParameterType::Real:
    {
        if (!std::holds_alternative<double>(value))
            throw DeviceError("A numeric value is required.", DeviceErrorKind::InvalidValue);
        const double number = std::get<double>(value);
        if (!std::isfinite(number))
            throw DeviceError("A finite numeric value is required.", DeviceErrorKind::InvalidValue);
        std::array<char, 64> buffer{};
        const auto converted = std::to_chars(buffer.data(), buffer.data() + buffer.size(), number);
        if (converted.ec != std::errc{})
            throw DeviceError("The numeric value cannot be encoded.", DeviceErrorKind::InvalidValue);
        return {"float", std::string(buffer.data(), converted.ptr)};
    }
    case ParameterType::Boolean:
        if (!std::holds_alternative<bool>(value))
            throw DeviceError("A Boolean value is required.", DeviceErrorKind::InvalidValue);
        return {"bool", std::get<bool>(value) ? "1" : "0"};
    case ParameterType::Choice:
    case ParameterType::Text:
        if (!std::holds_alternative<std::string>(value))
            throw DeviceError("A text value is required.", DeviceErrorKind::InvalidValue);
        return {type == ParameterType::Choice ? "enum" : "string", std::get<std::string>(value)};
    }
    throw DeviceError("The parameter cannot be written.", DeviceErrorKind::InvalidValue);
}

DeviceErrorKind writeErrorKind(producer::NodeWriteStatus status)
{
    switch (status)
    {
    case producer::NodeWriteStatus::Conflict: return DeviceErrorKind::InvalidValue;
    case producer::NodeWriteStatus::Unavailable: return DeviceErrorKind::Unavailable;
    case producer::NodeWriteStatus::BackendFailure: return DeviceErrorKind::Failed;
    case producer::NodeWriteStatus::Success: return DeviceErrorKind::Failed;
    }
    return DeviceErrorKind::Failed;
}

/** Why one AcquisitionMode value cannot be used, or nothing when it can. */
std::string modeUnavailable(const FeatureNode* node, const char* mode)
{
    if (!node || node->name.empty()) return "The device has no AcquisitionMode feature.";
    if (!node->writable) return "AcquisitionMode is not writable in the device's current state.";
    if (node->kind != NodeKind::Enumeration) return "AcquisitionMode is not an enumeration.";
    if (std::find(node->enum_entries.begin(), node->enum_entries.end(), mode) == node->enum_entries.end())
        return std::string("AcquisitionMode does not offer ") + mode + ".";
    return {};
}

std::string segmentOf(const FeatureNode& node)
{
    return node.display_name.empty() ? node.name : node.display_name;
}

int moduleIndexOf(const std::string& name)
{
    for (int index = 0; index < static_cast<int>(kModuleNames.size()); ++index)
        if (name == kModuleNames[index]) return index;
    return -1;
}

std::string argumentText(ActionCall& call, const std::string& name, const std::string& question,
                         const std::vector<std::string>& choices)
{
    const ParameterValue* argument = call.argument(name);
    if (!argument) call.ask(name, question, choices);
    if (!std::holds_alternative<std::string>(*argument))
        throw DeviceError("A text value is required for \"" + name + "\".", DeviceErrorKind::InvalidValue);
    return std::get<std::string>(*argument);
}

}  // namespace

namespace device_ids {

PublicDeviceCatalog buildPublicDeviceCatalog(const std::vector<InterfaceInfo>& interfaces,
                                             const std::vector<DeviceInfo>& devices)
{
    PublicDeviceCatalog catalog;
    for (const auto& info : interfaces)
    {
        const std::string ctiKey = producerKeyOf(info.cti_path);
        const std::string ctiFileName = producerFileNameOf(info.cti_path);
        const std::string id = interfaceIdOf(ctiFileName, info.id);
        const auto inserted = catalog.interfacesById.emplace(id, info);
        if (!inserted.second)
        {
            const std::string existingKey = producerKeyOf(inserted.first->second.cti_path);
            if (existingKey == ctiKey) continue;
            throw DeviceError("Ambiguous public interface ID \"" + id + "\": CTI filename \""
                                  + ctiFileName + "\" matches different producer paths \""
                                  + existingKey + "\" and \"" + ctiKey + "\".",
                              DeviceErrorKind::Failed);
        }
        playground::DeviceInfo entry;
        entry.id = id;
        entry.name = info.display_name.empty() ? info.id : info.display_name;
        entry.canCapture = false;
        entry.details.push_back({"Producer", info.cti_path});
        entry.details.push_back({"Interface ID", info.id});
        if (!info.tl_type.empty()) entry.details.push_back({"Type", info.tl_type});
        if (!info.vendor.empty()) entry.details.push_back({"Vendor", info.vendor});
        const auto scope = interfaceClaimScope(info.tl_type);
        entry.details.push_back({"Claim", scope == InterfaceClaimScope::Camera ? "Shared per camera"
                                                                                : "Exclusive board"});
        if (scope != InterfaceClaimScope::Camera)
            entry.exclusiveKey = frameGrabberKey(boardSerialToken(info.id));
        catalog.entries.push_back(std::move(entry));
    }
    for (const auto& device : devices)
    {
        const std::string ctiKey = producerKeyOf(device.cti_path);
        const std::string ctiFileName = producerFileNameOf(device.cti_path);
        const std::string id = cameraIdOf(ctiFileName, device.interface_id, device.id);
        const auto inserted = catalog.devicesById.emplace(id, device);
        if (!inserted.second)
        {
            const std::string existingKey = producerKeyOf(inserted.first->second.cti_path);
            if (existingKey == ctiKey) continue;
            throw DeviceError("Ambiguous public camera ID \"" + id + "\": CTI filename \""
                                  + ctiFileName + "\" matches different producer paths \""
                                  + existingKey + "\" and \"" + ctiKey + "\".",
                              DeviceErrorKind::Failed);
        }
        playground::DeviceInfo entry;
        entry.id = id;
        entry.name = device.display_name.empty() ? device.id : device.display_name;
        entry.parentId = interfaceIdOf(ctiFileName, device.interface_id);
        if (!device.model.empty()) entry.details.push_back({"Model", device.model});
        if (!device.serial.empty()) entry.details.push_back({"Serial number", device.serial});
        if (!device.vendor.empty()) entry.details.push_back({"Vendor", device.vendor});
        if (!device.user_defined_name.empty())
            entry.details.push_back({"User-defined name", device.user_defined_name});
        if (!device.ip.empty()) entry.details.push_back({"IP address", device.ip});
        if (!device.tl_type.empty()) entry.details.push_back({"Type", device.tl_type});
        entry.details.push_back({"Producer", device.cti_path});
        entry.details.push_back({"Interface ID", device.interface_id});
        if (interfaceClaimScope(device.tl_type) == InterfaceClaimScope::Camera)
            entry.exclusiveKey = cameraKey(device.serial);
        catalog.entries.push_back(std::move(entry));
    }
    return catalog;
}

}  // namespace device_ids

// GenApiDevice -------------------------------------------------------------------------------------

ParameterEditor GenApiDevice::editorOf(const FeatureNode& node)
{
    if ((node.kind == NodeKind::Integer || node.kind == NodeKind::Float)
        && (node.representation == "Hexadecimal" || node.representation == "IPv4"
            || node.representation == "MAC address"))
        return ParameterEditor::Text;
    return ParameterEditor::Automatic;
}

bool GenApiDevice::paramWritable(int, const FeatureNode& node)
{
    return node.writable;
}

std::string GenApiDevice::restoreRefused(int)
{
    return {};
}

std::string GenApiDevice::scopeOf(int module)
{
    return kModuleNames[static_cast<std::size_t>(module)];
}

void GenApiDevice::declareNode(int module, const FeatureNode& node, const std::vector<std::string>& group)
{
    if (node.kind == NodeKind::Category)
    {
        auto childGroup = group;
        childGroup.push_back(segmentOf(node));
        for (const auto& child : node.children) declareNode(module, child, childGroup);
        return;
    }
    if (const auto type = parameterTypeOf(node.kind); type || node.kind == NodeKind::Command)
    {
        Parameter parameter;
        parameter.name = node.name;
        parameter.type = type.value_or(ParameterType::Text);
        parameter.displayName = node.display_name;
        parameter.description = node.description;
        parameter.unit = node.unit;
        parameter.group = group;
        parameter.level = node.visible ? ParameterLevel::Basic : ParameterLevel::Hidden;
        parameter.editor = editorOf(node);
        parameter.scope = scopeOf(module);
        parameter.shared = module == 4;
        for (const auto& selector : node.selecting_features) parameter.selectors.push_back(selector.name);
        const std::string name = node.name;
        const auto read = [this, module, name] {
            FeatureNode current = readNode(module, name);
            return stateFromNode(current, paramWritable(module, current));
        };
        if (node.kind == NodeKind::Command)
        {
            addCommand(parameter, [this, module, name] { runNode(module, name); }, read);
        }
        else
        {
            addParameter(parameter, read,
                [this, module, name, kind = *type](const ParameterValue& value) {
                    writeNode(module, name, kind, value);
                });
        }
    }
    for (const auto& child : node.children) declareNode(module, child, group);
}

void GenApiDevice::declareTree(int module, const FeatureNode& root)
{
    declareNode(module, root, {});
}

void GenApiDevice::addSettingsActions(const std::vector<std::string>& modules)
{
    const auto declared = [modules](const std::string& name) {
        return std::find(modules.begin(), modules.end(), name) != modules.end();
    };

    Action copy{"onegen.copy-module-settings", "Copy module settings",
                "Serialize one module's GenApi feature bag. Camera connections expose RemoteDevice, "
                "DataStream and Device; the Interface connection exposes Interface and System/TL."};
    copy.arguments = {{"module", ParameterType::Choice, "Module", "", true, modules}};
    copy.changesDevice = false;
    addAction(copy, [this, declared, modules](ActionCall& call) {
        const std::string moduleName = argumentText(call, "module", "Select the settings module.", modules);
        const int module = moduleIndexOf(moduleName);
        if (module < 0 || !declared(moduleName))
            throw DeviceError("The settings module is not declared.", DeviceErrorKind::InvalidValue);
        std::string bag;
        try {
            bag = saveFeatures(module);
        } catch (const std::exception& error) {
            throw DeviceError(error.what(), DeviceErrorKind::Failed);
        }
        call.result("module", ParameterValue{moduleName});
        call.result("settings", ParameterValue{bag});
    });

    Action restore{"onegen.restore-module-settings", "Restore module settings",
                   "Restore and verify one module's GenApi feature bag. Stop Live before restoring camera settings."};
    restore.arguments = {{"module", ParameterType::Choice, "Module", "", true, modules},
                         {"settings", ParameterType::Text, "Settings"}};
    addAction(restore, [this, declared, modules](ActionCall& call) {
        const std::string moduleName = argumentText(call, "module", "Select the settings module.", modules);
        const std::string settings = argumentText(call, "settings", "Paste the copied module settings.", {});
        const int module = moduleIndexOf(moduleName);
        if (module < 0 || !declared(moduleName))
            throw DeviceError("The settings module is not declared.", DeviceErrorKind::InvalidValue);
        if (settings.size() > (1U << 25U))
            throw DeviceError("The settings payload exceeds its bound.", DeviceErrorKind::InvalidValue);
        if (const std::string refused = restoreRefused(module); !refused.empty())
            throw DeviceError(refused, DeviceErrorKind::Unavailable);
        try {
            loadFeatures(module, settings);
        } catch (const std::exception& error) {
            throw DeviceError(error.what(), DeviceErrorKind::Failed);
        }
        parametersChanged();
        call.result("module", ParameterValue{moduleName});
        call.result("restored", ParameterValue{true});
    });
}

// CameraDevice -------------------------------------------------------------------------------------

CameraDevice::CameraDevice(std::shared_ptr<SharedState> shared, DeviceInfo device, InterfaceInfo interface)
    : shared_(std::move(shared))
    , device_(std::move(device))
    , interface_(std::move(interface))
    , camera_{device_.vendor, device_.model, device_.serial, {}}
{
}

InterfaceDevice* CameraDevice::interfaceDevice()
{
    return dynamic_cast<InterfaceDevice*>(parent());
}

FeatureNode CameraDevice::readNode(int module, const std::string& name)
{
    if (!lease_ || !lease_->alive())
        throw DeviceError("Device is disconnected.", DeviceErrorKind::Disconnected);
    FeatureNode node;
    try {
        node = lease_->observe_node(module, name).node;
    } catch (const std::exception& error) {
        throw DeviceError(error.what(), DeviceErrorKind::Failed);
    }
    if (node.name != name)
        throw DeviceError("Parameter was not found.", DeviceErrorKind::NotFound);
    return node;
}

void CameraDevice::writeNode(int module, const std::string& name, ParameterType type,
                             const ParameterValue& value)
{
    if (!lease_ || !lease_->alive())
        throw DeviceError("Device is disconnected.", DeviceErrorKind::Disconnected);
    const auto setter = setterOf(type, value);
    const auto expected = lease_->observe_node(module, name);
    const auto written = lease_->write_node_checked(module, name, setter.first, setter.second, expected, true);
    if (written.status != producer::NodeWriteStatus::Success)
        throw DeviceError(written.message.empty() ? "The parameter could not be written." : written.message,
                          writeErrorKind(written.status));
    if (module == 0 && name == "AcquisitionMode") evaluateCaptureAvailability();
}

void CameraDevice::runNode(int module, const std::string& name)
{
    if (!lease_ || !lease_->alive())
        throw DeviceError("Device is disconnected.", DeviceErrorKind::Disconnected);
    const auto expected = lease_->observe_node(module, name);
    const auto written = lease_->write_node_checked(module, name, "execute", "", expected, false);
    if (written.status != producer::NodeWriteStatus::Success)
        throw DeviceError(written.message.empty() ? "The command failed." : written.message,
                          writeErrorKind(written.status));
}

std::string CameraDevice::saveFeatures(int module)
{
    if (!lease_ || !lease_->alive())
        throw DeviceError("Device is disconnected.", DeviceErrorKind::Disconnected);
    return lease_->save_features(module);
}

void CameraDevice::loadFeatures(int module, const std::string& settings)
{
    if (!lease_ || !lease_->alive())
        throw DeviceError("Device is disconnected.", DeviceErrorKind::Disconnected);
    lease_->load_features(module, settings);
}

void CameraDevice::evaluateCaptureAvailability()
{
    std::string singleReason;
    std::string liveReason;
    try {
        const FeatureNode mode = lease_->read_node(0, "AcquisitionMode");
        singleReason = modeUnavailable(&mode, "SingleFrame");
        liveReason = modeUnavailable(&mode, "Continuous");
    } catch (const std::exception& error) {
        singleReason = error.what();
        liveReason = error.what();
    }
    setCaptureUnavailable(CaptureMode::Single, singleReason);
    setCaptureUnavailable(CaptureMode::Live, liveReason);
}

void CameraDevice::showError(const std::string& message, bool clear)
{
    if (clear)
    {
        removeStatus("error");
        return;
    }
    DeviceStatus status;
    status.id = "error";
    status.label = "Connection error";
    status.unavailableReason = message;
    setStatus(std::move(status));
}

void CameraDevice::declareStreamParameters()
{
    const auto snapshot = lease_->parameter_scopes({1});
    const auto& stream = snapshot.modules.front();
    declareTree(1, stream.root);
    if (!stream.nodes.empty()) streamUndeclared_ = false;
}

void CameraDevice::declareCameraParameters()
{
    const producer::ParameterScopeSnapshot snapshot = lease_->parameter_scopes({0, 1, 2});
    for (int module = 0; module < 3; ++module)
        declareTree(module, snapshot.modules[static_cast<std::size_t>(module)].root);

    Parameter stream;
    stream.name = "SelectedDataStream";
    stream.type = ParameterType::Choice;
    stream.displayName = "Data stream";
    stream.description = "The GenTL data stream of this camera. Stop Live before changing the stream.";
    stream.scope = "Device";
    addParameter(stream,
        [this] {
            if (!lease_ || !lease_->alive())
                throw DeviceError("Device is disconnected.", DeviceErrorKind::Disconnected);
            ParameterState state;
            state.readable = true;
            state.writable = !capturing_.load();
            if (capturing_.load())
                state.unavailableReason = "Stop Live before selecting a data stream.";
            for (const auto& info : lease_->data_streams())
                state.choices.push_back(std::to_string(info.index));
            if (state.choices.empty()) state.choices.push_back("0");
            state.value = ParameterValue{std::to_string(lease_->parameter_scopes({1}).stream.index)};
            return state;
        },
        [this](const ParameterValue& value) {
            if (!std::holds_alternative<std::string>(value))
                throw DeviceError("A data stream index is required.", DeviceErrorKind::InvalidValue);
            const std::string& text = std::get<std::string>(value);
            std::uint32_t index = 0;
            const auto parsed = std::from_chars(text.data(), text.data() + text.size(), index);
            if (parsed.ec != std::errc{} || parsed.ptr != text.data() + text.size())
                throw DeviceError("The stream value is not a declared data stream index.",
                                  DeviceErrorKind::InvalidValue);
            if (!lease_ || !lease_->alive())
                throw DeviceError("Device is disconnected.", DeviceErrorKind::Disconnected);
            if (capturing_.load())
                throw DeviceError("Stop Live before selecting a data stream.", DeviceErrorKind::Unavailable);
            const auto streams = lease_->data_streams();
            if (std::none_of(streams.begin(), streams.end(),
                             [&index](const DataStreamInfo& info) { return info.index == index; }))
                throw DeviceError("The stream value is not a declared data stream index.",
                                  DeviceErrorKind::InvalidValue);
            // The parameters belong to the open stream, so none may be left when it closes. The stream
            // stays selected when it does not open, and the next capture or write tries again.
            removeParameters(scopeOf(1));
            streamUndeclared_ = true;
            lease_->select_data_stream(index);
            streamUndeclared_ = false;
            declareStreamParameters();
            evaluateCaptureAvailability();
            parameterChanged("SelectedDataStream", "Device");
        });

    addSettingsActions({"RemoteDevice", "DataStream", "Device"});
}

void CameraDevice::open()
{
    lease_ = shared_->coordinator->open(device_);
    if (InterfaceDevice* interface = interfaceDevice())
    {
        interface->cameraOpened();
        counted_ = true;
    }
    lease_->set_error_callback([this](std::string_view message) {
        const std::string text(message);
        log(playground::LogLevel::Warning, text);
        showError("The camera reported: " + text, false);
    });
    lease_->set_frame_callback([this](const Frame& frame) { onOwnedFrame(frame); });
    lease_->set_live_ended_callback([this](std::string_view reason) {
        if (!single_.load())
            captureFailed(std::string(reason));
        else if (!singleDropped_)
            frameFailed(std::string(reason));
    });
    lease_->set_invalidate_callback([this](int module, std::string_view name) {
        parameterChanged(std::string(name), scopeOf(module));
        if (module == 0 && name == "AcquisitionMode")
            runLater([this] { evaluateCaptureAvailability(); });
    });
    declareCameraParameters();
    evaluateCaptureAvailability();
    watchCamera();
}

void CameraDevice::watchCamera()
{
    runLater([this] {
        if (lease_->lost())
        {
            deviceLost("The camera does not answer any more.");
            return;
        }
        if (streamUndeclared_) declareStreamParameters();
        watchCamera();
    }, std::chrono::seconds(1));
}

void CameraDevice::close()
{
    if (lease_)
    {
        try { stop(); } catch (const std::exception& error) { log(playground::LogLevel::Warning, error.what()); }
        try { lease_->close(); } catch (...) {}
        lease_.reset();
    }
    fixedSink_.reset();
    capturing_.store(false);
    if (counted_)
    {
        counted_ = false;
        if (InterfaceDevice* interface = interfaceDevice()) interface->cameraClosed();
    }
}

void CameraDevice::applyAcquisitionMode(bool single)
{
    if (!lease_ || !lease_->alive())
        throw DeviceError("Device is disconnected.", DeviceErrorKind::Disconnected);
    const char* desired = single ? "SingleFrame" : "Continuous";
    std::string previous;
    std::string current;
    try {
        const FeatureNode mode = lease_->read_node(0, "AcquisitionMode");
        if (!mode.readable)
            throw DeviceError("AcquisitionMode is not readable on this device.", DeviceErrorKind::Unavailable);
        if (mode.kind != NodeKind::Enumeration)
            throw DeviceError("AcquisitionMode is not an enumeration on this device.", DeviceErrorKind::Unavailable);
        if (!mode.writable)
            throw DeviceError("AcquisitionMode is not writable in the device's current state.",
                              DeviceErrorKind::Unavailable);
        if (std::find(mode.enum_entries.begin(), mode.enum_entries.end(), desired) == mode.enum_entries.end())
            throw DeviceError(std::string("AcquisitionMode does not offer ") + desired + ".",
                              DeviceErrorKind::Unavailable);
        previous = mode.enum_value;
        current = previous;
        if (previous != desired)
        {
            const FeatureNode written = lease_->write_node(0, "AcquisitionMode", "enum", desired);
            current = written.enum_value;
            if (current != desired)
                throw DeviceError("AcquisitionMode readback is " + current + " after requesting " + desired + ".",
                                  DeviceErrorKind::Unavailable);
        }
    } catch (const DeviceError&) {
        throw;
    } catch (const std::exception& error) {
        throw DeviceError(std::string("AcquisitionMode could not be written: ") + error.what(),
                          DeviceErrorKind::Unavailable);
    }
    if (previous != current)
    {
        std::ostringstream message;
        message << "AcquisitionMode changed (" << (single ? "single" : "live") << "): "
                << previous << " -> " << current;
        log(playground::LogLevel::Info, message.str());
    }
}

namespace {

/** A frame whose memory the producer fills before its layout is known. */
struct DirectSlot {
    GraphicsFrameBuilder builder;
    std::uint8_t* destination = nullptr;
    std::size_t destinationBytes = 0;
};

}  // namespace

struct CameraDevice::FixedSink final : public detail::FixedBufferSink
{
    explicit FixedSink(CameraDevice& device) noexcept : device_(device) {}

    detail::FixedBufferSet acquire(const std::size_t bytes, const std::size_t min_count,
                                   std::function<void(std::size_t)> reuse) override
    {
        buffers_ = device_.frameBuffers(bytes, min_count, std::move(reuse), 0U);
        detail::FixedBufferSet result;
        result.bytes = buffers_.bytes();
        result.buffers.reserve(buffers_.size());
        for (std::size_t i = 0U; i < buffers_.size(); ++i) result.buffers.push_back(buffers_.data(i));
        return result;
    }

    bool deliver_fixed(const std::size_t buffer_index, const Frame& metadata,
                       const std::span<const std::uint8_t> payload,
                       const std::span<const detail::FixedBufferPart> parts) override
    {
        if (!buffers_ || buffer_index >= buffers_.size()) return false;
        void* const ptr = buffers_.data(buffer_index);
        if (!ptr) return false;
        std::vector<OneGenFixedPartView> partViews;
        partViews.reserve(parts.size());
        for (const auto& part : parts) partViews.push_back({&part.metadata, part.data, part.size});
        auto builder = device_.frameBuilder(buffers_, buffer_index);
        const OneGenConversion conversion = oneGenFillFixedFrame(
            builder, metadata, ptr, buffers_.bytes(), payload, partViews, device_.camera_);
        // deliver() of a valid frame makes Playground call reuse(buffer_index) once; the stream queues every
        // other buffer again itself.
        device_.handleConversion(conversion, metadata);
        return static_cast<bool>(conversion.frame);
    }

    void release() noexcept override
    {
        buffers_ = {};
    }

    CameraDevice& device_;
    FrameBuffers buffers_;
};

void CameraDevice::configureFixedSink()
{
    fixedSink_ = std::make_shared<FixedSink>(*this);
    lease_->attach_fixed_sink(fixedSink_);
}

void CameraDevice::configureDirectSink()
{
    std::uint64_t payload = 0;
    try {
        payload = lease_->payload_size();
    } catch (const std::exception& error) {
        log(playground::LogLevel::Warning, std::string("The direct frame path is unavailable: ") + error.what());
        return;
    }
    if (payload == 0U)
    {
        log(playground::LogLevel::Warning, "The direct frame path is unavailable: the stream reports no payload size.");
        return;
    }
    // Why the last reservation failed. The producer tries again until a frame comes that it has to
    // drop; only that frame is reported. Both happen on its acquisition thread.
    const auto refusal = std::make_shared<GraphicsFrameError>(GraphicsFrameError::NoReadyCredit);
    auto provider = [this, refusal](std::size_t bytes) -> producer::DirectLeaseSink::DestinationReservation {
        using DestinationReservation = producer::DirectLeaseSink::DestinationReservation;
        using DestinationStatus = producer::DirectLeaseSink::DestinationStatus;
        std::shared_ptr<DirectSlot> slot(new DirectSlot{frameBuilder(), nullptr, bytes});
        slot->destination = slot->builder.reserve(bytes);
        if (!slot->destination)
        {
            *refusal = slot->builder.publish().error();
            return {DestinationStatus::Busy, {}, {}};
        }
        std::span<std::uint8_t> writable(slot->destination, bytes);
        return {DestinationStatus::Reserved, writable, std::move(slot)};
    };
    std::string error;
    if (!lease_->attach_lease_sink(kDirectSlots, payload, error, std::move(provider)))
        throw DeviceError(error.empty() ? "The direct frame path could not be attached." : error,
                          DeviceErrorKind::Failed);
    lease_->set_shared_frame_callback([this](const producer::SharedFrame& frame) { onDirectFrame(frame); });
    lease_->set_slot_exhausted_callback([this, refusal] {
        singleDropped_ = true;
        deliver(*refusal);
    });
}

void CameraDevice::handleConversion(const OneGenConversion& conversion, const Frame& source)
{
    if (source.buffer_info.incomplete)
        log(playground::LogLevel::Warning, "The frame is incomplete.");
    if (conversion.frame)
    {
        const auto& frame = conversion.frame.value();
        if (oneGenHasOnlyOriginals(frame)) {
            if (!rawOnlyNoticeEmitted_) {
                rawOnlyNoticeEmitted_ = true;
                auto notice = oneGenRawOnlyNotice(frame);
                if (!conversion.rejection.empty()) notice += " Details: " + conversion.rejection;
                log(playground::LogLevel::Warning, notice);
            }
        } else {
            if (conversion.anomalies.total() != 0U)
                log(playground::LogLevel::Warning, "The frame did not match its description and was fitted.");
            if (!conversion.rejection.empty())
                log(playground::LogLevel::Warning, "The frame is shown without its rejected parts: " + conversion.rejection);
        }
        deliver(conversion.frame);
        return;
    }
    if (!conversion.rejection.empty())
    {
        std::string reason = conversion.rejection;
        if (source.parts.empty())
        {
            std::ostringstream detail;
            detail << "Frame rejected: " << reason << "; PFNC 0x" << std::hex << source.pixel_format << std::dec
                   << ", " << source.width << 'x' << source.height << ", stride " << source.stride
                   << ", payload " << (source.payload.empty() ? source.buffer_info.size_filled : source.payload.size())
                   << " bytes";
            reason = detail.str();
        }
        frameFailed(reason);
        return;
    }
    deliver(conversion.frame);
}

void CameraDevice::onOwnedFrame(const Frame& frame)
{
    GraphicsFrameBuilder builder = frameBuilder();
    OneGenConversion conversion = oneGenFillFrame(builder, frame, camera_);
    handleConversion(conversion, frame);
}

void CameraDevice::onDirectFrame(const producer::SharedFrame& shared)
{
    if (!shared.lease) return;
    auto* slot = static_cast<DirectSlot*>(shared.lease->owner().get());
    if (!slot || !slot->destination) return;
    const Frame& metadata = shared.lease->metadata();
    if (!oneGenCanFillDirectFrame(metadata, shared.lease->bytes()))
    {
        // The old elastic reservation was opened once, before metadata arrived. Plan
        // the original and converted resources together in a new frame while the
        // producer lease still owns the readable input; no staging vector or mutation.
        GraphicsFrameBuilder builder = frameBuilder();
        OneGenConversion conversion = oneGenFillBorrowedFrame(builder, metadata, shared.lease->bytes(), camera_);
        handleConversion(conversion, metadata);
        return;
    }
    OneGenConversion conversion = oneGenFillDirectFrame(
        slot->builder, metadata, slot->destination,
        slot->destinationBytes, shared.lease->bytes().size(), camera_);
    handleConversion(conversion, metadata);
}

void CameraDevice::start(CaptureMode mode)
{
    if (!lease_ || !lease_->alive())
        throw DeviceError("Device is disconnected.", DeviceErrorKind::Disconnected);
    const bool single = mode == CaptureMode::Single;
    applyAcquisitionMode(single);
    configureDirectSink();
    configureFixedSink();
    single_.store(single);
    singleDropped_ = false;
    rawOnlyNoticeEmitted_ = false;
    try {
        lease_->live(single ? 1U : 0U);
    } catch (const std::exception& error) {
        detachSinks();
        throw DeviceError(error.what(), DeviceErrorKind::Failed);
    }
    capturing_.store(true);
    showError({}, true);
}

void CameraDevice::detachSinks()
{
    lease_->detach_fixed_sink();
    fixedSink_.reset();
    lease_->detach_lease_sink();
}

void CameraDevice::stop()
{
    if (!lease_) return;
    std::string failure;
    try {
        lease_->stop();
    } catch (const std::exception& error) {
        failure = error.what();
    } catch (...) {
        failure = "The camera did not stop cleanly.";
    }
    // Also after a stop that failed, or no later capture could attach a sink.
    detachSinks();
    capturing_.store(false);
    if (!failure.empty()) throw DeviceError(failure, DeviceErrorKind::Failed);
}

// InterfaceDevice ----------------------------------------------------------------------------------

InterfaceDevice::InterfaceDevice(std::shared_ptr<SharedState> shared, InterfaceInfo info)
    : shared_(std::move(shared))
    , info_(std::move(info))
{
}

bool InterfaceDevice::paramWritable(int module, const FeatureNode& node)
{
    if (module == 3 && camerasOpen()) return false;
    return node.writable;
}

FeatureNode InterfaceDevice::readNode(int module, const std::string& name)
{
    FeatureNode node = module == 3 ? shared_->coordinator->read_interface(info_, name)
                                   : shared_->coordinator->read_system(info_, name);
    if (node.name != name)
        throw DeviceError("Parameter was not found.", DeviceErrorKind::NotFound);
    return node;
}

void InterfaceDevice::cameraOpened()
{
    // The Interface settings can be written only while no camera is open.
    if (openCameras_.fetch_add(1) == 0) parametersChanged();
}

void InterfaceDevice::cameraClosed()
{
    if (openCameras_.fetch_sub(1) == 1) parametersChanged();
}

void InterfaceDevice::writeNode(int module, const std::string& name, ParameterType type,
                                const ParameterValue& value)
{
    if (module == 3 && camerasOpen())
        throw DeviceError("Disconnect all cameras on this Interface before changing Interface settings.",
                          DeviceErrorKind::Unavailable);
    const auto setter = setterOf(type, value);
    try {
        if (module == 3) shared_->coordinator->write_interface(info_, name, setter.first, setter.second);
        else shared_->coordinator->write_system(info_, name, setter.first, setter.second);
    } catch (const std::exception& error) {
        throw DeviceError(error.what(), DeviceErrorKind::Failed);
    }
    parametersChanged(); // The coordinator reports no change of these modules.
}

void InterfaceDevice::runNode(int module, const std::string& name)
{
    if (module == 3 && camerasOpen())
        throw DeviceError("Disconnect all cameras on this Interface before changing Interface settings.",
                          DeviceErrorKind::Unavailable);
    try {
        if (module == 3) shared_->coordinator->write_interface(info_, name, "execute", "");
        else shared_->coordinator->write_system(info_, name, "execute", "");
    } catch (const std::exception& error) {
        throw DeviceError(error.what(), DeviceErrorKind::Failed);
    }
    parametersChanged(); // The coordinator reports no change of these modules.
}

std::string InterfaceDevice::saveFeatures(int module)
{
    return module == 3 ? shared_->coordinator->save_interface_features(info_)
                       : shared_->coordinator->save_system_features(info_);
}

void InterfaceDevice::loadFeatures(int module, const std::string& settings)
{
    if (module == 3) shared_->coordinator->load_interface_features(info_, settings);
    else shared_->coordinator->load_system_features(info_, settings);
}

std::string InterfaceDevice::restoreRefused(int module)
{
    if (module == 3 && camerasOpen())
        return "Disconnect all cameras on this Interface before restoring Interface settings.";
    return {};
}

void InterfaceDevice::open()
{
    shared_->coordinator->open_interface(info_);
    opened_ = true;
    const auto interfaceObserved = shared_->coordinator->observe_interface_features(info_, {});
    if (interfaceObserved.state == producer::Coordinator::FeatureScopeState::Present)
        declareTree(3, interfaceObserved.root);
    else if (interfaceObserved.state == producer::Coordinator::FeatureScopeState::Failed)
        log(playground::LogLevel::Warning, "Interface features unavailable: " + interfaceObserved.error);
    const auto systemObserved = shared_->coordinator->observe_system_features(info_, {});
    if (systemObserved.state == producer::Coordinator::FeatureScopeState::Present)
        declareTree(4, systemObserved.root);
    else if (systemObserved.state == producer::Coordinator::FeatureScopeState::Failed)
        log(playground::LogLevel::Warning, "System/TL features unavailable: " + systemObserved.error);
    addSettingsActions({"Interface", "System/TL"});
}

void InterfaceDevice::close()
{
    if (!opened_) return;
    opened_ = false;
    shared_->coordinator->close_interface(info_);
}

void InterfaceDevice::start(CaptureMode)
{
}

void InterfaceDevice::stop()
{
}

// OneGenPlugin -------------------------------------------------------------------------------------

OneGenPlugin* OneGenPlugin::logInstance_ = nullptr;

void OneGenPlugin::forwardLog(onegen::LogLevel level, std::string_view message) noexcept
{
    try {
        if (!logInstance_ || level == onegen::LogLevel::Debug) return;
        logInstance_->log(level == onegen::LogLevel::Warning ? playground::LogLevel::Warning
                                                             : playground::LogLevel::Info,
                          std::string(message));
    } catch (...) {
    }
}

OneGenPlugin::OneGenPlugin()
    : shared_(std::make_shared<SharedState>())
{
    shared_->coordinator = std::make_shared<producer::Coordinator>(
        std::filesystem::path{}, std::chrono::milliseconds{10000});
    logInstance_ = this;
    set_log_sink(&OneGenPlugin::forwardLog);
}

OneGenPlugin::~OneGenPlugin()
{
    // Closing the producers still has something to say, so they close while it can be heard.
    shared_->coordinator.reset();
    set_log_sink(nullptr);
    logInstance_ = nullptr;
}

void OneGenPlugin::setSearchFiles(const std::vector<std::string>& files)
{
    std::vector<std::filesystem::path> producers;
    producers.reserve(files.size());
    for (const auto& file : files) producers.emplace_back(file);
    shared_->coordinator->reset_idle_search();
    if (!shared_->coordinator->set_producer_files(std::move(producers)))
        throw DeviceError("Disconnect GenICam devices and interfaces before changing producer files.",
                          DeviceErrorKind::Unavailable);
    std::lock_guard lock(mutex_);
    interfacesById_.clear();
    devicesById_.clear();
    interfaceByKey_.clear();
}

std::vector<playground::DeviceInfo> OneGenPlugin::findDevices()
{
    if (searchCancelled()) return {};
    producer::DiscoveryResult result = shared_->coordinator->discover();
    if (searchCancelled()) return {};

    const bool guardRefusalOnly = !result.failures.empty()
        && result.refused_failures == result.failures.size();
    {
        std::ostringstream summary;
        summary << "Camera search completed: status="
                << (result.failures.empty() ? "succeeded"
                    : guardRefusalOnly ? "partial"
                    : result.devices.empty() && result.failures.size() >= result.total_producers
                          && result.total_producers != 0U ? "failed" : "partial")
                << ", " << result.devices.size() << " camera(s), " << result.finished_producers << '/'
                << result.total_producers << " producers checked, " << result.failures.size()
                << " producer(s) with search failures";
        if (result.total_producers == 0U) summary << "; no configured CTI producers";
        else if (result.devices.empty()) summary << "; no connected camera found";
        log(playground::LogLevel::Info, summary.str());
    }

    const bool foundAny = !result.devices.empty() || !result.interfaces.empty();
    if (!result.failures.empty())
    {
        if (!foundAny && !guardRefusalOnly)
        {
            std::string text;
            for (const auto& failure : result.failures)
            {
                if (!text.empty()) text += '\n';
                text += failure;
            }
            throw DeviceError(text, DeviceErrorKind::Failed);
        }
        for (const auto& failure : result.failures) searchProblem(failure);
    }

    std::map<std::string, InterfaceInfo> interfaceByKey;
    for (const auto& info : result.interfaces)
        interfaceByKey[joinKey(device_ids::producerKeyOf(info.cti_path), info.id)] = info;
    for (const auto& device : result.devices)
    {
        const std::string key = joinKey(device_ids::producerKeyOf(device.cti_path), device.interface_id);
        interfaceByKey.try_emplace(key, InterfaceInfo{device.interface_id, device.cti_path,
                                                       device.interface_id, {}, device.tl_type});
    }

    std::vector<DeviceInfo> devices = result.devices;
    std::sort(devices.begin(), devices.end(), [](const DeviceInfo& left, const DeviceInfo& right) {
        return std::tie(left.cti_path, left.interface_id, left.id)
             < std::tie(right.cti_path, right.interface_id, right.id);
    });
    std::vector<InterfaceInfo> interfaces;
    interfaces.reserve(interfaceByKey.size());
    for (auto& [key, info] : interfaceByKey) interfaces.push_back(info);
    std::sort(interfaces.begin(), interfaces.end(), [](const InterfaceInfo& left, const InterfaceInfo& right) {
        return std::tie(left.cti_path, left.id) < std::tie(right.cti_path, right.id);
    });

    // Build and validate the public catalog before changing the published maps or state.
    device_ids::PublicDeviceCatalog catalog = device_ids::buildPublicDeviceCatalog(interfaces, devices);
    {
        std::lock_guard lock(mutex_);
        interfacesById_ = std::move(catalog.interfacesById);
        devicesById_ = std::move(catalog.devicesById);
        interfaceByKey_ = std::move(interfaceByKey);
    }
    return std::move(catalog.entries);
}

std::unique_ptr<Device> OneGenPlugin::createDevice(const playground::DeviceInfo& info)
{
    std::lock_guard lock(mutex_);
    if (const auto found = interfacesById_.find(info.id); found != interfacesById_.end())
        return std::make_unique<InterfaceDevice>(shared_, found->second);
    if (const auto found = devicesById_.find(info.id); found != devicesById_.end())
    {
        InterfaceInfo interfaceInfo{found->second.interface_id, found->second.cti_path,
                                    found->second.interface_id, {}, found->second.tl_type};
        if (const auto parent = interfaceByKey_.find(joinKey(
                device_ids::producerKeyOf(found->second.cti_path), found->second.interface_id));
            parent != interfaceByKey_.end())
            interfaceInfo = parent->second;
        return std::make_unique<CameraDevice>(shared_, found->second, interfaceInfo);
    }
    throw DeviceError("The device was not found in the last search.", DeviceErrorKind::NotFound);
}

}  // namespace onegen::sdkplugin

PLAYGROUND_DEVICE_PLUGIN(onegen::sdkplugin::OneGenPlugin)
