#include "Internal/Gentl.h"
#include "Internal/PixelLayout.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <iomanip>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#ifdef _WIN32
#define TEST_EXPORT __declspec(dllexport)
#else
#define TEST_EXPORT __attribute__((visibility("default")))
#endif

#ifdef ONEGEN_CONFLICT_VALUE
extern "C" __declspec(dllimport) int onegen_conflict_value();
#endif

namespace {

using namespace GenTL;

enum class Scenario {
  Default,
  M0,
  M1,
  M2,
  M3,
  M4,
  M5,
  M6,
  M7,
  M8,
  M9,
  M10,
  M12,
  M13,
  M14,
  M15,
  M16,
  PlanarPartial,
  ChunkImageDescriptor,
  ChunkImageDeclared,
  ChunkImageRangeShort,
  ChunkNoImage,
};

Scenario loadScenario() {
  const char* value = std::getenv("ONEGEN_SYNTHETIC_SCENARIO");
  if (!value) return Scenario::Default;
  const std::string_view name(value);
  if (name == "M0") return Scenario::M0;
  if (name == "M1") return Scenario::M1;
  if (name == "M2") return Scenario::M2;
  if (name == "M3") return Scenario::M3;
  if (name == "M4") return Scenario::M4;
  if (name == "M5") return Scenario::M5;
  if (name == "M6") return Scenario::M6;
  if (name == "M7") return Scenario::M7;
  if (name == "M8") return Scenario::M8;
  if (name == "M9") return Scenario::M9;
  if (name == "M10") return Scenario::M10;
  if (name == "M12") return Scenario::M12;
  if (name == "M13") return Scenario::M13;
  if (name == "M14") return Scenario::M14;
  if (name == "M15") return Scenario::M15;
  if (name == "M16") return Scenario::M16;
  if (name == "PlanarPartial") return Scenario::PlanarPartial;
  if (name == "ChunkImageDescriptor") return Scenario::ChunkImageDescriptor;
  if (name == "ChunkImageDeclared") return Scenario::ChunkImageDeclared;
  if (name == "ChunkImageRangeShort") return Scenario::ChunkImageRangeShort;
  if (name == "ChunkNoImage") return Scenario::ChunkNoImage;
  return Scenario::Default;
}

const Scenario g_scenario = loadScenario();

struct FormatOverride {
  bool enabled = false;
  std::uint64_t format = 0;
  std::uint32_t width = 64;
  std::uint32_t height = 4;
  std::size_t x_padding = 0;
  std::size_t image_offset = 0;
  std::size_t trailing = 0;
  std::int32_t endianness = 0;
};

std::uint64_t parseUnsigned(const char* value, std::uint64_t fallback) {
  if (!value || !*value) return fallback;
  char* end = nullptr;
  const auto parsed = std::strtoull(value, &end, 0);
  return end == value ? fallback : static_cast<std::uint64_t>(parsed);
}

FormatOverride loadFormatOverride() {
  FormatOverride result;
  const char* format = std::getenv("ONEGEN_SYNTHETIC_FORMAT");
  if (!format) return result;
  result.enabled = true;
  result.format = parseUnsigned(format, 0x01080001);
  result.width = static_cast<std::uint32_t>(parseUnsigned(
      std::getenv("ONEGEN_SYNTHETIC_WIDTH"), result.width));
  result.height = static_cast<std::uint32_t>(parseUnsigned(
      std::getenv("ONEGEN_SYNTHETIC_HEIGHT"), result.height));
  result.x_padding = static_cast<std::size_t>(parseUnsigned(
      std::getenv("ONEGEN_SYNTHETIC_XPAD"), result.x_padding));
  result.image_offset = static_cast<std::size_t>(parseUnsigned(
      std::getenv("ONEGEN_SYNTHETIC_OFFSET"), result.image_offset));
  result.trailing = static_cast<std::size_t>(parseUnsigned(
      std::getenv("ONEGEN_SYNTHETIC_TRAILING"), result.trailing));
  result.endianness = static_cast<std::int32_t>(parseUnsigned(
      std::getenv("ONEGEN_SYNTHETIC_ENDIAN"), static_cast<std::uint64_t>(result.endianness)));
  return result;
}

const FormatOverride g_format_override = loadFormatOverride();

constexpr std::uint64_t mono8 = 0x01080001;
constexpr std::uint64_t bayer_rg8 = 0x01080009;
constexpr std::uint64_t mono10 = 0x01100003;

constexpr std::uint64_t width_register = 0x1000;
constexpr std::uint64_t height_register = 0x1004;
constexpr std::uint64_t pixel_format_register = 0x1008;
constexpr std::uint64_t component_selector_register = 0x1010;
constexpr std::uint64_t component_id_register = 0x1014;
constexpr std::uint64_t payload_size_register = 0x1018;
constexpr std::uint64_t trigger_register = 0x1100;
constexpr std::uint64_t acquisition_start_register = 0x1104;
constexpr std::uint64_t acquisition_stop_register = 0x1108;
constexpr std::uint64_t acquisition_mode_register = 0x110C;
constexpr std::uint64_t unimplemented_read_register = 4884;
constexpr std::uint64_t extra_feature_register_base = 0x2000;
constexpr std::uint32_t maximum_synthetic_extra_features = 256;
constexpr std::uint32_t maximum_synthetic_streams = 8;
std::uint32_t g_extra_remote_features = 0;
std::uint32_t g_stream_count = 1;

struct ChunkData {
  std::uint64_t id = 0;
  std::size_t offset = 0;
  std::size_t length = 0;
};

struct PartData {
  std::size_t offset = 0;
  std::size_t size = 0;
  std::size_t data_type = PART_DATATYPE_2D_IMAGE;
  std::uint64_t data_format = mono8;
  std::uint64_t format_namespace = 0;
  std::uint64_t source_id = 10;
  std::uint64_t region_id = 20;
  std::uint64_t purpose_id = 30;
  std::uint32_t width = 0;
  std::uint32_t height = 0;
};

struct BufferData {
  std::vector<std::uint8_t> storage;
  std::uint8_t* external_base = nullptr;
  std::size_t external_capacity = 0;
  void* user = nullptr;
  bool queued = false;
  bool ready = false;
  bool acquiring = false;
  bool revoked = false;

  std::uint8_t* data_ptr() noexcept {
    return external_base ? external_base : storage.data();
  }
  std::size_t data_capacity() const noexcept {
    return external_base ? external_capacity : storage.size();
  }

  std::size_t capacity = 0;
  std::size_t size_filled = 0;
  std::size_t data_size = 0;
  std::size_t image_offset = 0;
  std::size_t x_padding = 0;
  std::size_t y_padding = 0;
  std::size_t delivered_height = 0;
  std::uint64_t width = 0;
  std::uint64_t height = 0;
  std::uint64_t pixel_format = mono8;
  std::uint64_t payload_type = PAYLOAD_TYPE_IMAGE;
  std::uint64_t format_namespace = 0;
  std::uint64_t frame_id = 0;
  std::uint64_t timestamp = 0;
  std::uint64_t timestamp_ns = 0;
  bool frame_id_available = true;
  bool timestamp_available = true;
  bool timestamp_ns_available = true;
  std::int32_t pixel_endianness = 0;
  bool incomplete = false;
  bool image_present = true;
  bool image_present_available = true;
  bool contains_chunk = false;
  bool data_larger_than_buffer = false;
  std::vector<ChunkData> chunks;
  std::vector<PartData> parts;
};

struct EventData {
  EVENTSRC_HANDLE source = nullptr;
  EVENT_TYPE type = EVENT_NEW_BUFFER;
  bool killed = false;
  std::string device;
};

struct StreamData {
  std::string id = "stream0";
  bool grabbing = false;
  bool stuck = false;
  bool finite = false;
  std::uint64_t remaining = 0;
  std::uint64_t frame_counter = 0;
  std::uint64_t trigger_pending = 0;
  std::uint64_t delivered = 0;
  std::uint64_t underrun = 0;
  std::uint64_t started = 0;
  std::uint64_t announced = 0;
  std::vector<std::unique_ptr<BufferData>> buffers;
  std::deque<BufferData*> input;
  EventData* new_buffer_event = nullptr;
};

struct DeviceData {
  bool open = false;
  StreamData stream;
  std::uint32_t width = 64;
  std::uint32_t height = 4;
  std::uint32_t pixel_format = static_cast<std::uint32_t>(mono8);
  std::uint32_t component_selector = 0;
  std::uint32_t acquisition_mode = 0;
  std::map<std::uint32_t, std::uint32_t> extra_features;
};

/** @brief Every GenTL handle is also a port so module XML can load without IFGetPort. */
struct HandleBase {
  int tag = 0;
  std::string id;
  std::string module = "Device";
};
struct TlHandle : HandleBase {
  TlHandle() { tag = 0; module = "System/TL"; }
};
struct IfHandle : HandleBase {
  explicit IfHandle(std::string interface_id)
  { tag = 1; id = std::move(interface_id); module = "Interface"; }
};
struct DevHandle : HandleBase {
  explicit DevHandle(std::string device)
  { tag = 2; id = std::move(device); module = "Device"; }
};
struct DsHandle : HandleBase {
  explicit DsHandle(std::string device)
  { tag = 3; id = std::move(device); module = "Device"; }
};
struct PortHandle : HandleBase {
  PortHandle(std::string device, std::string port_module)
  { tag = 4; id = std::move(device); module = std::move(port_module); }
};

std::mutex g_mutex;
std::condition_variable g_condition;
std::map<std::string, DeviceData> g_devices;
std::string g_xml;
std::string g_interface_xml;
std::string g_system_xml;
std::uint32_t g_system_heartbeat = 1;
std::uint32_t g_system_commands = 0;
const std::string g_interface_id = "SyntheticBoard";
std::string g_interface_type;
int g_device_count = 1;
std::vector<EventData*> g_events;

struct TestCaptureFacts {
  bool frame_id_available = true;
  std::uint64_t frame_id = 0;
  bool timestamp_available = true;
  std::uint64_t timestamp = 0;
  bool timestamp_ns_available = true;
  std::uint64_t timestamp_ns = 0;
};

std::map<std::uint32_t, TestCaptureFacts> g_test_capture_facts;
GC_ERROR g_last_error = GC_ERR_SUCCESS;
std::string g_last_error_text;

std::mutex g_test_mutex;
std::condition_variable g_test_condition;
std::map<std::pair<std::uint32_t, std::uint64_t>, std::uint64_t> g_test_read_counts;
std::map<std::uint32_t, std::uint64_t> g_test_tag_totals;
std::uint32_t g_test_block_tag = 0;
std::uint64_t g_test_block_address = 0;
bool g_test_block_armed = false;
bool g_test_block_entered = false;
bool g_test_block_release = true;

/** What a stop of the camera meets. Guarded by g_mutex. */
enum class StopFailure : std::uint32_t {
  None = 0,
  Stream = 1,       // DSStopAcquisition fails and the stream stays busy until it is closed.
  Command = 2,      // The camera refuses AcquisitionStop.
  AlreadyEnded = 3, // DSStopAcquisition answers that the counted acquisition has ended.
  Lost = 4,         // Nothing reaches the camera any more, and the producer reports no access.
  Io = 5,           // The same errors while the producer still has access to the camera.
};
StopFailure g_test_stop_failure = StopFailure::None;
bool g_test_no_frames = false;
/** Cameras without power or cable. The producer still lists them and reports them as open. */
std::set<std::string> g_test_unplugged;

void resetTestStateLocked() {
  g_test_read_counts.clear();
  g_test_tag_totals.clear();
  g_test_block_tag = 0;
  g_test_block_address = 0;
  g_test_block_armed = false;
  g_test_block_entered = false;
  g_test_block_release = true;
}

bool cameraIoFails() {
  return g_test_stop_failure == StopFailure::Lost || g_test_stop_failure == StopFailure::Io;
}

/** True for the port of a camera whose transfers fail. */
bool cameraIoFails(const HandleBase& handle) {
  return (cameraIoFails() || g_test_unplugged.count(handle.id)) && handle.tag == 4
      && handle.module == "Device";
}

void testReadBegin(const HandleBase& handle, const std::uint64_t address) {
  if (address == 0) return;
  const auto tag = static_cast<std::uint32_t>(handle.tag);
  std::unique_lock lock(g_test_mutex);
  ++g_test_read_counts[{tag, address}];
  ++g_test_tag_totals[tag];
  if (g_test_block_armed && g_test_block_tag == tag && g_test_block_address == address) {
    g_test_block_armed = false;
    g_test_block_entered = true;
    g_test_condition.notify_all();
    g_test_condition.wait(lock, [] { return g_test_block_release; });
  }
}

void setLastError(GC_ERROR code, std::string_view text) {
  g_last_error = code;
  g_last_error_text.assign(text);
}

bool valid(void* handle) {
  return handle != nullptr;
}

bool8_t b8(bool value) {
  return value ? bool8_t{1} : bool8_t{0};
}

std::string deviceId(const std::uint32_t index) {
  return "SyntheticCam" + std::to_string(index);
}

std::uint32_t deviceIndex(const std::string& id) {
  if (id.rfind("SyntheticCam", 0) != 0) return std::numeric_limits<std::uint32_t>::max();
  const auto number = id.substr(12);
  char* end = nullptr;
  const auto index = std::strtoul(number.c_str(), &end, 10);
  return end == number.c_str() || *end ? std::numeric_limits<std::uint32_t>::max()
                                       : static_cast<std::uint32_t>(index);
}

/** Dynamic loss knobs are read per call so one test can change them mid-session. */
std::set<std::uint32_t> hiddenDevices() {
  std::set<std::uint32_t> hidden;
  const char* value = std::getenv("ONEGEN_SYNTHETIC_HIDDEN_DEVICES");
  if (!value) return hidden;
  std::string_view text(value);
  while (!text.empty()) {
    const auto comma = text.find(',');
    const auto token = text.substr(0, comma);
    hidden.insert(static_cast<std::uint32_t>(parseUnsigned(std::string(token).c_str(),
        std::numeric_limits<std::uint32_t>::max())));
    if (comma == std::string_view::npos) break;
    text.remove_prefix(comma + 1);
  }
  return hidden;
}

bool deviceAvailable(const std::uint32_t index) {
  return index < static_cast<std::uint32_t>(g_device_count)
      && !hiddenDevices().count(index);
}

void syntheticParameterDelay() {
  const char* value = std::getenv("ONEGEN_SYNTHETIC_PARAMETER_DELAY_MS");
  if (!value || !*value) return;
  const auto ms = parseUnsigned(value, 0);
  if (ms) std::this_thread::sleep_for(std::chrono::milliseconds(ms));
}

bool interfaceHidden() {
  const char* value = std::getenv("ONEGEN_SYNTHETIC_HIDDEN_INTERFACE");
  return value && *value && std::string_view(value) != "0";
}

bool startFailure(const std::string& id) {
  const char* value = std::getenv("ONEGEN_SYNTHETIC_START_FAILURE");
  if (!value) return false;
  return std::to_string(deviceIndex(id)) == value;
}

bool acquisitionFailure(const std::string& id) {
  const char* value = std::getenv("ONEGEN_SYNTHETIC_ACQUISITION_FAILURE");
  if (!value) return false;
  return std::string_view(value) == "all" || std::to_string(deviceIndex(id)) == value;
}

DeviceData& deviceData(const std::string& id) {
  return g_devices[id];
}

void resetDevices() {
  g_devices.clear();
  g_test_capture_facts.clear();
  for (int index = 0; index < g_device_count; ++index) g_devices[deviceId(index)] = DeviceData{};
}

std::optional<std::uint32_t> visibleDeviceAt(const std::uint32_t position) {
  std::uint32_t seen = 0;
  for (int index = 0; index < g_device_count; ++index) {
    if (!deviceAvailable(static_cast<std::uint32_t>(index))) continue;
    if (seen++ == position) return static_cast<std::uint32_t>(index);
  }
  return std::nullopt;
}

template <class T>
GC_ERROR give(INFO_DATATYPE* type, void* buffer, std::size_t* size,
              INFO_DATATYPE data_type, const T& value) {
  if (type) *type = data_type;
  if (!size) return GC_ERR_INVALID_PARAMETER;
  if (!buffer) {
    *size = sizeof(T);
    return GC_ERR_BUFFER_TOO_SMALL;
  }
  if (*size < sizeof(T)) {
    *size = sizeof(T);
    return GC_ERR_BUFFER_TOO_SMALL;
  }
  std::memcpy(buffer, &value, sizeof(T));
  *size = sizeof(T);
  return GC_ERR_SUCCESS;
}

GC_ERROR giveString(INFO_DATATYPE* type, void* buffer, std::size_t* size,
                    std::string_view value) {
  if (type) *type = INFO_DATATYPE_STRING;
  if (!size) return GC_ERR_INVALID_PARAMETER;
  const auto required = value.size() + 1;
  if (!buffer) {
    *size = required;
    return GC_ERR_BUFFER_TOO_SMALL;
  }
  if (*size < required) {
    *size = required;
    return GC_ERR_BUFFER_TOO_SMALL;
  }
  std::memcpy(buffer, value.data(), value.size());
  static_cast<char*>(buffer)[value.size()] = '\0';
  *size = required;
  return GC_ERR_SUCCESS;
}

std::string hex(std::uint64_t value) {
  std::ostringstream out;
  out << std::hex << value;
  return out.str();
}

std::string makeXml() {
  std::ostringstream out;
  out << R"XML(<?xml version="1.0" encoding="utf-8"?>
<RegisterDescription
    ModelName="SyntheticGenTL"
    VendorName="OneGen"
    StandardNameSpace="None"
    SchemaMajorVersion="1"
    SchemaMinorVersion="1"
    SchemaSubMinorVersion="0"
    MajorVersion="1"
    MinorVersion="0"
    SubMinorVersion="0"
    ProductGuid="7C3C3C6E-5B5A-4D7D-9C55-2B1D7D9A3F10"
    VersionGuid="BD5E8E76-51B7-4A57-8A54-3E1F5C3F5A22"
    xmlns="http://www.genicam.org/GenApi/Version_1_1">
  <Category Name="Root">
    <pFeature>Width</pFeature>
    <pFeature>Height</pFeature>
    <pFeature>PixelFormat</pFeature>
    <pFeature>TriggerSoftware</pFeature>
    <pFeature>ComponentSelector</pFeature>
    <pFeature>ComponentIDValue</pFeature>
    <pFeature>AcquisitionMode</pFeature>
)XML";
  for (std::uint32_t index = 0; index < g_extra_remote_features; ++index) {
    out << "    <pFeature>ExtraFeature" << std::setw(3) << std::setfill('0') << index
        << "</pFeature>\n";
  }
  out << R"XML(  </Category>
  <IntReg Name="WidthReg">
    <Address>4096</Address>
    <Length>4</Length>
    <AccessMode>RW</AccessMode>
    <pPort>Device</pPort>
    <Cachable>NoCache</Cachable>
    <Sign>Unsigned</Sign>
    <Endianess>LittleEndian</Endianess>
  </IntReg>
  <Integer Name="Width">
    <Streamable>Yes</Streamable>
    <pValue>WidthReg</pValue>
    <Min>1</Min>
    <Max>16777215</Max>
    <Inc>1</Inc>
  </Integer>
  <IntReg Name="HeightReg">
    <Address>4100</Address>
    <Length>4</Length>
    <AccessMode>RW</AccessMode>
    <pPort>Device</pPort>
    <Cachable>NoCache</Cachable>
    <Sign>Unsigned</Sign>
    <Endianess>LittleEndian</Endianess>
  </IntReg>
  <Integer Name="Height">
    <pValue>HeightReg</pValue>
    <Min>1</Min>
    <Max>16777215</Max>
    <Inc>1</Inc>
  </Integer>
  <IntReg Name="PixelFormatReg">
    <Address>4104</Address>
    <Length>4</Length>
    <AccessMode>RW</AccessMode>
    <pPort>Device</pPort>
    <Cachable>NoCache</Cachable>
    <Sign>Unsigned</Sign>
    <Endianess>LittleEndian</Endianess>
  </IntReg>
  <Enumeration Name="PixelFormat">
    <EnumEntry Name="Mono8"><Value>17301505</Value></EnumEntry>
    <EnumEntry Name="BayerRG8"><Value>17301513</Value></EnumEntry>
    <EnumEntry Name="Mono10"><Value>17825795</Value></EnumEntry>
    <pValue>PixelFormatReg</pValue>
  </Enumeration>
  <IntReg Name="ComponentSelectorReg">
    <Address>4112</Address>
    <Length>4</Length>
    <AccessMode>RW</AccessMode>
    <pPort>Device</pPort>
    <Cachable>NoCache</Cachable>
    <Sign>Unsigned</Sign>
    <Endianess>LittleEndian</Endianess>
  </IntReg>
  <Enumeration Name="ComponentSelector">
    <Streamable>Yes</Streamable>
    <EnumEntry Name="Intensity"><Value>0</Value></EnumEntry>
    <EnumEntry Name="Depth"><Value>1</Value></EnumEntry>
)XML";
  if (g_scenario == Scenario::M10) {
    out << "    <EnumEntry Name=\"HugeComponent_";
    out << std::string(5000, 'H');
    out << "\"><Value>2</Value></EnumEntry>\n";
  }
  out << R"XML(    <pValue>ComponentSelectorReg</pValue>
    <pSelected>ComponentIDValue</pSelected>
  </Enumeration>
  <IntReg Name="ComponentIDValueReg">
    <Address>4116</Address>
    <Length>4</Length>
    <AccessMode>RO</AccessMode>
    <pPort>Device</pPort>
    <Cachable>NoCache</Cachable>
    <Sign>Signed</Sign>
    <Endianess>LittleEndian</Endianess>
  </IntReg>
  <Integer Name="ComponentIDValue">
    <pValue>ComponentIDValueReg</pValue>
  </Integer>
  <IntReg Name="TriggerSoftwareReg">
    <Address>4352</Address>
    <Length>4</Length>
    <AccessMode>RW</AccessMode>
    <pPort>Device</pPort>
    <Cachable>NoCache</Cachable>
    <Sign>Unsigned</Sign>
    <Endianess>LittleEndian</Endianess>
  </IntReg>
  <Command Name="TriggerSoftware">
    <pValue>TriggerSoftwareReg</pValue>
    <CommandValue>1</CommandValue>
  </Command>
  <IntReg Name="AcquisitionStartReg">
    <Address>4356</Address>
    <Length>4</Length>
    <AccessMode>RW</AccessMode>
    <pPort>Device</pPort>
    <Cachable>NoCache</Cachable>
    <Sign>Unsigned</Sign>
    <Endianess>LittleEndian</Endianess>
  </IntReg>
  <Command Name="AcquisitionStart">
    <pValue>AcquisitionStartReg</pValue>
    <CommandValue>1</CommandValue>
  </Command>
  <IntReg Name="AcquisitionStopReg">
    <Address>4360</Address>
    <Length>4</Length>
    <AccessMode>RW</AccessMode>
    <pPort>Device</pPort>
    <Cachable>NoCache</Cachable>
    <Sign>Unsigned</Sign>
    <Endianess>LittleEndian</Endianess>
  </IntReg>
  <Command Name="AcquisitionStop">
    <pValue>AcquisitionStopReg</pValue>
    <CommandValue>1</CommandValue>
  </Command>
  <IntReg Name="AcquisitionModeReg">
    <Address>4364</Address>
    <Length>4</Length>
    <AccessMode>)XML";
  out << (g_scenario == Scenario::M15 ? "RO" : "RW");
  out << R"XML(</AccessMode>
    <pPort>Device</pPort>
    <Cachable>NoCache</Cachable>
    <Sign>Unsigned</Sign>
    <Endianess>LittleEndian</Endianess>
  </IntReg>
  <Enumeration Name="AcquisitionMode">
    <Streamable>Yes</Streamable>
    <EnumEntry Name="Continuous"><Value>0</Value></EnumEntry>
    <EnumEntry Name="SingleFrame"><Value>1</Value></EnumEntry>
    <pValue>AcquisitionModeReg</pValue>
  </Enumeration>
)XML";
  if (g_scenario == Scenario::M16) {
    // In no category: the value exists only in the chunk of a buffer.
    out << R"XML(  <FloatReg Name="ChunkExposureTimeReg">
    <Address>0</Address>
    <Length>8</Length>
    <AccessMode>RO</AccessMode>
    <pPort>ChunkPort</pPort>
    <Endianess>LittleEndian</Endianess>
  </FloatReg>
  <Float Name="ChunkExposureTime">
    <pValue>ChunkExposureTimeReg</pValue>
    <Unit>us</Unit>
  </Float>
  <Port Name="ChunkPort">
    <ChunkID>E1</ChunkID>
  </Port>
)XML";
  }
  for (std::uint32_t index = 0; index < g_extra_remote_features; ++index) {
    out << "  <IntReg Name=\"ExtraFeature" << std::setw(3) << std::setfill('0') << index
        << "Reg\">\n    <Address>" << (extra_feature_register_base + index * 4)
        << "</Address>\n    <Length>4</Length>\n    <AccessMode>RW</AccessMode>\n"
           "    <pPort>Device</pPort>\n    <Cachable>NoCache</Cachable>\n"
           "    <Sign>Unsigned</Sign>\n    <Endianess>LittleEndian</Endianess>\n  </IntReg>\n"
           "  <Integer Name=\"ExtraFeature" << std::setw(3) << std::setfill('0') << index
        << "\">\n    <pValue>ExtraFeature" << std::setw(3) << std::setfill('0') << index
        << "Reg</pValue>\n    <Min>0</Min>\n    <Max>100000</Max>\n    <Inc>1</Inc>\n"
           "  </Integer>\n";
  }
  out << R"XML(  <IntReg Name="UnimplementedReadReg">
    <Address>4884</Address>
    <Length>4</Length>
    <AccessMode>RO</AccessMode>
    <pPort>Device</pPort>
    <Sign>Unsigned</Sign>
    <Endianess>LittleEndian</Endianess>
  </IntReg>
  <Integer Name="UnimplementedRead">
    <pValue>UnimplementedReadReg</pValue>
  </Integer>
  <Port Name="Device"/>
</RegisterDescription>
)XML";
  return out.str();
}

std::string makeInterfaceXml() {
  std::ostringstream out;
  out << R"XML(<?xml version="1.0" encoding="utf-8"?>
<RegisterDescription
    ModelName="SyntheticInterface"
    VendorName="OneGen"
    StandardNameSpace="None"
    SchemaMajorVersion="1"
    SchemaMinorVersion="1"
    SchemaSubMinorVersion="0"
    MajorVersion="1"
    MinorVersion="0"
    SubMinorVersion="0"
    ProductGuid="8D7E8A44-2B3C-4C2E-8F6A-9D5E2A4B7C31"
    VersionGuid="4F5C1C2D-6E7A-4B8C-9D01-2E3F4A5B6C7D"
    xmlns="http://www.genicam.org/GenApi/Version_1_1">
  <Category Name="Root">
    <pFeature>InterfaceSpeed</pFeature>
    <pFeature>InterfaceType</pFeature>
  </Category>
  <IntReg Name="InterfaceSpeedReg">
    <Address>8192</Address>
    <Length>4</Length>
    <AccessMode>RW</AccessMode>
    <pPort>Interface</pPort>
    <Sign>Unsigned</Sign>
    <Endianess>LittleEndian</Endianess>
  </IntReg>
  <Integer Name="InterfaceSpeed">
    <Streamable>Yes</Streamable>
    <pValue>InterfaceSpeedReg</pValue>
    <Min>0</Min>
    <Max>100000</Max>
    <Inc>1</Inc>
  </Integer>
  <IntReg Name="InterfaceTypeReg">
    <Address>8196</Address>
    <Length>4</Length>
    <AccessMode>RO</AccessMode>
    <pPort>Interface</pPort>
    <Sign>Unsigned</Sign>
    <Endianess>LittleEndian</Endianess>
  </IntReg>
  <Integer Name="InterfaceType">
    <pValue>InterfaceTypeReg</pValue>
  </Integer>
  <Port Name="Interface"/>
</RegisterDescription>
)XML";
  return out.str();
}

std::string makeSystemXml() {
  std::ostringstream out;
  out << R"XML(<?xml version="1.0" encoding="utf-8"?>
<RegisterDescription
    ModelName="SyntheticSystem"
    VendorName="OneGen"
    StandardNameSpace="None"
    SchemaMajorVersion="1"
    SchemaMinorVersion="1"
    SchemaSubMinorVersion="0"
    MajorVersion="1"
    MinorVersion="0"
    SubMinorVersion="0"
    ProductGuid="1A7C1C77-6E9A-4C22-B8F1-2B3D4C5E6F70"
    VersionGuid="2B8D2D88-7FAB-4D33-C9A2-3C4E5D6F7081"
    xmlns="http://www.genicam.org/GenApi/Version_1_1">
  <Category Name="Root">
    <pFeature>SystemHeartbeat</pFeature>
    <pFeature>SystemCommand</pFeature>
  </Category>
  <IntReg Name="SystemHeartbeatReg">
    <Address>9216</Address>
    <Length>4</Length>
    <AccessMode>RW</AccessMode>
    <pPort>System</pPort>
    <Sign>Unsigned</Sign>
    <Endianess>LittleEndian</Endianess>
  </IntReg>
  <Integer Name="SystemHeartbeat">
    <Streamable>Yes</Streamable>
    <pValue>SystemHeartbeatReg</pValue>
    <Min>0</Min>
    <Max>1000</Max>
    <Inc>1</Inc>
  </Integer>
  <IntReg Name="SystemCommandReg">
    <Address>9220</Address>
    <Length>4</Length>
    <AccessMode>RW</AccessMode>
    <pPort>System</pPort>
    <Sign>Unsigned</Sign>
    <Endianess>LittleEndian</Endianess>
  </IntReg>
  <Command Name="SystemCommand">
    <pValue>SystemCommandReg</pValue>
    <CommandValue>1</CommandValue>
  </Command>
  <Port Name="System"/>
</RegisterDescription>
)XML";
  return out.str();
}

void resetFrame(BufferData& buffer) {
  buffer.size_filled = 0;
  buffer.data_size = 0;
  buffer.image_offset = 0;
  buffer.x_padding = 0;
  buffer.y_padding = 0;
  buffer.delivered_height = 0;
  buffer.width = 0;
  buffer.height = 0;
  buffer.pixel_format = mono8;
  buffer.payload_type = PAYLOAD_TYPE_IMAGE;
  buffer.format_namespace = 0;
  buffer.pixel_endianness = 0;
  buffer.incomplete = false;
  buffer.image_present = true;
  buffer.image_present_available = true;
  buffer.contains_chunk = false;
  buffer.data_larger_than_buffer = false;
  buffer.chunks.clear();
  buffer.parts.clear();
  buffer.frame_id = 0;
  buffer.timestamp = 0;
  buffer.timestamp_ns = 0;
  buffer.frame_id_available = true;
  buffer.timestamp_available = true;
  buffer.timestamp_ns_available = true;
}

void fillPattern(BufferData& buffer, std::uint64_t frame) {
  std::uint8_t* const dst = buffer.data_ptr();
  const std::size_t limit = buffer.external_base
      ? std::min(buffer.size_filled, buffer.external_capacity)
      : buffer.storage.size();
  for (std::size_t index = 0; index < limit; ++index)
    dst[index] = static_cast<std::uint8_t>((frame * 37 + index * 13) & 0xff);
}

void fillFrame(BufferData& buffer, std::uint64_t frame, std::uint32_t device = 0) {
  resetFrame(buffer);
  buffer.frame_id = frame;
  buffer.timestamp = 1000 + frame * 7;
  buffer.timestamp_ns = 2000 + frame * 9;
  if (const auto found = g_test_capture_facts.find(device);
      found != g_test_capture_facts.end()) {
    const auto& facts = found->second;
    buffer.frame_id_available = facts.frame_id_available;
    buffer.frame_id = facts.frame_id_available ? facts.frame_id : 0;
    buffer.timestamp_available = facts.timestamp_available;
    buffer.timestamp = facts.timestamp_available ? facts.timestamp : 0;
    buffer.timestamp_ns_available = facts.timestamp_ns_available;
    buffer.timestamp_ns = facts.timestamp_ns_available ? facts.timestamp_ns : 0;
  }

  if (g_format_override.enabled) {
    const auto layout = onegen::transport_image_layout(g_format_override.format);
    const auto planes = static_cast<std::uint64_t>(layout.planes);
    const auto per_plane_bits = std::max<std::uint64_t>(1U, layout.row_bits_per_pixel);
    const auto row_bytes = (static_cast<std::uint64_t>(g_format_override.width) * per_plane_bits + 7U) / 8U
        + g_format_override.x_padding;
    const auto filled = g_format_override.image_offset + row_bytes * g_format_override.height * planes
        + g_format_override.trailing;
    buffer.width = g_format_override.width;
    buffer.height = g_format_override.height;
    buffer.pixel_format = g_format_override.format;
    buffer.payload_type = PAYLOAD_TYPE_IMAGE;
    buffer.x_padding = g_format_override.x_padding;
    buffer.image_offset = g_format_override.image_offset;
    buffer.size_filled = filled;
    buffer.data_size = filled;
    if (buffer.external_base) {
      buffer.capacity = buffer.external_capacity;
      if (buffer.size_filled > buffer.capacity) {
        buffer.size_filled = buffer.capacity;
        buffer.data_size = buffer.capacity;
      }
    } else {
      buffer.capacity = filled + 64;
      buffer.storage.assign(buffer.capacity, 0);
    }
    buffer.pixel_endianness = g_format_override.endianness;
    fillPattern(buffer, frame);
    return;
  }

  const auto base = [&](std::uint64_t width, std::uint64_t height,
                        std::uint64_t format, std::uint64_t payload,
                        std::size_t filled, std::size_t capacity) {
    buffer.width = width;
    buffer.height = height;
    buffer.pixel_format = format;
    buffer.payload_type = payload;
    buffer.size_filled = filled;
    buffer.data_size = filled;
    if (buffer.external_base) {
      buffer.capacity = buffer.external_capacity;
      if (buffer.size_filled > buffer.capacity) {
        buffer.size_filled = buffer.capacity;
        buffer.data_size = buffer.capacity;
      }
    } else {
      buffer.capacity = capacity;
      buffer.storage.assign(capacity, 0);
    }
    fillPattern(buffer, frame);
  };

  switch (g_scenario) {
    case Scenario::M1:
      base(64, 4, bayer_rg8, PAYLOAD_TYPE_IMAGE, 268, 300);
      buffer.x_padding = 3;
      buffer.data_size = 0;
      break;
    case Scenario::M2:
      base(64, 4, mono8, PAYLOAD_TYPE_IMAGE, 272, 300);
      buffer.image_offset = 16;
      buffer.y_padding = 2;
      break;
    case Scenario::M3:
      base(64, 4, mono8, PAYLOAD_TYPE_IMAGE, 256, 256);
      buffer.delivered_height = 0;
      break;
    case Scenario::M4:
      base(64, 4, mono8, PAYLOAD_TYPE_IMAGE, 256, 256);
      buffer.delivered_height = 4;
      break;
    case Scenario::M5:
      base(64, 4, mono8, PAYLOAD_TYPE_IMAGE, 256, 256);
      buffer.image_present = (frame % 2) != 0;
      break;
    case Scenario::M8:
      // Half of the image arrived.
      base(64, 4, mono8, PAYLOAD_TYPE_IMAGE, 128, 256);
      buffer.data_size = 256;
      buffer.incomplete = true;
      buffer.delivered_height = 2;
      break;
    case Scenario::M12:
      if (frame % 2) base(64, 4, mono8, PAYLOAD_TYPE_IMAGE, 256, 256);
      else base(64, 8, mono8, PAYLOAD_TYPE_IMAGE, 512, 512);
      break;
    case Scenario::M13:
      base(64, 4, mono8, PAYLOAD_TYPE_IMAGE, 256, 256);
      if (frame <= 2) buffer.image_offset = buffer.size_filled + 1;
      break;
    case Scenario::M14:
      if (frame == 1) {
        base(64, 4, mono8, PAYLOAD_TYPE_IMAGE, 256, 256);
      } else {
        base(1, 1, mono8, PAYLOAD_TYPE_IMAGE, 1, 1);
        buffer.image_offset = buffer.size_filled + 1;
      }
      break;
    case Scenario::M9: {
      const auto variant = frame % 4;
      if (variant == 0) {
        base(64, 4, mono10, PAYLOAD_TYPE_IMAGE, 512, 512);
      } else if (variant == 1) {
        base(64, 4, mono8, PAYLOAD_TYPE_IMAGE, 264, 264);
        buffer.contains_chunk = true;
        buffer.chunks.push_back({17, 256, 4});
        buffer.chunks.push_back({18, 260, 4});
      } else if (variant == 2) {
        base(32, 4, mono8, PAYLOAD_TYPE_MULTI_PART, 256, 256);
        PartData first;
        first.offset = 0;
        first.size = 128;
        first.width = 32;
        first.height = 4;
        PartData second;
        second.offset = 128;
        second.size = 128;
        second.width = 32;
        second.height = 4;
        second.source_id = 11;
        second.region_id = 21;
        second.purpose_id = 31;
        buffer.parts.push_back(first);
        buffer.parts.push_back(second);
        buffer.image_present = false;
      } else {
        base(8, 8, mono8, PAYLOAD_TYPE_JPEG, 64, 64);
        buffer.image_present = false;
        buffer.pixel_endianness = 0;
      }
      break;
    }
    case Scenario::M16: {
      // An image followed by its exposure time as a chunk.
      base(64, 4, mono8, PAYLOAD_TYPE_IMAGE, 264, 264);
      buffer.contains_chunk = true;
      buffer.chunks.push_back({0xE1, 256, 8});
      const double exposure = 1000.0 + static_cast<double>(frame);
      if (buffer.data_capacity() >= 256 + sizeof(exposure))
        std::memcpy(buffer.data_ptr() + 256, &exposure, sizeof(exposure));
      break;
    }
    case Scenario::PlanarPartial: {
      base(32, 4, mono8, PAYLOAD_TYPE_MULTI_PART, 384, 384);
      PartData image;
      image.width = 32;
      image.height = 4;
      image.size = 128;
      PartData a = image;
      a.offset = 128;
      a.data_type = PART_DATATYPE_3D_PLANE_TRIPLANAR;
      a.data_format = 0x010800af;
      PartData b = a;
      b.offset = 256;
      b.data_format = 0x010800b0;
      buffer.parts = {image, a, b};
      buffer.image_present = false;
      break;
    }
    case Scenario::ChunkImageDescriptor: {
      // Chunk payload whose producer cannot answer BUFFER_INFO_IMAGEPRESENT; its chunk
      // descriptor at the image offset bounds the complete 64x4 Mono8 image, then a chunk.
      base(64, 4, mono8, PAYLOAD_TYPE_CHUNK_DATA, 264, 264);
      buffer.format_namespace = PIXELFORMAT_NAMESPACE_PFNC_32BIT;
      buffer.delivered_height = 4; // Complete reported Mono8 raster.
      buffer.image_present_available = false;
      buffer.contains_chunk = true;
      buffer.chunks.push_back({0, 0, 256});
      buffer.chunks.push_back({0xE1, 256, 8});
      break;
    }
    case Scenario::ChunkImageDeclared: {
      // The same missing answer, but no chunk descriptor: the delivered bytes hold the
      // complete declared image and eight trailing bytes of undetectable chunk data.
      base(64, 4, mono8, PAYLOAD_TYPE_CHUNK_DATA, 264, 264);
      buffer.format_namespace = PIXELFORMAT_NAMESPACE_PFNC_32BIT;
      buffer.delivered_height = 4; // Complete reported Mono8 raster.
      buffer.image_present_available = false;
      break;
    }
    case Scenario::ChunkImageRangeShort: {
      // The delivered bytes hold the declared image, but the descriptors end it at 128 of
      // its 256 bytes and metadata follows there: the image range, not the filled count, bounds it.
      base(64, 4, mono8, PAYLOAD_TYPE_CHUNK_DATA, 264, 264);
      buffer.image_present_available = false;
      buffer.contains_chunk = true;
      buffer.chunks.push_back({0, 0, 128});
      buffer.chunks.push_back({0xE1, 128, 136});
      break;
    }
    case Scenario::ChunkNoImage: {
      // The producer answers that the chunk payload holds no image, descriptor notwithstanding.
      base(64, 4, mono8, PAYLOAD_TYPE_CHUNK_DATA, 264, 264);
      buffer.image_present = false;
      buffer.contains_chunk = true;
      buffer.chunks.push_back({0, 0, 256});
      buffer.chunks.push_back({0xE1, 256, 8});
      break;
    }
    default:
      base(64, 4, mono8, PAYLOAD_TYPE_IMAGE, 256, 256);
      break;
  }
}

bool acquireReady(const StreamData& stream) {
  if (!stream.grabbing || g_test_no_frames) return false;
  if (stream.finite && stream.remaining == 0) return false;
  return !stream.input.empty();
}

GC_ERROR takeBuffer(std::unique_lock<std::mutex>& lock, EventData* event,
                    void* data, std::size_t* size, std::uint64_t timeout) {
  if (!event) return GC_ERR_INVALID_HANDLE;
  if (event->type != EVENT_NEW_BUFFER) {
    if (size) *size = 0;
    return GC_ERR_TIMEOUT;
  }
  if (event->killed) return GC_ERR_ABORT;
  if (acquisitionFailure(event->device)) {
    if (size) *size = 0;
    return GC_ERR_ABORT;
  }

  auto& stream = deviceData(event->device).stream;
  const auto delivers = [&] { return !g_test_unplugged.count(event->device) && acquireReady(stream); };
  const auto ready = [&] { return event->killed || delivers(); };
  const auto deadline = timeout == GENTL_INFINITE
      ? std::chrono::steady_clock::time_point::max()
      : std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout);
  while (!ready()) {
    if (timeout == 0) {
      if (size) *size = 0;
      return GC_ERR_TIMEOUT;
    }
    if (deadline == std::chrono::steady_clock::time_point::max()) {
      g_condition.wait(lock);
    } else if (g_condition.wait_until(lock, deadline) == std::cv_status::timeout) {
      break;
    }
  }
  if (event->killed) return GC_ERR_ABORT;
  if (!delivers()) {
    if (size) *size = 0;
    return GC_ERR_TIMEOUT;
  }

  BufferData* buffer = stream.input.front();
  stream.input.pop_front();
  ++stream.frame_counter;
  fillFrame(*buffer, stream.frame_counter, deviceIndex(event->device));
  if (stream.finite) --stream.remaining;
  ++stream.delivered;
  ++stream.started;
  buffer->queued = false;
  buffer->ready = true;

  EVENT_NEW_BUFFER_DATA event_data{};
  event_data.BufferHandle = buffer;
  event_data.pUserPointer = buffer->user;
  if (g_scenario == Scenario::M9) {
    // Pace the M9 format matrix for the one-frame non-direct transport credit:
    // the worker drops a fallback frame when the host has not read the prior one.
    lock.unlock();
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  return give(nullptr, data, size, INFO_DATATYPE_UNKNOWN, event_data);
}

GC_ERROR readRegister(const std::string& device, std::uint64_t address, void* buffer,
                      std::size_t* size) {
  syntheticParameterDelay();
  if (!size) return GC_ERR_INVALID_PARAMETER;
  if (!buffer) {
    *size = 4;
    return GC_ERR_BUFFER_TOO_SMALL;
  }
  if (*size < 4) {
    *size = 4;
    return GC_ERR_BUFFER_TOO_SMALL;
  }
  auto& state = deviceData(device);
  std::uint32_t value = 0;
  if (address >= extra_feature_register_base
      && address < extra_feature_register_base + g_extra_remote_features * 4U
      && (address - extra_feature_register_base) % 4U == 0) {
    const auto index = static_cast<std::uint32_t>((address - extra_feature_register_base) / 4U);
    const auto& state = deviceData(device);
    const auto found = state.extra_features.find(index);
    value = found == state.extra_features.end() ? 0 : found->second;
    std::memcpy(buffer, &value, sizeof(value));
    *size = sizeof(value);
    return GC_ERR_SUCCESS;
  }
  switch (address) {
    case width_register: value = state.width; break;
    case height_register: value = state.height; break;
    case pixel_format_register: value = state.pixel_format; break;
    case component_selector_register: value = state.component_selector; break;
    case component_id_register:
      value = state.component_selector == 0 ? 7 : (state.component_selector == 1 ? 9 : 11);
      break;
    case payload_size_register: value = 64 * 4; break;
    case trigger_register:
    case acquisition_start_register:
    case acquisition_stop_register:
      value = 0;
      break;
    case acquisition_mode_register:
      value = state.acquisition_mode;
      break;
    case unimplemented_read_register:
      setLastError(GC_ERR_ERROR,
          "Register at Address 4884 is not implemented or has no read permission.");
      return GC_ERR_ERROR;
    default:
      return GC_ERR_INVALID_ADDRESS;
  }
  std::memcpy(buffer, &value, sizeof(value));
  *size = sizeof(value);
  return GC_ERR_SUCCESS;
}

GC_ERROR writeRegister(const std::string& device, std::uint64_t address, const void* buffer,
                       std::size_t* size) {
  if (!buffer || !size || *size != 4) return GC_ERR_INVALID_PARAMETER;
  std::uint32_t value = 0;
  std::memcpy(&value, buffer, sizeof(value));
  auto& state = deviceData(device);
  if (address >= extra_feature_register_base
      && address < extra_feature_register_base + g_extra_remote_features * 4U
      && (address - extra_feature_register_base) % 4U == 0) {
    const auto index = static_cast<std::uint32_t>((address - extra_feature_register_base) / 4U);
    state.extra_features[index] = value;
    return GC_ERR_SUCCESS;
  }
  switch (address) {
    case component_selector_register:
      state.component_selector = value;
      return GC_ERR_SUCCESS;
    case trigger_register:
      if (state.stream.grabbing && !state.stream.finite) {
        ++state.stream.trigger_pending;
        g_condition.notify_all();
      }
      return GC_ERR_SUCCESS;
    case acquisition_start_register:
      return GC_ERR_SUCCESS;
    case acquisition_stop_register:
      if (g_test_stop_failure == StopFailure::Command) {
        setLastError(GC_ERR_ERROR, "The camera refused the command.");
        return GC_ERR_ERROR;
      }
      return GC_ERR_SUCCESS;
    case acquisition_mode_register:
      state.acquisition_mode = value;
      return GC_ERR_SUCCESS;
    case width_register:
      state.width = value;
      return GC_ERR_SUCCESS;
    case height_register:
      state.height = value;
      return GC_ERR_SUCCESS;
    case pixel_format_register:
      state.pixel_format = value;
      return GC_ERR_SUCCESS;
    default:
      return GC_ERR_INVALID_ADDRESS;
  }
}

GC_ERROR readInterfaceRegister(std::uint64_t address, void* buffer, std::size_t* size) {
  if (!size) return GC_ERR_INVALID_PARAMETER;
  if (!buffer) {
    *size = 4;
    return GC_ERR_BUFFER_TOO_SMALL;
  }
  if (*size < 4) {
    *size = 4;
    return GC_ERR_BUFFER_TOO_SMALL;
  }
  std::uint32_t value = 0;
  switch (address) {
    case 8192: value = 1000; break;
    case 8196: value = 1; break;
    default: return GC_ERR_INVALID_ADDRESS;
  }
  std::memcpy(buffer, &value, sizeof(value));
  *size = sizeof(value);
  return GC_ERR_SUCCESS;
}

GC_ERROR readSystemRegister(std::uint64_t address, void* buffer, std::size_t* size) {
  if (!size) return GC_ERR_INVALID_PARAMETER;
  if (!buffer) {
    *size = 4;
    return GC_ERR_BUFFER_TOO_SMALL;
  }
  if (*size < 4) {
    *size = 4;
    return GC_ERR_BUFFER_TOO_SMALL;
  }
  std::uint32_t value = 0;
  switch (address) {
    case 9216: value = g_system_heartbeat; break;
    case 9220: value = g_system_commands; break;
    default: return GC_ERR_INVALID_ADDRESS;
  }
  std::memcpy(buffer, &value, sizeof(value));
  *size = sizeof(value);
  return GC_ERR_SUCCESS;
}

GC_ERROR writeSystemRegister(std::uint64_t address, const void* buffer, std::size_t* size) {
  if (!buffer || !size || *size != 4) return GC_ERR_INVALID_PARAMETER;
  std::uint32_t value = 0;
  std::memcpy(&value, buffer, sizeof(value));
  switch (address) {
    case 9216: g_system_heartbeat = value; return GC_ERR_SUCCESS;
    case 9220: ++g_system_commands; return GC_ERR_SUCCESS;
    default: return GC_ERR_INVALID_ADDRESS;
  }
}

const std::string& moduleXml(const std::string& module) {
  if (module == "Interface") return g_interface_xml;
  if (module == "System/TL") return g_system_xml;
  return g_xml;
}

std::string portUrl(const std::string& module) {
  const auto& xml = moduleXml(module);
  return "local:synthetic.xml;0;" + hex(xml.size());
}

}  // namespace

extern "C" {

TEST_EXPORT GC_ERROR GC_CALLTYPE GCGetInfo(TL_INFO_CMD command, INFO_DATATYPE* type,
                                            void* buffer, std::size_t* size) {
  std::lock_guard lock(g_mutex);
  switch (command) {
    case TL_INFO_ID: return giveString(type, buffer, size, "SyntheticGenTL");
    case TL_INFO_VENDOR: return giveString(type, buffer, size, "OneGen");
    case TL_INFO_MODEL: return giveString(type, buffer, size, "SyntheticGenTL");
    case TL_INFO_VERSION: return giveString(type, buffer, size, "1.0.0");
    case TL_INFO_TLTYPE: return giveString(type, buffer, size, "Synthetic");
    case TL_INFO_NAME: return giveString(type, buffer, size, "SyntheticGenTL.cti");
    case TL_INFO_PATHNAME: return giveString(type, buffer, size, "SyntheticGenTL.cti");
    case TL_INFO_DISPLAYNAME: return giveString(type, buffer, size, "SyntheticGenTL");
    case TL_INFO_CHAR_ENCODING: return give(type, buffer, size, INFO_DATATYPE_INT32, std::int32_t{0});
    default: return GC_ERR_INVALID_PARAMETER;
  }
}

TEST_EXPORT GC_ERROR GC_CALLTYPE GCGetLastError(GC_ERROR* code, char* text, std::size_t* size) {
  std::lock_guard lock(g_mutex);
  if (code) *code = g_last_error;
  return giveString(nullptr, text, size, g_last_error_text);
}

TEST_EXPORT GC_ERROR GC_CALLTYPE GCInitLib(void) {
#ifdef ONEGEN_CONFLICT_VALUE
  if (onegen_conflict_value() != ONEGEN_CONFLICT_VALUE) return GC_ERR_ERROR;
  // Widen the inspection/load race for the concurrent discovery regression.
  std::this_thread::sleep_for(std::chrono::milliseconds(100));
#endif
  std::lock_guard lock(g_mutex);
  g_device_count = static_cast<int>(parseUnsigned(std::getenv("ONEGEN_SYNTHETIC_DEVICES"), 1));
  g_extra_remote_features = static_cast<std::uint32_t>(std::min<std::uint64_t>(
      parseUnsigned(std::getenv("ONEGEN_SYNTHETIC_EXTRA_FEATURES"), 0),
      maximum_synthetic_extra_features));
  g_stream_count = static_cast<std::uint32_t>(std::min<std::uint64_t>(
      parseUnsigned(std::getenv("ONEGEN_SYNTHETIC_STREAMS"), 1), maximum_synthetic_streams));
  if (!g_stream_count) g_stream_count = 1;
  const char* type = std::getenv("ONEGEN_SYNTHETIC_INTERFACE_TYPE");
  g_interface_type = type && *type ? type : "CXP";
  g_xml = makeXml();
  g_interface_xml = makeInterfaceXml();
  g_system_xml = makeSystemXml();
  g_system_heartbeat = 1;
  g_system_commands = 0;
  resetDevices();
  g_last_error = GC_ERR_SUCCESS;
  g_last_error_text.clear();
  {
    std::lock_guard testLock(g_test_mutex);
    resetTestStateLocked();
  }
  g_test_condition.notify_all();
  return GC_ERR_SUCCESS;
}

TEST_EXPORT GC_ERROR GC_CALLTYPE GCCloseLib(void) {
  std::lock_guard lock(g_mutex);
  for (auto* event : g_events) delete event;
  g_events.clear();
  g_devices.clear();
  g_xml.clear();
  g_interface_xml.clear();
  g_system_xml.clear();
  {
    std::lock_guard testLock(g_test_mutex);
    resetTestStateLocked();
  }
  g_test_condition.notify_all();
  return GC_ERR_SUCCESS;
}

TEST_EXPORT GC_ERROR GC_CALLTYPE GCReadPort(PORT_HANDLE port, std::uint64_t address,
                                             void* buffer, std::size_t* size) {
  std::lock_guard lock(g_mutex);
  if (!valid(port)) return GC_ERR_INVALID_HANDLE;
  auto& handle = *static_cast<HandleBase*>(port);
  if (cameraIoFails(handle)) return GC_ERR_IO;
  testReadBegin(handle, address);
  std::uint32_t version = 0x00020000;
  if (address == 0 && handle.tag == 4 && buffer && size && *size == sizeof(version)) {
    std::memcpy(buffer, &version, sizeof(version));
    return GC_ERR_SUCCESS;
  }
  if (address == 0) {
    const auto& xml = moduleXml(handle.module);
    if (xml.empty()) return GC_ERR_INVALID_HANDLE;
    if (!size) return GC_ERR_INVALID_PARAMETER;
    const auto copied = std::min(*size, xml.size());
    if (!buffer) {
      *size = xml.size();
      return GC_ERR_BUFFER_TOO_SMALL;
    }
    if (*size < xml.size()) {
      *size = xml.size();
      return GC_ERR_BUFFER_TOO_SMALL;
    }
    std::memcpy(buffer, xml.data(), copied);
    *size = copied;
    return GC_ERR_SUCCESS;
  }
  if (handle.module == "Interface") return readInterfaceRegister(address, buffer, size);
  if (handle.module == "System/TL") return readSystemRegister(address, buffer, size);
  return readRegister(handle.id, address, buffer, size);
}

TEST_EXPORT GC_ERROR GC_CALLTYPE GCWritePort(PORT_HANDLE port, std::uint64_t address,
                                              const void* buffer, std::size_t* size) {
  std::lock_guard lock(g_mutex);
  if (!valid(port)) return GC_ERR_INVALID_HANDLE;
  auto& handle = *static_cast<HandleBase*>(port);
  if (cameraIoFails(handle)) return GC_ERR_IO;
  if (handle.module == "Interface") {
    if (!buffer || !size || *size != 4) return GC_ERR_INVALID_PARAMETER;
    return GC_ERR_SUCCESS;
  }
  if (handle.module == "System/TL") return writeSystemRegister(address, buffer, size);
  return writeRegister(handle.id, address, buffer, size);
}

TEST_EXPORT GC_ERROR GC_CALLTYPE GCGetPortInfo(PORT_HANDLE port, PORT_INFO_CMD command,
                                                INFO_DATATYPE* type, void* buffer,
                                                std::size_t* size) {
  std::lock_guard lock(g_mutex);
  if (!valid(port)) return GC_ERR_INVALID_HANDLE;
  const auto& handle = *static_cast<HandleBase*>(port);
  switch (command) {
    case PORT_INFO_ID: return giveString(type, buffer, size,
        handle.module == "Interface" ? g_interface_id
        : handle.module == "System/TL" ? "SyntheticSystem" : handle.id);
    case PORT_INFO_VENDOR: return giveString(type, buffer, size, "OneGen");
    case PORT_INFO_MODEL: return giveString(type, buffer, size, "Synthetic");
    case PORT_INFO_TLTYPE: return giveString(type, buffer, size, "Synthetic");
    case PORT_INFO_MODULE: return giveString(type, buffer, size, handle.module);
    case PORT_INFO_PORTNAME: return giveString(type, buffer, size,
        handle.module == "System/TL" ? "System" : handle.module);
    case PORT_INFO_LITTLE_ENDIAN: return give(type, buffer, size, INFO_DATATYPE_BOOL8, bool8_t{1});
    case PORT_INFO_BIG_ENDIAN: return give(type, buffer, size, INFO_DATATYPE_BOOL8, bool8_t{0});
    case PORT_INFO_ACCESS_READ: return give(type, buffer, size, INFO_DATATYPE_BOOL8, bool8_t{1});
    case PORT_INFO_ACCESS_WRITE: return give(type, buffer, size, INFO_DATATYPE_BOOL8, bool8_t{1});
    case PORT_INFO_ACCESS_NA: return give(type, buffer, size, INFO_DATATYPE_BOOL8, bool8_t{0});
    case PORT_INFO_ACCESS_NI: return give(type, buffer, size, INFO_DATATYPE_BOOL8, bool8_t{0});
    case PORT_INFO_VERSION: return giveString(type, buffer, size, "1.0");
    default: return GC_ERR_INVALID_PARAMETER;
  }
}

TEST_EXPORT GC_ERROR GC_CALLTYPE GCGetNumPortURLs(PORT_HANDLE port, std::uint32_t* count) {
  std::lock_guard lock(g_mutex);
  if (!valid(port) || !count) return GC_ERR_INVALID_PARAMETER;
  const auto& handle = *static_cast<HandleBase*>(port);
  const char* absentInterface = std::getenv("ONEGEN_SYNTHETIC_NO_INTERFACE_XML");
  const char* absentSystem = std::getenv("ONEGEN_SYNTHETIC_NO_SYSTEM_XML");
  if ((handle.module == "Interface" && absentInterface && *absentInterface
          && std::string_view(absentInterface) != "0")
      || (handle.module == "System/TL" && absentSystem && *absentSystem
          && std::string_view(absentSystem) != "0")) {
    *count = 0;
    return GC_ERR_SUCCESS;
  }
  *count = 1;
  return GC_ERR_SUCCESS;
}

TEST_EXPORT GC_ERROR GC_CALLTYPE GCGetPortURLInfo(PORT_HANDLE port, std::uint32_t index,
                                                   URL_INFO_CMD command, INFO_DATATYPE* type,
                                                   void* buffer, std::size_t* size) {
  std::lock_guard lock(g_mutex);
  if (!valid(port)) return GC_ERR_INVALID_HANDLE;
  const auto& handle = *static_cast<HandleBase*>(port);
  const char* failInterface = std::getenv("ONEGEN_SYNTHETIC_FAIL_INTERFACE_XML");
  const char* failSystem = std::getenv("ONEGEN_SYNTHETIC_FAIL_SYSTEM_XML");
  if ((handle.module == "Interface" && failInterface && *failInterface
          && std::string_view(failInterface) != "0")
      || (handle.module == "System/TL" && failSystem && *failSystem
          && std::string_view(failSystem) != "0"))
    return GC_ERR_ERROR;
  if (index != 0) return GC_ERR_INVALID_INDEX;
  if (command != URL_INFO_URL) return GC_ERR_INVALID_PARAMETER;
  return giveString(type, buffer, size, portUrl(handle.module));
}

TEST_EXPORT GC_ERROR GC_CALLTYPE GCRegisterEvent(EVENTSRC_HANDLE source, EVENT_TYPE type,
                                                  EVENT_HANDLE* event) {
  std::lock_guard lock(g_mutex);
  if (!valid(source) || !event) return GC_ERR_INVALID_PARAMETER;
  for (auto* existing : g_events) {
    if (existing->source == source && existing->type == type) return GC_ERR_RESOURCE_IN_USE;
  }
  auto* created = new EventData;
  created->source = source;
  created->type = type;
  if (type == EVENT_NEW_BUFFER) created->device = static_cast<DsHandle*>(source)->id;
  g_events.push_back(created);
  if (type == EVENT_NEW_BUFFER) {
    auto& stream = deviceData(created->device).stream;
    if (stream.new_buffer_event) {
      g_events.pop_back();
      delete created;
      return GC_ERR_RESOURCE_IN_USE;
    }
    stream.new_buffer_event = created;
  }
  *event = created;
  return GC_ERR_SUCCESS;
}

TEST_EXPORT GC_ERROR GC_CALLTYPE GCUnregisterEvent(EVENTSRC_HANDLE source, EVENT_TYPE type) {
  std::lock_guard lock(g_mutex);
  if (!valid(source)) return GC_ERR_INVALID_HANDLE;
  for (auto it = g_events.begin(); it != g_events.end(); ++it) {
    if ((*it)->source != source || (*it)->type != type) continue;
    if ((*it)->type == EVENT_NEW_BUFFER
        && deviceData((*it)->device).stream.new_buffer_event == *it)
      deviceData((*it)->device).stream.new_buffer_event = nullptr;
    delete *it;
    g_events.erase(it);
    g_condition.notify_all();
    return GC_ERR_SUCCESS;
  }
  return GC_ERR_INVALID_ID;
}

TEST_EXPORT GC_ERROR GC_CALLTYPE EventGetData(EVENT_HANDLE event, void* buffer,
                                               std::size_t* size, std::uint64_t timeout) {
  std::unique_lock lock(g_mutex);
  return takeBuffer(lock, static_cast<EventData*>(event), buffer, size, timeout);
}

TEST_EXPORT GC_ERROR GC_CALLTYPE EventKill(EVENT_HANDLE event) {
  std::lock_guard lock(g_mutex);
  auto* value = static_cast<EventData*>(event);
  if (!value) return GC_ERR_INVALID_HANDLE;
  value->killed = true;
  g_condition.notify_all();
  return GC_ERR_SUCCESS;
}

TEST_EXPORT GC_ERROR GC_CALLTYPE EventGetInfo(EVENT_HANDLE event, EVENT_INFO_CMD command,
                                               INFO_DATATYPE* type, void* buffer,
                                               std::size_t* size) {
  std::lock_guard lock(g_mutex);
  auto* value = static_cast<EventData*>(event);
  if (!value) return GC_ERR_INVALID_HANDLE;
  switch (command) {
    case EVENT_EVENT_TYPE: return give(type, buffer, size, INFO_DATATYPE_INT32, std::int32_t{value->type});
    case EVENT_NUM_IN_QUEUE: return give(type, buffer, size, INFO_DATATYPE_SIZET, std::size_t{0});
    case EVENT_NUM_FIRED: return give(type, buffer, size, INFO_DATATYPE_UINT64, std::uint64_t{0});
    case EVENT_SIZE_MAX:
      return give(type, buffer, size, INFO_DATATYPE_SIZET,
                  value->type == EVENT_NEW_BUFFER ? sizeof(EVENT_NEW_BUFFER_DATA) : std::size_t{64});
    case EVENT_INFO_DATA_SIZE_MAX: return give(type, buffer, size, INFO_DATATYPE_SIZET, std::size_t{0});
    default: return GC_ERR_INVALID_PARAMETER;
  }
}

TEST_EXPORT GC_ERROR GC_CALLTYPE EventGetDataInfo(EVENT_HANDLE event, const void*,
                                                   std::size_t, EVENT_DATA_INFO_CMD,
                                                   INFO_DATATYPE*, void*, std::size_t*) {
  std::lock_guard lock(g_mutex);
  if (!event) return GC_ERR_INVALID_HANDLE;
  return GC_ERR_NOT_IMPLEMENTED;
}

TEST_EXPORT GC_ERROR GC_CALLTYPE EventFlush(EVENT_HANDLE event) {
  std::lock_guard lock(g_mutex);
  return event ? GC_ERR_SUCCESS : GC_ERR_INVALID_HANDLE;
}

TEST_EXPORT GC_ERROR GC_CALLTYPE TLOpen(TL_HANDLE* tl) {
  std::lock_guard lock(g_mutex);
  if (!tl) return GC_ERR_INVALID_PARAMETER;
  *tl = new TlHandle;
  resetDevices();
  return GC_ERR_SUCCESS;
}

TEST_EXPORT GC_ERROR GC_CALLTYPE TLClose(TL_HANDLE tl) {
  std::lock_guard lock(g_mutex);
  if (!tl) return GC_ERR_INVALID_HANDLE;
  delete static_cast<TlHandle*>(tl);
  return GC_ERR_SUCCESS;
}

TEST_EXPORT GC_ERROR GC_CALLTYPE TLGetInfo(TL_HANDLE tl, TL_INFO_CMD command,
                                            INFO_DATATYPE* type, void* buffer,
                                            std::size_t* size) {
  {
    std::lock_guard lock(g_mutex);
    if (!tl) return GC_ERR_INVALID_HANDLE;
  }
  return GCGetInfo(command, type, buffer, size);
}

TEST_EXPORT GC_ERROR GC_CALLTYPE TLUpdateInterfaceList(TL_HANDLE tl, bool8_t* changed,
                                                        std::uint64_t) {
  std::lock_guard lock(g_mutex);
  if (!tl || !changed) return GC_ERR_INVALID_PARAMETER;
  *changed = 0;
  return GC_ERR_SUCCESS;
}

TEST_EXPORT GC_ERROR GC_CALLTYPE TLGetNumInterfaces(TL_HANDLE tl, std::uint32_t* count) {
  std::lock_guard lock(g_mutex);
  if (!tl || !count) return GC_ERR_INVALID_PARAMETER;
  *count = interfaceHidden() ? 0 : 1;
  return GC_ERR_SUCCESS;
}

TEST_EXPORT GC_ERROR GC_CALLTYPE TLGetInterfaceID(TL_HANDLE tl, std::uint32_t index,
                                                   char* id, std::size_t* size) {
  std::lock_guard lock(g_mutex);
  if (!tl) return GC_ERR_INVALID_HANDLE;
  if (interfaceHidden() || index != 0) return GC_ERR_INVALID_INDEX;
  return giveString(nullptr, id, size, g_interface_id);
}

TEST_EXPORT GC_ERROR GC_CALLTYPE TLGetInterfaceInfo(TL_HANDLE tl, const char* id,
                                                     INTERFACE_INFO_CMD command,
                                                     INFO_DATATYPE* type, void* buffer,
                                                     std::size_t* size) {
  std::lock_guard lock(g_mutex);
  if (!tl) return GC_ERR_INVALID_HANDLE;
  if (!id || std::string_view(id) != g_interface_id || interfaceHidden())
    return GC_ERR_INVALID_ID;
  switch (command) {
    case INTERFACE_INFO_ID: return giveString(type, buffer, size, g_interface_id);
    case INTERFACE_INFO_DISPLAYNAME: return giveString(type, buffer, size, "Synthetic Board");
    case INTERFACE_INFO_TLTYPE: return giveString(type, buffer, size, g_interface_type);
    default: return GC_ERR_INVALID_PARAMETER;
  }
}

TEST_EXPORT GC_ERROR GC_CALLTYPE TLOpenInterface(TL_HANDLE tl, const char* id,
                                                  IF_HANDLE* iface) {
  std::lock_guard lock(g_mutex);
  if (!tl || !iface) return GC_ERR_INVALID_PARAMETER;
  if (!id || std::string_view(id) != g_interface_id || interfaceHidden())
    return GC_ERR_INVALID_ID;
  *iface = new IfHandle{g_interface_id};
  return GC_ERR_SUCCESS;
}

TEST_EXPORT GC_ERROR GC_CALLTYPE IFClose(IF_HANDLE iface) {
  std::lock_guard lock(g_mutex);
  if (!iface) return GC_ERR_INVALID_HANDLE;
  delete static_cast<IfHandle*>(iface);
  return GC_ERR_SUCCESS;
}

TEST_EXPORT GC_ERROR GC_CALLTYPE IFGetInfo(IF_HANDLE iface, INTERFACE_INFO_CMD command,
                                            INFO_DATATYPE* type, void* buffer,
                                            std::size_t* size) {
  std::lock_guard lock(g_mutex);
  if (!iface) return GC_ERR_INVALID_HANDLE;
  switch (command) {
    case INTERFACE_INFO_ID: return giveString(type, buffer, size, g_interface_id);
    case INTERFACE_INFO_DISPLAYNAME: return giveString(type, buffer, size, "Synthetic Board");
    case INTERFACE_INFO_TLTYPE: return giveString(type, buffer, size, g_interface_type);
    default: return GC_ERR_INVALID_PARAMETER;
  }
}

TEST_EXPORT GC_ERROR GC_CALLTYPE IFUpdateDeviceList(IF_HANDLE iface, bool8_t* changed,
                                                     std::uint64_t) {
  std::lock_guard lock(g_mutex);
  if (!iface || !changed) return GC_ERR_INVALID_PARAMETER;
  *changed = 0;
  return GC_ERR_SUCCESS;
}

TEST_EXPORT GC_ERROR GC_CALLTYPE IFGetNumDevices(IF_HANDLE iface, std::uint32_t* count) {
  std::lock_guard lock(g_mutex);
  if (!iface || !count) return GC_ERR_INVALID_PARAMETER;
  std::uint32_t present = 0;
  for (int index = 0; index < g_device_count; ++index)
    if (deviceAvailable(static_cast<std::uint32_t>(index))) ++present;
  *count = interfaceHidden() ? 0 : present;
  return GC_ERR_SUCCESS;
}

TEST_EXPORT GC_ERROR GC_CALLTYPE IFGetDeviceID(IF_HANDLE iface, std::uint32_t index,
                                                char* id, std::size_t* size) {
  std::lock_guard lock(g_mutex);
  if (!iface) return GC_ERR_INVALID_HANDLE;
  if (interfaceHidden()) return GC_ERR_INVALID_INDEX;
  const auto device = visibleDeviceAt(index);
  if (!device) return GC_ERR_INVALID_INDEX;
  return giveString(nullptr, id, size, deviceId(*device));
}

TEST_EXPORT GC_ERROR GC_CALLTYPE IFGetDeviceInfo(IF_HANDLE iface, const char* id,
                                                  DEVICE_INFO_CMD command,
                                                  INFO_DATATYPE* type, void* buffer,
                                                  std::size_t* size) {
  std::lock_guard lock(g_mutex);
  if (!iface) return GC_ERR_INVALID_HANDLE;
  if (!id) return GC_ERR_INVALID_ID;
  const auto deviceIdValue = std::string_view(id);
  const auto index = deviceIndex(std::string(deviceIdValue));
  if (!deviceAvailable(index) || deviceId(index) != deviceIdValue) return GC_ERR_INVALID_ID;
  switch (command) {
    case DEVICE_INFO_ID: return giveString(type, buffer, size, deviceId(index));
    case DEVICE_INFO_VENDOR: return giveString(type, buffer, size, "OneGen");
    case DEVICE_INFO_MODEL: return giveString(type, buffer, size, "Synthetic Camera");
    case DEVICE_INFO_TLTYPE: return giveString(type, buffer, size, g_interface_type);
    case DEVICE_INFO_DISPLAYNAME: return giveString(type, buffer, size,
        "Synthetic Camera (" + deviceId(index) + ")");
    case DEVICE_INFO_USER_DEFINED_NAME: return giveString(type, buffer, size, "");
    case DEVICE_INFO_SERIAL_NUMBER: {
      const char* noSerial = std::getenv("ONEGEN_SYNTHETIC_NO_SERIAL");
      if (noSerial && *noSerial && std::string_view(noSerial) != "0")
        return giveString(type, buffer, size, "");
      return giveString(type, buffer, size,
          "SYNTH-000" + std::to_string(index + 1));
    }
    case DEVICE_INFO_VERSION: return giveString(type, buffer, size, "1.0.0");
    case DEVICE_INFO_ACCESS_STATUS: {
      const bool open = deviceData(deviceId(index)).open;
      const std::int32_t status = g_test_stop_failure == StopFailure::Lost
          ? DEVICE_ACCESS_STATUS_NOACCESS
          : open ? DEVICE_ACCESS_STATUS_OPEN_READWRITE : DEVICE_ACCESS_STATUS_READWRITE;
      return give(type, buffer, size, INFO_DATATYPE_INT32, status);
    }
    case DEVICE_INFO_TIMESTAMP_FREQUENCY: return give(type, buffer, size, INFO_DATATYPE_UINT64, std::uint64_t{1000000000});
    default: return GC_ERR_INVALID_PARAMETER;
  }
}

TEST_EXPORT GC_ERROR GC_CALLTYPE IFOpenDevice(IF_HANDLE iface, const char* id,
                                               DEVICE_ACCESS_FLAGS,
                                               DEV_HANDLE* device) {
  std::lock_guard lock(g_mutex);
  if (!iface || !device) return GC_ERR_INVALID_PARAMETER;
  if (!id) return GC_ERR_INVALID_ID;
  const auto index = deviceIndex(id);
  if (!deviceAvailable(index) || deviceId(index) != id) return GC_ERR_INVALID_ID;
  auto& state = deviceData(deviceId(index));
  if (state.open) return GC_ERR_RESOURCE_IN_USE;
  state.open = true;
  *device = new DevHandle{deviceId(index)};
  return GC_ERR_SUCCESS;
}

TEST_EXPORT GC_ERROR GC_CALLTYPE IFGetPort(IF_HANDLE iface, PORT_HANDLE* port) {
  std::lock_guard lock(g_mutex);
  if (!iface || !port) return GC_ERR_INVALID_PARAMETER;
  const char* disabled = std::getenv("ONEGEN_SYNTHETIC_NO_IF_GET_PORT");
  if (disabled && *disabled && std::string_view(disabled) != "0") return GC_ERR_NOT_IMPLEMENTED;
  *port = new PortHandle{static_cast<IfHandle*>(iface)->id, "Interface"};
  return GC_ERR_SUCCESS;
}

TEST_EXPORT GC_ERROR GC_CALLTYPE DevGetPort(DEV_HANDLE device, PORT_HANDLE* port) {
  std::lock_guard lock(g_mutex);
  if (!device || !port) return GC_ERR_INVALID_PARAMETER;
  *port = new PortHandle{static_cast<DevHandle*>(device)->id, "Device"};
  return GC_ERR_SUCCESS;
}

TEST_EXPORT GC_ERROR GC_CALLTYPE DevGetNumDataStreams(DEV_HANDLE device, std::uint32_t* count) {
  std::lock_guard lock(g_mutex);
  if (!device || !count) return GC_ERR_INVALID_PARAMETER;
  *count = g_stream_count;
  return GC_ERR_SUCCESS;
}

TEST_EXPORT GC_ERROR GC_CALLTYPE DevGetDataStreamID(DEV_HANDLE device, std::uint32_t index,
                                                     char* id, std::size_t* size) {
  std::lock_guard lock(g_mutex);
  if (!device) return GC_ERR_INVALID_HANDLE;
  if (index >= g_stream_count) return GC_ERR_INVALID_INDEX;
  return giveString(nullptr, id, size, "stream" + std::to_string(index));
}

TEST_EXPORT GC_ERROR GC_CALLTYPE DevOpenDataStream(DEV_HANDLE device, const char* id,
                                                    DS_HANDLE* stream) {
  std::lock_guard lock(g_mutex);
  if (!device || !stream) return GC_ERR_INVALID_PARAMETER;
  if (!id) return GC_ERR_INVALID_ID;
  const std::string_view requested(id);
  if (!requested.starts_with("stream")) return GC_ERR_INVALID_ID;
  const auto requestedIndex = requested.substr(6);
  const auto index = parseUnsigned(std::string(requestedIndex).c_str(),
      std::numeric_limits<std::uint64_t>::max());
  if (index >= g_stream_count || std::to_string(index) != requestedIndex)
    return GC_ERR_INVALID_ID;
  // One refusal, as after a short disturbance of the link.
  static bool refused = false;
  const char* const refusedOnce = std::getenv("ONEGEN_SYNTHETIC_REFUSE_STREAM_ONCE");
  if (refusedOnce && !refused && requested == refusedOnce) {
    refused = true;
    return GC_ERR_IO;
  }
  const auto deviceIdValue = static_cast<DevHandle*>(device)->id;
  deviceData(deviceIdValue).stream = StreamData{};
  deviceData(deviceIdValue).stream.id = std::string(requested);
  *stream = new DsHandle{deviceIdValue};
  return GC_ERR_SUCCESS;
}

TEST_EXPORT GC_ERROR GC_CALLTYPE DevGetInfo(DEV_HANDLE device, DEVICE_INFO_CMD,
                                             INFO_DATATYPE*, void*, std::size_t*) {
  std::lock_guard lock(g_mutex);
  return device ? GC_ERR_NOT_IMPLEMENTED : GC_ERR_INVALID_HANDLE;
}

TEST_EXPORT GC_ERROR GC_CALLTYPE DevClose(DEV_HANDLE device) {
  std::lock_guard lock(g_mutex);
  if (!device) return GC_ERR_INVALID_HANDLE;
  const auto deviceIdValue = static_cast<DevHandle*>(device)->id;
  delete static_cast<DevHandle*>(device);
  auto& state = deviceData(deviceIdValue);
  state.open = false;
  state.stream = StreamData{};
  return GC_ERR_SUCCESS;
}

TEST_EXPORT GC_ERROR GC_CALLTYPE DSAnnounceBuffer(DS_HANDLE stream, void* base, std::size_t size,
                                                  void* user, BUFFER_HANDLE* buffer) {
  std::lock_guard lock(g_mutex);
  if (!stream || !base || !size || !buffer) return GC_ERR_INVALID_PARAMETER;
  if (const char* refuse = std::getenv("ONEGEN_SYNTHETIC_REFUSE_ANNOUNCE");
      refuse && std::string_view(refuse) == "1") {
    return GC_ERR_NOT_IMPLEMENTED;
  }
  auto& state = deviceData(static_cast<DsHandle*>(stream)->id);
  if (!state.open) return GC_ERR_INVALID_HANDLE;
  auto value = std::make_unique<BufferData>();
  value->external_base = static_cast<std::uint8_t*>(base);
  value->external_capacity = size;
  value->capacity = size;
  value->user = user;
  auto* handle = value.get();
  state.stream.buffers.push_back(std::move(value));
  ++state.stream.announced;
  *buffer = handle;
  return GC_ERR_SUCCESS;
}

TEST_EXPORT GC_ERROR GC_CALLTYPE DSAllocAndAnnounceBuffer(DS_HANDLE stream, std::size_t size,
                                                           void* user, BUFFER_HANDLE* buffer) {
  std::lock_guard lock(g_mutex);
  if (!stream || !buffer) return GC_ERR_INVALID_PARAMETER;
  auto& state = deviceData(static_cast<DsHandle*>(stream)->id);
  if (!state.open) return GC_ERR_INVALID_HANDLE;
  auto value = std::make_unique<BufferData>();
  value->storage.assign(size, 0);
  value->capacity = size;
  value->user = user;
  auto* handle = value.get();
  state.stream.buffers.push_back(std::move(value));
  ++state.stream.announced;
  *buffer = handle;
  return GC_ERR_SUCCESS;
}

TEST_EXPORT GC_ERROR GC_CALLTYPE DSQueueBuffer(DS_HANDLE stream, BUFFER_HANDLE buffer) {
  std::lock_guard lock(g_mutex);
  if (!stream || !buffer) return GC_ERR_INVALID_PARAMETER;
  auto* value = static_cast<BufferData*>(buffer);
  if (value->revoked) return GC_ERR_INVALID_BUFFER;
  if (value->queued) return GC_ERR_SUCCESS;
  value->queued = true;
  value->ready = false;
  value->size_filled = 0;
  value->data_size = 0;
  deviceData(static_cast<DsHandle*>(stream)->id).stream.input.push_back(value);
  g_condition.notify_all();
  return GC_ERR_SUCCESS;
}

TEST_EXPORT GC_ERROR GC_CALLTYPE DSFlushQueue(DS_HANDLE stream, ACQ_QUEUE_TYPE operation) {
  std::lock_guard lock(g_mutex);
  if (!stream) return GC_ERR_INVALID_HANDLE;
  auto& state = deviceData(static_cast<DsHandle*>(stream)->id).stream;
  if (operation == ACQ_QUEUE_ALL_TO_INPUT || operation == ACQ_QUEUE_UNQUEUED_TO_INPUT) {
    for (auto& buffer : state.buffers) {
      if (buffer->revoked) continue;
      buffer->ready = false;
      buffer->queued = true;
      if (std::find(state.input.begin(), state.input.end(), buffer.get()) == state.input.end())
        state.input.push_back(buffer.get());
    }
  } else if (operation == ACQ_QUEUE_ALL_DISCARD || operation == ACQ_QUEUE_OUTPUT_DISCARD) {
    state.input.clear();
    for (auto& buffer : state.buffers) {
      buffer->queued = false;
      buffer->ready = false;
    }
  } else if (operation == ACQ_QUEUE_INPUT_TO_OUTPUT) {
    for (auto& buffer : state.buffers) {
      buffer->queued = false;
      buffer->ready = true;
    }
    state.input.clear();
  } else {
    return GC_ERR_INVALID_PARAMETER;
  }
  g_condition.notify_all();
  return GC_ERR_SUCCESS;
}

TEST_EXPORT GC_ERROR GC_CALLTYPE DSStartAcquisition(DS_HANDLE stream, ACQ_START_FLAGS,
                                                     std::uint64_t count) {
  std::lock_guard lock(g_mutex);
  if (!stream) return GC_ERR_INVALID_HANDLE;
  const auto device = static_cast<DsHandle*>(stream)->id;
  if (startFailure(device)) return GC_ERR_ERROR;
  const auto delay = parseUnsigned(std::getenv("ONEGEN_SYNTHETIC_ACQUISITION_DELAY_MS"), 0);
  if (delay) std::this_thread::sleep_for(std::chrono::milliseconds(delay));
  auto& state = deviceData(device).stream;
  if (state.stuck) return GC_ERR_RESOURCE_IN_USE;
  state.grabbing = true;
  state.finite = count != GENTL_INFINITE;
  state.remaining = state.finite ? count : 0;
  state.frame_counter = 0;
  state.trigger_pending = 0;
  state.delivered = 0;
  state.underrun = 0;
  state.started = 0;
  g_condition.notify_all();
  return GC_ERR_SUCCESS;
}

TEST_EXPORT GC_ERROR GC_CALLTYPE DSStopAcquisition(DS_HANDLE stream, ACQ_STOP_FLAGS) {
  std::lock_guard lock(g_mutex);
  if (!stream) return GC_ERR_INVALID_HANDLE;
  auto& state = deviceData(static_cast<DsHandle*>(stream)->id).stream;
  if (g_test_stop_failure == StopFailure::Stream) {
    state.stuck = true;
    setLastError(GC_ERR_ERROR, "The stream did not stop.");
    return GC_ERR_ERROR;
  }
  state.grabbing = false;
  state.finite = false;
  state.remaining = 0;
  state.trigger_pending = 0;
  g_condition.notify_all();
  if (g_test_stop_failure == StopFailure::AlreadyEnded) return GC_ERR_RESOURCE_IN_USE;
  if (cameraIoFails() || g_test_unplugged.count(static_cast<DsHandle*>(stream)->id)) return GC_ERR_IO;
  return GC_ERR_SUCCESS;
}

TEST_EXPORT GC_ERROR GC_CALLTYPE DSGetInfo(DS_HANDLE stream, STREAM_INFO_CMD command,
                                            INFO_DATATYPE* type, void* buffer,
                                            std::size_t* size) {
  std::lock_guard lock(g_mutex);
  if (!stream) return GC_ERR_INVALID_HANDLE;
  const auto& state = deviceData(static_cast<DsHandle*>(stream)->id).stream;
  switch (command) {
    case STREAM_INFO_ID: return giveString(type, buffer, size, state.id);
    case STREAM_INFO_NUM_DELIVERED: return give(type, buffer, size, INFO_DATATYPE_UINT64, state.delivered);
    case STREAM_INFO_NUM_UNDERRUN: return give(type, buffer, size, INFO_DATATYPE_UINT64, state.underrun);
    case STREAM_INFO_NUM_ANNOUNCED: return give(type, buffer, size, INFO_DATATYPE_SIZET, state.announced);
    case STREAM_INFO_NUM_QUEUED: return give(type, buffer, size, INFO_DATATYPE_SIZET, state.input.size());
    case STREAM_INFO_NUM_AWAIT_DELIVERY:
      return give(type, buffer, size, INFO_DATATYPE_SIZET, std::size_t{0});
    case STREAM_INFO_NUM_STARTED: return give(type, buffer, size, INFO_DATATYPE_UINT64, state.started);
    case STREAM_INFO_PAYLOAD_SIZE: return give(type, buffer, size, INFO_DATATYPE_SIZET, std::size_t{512});
    case STREAM_INFO_IS_GRABBING:
      return give(type, buffer, size, INFO_DATATYPE_BOOL8, b8(state.grabbing));
    case STREAM_INFO_DEFINES_PAYLOADSIZE: return give(type, buffer, size, INFO_DATATYPE_BOOL8, bool8_t{1});
    case STREAM_INFO_TLTYPE: return giveString(type, buffer, size, "Synthetic");
    case STREAM_INFO_NUM_CHUNKS_MAX: return give(type, buffer, size, INFO_DATATYPE_SIZET, std::size_t{0});
    case STREAM_INFO_BUF_ANNOUNCE_MIN: return give(type, buffer, size, INFO_DATATYPE_SIZET, std::size_t{1});
    case STREAM_INFO_BUF_ALIGNMENT: return give(type, buffer, size, INFO_DATATYPE_SIZET, std::size_t{1});
    default: return GC_ERR_INVALID_PARAMETER;
  }
}

TEST_EXPORT GC_ERROR GC_CALLTYPE DSGetBufferID(DS_HANDLE stream, std::uint32_t index,
                                                BUFFER_HANDLE* buffer) {
  std::lock_guard lock(g_mutex);
  if (!stream || !buffer) return GC_ERR_INVALID_PARAMETER;
  std::uint32_t position = 0;
  auto& state = deviceData(static_cast<DsHandle*>(stream)->id).stream;
  for (auto& candidate : state.buffers) {
    if (candidate->revoked) continue;
    if (position++ == index) {
      *buffer = candidate.get();
      return GC_ERR_SUCCESS;
    }
  }
  return GC_ERR_INVALID_INDEX;
}

TEST_EXPORT GC_ERROR GC_CALLTYPE DSClose(DS_HANDLE stream) {
  std::lock_guard lock(g_mutex);
  if (!stream) return GC_ERR_INVALID_HANDLE;
  auto& state = deviceData(static_cast<DsHandle*>(stream)->id);
  delete static_cast<DsHandle*>(stream);
  state.stream = StreamData{};
  g_condition.notify_all();
  return GC_ERR_SUCCESS;
}

TEST_EXPORT GC_ERROR GC_CALLTYPE DSRevokeBuffer(DS_HANDLE stream, BUFFER_HANDLE buffer,
                                                 void** base, void** user) {
  std::lock_guard lock(g_mutex);
  if (!stream || !buffer) return GC_ERR_INVALID_PARAMETER;
  if (const char* refuse = std::getenv("ONEGEN_SYNTHETIC_REFUSE_REVOKE"); refuse && *refuse == '1')
    return GC_ERR_BUSY;
  auto& state = deviceData(static_cast<DsHandle*>(stream)->id).stream;
  auto* value = static_cast<BufferData*>(buffer);
  if (base) *base = value->data_ptr();
  if (user) *user = value->user;
  value->revoked = true;
  value->queued = false;
  value->ready = false;
  state.input.erase(std::remove(state.input.begin(), state.input.end(), value), state.input.end());
  state.buffers.erase(
      std::remove_if(state.buffers.begin(), state.buffers.end(),
                     [value](const auto& item) { return item.get() == value; }),
      state.buffers.end());
  g_condition.notify_all();
  return GC_ERR_SUCCESS;
}

TEST_EXPORT GC_ERROR GC_CALLTYPE DSGetBufferInfo(DS_HANDLE stream, BUFFER_HANDLE buffer,
                                                  BUFFER_INFO_CMD command,
                                                  INFO_DATATYPE* type, void* out,
                                                  std::size_t* size) {
  std::lock_guard lock(g_mutex);
  if (!stream || !buffer) return GC_ERR_INVALID_PARAMETER;
  auto& value = *static_cast<BufferData*>(buffer);
  switch (command) {
    case BUFFER_INFO_BASE: return give(type, out, size, INFO_DATATYPE_PTR, static_cast<void*>(value.data_ptr()));
    case BUFFER_INFO_SIZE: return give(type, out, size, INFO_DATATYPE_SIZET, value.capacity);
    case BUFFER_INFO_USER_PTR: return give(type, out, size, INFO_DATATYPE_PTR, value.user);
    case BUFFER_INFO_TIMESTAMP:
      return value.timestamp_available
          ? give(type, out, size, INFO_DATATYPE_UINT64, value.timestamp)
          : GC_ERR_NOT_IMPLEMENTED;
    case BUFFER_INFO_NEW_DATA: return give(type, out, size, INFO_DATATYPE_BOOL8, b8(value.ready));
    case BUFFER_INFO_IS_QUEUED: return give(type, out, size, INFO_DATATYPE_BOOL8, b8(value.queued));
    case BUFFER_INFO_IS_ACQUIRING: return give(type, out, size, INFO_DATATYPE_BOOL8, b8(value.acquiring));
    case BUFFER_INFO_IS_INCOMPLETE: return give(type, out, size, INFO_DATATYPE_BOOL8, b8(value.incomplete));
    case BUFFER_INFO_TLTYPE: return giveString(type, out, size, "Synthetic");
    case BUFFER_INFO_SIZE_FILLED: return give(type, out, size, INFO_DATATYPE_SIZET, value.size_filled);
    case BUFFER_INFO_WIDTH: return give(type, out, size, INFO_DATATYPE_SIZET, static_cast<std::size_t>(value.width));
    case BUFFER_INFO_HEIGHT: return give(type, out, size, INFO_DATATYPE_SIZET, static_cast<std::size_t>(value.height));
    case BUFFER_INFO_XOFFSET: return give(type, out, size, INFO_DATATYPE_SIZET, std::size_t{0});
    case BUFFER_INFO_YOFFSET: return give(type, out, size, INFO_DATATYPE_SIZET, std::size_t{0});
    case BUFFER_INFO_XPADDING: return give(type, out, size, INFO_DATATYPE_SIZET, value.x_padding);
    case BUFFER_INFO_YPADDING: return give(type, out, size, INFO_DATATYPE_SIZET, value.y_padding);
    case BUFFER_INFO_FRAMEID:
      return value.frame_id_available
          ? give(type, out, size, INFO_DATATYPE_UINT64, value.frame_id)
          : GC_ERR_NOT_IMPLEMENTED;
    case BUFFER_INFO_IMAGEPRESENT:
      return value.image_present_available
          ? give(type, out, size, INFO_DATATYPE_BOOL8, b8(value.image_present))
          : GC_ERR_NOT_IMPLEMENTED;
    case BUFFER_INFO_IMAGEOFFSET: return give(type, out, size, INFO_DATATYPE_SIZET, value.image_offset);
    case BUFFER_INFO_PAYLOADTYPE: return give(type, out, size, INFO_DATATYPE_SIZET, static_cast<std::size_t>(value.payload_type));
    case BUFFER_INFO_PIXELFORMAT: return give(type, out, size, INFO_DATATYPE_UINT64, value.pixel_format);
    case BUFFER_INFO_PIXELFORMAT_NAMESPACE: return give(type, out, size, INFO_DATATYPE_UINT64, value.format_namespace);
    case BUFFER_INFO_DELIVERED_IMAGEHEIGHT: return give(type, out, size, INFO_DATATYPE_SIZET, value.delivered_height);
    case BUFFER_INFO_PIXEL_ENDIANNESS: return give(type, out, size, INFO_DATATYPE_INT32, value.pixel_endianness);
    case BUFFER_INFO_DATA_SIZE: return give(type, out, size, INFO_DATATYPE_SIZET, value.data_size);
    case BUFFER_INFO_TIMESTAMP_NS:
      return value.timestamp_ns_available
          ? give(type, out, size, INFO_DATATYPE_UINT64, value.timestamp_ns)
          : GC_ERR_NOT_IMPLEMENTED;
    case BUFFER_INFO_DATA_LARGER_THAN_BUFFER:
      return give(type, out, size, INFO_DATATYPE_BOOL8, b8(value.data_larger_than_buffer));
    case BUFFER_INFO_CONTAINS_CHUNKDATA:
      return give(type, out, size, INFO_DATATYPE_BOOL8, b8(value.contains_chunk));
    default: return GC_ERR_INVALID_PARAMETER;
  }
}

TEST_EXPORT GC_ERROR GC_CALLTYPE DSGetBufferChunkData(DS_HANDLE stream, BUFFER_HANDLE buffer,
                                                       SINGLE_CHUNK_DATA* chunks,
                                                       std::size_t* count) {
  std::lock_guard lock(g_mutex);
  if (!stream || !buffer || !count) return GC_ERR_INVALID_PARAMETER;
  const auto& value = *static_cast<BufferData*>(buffer);
  if (!chunks) {
    *count = value.chunks.size();
    return value.chunks.empty() ? GC_ERR_SUCCESS : GC_ERR_BUFFER_TOO_SMALL;
  }
  const auto copied = std::min(*count, value.chunks.size());
  for (std::size_t index = 0; index < copied; ++index) {
    chunks[index].ChunkID = value.chunks[index].id;
    chunks[index].ChunkOffset = static_cast<ptrdiff_t>(value.chunks[index].offset);
    chunks[index].ChunkLength = value.chunks[index].length;
  }
  *count = copied;
  return copied == value.chunks.size() ? GC_ERR_SUCCESS : GC_ERR_BUFFER_TOO_SMALL;
}

TEST_EXPORT GC_ERROR GC_CALLTYPE DSGetNumBufferParts(DS_HANDLE stream, BUFFER_HANDLE buffer,
                                                      std::uint32_t* count) {
  std::lock_guard lock(g_mutex);
  if (!stream || !buffer || !count) return GC_ERR_INVALID_PARAMETER;
  *count = static_cast<std::uint32_t>(static_cast<BufferData*>(buffer)->parts.size());
  return GC_ERR_SUCCESS;
}

TEST_EXPORT GC_ERROR GC_CALLTYPE DSGetBufferPartInfo(DS_HANDLE stream, BUFFER_HANDLE buffer,
                                                      std::uint32_t index,
                                                      BUFFER_PART_INFO_CMD command,
                                                      INFO_DATATYPE* type, void* out,
                                                      std::size_t* size) {
  std::lock_guard lock(g_mutex);
  if (!stream || !buffer) return GC_ERR_INVALID_PARAMETER;
  auto& value = *static_cast<BufferData*>(buffer);
  if (index >= value.parts.size()) return GC_ERR_INVALID_ID;
  const auto& part = value.parts[index];
  switch (command) {
    case BUFFER_PART_INFO_BASE:
      return give(type, out, size, INFO_DATATYPE_PTR,
                  static_cast<void*>(value.data_ptr() + part.offset));
    case BUFFER_PART_INFO_DATA_SIZE: return give(type, out, size, INFO_DATATYPE_SIZET, part.size);
    case BUFFER_PART_INFO_DATA_TYPE: return give(type, out, size, INFO_DATATYPE_SIZET, part.data_type);
    case BUFFER_PART_INFO_DATA_FORMAT: return give(type, out, size, INFO_DATATYPE_UINT64, part.data_format);
    case BUFFER_PART_INFO_DATA_FORMAT_NAMESPACE:
      return give(type, out, size, INFO_DATATYPE_UINT64, part.format_namespace);
    case BUFFER_PART_INFO_WIDTH: return give(type, out, size, INFO_DATATYPE_SIZET, std::size_t{part.width});
    case BUFFER_PART_INFO_HEIGHT: return give(type, out, size, INFO_DATATYPE_SIZET, std::size_t{part.height});
    case BUFFER_PART_INFO_XOFFSET: return give(type, out, size, INFO_DATATYPE_SIZET, std::size_t{0});
    case BUFFER_PART_INFO_YOFFSET: return give(type, out, size, INFO_DATATYPE_SIZET, std::size_t{0});
    case BUFFER_PART_INFO_XPADDING: return give(type, out, size, INFO_DATATYPE_SIZET, std::size_t{0});
    case BUFFER_PART_INFO_SOURCE_ID: return give(type, out, size, INFO_DATATYPE_UINT64, part.source_id);
    case BUFFER_PART_INFO_DELIVERED_IMAGEHEIGHT: return give(type, out, size, INFO_DATATYPE_SIZET, std::size_t{part.height});
    case BUFFER_PART_INFO_REGION_ID: return give(type, out, size, INFO_DATATYPE_UINT64, part.region_id);
    case BUFFER_PART_INFO_DATA_PURPOSE_ID: return give(type, out, size, INFO_DATATYPE_UINT64, part.purpose_id);
    default: return GC_ERR_INVALID_PARAMETER;
  }
}

TEST_EXPORT void onegen_synthetic_test_set_capture_facts(std::uint32_t device,
                                                           int frame_id_available,
                                                           std::uint64_t frame_id,
                                                           int timestamp_available,
                                                           std::uint64_t timestamp,
                                                           int timestamp_ns_available,
                                                           std::uint64_t timestamp_ns) {
  std::lock_guard lock(g_mutex);
  g_test_capture_facts[device] = TestCaptureFacts{
      frame_id_available != 0, frame_id, timestamp_available != 0, timestamp,
      timestamp_ns_available != 0, timestamp_ns};
}

TEST_EXPORT void onegen_synthetic_test_clear_capture_facts(void) {
  std::lock_guard lock(g_mutex);
  g_test_capture_facts.clear();
}

/** Lets every following stop end as one value of StopFailure says. */
TEST_EXPORT void onegen_synthetic_test_set_stop_failure(const std::uint32_t failure) {
  std::lock_guard lock(g_mutex);
  g_test_stop_failure = static_cast<StopFailure>(failure);
}

TEST_EXPORT int onegen_synthetic_test_is_grabbing(const std::uint32_t device) {
  std::lock_guard lock(g_mutex);
  return deviceData(deviceId(device)).stream.grabbing ? 1 : 0;
}

/** Withholds every frame, like a camera that waits for a trigger. */
TEST_EXPORT void onegen_synthetic_test_set_no_frames(const int no_frames) {
  std::lock_guard lock(g_mutex);
  g_test_no_frames = no_frames != 0;
  g_condition.notify_all();
}

/** Takes the power or the cable from one camera, or gives it back. */
TEST_EXPORT void onegen_synthetic_test_set_unplugged(const std::uint32_t device, const int unplugged) {
  std::lock_guard lock(g_mutex);
  if (unplugged) g_test_unplugged.insert(deviceId(device));
  else g_test_unplugged.erase(deviceId(device));
  g_condition.notify_all();
}

TEST_EXPORT void onegen_synthetic_test_reset(void) {
  std::lock_guard lock(g_test_mutex);
  resetTestStateLocked();
  g_test_block_release = true;
  g_test_condition.notify_all();
}

TEST_EXPORT void onegen_synthetic_test_block(std::uint32_t port_tag, std::uint64_t address) {
  std::lock_guard lock(g_test_mutex);
  g_test_block_tag = port_tag;
  g_test_block_address = address;
  g_test_block_armed = true;
  g_test_block_entered = false;
  g_test_block_release = false;
}

TEST_EXPORT int onegen_synthetic_test_wait_blocked(std::uint32_t timeout_ms) {
  std::unique_lock lock(g_test_mutex);
  return g_test_condition.wait_for(lock, std::chrono::milliseconds(timeout_ms),
      [] { return g_test_block_entered; }) ? 1 : 0;
}

TEST_EXPORT void onegen_synthetic_test_release(void) {
  {
    std::lock_guard lock(g_test_mutex);
    g_test_block_release = true;
  }
  g_test_condition.notify_all();
}

TEST_EXPORT std::uint64_t onegen_synthetic_test_read_count(std::uint32_t port_tag,
                                                           std::uint64_t address) {
  std::lock_guard lock(g_test_mutex);
  const auto found = g_test_read_counts.find({port_tag, address});
  return found == g_test_read_counts.end() ? 0 : found->second;
}

TEST_EXPORT std::uint64_t onegen_synthetic_test_total_reads(std::uint32_t port_tag) {
  std::lock_guard lock(g_test_mutex);
  const auto found = g_test_tag_totals.find(port_tag);
  return found == g_test_tag_totals.end() ? 0 : found->second;
}

}  // extern "C"
