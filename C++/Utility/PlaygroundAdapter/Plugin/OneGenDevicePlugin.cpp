#include "OneGenDevices.h"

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
namespace {

constexpr std::array<const char*, 5> kModuleNames{
    "RemoteDevice", "DataStream", "Device", "Interface", "System/TL"};
constexpr std::uint32_t kDirectSlots = 64;

std::string producerKeyOf(const std::string& cti)
{
    const std::filesystem::path path(cti);
    std::error_code error;
    const auto canonical = std::filesystem::weakly_canonical(path, error);
    return (error ? path.lexically_normal() : canonical).string();
}

std::string joinKey(const std::string& first, const std::string& second)
{
    return first + '\0' + second;
}

std::string encodeId(const std::vector<std::string>& parts)
{
    std::string joined;
    for (std::size_t index = 0; index < parts.size(); ++index)
    {
        if (index != 0U) joined.push_back('\0');
        joined += parts[index];
    }
    static constexpr char alphabet[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
    std::string result;
    result.reserve((joined.size() + 2U) / 3U * 4U);
    std::size_t index = 0;
    while (index + 3U <= joined.size())
    {
        const auto value = static_cast<std::uint32_t>(static_cast<unsigned char>(joined[index]) << 16U)
            | static_cast<std::uint32_t>(static_cast<unsigned char>(joined[index + 1U]) << 8U)
            | static_cast<unsigned char>(joined[index + 2U]);
        result.push_back(alphabet[value >> 18U & 63U]);
        result.push_back(alphabet[value >> 12U & 63U]);
        result.push_back(alphabet[value >> 6U & 63U]);
        result.push_back(alphabet[value & 63U]);
        index += 3U;
    }
    const auto tail = joined.size() - index;
    if (tail == 1U)
    {
        const auto value = static_cast<std::uint32_t>(static_cast<unsigned char>(joined[index]) << 16U);
        result.push_back(alphabet[value >> 18U & 63U]);
        result.push_back(alphabet[value >> 12U & 63U]);
    }
    else if (tail == 2U)
    {
        const auto value = static_cast<std::uint32_t>(static_cast<unsigned char>(joined[index]) << 16U)
            | static_cast<std::uint32_t>(static_cast<unsigned char>(joined[index + 1U]) << 8U);
        result.push_back(alphabet[value >> 18U & 63U]);
        result.push_back(alphabet[value >> 12U & 63U]);
        result.push_back(alphabet[value >> 6U & 63U]);
    }
    return result;
}

std::optional<std::vector<std::string>> decodeId(const std::string& id)
{
    const auto valueOf = [](char character) -> int {
        if (character >= 'A' && character <= 'Z') return character - 'A';
        if (character >= 'a' && character <= 'z') return character - 'a' + 26;
        if (character >= '0' && character <= '9') return character - '0' + 52;
        if (character == '-') return 62;
        if (character == '_') return 63;
        return -1;
    };
    if (id.empty() || id.size() % 4U == 1U) return std::nullopt;
    std::string joined;
    std::size_t index = 0;
    while (index + 4U <= id.size())
    {
        const int a = valueOf(id[index]);
        const int b = valueOf(id[index + 1U]);
        const int c = valueOf(id[index + 2U]);
        const int d = valueOf(id[index + 3U]);
        if (a < 0 || b < 0 || c < 0 || d < 0) return std::nullopt;
        joined.push_back(static_cast<char>(a << 2U | b >> 4U));
        joined.push_back(static_cast<char>(b << 4U | c >> 2U));
        joined.push_back(static_cast<char>(c << 6U | d >> 2U));
        index += 4U;
    }
    const auto tail = id.size() - index;
    if (tail == 2U)
    {
        const int a = valueOf(id[index]);
        const int b = valueOf(id[index + 1U]);
        if (a < 0 || b < 0) return std::nullopt;
        joined.push_back(static_cast<char>(a << 2U | b >> 4U));
    }
    else if (tail == 3U)
    {
        const int a = valueOf(id[index]);
        const int b = valueOf(id[index + 1U]);
        const int c = valueOf(id[index + 2U]);
        if (a < 0 || b < 0 || c < 0) return std::nullopt;
        joined.push_back(static_cast<char>(a << 2U | b >> 4U));
        joined.push_back(static_cast<char>(b << 4U | c >> 2U));
    }
    std::vector<std::string> parts;
    std::size_t begin = 0;
    while (true)
    {
        const auto end = joined.find('\0', begin);
        parts.push_back(joined.substr(begin, end == std::string::npos ? std::string::npos : end - begin));
        if (end == std::string::npos) break;
        begin = end + 1U;
    }
    if (parts.size() != 2U && parts.size() != 3U) return std::nullopt;
    if (std::any_of(parts.begin(), parts.end(), [](const std::string& part) { return part.empty(); }))
        return std::nullopt;
    return parts;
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

ParameterEditor editorOf(const FeatureNode& node)
{
    if ((node.kind == NodeKind::Integer || node.kind == NodeKind::Float)
        && (node.representation == "HexNumber" || node.representation == "IPV4Address"
            || node.representation == "MACAddress"))
        return ParameterEditor::Text;
    return ParameterEditor::Automatic;
}

std::string segmentOf(const FeatureNode& node)
{
    return node.display_name.empty() ? node.name : node.display_name;
}

void collectNodes(const FeatureNode& node, std::map<std::string, FeatureNode>& nodes)
{
    if (!node.name.empty()) nodes.emplace(node.name, node);
    for (const auto& child : node.children) collectNodes(child, nodes);
    for (const auto& selector : node.selecting_features) collectNodes(selector, nodes);
}

const char* frameErrorText(GraphicsFrameError error)
{
    switch (error)
    {
    case GraphicsFrameError::None: return "Frame storage failed.";
    case GraphicsFrameError::InvalidInput: return "The frame is not valid: its size, format or layout is wrong.";
    case GraphicsFrameError::Capacity: return "The frame is too large.";
    case GraphicsFrameError::Allocation: return "The memory for the frame could not be allocated.";
    case GraphicsFrameError::Disconnected: return "Capturing ended before the frame was complete.";
    case GraphicsFrameError::StaleGeneration: return "The memory of the frame was taken back before the frame was complete.";
    case GraphicsFrameError::UnsealedWrite: return "The frame was published while it was still being written.";
    case GraphicsFrameError::ClassNotPrepared:
    case GraphicsFrameError::NoReadyCredit: return "No frame memory was free.";
    case GraphicsFrameError::ClassRefused: return "Playground refused the memory for frames of this size.";
    }
    return "Frame storage allocation failed.";
}

bool refusedMemory(GraphicsFrameError error) noexcept
{
    return error == GraphicsFrameError::NoReadyCredit
        || error == GraphicsFrameError::ClassNotPrepared
        || error == GraphicsFrameError::ClassRefused;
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

// SharedState --------------------------------------------------------------------------------------

void SharedState::cameraOpened(const std::string& key)
{
    std::lock_guard lock(mutex);
    ++openCameras[key];
}

void SharedState::cameraClosed(const std::string& key)
{
    std::lock_guard lock(mutex);
    const auto found = openCameras.find(key);
    if (found == openCameras.end()) return;
    if (--found->second <= 0) openCameras.erase(found);
}

bool SharedState::camerasOpen(const std::string& key) const
{
    std::lock_guard lock(mutex);
    const auto found = openCameras.find(key);
    return found != openCameras.end() && found->second > 0;
}

// CameraDevice -------------------------------------------------------------------------------------

CameraDevice::CameraDevice(std::shared_ptr<SharedState> shared, DeviceInfo device, InterfaceInfo interface)
    : shared_(std::move(shared))
    , device_(std::move(device))
    , interface_(std::move(interface))
{
}

std::string CameraDevice::interfaceKey() const
{
    return joinKey(producerKeyOf(interface_.cti_path), interface_.id);
}

std::string CameraDevice::streamScope() const
{
    std::lock_guard lock(scopeMutex_);
    return streamScope_;
}

void CameraDevice::setStreamScope(const std::string& scope)
{
    std::lock_guard lock(scopeMutex_);
    streamScope_ = scope;
}

FeatureNode CameraDevice::readNode(int module, const std::string& name)
{
    if (readCacheValid_)
    {
        const int position = module;
        if (position >= 0 && position < static_cast<int>(readCache_.modules.size()))
        {
            const auto& nodes = readCache_.modules[static_cast<std::size_t>(position)].nodes;
            if (const auto found = nodes.find(name); found != nodes.end()) return found->second;
        }
    }
    if (!lease_ || !lease_->alive())
        throw DeviceError("Device is disconnected.", DeviceErrorKind::Disconnected);
    FeatureNode node = lease_->observe_node(module, name).node;
    if (node.name != name)
        throw DeviceError("Parameter was not found.", DeviceErrorKind::NotFound);
    return node;
}

void CameraDevice::evaluateCaptureAvailability()
{
    const FeatureNode* node = nullptr;
    FeatureNode live;
    if (readCacheValid_ && !readCache_.modules.empty())
    {
        const auto& nodes = readCache_.modules.front().nodes;
        if (const auto found = nodes.find("AcquisitionMode"); found != nodes.end()) node = &found->second;
    }
    if (!node && lease_ && lease_->alive())
    {
        live = lease_->read_node(0, "AcquisitionMode");
        node = &live;
    }
    setCaptureUnavailable(CaptureMode::Single, modeUnavailable(node, "SingleFrame"));
    setCaptureUnavailable(CaptureMode::Live, modeUnavailable(node, "Continuous"));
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

void CameraDevice::beforeReading()
{
    if (!lease_ || !lease_->alive()) return;
    readCache_ = lease_->parameter_scopes({0, 1, 2});
    readCacheValid_ = true;
    if (readCache_.streamMatched)
    {
        setStreamScope("DataStream:" + std::to_string(readCache_.stream.index) + ":"
                       + std::to_string(readCache_.stream.generation));
    }
    try {
        streams_ = lease_->data_streams();
    } catch (...) {
    }
    evaluateCaptureAvailability();
}

void CameraDevice::declareNode(int module, const std::string& scope, const FeatureNode& node,
                               const std::vector<std::string>& group)
{
    if (node.kind == NodeKind::Category)
    {
        auto childGroup = group;
        childGroup.push_back(segmentOf(node));
        for (const auto& child : node.children) declareNode(module, scope, child, childGroup);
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
        parameter.scope = scope;
        for (const auto& selector : node.selecting_features) parameter.selectors.push_back(selector.name);
        const std::string name = node.name;
        const auto read = [this, module, name] {
            FeatureNode current = readNode(module, name);
            return stateFromNode(current, current.writable);
        };
        if (node.kind == NodeKind::Command)
        {
            addCommand(parameter,
                [this, module, name] {
                    if (!lease_ || !lease_->alive())
                        throw DeviceError("Device is disconnected.", DeviceErrorKind::Disconnected);
                    const auto expected = lease_->observe_node(module, name);
                    const auto written = lease_->write_node_checked(module, name, "execute", "", expected, false);
                    readCacheValid_ = false;
                    if (written.status != producer::NodeWriteStatus::Success)
                        throw DeviceError(written.message.empty() ? "The command failed." : written.message,
                                          writeErrorKind(written.status));
                },
                read);
        }
        else
        {
            addParameter(parameter, read,
                [this, module, name, kind = *type](const ParameterValue& value) {
                    if (!lease_ || !lease_->alive())
                        throw DeviceError("Device is disconnected.", DeviceErrorKind::Disconnected);
                    const auto setter = setterOf(kind, value);
                    const auto expected = lease_->observe_node(module, name);
                    const auto written = lease_->write_node_checked(
                        module, name, setter.first, setter.second, expected, true);
                    readCacheValid_ = false;
                    if (written.status != producer::NodeWriteStatus::Success)
                        throw DeviceError(written.message.empty() ? "The parameter could not be written."
                                                                  : written.message,
                                          writeErrorKind(written.status));
                    if (module == 0 && name == "AcquisitionMode") evaluateCaptureAvailability();
                });
        }
    }
    for (const auto& child : node.children) declareNode(module, scope, child, group);
}

void CameraDevice::declareModule(int module, const FeatureNode& root, const std::string& scope)
{
    declareNode(module, scope, root, {});
}

void CameraDevice::declareCameraParameters()
{
    for (int module = 0; module < 3; ++module)
    {
        const auto& entry = readCache_.modules[static_cast<std::size_t>(module)];
        const std::string scope = module == 1
            ? "DataStream:" + std::to_string(readCache_.stream.index) + ":"
                  + std::to_string(readCache_.stream.generation)
            : std::string(kModuleNames[module]);
        if (module == 1) setStreamScope(scope);
        declareModule(module, entry.root, scope);
    }

    Parameter stream;
    stream.name = "SelectedDataStream";
    stream.type = ParameterType::Choice;
    stream.displayName = "Data stream";
    stream.description = "The GenTL data stream of this camera. Stop Live before changing the stream.";
    stream.scope = "Device";
    addParameter(stream,
        [this] {
            ParameterState state;
            state.readable = true;
            state.writable = !capturing_.load();
            if (capturing_.load())
                state.unavailableReason = "Stop Live before selecting a data stream.";
            std::vector<DataStreamInfo> streams = streams_;
            if (streams.empty() && lease_ && lease_->alive())
            {
                try { streams = lease_->data_streams(); } catch (...) {}
            }
            for (const auto& info : streams) state.choices.push_back(std::to_string(info.index));
            if (state.choices.empty()) state.choices.push_back("0");
            std::uint32_t selected = 0;
            if (readCacheValid_) selected = readCache_.stream.index;
            else if (lease_ && lease_->alive())
            {
                try { selected = lease_->parameter_scopes({1}).stream.index; } catch (...) {}
            }
            state.value = ParameterValue{std::to_string(selected)};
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
            const std::string previous = streamScope();
            lease_->select_data_stream(index);
            readCacheValid_ = false;
            removeParameters(previous);
            readCache_ = lease_->parameter_scopes({0, 1, 2});
            readCacheValid_ = true;
            setStreamScope("DataStream:" + std::to_string(readCache_.stream.index) + ":"
                           + std::to_string(readCache_.stream.generation));
            streams_ = lease_->data_streams();
            declareModule(1, readCache_.modules[1].root, streamScope());
            evaluateCaptureAvailability();
            parameterChanged("SelectedDataStream", "Device");
        });

    Action copy{"onegen.copy-module-settings", "Copy module settings",
                "Serialize one module's GenApi feature bag. Camera connections expose RemoteDevice, "
                "DataStream and Device; the Interface connection exposes Interface and System/TL."};
    copy.arguments = {{"module", ParameterType::Choice, "Module", "",
                       true, {"RemoteDevice", "DataStream", "Device"}}};
    copy.changesDevice = false;
    addAction(copy, [this](ActionCall& call) {
        const std::string moduleName = argumentText(
            call, "module", "Select the settings module.", {"RemoteDevice", "DataStream", "Device"});
        const int module = moduleIndexOf(moduleName);
        if (module < 0 || module > 2)
            throw DeviceError("The settings module is not declared.", DeviceErrorKind::InvalidValue);
        if (!lease_ || !lease_->alive())
            throw DeviceError("Device is disconnected.", DeviceErrorKind::Disconnected);
        std::string bag;
        try {
            bag = lease_->save_features(module);
        } catch (const std::exception& error) {
            throw DeviceError(error.what(), DeviceErrorKind::Failed);
        }
        call.result("module", ParameterValue{moduleName});
        call.result("settings", ParameterValue{bag});
    });

    Action restore{"onegen.restore-module-settings", "Restore module settings",
                   "Restore and verify one module's GenApi feature bag. Stop Live before restoring camera settings."};
    restore.arguments = {{"module", ParameterType::Choice, "Module", "",
                          true, {"RemoteDevice", "DataStream", "Device"}},
                         {"settings", ParameterType::Text, "Settings"}};
    addAction(restore, [this](ActionCall& call) {
        const std::string moduleName = argumentText(
            call, "module", "Select the settings module.", {"RemoteDevice", "DataStream", "Device"});
        const std::string settings = argumentText(call, "settings", "Paste the copied module settings.", {});
        const int module = moduleIndexOf(moduleName);
        if (module < 0 || module > 2)
            throw DeviceError("The settings module is not declared.", DeviceErrorKind::InvalidValue);
        if (settings.size() > (1U << 25U))
            throw DeviceError("The settings payload exceeds its bound.", DeviceErrorKind::InvalidValue);
        if (!lease_ || !lease_->alive())
            throw DeviceError("Device is disconnected.", DeviceErrorKind::Disconnected);
        try {
            lease_->load_features(module, settings);
        } catch (const std::exception& error) {
            throw DeviceError(error.what(), DeviceErrorKind::Failed);
        }
        readCacheValid_ = false;
        parametersChanged();
        call.result("module", ParameterValue{moduleName});
        call.result("restored", ParameterValue{true});
    });
}

void CameraDevice::open()
{
    lease_ = shared_->coordinator->open(device_);
    shared_->cameraOpened(interfaceKey());
    lease_->set_error_callback([this](std::string_view message) {
        const std::string text(message);
        log(playground::LogLevel::Warning, text);
        showError("The camera reported: " + text, false);
    });
    lease_->set_frame_callback([this](const Frame& frame) { onOwnedFrame(frame); });
    lease_->set_invalidate_callback([this](int module, std::string_view name) {
        const std::string scope = module == 1 ? streamScope() : std::string(kModuleNames[module]);
        parameterChanged(std::string(name), scope);
    });
    beforeReading();
    declareCameraParameters();
    evaluateCaptureAvailability();
}

void CameraDevice::close()
{
    singleStop_.store(true);
    if (lease_)
    {
        try { lease_->stop(); } catch (...) {}
    }
    if (singleThread_.joinable()) singleThread_.join();
    if (lease_)
    {
        try { lease_->detach_lease_sink(); } catch (...) {}
        try { lease_->close(); } catch (...) {}
        lease_.reset();
    }
    capturing_.store(false);
    shared_->cameraClosed(interfaceKey());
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
    readCacheValid_ = false;
    if (previous != current)
    {
        std::ostringstream message;
        message << "[GenICam] AcquisitionMode changed: camera="
                << (device_.display_name.empty() ? device_.id : device_.display_name)
                << " action=" << (single ? "single" : "live")
                << " previous=" << previous << " current=" << current;
        log(playground::LogLevel::Info, message.str());
    }
}

namespace {

struct DirectSlot {
    alignas(GraphicsFrameBuilder) unsigned char storage[sizeof(GraphicsFrameBuilder)];
    GraphicsFrameBuilder* builder = nullptr;
    std::uint8_t* destination = nullptr;
    std::size_t destinationBytes = 0;

    ~DirectSlot()
    {
        if (builder) builder->~GraphicsFrameBuilder();
    }
};

}  // namespace

void CameraDevice::configureDirectSink()
{
    std::uint64_t payload = 0;
    try {
        payload = lease_->payload_size();
    } catch (const std::exception& error) {
        log(playground::LogLevel::Warning, std::string("[GenICam] direct frame path unavailable: ") + error.what());
        return;
    }
    if (payload == 0U)
    {
        log(playground::LogLevel::Warning, "[GenICam] direct frame path unavailable: Stream payload size is unavailable.");
        return;
    }
    auto provider = [this](std::size_t bytes) -> producer::DirectLeaseSink::DestinationReservation {
        using DestinationReservation = producer::DirectLeaseSink::DestinationReservation;
        using DestinationStatus = producer::DirectLeaseSink::DestinationStatus;
        auto slot = std::make_shared<DirectSlot>();
        slot->builder = new (slot->storage) GraphicsFrameBuilder(frameBuilder());
        slot->destination = slot->builder->reserve(bytes);
        slot->destinationBytes = bytes;
        if (!slot->destination)
        {
            GraphicsResult<GraphicsFrame> failed = slot->builder->publish();
            slot->builder->~GraphicsFrameBuilder();
            slot->builder = nullptr;
            const GraphicsFrameError error = failed ? GraphicsFrameError::None : failed.error();
            deliver(failed);
            log(playground::LogLevel::Warning, std::string("[GenICam] direct frame storage refused: ") + frameErrorText(error));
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
}

void CameraDevice::handleConversion(const OneGenConversion& conversion, const Frame& source)
{
    if (source.buffer_info.incomplete)
    {
        const auto count = incompleteFrames_.fetch_add(1) + 1U;
        if (count == 1U || count % 100U == 0U)
        {
            std::ostringstream message;
            message << "[GenICam] incomplete frame: camera="
                    << (device_.display_name.empty() ? device_.id : device_.display_name)
                    << " frameId=" << source.frame_id << " filled=" << source.buffer_info.size_filled
                    << " capacity=" << source.buffer_info.capacity;
            if (!source.buffer_info.diagnostic.empty()) message << " " << source.buffer_info.diagnostic;
            log(playground::LogLevel::Warning, message.str());
        }
    }
    const bool anomalous = conversion.anomalies.total() != 0U;
    if (conversion.frame)
    {
        if (anomalous)
        {
            const auto fitted = fittedFrames_.fetch_add(1) + 1U;
            if (fitted == 1U || fitted % 100U == 0U)
            {
                std::ostringstream message;
                message << "[GenICam] frame fitted and published: camera="
                        << (device_.display_name.empty() ? device_.id : device_.display_name)
                        << " frameId=" << source.frame_id << " anomalies=" << conversion.anomalies.total()
                        << " fittedFrames=" << fitted;
                log(playground::LogLevel::Warning, message.str());
            }
        }
        if (!conversion.rejection.empty())
            log(playground::LogLevel::Warning, "[GenICam] frame retained with rejected parts: " + conversion.rejection);
        deliver(conversion.frame);
        return;
    }
    const GraphicsFrameError error = conversion.frame.error();
    if (refusedMemory(error))
    {
        deliver(conversion.frame);
        return;
    }
    const auto rejected = rejectedFrames_.fetch_add(1) + 1U;
    std::string reason = conversion.rejection.empty() ? frameErrorText(error) : conversion.rejection;
    if (source.parts.empty())
    {
        std::ostringstream detail;
        detail << "Frame rejected: " << reason << "; PFNC 0x" << std::hex << source.pixel_format << std::dec
               << ", " << source.width << 'x' << source.height << ", stride " << source.stride
               << ", payload " << source.payload.size() << " bytes";
        reason = detail.str();
    }
    if (rejected == 1U || rejected % 100U == 0U)
        log(playground::LogLevel::Warning, reason);
    frameFailed(reason);
}

void CameraDevice::onOwnedFrame(const Frame& frame)
{
    GraphicsFrameBuilder builder = frameBuilder();
    OneGenConversion conversion = oneGenFillFrame(builder, frame, sequence_.fetch_add(1));
    handleConversion(conversion, frame);
}

void CameraDevice::onDirectFrame(const producer::SharedFrame& shared)
{
    if (!shared.lease) return;
    auto* slot = static_cast<DirectSlot*>(shared.lease->owner().get());
    if (!slot || !slot->builder || !slot->destination) return;
    const Frame& metadata = shared.lease->metadata();
    OneGenConversion conversion = oneGenFillDirectFrame(
        *slot->builder, metadata, sequence_.fetch_add(1), slot->destination,
        slot->destinationBytes, shared.lease->bytes().size());
    handleConversion(conversion, metadata);
}

void CameraDevice::runSingle()
{
    const auto lease = lease_;
    try {
        lease->grab_one([this](const Frame& frame) { onOwnedFrame(frame); });
    } catch (const std::exception& error) {
        if (!singleStop_.load()) frameFailed(error.what());
    } catch (...) {
        if (!singleStop_.load()) frameFailed("Single acquisition failed.");
    }
    capturing_.store(false);
}

void CameraDevice::start(CaptureMode mode)
{
    if (!lease_ || !lease_->alive())
        throw DeviceError("Device is disconnected.", DeviceErrorKind::Disconnected);
    if (mode == CaptureMode::Live)
    {
        applyAcquisitionMode(false);
        configureDirectSink();
        try {
            lease_->live();
        } catch (const std::exception& error) {
            throw DeviceError(error.what(), DeviceErrorKind::Failed);
        }
        modeSingle_.store(false);
        capturing_.store(true);
        showError({}, true);
        return;
    }
    applyAcquisitionMode(true);
    singleStop_.store(false);
    modeSingle_.store(true);
    capturing_.store(true);
    showError({}, true);
    singleThread_ = std::thread([this] { runSingle(); });
}

void CameraDevice::stop()
{
    if (modeSingle_.load())
    {
        singleStop_.store(true);
        if (lease_)
        {
            try { lease_->stop(); } catch (...) {}
        }
        if (singleThread_.joinable()) singleThread_.join();
    }
    else if (lease_)
    {
        lease_->stop();
        lease_->detach_lease_sink();
    }
    capturing_.store(false);
}

// InterfaceDevice ----------------------------------------------------------------------------------

InterfaceDevice::InterfaceDevice(std::shared_ptr<SharedState> shared, InterfaceInfo info)
    : shared_(std::move(shared))
    , info_(std::move(info))
{
}

std::string InterfaceDevice::interfaceKey() const
{
    return joinKey(producerKeyOf(info_.cti_path), info_.id);
}

void InterfaceDevice::beforeReading()
{
    cacheValid_ = true;
    interfaceNodes_.clear();
    systemNodes_.clear();
    interfaceError_.clear();
    systemError_.clear();
    const auto interfaceObserved = shared_->coordinator->observe_interface_features(info_, {});
    if (interfaceObserved.state == producer::Coordinator::FeatureScopeState::Present)
        collectNodes(interfaceObserved.root, interfaceNodes_);
    else if (interfaceObserved.state == producer::Coordinator::FeatureScopeState::Failed)
        interfaceError_ = interfaceObserved.error;
    const auto systemObserved = shared_->coordinator->observe_system_features(info_, {});
    if (systemObserved.state == producer::Coordinator::FeatureScopeState::Present)
        collectNodes(systemObserved.root, systemNodes_);
    else if (systemObserved.state == producer::Coordinator::FeatureScopeState::Failed)
        systemError_ = systemObserved.error;
}

void InterfaceDevice::declareNode(int module, const std::string& scope, const FeatureNode& node,
                                  const std::vector<std::string>& group)
{
    if (node.kind == NodeKind::Category)
    {
        auto childGroup = group;
        childGroup.push_back(segmentOf(node));
        for (const auto& child : node.children) declareNode(module, scope, child, childGroup);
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
        parameter.scope = scope;
        parameter.shared = module == 4;
        for (const auto& selector : node.selecting_features) parameter.selectors.push_back(selector.name);
        const std::string name = node.name;
        const auto readNode = [this, module, name] {
            const auto& nodes = module == 3 ? interfaceNodes_ : systemNodes_;
            const std::string& failure = module == 3 ? interfaceError_ : systemError_;
            if (const auto found = nodes.find(name); found != nodes.end()) return found->second;
            if (!failure.empty()) throw DeviceError(failure, DeviceErrorKind::Failed);
            if (module == 3)
            {
                const auto root = shared_->coordinator->read_interface(info_, name);
                if (root.name != name) throw DeviceError("Parameter was not found.", DeviceErrorKind::NotFound);
                return root;
            }
            const auto root = shared_->coordinator->read_system(info_, name);
            if (root.name != name) throw DeviceError("Parameter was not found.", DeviceErrorKind::NotFound);
            return root;
        };
        const auto read = [this, module, readNode] {
            FeatureNode current = readNode();
            bool writable = current.writable;
            if (module == 3 && shared_->camerasOpen(interfaceKey())) writable = false;
            return stateFromNode(current, writable);
        };
        if (node.kind == NodeKind::Command)
        {
            addCommand(parameter,
                [this, module, name] {
                    if (module == 3 && shared_->camerasOpen(interfaceKey()))
                        throw DeviceError("Disconnect all cameras on this Interface before changing Interface settings.",
                                          DeviceErrorKind::Unavailable);
                    try {
                        if (module == 3) shared_->coordinator->write_interface(info_, name, "execute", "");
                        else shared_->coordinator->write_system(info_, name, "execute", "");
                    } catch (const std::exception& error) {
                        throw DeviceError(error.what(), DeviceErrorKind::Failed);
                    }
                    cacheValid_ = false;
                },
                read);
        }
        else
        {
            addParameter(parameter, read,
                [this, module, name, kind = *type](const ParameterValue& value) {
                    if (module == 3 && shared_->camerasOpen(interfaceKey()))
                        throw DeviceError("Disconnect all cameras on this Interface before changing Interface settings.",
                                          DeviceErrorKind::Unavailable);
                    const auto setter = setterOf(kind, value);
                    try {
                        if (module == 3)
                            shared_->coordinator->write_interface(info_, name, setter.first, setter.second);
                        else
                            shared_->coordinator->write_system(info_, name, setter.first, setter.second);
                    } catch (const std::exception& error) {
                        throw DeviceError(error.what(), DeviceErrorKind::Failed);
                    }
                    cacheValid_ = false;
                });
        }
    }
    for (const auto& child : node.children) declareNode(module, scope, child, group);
}

void InterfaceDevice::declareModule(int module, const FeatureNode& root, const std::string& scope)
{
    declareNode(module, scope, root, {});
}

void InterfaceDevice::open()
{
    shared_->coordinator->open_interface(info_);
    beforeReading();
    const auto interfaceObserved = shared_->coordinator->observe_interface_features(info_, {});
    if (interfaceObserved.state == producer::Coordinator::FeatureScopeState::Present)
        declareModule(3, interfaceObserved.root, "Interface");
    else if (interfaceObserved.state == producer::Coordinator::FeatureScopeState::Failed)
        log(playground::LogLevel::Warning, "[GenICam] Interface features unavailable: " + interfaceObserved.error);
    const auto systemObserved = shared_->coordinator->observe_system_features(info_, {});
    if (systemObserved.state == producer::Coordinator::FeatureScopeState::Present)
        declareModule(4, systemObserved.root, "System/TL");
    else if (systemObserved.state == producer::Coordinator::FeatureScopeState::Failed)
        log(playground::LogLevel::Warning, "[GenICam] System/TL features unavailable: " + systemObserved.error);

    Action copy{"onegen.copy-module-settings", "Copy module settings",
                "Serialize one module's GenApi feature bag. Camera connections expose RemoteDevice, "
                "DataStream and Device; the Interface connection exposes Interface and System/TL."};
    copy.arguments = {{"module", ParameterType::Choice, "Module", "", true, {"Interface", "System/TL"}}};
    copy.changesDevice = false;
    addAction(copy, [this](ActionCall& call) {
        const std::string moduleName = argumentText(call, "module", "Select the settings module.",
                                                    {"Interface", "System/TL"});
        const int module = moduleIndexOf(moduleName);
        if (module != 3 && module != 4)
            throw DeviceError("The settings module is not declared.", DeviceErrorKind::InvalidValue);
        std::string bag;
        try {
            bag = module == 3 ? shared_->coordinator->save_interface_features(info_)
                              : shared_->coordinator->save_system_features(info_);
        } catch (const std::exception& error) {
            throw DeviceError(error.what(), DeviceErrorKind::Failed);
        }
        call.result("module", ParameterValue{moduleName});
        call.result("settings", ParameterValue{bag});
    });

    Action restore{"onegen.restore-module-settings", "Restore module settings",
                   "Restore and verify one module's GenApi feature bag. Stop Live before restoring camera settings."};
    restore.arguments = {{"module", ParameterType::Choice, "Module", "", true, {"Interface", "System/TL"}},
                         {"settings", ParameterType::Text, "Settings"}};
    addAction(restore, [this](ActionCall& call) {
        const std::string moduleName = argumentText(call, "module", "Select the settings module.",
                                                    {"Interface", "System/TL"});
        const std::string settings = argumentText(call, "settings", "Paste the copied module settings.", {});
        const int module = moduleIndexOf(moduleName);
        if (module != 3 && module != 4)
            throw DeviceError("The settings module is not declared.", DeviceErrorKind::InvalidValue);
        if (settings.size() > (1U << 25U))
            throw DeviceError("The settings payload exceeds its bound.", DeviceErrorKind::InvalidValue);
        if (module == 3 && shared_->camerasOpen(interfaceKey()))
            throw DeviceError("Disconnect all cameras on this Interface before restoring Interface settings.",
                              DeviceErrorKind::Unavailable);
        try {
            if (module == 3) shared_->coordinator->load_interface_features(info_, settings);
            else shared_->coordinator->load_system_features(info_, settings);
        } catch (const std::exception& error) {
            throw DeviceError(error.what(), DeviceErrorKind::Failed);
        }
        cacheValid_ = false;
        parametersChanged();
        call.result("module", ParameterValue{moduleName});
        call.result("restored", ParameterValue{true});
    });
}

void InterfaceDevice::close()
{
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
                          "[GenICam] " + std::string(message));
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
    {
        log(playground::LogLevel::Warning, "Disconnect GenICam devices and interfaces before changing producer files.");
        return;
    }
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

    {
        std::ostringstream summary;
        summary << "[GenICam] camera search completed: status="
                << (result.failures.empty() ? "succeeded"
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
        if (!foundAny)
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
        interfaceByKey[joinKey(producerKeyOf(info.cti_path), info.id)] = info;
    for (const auto& device : result.devices)
    {
        const std::string key = joinKey(producerKeyOf(device.cti_path), device.interface_id);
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

    std::vector<playground::DeviceInfo> found;
    {
        std::lock_guard lock(mutex_);
        interfacesById_.clear();
        devicesById_.clear();
        interfaceByKey_ = interfaceByKey;
        for (const auto& info : interfaces)
        {
            const std::string id = encodeId({producerKeyOf(info.cti_path), info.id});
            interfacesById_[id] = info;
            playground::DeviceInfo entry;
            entry.id = id;
            entry.name = info.display_name.empty() ? info.id : info.display_name;
            entry.canCapture = false;
            entry.details.push_back({"Producer", info.cti_path});
            entry.details.push_back({"Interface ID", info.id});
            if (!info.tl_type.empty()) entry.details.push_back({"Type", info.tl_type});
            if (!info.vendor.empty()) entry.details.push_back({"Vendor", info.vendor});
            const auto scope = interfaceClaimScope(info.tl_type);
            entry.details.push_back({"Claim", scope == InterfaceClaimScope::Camera ? "Shared per camera" : "Exclusive board"});
            if (scope != InterfaceClaimScope::Camera)
                entry.exclusiveKey = frameGrabberKey(boardSerialToken(info.id));
            found.push_back(std::move(entry));
        }
        for (const auto& device : devices)
        {
            const std::string ctiKey = producerKeyOf(device.cti_path);
            const std::string id = encodeId({ctiKey, device.interface_id, device.id});
            devicesById_[id] = device;
            playground::DeviceInfo entry;
            entry.id = id;
            entry.name = device.display_name.empty() ? device.id : device.display_name;
            entry.parentId = encodeId({ctiKey, device.interface_id});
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
            found.push_back(std::move(entry));
        }
    }
    return found;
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
        if (const auto parent = interfaceByKey_.find(joinKey(producerKeyOf(found->second.cti_path),
                                                            found->second.interface_id));
            parent != interfaceByKey_.end())
            interfaceInfo = parent->second;
        return std::make_unique<CameraDevice>(shared_, found->second, interfaceInfo);
    }
    const auto parts = decodeId(info.id);
    if (parts && parts->size() == 2U)
        return std::make_unique<InterfaceDevice>(shared_, InterfaceInfo{(*parts)[1], (*parts)[0], (*parts)[1], {}, {}});
    if (parts && parts->size() == 3U)
    {
        DeviceInfo device;
        device.id = (*parts)[2];
        device.interface_id = (*parts)[1];
        device.cti_path = (*parts)[0];
        return std::make_unique<CameraDevice>(
            shared_, device, InterfaceInfo{device.interface_id, device.cti_path, device.interface_id, {}, {}});
    }
    throw DeviceError("The device was not found in the last search.", DeviceErrorKind::NotFound);
}

}  // namespace onegen::sdkplugin

PLAYGROUND_DEVICE_PLUGIN(onegen::sdkplugin::OneGenPlugin)
