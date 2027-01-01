#include "OneGenGraphicsFrameAdapter.h"
#include "GraphicsJpegSourceFixture.h"
#include "Internal/CoordinateFormat.h"
#include "Internal/NodeMap.h"
#include "Internal/Scan3dGeometry.h"
#include "Internal/PixelLayout.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <cstdlib>
#include <limits>
#include <memory>
#include <new>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <cassert>

namespace {
/** Largest block requested from operator new since it was set to zero; shows whether an image was copied. */
std::size_t g_largestAllocation = 0;
/** Bytes of all blocks that frame samples were given. */
std::size_t g_sampleMemory = 0;
} // namespace

void* operator new(const std::size_t bytes)
{
  g_largestAllocation = (std::max)(g_largestAllocation, bytes);
  if (void* const memory = std::malloc(bytes ? bytes : 1U)) return memory;
  throw std::bad_alloc();
}
void operator delete(void* const memory) noexcept { std::free(memory); }
void operator delete(void* const memory, std::size_t) noexcept { std::free(memory); }
void* operator new(const std::size_t bytes, const std::align_val_t alignment)
{
  g_sampleMemory += bytes;
  // The block that malloc() gave lies directly before the aligned one.
  const auto align = (std::max)(static_cast<std::size_t>(alignment), sizeof(void*));
  auto* const block = std::malloc(bytes + align + sizeof(void*));
  if (block == nullptr) throw std::bad_alloc();
  const auto address = (reinterpret_cast<std::uintptr_t>(block) + sizeof(void*) + align - 1U) / align * align;
  reinterpret_cast<void**>(address)[-1] = block;
  return reinterpret_cast<void*>(address);
}
void operator delete(void* const memory, std::align_val_t) noexcept
{
  if (memory != nullptr) std::free(static_cast<void**>(memory)[-1]);
}
void operator delete(void* const memory, std::size_t, const std::align_val_t alignment) noexcept
{
  operator delete(memory, alignment);
}

namespace {

using graphics_frame_detail::GraphicsAllocationSlice;
using graphics_frame_detail::GraphicsFrameAllocator;
using graphics_frame_detail::GraphicsFrameContext;

template <typename T>
bool samplesEqual(const GraphicsSpan<T>& actual, const std::vector<T>& expected)
{
  return actual.size() == expected.size() && std::equal(actual.begin(), actual.end(), expected.begin());
}

bool bytesEqual(const GraphicsSpan<std::uint8_t>& actual, const std::vector<std::uint8_t>& expected)
{
  return actual.size() == expected.size() && std::equal(actual.begin(), actual.end(), expected.begin());
}

bool bytesEqual(const std::vector<std::uint8_t>& a, const std::vector<std::uint8_t>& b)
{
  return a.size() == b.size() && std::equal(a.begin(), a.end(), b.begin());
}

/** Reads one stored channel sample; nullopt for an invalid or missing sample. */
std::optional<double> stored(const GraphicsFrame& frame, const GraphicsChannelRef& channel, const int column,
                             const int row)
{
  return frame.read(channel).value(column, row);
}

/** Nobody defines the byte order that a producer does not report, so the frame says that it is assumed. */
bool assumesOrder(const GraphicsCaptureInfo& capture)
{
  const auto* const mark = capture.attributes.find("byteOrderAssumed");
  return mark && mark->type == GraphicsAttributeType::Boolean && mark->integer == 1;
}

/** Reads one stored sample that the test expects to exist. */
double storedValue(const GraphicsFrame& frame, const GraphicsChannelRef& channel, const int column, const int row)
{
  const auto value = stored(frame, channel, column, row);
  assert(value.has_value());
  return *value;
}

/** Reads one calibrated sample; nullopt for an invalid or missing sample. */
std::optional<double> physical(const GraphicsFrame& frame, const GraphicsField& field, const int column,
                               const int row)
{
  return frame.read(field).physical(column, row);
}

/** Reads one calibrated sample that the test expects to exist. */
double physicalValue(const GraphicsFrame& frame, const GraphicsField& field, const int column, const int row)
{
  const auto value = physical(frame, field, column, row);
  assert(value.has_value());
  return *value;
}

GraphicsChannelRef imageChannel(const GraphicsFrame& frame, const std::size_t imageIndex, const std::size_t channel)
{
  return frame.images()[imageIndex].payload.channels[channel];
}

std::size_t activeChannelCount(const GraphicsImage& image)
{
  std::size_t count = 0U;
  while (count < image.channels.size() && image.channels[count]) ++count;
  return count;
}

const GraphicsSampleComponentResource& sourceComponent(const GraphicsFrame& frame, const std::size_t index)
{
  return frame.sourceComponents()[index];
}

/** One conversion through a context, keeping the rejection and anomalies for assertions. */
struct ConversionResult
{
  std::optional<GraphicsFrame> frame;
  std::string rejection;
  OneGenAnomalies anomalies;
  GraphicsFrameError error = GraphicsFrameError::NoError;
};

ConversionResult convertOwned(const onegen::Frame& source, GraphicsFrameContextSource& context,
                              const GraphicsCamera& camera = {})
{
  ConversionResult result;
  GraphicsFrameBuilder builder(context);
  OneGenConversion conversion = oneGenFillFrame(builder, source, camera);
  result.rejection = conversion.rejection;
  result.anomalies = conversion.anomalies;
  result.error = conversion.frame ? GraphicsFrameError::NoError : conversion.frame.error();
  if (conversion.frame) result.frame.emplace(std::move(conversion.frame).value());
  return result;
}

ConversionResult convertInBuilder(GraphicsFrameBuilder& builder, const onegen::Frame& source,
                                 const std::span<const std::uint8_t> payload,
                                 const std::vector<OneGenPartView>& parts = {},
                                 const GraphicsCamera& camera = {})
{
  ConversionResult result;
  OneGenConversion conversion = oneGenFillFrame(builder, source, payload, parts, camera);
  result.rejection = conversion.rejection;
  result.anomalies = conversion.anomalies;
  result.error = conversion.frame ? GraphicsFrameError::NoError : conversion.frame.error();
  if (conversion.frame) result.frame.emplace(std::move(conversion.frame).value());
  return result;
}

ConversionResult convertPayload(const onegen::Frame& source, GraphicsFrameContextSource& context,
                                const std::span<const std::uint8_t> payload,
                                const std::vector<OneGenPartView>& parts = {},
                                const GraphicsCamera& camera = {})
{
  ConversionResult result;
  GraphicsFrameBuilder builder(context);
  OneGenConversion conversion = oneGenFillFrame(builder, source, payload, parts, camera);
  result.rejection = conversion.rejection;
  result.anomalies = conversion.anomalies;
  result.error = conversion.frame ? GraphicsFrameError::NoError : conversion.frame.error();
  if (conversion.frame) result.frame.emplace(std::move(conversion.frame).value());
  return result;
}

bool sameField(const GraphicsField& a, const GraphicsField& b)
{
  return a.samples == b.samples && a.scale == b.scale && a.offset == b.offset && a.invalidValue == b.invalidValue
      && a.validity == b.validity;
}

bool sameDescriptor(const GraphicsResourceDescriptor& a, const GraphicsResourceDescriptor& b)
{
  return a.id == b.id && a.displayName == b.displayName && a.groupId == b.groupId
      && a.derivedFromSources.size() == b.derivedFromSources.size()
      && [&] {
           for (std::size_t i = 0; i < a.derivedFromSources.size(); ++i)
             if (a.derivedFromSources[i].sourceComponentId != b.derivedFromSources[i].sourceComponentId
                 || a.derivedFromSources[i].partIndex != b.derivedFromSources[i].partIndex)
               return false;
           return true;
         }();
}

bool sameRaster(const std::optional<GraphicsRasterLayout>& a, const std::optional<GraphicsRasterLayout>& b)
{
  if (a.has_value() != b.has_value()) return false;
  return !a || (a->boundary == b->boundary && a->rowStrideBits == b->rowStrideBits);
}

/** Asserts that two frames of the same buffer show the same, wherever their samples lie. */
void assertSameFrame(const GraphicsFrame& copied, const GraphicsFrame& fixed)
{
  assert(copied.sourceComponents().size() == fixed.sourceComponents().size());
  for (std::size_t i = 0; i < copied.sourceComponents().size(); ++i)
  {
    const auto& a = copied.sourceComponents()[i];
    const auto& b = fixed.sourceComponents()[i];
    assert(sameDescriptor(a.descriptor, b.descriptor));
    assert(a.payload.layout.format == b.payload.layout.format);
    assert(a.payload.layout.standardLayoutFormat == b.payload.layout.standardLayoutFormat);
    assert(a.payload.layout.parts.size() == b.payload.layout.parts.size());
    assert(a.payload.partBytes.size() == b.payload.partBytes.size());
    for (std::size_t part = 0; part < a.payload.layout.parts.size(); ++part)
    {
      const auto& pa = a.payload.layout.parts[part];
      const auto& pb = b.payload.layout.parts[part];
      assert(pa.kind == pb.kind && pa.byteOrder == pb.byteOrder && pa.bitOrder == pb.bitOrder
             && pa.firstBitOffset == pb.firstBitOffset && pa.encoding == pb.encoding);
      assert(pa.extent && pb.extent && pa.extent->width == pb.extent->width && pa.extent->height == pb.extent->height);
      assert(sameRaster(pa.raster, pb.raster));
    }
    for (std::size_t part = 0; part < a.payload.partBytes.size(); ++part)
      assert(samplesEqual(a.payload.partBytes[part], std::vector<std::uint8_t>(
          b.payload.partBytes[part].begin(), b.payload.partBytes[part].end())));
  }
  assert(copied.images().size() == fixed.images().size() && copied.ranges().size() == fixed.ranges().size());
  for (std::size_t i = 0; i < copied.images().size(); ++i)
  {
    const auto& a = copied.images()[i];
    const auto& b = fixed.images()[i];
    assert(sameDescriptor(a.descriptor, b.descriptor));
    assert(a.payload.width == b.payload.width && a.payload.height == b.payload.height);
    assert(a.payload.channels == b.payload.channels);
    assert(a.payload.significantBits == b.payload.significantBits);
  }
  for (std::size_t i = 0; i < copied.ranges().size(); ++i)
  {
    const auto& a = copied.ranges()[i];
    const auto& b = fixed.ranges()[i];
    assert(sameDescriptor(a.descriptor, b.descriptor));
    assert(a.payload.width == b.payload.width && a.payload.height == b.payload.height);
    assert(a.payload.lengthUnit == b.payload.lengthUnit);
    assert(a.payload.xyCoordinateMode == b.payload.xyCoordinateMode);
    assert(a.payload.xScale == b.payload.xScale && a.payload.yScale == b.payload.yScale);
    assert(a.payload.xOffset == b.payload.xOffset && a.payload.yOffset == b.payload.yOffset);
    assert(sameField(a.payload.x, b.payload.x) && sameField(a.payload.y, b.payload.y));
    assert(sameField(a.payload.z, b.payload.z) && sameField(a.payload.intensity, b.payload.intensity));
    assert(sameField(a.payload.confidence, b.payload.confidence));
    assert(a.payload.rangeField.id == b.payload.rangeField.id);
    assert(a.payload.rangeField.domain == b.payload.rangeField.domain);
    assert(a.payload.rangeField.bitsPerSample == b.payload.rangeField.bitsPerSample);
    assert(a.payload.sensorType == b.payload.sensorType);
    assert(a.payload.frameId == b.payload.frameId);
  }
}

class RecordingContextSource final : public GraphicsFrameContextSource
{
public:
  std::size_t calls = 0;
  std::size_t allocations = 0;
  std::vector<std::size_t> beginSizes;
  std::vector<std::size_t> sizes;
  std::vector<const std::uint8_t*> buffers;

  [[nodiscard]] GraphicsResult<GraphicsFrameContext> beginFrame(
      const std::size_t sampleBytes) noexcept override
  {
    ++calls;
    beginSizes.push_back(sampleBytes);
    class RecordingAllocator final : public GraphicsFrameAllocator
    {
    public:
      explicit RecordingAllocator(RecordingContextSource* owner) : m_owner(owner) {}
      GraphicsResult<GraphicsAllocationSlice> allocate(
          const std::size_t bytes, const std::size_t alignment) noexcept override
      {
        ++m_owner->allocations;
        m_owner->sizes.push_back(bytes);
        auto allocation = GraphicsFrameContext::local().allocate(bytes, alignment);
        if (allocation) {
          auto* const memory = reinterpret_cast<std::uint8_t*>(const_cast<std::byte*>(
              allocation.value().backing->base() + allocation.value().offset));
          std::memset(memory, 0xA5, bytes); // Missing bytes must not show what an old frame left behind.
          m_owner->buffers.push_back(memory);
        }
        return allocation;
      }
    private:
      RecordingContextSource* m_owner;
    };
    return GraphicsFrameContext(std::make_shared<RecordingAllocator>(this));
  }
};

class RefusingContextSource final : public GraphicsFrameContextSource
{
public:
  explicit RefusingContextSource(GraphicsFrameError error = GraphicsFrameError::ClassRefused) noexcept
      : m_error(error)
  {
  }

  [[nodiscard]] GraphicsResult<GraphicsFrameContext> beginFrame(std::size_t) noexcept override
  {
    return m_error;
  }

private:
  GraphicsFrameError m_error;
};

class FailingNthAllocationContextSource final : public GraphicsFrameContextSource
{
public:
  explicit FailingNthAllocationContextSource(const std::size_t failingAllocation) noexcept
      : m_failing(failingAllocation)
  {
  }

  [[nodiscard]] GraphicsResult<GraphicsFrameContext> beginFrame(std::size_t) noexcept override
  {
    class Allocator final : public GraphicsFrameAllocator
    {
    public:
      explicit Allocator(std::size_t failing) : m_failing(failing) {}
      GraphicsResult<GraphicsAllocationSlice> allocate(
          const std::size_t bytes, const std::size_t alignment) noexcept override
      {
        if (++m_count == m_failing) return GraphicsFrameError::Capacity;
        return GraphicsFrameContext::local().allocate(bytes, alignment);
      }
    private:
      std::size_t m_failing;
      std::size_t m_count = 0;
    };
    return GraphicsFrameContext(std::make_shared<Allocator>(m_failing));
  }

private:
  std::size_t m_failing;
};

class FixedTestSource final : public GraphicsFrameContextSource {
public:
  explicit FixedTestSource(std::size_t cap) : storage(cap, 0U), alloc(std::make_shared<Alloc>(storage.data(), cap)) {}
  std::uint8_t* data() noexcept { return storage.data(); }
  std::size_t size() const noexcept { return storage.size(); }
  std::size_t fallbackCalls = 0;
private:
  class Ref final : public graphics_frame_detail::GraphicsAllocation {
  public:
    Ref(std::byte* p, std::size_t n) noexcept
        : GraphicsAllocation(p, n, graphics_frame_detail::GraphicsAllocationOrigin::Managed, 0U,
                             graphics_frame_detail::GraphicsAllocationState::Writable) {}
    void destroy() noexcept override { delete this; }
  };
  class Alloc final : public graphics_frame_detail::GraphicsFrameAllocator {
  public:
    Alloc(std::uint8_t* p, std::size_t n) noexcept : ptr(p), len(n) {}
    GraphicsResult<graphics_frame_detail::GraphicsAllocationSlice> allocate(std::size_t b, std::size_t) noexcept override {
      if (b > len) return GraphicsFrameError::Capacity;
      return graphics_frame_detail::GraphicsAllocationSlice{
          graphics_frame_detail::GraphicsAllocationRef::adoptNew(new Ref(reinterpret_cast<std::byte*>(ptr), len)), 0U, b};
    }
    std::uint8_t* ptr;
    std::size_t len;
  };
  GraphicsResult<graphics_frame_detail::GraphicsFrameContext> beginFrame(std::size_t b) noexcept override {
    return b <= storage.size()
        ? GraphicsResult<graphics_frame_detail::GraphicsFrameContext>(graphics_frame_detail::GraphicsFrameContext(alloc, pool))
        : GraphicsResult<graphics_frame_detail::GraphicsFrameContext>(GraphicsFrameError::Capacity);
  }
  GraphicsResult<graphics_frame_detail::GraphicsFrameContext> beginFallbackFrame(std::size_t) noexcept override {
    ++fallbackCalls;
    return graphics_frame_detail::GraphicsFrameContext::local().withContentPool(pool);
  }
  std::shared_ptr<graphics_frame_detail::GraphicsFrameContentPool> contentPool() const noexcept override { return pool; }
  std::size_t fixedBufferBytes() const noexcept override { return storage.size(); }
  std::vector<std::uint8_t> storage;
  std::shared_ptr<Alloc> alloc;
  std::shared_ptr<graphics_frame_detail::GraphicsFrameContentPool> pool = graphics_frame_detail::GraphicsFrameContentPool::create(4U);
};

/** Expected stored value of one sample in a packed or word layout from the PFNC/GenTL definition. */
double expectedSamplesAtBit(const std::vector<std::uint8_t>& bytes, const std::size_t rowOffsetBytes,
                            const std::size_t rowBytes, const unsigned bits, const unsigned samplesPerRow,
                            const unsigned column)
{
  const std::size_t row = column / samplesPerRow;
  const unsigned inRow = column % samplesPerRow;
  std::uint64_t value = 0;
  for (unsigned i = 0; i < bits; ++i) {
    const std::uint64_t bit = std::uint64_t{inRow} * bits + i;
    const std::size_t byte = row * rowBytes + std::size_t(bit / 8U);
    const std::size_t offset = rowOffsetBytes + byte;
    assert(offset < bytes.size());
    if ((bytes[offset] >> (bit % 8U)) & 1U) value |= std::uint64_t{1} << i;
  }
  return static_cast<double>(value);
}

/** Expected stored value of a sample in a word layout at an offset from row start. */
double expectedWord(const std::vector<std::uint8_t>& bytes, const std::size_t offset, const unsigned bits,
                    const bool bigEndian, const std::size_t wordBytes)
{
  assert(offset + wordBytes <= bytes.size());
  std::uint64_t value = 0;
  for (std::size_t i = 0; i < wordBytes; ++i)
  {
    const std::size_t byte = bigEndian ? i : wordBytes - 1U - i;
    value = (value << 8U) | bytes[offset + byte];
  }
  return static_cast<double>(value & ((std::uint64_t{1} << bits) - 1U));
}

/** Expected stored value of one GigE Vision "Packed" sample (two samples in three bytes). */
double expectedGigePacked(const std::vector<std::uint8_t>& bytes, const std::size_t rowStart, const unsigned bits,
                          const unsigned column)
{
  const unsigned lowBits = bits - 8U;
  const std::size_t group = rowStart + column / 2U * 3U;
  const bool odd = column % 2U != 0U;
  assert(group + (odd ? 2U : 1U) < bytes.size());
  const unsigned lowMask = (1U << lowBits) - 1U;
  const unsigned low = (bytes[group + 1U] >> (odd ? 4U : 0U)) & lowMask;
  const unsigned high = bytes[group + (odd ? 2U : 0U)];
  return static_cast<double>((high << lowBits) | low);
}

void canonicalSourceAliases()
{
  onegen::Frame mono;
  mono.width = 2U; mono.height = 2U; mono.stride = 4U;
  mono.pixel_format = 0x01080001U; mono.format_namespace = 4U;
  mono.payload = {1U, 2U, 91U, 92U, 3U, 4U, 93U, 94U};
  auto& facts = mono.reported_layout;
  facts.format = mono.pixel_format; facts.format_namespace = mono.format_namespace;
  facts.width = mono.width; facts.height = mono.height; facts.delivered_height = mono.height;
  facts.x_padding = 2U; facts.x_offset = 0U; facts.y_offset = 7U;
  RecordingContextSource ownedSource;
  const auto copied = convertOwned(mono, ownedSource);
  assert(copied.frame && copied.frame->sourceComponents().size() == 1U && copied.frame->images().size() == 1U);
  const auto& raw = sourceComponent(*copied.frame, 0).payload;
  assert(raw.layout.format->authority == GraphicsFormatAuthority::GenTL);
  assert(raw.layout.format->namespaceCode == 4U && raw.layout.format->code == mono.pixel_format);
  assert(raw.layout.parts.front().source.reportedYOffset == 7U);
  assert(raw.layout.parts.front().source.reportedXOffset == 0U);
  assert(bytesEqual(raw.partBytes.front(), mono.payload));
  assert(raw.partBytes.front().data() == ownedSource.buffers.front());
  assert(ownedSource.allocations == 1U);
  const auto imageRef = imageChannel(*copied.frame, 0U, 0U);
  assert(imageRef.componentId == sourceComponent(*copied.frame, 0).descriptor.id && imageRef.channel == 0U);
  assert(storedValue(*copied.frame, imageRef, 0, 0) == 1);
  assert(storedValue(*copied.frame, imageRef, 1, 0) == 2);
  assert(storedValue(*copied.frame, imageRef, 0, 1) == 3);
  assert(storedValue(*copied.frame, imageRef, 1, 1) == 4);

  RecordingContextSource directSource;
  GraphicsFrameBuilder builder(directSource);
  auto* reserve = builder.reserve(mono.payload.size());
  assert(reserve);
  std::memcpy(reserve, mono.payload.data(), mono.payload.size());
  assert(oneGenNeedsOnlyItsBytes(mono, mono.payload));
  const auto direct = convertInBuilder(builder, mono, {reserve, mono.payload.size()});
  assert(direct.frame && direct.frame->sourceComponents().size() == 1U);
  assert(sourceComponent(*direct.frame, 0).payload.partBytes.front().data() == reserve);
  assert(bytesEqual(sourceComponent(*direct.frame, 0).payload.partBytes.front(), mono.payload));
  assert(storedValue(*direct.frame, imageChannel(*direct.frame, 0U, 0U), 1, 1) == 4);
  assert(directSource.allocations == 1U);

  onegen::Frame depth = mono;
  depth.pixel_format = 0x012000bfU; depth.stride = 8U;
  depth.reported_layout.format = depth.pixel_format; depth.reported_layout.x_padding = 0U;
  depth.pixel_endianness = std::endian::native == std::endian::little ? 1U : 2U;
  depth.reported_layout.pixel_endianness = depth.pixel_endianness;
  const std::array<float, 4> samples{1.F, 2.F, 3.F, 4.F};
  depth.payload.resize(sizeof(samples));
  std::memcpy(depth.payload.data(), samples.data(), sizeof(samples));
  RecordingContextSource rangeSource;
  const auto range = convertOwned(depth, rangeSource);
  assert(range.frame && range.frame->sourceComponents().size() == 1U && range.frame->ranges().size() == 1U);
  const auto& sourceForRange = sourceComponent(*range.frame, 0).payload;
  const auto& view = range.frame->ranges().front();
  assert(bytesEqual(sourceForRange.partBytes.front(), depth.payload));
  assert(view.payload.z.samples.componentId == sourceComponent(*range.frame, 0).descriptor.id);
  assert(view.payload.z.samples.channel == 0U);
  assert(view.payload.rangeField.domain == MeasurementValueDomain::Native);
  assert(view.payload.lengthUnit == GraphicsLengthUnit::Unspecified);
  assert(physicalValue(*range.frame, view.payload.z, 0, 0) == 1);
  assert(physicalValue(*range.frame, view.payload.z, 1, 0) == 2);
  assert(physicalValue(*range.frame, view.payload.z, 0, 1) == 3);
  assert(physicalValue(*range.frame, view.payload.z, 1, 1) == 4);
  assert(range.anomalies.total() == 0U);

  onegen::Frame packed = mono;
  packed.pixel_format = 0x010c0047U; packed.width = 4U; packed.stride = 6U;
  packed.reported_layout.format = packed.pixel_format; packed.reported_layout.width = packed.width;
  packed.reported_layout.x_padding = 0U;
  packed.payload = {1,2,3,4,5,6,7,8,9,10,11,12};
  RecordingContextSource packedSource;
  const auto packedFrame = convertOwned(packed, packedSource);
  assert(packedFrame.frame && packedFrame.frame->sourceComponents().size() == 1U
      && packedFrame.frame->images().size() == 1U);
  const auto& packedRaw = sourceComponent(*packedFrame.frame, 0).payload.partBytes.front();
  assert(bytesEqual(packedRaw, packed.payload));
  assert(packedRaw.data() == packedSource.buffers.front());
  assert(packedSource.allocations == 1U);
  const auto packedRef = imageChannel(*packedFrame.frame, 0U, 0U);
  assert(packedFrame.frame->read(packedRef).channel().bits == 12U);
  for (unsigned column = 0; column < 4U; ++column)
  {
    const double expected = expectedSamplesAtBit(packed.payload, 0U, 6U, 12U, 4U, column);
    assert(storedValue(*packedFrame.frame, packedRef, int(column), 0) == expected);
    assert(storedValue(*packedFrame.frame, packedRef, int(column), 1)
        == expectedSamplesAtBit(packed.payload, 6U, 6U, 12U, 4U, column));
  }
  assert(packedFrame.anomalies.total() == 0U);

  onegen::Frame gev = mono;
  gev.pixel_format = 0x010c0006U; gev.format_namespace = 1U; gev.stride = 3U;
  gev.pixel_endianness = 1U;
  gev.reported_layout.format = gev.pixel_format;
  gev.reported_layout.format_namespace = gev.format_namespace;
  gev.reported_layout.x_padding = 0U;
  gev.reported_layout.pixel_endianness = gev.pixel_endianness;
  gev.payload = {0x12,0x43,0x56,0x78,0xa9,0xbc};
  const auto gevFrame = convertOwned(gev, ownedSource);
  assert(gevFrame.frame && gevFrame.frame->sourceComponents().size() == 1U
      && gevFrame.frame->images().size() == 1U);
  const auto& gevResource = sourceComponent(*gevFrame.frame, 0);
  assert(gevResource.payload.layout.format->namespaceCode == 1U);
  assert(!gevResource.payload.layout.standardLayoutFormat);
  assert(gevResource.payload.layout.parts.front().byteOrder == GraphicsSampleByteOrder::NotApplicable);
  const auto* reportedOrder = gevResource.descriptor.capture.attributes.find("GenTL.BUFFER_INFO_PIXEL_ENDIANNESS");
  assert(reportedOrder && reportedOrder->integer == 1);
  assert(bytesEqual(gevResource.payload.partBytes.front(), gev.payload));
  const auto gevImageRef = imageChannel(*gevFrame.frame, 0U, 0U);
  assert(gevImageRef.componentId == gevResource.descriptor.id);
  assert(gevFrame.frame->read(gevImageRef).channel().bits == 12U);
  for (unsigned column = 0; column < 2U; ++column)
  {
    assert(storedValue(*gevFrame.frame, gevImageRef, int(column), 0)
        == expectedGigePacked(gev.payload, 0U, 12U, column));
    assert(storedValue(*gevFrame.frame, gevImageRef, int(column), 1)
        == expectedGigePacked(gev.payload, 3U, 12U, column));
  }
  assert(gevFrame.anomalies.total() == 0U);
  // A byte order report of a packed format is ignored without an anomaly.
  auto gevPackedOrder = gev;
  gevPackedOrder.pixel_endianness = 3U;
  gevPackedOrder.reported_layout.pixel_endianness = 3U;
  const auto gevPackedOrderFrame = convertOwned(gevPackedOrder, ownedSource);
  assert(gevPackedOrderFrame.frame && gevPackedOrderFrame.anomalies.total() == 0U);
  assert(storedValue(*gevPackedOrderFrame.frame, imageChannel(*gevPackedOrderFrame.frame, 0U, 0U), 0, 0)
      == expectedGigePacked(gev.payload, 0U, 12U, 0));

  const auto rgbaFormat = [](onegen::Frame frame, std::uint64_t format, std::size_t stride) {
    frame.pixel_format = format;
    frame.reported_layout.format = format;
    frame.stride = stride;
    frame.reported_layout.x_padding = 0U;
    frame.pixel_endianness = 1U;
    frame.reported_layout.pixel_endianness = 1U;
    frame.payload.assign(stride * frame.height, 1U);
    return frame;
  };
  for (const auto& rgb : {rgbaFormat(mono, 0x02200016U, 8U), rgbaFormat(mono, 0x0230001aU, 12U),
                           rgbaFormat(mono, 0x021000a5U, 4U)}) {
    const auto frame = convertOwned(rgb, ownedSource);
    assert(frame.frame && frame.frame->sourceComponents().size() == 1U
        && frame.frame->images().size() == 1U);
    const auto& rawView = sourceComponent(*frame.frame, 0).payload.partBytes.front();
    assert(bytesEqual(rawView, rgb.payload));
    assert(frame.anomalies.total() == 0U);
    assert(frame.frame->images().front().payload.channels[0].componentId
        == sourceComponent(*frame.frame, 0).descriptor.id);
    // All bytes are 1: every first-byte channel sample stays 1.
    assert(storedValue(*frame.frame, imageChannel(*frame.frame, 0U, 0U), 0, 0) >= 1.0);
  }

  onegen::Frame words = mono;
  words.pixel_format = 0x01100007U; words.stride = 4U;
  words.reported_layout.format = words.pixel_format; words.reported_layout.x_padding = 0U;
  words.pixel_endianness = 2U; words.reported_layout.pixel_endianness = 2U;
  words.payload = {0x12,0x34,0x45,0x67,0x89,0xab,0xcd,0xef};
  RecordingContextSource wordSource;
  GraphicsFrameBuilder wordBuilder(wordSource);
  auto* wordReserve = wordBuilder.reserve(words.payload.size());
  assert(wordReserve);
  std::memcpy(wordReserve, words.payload.data(), words.payload.size());
  assert(oneGenNeedsOnlyItsBytes(words, {wordReserve, words.payload.size()}));
  const auto wordFrame = convertInBuilder(wordBuilder, words, {wordReserve, words.payload.size()});
  assert(wordFrame.frame && wordFrame.frame->sourceComponents().size() == 1U
      && wordFrame.frame->images().size() == 1U);
  const auto& rawWords = sourceComponent(*wordFrame.frame, 0).payload.partBytes.front();
  assert(bytesEqual(rawWords, words.payload));
  assert(rawWords.data() == wordReserve);
  assert(std::equal(words.payload.begin(), words.payload.end(), wordReserve));
  // Big-endian words are described, never swapped.
  const auto wordRef = imageChannel(*wordFrame.frame, 0U, 0U);
  assert(storedValue(*wordFrame.frame, wordRef, 0, 0) == 0x1234);
  assert(storedValue(*wordFrame.frame, wordRef, 1, 0) == 0x4567);
  assert(storedValue(*wordFrame.frame, wordRef, 0, 1) == 0x89ab);
  assert(storedValue(*wordFrame.frame, wordRef, 1, 1) == 0xcdef);
  assert(sourceComponent(*wordFrame.frame, 0).payload.layout.parts.front().byteOrder
      == GraphicsSampleByteOrder::BigEndian);
  assert(wordFrame.anomalies.total() == 0U);

  FixedTestSource fixedMono(mono.payload.size());
  std::memcpy(fixedMono.data(), mono.payload.data(), mono.payload.size());
  GraphicsFrameBuilder fixedMonoBuilder(fixedMono);
  const auto fixedMonoResult = convertInBuilder(fixedMonoBuilder, mono, {fixedMono.data(), mono.payload.size()});
  assert(fixedMonoResult.frame && fixedMono.fallbackCalls == 0U);
  assert(sourceComponent(*fixedMonoResult.frame, 0).payload.partBytes.front().data() == fixedMono.data());
  assert(storedValue(*fixedMonoResult.frame, imageChannel(*fixedMonoResult.frame, 0U, 0U), 1, 1) == 4);

  FixedTestSource fixedWords(words.payload.size());
  std::memcpy(fixedWords.data(), words.payload.data(), words.payload.size());
  GraphicsFrameBuilder fixedWordsBuilder(fixedWords);
  const auto fixedWordsResult = convertInBuilder(fixedWordsBuilder, words, {fixedWords.data(), words.payload.size()});
  assert(fixedWordsResult.frame && fixedWords.fallbackCalls == 0U);
  assert(sourceComponent(*fixedWordsResult.frame, 0).payload.partBytes.front().data() == fixedWords.data());
  assert(bytesEqual(sourceComponent(*fixedWordsResult.frame, 0).payload.partBytes.front(), words.payload));
  assert(storedValue(*fixedWordsResult.frame, imageChannel(*fixedWordsResult.frame, 0U, 0U), 0, 0) == 0x1234);
  assert(std::equal(words.payload.begin(), words.payload.end(), fixedWords.data()));

  onegen::Frame jpeg;
  jpeg.payload_type = 5U;
  jpeg.width = GraphicsJpegSourceFixture::width;
  jpeg.height = GraphicsJpegSourceFixture::height;
  jpeg.reported_layout.width = jpeg.width;
  jpeg.reported_layout.height = jpeg.height;
  jpeg.payload.assign(GraphicsJpegSourceFixture::bytes.begin(), GraphicsJpegSourceFixture::bytes.end());
  RecordingContextSource jpegSource;
  const auto jpegFrame = convertOwned(jpeg, jpegSource);
  assert(jpegFrame.frame && jpegFrame.frame->sourceComponents().size() == 1U
      && jpegFrame.frame->images().size() == 1U);
  const auto& compressed = sourceComponent(*jpegFrame.frame, 0).payload;
  assert(!compressed.layout.format);
  assert(compressed.layout.parts.front().encoding->authority == GraphicsFormatAuthority::GenTLPayloadType);
  assert(compressed.layout.parts.front().encoding->code == 5U
      && !compressed.layout.parts.front().encoding->namespaceCode);
  assert(compressed.layout.parts.front().kind == GraphicsSampleStorageKind::Encoded);
  assert(!compressed.layout.parts.front().raster);
  assert(jpegFrame.frame->images().front().payload.width == static_cast<int>(jpeg.width));
  assert(jpegFrame.frame->images().front().payload.height == static_cast<int>(jpeg.height));
  assert(jpegFrame.frame->images().front().payload.channels[0].componentId
      == sourceComponent(*jpegFrame.frame, 0).descriptor.id);
  assert(bytesEqual(compressed.partBytes.front(), jpeg.payload));
  assert(jpegSource.allocations == 1U);
  RecordingContextSource jpegDirectSource;
  GraphicsFrameBuilder jpegDirectBuilder(jpegDirectSource);
  auto* jpegReserve = jpegDirectBuilder.reserve(jpeg.payload.size());
  assert(jpegReserve);
  std::memcpy(jpegReserve, jpeg.payload.data(), jpeg.payload.size());
  assert(oneGenNeedsOnlyItsBytes(jpeg, {jpegReserve, jpeg.payload.size()}));
  const auto jpegDirect = convertInBuilder(jpegDirectBuilder, jpeg, {jpegReserve, jpeg.payload.size()});
  assert(jpegDirect.frame && jpegDirect.frame->images().size() == 1U);
  assert(sourceComponent(*jpegDirect.frame, 0).payload.partBytes.front().data() == jpegReserve);
  assert(jpegDirectSource.allocations == 1U);

  onegen::Frame multipartJpeg;
  onegen::Frame::Part jpegPart;
  jpegPart.data_type = 10U; jpegPart.reported_layout.part_type = 10U;
  jpegPart.width = jpeg.width; jpegPart.height = jpeg.height;
  jpegPart.reported_layout.width = jpeg.width; jpegPart.reported_layout.height = jpeg.height;
  jpegPart.payload = jpeg.payload;
  multipartJpeg.parts.push_back(jpegPart);
  const auto jpegMixed = convertOwned(multipartJpeg, jpegSource);
  assert(jpegMixed.frame && jpegMixed.frame->images().size() == 1U
      && jpegMixed.frame->sourceComponents().size() == 1U);
  const auto& mixedBytes = sourceComponent(*jpegMixed.frame, 0).payload;
  assert(!mixedBytes.layout.format);
  assert(mixedBytes.layout.parts.front().encoding->authority == GraphicsFormatAuthority::GenTLPartDataType);
  assert(mixedBytes.layout.parts.front().encoding->code == 10U);
  assert(bytesEqual(mixedBytes.partBytes.front(), jpeg.payload));

  // A camera's Width/Height feature fallback is not a report about this JPEG.
  auto featureFallback = jpeg;
  featureFallback.reported_layout.width.reset();
  featureFallback.reported_layout.height.reset();
  assert(featureFallback.width > 0 && featureFallback.height > 0);
  const auto fallbackJpeg = convertOwned(featureFallback, jpegSource);
  assert(fallbackJpeg.frame && fallbackJpeg.frame->images().empty()
      && fallbackJpeg.frame->sourceComponents().size() == 1U);
  const auto& fallbackOriginal = sourceComponent(*fallbackJpeg.frame, 0).payload;
  assert(!fallbackOriginal.layout.extent && !fallbackOriginal.layout.parts.front().extent);
  assert(bytesEqual(fallbackOriginal.partBytes.front(), jpeg.payload));
  assert(oneGenNeedsOnlyItsBytes(featureFallback, featureFallback.payload));
  // One reported dimension is not a complete raster extent.
  featureFallback.reported_layout.width = jpeg.width;
  const auto oneDimension = convertOwned(featureFallback, jpegSource);
  assert(oneDimension.frame && oneDimension.frame->images().empty()
      && oneDimension.frame->sourceComponents().size() == 1U);
  assert(!sourceComponent(*oneDimension.frame, 0).payload.layout.extent);
  assert(bytesEqual(sourceComponent(*oneDimension.frame, 0).payload.partBytes.front(), jpeg.payload));
  auto multipartFallback = multipartJpeg;
  multipartFallback.parts.front().reported_layout.height.reset();
  const auto fallbackPart = convertOwned(multipartFallback, jpegSource);
  assert(fallbackPart.frame && fallbackPart.frame->images().empty()
      && fallbackPart.frame->sourceComponents().size() == 1U);
  assert(!sourceComponent(*fallbackPart.frame, 0).payload.layout.extent);
  assert(bytesEqual(sourceComponent(*fallbackPart.frame, 0).payload.partBytes.front(), jpeg.payload));

  jpeg.width = jpeg.height = 0U;
  jpeg.reported_layout.width.reset(); jpeg.reported_layout.height.reset();
  const auto jpegWithoutGeometry = convertOwned(jpeg, jpegSource);
  assert(jpegWithoutGeometry.frame && jpegWithoutGeometry.frame->sourceComponents().size() == 1U);
  assert(jpegWithoutGeometry.frame->images().empty());
  assert(bytesEqual(sourceComponent(*jpegWithoutGeometry.frame, 0).payload.partBytes.front(), jpeg.payload));

  onegen::Frame proprietary = mono;
  proprietary.pixel_format = 0x10001080099ULL; proprietary.format_namespace = 1000U;
  proprietary.reported_layout.format = proprietary.pixel_format;
  proprietary.reported_layout.format_namespace = proprietary.format_namespace;
  const auto rawOnly = convertOwned(proprietary, ownedSource);
  assert(rawOnly.frame && rawOnly.frame->sourceComponents().size() == 1U && rawOnly.frame->images().empty());
  assert(rawOnly.anomalies.total() == 1U
      && rawOnly.anomalies.count(OneGenAnomaly::UnknownFormat) == 1U);
  assert(sourceComponent(*rawOnly.frame, 0).payload.layout.format->code == proprietary.pixel_format);
  assert(sourceComponent(*rawOnly.frame, 0).payload.layout.format->namespaceCode == 1000U);
  assert(bytesEqual(sourceComponent(*rawOnly.frame, 0).payload.partBytes.front(), proprietary.payload));
  assert(!oneGenRawOnlyNotice(*rawOnly.frame).empty());

  // A vendor code may resemble a published PFNC value; its declared namespace is authoritative.
  proprietary.pixel_format = mono.pixel_format;
  proprietary.reported_layout.format = proprietary.pixel_format;
  const auto vendorCollision = convertOwned(proprietary, ownedSource);
  assert(vendorCollision.frame && vendorCollision.frame->images().empty());
  assert(sourceComponent(*vendorCollision.frame, 0).payload.layout.format->namespaceCode == 1000U);
  onegen::Frame unreported = mono;
  unreported.reported_layout.format.reset();
  unreported.reported_layout.format_namespace.reset();
  const auto absentFormat = convertOwned(unreported, ownedSource);
  assert(absentFormat.frame && absentFormat.frame->images().empty());
  assert(!sourceComponent(*absentFormat.frame, 0).payload.layout.format);
  assert(bytesEqual(sourceComponent(*absentFormat.frame, 0).payload.partBytes.front(), mono.payload));
  unreported.reported_layout.format = 0U;
  const auto reportedZero = convertOwned(unreported, ownedSource);
  assert(reportedZero.frame && reportedZero.frame->images().empty());
  assert(sourceComponent(*reportedZero.frame, 0).payload.layout.format->code == 0U);

  onegen::Frame multi;
  multi.reported_layout.pixel_endianness = 1U; multi.pixel_endianness = 1U;
  onegen::Frame::Part part;
  part.width = mono.width; part.height = mono.height; part.stride = mono.stride;
  part.data_type = 1U; part.data_format = mono.pixel_format; part.format_namespace = 4U;
  part.reported_layout = mono.reported_layout; part.reported_layout.source_id = 0U;
  part.reported_layout.part_type = 1U; part.payload = mono.payload;
  multi.parts.push_back(part);
  part.data_format = proprietary.pixel_format; part.format_namespace = 1000U;
  part.reported_layout.format = proprietary.pixel_format; part.reported_layout.format_namespace = 1000U;
  part.reported_layout.source_id = 2U;
  multi.parts.push_back(part);
  const auto mixed = convertOwned(multi, ownedSource);
  assert(mixed.frame && mixed.frame->sourceComponents().size() == 2U && mixed.frame->images().size() == 1U);
  assert(mixed.anomalies.total() == 1U && mixed.anomalies.count(OneGenAnomaly::UnknownFormat) == 1U);
  assert(sourceComponent(*mixed.frame, 0).payload.partBytes.front().data()
      == sourceComponent(*mixed.frame, 0).payload.partBytes.front().data());
  assert(bytesEqual(sourceComponent(*mixed.frame, 1).payload.partBytes.front(), proprietary.payload));

  // The existing confidence display is a native scalar pixel-grid preview, not
  // physical XYZ or a fabricated Mono32 format. It remains visible next to an image.
  onegen::Frame withConfidence = multi;
  withConfidence.parts.resize(1U);
  onegen::Frame::Part confidence;
  confidence.width = confidence.height = 2U; confidence.stride = 8U;
  confidence.data_type = 9U; confidence.data_format = 0x012000c8U; confidence.format_namespace = 4U;
  confidence.reported_layout.format = confidence.data_format;
  confidence.reported_layout.format_namespace = confidence.format_namespace;
  confidence.reported_layout.width = confidence.width;
  confidence.reported_layout.height = confidence.height;
  confidence.reported_layout.x_padding = 0U;
  confidence.reported_layout.part_type = confidence.data_type;
  const std::array<float, 4> values{0.25F, 0.5F, 0.75F, 1.0F};
  confidence.payload.resize(sizeof(values));
  std::memcpy(confidence.payload.data(), values.data(), sizeof(values));
  withConfidence.parts.push_back(confidence);
  const auto confidenceFrame = convertOwned(withConfidence, ownedSource);
  assert(confidenceFrame.frame && confidenceFrame.frame->images().size() == 1U
      && confidenceFrame.frame->ranges().size() == 1U);
  const auto& originalConfidence = sourceComponent(*confidenceFrame.frame, 1);
  const auto& preview = confidenceFrame.frame->ranges().front();
  assert(bytesEqual(originalConfidence.payload.partBytes.front(), confidence.payload));
  assert(preview.payload.rangeField.domain == MeasurementValueDomain::Native);
  assert(preview.payload.usesPixelGridXY() && !preview.payload.x && !preview.payload.y);
  assert(storedValue(*confidenceFrame.frame, preview.payload.z.samples, 0, 0) == 0.25);
  assert(storedValue(*confidenceFrame.frame, preview.payload.z.samples, 1, 0) == 0.5);
  assert(storedValue(*confidenceFrame.frame, preview.payload.z.samples, 0, 1) == 0.75);
  assert(storedValue(*confidenceFrame.frame, preview.payload.z.samples, 1, 1) == 1.0);
  assert(preview.payload.lengthUnit == GraphicsLengthUnit::Unspecified);
  assert(preview.payload.z.samples.componentId == originalConfidence.descriptor.id);
  assert(preview.payload.z.samples.channel == 0U);
}

} // namespace

// Old adapter fixtures specified standard numeric formats and dimensions directly.
// Model the corresponding successful GenTL metadata queries explicitly. The new
// canonical fixtures above deliberately test absent, zero, and vendor identities
// and do not use this helper.
std::uint64_t fixtureNamespace(std::uint64_t format)
{
  if (GraphicsFormatRegistry::find(GraphicsFormatAuthority::GigEVision, format)) return 1U;
  return 4U;
}
void reportFixturePart(onegen::Frame::Part& part)
{
  auto& facts = part.reported_layout;
  facts.format = part.data_format;
  if (!part.format_namespace) part.format_namespace = fixtureNamespace(part.data_format);
  facts.format_namespace = part.format_namespace;
  facts.width = part.width; facts.height = part.height;
  facts.source_id = part.source_id; facts.region_id = part.region_id; facts.purpose_id = part.purpose_id;
  facts.part_type = part.data_type;
  const auto coord = onegen::coordinate_format(part.data_format);
  const auto bits = (part.data_format >> 16U) & 0xffU;
  const auto row = coord.components ? onegen::coordinate_row_bytes(coord, part.width)
                                   : (part.width * bits + 7U) / 8U;
  if (part.stride >= row) facts.x_padding = part.stride - row;
}
onegen::Frame reportFixture(onegen::Frame frame)
{
  auto& facts = frame.reported_layout;
  facts.format = frame.pixel_format;
  if (!frame.format_namespace) frame.format_namespace = fixtureNamespace(frame.pixel_format);
  facts.format_namespace = frame.format_namespace;
  facts.width = frame.width; facts.height = frame.height;
  facts.delivered_height = frame.buffer_info.delivered_image_height
      ? frame.buffer_info.delivered_image_height : frame.height;
  facts.pixel_endianness = frame.pixel_endianness ? frame.pixel_endianness : 1U;
  const auto coord = onegen::coordinate_format(frame.pixel_format);
  const auto bits = (frame.pixel_format >> 16U) & 0xffU;
  const auto row = coord.components ? onegen::coordinate_row_bytes(coord, frame.width)
                                   : (frame.width * bits + 7U) / 8U;
  if (frame.stride >= row) facts.x_padding = frame.stride - row;
  for (auto& part : frame.parts) reportFixturePart(part);
  return frame;
}

// The planes of RGB10, RGB12 and RGB16 hold 16-bit words, and each plane has its own rows.
void planarColorWordsAreShown()
{
  struct Format { std::uint64_t code; int bits; std::uint16_t scale; };
  for (const auto& format : {Format{0x02300022U, 10, 1U}, Format{0x02300023U, 12, 5U}, Format{0x02300024U, 16, 83U}}) {
    for (const std::uint64_t formatNamespace : {4U, 1U}) {
      for (const bool bigEndian : {false, true}) {
        onegen::Frame color;
        color.payload_type = 1U;
        color.width = 2; color.height = 2; color.stride = 6;
        color.pixel_format = format.code; color.format_namespace = formatNamespace;
        color.pixel_endianness = bigEndian ? 2 : 1;
        color.buffer_info.image_present = true;
        const auto stored = [&](const int plane, const int x, const int y) {
          return static_cast<std::uint16_t>((257 * (plane + 1) + 16 * y + x) * format.scale);
        };
        for (int plane = 0; plane < 3; ++plane) {
          for (int y = 0; y < 2; ++y) {
            for (int x = 0; x < 2; ++x) {
              const auto value = stored(plane, x, y);
              const auto high = static_cast<std::uint8_t>(value >> 8U);
              const auto low = static_cast<std::uint8_t>(value & 0xffU);
              color.payload.push_back(bigEndian ? high : low);
              color.payload.push_back(bigEndian ? low : high);
            }
            color.payload.insert(color.payload.end(), {0xeeU, 0xeeU});
          }
        }
        color = reportFixture(std::move(color));
        color.reported_layout.x_padding = 2U;
        RecordingContextSource source;
        const auto result = convertOwned(color, source);
        assert(result.frame && result.frame->images().size() == 1U && !result.frame->hasRangeFrame());
        assert(result.anomalies.total() == 0U);
        const auto& original = sourceComponent(*result.frame, 0).payload;
        assert(original.partBytes.size() == 3U);
        for (std::size_t plane = 0; plane < 3U; ++plane)
          assert(original.partBytes[plane].size() == 12U
              && std::equal(original.partBytes[plane].begin(), original.partBytes[plane].end(),
                            color.payload.begin() + static_cast<std::ptrdiff_t>(plane * 12U)));
        const auto& image = result.frame->images().front().payload;
        assert(image.width == 2 && image.height == 2 && activeChannelCount(image) == 3U);
        const std::array roles{GraphicsChannelRole::Red, GraphicsChannelRole::Green, GraphicsChannelRole::Blue};
        for (int plane = 0; plane < 3; ++plane) {
          const auto& reference = image.channels[static_cast<std::size_t>(plane)];
          const auto channel = result.frame->read(reference).channel();
          assert(channel.role == roles[static_cast<std::size_t>(plane)] && channel.bits == format.bits);
          for (int y = 0; y < 2; ++y)
            for (int x = 0; x < 2; ++x)
              assert(storedValue(*result.frame, reference, x, y) == stored(plane, x, y));
        }
      }
    }
  }
}

// RGB10/12/16 planar keeps missing plane ordinals and never interprets a missing sample as zero.
void incompletePlanarColorWords()
{
  for (const auto format : {0x02300022U, 0x02300023U, 0x02300024U}) {
    for (const std::size_t delivered : {8U, 10U, 16U, 18U, 24U}) {
      onegen::Frame color;
      color.payload_type = 1U;
      color.width = 2; color.height = 2; color.stride = 4;
      color.pixel_format = format; color.format_namespace = 4;
      color.pixel_endianness = 1;
      color.buffer_info.image_present = true;
      color.buffer_info.incomplete = delivered < 24;
      color.buffer_info.size_filled = delivered;
      color.buffer_info.size_filled_present = true;
      color.buffer_info.data_size = 24;
      color.buffer_info.data_size_present = true;
      for (int sample = 0; sample < 12; ++sample)
        color.payload.insert(color.payload.end(), {static_cast<std::uint8_t>(sample + 1), 0});
      color.payload.resize(delivered);
      color = reportFixture(std::move(color));
      const auto verify = [&](const GraphicsFrame& frame) {
        const auto& parts = sourceComponent(frame, 0).payload.partBytes;
        assert(parts.size() == 3 && frame.images().size() == 1);
        for (std::size_t plane = 0; plane < 3; ++plane) {
          const auto offset = plane * 8;
          const auto count = offset < delivered ? std::min(delivered - offset, std::size_t{8}) : 0;
          assert(parts[plane].size() == count);
          if (count != 0)
            assert(std::equal(parts[plane].begin(), parts[plane].end(), color.payload.begin() + offset));
          const auto channel = frame.images()[0].payload.channels[plane];
          for (int n = 0; n < 4; ++n) {
            const auto value = stored(frame, channel, n % 2, n / 2);
            if (static_cast<std::size_t>(n + 1) * 2 <= count)
              assert(value && *value == plane * 4 + n + 1);
            else
              assert(!value);
          }
        }
      };
      RecordingContextSource source;
      const auto result = convertOwned(color, source);
      assert(result.frame);
      verify(*result.frame);
      FixedTestSource fixed(64U);
      std::memcpy(fixed.data(), color.payload.data(), delivered);
      GraphicsFrameBuilder builder(fixed);
      const auto direct = convertInBuilder(builder, color, {fixed.data(), delivered});
      assert(direct.frame);
      verify(*direct.frame);
    }
  }
}

// A 3D sensor can deliver independent color and calibrated coordinate data.
// RGB8_Planar and Coord3D_ABC8_Planar have the same storage shape but never the same meaning.
void planarColorIsNotCoordinates()
{
  constexpr std::uint64_t rgb = 0x02180021U;
  constexpr std::uint64_t abc = 0x021800b3U;
  assert(!onegen::coordinate_format(rgb).components);
  assert(onegen::coordinate_format(abc).components == 3U);
  for (const auto format : {rgb, abc}) {
    const auto logical = onegen::transport_image_layout(format);
    assert(logical.row_bits_per_pixel == 8U && logical.planes == 3U);
  }
  onegen::Frame color;
  color.payload_type = 1U;
  color.width = 2; color.height = 2; color.stride = 3;
  color.pixel_format = rgb; color.format_namespace = 4U;
  color.pixel_endianness = 1;
  color.buffer_info.image_present = true;
  color.payload = {11,12,90,13,14,91, 21,22,92,23,24,93, 31,32,94,33,34,95};
  color = reportFixture(std::move(color));
  color.reported_layout.x_padding = 1U;
  color.scan3d_geometry.emplace();
  auto& geometry = *color.scan3d_geometry;
  geometry.output_mode = "CalibratedABC_Grid";
  geometry.coordinate_system = "Cartesian";
  geometry.distance_unit = "Millimeter";
  geometry.scale = {2.0,3.0,0.5}; geometry.offset = {10.0,20.0,-1.0};
  RecordingContextSource source;
  const auto colorFrame = convertOwned(color, source);
  assert(colorFrame.frame && colorFrame.frame->sourceComponents().size() == 1U);
  assert(!colorFrame.frame->hasRangeFrame()); // RGB bytes must never be interpreted as coordinates.
  assert(colorFrame.frame->hasImage());       // Planar RGB8 is shown.
  const auto& original = sourceComponent(*colorFrame.frame, 0).payload;
  assert(original.layout.format && original.layout.format->code == rgb
      && original.layout.format->namespaceCode == 4U);
  assert(original.partBytes.size() == 3U);
  assert(original.partBytes[0].size() == 6U && original.partBytes[1].size() == 6U
      && original.partBytes[2].size() == 6U);
  assert(std::equal(original.partBytes[0].begin(), original.partBytes[0].end(), color.payload.begin()));
  assert(std::equal(original.partBytes[1].begin(), original.partBytes[1].end(), color.payload.begin() + 6));
  assert(std::equal(original.partBytes[2].begin(), original.partBytes[2].end(), color.payload.begin() + 12));
  assert(oneGenRawOnlyNotice(*colorFrame.frame).empty());
  const auto& colorImage = colorFrame.frame->images().front().payload;
  assert(activeChannelCount(colorImage) == 3U);
  for (std::size_t c = 0; c < activeChannelCount(colorImage); ++c)
    assert(colorImage.channels[c].componentId == sourceComponent(*colorFrame.frame, 0).descriptor.id);
  assert(colorFrame.frame->read(colorImage.channels[0]).channel().role == GraphicsChannelRole::Red);
  assert(colorFrame.frame->read(colorImage.channels[1]).channel().role == GraphicsChannelRole::Green);
  assert(colorFrame.frame->read(colorImage.channels[2]).channel().role == GraphicsChannelRole::Blue);
  assert(storedValue(*colorFrame.frame, colorImage.channels[0], 0, 0) == 11);
  assert(storedValue(*colorFrame.frame, colorImage.channels[0], 1, 0) == 12);
  assert(storedValue(*colorFrame.frame, colorImage.channels[1], 0, 0) == 21);
  assert(storedValue(*colorFrame.frame, colorImage.channels[1], 1, 1) == 24);
  assert(storedValue(*colorFrame.frame, colorImage.channels[2], 0, 0) == 31);
  assert(storedValue(*colorFrame.frame, colorImage.channels[2], 1, 1) == 34);
  assert(colorFrame.anomalies.total() == 0U);

  auto coordinates = color;
  coordinates.pixel_format = abc;
  coordinates.reported_layout.format = abc;
  const auto coordinateFrame = convertOwned(coordinates, source);
  assert(coordinateFrame.frame && coordinateFrame.frame->hasRangeFrame()
      && !coordinateFrame.frame->hasImage());
  const auto& coordinateRange = coordinateFrame.frame->ranges().front().payload;
  assert(physicalValue(*coordinateFrame.frame, coordinateRange.z, 0, 0) == 14.5);
  assert(physicalValue(*coordinateFrame.frame, coordinateRange.x, 0, 0) == 32.0);
  assert(physicalValue(*coordinateFrame.frame, coordinateRange.y, 0, 0) == 83.0);
  assert(physicalValue(*coordinateFrame.frame, coordinateRange.z, 1, 1) == 16.0);
  const auto& coordOriginal = sourceComponent(*coordinateFrame.frame, 0).payload;
  assert(coordOriginal.partBytes.size() == 3U);
  assert(std::equal(coordOriginal.partBytes[0].begin(), coordOriginal.partBytes[0].end(), color.payload.begin()));
  assert(std::equal(coordOriginal.partBytes[2].begin(), coordOriginal.partBytes[2].end(), color.payload.begin() + 12));

  // In a normal multipart capture color remains independent of a calibrated coordinate part.
  auto multipart = color;
  multipart.payload.clear(); multipart.payload_type = 4U;
  onegen::Frame::Part colorPart;
  colorPart.width = color.width; colorPart.height = color.height; colorPart.stride = color.stride;
  colorPart.data_type = 1U;
  colorPart.data_format = rgb; colorPart.format_namespace = color.format_namespace;
  colorPart.payload = color.payload; colorPart.purpose_id = 1;
  reportFixturePart(colorPart); colorPart.reported_layout.x_padding = 1U;
  auto coordPart = colorPart;
  coordPart.data_type = 5U; coordPart.data_format = abc;
  coordPart.purpose_id = 2; reportFixturePart(coordPart);
  multipart.parts = {colorPart, coordPart};
  const auto combined = convertOwned(multipart, source);
  assert(combined.frame && combined.frame->sourceComponents().size() == 2U);
  assert(combined.frame->ranges().size() == 1U && combined.frame->images().size() == 1U);
  assert(physicalValue(*combined.frame, combined.frame->ranges().front().payload.z, 0, 0) == 14.5);
  assert(combined.frame->images().front().payload.channels[0].componentId
      == sourceComponent(*combined.frame, 0).descriptor.id);
  assert(combined.frame->ranges().front().payload.z.samples.componentId
      == sourceComponent(*combined.frame, 1).descriptor.id);
  for (std::size_t i = 0; i < 2U; ++i) {
    const auto& rawComp = sourceComponent(*combined.frame, i).payload;
    assert(rawComp.layout.format && rawComp.layout.format->code == (i == 0U ? rgb : abc));
    assert(rawComp.partBytes.size() == 3U);
    for (std::size_t plane = 0; plane < 3U; ++plane)
      assert(std::equal(rawComp.partBytes[plane].begin(), rawComp.partBytes[plane].end(),
                        color.payload.begin() + static_cast<std::ptrdiff_t>(plane * 6U)));
  }
}

// These are existing GE interpretations, not a second decoder table. Each
// case has complete, byte-aligned rows with genuine reported PFNC metadata.
void engineSourceViews()
{
  struct Case { std::string_view name; unsigned channels; unsigned bits; };
  const std::array<Case, 25> cases{{
      {"Mono1p", 1, 1}, {"Mono32", 1, 32}, {"Mono32f", 1, 32},
      {"YCbCr422_8", 3, 8}, {"YCbCr422_8_CbYCrY", 3, 8},
      {"RGB10p", 3, 10}, {"RGB12p", 3, 12}, {"RGB14", 3, 14},
      {"BGR10p", 3, 10}, {"BGR12p", 3, 12}, {"BGR14", 3, 14}, {"BGR16", 3, 16},
      {"RGB8a32", 3, 8}, {"RGBa10", 4, 10}, {"RGBa10p", 4, 10}, {"RGBa12", 4, 12},
      {"RGBa12p", 4, 12}, {"RGBa14", 4, 14}, {"RGBa16", 4, 16},
      {"BGRa10", 4, 10}, {"BGRa10p", 4, 10}, {"BGRa12", 4, 12}, {"BGRa12p", 4, 12},
      {"BGRa14", 4, 14}, {"BGRa16", 4, 16},
  }};
  for (const auto& item : cases) {
    const auto entry = std::find_if(GraphicsFormatRegistry::begin(), GraphicsFormatRegistry::end(),
        [name = item.name](const auto& f) {
          return f.authority == GraphicsFormatAuthority::Pfnc && f.name == name;
        });
    assert(entry != GraphicsFormatRegistry::end());
    onegen::Frame source;
    source.payload_type = 1U;
    source.buffer_info.image_present = true;
    source.width = 64U; source.height = 2U;
    source.pixel_format = entry->code;
    source.format_namespace = 4U;
    source.pixel_endianness = std::endian::native == std::endian::little ? 1U : 2U;
    const auto rowBytes = (source.width * ((entry->code >> 16U) & 0xffU)) / 8U;
    source.stride = rowBytes + 8U;
    source.payload.resize(source.stride * source.height, 0U);
    for (std::size_t y = 0; y < source.height; ++y)
      std::fill_n(source.payload.begin() + long(y * source.stride + rowBytes), 8U, 0xabU);
    source = reportFixture(std::move(source));

    const auto verify = [&](const GraphicsFrame& frame) {
      assert(frame.sourceComponents().size() == 1U && frame.images().size() == 1U);
      const auto& raw = sourceComponent(frame, 0);
      const auto& image = frame.images().front();
      assert(raw.payload.layout.format && raw.payload.layout.format->code == entry->code);
      assert(raw.payload.layout.format->namespaceCode == 4U);
      assert(!raw.payload.layout.standardLayoutFormat);
      assert(bytesEqual(raw.payload.partBytes.front(), source.payload));
      assert(image.payload.width == 64 && image.payload.height == 2);
      assert(activeChannelCount(image.payload) == item.channels);
      for (std::size_t c = 0; c < item.channels; ++c) {
        assert(image.payload.channels[c].componentId == raw.descriptor.id);
        assert(image.payload.channels[c].channel == static_cast<std::uint32_t>(c));
      }
      const auto first = frame.read(image.payload.channels[0]);
      assert(first.channel().bits == item.bits);
      assert(storedValue(frame, image.payload.channels[0], 0, 0) == 0.0);
      assert(storedValue(frame, image.payload.channels[0], 63, 1) == 0.0);
      assert(oneGenRawOnlyNotice(frame).empty());
    };
    assert(oneGenNeedsOnlyItsBytes(source, source.payload));
    RecordingContextSource owned;
    const auto frame = convertOwned(source, owned);
    assert(frame.frame && frame.anomalies.total() == 0U);
    verify(*frame.frame);
    FixedTestSource fixed(source.payload.size());
    std::memcpy(fixed.data(), source.payload.data(), source.payload.size());
    GraphicsFrameBuilder builder(fixed);
    const auto direct = convertInBuilder(builder, source, {fixed.data(), fixed.size()});
    assert(direct.frame && fixed.fallbackCalls == 0U && direct.anomalies.total() == 0U);
    verify(*direct.frame);
    assert(sourceComponent(*direct.frame, 0).payload.partBytes.front().data() == fixed.data());

    onegen::Frame multi = source;
    multi.payload.clear(); multi.payload_type = 4U;
    onegen::Frame::Part part;
    part.data_type = 1U;
    part.data_format = source.pixel_format; part.format_namespace = source.format_namespace;
    part.width = source.width; part.height = source.height; part.stride = source.stride;
    part.payload = source.payload;
    reportFixturePart(part);
    multi.parts = {part};
    const auto multipart = convertOwned(multi, owned);
    assert(multipart.frame && multipart.anomalies.total() == 0U);
    verify(*multipart.frame);
  }
}

// Reported GenTL format namespaces are interpreted only from explicit per-frame
// and per-part facts; these fixtures bypass reportFixture()/fixtureNamespace().
void reportedFormatNamespaces()
{
  constexpr std::uint64_t mono8 = 0x01080001ULL;
  constexpr std::uint64_t mono16 = 0x01100007ULL;
  constexpr std::uint64_t bayerRg8 = 0x01080009ULL;
  constexpr std::uint64_t rgb8 = 0x02180014ULL;
  constexpr std::uint64_t packedMono12 = 0x010C0006ULL;

  const auto explicitFrame = [](std::uint64_t format, std::optional<std::uint64_t> formatNamespace,
                               std::uint32_t width, std::uint32_t height, std::size_t stride) {
    onegen::Frame frame;
    frame.payload_type = 1U;
    frame.buffer_info.image_present = true;
    frame.width = width;
    frame.height = height;
    frame.stride = stride;
    frame.pixel_format = format;
    frame.format_namespace = formatNamespace.value_or(0U);
    frame.pixel_endianness = 1U;
    auto& facts = frame.reported_layout;
    facts.format = format;
    facts.format_namespace = formatNamespace;
    facts.width = width;
    facts.height = height;
    facts.delivered_height = height;
    facts.x_padding = 0U;
    facts.x_offset = 0U;
    facts.y_offset = 0U;
    facts.pixel_endianness = 1U;
    frame.payload.resize(stride * height);
    for (std::size_t index = 0; index < frame.payload.size(); ++index)
      frame.payload[index] = static_cast<std::uint8_t>(index * 13U + 7U);
    return frame;
  };

  const auto explicitPart = [](std::uint64_t format, std::optional<std::uint64_t> formatNamespace,
                              std::uint32_t width, std::uint32_t height, std::size_t stride,
                              std::vector<std::uint8_t> bytes) {
    onegen::Frame::Part part;
    part.data_type = 1U;
    part.width = width;
    part.height = height;
    part.stride = stride;
    part.data_format = format;
    part.format_namespace = formatNamespace.value_or(0U);
    part.payload = std::move(bytes);
    auto& facts = part.reported_layout;
    facts.format = format;
    facts.format_namespace = formatNamespace;
    facts.width = width;
    facts.height = height;
    facts.delivered_height = height;
    facts.x_padding = 0U;
    facts.x_offset = 0U;
    facts.y_offset = 0U;
    facts.part_type = part.data_type;
    return part;
  };

  const auto patternAt = [](const std::size_t index) {
    return static_cast<double>(static_cast<std::uint8_t>(index * 13U + 7U));
  };

  struct SharedImageCase
  {
    std::uint64_t format;
    std::uint32_t width;
    std::uint32_t height;
    std::size_t stride;
    unsigned channels;
    std::uint64_t pfncLayoutCode;
    unsigned bits;
  };
  const std::array<SharedImageCase, 4> sharedCases{{
      {mono8, 4U, 1U, 4U, 1U, 0x01080001ULL, 8U},
      {mono16, 4U, 1U, 8U, 1U, 0x01100007ULL, 16U},
      {bayerRg8, 4U, 1U, 4U, 1U, 0x01080009ULL, 8U},
      {rgb8, 2U, 1U, 6U, 3U, 0x02180014ULL, 8U},
  }};

  for (const auto& item : sharedCases) {
    const auto source = explicitFrame(item.format, 1U, item.width, item.height, item.stride);
    RecordingContextSource context;
    const auto converted = convertOwned(source, context);
    assert(converted.frame && converted.frame->sourceComponents().size() == 1U
        && converted.frame->images().size() == 1U);
    const auto& original = sourceComponent(*converted.frame, 0);
    const auto& image = converted.frame->images().front();
    assert(original.payload.layout.format
        && original.payload.layout.format->authority == GraphicsFormatAuthority::GenTL);
    assert(original.payload.layout.format->code == item.format);
    assert(original.payload.layout.format->namespaceCode == std::optional<std::uint64_t>(1U));
    assert(original.payload.layout.standardLayoutFormat
        && original.payload.layout.standardLayoutFormat->authority == GraphicsFormatAuthority::Pfnc
        && original.payload.layout.standardLayoutFormat->code == item.pfncLayoutCode);
    assert(bytesEqual(original.payload.partBytes.front(), source.payload));
    assert(image.payload.width == static_cast<int>(item.width)
        && image.payload.height == static_cast<int>(item.height));
    assert(activeChannelCount(image.payload) == item.channels);
    for (std::size_t c = 0; c < item.channels; ++c)
    {
      assert(image.payload.channels[c].componentId == original.descriptor.id);
      assert(image.payload.channels[c].channel == c);
      assert(converted.frame->read(image.payload.channels[c]).channel().bits == item.bits);
    }
    if (item.format == mono8)
    {
      for (unsigned c = 0; c < 4U; ++c)
        assert(storedValue(*converted.frame, image.payload.channels[0], int(c), 0) == patternAt(c));
    }
    else if (item.format == mono16)
    {
      for (unsigned c = 0; c < 4U; ++c)
        assert(storedValue(*converted.frame, image.payload.channels[0], int(c), 0)
            == expectedWord(source.payload, c * 2U, 16U, false, 2U));
    }
    else if (item.format == bayerRg8)
    {
      assert(converted.frame->read(image.payload.channels[0]).channel().role == GraphicsChannelRole::Mosaic);
      assert(original.payload.layout.channels.empty());
      assert(original.payload.layout.parts.size() == 1U);
      for (unsigned c = 0; c < 4U; ++c)
        assert(storedValue(*converted.frame, image.payload.channels[0], int(c), 0) == patternAt(c));
    }
    else
    {
      assert(storedValue(*converted.frame, image.payload.channels[0], 0, 0) == patternAt(0));
      assert(storedValue(*converted.frame, image.payload.channels[1], 0, 0) == patternAt(1));
      assert(storedValue(*converted.frame, image.payload.channels[2], 0, 0) == patternAt(2));
      assert(storedValue(*converted.frame, image.payload.channels[0], 1, 0) == patternAt(3));
      assert(storedValue(*converted.frame, image.payload.channels[1], 1, 0) == patternAt(4));
      assert(storedValue(*converted.frame, image.payload.channels[2], 1, 0) == patternAt(5));
    }
    assert(converted.anomalies.total() == 0U);

    onegen::Frame multipart;
    multipart.payload_type = 4U;
    multipart.pixel_endianness = 1U;
    multipart.reported_layout.pixel_endianness = 1U;
    multipart.parts.push_back(explicitPart(item.format, 1U, item.width, item.height, item.stride, source.payload));
    RecordingContextSource multipartContext;
    const auto combined = convertOwned(multipart, multipartContext);
    assert(combined.frame && combined.frame->sourceComponents().size() == 1U
        && combined.frame->images().size() == 1U);
    const auto& multipartOriginal = sourceComponent(*combined.frame, 0);
    const auto& multipartImage = combined.frame->images().front();
    assert(multipartOriginal.payload.layout.format
        && multipartOriginal.payload.layout.format->code == item.format);
    assert(multipartOriginal.payload.layout.format->namespaceCode == std::optional<std::uint64_t>(1U));
    assert(bytesEqual(multipartOriginal.payload.partBytes.front(), multipart.parts.front().payload));
    assert(multipartImage.payload.width == static_cast<int>(item.width)
        && multipartImage.payload.height == static_cast<int>(item.height));
    assert(activeChannelCount(multipartImage.payload) == item.channels);
    assert(combined.anomalies.total() == 0U);
  }

  // Legacy GVSP ID 0x25 (Mono14) uses 16-bit stored words with 14 valid bits.
  {
    auto source = explicitFrame(0x01100025ULL, 1U, 4U, 1U, 8U);
    source.payload = {0x01U, 0x00U, 0x34U, 0x12U, 0xAAU, 0x2AU, 0xFFU, 0x3FU};
    RecordingContextSource context;
    const auto converted = convertOwned(source, context);
    assert(converted.frame && converted.frame->sourceComponents().size() == 1U
        && converted.frame->images().size() == 1U);
    const auto& original = sourceComponent(*converted.frame, 0);
    const auto& image = converted.frame->images().front();
    assert(original.payload.layout.format && original.payload.layout.format->code == 0x01100025ULL
        && original.payload.layout.format->namespaceCode == std::optional<std::uint64_t>(1U));
    assert(original.payload.layout.standardLayoutFormat
        && original.payload.layout.standardLayoutFormat->code == 0x01100025ULL);
    assert(bytesEqual(original.payload.partBytes.front(), source.payload));
    assert(activeChannelCount(image.payload) == 1U);
    assert(converted.frame->read(image.payload.channels[0]).channel().bits == 14U);
    const std::array<double, 4> expectedMono14{1.0, 0x1234, 0x2aaa, 0x3fff};
    for (unsigned c = 0; c < 4U; ++c)
      assert(storedValue(*converted.frame, image.payload.channels[0], int(c), 0) == expectedMono14[c]);

    onegen::Frame multipart;
    multipart.payload_type = 4U;
    multipart.pixel_endianness = 1U;
    multipart.reported_layout.pixel_endianness = 1U;
    multipart.parts.push_back(explicitPart(0x01100025ULL, 1U, 4U, 1U, 8U, source.payload));
    RecordingContextSource multipartContext;
    const auto combined = convertOwned(multipart, multipartContext);
    assert(combined.frame && combined.frame->sourceComponents().size() == 1U
        && combined.frame->images().size() == 1U);
    const auto& multipartOriginal = sourceComponent(*combined.frame, 0);
    const auto& multipartImage = combined.frame->images().front();
    assert(multipartOriginal.payload.layout.format
        && multipartOriginal.payload.layout.format->code == 0x01100025ULL
        && multipartOriginal.payload.layout.format->namespaceCode == std::optional<std::uint64_t>(1U));
    assert(bytesEqual(multipartOriginal.payload.partBytes.front(), multipart.parts.front().payload));
    assert(combined.frame->read(multipartImage.payload.channels[0]).channel().bits == 14U);
    for (unsigned c = 0; c < 4U; ++c)
      assert(storedValue(*combined.frame, multipartImage.payload.channels[0], int(c), 0) == expectedMono14[c]);
  }

  // Namespace 4 stays the PFNC 32-bit namespace.
  {
    const auto source = explicitFrame(mono8, 4U, 4U, 1U, 4U);
    RecordingContextSource context;
    const auto converted = convertOwned(source, context);
    assert(converted.frame && converted.frame->sourceComponents().size() == 1U
        && converted.frame->images().size() == 1U);
    const auto& original = sourceComponent(*converted.frame, 0).payload;
    assert(original.layout.format && original.layout.format->code == mono8
        && original.layout.format->namespaceCode == std::optional<std::uint64_t>(4U));
    assert(!original.layout.standardLayoutFormat);
    assert(bytesEqual(original.partBytes.front(), source.payload));
    assert(storedValue(*converted.frame, imageChannel(*converted.frame, 0U, 0U), 3, 0)
        == patternAt(3));
  }

  // Exact GigE Vision registry entries keep priority over the shared-code fallback.
  {
    const auto source = explicitFrame(packedMono12, 1U, 4U, 2U, 6U);
    RecordingContextSource context;
    const auto converted = convertOwned(source, context);
    assert(converted.frame && converted.frame->sourceComponents().size() == 1U
        && converted.frame->images().size() == 1U);
    const auto& original = sourceComponent(*converted.frame, 0);
    const auto& image = converted.frame->images().front();
    assert(original.payload.layout.format && original.payload.layout.format->code == packedMono12
        && original.payload.layout.format->namespaceCode == std::optional<std::uint64_t>(1U));
    assert(!original.payload.layout.standardLayoutFormat);
    assert(activeChannelCount(image.payload) == 1U
        && image.payload.channels[0].componentId == original.descriptor.id);
    assert(converted.frame->read(image.payload.channels[0]).channel().bits == 12U);
    assert(bytesEqual(original.payload.partBytes.front(), source.payload));
    for (unsigned row = 0; row < 2U; ++row)
      for (unsigned column = 0; column < 4U; ++column)
        assert(storedValue(*converted.frame, image.payload.channels[0], int(column), int(row))
            == expectedGigePacked(source.payload, row * 6U, 12U, column));
    assert(converted.anomalies.total() == 0U);
  }

  const auto expectOriginalOnly = [&](const onegen::Frame& source,
                                      std::optional<std::uint64_t> expectedNamespace,
                                      bool formatReported = true) {
    RecordingContextSource context;
    const auto converted = convertOwned(source, context);
    assert(converted.frame && converted.frame->sourceComponents().size() == 1U
        && converted.frame->images().empty());
    const auto& original = sourceComponent(*converted.frame, 0).payload;
    assert(bytesEqual(original.partBytes.front(), source.payload));
    if (formatReported) {
      assert(original.layout.format && original.layout.format->authority == GraphicsFormatAuthority::GenTL);
      assert(original.layout.format->code == *source.reported_layout.format);
      assert(original.layout.format->namespaceCode == expectedNamespace);
    } else {
      assert(!original.layout.format);
    }
    assert(converted.anomalies.total() == 1U
        && converted.anomalies.count(OneGenAnomaly::UnknownFormat) == 1U);
  };

  // PFNC-only formats outside the legacy GVSP set, undocumented full codes, and wider values are not GigE Vision formats.
  expectOriginalOnly(explicitFrame(0x010C0047ULL, 1U, 4U, 1U, 6U), 1U); // Mono12p, outside the legacy GVSP set
  expectOriginalOnly(explicitFrame(0x010C0001ULL, 1U, 4U, 1U, 4U), 1U); // wrong full code for GVSP ID 1
  expectOriginalOnly(explicitFrame(0x0000000101080001ULL, 1U, 4U, 1U, 4U), 1U); // low 32 bits would truncate to Mono8

  // Other namespaces, vendor collisions, missing namespace and missing format stay original-only.
  for (const auto formatNamespace : {0U, 2U, 3U})
    expectOriginalOnly(explicitFrame(mono8, formatNamespace, 4U, 1U, 4U), formatNamespace);
  expectOriginalOnly(explicitFrame(mono8, 1000U, 4U, 1U, 4U), 1000U);
  expectOriginalOnly(explicitFrame(mono8, std::nullopt, 4U, 1U, 4U), std::nullopt);
  auto absentFormat = explicitFrame(mono8, 4U, 4U, 1U, 4U);
  absentFormat.reported_layout.format.reset();
  expectOriginalOnly(absentFormat, std::nullopt, false);
}

void directReservedAndFormatPaths()
{
  onegen::Frame source;
  source.width = 2;
  source.height = 2;
  source.stride = 4;
  source.pixel_format = 0x01080001;
  source.payload = {1, 2, 0, 0, 3, 4, 0, 0};
  RecordingContextSource localSource;
  const auto frame = convertOwned(reportFixture(source), localSource);
  assert(frame.frame && frame.frame->hasImage());
  const auto& image = frame.frame->images().front().payload;
  assert(image.width == 2 && image.height == 2);
  assert(storedValue(*frame.frame, image.channels[0], 0, 0) == 1);
  assert(storedValue(*frame.frame, image.channels[0], 1, 0) == 2);
  assert(storedValue(*frame.frame, image.channels[0], 0, 1) == 3);
  assert(storedValue(*frame.frame, image.channels[0], 1, 1) == 4);
  // Numbering is the SDK's, not the adapter's; the removed frameSequence field has no replacement.
  assert(!frame.frame->metadata().frameIndex.has_value() && frame.frame->metadata().frameId.empty());

  // Direct destination path: the source is asked once for the reserved bytes and uses them in place.
  {
    onegen::Frame directMeta;
    directMeta.width = 2;
    directMeta.height = 2;
    directMeta.stride = 2;
    directMeta.pixel_format = 0x01080009;
    RecordingContextSource directSource;
    constexpr std::size_t slotBytes = 16U;
    constexpr std::size_t usedBytes = 4U;
    GraphicsFrameBuilder builder(directSource);
    std::uint8_t* const reservedPtr = builder.reserve(slotBytes);
    assert(reservedPtr != nullptr);
    reservedPtr[0] = 1;
    reservedPtr[1] = 2;
    reservedPtr[2] = 3;
    reservedPtr[3] = 4;
    const auto reported = reportFixture(directMeta);
    assert(oneGenNeedsOnlyItsBytes(reported, {reservedPtr, usedBytes}));
    const auto direct = convertInBuilder(builder, reported, {reservedPtr, usedBytes});
    assert(directSource.calls == 1 && directSource.beginSizes.front() == slotBytes);
    assert(direct.frame && direct.frame->hasImage());
    assert(direct.frame->images().front().payload.width == 2 && direct.frame->images().front().payload.height == 2);
    assert(sourceComponent(*direct.frame, 0).payload.partBytes.front().data() == reservedPtr);
    assert(sourceComponent(*direct.frame, 0).payload.partBytes.front().size() == usedBytes);
    assert(storedValue(*direct.frame, imageChannel(*direct.frame, 0U, 0U), 0, 0) == 1);
    assert(storedValue(*direct.frame, imageChannel(*direct.frame, 0U, 0U), 1, 1) == 4);
    assert(direct.anomalies.total() == 0U);
  }

  // Big-endian receipt keeps its bytes in the reserved region; the reader applies the byte order.
  {
    onegen::Frame swapMeta;
    swapMeta.width = 2;
    swapMeta.height = 2;
    swapMeta.stride = 6;
    swapMeta.pixel_format = 0x01100007;
    swapMeta.pixel_endianness = 2;
    RecordingContextSource swapSource;
    GraphicsFrameBuilder builder(swapSource);
    std::uint8_t* const swapPtr = builder.reserve(16U);
    assert(swapPtr != nullptr);
    const std::array<std::uint8_t, 12> raw{1, 2, 3, 4, 9, 9, 5, 6, 7, 8, 9, 9};
    std::copy(raw.begin(), raw.end(), swapPtr);
    const auto reported = reportFixture(swapMeta);
    assert(oneGenNeedsOnlyItsBytes(reported, {swapPtr, raw.size()}));
    const auto result = convertInBuilder(builder, reported, {swapPtr, raw.size()});
    assert(result.frame && result.anomalies.total() == 0U);
    const auto& frame = *result.frame;
    assert(frame.hasImage());
    assert(sourceComponent(frame, 0).payload.partBytes.front().data() == swapPtr);
    assert(sourceComponent(frame, 0).payload.partBytes.front().size() == raw.size());
    assert(std::equal(raw.begin(), raw.end(), swapPtr));
    assert(bytesEqual(sourceComponent(frame, 0).payload.partBytes.front(),
                      std::vector<std::uint8_t>(raw.begin(), raw.end())));
    const auto ref = imageChannel(frame, 0U, 0U);
    assert(storedValue(frame, ref, 0, 0) == 0x0102);
    assert(storedValue(frame, ref, 1, 0) == 0x0304);
    assert(storedValue(frame, ref, 0, 1) == 0x0506);
    assert(storedValue(frame, ref, 1, 1) == 0x0708);
    assert(swapSource.allocations == 1U);
  }

  // Normal little-endian PFNC Mono14p remains a direct image without a copy.
  {
    onegen::Frame meta;
    meta.width = 4;
    meta.height = 1;
    meta.stride = 7;
    meta.pixel_format = 0x010e0104;
    meta.pixel_endianness = 1;
    RecordingContextSource directSource;
    GraphicsFrameBuilder builder(directSource);
    auto* const bytes = builder.reserve(16U);
    assert(bytes != nullptr);
    const std::array<std::uint8_t, 7> values{1, 2, 3, 4, 5, 6, 7};
    std::copy(values.begin(), values.end(), bytes);
    meta.payload.assign(values.begin(), values.end());
    const auto reported = reportFixture(meta);
    assert(oneGenNeedsOnlyItsBytes(reported, {bytes, values.size()}));
    const auto imageFrame = convertInBuilder(builder, reported, {bytes, values.size()});
    assert(imageFrame.frame && imageFrame.frame->hasImage() && imageFrame.anomalies.total() == 0U);
    assert(sourceComponent(*imageFrame.frame, 0).payload.partBytes.front().data() == bytes);
    assert(sourceComponent(*imageFrame.frame, 0).payload.partBytes.front().size() == values.size());
    assert(imageFrame.frame->read(imageChannel(*imageFrame.frame, 0U, 0U)).channel().bits == 14U);
    for (unsigned column = 0; column < 4U; ++column)
      assert(storedValue(*imageFrame.frame, imageChannel(*imageFrame.frame, 0U, 0U), int(column), 0)
          == expectedSamplesAtBit(meta.payload, 0U, 7U, 14U, 4U, column));
    assert(directSource.allocations == 1U);
  }

  // A packed receipt with fewer bytes than its declared width keeps its bytes and declares the missing samples.
  {
    onegen::Frame packedMeta;
    packedMeta.width = 64;
    packedMeta.height = 1;
    packedMeta.pixel_format = 0x010a0046;
    packedMeta.pixel_endianness = 2;
    RecordingContextSource packedSource;
    GraphicsFrameBuilder builder(packedSource);
    std::uint8_t* const packedPtr = builder.reserve(16U);
    assert(packedPtr != nullptr);
    std::fill_n(packedPtr, 16U, 0x37U);
    const auto reported = reportFixture(packedMeta);
    assert(oneGenNeedsOnlyItsBytes(reported, {packedPtr, 16U}));
    const auto packedFrame = convertInBuilder(builder, reported, {packedPtr, 16U});
    assert(packedFrame.frame && packedFrame.frame->sourceComponents().size() == 1U);
    const auto& result = *packedFrame.frame;
    assert(packedFrame.anomalies.count(OneGenAnomaly::MissingBytes) == 1U);
    assert(bytesEqual(sourceComponent(result, 0).payload.partBytes.front(),
                      std::vector<std::uint8_t>(16U, 0x37U)));
    assert(std::all_of(packedPtr, packedPtr + 16U, [](auto value) { return value == 0x37U; }));
    assert(sourceComponent(result, 0).payload.partBytes.front().data() == packedPtr);
    assert(result.hasImage() && result.images().front().payload.width == 64);
    assert(storedValue(result, imageChannel(result, 0U, 0U), 0, 0) == 823);
    assert(!stored(result, imageChannel(result, 0U, 0U), 63, 0).has_value());
    assert(packedSource.allocations == 1U);
  }

  // A receipt with narrow rows keeps its original bytes and reports ShortRows.
  {
    onegen::Frame badDirect;
    badDirect.width = 2;
    badDirect.height = 2;
    badDirect.stride = 1;
    badDirect.pixel_format = 0x01080001;
    RecordingContextSource local;
    GraphicsFrameBuilder builder(local);
    std::uint8_t* const badPtr = builder.reserve(16U);
    assert(badPtr != nullptr);
    std::fill_n(badPtr, 4U, 0x21U);
    const auto reported = reportFixture(badDirect);
    assert(oneGenNeedsOnlyItsBytes(reported, {badPtr, 4U}));
    const auto result = convertInBuilder(builder, reported, {badPtr, 4U});
    assert(result.frame && result.frame->hasSourceComponents());
    assert(!result.frame->hasImage());
    assert(result.anomalies.total() == 1U && result.anomalies.count(OneGenAnomaly::ShortRows) == 1U);
    assert(sourceComponent(*result.frame, 0).payload.partBytes.front().data() == badPtr);
    assert(bytesEqual(sourceComponent(*result.frame, 0).payload.partBytes.front(),
                      std::vector<std::uint8_t>(4U, 0x21U)));
    assert(result.frame->read(GraphicsChannelRef{"source.0", 0U}).problem() != nullptr);
    assert(local.allocations == 1U);
  }
}

void multipleImagesAndFormats()
{
  onegen::Frame multipleImages;
  onegen::Frame::Part imagePart;
  imagePart.width = 2; imagePart.height = 2; imagePart.stride = 2;
  imagePart.data_type = 1; imagePart.data_format = 0x01080001;
  imagePart.payload = {1, 2, 3, 4};
  multipleImages.parts = {imagePart, imagePart, imagePart};
  RecordingContextSource localSource;
  const auto labeled = convertOwned(reportFixture(multipleImages), localSource);
  assert(labeled.frame && labeled.frame->images().size() == 3);
  for (std::size_t i = 0; i < 3; ++i) {
    assert(labeled.frame->images()[i].descriptor.displayName == "Image " + std::to_string(i + 1));
    assert(labeled.frame->images()[i].descriptor.id == "image.0:0." + std::to_string(i));
    assert(labeled.frame->images()[i].descriptor.groupId == "0:0:w2:h2");
    assert(labeled.frame->images()[i].payload.channels[0].componentId == "source." + std::to_string(i));
    assert(storedValue(*labeled.frame, labeled.frame->images()[i].payload.channels[0], 1, 1) == 4);
  }
  assert(labeled.anomalies.total() == 0U);

  multipleImages.parts[0].purpose_id = 1;
  multipleImages.parts[1].purpose_id = 65281;
  multipleImages.parts[2].purpose_id = 5;
  multipleImages.components = {{1, "Intensity"}, {65281, "Phase"}, {5, "Reflectance"}};
  const auto named = convertOwned(reportFixture(multipleImages), localSource);
  assert(named.frame && named.frame->images()[0].descriptor.displayName == "Intensity");
  assert(named.frame->images()[1].descriptor.displayName == "Phase");
  assert(named.frame->images()[2].descriptor.displayName == "Reflectance");
  multipleImages.components.push_back({1, "Ambiguous"});
  const auto ambiguousNames = convertOwned(reportFixture(multipleImages), localSource);
  assert(ambiguousNames.frame && ambiguousNames.frame->images()[0].descriptor.displayName == "Image 1");
  assert(ambiguousNames.frame->images()[1].descriptor.displayName == "Phase");
  // The builder takes one memory block per frame, so the second allocation is never needed.
  {
    multipleImages.components.clear();
    FailingNthAllocationContextSource failSecond(2U);
    const auto partial = convertOwned(reportFixture(multipleImages), failSecond);
    assert(partial.frame && partial.frame->images().size() == 3U);
    assert(partial.rejection.empty());
  }
  multipleImages.components.clear();
  multipleImages.parts.resize(1);
  const auto singleImage = convertOwned(reportFixture(multipleImages), localSource);
  assert(singleImage.frame && singleImage.frame->images().front().descriptor.displayName == "Image");

  onegen::Frame source;
  source.width = 4;
  source.height = 1;
  source.stride = 8;
  source.frame_id = 42;
  source.frame_id_present = true;
  source.pixel_format = 0x0110000d;
  source.payload.resize(8);
  const auto bayer = convertOwned(reportFixture(source), localSource);
  assert(bayer.frame && bayer.frame->images().front().payload.width == 4);
  assert(bayer.frame->read(imageChannel(*bayer.frame, 0U, 0U)).channel().bits == 10U);
  assert(bayer.frame->metadata().frameId == "42" && bayer.frame->metadata().frameIndex == 42U);
  // Zero is a frame number like any other; without one from the device none is made up.
  source.frame_id = 0;
  const auto numberZero = convertOwned(reportFixture(source), localSource);
  assert(numberZero.frame && numberZero.frame->metadata().frameId == "0"
      && numberZero.frame->metadata().frameIndex == 0U);
  source.frame_id_present = false;
  source.frame_id = 42;
  const auto unnumbered = convertOwned(reportFixture(source), localSource);
  assert(unnumbered.frame && unnumbered.frame->metadata().frameId.empty()
      && unnumbered.frame->metadata().frameIndex == GraphicsFrameMetadata{}.frameIndex);
  source.frame_id_present = true;

  source.stride = 5;
  source.pixel_format = 0x010a0046;
  source.payload.resize(5);
  const auto packed = convertOwned(reportFixture(source), localSource);
  assert(packed.frame && packed.frame->hasImage());
  assert(packed.frame->read(imageChannel(*packed.frame, 0U, 0U)).channel().bits == 10U);
  assert(packed.frame->read(imageChannel(*packed.frame, 0U, 0U)).channel().role == GraphicsChannelRole::Mono);

  source.pixel_format = 0x010e0104; // PFNC Mono14p.
  const std::array<std::uint8_t, 7> mono14Bytes{1, 2, 3, 4, 5, 6, 7};
  for (const auto width : {4U, 3U}) {
    source.width = width;
    source.stride = (width * 14U + 7U) / 8U;
    source.payload.assign(mono14Bytes.begin(), mono14Bytes.begin() + static_cast<std::ptrdiff_t>(source.stride));
    const auto packed14 = convertOwned(reportFixture(source), localSource);
    assert(packed14.frame && packed14.frame->hasImage() && packed14.anomalies.total() == 0U);
    const auto ref = imageChannel(*packed14.frame, 0U, 0U);
    assert(packed14.frame->read(ref).channel().bits == 14U);
    assert(packed14.frame->images().front().payload.width == static_cast<int>(width));
    assert(packed14.frame->images().front().payload.height == 1);
    for (unsigned column = 0; column < width; ++column)
      assert(storedValue(*packed14.frame, ref, int(column), 0)
          == expectedSamplesAtBit(source.payload, 0U, source.stride, 14U, width, column));
  }

  source.width = 2;
  source.stride = 12;
  source.pixel_format = 0x02300018;
  source.payload.resize(12);
  const auto rgb10 = convertOwned(reportFixture(source), localSource);
  assert(rgb10.frame && rgb10.frame->hasImage());
  assert(activeChannelCount(rgb10.frame->images().front().payload) == 3U);
  {
    const auto& img = rgb10.frame->images().front().payload;
    assert(rgb10.frame->read(img.channels[0]).channel().role == GraphicsChannelRole::Red);
    assert(rgb10.frame->read(img.channels[1]).channel().role == GraphicsChannelRole::Green);
    assert(rgb10.frame->read(img.channels[2]).channel().role == GraphicsChannelRole::Blue);
    for (std::size_t c = 0; c < 3U; ++c)
      assert(rgb10.frame->read(img.channels[c]).channel().bits == 10U);
  }

  source.width = 4;
  source.stride = 8;
  source.pixel_format = 0x02100032;
  source.payload.resize(8);
  const auto yuv = convertOwned(reportFixture(source), localSource);
  assert(yuv.frame && yuv.frame->hasImage());
  assert(activeChannelCount(yuv.frame->images().front().payload) == 3U);
  for (std::size_t c = 0; c < 3U; ++c)
    assert(yuv.frame->read(yuv.frame->images().front().payload.channels[c]).channel().bits == 8U);
  {
    // YUYV bytes for width 4 are {1,2,3,4,5,6,0,0}.
    const auto& channels = yuv.frame->images().front().payload.channels;
    assert(yuv.frame->read(channels[0]).channel().role == GraphicsChannelRole::Luma);
    assert(yuv.frame->read(channels[1]).channel().role == GraphicsChannelRole::ChromaBlue);
    assert(yuv.frame->read(channels[2]).channel().role == GraphicsChannelRole::ChromaRed);
    assert(storedValue(*yuv.frame, channels[0], 0, 0) == 1.0);
    assert(storedValue(*yuv.frame, channels[0], 1, 0) == 3.0);
    assert(storedValue(*yuv.frame, channels[0], 2, 0) == 5.0);
    assert(storedValue(*yuv.frame, channels[0], 3, 0) == 0.0);
    assert(storedValue(*yuv.frame, channels[1], 0, 0) == 2.0);
    assert(storedValue(*yuv.frame, channels[1], 2, 0) == 6.0);
    assert(storedValue(*yuv.frame, channels[2], 0, 0) == 4.0);
    assert(storedValue(*yuv.frame, channels[2], 2, 0) == 0.0);
  }

  source.pixel_format = 0x010c0fff;
  {
    const auto unknown = convertOwned(reportFixture(source), localSource);
    assert(unknown.frame && !unknown.frame->hasImage() && unknown.frame->sourceComponents().size() == 1U);
    assert(bytesEqual(sourceComponent(*unknown.frame, 0).payload.partBytes.front(), source.payload));
    assert(unknown.anomalies.total() == 1U
        && unknown.anomalies.count(OneGenAnomaly::UnknownFormat) == 1U);
  }

  source.pixel_format = 0;
  {
    const auto unknown = convertOwned(reportFixture(source), localSource);
    assert(unknown.frame && !unknown.frame->hasImage() && unknown.frame->sourceComponents().size() == 1U);
    assert(bytesEqual(sourceComponent(*unknown.frame, 0).payload.partBytes.front(), source.payload));
    assert(sourceComponent(*unknown.frame, 0).payload.layout.format
        && sourceComponent(*unknown.frame, 0).payload.layout.format->code == 0U);
    assert(unknown.anomalies.count(OneGenAnomaly::UnknownFormat) == 1U);
  }

  {
    onegen::Frame jpeg;
    jpeg.payload_type = 5U;
    jpeg.width = 640;
    jpeg.height = 480;
    jpeg.reported_layout.width = jpeg.width;
    jpeg.reported_layout.height = jpeg.height;
    jpeg.payload.assign(GraphicsJpegSourceFixture::bytes.begin(), GraphicsJpegSourceFixture::bytes.end());
    const auto decoded = convertOwned(jpeg, localSource);
    assert(decoded.frame && decoded.frame->hasImage());
    assert(decoded.frame->images().front().payload.width == 640
        && decoded.frame->images().front().payload.height == 480);
    assert(decoded.anomalies.total() == 0U);
  }

  // Words follow the byte order of the producer; the stored bytes are never swapped.
  onegen::Frame words;
  words.width = 2;
  words.height = 1;
  words.stride = 4;
  words.pixel_format = 0x01100007;
  words.payload = {1, 2, 3, 4};
  words.pixel_endianness = 2;
  const auto bigEndian = convertOwned(reportFixture(words), localSource);
  assert(bigEndian.frame && bigEndian.frame->hasImage());
  {
    const auto ref = imageChannel(*bigEndian.frame, 0U, 0U);
    assert(storedValue(*bigEndian.frame, ref, 0, 0) == 0x0102);
    assert(storedValue(*bigEndian.frame, ref, 1, 0) == 0x0304);
    assert(sourceComponent(*bigEndian.frame, 0).payload.layout.parts.front().byteOrder
        == GraphicsSampleByteOrder::BigEndian);
    assert(bytesEqual(sourceComponent(*bigEndian.frame, 0).payload.partBytes.front(), words.payload));
  }
  assert(!assumesOrder(bigEndian.frame->images().front().descriptor.capture));
  assert(!assumesOrder(sourceComponent(*bigEndian.frame, 0).descriptor.capture));
  words.pixel_endianness = 0;
  RecordingContextSource copyStorage;
  const auto copied = convertOwned(reportFixture(words), copyStorage);
  assert(copied.frame && copied.frame->hasImage());
  assert(assumesOrder(copied.frame->images().front().descriptor.capture));
  assert(assumesOrder(sourceComponent(*copied.frame, 0).descriptor.capture));
  assert(copyStorage.calls == 1 && copyStorage.allocations == 1 && copyStorage.buffers.size() == 1);
  assert(sourceComponent(*copied.frame, 0).payload.partBytes.front().data() == copyStorage.buffers.front());
  assert(copyStorage.sizes.front() == words.payload.size()
      && std::equal(words.payload.begin(), words.payload.end(), copyStorage.buffers.front()));
  assert(storedValue(*copied.frame, imageChannel(*copied.frame, 0U, 0U), 0, 0) == 0x0201);
  assert(storedValue(*copied.frame, imageChannel(*copied.frame, 0U, 0U), 1, 0) == 0x0403);

  RecordingContextSource swapStorage;
  words.pixel_endianness = 2;
  const auto swappedIntoStorage = convertOwned(reportFixture(words), swapStorage);
  assert(swappedIntoStorage.frame && swappedIntoStorage.frame->hasImage());
  assert(swapStorage.calls == 1 && swapStorage.buffers.size() == 1);
  const auto& sourceBytes = sourceComponent(*swappedIntoStorage.frame, 0).payload.partBytes.front();
  assert(bytesEqual(sourceBytes, words.payload));
  assert(sourceBytes.data() == swapStorage.buffers.front());
  assert(storedValue(*swappedIntoStorage.frame, imageChannel(*swappedIntoStorage.frame, 0U, 0U), 0, 0) == 0x0102);
  assert(storedValue(*swappedIntoStorage.frame, imageChannel(*swappedIntoStorage.frame, 0U, 0U), 1, 0) == 0x0304);
  words.pixel_endianness = 0;

  // BiColor with odd width is original-only.
  onegen::Frame wordSource;
  wordSource.width = 1;
  wordSource.height = 1;
  wordSource.stride = 4;
  wordSource.pixel_format = 0x022000a7;
  wordSource.pixel_endianness = 2;
  wordSource.payload = {1, 2, 3, 4};
  RecordingContextSource wordStorage;
  const auto wordSwapped = convertOwned(reportFixture(wordSource), wordStorage);
  assert(wordSwapped.frame && !wordSwapped.frame->hasImage());
  assert(wordSwapped.anomalies.count(OneGenAnomaly::UnknownFormat) == 1U);
  assert(bytesEqual(sourceComponent(*wordSwapped.frame, 0).payload.partBytes.front(), wordSource.payload));

  RefusingContextSource refusedClass(GraphicsFrameError::ClassRefused);
  onegen::Frame validMono;
  validMono.width = 2;
  validMono.height = 2;
  validMono.stride = 2;
  validMono.pixel_format = 0x01080001;
  validMono.payload = {1, 2, 3, 4};
  const auto dropped = convertOwned(reportFixture(validMono), refusedClass);
  assert(!dropped.frame && dropped.error == GraphicsFrameError::ClassRefused);
  assert(dropped.rejection.empty());

  // Images of a multipart payload that got no memory are no payload without data.
  onegen::Frame imageParts;
  onegen::Frame::Part part;
  part.width = 2; part.height = 2; part.stride = 2;
  part.data_type = 1; part.data_format = 0x01080001;
  part.payload = {1, 2, 3, 4};
  reportFixturePart(part);
  imageParts.parts = {part};
  const auto droppedParts = convertOwned(reportFixture(imageParts), refusedClass);
  assert(!droppedParts.frame && droppedParts.error == GraphicsFrameError::ClassRefused);
  assert(droppedParts.rejection.empty());
}

void strideByteOrderAndPayloadCases()
{
  onegen::Frame mono16;
  mono16.width = 4;
  mono16.height = 2;
  mono16.stride = 7;
  mono16.pixel_format = 0x01100007;
  mono16.payload.resize(16);
  RecordingContextSource invalidPlanSource;
  const auto narrowStride = convertOwned(reportFixture(mono16), invalidPlanSource);
  assert(narrowStride.frame && !narrowStride.frame->hasImage());
  assert(invalidPlanSource.calls == 1);
  assert(narrowStride.anomalies.count(OneGenAnomaly::ShortRows) == 1U);
  assert(narrowStride.anomalies.total() == 1U);
  assert(bytesEqual(sourceComponent(*narrowStride.frame, 0).payload.partBytes.front(), mono16.payload));

  mono16.stride = 8;
  mono16.payload.assign(15, 0xff);
  const auto shortFrame = convertOwned(reportFixture(mono16), invalidPlanSource);
  assert(shortFrame.frame && shortFrame.frame->hasImage());
  assert(invalidPlanSource.calls == 2);
  assert(shortFrame.anomalies.total() == 1U
      && shortFrame.anomalies.count(OneGenAnomaly::MissingBytes) == 1U);
  assert(sourceComponent(*shortFrame.frame, 0).payload.partBytes.front().size() == 15U);
  assert(bytesEqual(sourceComponent(*shortFrame.frame, 0).payload.partBytes.front(), mono16.payload));
  {
    const auto ref = imageChannel(*shortFrame.frame, 0U, 0U);
    assert(storedValue(*shortFrame.frame, ref, 0, 0) == 0xffff);
    assert(storedValue(*shortFrame.frame, ref, 0, 1) == 0xffff);
    assert(!stored(*shortFrame.frame, ref, 3, 1).has_value());
  }
  mono16.payload.resize(16);
  RefusingContextSource refuse(GraphicsFrameError::NoReadyCredit);
  const auto refused = convertOwned(reportFixture(mono16), refuse);
  assert(!refused.frame && refused.error == GraphicsFrameError::NoReadyCredit);
  assert(refused.rejection.empty());
  mono16.stride = 0;
  const auto implicitStride = convertOwned(reportFixture(mono16), invalidPlanSource);
  assert(implicitStride.frame && implicitStride.frame->hasImage() && implicitStride.anomalies.total() == 0U);
  assert(storedValue(*implicitStride.frame, imageChannel(*implicitStride.frame, 0U, 0U), 0, 0) == 0xffff);

  onegen::Frame payloadCase;
  payloadCase.width = 2;
  payloadCase.height = 2;
  payloadCase.stride = 2;
  payloadCase.pixel_format = 0x01080001;
  payloadCase.payload = {1, 2, 3, 4};
  payloadCase.payload_type = 8;
  const auto unknownPayload = convertOwned(reportFixture(payloadCase), invalidPlanSource);
  assert(unknownPayload.frame && unknownPayload.frame->hasImage());
  assert(unknownPayload.anomalies.count(OneGenAnomaly::UnknownPayload) == 1U);
  payloadCase.payload_type = 4;
  payloadCase.buffer_info.image_present = false;
  const auto noImage = convertOwned(reportFixture(payloadCase), invalidPlanSource);
  assert(!noImage.frame && noImage.rejection.find("no image") != std::string::npos);
  assert(noImage.anomalies.count(OneGenAnomaly::NoImage) == 1U);
  payloadCase.buffer_info.image_present = true;
  const auto imagePresent = convertOwned(reportFixture(payloadCase), invalidPlanSource);
  assert(imagePresent.frame && imagePresent.frame->hasImage() && imagePresent.anomalies.total() == 0U);
  payloadCase.payload_type = 2;
  const auto otherPayload = convertOwned(reportFixture(payloadCase), invalidPlanSource);
  assert(otherPayload.frame && otherPayload.frame->hasImage());
  assert(otherPayload.anomalies.count(OneGenAnomaly::UnknownPayload) == 1U);
  payloadCase.payload_type = 0;
  const auto plainPayload = convertOwned(reportFixture(payloadCase), invalidPlanSource);
  assert(plainPayload.frame && plainPayload.frame->hasImage() && plainPayload.anomalies.total() == 0U);
}

void multipartGridIdentityUsesReportedFacts()
{
  onegen::Frame f;
  f.scan3d_geometry.emplace();
  f.scan3d_geometry->output_mode = "CalibratedC";
  f.scan3d_geometry->distance_unit = "Millimeter";
  onegen::Frame::Part c;
  c.width = 2; c.height = 2; c.stride = 4;
  c.data_type = 5; c.data_format = 0x011000b8;
  c.payload = {1,0,2,0,3,0,4,0};
  auto confidence = c;
  confidence.data_type = 9; confidence.data_format = 0x010800c6; confidence.stride = 2;
  confidence.payload = {10,20,30,40};
  f.parts = {c, confidence};
  f = reportFixture(std::move(f));
  f.parts[0].reported_layout.x_offset = 0U; f.parts[0].reported_layout.y_offset = 0U;
  f.parts[1].reported_layout.x_offset = 0U; f.parts[1].reported_layout.y_offset = 0U;
  const auto check = [](const onegen::Frame& frame, bool associated) {
    RecordingContextSource source;
    const auto result = convertOwned(frame, source);
    assert(result.frame && result.frame->sourceComponents().size() == 2 && result.frame->hasRangeFrame());
    const auto& range = result.frame->ranges().front().payload;
    assert(static_cast<bool>(range.confidence) == associated);
    assert(result.frame->sourceComponents()[0].descriptor.groupId ==
        result.frame->sourceComponents()[1].descriptor.groupId || !associated);
    if (associated) {
      assert(physicalValue(*result.frame, range.confidence, 1, 1) == 40.0);
    } else {
      assert(result.frame->images().size() == 1);
      assert(result.frame->sourceComponents()[0].descriptor.groupId != result.frame->sourceComponents()[1].descriptor.groupId);
    }
    for (std::size_t index=0; index < frame.parts.size(); ++index) {
      const auto& part = result.frame->sourceComponents()[index].payload;
      assert(bytesEqual(part.partBytes.front(), frame.parts[index].payload));
      assert(part.layout.source.sourceId == frame.parts[index].reported_layout.source_id);
      assert(part.layout.source.regionId == frame.parts[index].reported_layout.region_id);
      assert(part.layout.parts[0].source.reportedXOffset == frame.parts[index].reported_layout.x_offset);
    }
  };
  check(f, true); // genuine source zero, region zero, reported AOI origin
  auto missingSource = f;
  missingSource.parts[1].reported_layout.source_id.reset();
  check(missingSource, false);
  auto missingRegion = f;
  missingRegion.parts[1].reported_layout.region_id.reset();
  check(missingRegion, false);
  auto shifted = f;
  shifted.parts[1].reported_layout.x_offset = 2U;
  check(shifted, false);
  auto unknownOffset = f;
  unknownOffset.parts[1].reported_layout.x_offset.reset();
  check(unknownOffset, false);
  auto noRegions = f;
  for (auto& part : noRegions.parts) part.reported_layout.region_id.reset();
  check(noRegions, true); // matching reported source + complete AOI offsets
  noRegions.parts[1].reported_layout.x_offset = 2U;
  check(noRegions, false);
  auto unknownIds = f;
  for (auto& part : unknownIds.parts) {
    part.reported_layout.source_id.reset(); part.reported_layout.region_id.reset();
    part.reported_layout.x_offset.reset(); part.reported_layout.y_offset.reset();
  }
  check(unknownIds, false); // no producer guarantee of single-source input
  auto knownRegion = f;
  for (auto& part : knownRegion.parts) {
    part.reported_layout.x_offset.reset(); part.reported_layout.y_offset.reset();
  }
  check(knownRegion, true); // same region definition guarantees matching offset/size

  // A same-source, same-origin AOI of another size is not a viewer cohort member,
  // even if its pixels remain independently readable. Group IDs are not resource IDs.
  auto multi = f;
  auto mono = confidence; mono.data_type=1; mono.data_format=0x01080001;
  multi.parts.push_back(mono);
  multi = reportFixture(std::move(multi));
  for (auto& part : multi.parts) {
    part.reported_layout.region_id.reset();
    part.reported_layout.x_offset=0U;part.reported_layout.y_offset=0U;
  }
  RecordingContextSource multiSource;
  const auto positive=convertOwned(multi,multiSource);
  assert(positive.frame && positive.frame->sourceComponents().size()==3 && positive.frame->images().size()==1);
  assert(positive.frame->ranges()[0].payload.intensity && positive.frame->ranges()[0].payload.confidence);
  const auto rangeGroup=positive.frame->ranges()[0].descriptor.groupId;
  const auto rangeId=positive.frame->ranges()[0].descriptor.id;
  assert(positive.frame->images()[0].descriptor.groupId==rangeGroup);
  const auto monoId=positive.frame->images()[0].descriptor.id;
  for (const auto i : {1U,2U}) {
    auto& part=multi.parts[i];
    part.width=4;part.stride=4;part.payload={5,6,7,8,9,10,11,12};
    part.reported_layout.width=4U;
  }
  const auto mismatched=convertOwned(multi,multiSource);
  assert(mismatched.frame && mismatched.frame->sourceComponents().size()==3 && mismatched.frame->images().size()==2);
  assert(!mismatched.frame->ranges()[0].payload.intensity && !mismatched.frame->ranges()[0].payload.confidence);
  assert(mismatched.frame->ranges()[0].descriptor.groupId==rangeGroup
      && mismatched.frame->ranges()[0].descriptor.id==rangeId);
  assert(mismatched.frame->images()[0].descriptor.id==monoId);
  for (const auto& image : mismatched.frame->images())
    assert(image.descriptor.groupId!=rangeGroup);
  assert(mismatched.frame->images()[0].descriptor.groupId==mismatched.frame->images()[1].descriptor.groupId);
  for (std::size_t i=0;i<3;++i)
    assert(bytesEqual(mismatched.frame->sourceComponents()[i].payload.partBytes.front(),multi.parts[i].payload));


  // Separate A/B/C parts use the same evidence gate, not the numeric zero fallback.
  auto a = c, b = c;
  a.data_format = 0x011000b6; b.data_format = 0x011000b7;
  f.parts = {a,b,c}; f.scan3d_geometry->output_mode = "CalibratedABC_Grid";
  f = reportFixture(std::move(f));
  for (auto& part : f.parts) { part.reported_layout.x_offset = 0U; part.reported_layout.y_offset = 0U; }
  RecordingContextSource source;
  const auto assemble = [&](const onegen::Frame& frame, bool expected) {
    const auto result = convertOwned(frame, source);
    assert(result.frame && result.frame->sourceComponents().size() == 3 && result.frame->ranges().size() == 1);
    const auto& range = result.frame->ranges().front().payload;
    assert((range.xyCoordinateMode == RangeFrameXYCoordinateMode::ExplicitXY) == expected);
    assert(physicalValue(*result.frame,range.z,1,1)==4.0);
    for (std::size_t i=0;i<3;++i)
      assert(bytesEqual(result.frame->sourceComponents()[i].payload.partBytes.front(),frame.parts[i].payload));
  };
  assemble(f,true);
  auto missingB = f; missingB.parts[1].reported_layout.source_id.reset();
  assemble(missingB,false);
  auto differentC = f; differentC.parts[2].reported_layout.x_offset=2;
  assemble(differentC,false);

  // A purpose ID may be absent even though its fitted fallback is zero.
  auto unreportedPurpose = confidence;
  unreportedPurpose.data_type=1;unreportedPurpose.data_format=0x01080001;
  onegen::Frame named;
  named.parts={unreportedPurpose};named.components={{0,"Incorrect inferred label"}};
  named=reportFixture(std::move(named));
  named.parts[0].reported_layout.purpose_id.reset();
  const auto result=convertOwned(named,source);
  assert(result.frame && result.frame->images().front().descriptor.displayName=="Image");
}

void multipartAuxiliaryUsesReportedPurpose()
{
  onegen::Frame f;
  f.scan3d_geometry.emplace();
  f.scan3d_geometry->output_mode = "CalibratedC";
  f.scan3d_geometry->distance_unit = "Millimeter";
  onegen::Frame::Part range;
  range.width = 2; range.height = 2; range.stride = 4;
  range.data_type = 5; range.data_format = 0x011000b8;
  range.payload = {1,0,2,0,3,0,4,0}; range.purpose_id = 4;
  auto mono = range;
  mono.data_type = 1; mono.data_format = 0x01080001; mono.stride = 2;
  mono.payload = {20,20,20,20}; mono.purpose_id = 1;
  auto reflectance = mono;
  reflectance.purpose_id = 5; reflectance.payload = {90,90,90,90};
  auto infrared = mono;
  infrared.purpose_id = 2; infrared.payload = {80,80,80,80};
  auto confidence = mono;
  confidence.data_type = 9; confidence.data_format = 0x010800c6;
  confidence.purpose_id = 6; confidence.payload = {42,42,42,42};
  f.components = {{1,"Intensity"},{5,"Reflectance"},{2,"Infrared"},{6,"Confidence"}};
  const auto check = [&](onegen::Frame frame, std::optional<double> value,
                         std::optional<double> confidenceValue, bool absent = false) {
    frame = reportFixture(std::move(frame));
    if (absent) frame.parts.back().reported_layout.purpose_id.reset();
    RecordingContextSource allocator;
    const auto result = convertOwned(frame, allocator);
    assert(result.frame && result.frame->hasRangeFrame());
    const auto& output = result.frame->ranges().front().payload;
    assert(static_cast<bool>(output.intensity) == value.has_value());
    assert(static_cast<bool>(output.confidence) == confidenceValue.has_value());
    if (value) assert(physicalValue(*result.frame, output.intensity, 0, 0) == *value);
    if (confidenceValue) assert(physicalValue(*result.frame, output.confidence, 0, 0) == *confidenceValue);
    assert(result.frame->sourceComponents().size() == frame.parts.size());
    for (std::size_t i = 0; i < frame.parts.size(); ++i) {
      assert(bytesEqual(sourceComponent(*result.frame, i).payload.partBytes.front(), frame.parts[i].payload));
      assert(sourceComponent(*result.frame, i).payload.layout.source.purposeId == frame.parts[i].reported_layout.purpose_id);
      if (frame.parts[i].data_type == 1 && frame.parts[i].reported_layout.purpose_id != 6U) {
        const auto sourceId = sourceComponent(*result.frame, i).descriptor.id;
        assert(std::any_of(result.frame->images().begin(), result.frame->images().end(),
            [&](const auto& image) { return image.payload.channels.front().componentId == sourceId; }));
      }
    }
  };
  f.parts = {range, mono, reflectance, confidence}; check(f,20,42);
  f.parts = {range, reflectance, mono, confidence}; check(f,20,42);
  f.parts = {range, mono, infrared}; check(f,20,{});
  f.parts = {range, reflectance}; check(f,90,{});
  auto rgb = mono;
  rgb.data_format = 0x02180014; rgb.stride = 6; rgb.purpose_id = 7;
  rgb.payload = {1,2,3,4,5,6,7,8,9,10,11,12};
  f.parts = {range, reflectance, rgb}; check(f,90,{});
  f.parts = {range, rgb, reflectance}; check(f,90,{});
  f.parts = {range, infrared}; check(f,{},{});
  f.parts = {range, mono, mono}; check(f,{},{});
  auto otherConfidence = confidence; otherConfidence.payload = {17,17,17,17};
  f.parts = {range, confidence, otherConfidence}; check(f,{},{});
  f.parts = {range, otherConfidence, confidence}; check(f,{},{});
  auto monoConfidence = mono; monoConfidence.purpose_id = 6;
  f.parts = {range, monoConfidence, mono}; check(f,20,20);
  auto contradictory = confidence; contradictory.purpose_id = 1;
  f.parts = {range, contradictory, reflectance}; check(f,{},{});
  f.parts = {range, mono, reflectance}; check(f,20,{},true);
  f.parts = {range, mono}; check(f,20,{},true);
  f.parts = {range, infrared, mono}; check(f,{},{},true);
  f.parts = {range, mono, reflectance}; f.components.clear(); check(f,20,{});
  f.components = {{1,"Infrared"},{5,"Intensity"}};
  check(f,90,{}); // explicit older/custom producer mapping, independent of numeric convention
  f.components = {{1,"Intensity"},{1,"Ambiguous"},{5,"Reflectance"}};
  check(f,{},{});
  f.components = {{1,"Intensity"},{5,"Reflectance"}};
  f.parts[1].payload.clear();
  auto missing = reportFixture(f);
  RecordingContextSource allocator;
  const auto result = convertOwned(missing, allocator);
  assert(result.frame && !result.frame->ranges().front().payload.intensity);
  assert(result.frame->images().size() == 1U);
  // No established channel layout is not evidence of a nonscalar image.
  auto unknown = mono;
  unknown.data_format = 0x0108ffff; unknown.purpose_id = 0;
  f.parts = {range, reflectance, unknown};
  for (bool received : {true, false}) {
    if (!received) f.parts.back().payload.clear();
    const auto uncertain = convertOwned(reportFixture(f), allocator);
    assert(uncertain.frame && !uncertain.frame->ranges().front().payload.intensity);
    assert(uncertain.frame->images().size() == 1U);
    if (received) assert(bytesEqual(sourceComponent(*uncertain.frame, 2).payload.partBytes.front(), unknown.payload));
  }
}

void multipartRangesAndIncompleteCases()
{
  onegen::Frame multipart;
  multipart.frame_id = 77;
  multipart.frame_id_present = true;
  multipart.scan3d_geometry.emplace();
  multipart.scan3d_geometry->scale = {1.0, 1.0, 0.5};
  multipart.scan3d_geometry->offset = {0.0, 0.0, -1.0};
  multipart.scan3d_geometry->distance_unit = "Millimeter";
  onegen::Frame::Part xyz;
  xyz.width = 2;
  xyz.height = 1;
  xyz.stride = 24;
  xyz.data_type = 5;
  xyz.data_format = 0x026000c0;
  const float points[] = {1.0F, 2.0F, 6.0F, 4.0F, 5.0F, 8.0F};
  xyz.payload.resize(sizeof(points));
  std::memcpy(xyz.payload.data(), points, sizeof(points));
  multipart.parts.push_back(xyz);

  onegen::Frame::Part confidence;
  confidence.width = 2;
  confidence.height = 1;
  confidence.stride = 2;
  confidence.data_type = 9;
  confidence.data_format = 0x010800c6;
  confidence.payload = {10, 20};
  multipart.parts.push_back(confidence);

  RecordingContextSource localSource;
  const auto scene = convertOwned(reportFixture(multipart), localSource);
  assert(scene.frame && scene.frame->hasRangeFrame());
  assert(scene.frame->ranges().front().payload.xyCoordinateMode == RangeFrameXYCoordinateMode::ExplicitXY);
  assert(scene.frame->ranges().front().payload.lengthUnit == GraphicsLengthUnit::Millimeter);
  assert(physicalValue(*scene.frame, scene.frame->ranges().front().payload.z, 0, 0) == 2.0);
  assert(physicalValue(*scene.frame, scene.frame->ranges().front().payload.z, 1, 0) == 3.0);
  assert(physicalValue(*scene.frame, scene.frame->ranges().front().payload.x, 0, 0) == 1.0);
  assert(physicalValue(*scene.frame, scene.frame->ranges().front().payload.x, 1, 0) == 4.0);
  assert(physicalValue(*scene.frame, scene.frame->ranges().front().payload.y, 0, 0) == 2.0);
  assert(physicalValue(*scene.frame, scene.frame->ranges().front().payload.y, 1, 0) == 5.0);
  assert(physicalValue(*scene.frame, scene.frame->ranges().front().payload.confidence, 0, 0) == 10.0);
  assert(physicalValue(*scene.frame, scene.frame->ranges().front().payload.confidence, 1, 0) == 20.0);
  assert(scene.frame->ranges().front().payload.confidenceField.bitsPerSample == 8U);
  assert(scene.frame->metadata().frameId == "77" && scene.frame->metadata().frameIndex == 77U);
  assert(scene.frame->ranges().front().payload.frameId == "77");
  assert(scene.anomalies.total() == 0U);

  // Provided storage receives every part once; both components share the block.
  RecordingContextSource rangeStorage;
  const auto storedScene = convertOwned(reportFixture(multipart), rangeStorage);
  assert(storedScene.frame && storedScene.frame->hasRangeFrame());
  assert(rangeStorage.calls == 1 && rangeStorage.allocations == 1 && rangeStorage.buffers.size() == 1);
  for (std::size_t index = 0; index < multipart.parts.size(); ++index) {
    const auto& raw = sourceComponent(*storedScene.frame, index).payload.partBytes.front();
    assert(bytesEqual(raw, multipart.parts[index].payload));
    assert(raw.data() >= rangeStorage.buffers.front()
        && raw.data() + raw.size() <= rangeStorage.buffers.front() + rangeStorage.sizes.front());
  }
  assert(sourceComponent(*storedScene.frame, 0).payload.partBytes.front().data() == rangeStorage.buffers.front());
  assert(physicalValue(*storedScene.frame, storedScene.frame->ranges().front().payload.z, 1, 0) == 3.0);
  assert(physicalValue(*storedScene.frame, storedScene.frame->ranges().front().payload.x, 1, 0) == 4.0);
  assert(physicalValue(*storedScene.frame, storedScene.frame->ranges().front().payload.y, 1, 0) == 5.0);
  assert(physicalValue(*storedScene.frame, storedScene.frame->ranges().front().payload.confidence, 0, 0) == 10.0);

  RefusingContextSource refusedRangeStorage;
  const auto refusedScene = convertOwned(reportFixture(multipart), refusedRangeStorage);
  assert(!refusedScene.frame);

  // A frame that is one Range or one confidence map reports refused memory as such.
  onegen::Frame oneRange;
  oneRange.width = xyz.width;
  oneRange.height = xyz.height;
  oneRange.pixel_format = xyz.data_format;
  oneRange.payload = xyz.payload;
  oneRange.scan3d_geometry = multipart.scan3d_geometry;
  const auto oneRangeFrame = convertOwned(reportFixture(oneRange), localSource);
  assert(oneRangeFrame.frame && oneRangeFrame.frame->hasRangeFrame());
  assert(physicalValue(*oneRangeFrame.frame, oneRangeFrame.frame->ranges().front().payload.z, 0, 0) == 2.0);
  RefusingContextSource refuse(GraphicsFrameError::NoReadyCredit);
  const auto refusedOneRange = convertOwned(reportFixture(oneRange), refuse);
  assert(!refusedOneRange.frame && refusedOneRange.error == GraphicsFrameError::NoReadyCredit);
  onegen::Frame oneConfidence;
  oneConfidence.width = 2;
  oneConfidence.height = 1;
  oneConfidence.pixel_format = 0x012000c8;
  oneConfidence.payload.resize(2 * sizeof(float));
  const auto confidenceFrame = convertOwned(reportFixture(oneConfidence), localSource);
  assert(confidenceFrame.frame && confidenceFrame.frame->hasRangeFrame());
  assert(confidenceFrame.frame->ranges().front().payload.rangeField.domain == MeasurementValueDomain::Native);
  assert(confidenceFrame.frame->ranges().front().payload.lengthUnit == GraphicsLengthUnit::Unspecified);
  const auto refusedOneConfidence = convertOwned(reportFixture(oneConfidence), refuse);
  assert(!refusedOneConfidence.frame && refusedOneConfidence.error == GraphicsFrameError::NoReadyCredit);

  onegen::Frame c16Frame;
  c16Frame.scan3d_geometry = multipart.scan3d_geometry;
  c16Frame.scan3d_geometry->invalid_enabled[2] = true;
  c16Frame.scan3d_geometry->invalid_value[2] = 0.0;
  onegen::Frame::Part c16;
  c16.width = 2;
  c16.height = 1;
  c16.stride = 4;
  c16.data_type = 5;
  c16.data_format = 0x011000b8;
  c16.payload = {6, 0, 0, 0};
  c16Frame.parts.push_back(c16);
  const auto c16Scene = convertOwned(reportFixture(c16Frame), localSource);
  assert(c16Scene.frame && c16Scene.frame->hasRangeFrame() && c16Scene.rejection.empty());
  assert(c16Scene.anomalies.total() == 0U);
  assert(c16Scene.frame->ranges().front().payload.xyCoordinateMode == RangeFrameXYCoordinateMode::PixelGrid);
  assert(physicalValue(*c16Scene.frame, c16Scene.frame->ranges().front().payload.z, 0, 0) == 2.0);
  assert(!physical(*c16Scene.frame, c16Scene.frame->ranges().front().payload.z, 1, 0).has_value());
  for (const auto type : {6U, 7U, 8U}) {
    auto planarC = c16Frame;
    planarC.parts.front().data_type = type;
    const auto plane = convertOwned(reportFixture(planarC), localSource);
    assert(plane.frame && plane.frame->hasRangeFrame() && plane.rejection.empty());
    assert(physicalValue(*plane.frame, plane.frame->ranges().front().payload.z, 0, 0) == 2.0);
  }
  RecordingContextSource c16Storage;
  const auto c16Stored = convertOwned(reportFixture(c16Frame), c16Storage);
  assert(c16Stored.frame && c16Stored.frame->hasRangeFrame());
  assert(c16Stored.frame->read(c16Stored.frame->ranges().front().payload.z).value(0, 0) == 6.0);
  assert(physicalValue(*c16Stored.frame, c16Stored.frame->ranges().front().payload.z, 0, 0) == 2.0);
  {
    // The distances have one byte, the brightness of the same grid has two. The Range uses both, so it says the same.
    auto mixed = c16Frame;
    mixed.parts.front().data_format = 0x010800b1;
    mixed.parts.front().stride = 2;
    mixed.parts.front().payload = {6, 0};
    onegen::Frame::Part brightness = c16;
    brightness.data_type = 1;
    brightness.data_format = 0x01100007;
    brightness.payload = {1, 0, 2, 0};
    mixed.parts.push_back(brightness);
    for (const int reported : {0, 1}) {
      mixed.pixel_endianness = reported;
      const auto built = convertOwned(reportFixture(mixed), localSource);
      assert(built.frame && built.frame->hasRangeFrame() && built.frame->hasImage());
      const auto& range = built.frame->ranges().front();
      assert(range.payload.intensity && built.frame->read(range.payload.intensity).value(1, 0) == 2.0);
      assert(!assumesOrder(sourceComponent(*built.frame, 0).descriptor.capture));
      for (const auto* const capture : {&sourceComponent(*built.frame, 1).descriptor.capture,
               &range.descriptor.capture, &built.frame->images().front().descriptor.capture})
        assert(assumesOrder(*capture) == (reported == 0));
    }
  }
  auto c16BigEndian = c16Frame;
  c16BigEndian.pixel_endianness = 2;
  c16BigEndian.parts[0].payload = {0, 6, 0, 0};
  const auto c16BigEndianScene = convertOwned(reportFixture(c16BigEndian), localSource);
  assert(c16BigEndianScene.frame && c16BigEndianScene.frame->hasRangeFrame());
  assert(c16BigEndianScene.frame->read(c16BigEndianScene.frame->ranges().front().payload.z).value(0, 0) == 6.0);
  assert(physicalValue(*c16BigEndianScene.frame, c16BigEndianScene.frame->ranges().front().payload.z, 0, 0) == 2.0);
  auto missingCalibration = c16Frame;
  missingCalibration.scan3d_geometry->calibrated_axes[2] = false;
  const auto uncalibratedC = convertOwned(reportFixture(missingCalibration), localSource);
  assert(uncalibratedC.frame && uncalibratedC.frame->hasRangeFrame() && uncalibratedC.rejection.empty());
  assert(uncalibratedC.anomalies.count(OneGenAnomaly::InvalidCalibration) == 1U);
  assert(uncalibratedC.frame->ranges().front().payload.rangeField.domain == MeasurementValueDomain::Native);
  assert(uncalibratedC.frame->ranges().front().payload.lengthUnit == GraphicsLengthUnit::Unspecified);
  assert(physicalValue(*uncalibratedC.frame, uncalibratedC.frame->ranges().front().payload.z, 0, 0) == 6.0);

  // A scale of 0 is no calibration either: the heights stay codes instead of becoming one value.
  auto zeroScale = c16Frame;
  zeroScale.scan3d_geometry->scale[2] = 0.0;
  const auto unscaledC = convertOwned(reportFixture(zeroScale), localSource);
  assert(unscaledC.frame && unscaledC.frame->hasRangeFrame() && unscaledC.rejection.empty());
  assert(unscaledC.anomalies.count(OneGenAnomaly::InvalidCalibration) == 1U);
  assert(unscaledC.frame->ranges().front().payload.rangeField.domain == MeasurementValueDomain::Native);
  assert(unscaledC.frame->ranges().front().payload.lengthUnit == GraphicsLengthUnit::Unspecified);
  assert(physicalValue(*unscaledC.frame, unscaledC.frame->ranges().front().payload.z, 0, 0) == 6.0);

  onegen::Frame::Part survivingImage;
  survivingImage.data_type = 1;
  survivingImage.data_format = 0x01080001;
  survivingImage.width = 2; survivingImage.height = 1; survivingImage.stride = 2;
  survivingImage.payload = {1, 2};
  missingCalibration.parts.push_back(survivingImage);
  const auto partial = convertOwned(reportFixture(missingCalibration), localSource);
  assert(partial.frame && partial.frame->hasImage() && partial.frame->hasRangeFrame()
      && partial.rejection.empty());
  assert(partial.anomalies.count(OneGenAnomaly::InvalidCalibration) == 1U);
  missingCalibration.scan3d_geometry.reset();
  const auto native = convertOwned(reportFixture(missingCalibration), localSource);
  assert(native.frame && native.frame->hasRangeFrame() && native.rejection.empty());
  assert(native.frame->ranges().front().payload.canDeriveSurface()
      && !native.frame->ranges().front().payload.canDerivePointCloud());
  assert(native.frame->ranges().front().payload.lengthUnit == GraphicsLengthUnit::Unspecified);
  assert(native.frame->ranges().front().payload.rangeField.domain == MeasurementValueDomain::Native);

  auto discardedParts = c16Frame;
  auto unsupportedPart = survivingImage;
  unsupportedPart.data_type = 2;
  discardedParts.parts.push_back(unsupportedPart);
  auto orphanConfidence = survivingImage;
  orphanConfidence.data_type = 9;
  orphanConfidence.source_id = 999;
  discardedParts.parts.push_back(orphanConfidence);
  const auto retainedRange = convertOwned(reportFixture(discardedParts), localSource);
  // A part of an unsupported type and a confidence part without a range are fitted and published as images.
  assert(retainedRange.frame && retainedRange.frame->hasRangeFrame()
      && retainedRange.frame->images().size() == 2U);
  assert(retainedRange.frame->images()[0].payload.channels[0].componentId == "source.1");
  assert(retainedRange.frame->images()[1].payload.channels[0].componentId == "source.2");
  assert(retainedRange.rejection.empty());

  onegen::Frame floating;
  floating.scan3d_geometry = multipart.scan3d_geometry;
  const auto scalarPart = [](std::uint64_t format, std::uint64_t type,
                             const std::vector<float>& samples) {
    onegen::Frame::Part part;
    part.width = 2; part.height = 2; part.stride = 12;
    part.data_format = format; part.data_type = type;
    part.payload.resize(24, 0xff);
    std::memcpy(part.payload.data(), samples.data(), 8);
    std::memcpy(part.payload.data() + 12, samples.data() + 2, 8);
    return part;
  };
  const auto nan = std::numeric_limits<float>::quiet_NaN();
  floating.parts.push_back(scalarPart(0x012000bf, 5, {0, -2, nan, 6}));
  floating.parts.push_back(scalarPart(0x012000c8, 9, {0.25F, 0.75F, nan, 2}));
  const auto floatScene = convertOwned(reportFixture(floating), localSource);
  assert(floatScene.frame && floatScene.frame->hasRangeFrame());
  {
    const auto& range = floatScene.frame->ranges().front().payload;
    assert(range.xyCoordinateMode == RangeFrameXYCoordinateMode::PixelGrid);
    assert(physicalValue(*floatScene.frame, range.z, 0, 0) == -1.0);
    assert(physicalValue(*floatScene.frame, range.z, 1, 0) == -2.0);
    assert(!physical(*floatScene.frame, range.z, 0, 1).has_value());
    assert(physicalValue(*floatScene.frame, range.z, 1, 1) == 2.0);
    assert(range.rangeField.bitsPerSample == 32U);
    assert(physicalValue(*floatScene.frame, range.confidence, 0, 0) == 0.25);
    assert(physicalValue(*floatScene.frame, range.confidence, 1, 0) == 0.75);
    assert(!physical(*floatScene.frame, range.confidence, 0, 1).has_value());
    assert(physicalValue(*floatScene.frame, range.confidence, 1, 1) == 2.0);
    assert(range.confidenceField.bitsPerSample == 32U);
  }

  onegen::Frame single;
  single.width = 2; single.height = 2; single.stride = 12;
  single.pixel_format = 0x012000bf;
  single.payload = floating.parts[0].payload;
  single.scan3d_geometry = floating.scan3d_geometry;
  const auto singleRange = convertOwned(reportFixture(single), localSource);
  assert(singleRange.frame && singleRange.frame->hasRangeFrame());
  assert(physicalValue(*singleRange.frame, singleRange.frame->ranges().front().payload.z, 1, 1) == 2.0);
  single.scan3d_geometry.reset();
  const auto preview = convertOwned(reportFixture(single), localSource);
  assert(preview.frame && preview.frame->hasRangeFrame());
  assert(preview.frame->ranges().front().payload.xyCoordinateMode == RangeFrameXYCoordinateMode::PixelGrid);
  assert(preview.frame->ranges().front().payload.rangeField.domain == MeasurementValueDomain::Native);
  assert(preview.frame->ranges().front().payload.lengthUnit == GraphicsLengthUnit::Unspecified);
  assert(physicalValue(*preview.frame, preview.frame->ranges().front().payload.z, 1, 1) == 6.0);
  assert(preview.frame->ranges().front().payload.canDeriveSurface());
  assert(!preview.frame->ranges().front().payload.canDerivePointCloud());
  single.parts = {floating.parts[0]};
  single.parts[0].data_type = 1;
  single.scan3d_geometry.reset();
  const auto singlePartPreview = convertOwned(reportFixture(single), localSource);
  assert(singlePartPreview.frame && singlePartPreview.frame->ranges().front().payload.canDeriveSurface());
  single.parts.clear();
  single.pixel_format = 0x012000c8;
  single.payload = floating.parts[1].payload;
  const auto confidencePreview = convertOwned(reportFixture(single), localSource);
  assert(confidencePreview.frame && confidencePreview.frame->hasRangeFrame());
  assert(confidencePreview.frame->ranges().front().payload.rangeField.domain == MeasurementValueDomain::Native);
  assert(confidencePreview.frame->ranges().front().payload.lengthUnit == GraphicsLengthUnit::Unspecified);
  assert(physicalValue(*confidencePreview.frame, confidencePreview.frame->ranges().front().payload.z, 1, 1) == 2.0);
  assert(confidencePreview.frame->ranges().front().payload.usesPixelGridXY());
  assert(!physical(*confidencePreview.frame, confidencePreview.frame->ranges().front().payload.z, 0, 1).has_value());
  single.parts = {floating.parts[1]};
  const auto confidencePartPreview = convertOwned(reportFixture(single), localSource);
  assert(confidencePartPreview.frame && confidencePartPreview.frame->hasRangeFrame());
  assert(confidencePartPreview.frame->ranges().front().payload.rangeField.displayName == "Confidence");
  single.pixel_endianness = 3;
  {
    const auto endianFrame = convertOwned(reportFixture(single), localSource);
    assert(endianFrame.frame && endianFrame.frame->hasRangeFrame());
    assert(endianFrame.anomalies.count(OneGenAnomaly::ByteOrder) == 1U);
    assert(endianFrame.anomalies.total() == 1U);
  }

  // Padded monochrome rows with and without an associated calibrated range.
  for (const auto format : {0x01080001U, 0x01100007U}) {
    onegen::Frame mono;
    mono.width = 2; mono.height = 2; mono.stride = 6;
    mono.pixel_format = format; mono.payload.resize(12);
    const auto plainMono = convertOwned(reportFixture(mono), localSource);
    assert(plainMono.frame && plainMono.frame->hasImage() && plainMono.anomalies.total() == 0U);
    onegen::Frame::Part imagePart;
    imagePart.width = 2; imagePart.height = 2; imagePart.stride = 6;
    imagePart.data_type = 1; imagePart.data_format = format; imagePart.payload = mono.payload;
    mono.parts = {imagePart};
    const auto multipartMono = convertOwned(reportFixture(mono), localSource);
    assert(multipartMono.frame && multipartMono.frame->hasImage() && multipartMono.anomalies.total() == 0U);
    mono.scan3d_geometry = floating.scan3d_geometry;
    mono.parts.insert(mono.parts.begin(), floating.parts[0]);
    const auto paired = convertOwned(reportFixture(mono), localSource);
    assert(paired.frame && paired.frame->hasImage() && paired.frame->hasRangeFrame());
    assert(paired.frame->images().front().descriptor.groupId == "0:0:w2:h2");
    assert(paired.frame->ranges().front().descriptor.groupId == "0:0:w2:h2");
    const auto& pairedRange = paired.frame->ranges().front().payload;
    assert(pairedRange.intensity && pairedRange.intensity.samples.componentId == "source.1");
    for (int row = 0; row < 2; ++row)
      for (int col = 0; col < 2; ++col)
        assert(physicalValue(*paired.frame, pairedRange.intensity, col, row) == 0.0);
    assert(pairedRange.intensityField.bitsPerSample == (format == 0x01080001U ? 8U : 16U));

    auto secondRangePart = floating.parts[0];
    secondRangePart.region_id = 1;
    auto secondImagePart = imagePart;
    secondImagePart.region_id = 1;
    mono.parts.push_back(std::move(secondRangePart));
    mono.parts.push_back(std::move(secondImagePart));
    const auto multiple = convertOwned(reportFixture(mono), localSource);
    assert(multiple.frame && multiple.frame->ranges().size() == 2 && multiple.frame->images().size() == 2);
    assert(multiple.frame->ranges()[0].descriptor.id != multiple.frame->ranges()[1].descriptor.id);
    assert(multiple.frame->images()[0].descriptor.id != multiple.frame->images()[1].descriptor.id);
    assert(multiple.frame->ranges()[1].descriptor.groupId == "0:1:w2:h2");
    assert(multiple.frame->images()[1].descriptor.groupId == "0:1:w2:h2");
  }

  floating.scan3d_geometry->invalid_enabled[2] = true;
  floating.scan3d_geometry->invalid_value[2] = -2;
  {
    const auto invalidScene = convertOwned(reportFixture(floating), localSource);
    assert(invalidScene.frame && invalidScene.frame->hasRangeFrame());
    assert(!physical(*invalidScene.frame, invalidScene.frame->ranges().front().payload.z, 1, 0).has_value());
    assert(physicalValue(*invalidScene.frame, invalidScene.frame->ranges().front().payload.z, 1, 1) == 2.0);
    assert(invalidScene.frame->ranges().front().payload.z.invalidValue
        && *invalidScene.frame->ranges().front().payload.z.invalidValue == -2.0);
  }
  floating.parts[1].payload.pop_back();
  {
    // The confidence part lacks its last padding byte: the channel stays, the shortfall is counted once.
    const auto shortConfidence = convertOwned(reportFixture(floating), localSource);
    assert(shortConfidence.frame && shortConfidence.frame->hasRangeFrame());
    assert(shortConfidence.anomalies.total() == 1U
        && shortConfidence.anomalies.count(OneGenAnomaly::MissingBytes) == 1U);
    for (int row = 0; row < 2; ++row)
      for (int col = 0; col < 2; ++col)
        if (col == 0 && row == 1)
          assert(!physical(*shortConfidence.frame, shortConfidence.frame->ranges().front().payload.confidence,
                           col, row).has_value());
        else
          assert(physical(*shortConfidence.frame, shortConfidence.frame->ranges().front().payload.confidence,
                          col, row) == (row == 0 ? (col == 0 ? 0.25 : 0.75) : 2.0));
  }
  floating.pixel_endianness = 3;
  {
    const auto endianScene = convertOwned(reportFixture(floating), localSource);
    assert(endianScene.frame && endianScene.frame->hasRangeFrame());
    assert(endianScene.anomalies.count(OneGenAnomaly::ByteOrder) == 2U);
    assert(endianScene.anomalies.count(OneGenAnomaly::MissingBytes) == 1U);
    assert(endianScene.anomalies.total() == 3U);
  }
  floating.pixel_endianness = 0;
  floating.parts[0].payload.pop_back();
  {
    const auto truncatedRange = convertOwned(reportFixture(floating), localSource);
    assert(truncatedRange.frame && truncatedRange.frame->hasRangeFrame());
    assert(truncatedRange.anomalies.count(OneGenAnomaly::MissingBytes) == 2U);
    assert(truncatedRange.anomalies.total() == 2U);
  }
  floating.parts[0].payload.resize(24);
  floating.scan3d_geometry.reset();
  const auto uncalibrated = convertOwned(reportFixture(floating), localSource);
  assert(uncalibrated.frame && uncalibrated.frame->hasRangeFrame());
  assert(uncalibrated.frame->ranges().front().payload.xyCoordinateMode == RangeFrameXYCoordinateMode::PixelGrid);
  assert(uncalibrated.frame->ranges().front().payload.canDeriveSurface());
  assert(uncalibrated.frame->ranges().front().payload.lengthUnit == GraphicsLengthUnit::Unspecified);
  assert(uncalibrated.anomalies.count(OneGenAnomaly::MissingBytes) == 1U);
}

void coordinateLayouts()
{
  RecordingContextSource localSource;
  RefusingContextSource refuse(GraphicsFrameError::NoReadyCredit);
  const auto nan = std::numeric_limits<float>::quiet_NaN();
  const auto scalarPart = [](std::uint64_t format, std::uint64_t type,
                             const std::vector<float>& samples) {
    onegen::Frame::Part part;
    part.width = 2; part.height = 2; part.stride = 12;
    part.data_format = format; part.data_type = type;
    part.payload.resize(24, 0xff);
    std::memcpy(part.payload.data(), samples.data(), 8);
    std::memcpy(part.payload.data() + 12, samples.data() + 2, 8);
    return part;
  };
  struct LayoutCase { std::uint64_t format; unsigned components, bytes; bool planar, floating; };
  const LayoutCase layouts[] = {
    {0x010800b1, 1, 1, false, false}, {0x011000b8, 1, 2, false, false}, {0x012000bf, 1, 4, false, true},
    {0x021800b2, 3, 1, false, false}, {0x021800b3, 3, 1, true, false},
    {0x023000b9, 3, 2, false, false}, {0x023000ba, 3, 2, true, false},
    {0x026000c0, 3, 4, false, true}, {0x026000c1, 3, 4, true, true},
    {0x021000b4, 2, 1, false, false}, {0x021000b5, 2, 1, true, false},
    {0x022000bb, 2, 2, false, false}, {0x022000bc, 2, 2, true, false},
    {0x024000c2, 2, 4, false, true}, {0x024000c3, 2, 4, true, true}
  };
  for (const auto& layout : layouts) for (unsigned endian : {1U, 2U}) {
    onegen::Frame coordinates;
    coordinates.width = 2; coordinates.height = 2; coordinates.pixel_format = layout.format;
    coordinates.pixel_endianness = endian;
    coordinates.stride = 2 * layout.bytes * (layout.planar ? 1 : layout.components) + 2;
    coordinates.scan3d_geometry.emplace();
    auto& geometry = *coordinates.scan3d_geometry;
    geometry.distance_unit = "Millimeter"; geometry.coordinate_system = "Cartesian";
    geometry.output_mode = layout.components == 1 ? "CalibratedC"
        : (layout.components == 2 ? "CalibratedAC" : "CalibratedABC_Grid");
    geometry.scale = {2, 3, 0.5}; geometry.offset = {10, 20, -1};
    const auto planeSize = coordinates.stride * 2;
    coordinates.payload.resize(planeSize * (layout.planar ? layout.components : 1), 0xab);
    for (unsigned i = 0; i < 4; ++i) for (unsigned component = 0; component < layout.components; ++component) {
      const unsigned axis = layout.components == 3 ? component : (component + 1 == layout.components ? 2 : 0);
      const unsigned value = axis == 2 && i == 1 ? 0 : 1 + i + 10 * axis;
      std::uint32_t code = value;
      if (layout.floating) { const float sample = static_cast<float>(value); std::memcpy(&code, &sample, 4); }
      const auto position = (i / 2) * coordinates.stride + (layout.planar
          ? component * planeSize + (i % 2) * layout.bytes
          : ((i % 2) * layout.components + component) * layout.bytes);
      for (unsigned byte = 0; byte < layout.bytes; ++byte)
        coordinates.payload[position + byte] = static_cast<std::uint8_t>(code >> (8 * (endian == 2 ? layout.bytes - 1 - byte : byte)));
    }
    const auto converted = convertOwned(reportFixture(coordinates), localSource);
    assert(converted.frame && converted.frame->hasRangeFrame());
    assert(converted.anomalies.total() == 0U);
    {
      const auto& range = converted.frame->ranges().front().payload;
      const auto& frame = *converted.frame;
      assert(physicalValue(frame, range.z, 0, 0) == 9.5);
      assert(physicalValue(frame, range.z, 1, 0) == -1.0);
      assert(physicalValue(frame, range.z, 0, 1) == 10.5);
      assert(physicalValue(frame, range.z, 1, 1) == 11.0);
      assert(physical(frame, range.z, 1, 0).has_value()); // Zero is valid unless declared invalid.
      if (layout.components > 1) {
        assert(physicalValue(frame, range.x, 0, 0) == 12.0);
        assert(physicalValue(frame, range.x, 1, 1) == 18.0);
        assert(physicalValue(frame, range.y, 0, 0) == (layout.components == 3 ? 53.0 : 20.0));
        assert(physicalValue(frame, range.y, 1, 1) == (layout.components == 3 ? 62.0 : 23.0));
      }
    }
    onegen::Frame::Part coordinatePart;
    coordinatePart.width = 2; coordinatePart.height = 2; coordinatePart.stride = coordinates.stride;
    coordinatePart.data_type = 5; coordinatePart.data_format = layout.format; coordinatePart.payload = coordinates.payload;
    coordinates.parts = {coordinatePart};
    const auto multipartCoordinate = convertOwned(reportFixture(coordinates), localSource);
    assert(multipartCoordinate.frame && multipartCoordinate.frame->hasRangeFrame());
    assert(physicalValue(*multipartCoordinate.frame, multipartCoordinate.frame->ranges().front().payload.z, 0, 0) == 9.5);
    if (layout.components == 3 && layout.planar) {
      const std::array<std::uint64_t, 3> planeFormats = layout.bytes == 1
          ? std::array<std::uint64_t, 3>{0x010800af, 0x010800b0, 0x010800b1}
          : (layout.bytes == 2 ? std::array<std::uint64_t, 3>{0x011000b6, 0x011000b7, 0x011000b8}
                              : std::array<std::uint64_t, 3>{0x012000bd, 0x012000be, 0x012000bf});
      coordinates.parts.clear();
      for (unsigned axis = 0; axis < 3; ++axis) {
        auto plane = coordinatePart;
        plane.data_format = planeFormats[axis];
        plane.payload.assign(coordinates.payload.begin() + static_cast<std::ptrdiff_t>(axis * planeSize),
                             coordinates.payload.begin() + static_cast<std::ptrdiff_t>((axis + 1) * planeSize));
        coordinates.parts.push_back(std::move(plane));
      }
      const auto separated = convertOwned(reportFixture(coordinates), localSource);
      assert(separated.frame && separated.frame->hasRangeFrame() && separated.anomalies.total() == 0U);
      {
        assert(physicalValue(*separated.frame, separated.frame->ranges().front().payload.x, 0, 0) == 12.0);
        assert(physicalValue(*separated.frame, separated.frame->ranges().front().payload.z, 0, 0) == 9.5);
      }
      for (auto& plane : coordinates.parts) plane.data_type = 7;
      const auto declaredPlanes = convertOwned(reportFixture(coordinates), localSource);
      assert(declaredPlanes.frame && declaredPlanes.frame->hasRangeFrame());
      assert(physicalValue(*declaredPlanes.frame, declaredPlanes.frame->ranges().front().payload.x, 0, 0) == 12.0);
      const auto firstPlanarGroup = coordinates.parts;
      for (auto plane : firstPlanarGroup) {
        plane.region_id = 1;
        coordinates.parts.push_back(std::move(plane));
      }
      const auto multiplePlanar = convertOwned(reportFixture(coordinates), localSource);
      assert(multiplePlanar.frame && multiplePlanar.frame->ranges().size() == 2);
      assert(multiplePlanar.frame->ranges()[0].descriptor.groupId == "0:0:w2:h2");
      assert(multiplePlanar.frame->ranges()[1].descriptor.groupId == "0:1:w2:h2");
      assert(multiplePlanar.anomalies.total() == 0U);
      coordinates.parts.resize(firstPlanarGroup.size());

      const auto inspectPlanar = [&] {
        return convertOwned(reportFixture(coordinates), localSource);
      };
      coordinates.parts[1].source_id = 9;
      {
        const auto result = inspectPlanar();
        assert(result.frame);
        assert(result.anomalies.count(OneGenAnomaly::MissingAxis) == 1U);
      }
      coordinates.parts[1].source_id = 0;

      coordinates.parts.erase(coordinates.parts.begin());
      {
        const auto result = inspectPlanar();
        assert(result.frame);
        assert(result.anomalies.count(OneGenAnomaly::MissingAxis) == 1U);
      }
      coordinates.parts = firstPlanarGroup;

      ++coordinates.parts[1].width;
      // Explicitly declare an incompatible namespace, not an absent metadata field.
      coordinates.parts[1].format_namespace = 1000U;
      {
        const auto result = inspectPlanar();
        assert(result.frame && result.frame->sourceComponents().size() == 3U);
        assert(result.anomalies.count(OneGenAnomaly::MissingAxis) == 1U);
        assert(result.anomalies.count(OneGenAnomaly::UnknownFormat) == 1U);
        const auto& unmatched = sourceComponent(*result.frame, 1).payload;
        assert(unmatched.layout.format && unmatched.layout.format->namespaceCode == 1000U
            && unmatched.layout.format->code == coordinates.parts[1].data_format);
        assert(bytesEqual(unmatched.partBytes.front(), coordinates.parts[1].payload));
      }
      coordinates.parts = firstPlanarGroup;

      coordinates.parts.push_back(coordinates.parts.front());
      {
        const auto result = inspectPlanar();
        assert(result.frame);
        assert(result.anomalies.count(OneGenAnomaly::DuplicateAxis) == 1U);
      }
      coordinates.parts.pop_back();

      coordinates.parts[1].stride = 2 * layout.bytes - 1;
      {
        // The rows lie closer together than the samples need: originals only, the plane is not joined.
        const auto narrowPlane = inspectPlanar();
        assert(narrowPlane.frame);
        assert(narrowPlane.anomalies.count(OneGenAnomaly::ShortRows) == 1U);
        assert(bytesEqual(sourceComponent(*narrowPlane.frame, 1).payload.partBytes.front(),
                          firstPlanarGroup[1].payload));
        for (const auto& range : narrowPlane.frame->ranges()) {
          assert(!range.payload.x && !range.payload.y);
        }
      }
      coordinates.parts = firstPlanarGroup;

      coordinates.parts[1].payload.pop_back();
      {
        const auto shortPlane = inspectPlanar();
        assert(shortPlane.frame && shortPlane.frame->hasRangeFrame());
        assert(shortPlane.anomalies.count(OneGenAnomaly::MissingBytes) == 1U);
        assert(shortPlane.anomalies.total() == 1U);
        {
          assert(physicalValue(*shortPlane.frame, shortPlane.frame->ranges().front().payload.x, 0, 0) == 12.0);
          assert(physicalValue(*shortPlane.frame, shortPlane.frame->ranges().front().payload.z, 0, 0) == 9.5);
        }
      }

      onegen::Frame::Part survivingImage;
      survivingImage.width = 2; survivingImage.height = 2; survivingImage.stride = 2;
      survivingImage.data_type = 1; survivingImage.data_format = 0x01080001;
      survivingImage.payload = {1, 2, 3, 4};
      coordinates.parts.push_back(survivingImage);
      {
        const auto partial = inspectPlanar();
        assert(partial.frame && partial.frame->hasImage() && partial.frame->hasRangeFrame());
        assert(partial.anomalies.count(OneGenAnomaly::MissingBytes) == 1U);
      }

      auto unusableImage = survivingImage;
      unusableImage.payload.clear();
      coordinates.parts.push_back(std::move(unusableImage));
      {
        const auto mixed = inspectPlanar();
        assert(mixed.frame && mixed.frame->hasImage() && mixed.frame->hasRangeFrame());
        assert(mixed.rejection.find("part=4 ") != std::string::npos);
        assert(mixed.rejection.find("part=1 ") == std::string::npos);
        assert(mixed.anomalies.count(OneGenAnomaly::MissingBytes) == 1U);
      }

      coordinates.parts = firstPlanarGroup;
      {
        const auto clean = inspectPlanar();
        assert(clean.frame && clean.frame->hasRangeFrame() && clean.rejection.empty());
        assert(clean.anomalies.total() == 0U);
      }
      auto missingCalibration = coordinates;
      missingCalibration.scan3d_geometry.reset();
      {
        const auto result = convertOwned(reportFixture(missingCalibration), localSource);
        assert(result.frame && !result.frame->hasRangeFrame() && !result.frame->hasImage());
        assert(result.anomalies.count(OneGenAnomaly::MissingCalibration) == 1U);
      }

      const auto refusedPlanar = convertOwned(reportFixture(coordinates), refuse);
      assert(!refusedPlanar.frame && refusedPlanar.error == GraphicsFrameError::NoReadyCredit);
      assert(refusedPlanar.rejection.empty());
    }
    if (layout.components == 3) {
      coordinates.parts = {coordinatePart};
      coordinates.parts.push_back(scalarPart(0x012000c8, 9, {0.25F, 0.75F, nan, 2}));
      if (endian == 2) {
        auto& bytes = coordinates.parts.back().payload;
        for (unsigned row = 0; row < 2; ++row) for (unsigned col = 0; col < 2; ++col)
          std::reverse(bytes.begin() + static_cast<std::ptrdiff_t>(row * 12 + col * 4),
                       bytes.begin() + static_cast<std::ptrdiff_t>(row * 12 + col * 4 + 4));
      }
      coordinates.parts.back().source_id = 1;
      {
        const auto unpairedConfidence = convertOwned(reportFixture(coordinates), localSource);
        assert(unpairedConfidence.frame && unpairedConfidence.frame->ranges().size() == 2U);
        assert(!unpairedConfidence.frame->ranges()[0].payload.confidence);
        assert(physicalValue(*unpairedConfidence.frame, unpairedConfidence.frame->ranges()[1].payload.z, 0, 0)
            == 0.25);
      }
      coordinates.parts.back().source_id = 0;
      {
        const auto pairedConfidence = convertOwned(reportFixture(coordinates), localSource);
        assert(pairedConfidence.frame && pairedConfidence.frame->ranges().size() == 1U);
        assert(pairedConfidence.frame->ranges().front().payload.confidence);
        assert(physicalValue(*pairedConfidence.frame, pairedConfidence.frame->ranges().front().payload.confidence,
                             0, 0) == 0.25);
      }
      geometry.output_mode = "CalibratedABC_PointCloud";
      {
        const auto cloudFrame = convertOwned(reportFixture(coordinates), localSource);
        assert(cloudFrame.frame && cloudFrame.frame->hasRangeFrame()
            && !cloudFrame.frame->hasPointCloud() && !cloudFrame.frame->hasSurfaceMesh());
        const RangeFrame& cloudRange = cloudFrame.frame->ranges().front().payload;
        assert(cloudRange.canDerivePointCloud());
        {
          assert(physicalValue(*cloudFrame.frame, cloudRange.x, 0, 0) == 12.0);
          assert(physicalValue(*cloudFrame.frame, cloudRange.y, 0, 0) == 53.0);
          assert(physicalValue(*cloudFrame.frame, cloudRange.z, 0, 0) == 9.5);
        }
        assert(physicalValue(*cloudFrame.frame, cloudRange.confidence, 0, 0) == 0.25);
      }
      geometry.invalid_enabled[2] = true;
      {
        const auto filteredFrame = convertOwned(reportFixture(coordinates), localSource);
        assert(filteredFrame.frame && filteredFrame.frame->hasRangeFrame()
            && !filteredFrame.frame->hasPointCloud());
        const RangeFrame& filtered = filteredFrame.frame->ranges().front().payload;
        assert(!physical(*filteredFrame.frame, filtered.z, 1, 0).has_value());
        {
          assert(physicalValue(*filteredFrame.frame, filtered.z, 0, 0) == 9.5);
          assert(physicalValue(*filteredFrame.frame, filtered.z, 0, 1) == 10.5);
          assert(physicalValue(*filteredFrame.frame, filtered.z, 1, 1) == 11.0);
        }
      }
      geometry.invalid_enabled[2] = false;
      coordinates.parts.clear();
      {
        const auto singleCloudFrame = convertOwned(reportFixture(coordinates), localSource);
        assert(singleCloudFrame.frame && singleCloudFrame.frame->hasRangeFrame()
            && singleCloudFrame.frame->ranges().front().payload.canDerivePointCloud());
      }
      geometry.output_mode = "CalibratedABC_Grid";
    }
    coordinates.parts.clear();
    geometry.invalid_enabled[2] = true; geometry.invalid_value[2] = 0;
    {
      const auto invalidSample = convertOwned(reportFixture(coordinates), localSource);
      assert(invalidSample.frame && invalidSample.frame->hasRangeFrame());
      assert(!physical(*invalidSample.frame, invalidSample.frame->ranges().front().payload.z, 1, 0).has_value());
      assert(physicalValue(*invalidSample.frame, invalidSample.frame->ranges().front().payload.z, 0, 0) == 9.5);
    }
    coordinates.payload.pop_back();
    {
      const auto shortScene = convertOwned(reportFixture(coordinates), localSource);
      assert(shortScene.frame && shortScene.frame->hasRangeFrame());
      assert(shortScene.anomalies.count(OneGenAnomaly::MissingBytes) == 1U);
    }
  }
}

void rectifiedAndRangeModes()
{
  RecordingContextSource localSource;
  RefusingContextSource refuse(GraphicsFrameError::NoReadyCredit);
  const auto nan = std::numeric_limits<float>::quiet_NaN();
  const auto scalarPart = [](std::uint64_t format, std::uint64_t type,
                             const std::vector<float>& samples) {
    onegen::Frame::Part part;
    part.width = 2; part.height = 2; part.stride = 12;
    part.data_format = format; part.data_type = type;
    part.payload.resize(24, 0xff);
    std::memcpy(part.payload.data(), samples.data(), 8);
    std::memcpy(part.payload.data() + 12, samples.data() + 2, 8);
    return part;
  };

  onegen::Frame multipart;
  multipart.frame_id = 77;
  multipart.frame_id_present = true;
  multipart.scan3d_geometry.emplace();
  multipart.scan3d_geometry->scale = {1.0, 1.0, 0.5};
  multipart.scan3d_geometry->offset = {0.0, 0.0, -1.0};
  multipart.scan3d_geometry->distance_unit = "Millimeter";
  onegen::Frame::Part xyz;
  xyz.width = 2; xyz.height = 1; xyz.stride = 24;
  xyz.data_type = 5; xyz.data_format = 0x026000c0;
  const float points[] = {1.0F, 2.0F, 6.0F, 4.0F, 5.0F, 8.0F};
  xyz.payload.resize(sizeof(points));
  std::memcpy(xyz.payload.data(), points, sizeof(points));
  multipart.parts.push_back(xyz);
  onegen::Frame::Part confidence;
  confidence.width = 2; confidence.height = 1; confidence.stride = 2;
  confidence.data_type = 9; confidence.data_format = 0x010800c6;
  confidence.payload = {10, 20};
  multipart.parts.push_back(confidence);

  onegen::Frame rectifiedFrame;
  rectifiedFrame.scan3d_geometry = multipart.scan3d_geometry;
  rectifiedFrame.scan3d_geometry->output_mode = "RectifiedC";
  rectifiedFrame.scan3d_geometry->coordinate_system = "Cartesian";
  rectifiedFrame.scan3d_geometry->scale = {2, -3, 0.5};
  rectifiedFrame.scan3d_geometry->offset = {10, 20, -1};
  rectifiedFrame.parts = {scalarPart(0x012000bf, 5, {0, 1, 2, 3})};
  const auto rectifiedScene = convertOwned(reportFixture(rectifiedFrame), localSource);
  assert(rectifiedScene.frame && rectifiedScene.frame->hasRangeFrame());
  {
    const auto& range = rectifiedScene.frame->ranges().front().payload;
    assert(range.xyCoordinateMode == RangeFrameXYCoordinateMode::UniformPhysical);
    assert(range.xScale == 2 && range.yScale == -3 && range.xOffset == 10 && range.yOffset == 20);
    assert(range.lengthUnit == GraphicsLengthUnit::Millimeter);
    assert(physicalValue(*rectifiedScene.frame, range.z, 0, 0) == -1.0);
    assert(physicalValue(*rectifiedScene.frame, range.z, 1, 0) == -0.5);
  }
  rectifiedFrame.scan3d_geometry->distance_unit = "Meter";
  const auto meterRectified = convertOwned(reportFixture(rectifiedFrame), localSource);
  assert(meterRectified.frame && meterRectified.frame->hasRangeFrame());
  assert(meterRectified.frame->ranges().front().payload.xScale == 2000);
  assert(meterRectified.frame->ranges().front().payload.yOffset == 20000);
  assert(meterRectified.frame->ranges().front().payload.lengthUnit == GraphicsLengthUnit::Millimeter);
  assert(physicalValue(*meterRectified.frame, meterRectified.frame->ranges().front().payload.z, 1, 0) == -500.0);
  rectifiedFrame.scan3d_geometry->distance_unit = "Millimeter";
  rectifiedFrame.scan3d_geometry->calibrated_axes[0] = false;
  // Rectified C without all axes is fitted as an uncalibrated pixel grid.
  {
    const auto fitted = convertOwned(reportFixture(rectifiedFrame), localSource);
    assert(fitted.frame && fitted.frame->hasRangeFrame());
    assert(fitted.anomalies.count(OneGenAnomaly::InvalidCalibration) == 1U);
    assert(fitted.frame->ranges().front().payload.rangeField.domain == MeasurementValueDomain::Native);
    assert(fitted.frame->ranges().front().payload.lengthUnit == GraphicsLengthUnit::Unspecified);
    assert(fitted.frame->ranges().front().payload.xyCoordinateMode == RangeFrameXYCoordinateMode::PixelGrid);
  }
  // The same holds for a pitch of 0.
  rectifiedFrame.scan3d_geometry->calibrated_axes[0] = true;
  rectifiedFrame.scan3d_geometry->scale[0] = 0.0;
  {
    const auto unscaled = convertOwned(reportFixture(rectifiedFrame), localSource);
    assert(unscaled.frame && unscaled.frame->hasRangeFrame());
    assert(unscaled.anomalies.count(OneGenAnomaly::InvalidCalibration) == 1U);
    assert(unscaled.frame->ranges().front().payload.xyCoordinateMode == RangeFrameXYCoordinateMode::PixelGrid);
  }
  rectifiedFrame.scan3d_geometry->calibrated_axes[0] = false;
  rectifiedFrame.scan3d_geometry->output_mode = "CalibratedC";
  {
    const auto calibrated = convertOwned(reportFixture(rectifiedFrame), localSource);
    assert(calibrated.frame && calibrated.frame->hasRangeFrame() && calibrated.anomalies.total() == 0U);
  }
  rectifiedFrame.scan3d_geometry->coordinate_system = "Spherical";
  {
    const auto unsupported = convertOwned(reportFixture(rectifiedFrame), localSource);
    assert(unsupported.frame && unsupported.frame->hasRangeFrame());
    assert(unsupported.anomalies.count(OneGenAnomaly::UnsupportedGeometry) == 1U);
    assert(unsupported.frame->ranges().front().payload.rangeField.domain == MeasurementValueDomain::Native);
  }
  rectifiedFrame.scan3d_geometry->coordinate_system = "Cartesian";
  rectifiedFrame.scan3d_geometry->output_mode = "DisparityC";
  {
    const auto invalidDisparity = convertOwned(reportFixture(rectifiedFrame), localSource);
    assert(invalidDisparity.frame && invalidDisparity.frame->hasRangeFrame());
    assert(invalidDisparity.anomalies.count(OneGenAnomaly::InvalidCalibration) == 1U);
  }
  rectifiedFrame.scan3d_geometry->output_mode = "RectifiedC_Linescan";
  {
    const auto unsupportedMode = convertOwned(reportFixture(rectifiedFrame), localSource);
    assert(unsupportedMode.frame && unsupportedMode.frame->hasRangeFrame());
    assert(unsupportedMode.anomalies.count(OneGenAnomaly::UnsupportedGeometry) == 1U);
  }
  rectifiedFrame.scan3d_geometry->output_mode = "UncalibratedC";
  rectifiedFrame.scan3d_geometry->distance_unit.clear();
  const auto rawScene = convertOwned(reportFixture(rectifiedFrame), localSource);
  assert(rawScene.frame && rawScene.frame->hasRangeFrame() && rawScene.anomalies.total() == 0U);
  assert(rawScene.frame->ranges().front().payload.rangeField.domain == MeasurementValueDomain::Native);
  assert(rawScene.frame->ranges().front().payload.lengthUnit == GraphicsLengthUnit::Unspecified);
  assert(physicalValue(*rawScene.frame, rawScene.frame->ranges().front().payload.z, 1, 1) == 3.0);
  assert(rawScene.frame->ranges().front().payload.usesPixelGridXY());

  rectifiedFrame.scan3d_geometry->output_mode = "CalibratedC";
  rectifiedFrame.scan3d_geometry->distance_unit = "Millimeter";
  rectifiedFrame.scan3d_geometry->scale[2] = 1e100;
  {
    const auto overflowScene = convertOwned(reportFixture(rectifiedFrame), localSource);
    assert(overflowScene.frame && overflowScene.frame->hasRangeFrame() && overflowScene.anomalies.total() == 0U);
    const auto& z = overflowScene.frame->ranges().front().payload.z;
    assert(physicalValue(*overflowScene.frame, z, 0, 0) == -1.0);
    assert(physical(*overflowScene.frame, z, 1, 0).has_value());
    assert(*physical(*overflowScene.frame, z, 1, 0) == 1.0 * 1e100 + -1.0);
    assert(physical(*overflowScene.frame, z, 0, 1).has_value());
    assert(physical(*overflowScene.frame, z, 1, 1).has_value());
  }

  rectifiedFrame.scan3d_geometry->output_mode = "CalibratedABC_PointCloud";
  rectifiedFrame.parts = {scalarPart(0x012000c8, 9, {0.25F, 0.75F, nan, 2})};
  const auto confidenceOnly = convertOwned(reportFixture(rectifiedFrame), localSource);
  assert(confidenceOnly.frame && confidenceOnly.frame->hasRangeFrame()
      && !confidenceOnly.frame->hasPointCloud());
  assert(confidenceOnly.frame->ranges().front().payload.rangeField.domain == MeasurementValueDomain::Native);
  assert(confidenceOnly.frame->ranges().front().payload.rangeField.displayName == "Confidence");

  onegen::Frame packedC;
  packedC.width = 2; packedC.height = 1; packedC.pixel_format = 0x010a00d7;
  packedC.stride = 4;
  packedC.payload = {0, 0, 0, 0};
  packedC.payload[0] = 0x01;
  packedC.payload[1] = 0x08; // pixel1 bit 11 = value 2
  packedC.scan3d_geometry.emplace();
  packedC.scan3d_geometry->distance_unit = "Millimeter";
  packedC.scan3d_geometry->output_mode = "CalibratedC";
  packedC.scan3d_geometry->scale = {1, 1, 1};
  packedC.scan3d_geometry->offset = {0, 0, -1};
  const auto packedScene = convertOwned(reportFixture(packedC), localSource);
  assert(packedScene.frame && packedScene.frame->hasRangeFrame());
  assert(physicalValue(*packedScene.frame, packedScene.frame->ranges().front().payload.z, 0, 0) == 0.0);
  assert(physicalValue(*packedScene.frame, packedScene.frame->ranges().front().payload.z, 1, 0) == 1.0);
  assert(bytesEqual(sourceComponent(*packedScene.frame, 0).payload.partBytes.front(), packedC.payload));
  assert(packedScene.frame->read(packedScene.frame->ranges().front().payload.z.samples).channel().bits == 10U);
  assert(!packedScene.frame->ranges().front().payload.z.samples.componentId.empty());

  onegen::Frame f64;
  f64.width = 2; f64.height = 1; f64.pixel_format = 0x01400128;
  f64.scan3d_geometry.emplace();
  f64.scan3d_geometry->distance_unit = "Millimeter";
  f64.scan3d_geometry->output_mode = "CalibratedC";
  f64.scan3d_geometry->scale = {1, 1, 2};
  f64.scan3d_geometry->offset = {0, 0, -1};
  const double f64Samples[] = {1.0, 3.0};
  f64.payload.resize(16);
  std::memcpy(f64.payload.data(), f64Samples, sizeof(f64Samples));
  const auto f64Scene = convertOwned(reportFixture(f64), localSource);
  assert(f64Scene.frame && f64Scene.frame->hasRangeFrame());
  assert(physicalValue(*f64Scene.frame, f64Scene.frame->ranges().front().payload.z, 0, 0) == 1.0);
  assert(physicalValue(*f64Scene.frame, f64Scene.frame->ranges().front().payload.z, 1, 0) == 5.0);
  auto be64 = f64;
  be64.pixel_endianness = 2;
  if (std::endian::native == std::endian::little)
    for (std::size_t i = 0; i + 8 <= be64.payload.size(); i += 8)
      std::reverse(be64.payload.begin() + static_cast<std::ptrdiff_t>(i),
                   be64.payload.begin() + static_cast<std::ptrdiff_t>(i + 8));
  const auto be64Scene = convertOwned(reportFixture(be64), localSource);
  assert(be64Scene.frame && be64Scene.frame->hasRangeFrame());
  assert(physicalValue(*be64Scene.frame, be64Scene.frame->ranges().front().payload.z, 0, 0) == 1.0);
  assert(physicalValue(*be64Scene.frame, be64Scene.frame->ranges().front().payload.z, 1, 0) == 5.0);
  f64.scan3d_geometry->distance_unit = "Meter";
  f64.scan3d_geometry->scale[2] = 1;
  f64.scan3d_geometry->offset[2] = 0;
  const auto meterScene = convertOwned(reportFixture(f64), localSource);
  assert(meterScene.frame && meterScene.frame->hasRangeFrame());
  assert(physicalValue(*meterScene.frame, meterScene.frame->ranges().front().payload.z, 0, 0) == 1000.0);
  assert(meterScene.frame->ranges().front().payload.xyCoordinateMode == RangeFrameXYCoordinateMode::PixelGrid);
  f64.scan3d_geometry->distance_unit = "Inch";
  const auto inchScene = convertOwned(reportFixture(f64), localSource);
  assert(inchScene.frame && inchScene.frame->hasRangeFrame());
  assert(physicalValue(*inchScene.frame, inchScene.frame->ranges().front().payload.z, 0, 0) == 25.4);

  onegen::Frame disparity;
  disparity.parts = {scalarPart(0x012000bf, 5, {2, 4, 2, 4})};
  disparity.scan3d_geometry.emplace();
  disparity.scan3d_geometry->output_mode = "DisparityC";
  disparity.scan3d_geometry->distance_unit = "Pixel";
  disparity.scan3d_geometry->scale = {1, 1, 1};
  disparity.scan3d_geometry->focal_length = 10;
  disparity.scan3d_geometry->baseline = 0.005;
  const auto disparityScene = convertOwned(reportFixture(disparity), localSource);
  assert(disparityScene.frame && disparityScene.frame->hasRangeFrame());
  assert(physicalValue(*disparityScene.frame, disparityScene.frame->ranges().front().payload.z, 0, 0) == 25.0);
  assert(physicalValue(*disparityScene.frame, disparityScene.frame->ranges().front().payload.z, 1, 0) == 12.5);
  assert(physicalValue(*disparityScene.frame, disparityScene.frame->ranges().front().payload.z, 0, 1) == 25.0);
  assert(physicalValue(*disparityScene.frame, disparityScene.frame->ranges().front().payload.z, 1, 1) == 12.5);
  {
    // Depth is calculated from the received bytes: the frame holds them once, and nothing else needs memory for them.
    onegen::Frame wide = disparity;
    wide.parts.front().width = 4096;
    wide.parts.front().height = 4;
    wide.parts.front().stride = 0;
    std::vector<float> values(4096U * 4U, 2.0F);
    wide.parts.front().payload.resize(values.size() * sizeof(float));
    std::memcpy(wide.parts.front().payload.data(), values.data(), wide.parts.front().payload.size());
    const auto fixture = reportFixture(wide);
    RecordingContextSource storage;
    g_sampleMemory = 0;
    const auto depth = convertOwned(fixture, storage);
    assert(depth.frame && physicalValue(*depth.frame, depth.frame->ranges().front().payload.z, 4095, 3) == 25.0);
    const auto stored = values.size() * sizeof(float) * 2U; // The disparity and the depth.
    assert(storage.sizes.size() == 1U && storage.sizes.front() == stored);
    assert(g_sampleMemory < stored + values.size() * sizeof(float));
  }
  disparity.scan3d_geometry->principal_u = 0;
  disparity.scan3d_geometry->principal_v = 0;
  const auto projected = convertOwned(reportFixture(disparity), localSource);
  assert(projected.frame && projected.frame->hasRangeFrame());
  assert(projected.frame->ranges().front().payload.xyCoordinateMode == RangeFrameXYCoordinateMode::ExplicitXY);
  assert(physicalValue(*projected.frame, projected.frame->ranges().front().payload.x, 1, 0) == 1.25);
  assert(physicalValue(*projected.frame, projected.frame->ranges().front().payload.y, 0, 1) == 2.5);
  // A zero disparity value is invalid and invalidates the calculated point.
  auto disparityZero = disparity;
  disparityZero.parts = {scalarPart(0x012000bf, 5, {2, 0, 4, 4})};
  const auto zeroDisparity = convertOwned(reportFixture(disparityZero), localSource);
  assert(zeroDisparity.frame && zeroDisparity.frame->hasRangeFrame());
  {
    const auto& range = zeroDisparity.frame->ranges().front().payload;
    assert(physicalValue(*zeroDisparity.frame, range.z, 0, 0) == 25.0);
    assert(!physical(*zeroDisparity.frame, range.z, 1, 0).has_value());
    assert(!physical(*zeroDisparity.frame, range.x, 1, 0).has_value());
    assert(!physical(*zeroDisparity.frame, range.y, 1, 0).has_value());
    assert(physicalValue(*zeroDisparity.frame, range.z, 0, 1) == 12.5);
  }

  // SFNC: stored 20 at scale 0.5 is 10 pixels; f=100 pixels and b=0.1 m -> 1000 mm.
  {
    auto standard = disparity;
    standard.parts = {scalarPart(0x012000bf, 5, {20, 40, 20, 40})};
    standard.scan3d_geometry->scale[2] = 0.5;
    standard.scan3d_geometry->focal_length = 100;
    standard.scan3d_geometry->baseline = 0.1;
    const auto converted = convertOwned(reportFixture(standard), localSource);
    assert(converted.frame && converted.anomalies.total() == 0U);
    const auto& range = converted.frame->ranges().front().payload;
    const auto& original = sourceComponent(*converted.frame, 0);
    assert(range.lengthUnit == GraphicsLengthUnit::Millimeter);
    assert(range.rangeField.displayName == "Depth");
    assert(range.rangeField.domain == MeasurementValueDomain::Calibrated);
    assert(physicalValue(*converted.frame, range.z, 0, 0) == 1000.0);
    assert(physicalValue(*converted.frame, range.z, 1, 0) == 500.0);
    assert(physicalValue(*converted.frame, range.x, 1, 0) == 5.0);
    assert(bytesEqual(original.payload.partBytes.front(), standard.parts.front().payload));
    const auto* unit = original.descriptor.capture.attributes.find("GenICam.Scan3dDistanceUnit");
    const auto* baseline = original.descriptor.capture.attributes.find("GenICam.Scan3dBaseline");
    assert(unit && unit->text == "Pixel" && baseline && baseline->real == 0.1);
    for (const auto* mode : {"DisparityC", "RectifiedC_Linescan", "DisparityC_Linescan"}) {
      auto unsupported = standard;
      unsupported.scan3d_geometry->output_mode = mode;
      if (std::string_view(mode) == "DisparityC")
        unsupported.scan3d_geometry->focal_length = std::numeric_limits<double>::quiet_NaN();
      const auto fallback = convertOwned(reportFixture(unsupported), localSource);
      assert(fallback.frame && fallback.anomalies.total() > 0U);
      const auto& native = fallback.frame->ranges().front().payload;
      assert(native.rangeField.domain == MeasurementValueDomain::Native);
      assert(native.lengthUnit == GraphicsLengthUnit::Unspecified && native.usesPixelGridXY());
      assert(physicalValue(*fallback.frame, native.z, 0, 0) == 20.0);
      assert(bytesEqual(sourceComponent(*fallback.frame, 0).payload.partBytes.front(), unsupported.parts.front().payload));
    }
    // A producer's explicit baseline node unit, not a disparity length alias.
    standard.scan3d_geometry->baseline = 100;
    standard.scan3d_geometry->baseline_unit = "mm";
    const auto explicitUnit = convertOwned(reportFixture(standard), localSource);
    assert(explicitUnit.frame && explicitUnit.anomalies.total() == 0U);
    assert(physicalValue(*explicitUnit.frame, explicitUnit.frame->ranges().front().payload.z, 0, 0) == 1000.0);
    const auto* declared = sourceComponent(*explicitUnit.frame, 0).descriptor.capture.attributes.find("GenICam.Scan3dBaseline");
    assert(declared && declared->real == 100 && declared->unit == "mm");
    standard.scan3d_geometry->baseline_unit = "cycles";
    const auto unknownBaseline = convertOwned(reportFixture(standard), localSource);
    assert(unknownBaseline.frame && unknownBaseline.anomalies.count(OneGenAnomaly::UnsupportedUnit) == 1U);
    assert(unknownBaseline.frame->ranges().front().payload.rangeField.domain == MeasurementValueDomain::Native);
    standard.scan3d_geometry->baseline_unit = "mm";
    // A unit that is not a disparity pixel cannot truthfully reconstruct depth.
    standard.scan3d_geometry->distance_unit = "Millimeter";
    const auto unsupported = convertOwned(reportFixture(standard), localSource);
    assert(unsupported.frame && unsupported.anomalies.count(OneGenAnomaly::UnsupportedUnit) == 1U);
    assert(unsupported.frame->ranges().front().payload.rangeField.domain == MeasurementValueDomain::Native);
  }

  // Real GenApi node reads must not discard reported stereo facts when C calibration is unavailable.
  {
    const std::string xml = R"(<RegisterDescription ModelName="PartialStereo" VendorName="OneGen" StandardNameSpace="None" SchemaMajorVersion="1" SchemaMinorVersion="1" SchemaSubMinorVersion="0" MajorVersion="1" MinorVersion="0" SubMinorVersion="0" ProductGuid="B6B08EB8-B16D-4C62-BDA7-3A9698C9B27C" VersionGuid="B6B08EB8-B16D-4C62-BDA7-3A9698C9B27C" xmlns="http://www.genicam.org/GenApi/Version_1_1">
      <Category Name="Root"/>
      <String Name="Scan3dOutputMode"><Value>DisparityC</Value></String>
      <String Name="Scan3dDistanceUnit"><Value>Pixel</Value></String>
      <Float Name="Scan3dFocalLength"><Value>100</Value></Float>
      <Float Name="Scan3dBaseline"><Value>0.1</Value><Unit>m</Unit></Float>)";
    const std::string calibration = R"(<Float Name="Scan3dCoordinateScale"><Value>0.5</Value></Float><Float Name="Scan3dCoordinateOffset"><Value>0</Value></Float>)";
    const std::string noCSelector = R"(<Enumeration Name="Scan3dCoordinateSelector"><ImposedAccessMode>RO</ImposedAccessMode><EnumEntry Name="CoordinateA"><Value>0</Value></EnumEntry><Value>0</Value></Enumeration>)";
    const std::string missingInvalid = R"(<Boolean Name="Scan3dInvalidDataFlag"><Value>1</Value></Boolean>)";
    const std::string reportedInvalid = missingInvalid
        + R"(<Float Name="Scan3dInvalidDataValue"><Value>0</Value></Float>)";
    const std::string disabledInvalid = R"(<Boolean Name="Scan3dInvalidDataFlag"><Value>0</Value></Boolean><Float Name="Scan3dInvalidDataValue"><Value>0</Value></Float>)";
    const std::string onlyScale = R"(<Float Name="Scan3dCoordinateScale"><Value>0.5</Value></Float>)";
    const std::string onlyOffset = R"(<Float Name="Scan3dCoordinateOffset"><Value>0</Value></Float>)";
    for (const auto& extra : {std::string{}, onlyScale, onlyOffset, calibration + noCSelector,
                             calibration + missingInvalid, reportedInvalid, onlyScale + reportedInvalid, disabledInvalid}) {
      onegen::NodeMap nodes;
      onegen::load_string_nodemap(nodes, (xml + extra + "</RegisterDescription>").c_str());
      auto input = disparity;
      input.parts = {scalarPart(0x012000bf, 5, {0, 20, 20, 40})};
      input.scan3d_geometry = onegen::read_scan3d_geometry(nodes, "");
      assert(input.scan3d_geometry && !input.scan3d_geometry->calibrated_axes[2]);
      const auto converted = convertOwned(reportFixture(input), localSource);
      assert(converted.frame && converted.anomalies.count(OneGenAnomaly::InvalidCalibration) == 1U);
      const auto& range = converted.frame->ranges().front().payload;
      assert(range.rangeField.domain == MeasurementValueDomain::Native && range.rangeField.displayName == "Disparity (native)");
      assert(range.lengthUnit == GraphicsLengthUnit::Unspecified && range.usesPixelGridXY());
      const bool markerKnown = extra == reportedInvalid || extra == onlyScale + reportedInvalid;
      if (markerKnown) assert(!physical(*converted.frame, range.z, 0, 0));
      else assert(physicalValue(*converted.frame, range.z, 0, 0) == 0.0);
      assert(physicalValue(*converted.frame, range.z, 1, 0) == 20.0);
      const auto& original = sourceComponent(*converted.frame, 0);
      assert(bytesEqual(original.payload.partBytes.front(), input.parts.front().payload));
      const auto& attrs = original.descriptor.capture.attributes;
      assert(attrs.find("GenICam.Scan3dOutputMode")->text == "DisparityC");
      assert(attrs.find("GenICam.Scan3dDistanceUnit")->text == "Pixel");
      assert(attrs.find("GenICam.Scan3dBaseline")->real == 0.1);
      assert(attrs.find("GenICam.Scan3dBaseline")->unit == "m");
      assert(attrs.find("GenICam.Scan3dFocalLength")->real == 100.0);
      const auto* scale = attrs.find("GenICam.Scan3dCoordinateC.Scale");
      const auto* offset = attrs.find("GenICam.Scan3dCoordinateC.Offset");
      if (extra == onlyScale || extra == calibration + missingInvalid || extra == onlyScale + reportedInvalid)
        assert(scale && scale->real == 0.5);
      else assert(!scale);
      if (extra == onlyOffset || extra == calibration + missingInvalid)
        assert(offset && offset->real == 0.0);
      else assert(!offset);
      const auto* flag = attrs.find("GenICam.Scan3dCoordinateC.InvalidFlag");
      const auto* marker = attrs.find("GenICam.Scan3dCoordinateC.InvalidValue");
      if (markerKnown || extra == calibration + missingInvalid)
        assert(flag && flag->type == GraphicsAttributeType::Boolean && flag->integer == 1);
      else if (extra == disabledInvalid)
        assert(flag && flag->type == GraphicsAttributeType::Boolean && flag->integer == 0);
      else assert(!flag);
      if (markerKnown || extra == disabledInvalid) assert(marker && marker->real == 0.0);
      else assert(!marker);
    }
  }

  // A partial chunk may fill a missing C parameter from a matching snapshot,
  // but a contradictory observed scale or offset must not inherit stale calibration.
  {
    auto input = disparity;
    input.parts = {scalarPart(0x012000bf, 5, {20, 40, 20, 40})};
    auto baseline = *input.scan3d_geometry;
    baseline.coordinate_system = "Cartesian";
    baseline.focal_length = 100.0;
    baseline.baseline = 0.1;
    baseline.scale[2] = 1.0;
    baseline.offset[2] = 0.0;
    const std::string xml = R"(<RegisterDescription ModelName="PartialStereoChunk" VendorName="OneGen" StandardNameSpace="None" SchemaMajorVersion="1" SchemaMinorVersion="1" SchemaSubMinorVersion="0" MajorVersion="1" MinorVersion="0" SubMinorVersion="0" ProductGuid="B6B08EB8-B16D-4C62-BDA7-3A9698C9B27C" VersionGuid="B6B08EB8-B16D-4C62-BDA7-3A9698C9B27C" xmlns="http://www.genicam.org/GenApi/Version_1_1">
      <Category Name="Root"/>)";
    const std::string match = R"(<Float Name="ChunkScan3dCoordinateScale"><Value>1</Value></Float>)";
    const std::string scaleConflict = R"(<Float Name="ChunkScan3dCoordinateScale"><Value>0.5</Value></Float>)";
    const std::string offsetConflict = R"(<Float Name="ChunkScan3dCoordinateOffset"><Value>3</Value></Float>)";
    const std::string markerConflict = R"(<Boolean Name="ChunkScan3dInvalidDataFlag"><Value>1</Value></Boolean><Float Name="ChunkScan3dInvalidDataValue"><Value>20</Value></Float>)";
    const std::string unknownMarker = R"(<Boolean Name="ChunkScan3dInvalidDataFlag"><Value>1</Value></Boolean>)";
    for (const auto& extra : {match, scaleConflict, offsetConflict, markerConflict, unknownMarker}) {
      onegen::NodeMap nodes;
      onegen::load_string_nodemap(nodes, (xml + extra + "</RegisterDescription>").c_str());
      input.scan3d_geometry = onegen::read_scan3d_geometry(nodes, "Chunk", &baseline);
      assert(input.scan3d_geometry && !input.scan3d_geometry->calibrated_axes[2]);
      onegen::merge_scan3d_baseline_axes(*input.scan3d_geometry, baseline);
      const auto converted = convertOwned(reportFixture(input), localSource);
      assert(converted.frame);
      const auto& range = converted.frame->ranges().front().payload;
      const auto& source = sourceComponent(*converted.frame, 0);
      assert(bytesEqual(source.payload.partBytes.front(), input.parts.front().payload));
      const auto& attrs = source.descriptor.capture.attributes;
      if (extra == match) {
        assert(range.rangeField.domain == MeasurementValueDomain::Calibrated);
        assert(range.lengthUnit == GraphicsLengthUnit::Millimeter);
        assert(physicalValue(*converted.frame, range.z, 0, 0) == 500.0);
      } else {
        assert(range.rangeField.domain == MeasurementValueDomain::Native);
        assert(range.lengthUnit == GraphicsLengthUnit::Unspecified);
        if (extra == markerConflict) {
          assert(!physical(*converted.frame, range.z, 0, 0));
          assert(attrs.find("GenICam.Scan3dCoordinateC.InvalidValue")->real == 20.0);
        } else {
          assert(physicalValue(*converted.frame, range.z, 0, 0) == 20.0);
        }
        if (extra == scaleConflict) assert(attrs.find("GenICam.Scan3dCoordinateC.Scale")->real == 0.5);
        if (extra == offsetConflict) assert(attrs.find("GenICam.Scan3dCoordinateC.Offset")->real == 3.0);
        if (extra == unknownMarker) assert(!attrs.find("GenICam.Scan3dCoordinateC.InvalidValue"));
      }
    }
  }

  // SFNC 2.8 §§24.63–66 independently optional transform/validity chunks.
  // C agrees with its acquisition snapshot, but new A/B facts must not be
  // replaced with stale XY calibration for the current RectifiedC image.
  {
    onegen::Frame input;
    input.parts = {scalarPart(0x012000bf, 5, {0, 1, 2, 3})};
    onegen::Frame::Scan3dGeometry baseline;
    baseline.output_mode = "RectifiedC";
    baseline.coordinate_system = "Cartesian";
    baseline.distance_unit = "Millimeter";
    baseline.scale = {0.1, 0.1, 0.2};
    baseline.offset = {0,0,0.3};
    baseline.invalid_enabled[2] = true; baseline.invalid_value[2] = 5;
    const std::string xml = R"(<RegisterDescription ModelName="PartialRectifiedChunk" VendorName="OneGen" StandardNameSpace="None" SchemaMajorVersion="1" SchemaMinorVersion="1" SchemaSubMinorVersion="0" MajorVersion="1" MinorVersion="0" SubMinorVersion="0" ProductGuid="B6B08EB8-B16D-4C62-BDA7-3A9698C9B27C" VersionGuid="B6B08EB8-B16D-4C62-BDA7-3A9698C9B27C" xmlns="http://www.genicam.org/GenApi/Version_1_1">
      <Category Name="Root"/>)";
    const std::string allAxes = R"(<Enumeration Name="ChunkScan3dCoordinateSelector"><EnumEntry Name="CoordinateA"><Value>0</Value></EnumEntry><EnumEntry Name="CoordinateB"><Value>1</Value></EnumEntry><EnumEntry Name="CoordinateC"><Value>2</Value></EnumEntry><Value>0</Value></Enumeration>)";
    const std::string aOnly = R"(<Enumeration Name="ChunkScan3dCoordinateSelector"><ImposedAccessMode>RO</ImposedAccessMode><EnumEntry Name="CoordinateA"><Value>0</Value></EnumEntry><Value>0</Value></Enumeration>)";
    const std::string scale = R"(<Float Name="ChunkScan3dCoordinateScale"><Value>0.2</Value></Float>)";
    const std::string offset = R"(<Float Name="ChunkScan3dCoordinateOffset"><Value>0.3</Value></Float>)";
    const std::string validity = R"(<Boolean Name="ChunkScan3dInvalidDataFlag"><Value>1</Value></Boolean><Float Name="ChunkScan3dInvalidDataValue"><Value>5</Value></Float>)";
    const auto check = [&](const auto& snapshot, const std::string& selector, const std::string& facts,
                           bool compatible, bool onlyA) {
      onegen::NodeMap nodes;
      onegen::load_string_nodemap(nodes, (xml + selector + facts + "</RegisterDescription>").c_str());
      input.scan3d_geometry = onegen::read_scan3d_geometry(nodes, "Chunk", &snapshot);
      assert(input.scan3d_geometry && !input.scan3d_geometry->calibrated_axes[0]);
      onegen::merge_scan3d_baseline_axes(*input.scan3d_geometry, snapshot);
      const auto& merged = *input.scan3d_geometry;
      assert(merged.calibrated_axes[0] == compatible);
      assert(merged.calibrated_axes[1] == (compatible || onlyA));
      assert(merged.calibrated_axes[2]);
      assert(nodes.find("ChunkScan3dCoordinateSelector").get_enum() == "CoordinateA");
      const auto converted = convertOwned(reportFixture(input), localSource);
      assert(converted.frame && converted.frame->hasRangeFrame());
      const auto& range = converted.frame->ranges().front().payload;
      assert(range.usesPixelGridXY() != compatible);
      assert(range.lengthUnit == (compatible ? GraphicsLengthUnit::Millimeter : GraphicsLengthUnit::Unspecified));
      if (compatible) assert(range.xScale == snapshot.scale[0] && range.yScale == snapshot.scale[1]);
      else assert(range.rangeField.domain == MeasurementValueDomain::Native);
      const auto& original = sourceComponent(*converted.frame, 0);
      assert(bytesEqual(original.payload.partBytes.front(), input.parts.front().payload));
      for (const std::string axis : {"A", "B"}) {
        const auto prefix = "GenICam.Scan3dCoordinate" + axis + ".";
        const auto& attrs = original.descriptor.capture.attributes;
        if (onlyA && axis == "B") {
          assert(!attrs.find(prefix + "Scale"));
          continue;
        }
        if (facts == scale) assert(attrs.find(prefix + "Scale")->real == 0.2);
        else if (facts == offset) assert(attrs.find(prefix + "Offset")->real == 0.3);
        else {
          assert(attrs.find(prefix + "InvalidFlag")->integer == 1);
          assert(attrs.find(prefix + "InvalidValue")->real == 5);
        }
      }
    };
    check(baseline, allAxes, scale, false, false);
    check(baseline, allAxes, offset, false, false);
    check(baseline, allAxes, validity, false, false);
    check(baseline, aOnly, scale, false, true); // no independent C observations
    auto compatible = baseline;
    compatible.scale = {0.2,0.2,0.2};
    check(compatible, allAxes, scale, true, false);
  }

  onegen::Frame spherical;
  spherical.scan3d_geometry.emplace();
  spherical.scan3d_geometry->output_mode = "CalibratedABC_Grid";
  spherical.scan3d_geometry->coordinate_system = "Spherical";
  spherical.scan3d_geometry->distance_unit = "Millimeter";
  onegen::Frame::Part abc;
  abc.width = 1; abc.height = 1; abc.stride = 12; abc.data_type = 5; abc.data_format = 0x026000c0;
  const float polar[] = {0.F, 0.F, 2.F};
  abc.payload.resize(12);
  std::memcpy(abc.payload.data(), polar, sizeof(polar));
  spherical.parts = {abc};
  const auto sphere = convertOwned(reportFixture(spherical), localSource);
  assert(sphere.frame && sphere.frame->hasRangeFrame());
  assert(physicalValue(*sphere.frame, sphere.frame->ranges().front().payload.x, 0, 0) == 0.0);
  assert(physicalValue(*sphere.frame, sphere.frame->ranges().front().payload.y, 0, 0) == 0.0);
  assert(physicalValue(*sphere.frame, sphere.frame->ranges().front().payload.z, 0, 0) == 2.0);

  onegen::Frame cylindrical = spherical;
  cylindrical.scan3d_geometry->coordinate_system = "Cylindrical";
  const float cyl[] = {0.F, 3.F, 2.F};
  std::memcpy(cylindrical.parts[0].payload.data(), cyl, sizeof(cyl));
  const auto cylinder = convertOwned(reportFixture(cylindrical), localSource);
  assert(cylinder.frame && cylinder.frame->hasRangeFrame());
  assert(physicalValue(*cylinder.frame, cylinder.frame->ranges().front().payload.x, 0, 0) == 2.0);
  assert(physicalValue(*cylinder.frame, cylinder.frame->ranges().front().payload.y, 0, 0) == 3.0);
  assert(physicalValue(*cylinder.frame, cylinder.frame->ranges().front().payload.z, 0, 0) == 0.0);

  // Nontrivial spherical and cylindrical points are computed in double, then stored as float.
  {
    onegen::Frame polarFrame = spherical;
    const double theta = 0.5, second = 0.7, rho = 2.5;
    const float samples[] = {static_cast<float>(theta), static_cast<float>(second), static_cast<float>(rho)};
    std::memcpy(polarFrame.parts[0].payload.data(), samples, sizeof(samples));
    const auto computedSphere = convertOwned(reportFixture(polarFrame), localSource);
    assert(computedSphere.frame && computedSphere.frame->hasRangeFrame());
    const auto& range = computedSphere.frame->ranges().front().payload;
    const double sx = rho * std::sin(second) * std::cos(theta);
    const double sy = rho * std::sin(second) * std::sin(theta);
    const double sz = rho * std::cos(second);
    assert(physicalValue(*computedSphere.frame, range.x, 0, 0) == static_cast<double>(static_cast<float>(sx)));
    assert(physicalValue(*computedSphere.frame, range.y, 0, 0) == static_cast<double>(static_cast<float>(sy)));
    assert(physicalValue(*computedSphere.frame, range.z, 0, 0) == static_cast<double>(static_cast<float>(sz)));

    auto polarCylinder = polarFrame;
    polarCylinder.scan3d_geometry->coordinate_system = "Cylindrical";
    const double yAxis = 3.0;
    const float cylSamples[] = {static_cast<float>(theta), static_cast<float>(yAxis), static_cast<float>(rho)};
    std::memcpy(polarCylinder.parts[0].payload.data(), cylSamples, sizeof(cylSamples));
    const auto computedCylinder = convertOwned(reportFixture(polarCylinder), localSource);
    assert(computedCylinder.frame && computedCylinder.frame->hasRangeFrame());
    const auto& cRange = computedCylinder.frame->ranges().front().payload;
    assert(physicalValue(*computedCylinder.frame, cRange.x, 0, 0)
        == static_cast<double>(static_cast<float>(rho * std::cos(theta))));
    assert(physicalValue(*computedCylinder.frame, cRange.y, 0, 0)
        == static_cast<double>(static_cast<float>(yAxis)));
    assert(physicalValue(*computedCylinder.frame, cRange.z, 0, 0)
        == static_cast<double>(static_cast<float>(rho * std::sin(theta))));
  }

  onegen::Frame meterCloud = spherical;
  meterCloud.scan3d_geometry->output_mode = "CalibratedABC_PointCloud";
  meterCloud.scan3d_geometry->coordinate_system = "Cartesian";
  meterCloud.scan3d_geometry->distance_unit = "Meter";
  const float meterAbc[] = {1.F, 2.F, 3.F};
  std::memcpy(meterCloud.parts[0].payload.data(), meterAbc, sizeof(meterAbc));
  const auto meterPoints = convertOwned(reportFixture(meterCloud), localSource);
  assert(meterPoints.frame && meterPoints.frame->hasRangeFrame() && !meterPoints.frame->hasPointCloud());
  {
    const auto& range = meterPoints.frame->ranges().front().payload;
    assert(range.canDerivePointCloud());
    assert(range.lengthUnit == GraphicsLengthUnit::Millimeter);
    assert(physicalValue(*meterPoints.frame, range.x, 0, 0) == 1000.0);
    assert(physicalValue(*meterPoints.frame, range.y, 0, 0) == 2000.0);
    assert(physicalValue(*meterPoints.frame, range.z, 0, 0) == 3000.0);
    assert(range.xyCoordinateMode == RangeFrameXYCoordinateMode::ExplicitXY);
    assert(range.xScale == 1 && range.yScale == 1 && range.xOffset == 0 && range.yOffset == 0);
  }

  onegen::Frame confidenceBits;
  confidenceBits.parts = {scalarPart(0x012000bf, 5, {0, 1, 2, 3}), {}};
  confidenceBits.parts[1].width = 2; confidenceBits.parts[1].height = 2;
  confidenceBits.parts[1].stride = 2; confidenceBits.parts[1].data_type = 9;
  confidenceBits.parts[1].data_format = 0x010800c4;
  confidenceBits.parts[1].payload = {1, 0, 3, 0};
  confidenceBits.scan3d_geometry.emplace();
  confidenceBits.scan3d_geometry->distance_unit = "Millimeter";
  confidenceBits.scan3d_geometry->output_mode = "CalibratedC";
  confidenceBits.scan3d_geometry->scale = {1, 1, 0.5};
  confidenceBits.scan3d_geometry->offset = {0, 0, -1};
  const auto bitConfidence = convertOwned(reportFixture(confidenceBits), localSource);
  assert(bitConfidence.frame && bitConfidence.frame->hasRangeFrame());
  assert(bitConfidence.frame->ranges().size() == 1U);
  {
    const auto& range = bitConfidence.frame->ranges().front().payload;
    assert(range.confidence && range.confidenceField.bitsPerSample == 1U);
    assert(physicalValue(*bitConfidence.frame, range.confidence, 0, 0) == 1.0);
    assert(physicalValue(*bitConfidence.frame, range.confidence, 1, 0) == 0.0);
    assert(physicalValue(*bitConfidence.frame, range.confidence, 0, 1) == 1.0);
    assert(physicalValue(*bitConfidence.frame, range.confidence, 1, 1) == 0.0);
  }
  confidenceBits.parts[1].data_format = 0x010100c5;
  confidenceBits.parts[1].stride = 1;
  confidenceBits.parts[1].payload = {0x05, 0x05};
  const auto packedConfidence = convertOwned(reportFixture(confidenceBits), localSource);
  assert(packedConfidence.frame && packedConfidence.frame->hasRangeFrame());
  {
    const auto& range = packedConfidence.frame->ranges().front().payload;
    assert(range.confidence && range.confidenceField.bitsPerSample == 1U);
    assert(physicalValue(*packedConfidence.frame, range.confidence, 0, 0) == 1.0);
    assert(physicalValue(*packedConfidence.frame, range.confidence, 1, 0) == 0.0);
    assert(physicalValue(*packedConfidence.frame, range.confidence, 0, 1) == 1.0);
    assert(physicalValue(*packedConfidence.frame, range.confidence, 1, 1) == 0.0);
  }

  onegen::Frame packedAc;
  packedAc.parts.resize(1);
  packedAc.parts[0].width = 1; packedAc.parts[0].height = 1; packedAc.parts[0].stride = 3;
  packedAc.parts[0].data_type = 5; packedAc.parts[0].data_format = 0x021400f0;
  packedAc.parts[0].payload = {0x01, 0x08, 0x00};
  packedAc.scan3d_geometry.emplace();
  packedAc.scan3d_geometry->output_mode = "RectifiedAC";
  packedAc.scan3d_geometry->distance_unit = "Millimeter";
  packedAc.scan3d_geometry->scale = {1, 1, 1};
  packedAc.scan3d_geometry->offset = {0, 5, 0};
  const auto rectifiedAc = convertOwned(reportFixture(packedAc), localSource);
  assert(rectifiedAc.frame && rectifiedAc.frame->hasRangeFrame());
  {
    const auto& range = rectifiedAc.frame->ranges().front().payload;
    assert(physicalValue(*rectifiedAc.frame, range.x, 0, 0) == 1.0);
    assert(physicalValue(*rectifiedAc.frame, range.y, 0, 0) == 5.0);
    assert(physicalValue(*rectifiedAc.frame, range.z, 0, 0) == 2.0);
  }
  packedAc.scan3d_geometry->output_mode = "CalibratedAC";
  const auto calibratedAc = convertOwned(reportFixture(packedAc), localSource);
  assert(calibratedAc.frame && calibratedAc.frame->hasRangeFrame());
  assert(physicalValue(*calibratedAc.frame, calibratedAc.frame->ranges().front().payload.z, 0, 0) == 2.0);
  assert(physicalValue(*calibratedAc.frame, calibratedAc.frame->ranges().front().payload.y, 0, 0) == 5.0);

  // Rows without samples can have a scale of 0, because the device did not move between them. A and C cannot.
  packedAc.parts[0].height = 2;
  packedAc.parts[0].payload = {0x01, 0x08, 0x00, 0x03, 0x10, 0x00};
  packedAc.scan3d_geometry->scale = {1, 0, 1};
  {
    const auto still = convertOwned(reportFixture(packedAc), localSource);
    assert(still.frame && still.frame->hasRangeFrame() && still.anomalies.total() == 0U);
    const auto& range = still.frame->ranges().front().payload;
    assert(range.y.scale == 1.0);
    for (const int row : {0, 1}) assert(physicalValue(*still.frame, range.y, 0, row) == 5.0);
    assert(physicalValue(*still.frame, range.x, 0, 1) == 3.0);
  }
  {
    auto polar = packedAc;
    polar.scan3d_geometry->coordinate_system = "Cylindrical";
    const auto still = convertOwned(reportFixture(polar), localSource);
    assert(still.frame && still.frame->hasRangeFrame() && still.anomalies.total() == 0U);
    const auto& range = still.frame->ranges().front().payload;
    for (const int row : {0, 1}) assert(physicalValue(*still.frame, range.y, 0, row) == 5.0);
    assert(physicalValue(*still.frame, range.x, 0, 0) == static_cast<float>(2.0 * std::cos(1.0)));
    assert(physicalValue(*still.frame, range.z, 0, 0) == static_cast<float>(2.0 * std::sin(1.0)));

    polar.scan3d_geometry->coordinate_system = "Spherical";
    const auto sphere = convertOwned(reportFixture(polar), localSource);
    assert(sphere.frame && sphere.frame->hasRangeFrame() && sphere.anomalies.total() == 0U);
    assert(physicalValue(*sphere.frame, sphere.frame->ranges().front().payload.z, 0, 0)
        == static_cast<float>(2.0 * std::cos(5.0)));

    // The samples of A and C still need a scale.
    for (const std::size_t axis : {0U, 2U}) {
      auto unscaled = polar;
      unscaled.scan3d_geometry->scale[axis] = 0.0;
      const auto refused = convertOwned(reportFixture(unscaled), localSource);
      assert(refused.frame && !refused.frame->hasRangeFrame());
      assert(refused.anomalies.count(OneGenAnomaly::InvalidCalibration) == 1U);
    }
  }
  // Encoder-dependent line scan has no reported per-row encoder positions.
  {
    auto lineScan = packedAc;
    lineScan.scan3d_geometry->output_mode = "CalibratedAC_Linescan";
    const auto unsupported = convertOwned(reportFixture(lineScan), localSource);
    assert(unsupported.frame && unsupported.anomalies.count(OneGenAnomaly::UnsupportedGeometry) == 1U);
    assert(!unsupported.frame->hasRangeFrame());
    assert(bytesEqual(sourceComponent(*unsupported.frame, 0).payload.partBytes.front(), lineScan.parts.front().payload));
  }
  packedAc.scan3d_geometry->scale = {0, 1, 1};
  {
    const auto unscaled = convertOwned(reportFixture(packedAc), localSource);
    assert(unscaled.frame && !unscaled.frame->hasRangeFrame());
    assert(unscaled.anomalies.count(OneGenAnomaly::InvalidCalibration) == 1U);
  }

  onegen::Frame planar64;
  planar64.scan3d_geometry.emplace();
  planar64.scan3d_geometry->output_mode = "CalibratedABC_Grid";
  planar64.scan3d_geometry->distance_unit = "Millimeter";
  const std::uint64_t plane64[] = {0x01400126, 0x01400127, 0x01400128};
  const double planeSamples[] = {1.0, 2.0, 3.0};
  for (unsigned axis = 0; axis < 3; ++axis) {
    onegen::Frame::Part plane;
    plane.width = 1; plane.height = 1; plane.stride = 8; plane.data_type = 5;
    plane.data_format = plane64[axis];
    plane.payload.resize(8);
    std::memcpy(plane.payload.data(), &planeSamples[axis], 8);
    planar64.parts.push_back(std::move(plane));
  }
  const auto assembled64 = convertOwned(reportFixture(planar64), localSource);
  assert(assembled64.frame && assembled64.frame->hasRangeFrame());
  assert(physicalValue(*assembled64.frame, assembled64.frame->ranges().front().payload.x, 0, 0) == 1.0);
  assert(physicalValue(*assembled64.frame, assembled64.frame->ranges().front().payload.y, 0, 0) == 2.0);
  assert(physicalValue(*assembled64.frame, assembled64.frame->ranges().front().payload.z, 0, 0) == 3.0);

  onegen::Frame sphereRectified;
  sphereRectified.parts = {scalarPart(0x012000bf, 5, {2, 2, 2, 2})};
  sphereRectified.scan3d_geometry.emplace();
  sphereRectified.scan3d_geometry->output_mode = "RectifiedC";
  sphereRectified.scan3d_geometry->coordinate_system = "Spherical";
  sphereRectified.scan3d_geometry->distance_unit = "Millimeter";
  sphereRectified.scan3d_geometry->scale = {2, 3, 1};
  sphereRectified.scan3d_geometry->offset = {0, 0, 0};
  const auto sphereGrid = convertOwned(reportFixture(sphereRectified), localSource);
  assert(sphereGrid.frame && sphereGrid.frame->hasRangeFrame());
  {
    const auto& range = sphereGrid.frame->ranges().front().payload;
    assert(physicalValue(*sphereGrid.frame, range.x, 0, 0) == 0.0);
    assert(physicalValue(*sphereGrid.frame, range.y, 0, 0) == 0.0);
    assert(physicalValue(*sphereGrid.frame, range.z, 0, 0) == 2.0);
    // The angles per column and row are not a pitch of X/Y.
    assert(range.xyCoordinateMode == RangeFrameXYCoordinateMode::ExplicitXY);
    assert(range.xScale == 1 && range.yScale == 1);
  }

  multipart.scan3d_geometry->distance_unit.clear();
  {
    // Without a known unit the values and the calibration stay as they are, and no unit is claimed.
    const auto unitScene = convertOwned(reportFixture(multipart), localSource);
    assert(unitScene.frame && unitScene.frame->hasRangeFrame());
    assert(unitScene.frame->ranges().front().payload.lengthUnit == GraphicsLengthUnit::Unspecified);
    assert(unitScene.anomalies.count(OneGenAnomaly::UnsupportedUnit) == 1U);
    assert(unitScene.anomalies.total() == 1U);
  }
}

void anomaliesAndShortBuffers()
{
  RecordingContextSource localSource;

  // An unknown reported format retains its original identity and complete bytes.
  struct UnknownCase { std::uint64_t pfnc; };
  const UnknownCase unknownCases[] = {
    {0x01080999}, {0x01100999}, {0x02180999}, {0x02200999}, {0x01400999}
  };
  for (const auto& unknownCase : unknownCases) {
    onegen::Frame frameSource;
    frameSource.width = 4; frameSource.height = 2;
    frameSource.pixel_format = unknownCase.pfnc;
    const auto bytesPerPixel = static_cast<std::size_t>((unknownCase.pfnc >> 16U) & 0xffU) / 8U;
    frameSource.stride = 4 * bytesPerPixel;
    frameSource.payload.assign(frameSource.stride * 2, 0x5a);
    const auto fitted = convertOwned(reportFixture(frameSource), localSource);
    assert(fitted.frame && !fitted.frame->hasImage() && fitted.frame->sourceComponents().size() == 1U);
    const auto& original = sourceComponent(*fitted.frame, 0).payload;
    assert(original.layout.format && original.layout.format->code == unknownCase.pfnc);
    assert(bytesEqual(original.partBytes.front(), frameSource.payload));
    assert(fitted.anomalies.total() == 1U
        && fitted.anomalies.count(OneGenAnomaly::UnknownFormat) == 1U);
  }

  // A short buffer is kept at its received size; samples past the end are invalid, not zero.
  {
    onegen::Frame shortFrame;
    shortFrame.width = 4; shortFrame.height = 4; shortFrame.stride = 4;
    shortFrame.pixel_format = 0x01080001;
    shortFrame.payload.assign(10, 0x7f);
    const auto fitted = convertOwned(reportFixture(shortFrame), localSource);
    assert(fitted.frame && fitted.frame->hasImage());
    const auto& image = fitted.frame->images().front().payload;
    assert(image.width == 4 && image.height == 4);
    assert(sourceComponent(*fitted.frame, 0).payload.partBytes.front().size() == 10U);
    assert(bytesEqual(sourceComponent(*fitted.frame, 0).payload.partBytes.front(), shortFrame.payload));
    assert(fitted.anomalies.total() == 1U
        && fitted.anomalies.count(OneGenAnomaly::MissingBytes) == 1U);
    for (int row = 0; row < image.height; ++row)
      for (int col = 0; col < image.width; ++col) {
        const int index = row * image.width + col;
        const auto value = stored(*fitted.frame, image.channels[0], col, row);
        if (index < 10) assert(value.has_value() && *value == 0x7f);
        else assert(!value.has_value());
      }
  }

  // A short range keeps its declared size and marks missing samples invalid.
  {
    onegen::Frame shortRange;
    shortRange.width = 2; shortRange.height = 2; shortRange.stride = 4;
    shortRange.pixel_format = 0x011000b8;
    shortRange.payload = {5, 0, 6, 0, 7, 0};
    shortRange.scan3d_geometry.emplace();
    shortRange.scan3d_geometry->distance_unit = "Millimeter";
    shortRange.scan3d_geometry->output_mode = "CalibratedC";
    const auto rangeFrame = convertOwned(reportFixture(shortRange), localSource);
    assert(rangeFrame.frame && rangeFrame.frame->hasRangeFrame());
    const auto& range = rangeFrame.frame->ranges().front().payload;
    assert(range.width == 2 && range.height == 2);
    assert(physicalValue(*rangeFrame.frame, range.z, 0, 0) == 5.0);
    assert(physicalValue(*rangeFrame.frame, range.z, 1, 0) == 6.0);
    assert(physicalValue(*rangeFrame.frame, range.z, 0, 1) == 7.0);
    assert(!physical(*rangeFrame.frame, range.z, 1, 1).has_value());
    assert(!stored(*rangeFrame.frame, range.z.samples, 1, 1).has_value());
    assert(sourceComponent(*rangeFrame.frame, 0).payload.partBytes.front().size() == 6U);
    assert(rangeFrame.anomalies.total() == 1U
        && rangeFrame.anomalies.count(OneGenAnomaly::MissingBytes) == 1U);
  }

  // An incomplete buffer keeps its declared height; the missing tail is invalid, not cleared.
  {
    onegen::Frame incomplete;
    incomplete.width = 4; incomplete.height = 4; incomplete.stride = 4;
    incomplete.pixel_format = 0x01080001;
    incomplete.buffer_info.incomplete = true;
    incomplete.buffer_info.delivered_image_height = 3;
    incomplete.payload.assign(14, 0x33);
    const auto fitted = convertOwned(reportFixture(incomplete), localSource);
    assert(fitted.frame && fitted.frame->hasImage());
    const auto& image = fitted.frame->images().front().payload;
    assert(image.width == 4 && image.height == 4);
    assert(sourceComponent(*fitted.frame, 0).payload.partBytes.front().size() == 14U);
    assert(sourceComponent(*fitted.frame, 0).payload.layout.extent
        && sourceComponent(*fitted.frame, 0).payload.layout.extent->height == 4U);
    const auto ref = image.channels[0];
    assert(storedValue(*fitted.frame, ref, 1, 3) == 0x33);
    assert(!stored(*fitted.frame, ref, 2, 3).has_value());
    assert(!stored(*fitted.frame, ref, 3, 3).has_value());
    assert(fitted.anomalies.total() == 1U
        && fitted.anomalies.count(OneGenAnomaly::MissingBytes) == 1U);
  }

  // Rows closer together than their samples need stay originals only.
  {
    onegen::Frame narrow;
    narrow.width = 4; narrow.height = 3; narrow.stride = 2;
    narrow.pixel_format = 0x01080001;
    narrow.payload = {1, 2, 3, 4, 5, 6};
    const auto fitted = convertOwned(reportFixture(narrow), localSource);
    assert(fitted.frame && !fitted.frame->hasImage());
    assert(bytesEqual(sourceComponent(*fitted.frame, 0).payload.partBytes.front(), narrow.payload));
    assert(fitted.anomalies.total() == 1U
        && fitted.anomalies.count(OneGenAnomaly::ShortRows) == 1U);
    assert(fitted.frame->read(GraphicsChannelRef{"source.0", 0U}).problem() != nullptr);

    onegen::Frame huge = narrow;
    huge.stride = static_cast<std::size_t>(std::numeric_limits<int>::max()) + 100U;
    const auto hugeFrame = convertOwned(reportFixture(huge), localSource);
    assert(hugeFrame.frame && hugeFrame.frame->hasImage());
    const auto hugeLayout = sourceComponent(*hugeFrame.frame, 0).payload.layout;
    assert(hugeLayout.parts.front().raster
        && hugeLayout.parts.front().raster->rowStrideBits == std::uint64_t{huge.stride} * 8U);
    const auto hugeRef = imageChannel(*hugeFrame.frame, 0U, 0U);
    assert(storedValue(*hugeFrame.frame, hugeRef, 0, 0) == 1);
    assert(storedValue(*hugeFrame.frame, hugeRef, 3, 0) == 4);
    assert(!stored(*hugeFrame.frame, hugeRef, 0, 1).has_value());
    assert(hugeFrame.anomalies.total() == 1U
        && hugeFrame.anomalies.count(OneGenAnomaly::MissingBytes) == 1U);

    // Unknown dimensions retain source bytes without an invented raster.
    onegen::Frame empty = narrow;
    empty.width = 0;
    const auto dimensionFrame = convertOwned(reportFixture(empty), localSource);
    assert(dimensionFrame.frame && !dimensionFrame.frame->hasImage()
        && dimensionFrame.frame->sourceComponents().size() == 1U);
    assert(bytesEqual(sourceComponent(*dimensionFrame.frame, 0).payload.partBytes.front(), empty.payload));
    assert(dimensionFrame.anomalies.count(OneGenAnomaly::InvalidSize) == 1U);
  }

  // One bad part never removes another: every other part still publishes, and an absent part is only described.
  {
    onegen::Frame parts;
    onegen::Frame::Part good;
    good.width = 2; good.height = 2; good.stride = 2; good.data_type = 1; good.data_format = 0x01080001;
    good.payload = {1, 2, 3, 4};
    auto truncated = good; truncated.payload = {9, 9, 9};
    auto unknown = good; unknown.data_format = 0x01100999; unknown.stride = 4; unknown.payload.assign(8, 7);
    auto absent = good; absent.payload.clear(); absent.source_id = 7; absent.purpose_id = 9;
    absent.reported_layout.part_data_size = 4U;
    parts.parts = {good, truncated, unknown, absent};
    const auto fitted = convertOwned(reportFixture(parts), localSource);
    assert(fitted.frame && fitted.frame->images().size() == 2
        && fitted.frame->sourceComponents().size() == 3U);
    assert(bytesEqual(sourceComponent(*fitted.frame, 2).payload.partBytes.front(), unknown.payload));
    assert(fitted.rejection.find("part=3 ") != std::string::npos);
    const auto* missing = fitted.frame->metadata().attributes.find("GenTL.BUFFER_PART_INFO.missing.3");
    assert(missing && missing->type == GraphicsAttributeType::Text
        && missing->text.find("retainedBytes=0") != std::string::npos
        && missing->text.find("DATA_SIZE=4") != std::string::npos
        && missing->text.find("SOURCE_ID=7") != std::string::npos
        && missing->text.find("DATA_PURPOSE_ID=9") != std::string::npos
        && missing->text.find("WIDTH=2") != std::string::npos
        && missing->text.find("HEIGHT=2") != std::string::npos);
    // A declared zero size and unavailable size are retained separately from the safe span.
    for (const auto size : {std::optional<std::uint64_t>{0U}, std::optional<std::uint64_t>{}}) {
      auto different = reportFixture(parts);
      different.parts[3].reported_layout.part_data_size = size;
      const auto converted = convertOwned(different, localSource);
      assert(converted.frame);
      const auto* descriptor = converted.frame->metadata().attributes.find("GenTL.BUFFER_PART_INFO.missing.3");
      assert(descriptor && descriptor->text.find("retainedBytes=0") != std::string::npos);
      assert((descriptor->text.find("DATA_SIZE=0") != std::string::npos) == size.has_value());
    }
    assert(fitted.rejection.find("part=1 ") == std::string::npos);
    assert(fitted.anomalies.count(OneGenAnomaly::MissingBytes) == 1U);
    assert(fitted.anomalies.count(OneGenAnomaly::UnknownFormat) == 1U);
    assert(fitted.anomalies.total() == 2U);
    assert(storedValue(*fitted.frame, imageChannel(*fitted.frame, 1U, 0U), 0, 1) == 9);
    assert(!stored(*fitted.frame, imageChannel(*fitted.frame, 1U, 0U), 1, 1).has_value());

    // Nothing is published only when no part has any bytes.
    auto none = parts;
    for (auto& part : none.parts) part.payload.clear();
    const auto noneFrame = convertOwned(reportFixture(none), localSource);
    assert(!noneFrame.frame);
    assert(noneFrame.rejection.find("no part with data") != std::string::npos);

    // Each anomalous part is still counted; there is no fixed capacity overflow.
    onegen::Frame many;
    for (int i = 0; i < 12; ++i) many.parts.push_back(unknown);
    const auto manyFrame = convertOwned(reportFixture(many), localSource);
    assert(manyFrame.frame && manyFrame.frame->images().empty()
        && manyFrame.frame->sourceComponents().size() == 12U);
    for (const auto& resource : manyFrame.frame->sourceComponents())
      assert(bytesEqual(resource.payload.partBytes.front(), unknown.payload));
    assert(manyFrame.anomalies.count(OneGenAnomaly::UnknownFormat) == 12U);
    assert(manyFrame.anomalies.total() == 12U);
  }

  // An auxiliary part never removes its range; a range without calibration is published as raw bytes.
  {
    onegen::Frame ranged;
    ranged.scan3d_geometry.emplace();
    ranged.scan3d_geometry->distance_unit = "Millimeter";
    ranged.scan3d_geometry->output_mode = "CalibratedC";
    onegen::Frame::Part c;
    c.width = 2; c.height = 1; c.stride = 4; c.data_type = 5; c.data_format = 0x011000b8; c.payload = {1, 0, 2, 0};
    onegen::Frame::Part intensity;
    intensity.width = 2; intensity.height = 1; intensity.stride = 4; intensity.data_type = 1; intensity.data_format = 0x01100007;
    intensity.payload = {3, 0}; // one 16-bit sample only
    ranged.parts = {c, intensity};
    const auto scene = convertOwned(reportFixture(ranged), localSource);
    assert(scene.frame && scene.frame->hasRangeFrame());
    {
      const auto& range = scene.frame->ranges().front().payload;
      assert(range.intensity && range.intensityField.bitsPerSample == 16U);
      assert(physicalValue(*scene.frame, range.intensity, 0, 0) == 3.0);
      assert(!physical(*scene.frame, range.intensity, 1, 0).has_value());
    }
    // The intensity part is also an image of its own; one anomaly is counted for the part.
    assert(scene.frame->images().size() == 1U);
    assert(storedValue(*scene.frame, imageChannel(*scene.frame, 0U, 0U), 0, 0) == 3.0);
    assert(!stored(*scene.frame, imageChannel(*scene.frame, 0U, 0U), 1, 0).has_value());
    assert(scene.anomalies.total() == 1U
        && scene.anomalies.count(OneGenAnomaly::MissingBytes) == 1U);

    onegen::Frame abc;
    onegen::Frame::Part abcPart;
    abcPart.width = 1; abcPart.height = 1; abcPart.stride = 12; abcPart.data_type = 5; abcPart.data_format = 0x026000c0;
    abcPart.payload.assign(12, 1);
    abc.parts = {abcPart};
    const auto rawAbc = convertOwned(reportFixture(abc), localSource);
    assert(rawAbc.frame && !rawAbc.frame->hasImage() && !rawAbc.frame->hasRangeFrame()
        && rawAbc.frame->sourceComponents().size() == 1U);
    assert(bytesEqual(sourceComponent(*rawAbc.frame, 0).payload.partBytes.front(), abcPart.payload));
    assert(rawAbc.anomalies.count(OneGenAnomaly::MissingCalibration) == 1U);
    assert(rawAbc.anomalies.total() == 1U);
  }
}

void captureFacts()
{
  RecordingContextSource localSource;
  onegen::Frame timed;
  timed.width = 2; timed.height = 2; timed.stride = 2;
  timed.pixel_format = 0x01080001;
  timed.payload = {1, 2, 3, 4};
  const auto captureOf = [&](const onegen::Frame& frameSource) {
    const auto result = convertOwned(reportFixture(frameSource), localSource);
    assert(result.frame && result.frame->hasImage());
    return result.frame->images().front().descriptor.capture;
  };
  assert(captureOf(timed).time.clock == GraphicsClock::NoClock);
  assert(captureOf(timed).camera.model.empty());
  const auto initialCapture = captureOf(timed);
  assert(!initialCapture.attributes.find(GraphicsAttributeName::ExposureTime)
      && !initialCapture.attributes.find("incomplete"));
  const auto* order = initialCapture.attributes.find("GenTL.BUFFER_INFO_PIXEL_ENDIANNESS");
  assert(order && order->integer == 1);
  timed.timestamp = 500;
  timed.timestamp_present = true;
  assert(captureOf(timed).time.ticks == 500 && captureOf(timed).time.ticksPerSecond == 0);
  assert(captureOf(timed).time.clock == GraphicsClock::Device && !captureOf(timed).time.nanoseconds());
  timed.timestamp_frequency = 1000;
  assert(captureOf(timed).time.ticksPerSecond == 1000 && captureOf(timed).time.nanoseconds() == 500000000U);
  timed.timestamp_ns = 1234;
  timed.timestamp_ns_present = true;
  assert(captureOf(timed).time.ticks == 1234 && captureOf(timed).time.ticksPerSecond == 1000000000U);
  assert(captureOf(timed).time.nanoseconds() == 1234U);
  timed.exposure_time_us = 2500.5;
  const auto exposed = captureOf(timed);
  const auto* exposure = exposed.attributes.find(GraphicsAttributeName::ExposureTime);
  assert(exposure && exposure->real == 2500.5 && exposure->unit == "us");
  assert(!exposed.attributes.find("incomplete"));

  // The camera and an incomplete buffer are stated on every resource, on both paths.
  const GraphicsCamera camera{"Maker", "Model", "SN-1", {}};
  const auto marked = [](const GraphicsCaptureInfo& capture) {
    const auto* incomplete = capture.attributes.find("incomplete");
    const auto* received = capture.attributes.find("receivedBytes");
    const auto* expected = capture.attributes.find("expectedBytes");
    return incomplete && incomplete->integer == 1
        && received && received->integer == 6 && received->unit == "B"
        && expected && expected->integer == 8 && expected->unit == "B"
        && capture.camera.vendor == "Maker" && capture.camera.model == "Model"
        && capture.camera.serialNumber == "SN-1";
  };
  const auto incomplete = [](onegen::Frame& frame) {
    frame.buffer_info.incomplete = true;
    frame.buffer_info.size_filled = 6;
    frame.buffer_info.data_size = 8;
  };
  onegen::Frame image;
  image.width = 2; image.height = 2; image.stride = 2;
  image.pixel_format = 0x01080001; image.payload = {1, 2, 3, 4};
  incomplete(image);
  const auto imageResult = convertOwned(reportFixture(image), localSource, camera);
  assert(imageResult.frame && imageResult.frame->hasImage());
  assert(marked(imageResult.frame->images().front().descriptor.capture));
  assert(marked(sourceComponent(*imageResult.frame, 0).descriptor.capture));

  onegen::Frame multipart;
  incomplete(multipart);
  multipart.scan3d_geometry.emplace();
  multipart.scan3d_geometry->distance_unit = "Millimeter";
  multipart.scan3d_geometry->output_mode = "CalibratedC";
  onegen::Frame::Part c;
  c.width = 2; c.height = 1; c.stride = 4; c.data_type = 5; c.data_format = 0x011000b8; c.payload = {1, 0, 2, 0};
  onegen::Frame::Part intensity;
  intensity.width = 2; intensity.height = 1; intensity.stride = 2; intensity.data_type = 1;
  intensity.data_format = 0x01080001; intensity.payload = {3, 4};
  multipart.parts = {c, intensity};
  const auto multipartResult = convertOwned(reportFixture(multipart), localSource, camera);
  assert(multipartResult.frame);
  const auto& parts = *multipartResult.frame;
  assert(!parts.ranges().empty() && !parts.images().empty());
  for (const auto& range : parts.ranges()) assert(marked(range.descriptor.capture));
  for (const auto& partImage : parts.images()) assert(marked(partImage.descriptor.capture));
  for (const auto& source : parts.sourceComponents()) assert(marked(source.descriptor.capture));

  onegen::Frame directMeta;
  directMeta.width = 4; directMeta.height = 2; directMeta.stride = 4;
  directMeta.pixel_format = 0x01080001;
  incomplete(directMeta);
  GraphicsFrameBuilder directBuilder(localSource);
  std::uint8_t* const reserved = directBuilder.reserve(8U);
  assert(reserved);
  std::memset(reserved, 1, 8U);
  const auto direct = convertInBuilder(directBuilder, reportFixture(directMeta), {reserved, 8U}, {}, camera);
  assert(direct.frame);
  assert(marked(direct.frame->images().front().descriptor.capture));
  assert(marked(sourceComponent(*direct.frame, 0).descriptor.capture));

  // A count that the producer did not give is left out.
  onegen::Frame unknown = image;
  unknown.buffer_info.incomplete = true;
  unknown.buffer_info.size_filled = 0;
  unknown.buffer_info.data_size = 0;
  const auto flagged = convertOwned(reportFixture(unknown), localSource);
  assert(flagged.frame && flagged.frame->hasImage());
  const auto& attributes = flagged.frame->images().front().descriptor.capture.attributes;
  assert(attributes.find("incomplete") && !attributes.find("receivedBytes")
      && !attributes.find("expectedBytes"));
}

void fixedMemoryCases()
{
  onegen::Frame mono12Meta;
  mono12Meta.width = 2;
  mono12Meta.height = 2;
  mono12Meta.stride = 4;
  mono12Meta.pixel_format = 0x01100005; // Mono12 in 16-bit container

  // Fixed-slot original receipt, including Mono12 and missing samples.
  FixedTestSource mono12Fixed(16U);
  GraphicsFrameBuilder mono12Builder(mono12Fixed);
  std::uint8_t* const mono12Buf = mono12Fixed.data();
  assert(mono12Buf);
  std::memset(mono12Buf, 0xAB, 16U);
  const std::uint16_t pixels[4] = {0x0123U, 0x0456U, 0x0789U, 0x0ABCU};
  std::memcpy(mono12Buf, pixels, 6U); // Short payload: 6 of 8 bytes delivered.
  const auto mono12Conv = convertInBuilder(mono12Builder, reportFixture(mono12Meta), {mono12Buf, 6U});
  assert(mono12Conv.frame && mono12Conv.rejection.empty());
  assert(mono12Conv.anomalies.count(OneGenAnomaly::MissingBytes) == 1U);
  assert(mono12Fixed.fallbackCalls == 0U);
  const auto& mono12Raw = sourceComponent(*mono12Conv.frame, 0).payload.partBytes.front();
  assert(mono12Raw.data() == mono12Buf && mono12Raw.size() == 6U);
  assert(bytesEqual(mono12Raw, std::vector<std::uint8_t>(mono12Buf, mono12Buf + 6U)));
  assert(std::memcmp(mono12Buf, pixels, 6U) == 0);
  assert(mono12Buf[6] == 0xAB && mono12Buf[15] == 0xAB);
  assert(mono12Conv.frame->images().size() == 1U);
  assert(mono12Conv.frame->images().front().payload.width == 2
      && mono12Conv.frame->images().front().payload.height == 2);
  {
    const auto ref = imageChannel(*mono12Conv.frame, 0U, 0U);
    assert(mono12Conv.frame->read(ref).channel().bits == 12U);
    assert(storedValue(*mono12Conv.frame, ref, 0, 0) == 0x123);
    assert(storedValue(*mono12Conv.frame, ref, 1, 0) == 0x456);
    assert(storedValue(*mono12Conv.frame, ref, 0, 1) == 0x789);
    assert(!stored(*mono12Conv.frame, ref, 1, 1).has_value());
  }

  // An incomplete fixed frame retains the received bytes and keeps its marker.
  FixedTestSource incompleteFixed(16U);
  GraphicsFrameBuilder incompleteBuilder(incompleteFixed);
  std::uint8_t* const incBuf = incompleteFixed.data();
  assert(incBuf);
  std::memcpy(incBuf, pixels, 6U);
  std::memset(incBuf + 6U, 0xAB, 10U);
  onegen::Frame incMeta = mono12Meta;
  incMeta.buffer_info.incomplete = true;
  const auto incConv = convertInBuilder(incompleteBuilder, reportFixture(incMeta), {incBuf, 6U});
  assert(incConv.frame && incConv.rejection.empty());
  assert(incConv.anomalies.count(OneGenAnomaly::MissingBytes) == 1U);
  assert(incompleteFixed.fallbackCalls == 0U);
  assert(sourceComponent(*incConv.frame, 0).payload.partBytes.front().data() == incBuf);
  assert(bytesEqual(sourceComponent(*incConv.frame, 0).payload.partBytes.front(),
                    std::vector<std::uint8_t>(incBuf, incBuf + 6U)));
  assert(std::memcmp(incBuf, pixels, 6U) == 0);
  assert(incBuf[6] == 0xAB);
  {
    const auto ref = imageChannel(*incConv.frame, 0U, 0U);
    assert(storedValue(*incConv.frame, ref, 0, 0) == 0x123);
    assert(storedValue(*incConv.frame, ref, 0, 1) == 0x789);
    assert(!stored(*incConv.frame, ref, 1, 1).has_value());
  }
  const auto* const incMark = incConv.frame->images().front().descriptor.capture.attributes.find("incomplete");
  assert(incMark && incMark->integer == 1);

  // Big-endian words keep their fixed bytes and are read as big-endian.
  FixedTestSource beFixed(32U);
  beFixed.data()[0] = 0x12U; beFixed.data()[1] = 0x34U;
  beFixed.data()[2] = 0x56U; beFixed.data()[3] = 0x78U;
  beFixed.data()[4] = 0x9AU; beFixed.data()[5] = 0xBCU;
  beFixed.data()[6] = 0xDEU; beFixed.data()[7] = 0xF0U;
  GraphicsFrameBuilder beBuilder(beFixed);
  onegen::Frame beMeta = mono12Meta;
  beMeta.pixel_endianness = 2;
  const auto beConv = convertInBuilder(beBuilder, reportFixture(beMeta), {beFixed.data(), 8U});
  assert(beConv.frame && beConv.anomalies.total() == 0U && beFixed.fallbackCalls == 0U);
  const auto& beRaw = sourceComponent(*beConv.frame, 0).payload.partBytes.front();
  assert(beRaw.data() == beFixed.data() && beRaw.size() == 8U);
  assert(sourceComponent(*beConv.frame, 0).payload.layout.parts.front().byteOrder
      == GraphicsSampleByteOrder::BigEndian);
  {
    const auto ref = imageChannel(*beConv.frame, 0U, 0U);
    assert(beConv.frame->read(ref).channel().bits == 12U);
    assert(storedValue(*beConv.frame, ref, 0, 0) == (0x1234 & 0xfff));
    assert(storedValue(*beConv.frame, ref, 1, 0) == (0x5678 & 0xfff));
    assert(storedValue(*beConv.frame, ref, 0, 1) == (0x9abc & 0xfff));
    assert(storedValue(*beConv.frame, ref, 1, 1) == (0xdef0 & 0xfff));
  }
  assert(beFixed.data()[0] == 0x12U && beFixed.data()[1] == 0x34U);

  // Two multipart views point into one fixed buffer and stay in place.
  FixedTestSource mpFixed(256U);
  for (std::size_t i = 0U; i < 16U; ++i) mpFixed.data()[i] = static_cast<std::uint8_t>(0x50U + i);
  onegen::Frame mpMeta;
  onegen::Frame::Part imgPart;
  imgPart.data_type = 1U;
  imgPart.data_format = 0x01080001U;
  imgPart.width = 4U;
  imgPart.height = 4U;
  imgPart.stride = 4U;
  reportFixturePart(imgPart);
  std::vector<OneGenPartView> mpViews{{&imgPart, mpFixed.data(), 16U}};
  GraphicsFrameBuilder mpBuilder(mpFixed);
  const auto mpConv = convertInBuilder(mpBuilder, reportFixture(mpMeta), {}, mpViews);
  assert(mpConv.frame && mpConv.frame->firstImage() != nullptr && mpConv.anomalies.total() == 0U);
  assert(mpFixed.fallbackCalls == 0U);
  assert(sourceComponent(*mpConv.frame, 0).payload.partBytes.front().data() == mpFixed.data());
  assert(sourceComponent(*mpConv.frame, 0).payload.partBytes.front().size() == 16U);
  assert(storedValue(*mpConv.frame, imageChannel(*mpConv.frame, 0U, 0U), 0, 0) == 0x50);
  assert(storedValue(*mpConv.frame, imageChannel(*mpConv.frame, 0U, 0U), 3, 3) == 0x5f);
}

void fixedMixedAndLayouts()
{
  RecordingContextSource localSource;

  struct PartShape { std::uint64_t type, format; std::uint32_t width, height; std::size_t stride, bytes; std::uint64_t region; };

  // A buffer with many kinds of parts gives the same frame in place as from a copy, in either byte order.
  const auto compare = [&](const std::vector<PartShape>& shapes, const std::uint32_t endianness,
                           const std::size_t spare) {
    std::size_t total = 0;
    for (const auto& shape : shapes) total += shape.bytes;
    FixedTestSource buffer(total + spare);
    for (std::size_t i = 0; i < total; ++i) buffer.data()[i] = static_cast<std::uint8_t>(i * 7U + 3U);
    onegen::Frame meta;
    meta.pixel_endianness = endianness;
    meta.scan3d_geometry.emplace();
    meta.scan3d_geometry->output_mode = "CalibratedABC_Grid";
    meta.scan3d_geometry->distance_unit = "Millimeter";
    meta.scan3d_geometry->calibrated_axes = {true, true, true};
    meta.scan3d_geometry->scale = {0.5, 0.25, 2.0};
    onegen::Frame copy = meta;
    std::vector<onegen::Frame::Part> described;
    std::vector<OneGenPartView> views;
    std::size_t offset = 0;
    for (const auto& shape : shapes) {
      onegen::Frame::Part part;
      part.data_type = shape.type;
      part.data_format = shape.format;
      part.width = shape.width;
      part.height = shape.height;
      part.stride = shape.stride;
      part.region_id = shape.region;
      reportFixturePart(part);
      described.push_back(part);
      part.payload.assign(buffer.data() + offset, buffer.data() + offset + shape.bytes);
      copy.parts.push_back(std::move(part));
      offset += shape.bytes;
    }
    offset = 0;
    for (std::size_t i = 0; i < shapes.size(); offset += shapes[i++].bytes)
      views.push_back({&described[i], buffer.data() + offset, shapes[i].bytes});

    const auto copied = convertOwned(reportFixture(copy), localSource);
    assert(copied.frame);
    GraphicsFrameBuilder fixedBuilder(buffer);
    g_largestAllocation = 0;
    const auto fixed = convertInBuilder(fixedBuilder, reportFixture(meta), {}, views);
    const auto largest = g_largestAllocation;
    assert(fixed.frame && fixed.rejection == copied.rejection);
    assert(fixed.anomalies.total() == copied.anomalies.total());
    for (std::size_t i = 0; i < static_cast<std::size_t>(OneGenAnomaly::Count); ++i)
      assert(fixed.anomalies.counts[i] == copied.anomalies.counts[i]);
    assertSameFrame(copied.frame.value(), fixed.frame.value());
    assert(buffer.fallbackCalls == 0U);
    for (std::size_t i = 0; i < views.size(); ++i) {
      const auto& raw = sourceComponent(*fixed.frame, i).payload.partBytes.front();
      assert(raw.size() == views[i].size);
      assert(samplesEqual(raw, copy.parts[i].payload));
      assert(raw.data() == views[i].data);
    }
    return largest;
  };
  constexpr std::uint64_t image = 1, range = 5, confidence = 9; // PART_DATATYPE_*
  constexpr std::size_t big = 1024U * 1024U;
  const std::vector<PartShape> mixed{
      {image, 0x01080001, 1024, 1024, 1024, big, 1},
      {image, 0x01080001, 4, 4, 4, 10, 2},
      {image, 0x01080001, 4, 4, 0, 18, 3},
      {range, 0x011000b8, 8, 4, 16, 64, 4},
      {confidence, 0x010800c6, 8, 4, 8, 32, 4},
      {range, 0x011000b6, 8, 4, 16, 64, 5},
      {range, 0x011000b7, 8, 4, 16, 64, 5},
      {range, 0x011000b8, 8, 4, 16, 60, 5},
      {image, 0x01100005, 8, 4, 20, 80, 6},
      {image, 0x010c0047, 8, 4, 12, 48, 7}};
  // No converted image exists; every original stays in the fixed buffer and no large allocation is made.
  assert(compare(mixed, 1, 8192) < big);
  assert(compare(mixed, 2, 8192) < big);
  assert(compare(mixed, 1, 0) < big);

  // Every layout of 10, 12 and 14-bit samples keeps all its bytes, in the buffer of the device and copied.
  enum class Decode { BitsMono, GigePairs, WordsMono, WordsRGB, WordsBiColor, BitsBiColor, BytesBiColor };
  struct Layout
  {
    std::uint64_t pfnc;
    std::size_t rowBytes; // Of 4 pixels.
    unsigned bits;
    Decode decode;
    unsigned channels;
  };
  const std::vector<Layout> packedLayouts{
      {0x0110000d, 8, 10, Decode::WordsMono, 1},
      {0x01100011, 8, 12, Decode::WordsMono, 1},
      {0x0110010a, 8, 14, Decode::WordsMono, 1},
      {0x010e0106, 7, 14, Decode::BitsMono, 1},
      {0x010a0058, 5, 10, Decode::BitsMono, 1},
      {0x010c0059, 6, 12, Decode::BitsMono, 1},
      {0x010c0027, 6, 10, Decode::GigePairs, 1},
      {0x010c002b, 6, 12, Decode::GigePairs, 1},
      {0x010a0046, 5, 10, Decode::BitsMono, 1},
      {0x010e0104, 7, 14, Decode::BitsMono, 1},
      {0x010c0004, 6, 10, Decode::GigePairs, 1},
      {0x010c0006, 6, 12, Decode::GigePairs, 1},
      {0x02300018, 24, 10, Decode::WordsRGB, 3},
      {0x0230001b, 24, 12, Decode::WordsRGB, 3},
      {0x022000a7, 16, 10, Decode::WordsBiColor, 3},
      {0x021800ac, 12, 12, Decode::BitsBiColor, 3},
      {0x021000a5, 8, 8, Decode::BytesBiColor, 3}};
  for (const auto& layout : packedLayouts) {
    for (const std::size_t padding : {0U, 2U}) {
      onegen::Frame meta;
      meta.payload_type = 1;
      meta.width = 4;
      meta.height = 3;
      meta.pixel_format = layout.pfnc;
      meta.stride = layout.rowBytes + padding;
      FixedTestSource buffer(meta.stride * meta.height);
      for (std::size_t i = 0; i < buffer.size(); ++i) buffer.data()[i] = static_cast<std::uint8_t>(37U * i + 11U);
      meta.payload.assign(buffer.data(), buffer.data() + buffer.size());
      const auto reported = reportFixture(meta);
      GraphicsFrameBuilder fixedBuilder(buffer);
      const auto fixed = convertInBuilder(fixedBuilder, reported, {buffer.data(), buffer.size()});
      const auto copied = convertOwned(reportFixture(meta), localSource);
      assert(fixed.frame && fixed.anomalies.total() == 0U && copied.frame && copied.anomalies.total() == 0U);
      assert(buffer.fallbackCalls == 0U);
      assert(sourceComponent(*fixed.frame, 0).payload.partBytes.front().data() == buffer.data());
      assert(bytesEqual(sourceComponent(*fixed.frame, 0).payload.partBytes.front(), meta.payload));
      assert(bytesEqual(sourceComponent(*copied.frame, 0).payload.partBytes.front(), meta.payload));
      assertSameFrame(*copied.frame, *fixed.frame);
      const auto readBits = [&](const std::size_t row, const std::size_t bitOffset, const unsigned bits) {
        std::uint64_t value = 0;
        for (unsigned i = 0; i < bits; ++i) {
          const std::size_t bit = row * meta.stride * 8U + bitOffset + i;
          const std::size_t byte = bit / 8U;
          assert(byte < meta.payload.size());
          if ((meta.payload[byte] >> (bit % 8U)) & 1U) value |= std::uint64_t{1} << i;
        }
        return static_cast<double>(value);
      };
      const bool bigEndianWords = std::endian::native == std::endian::big;
      const auto expected = [&](const unsigned channel, const unsigned column, const unsigned row) {
        switch (layout.decode) {
          case Decode::WordsMono:
            return expectedWord(meta.payload, row * meta.stride + column * 2U, layout.bits, bigEndianWords, 2U);
          case Decode::BitsMono:
            return readBits(row, column * layout.bits, layout.bits);
          case Decode::GigePairs:
            return expectedGigePacked(meta.payload, row * meta.stride, layout.bits, column);
          case Decode::WordsRGB:
            return expectedWord(meta.payload,
                row * meta.stride + (column * 3U + channel) * 2U, layout.bits, bigEndianWords, 2U);
          case Decode::WordsBiColor:
            return channel == 0 ? expectedWord(meta.payload, row * meta.stride, layout.bits, bigEndianWords, 2U)
                : channel == 1 ? expectedWord(meta.payload, row * meta.stride + 2U, layout.bits, bigEndianWords, 2U)
                               : expectedWord(meta.payload, row * meta.stride + 4U, layout.bits, bigEndianWords, 2U);
          case Decode::BitsBiColor:
            return readBits(row, channel * layout.bits, layout.bits);
          case Decode::BytesBiColor:
            return static_cast<double>(meta.payload[row * meta.stride + channel]);
        }
        return 0.0;
      };
      for (const auto* const frame : {&fixed.frame.value(), &copied.frame.value()}) {
        const auto& shown = frame->images().front().payload;
        assert(shown.width == 4 && shown.height == 3 && activeChannelCount(shown) == layout.channels);
        for (std::size_t c = 0; c < activeChannelCount(shown); ++c)
          assert(frame->read(shown.channels[c]).channel().bits == layout.bits);
        for (unsigned row = 0; row < 3; ++row) {
          for (unsigned column = 0; column < 4; ++column) {
            if (layout.decode == Decode::WordsBiColor || layout.decode == Decode::BitsBiColor
                || layout.decode == Decode::BytesBiColor) {
              if (column != 0U) continue;
              for (std::size_t c = 0; c < activeChannelCount(shown); ++c)
                assert(storedValue(*frame, shown.channels[c], int(column), int(row))
                    == expected(unsigned(c), column, row));
            } else {
              assert(storedValue(*frame, shown.channels[0], int(column), int(row))
                  == expected(0, column, row));
            }
          }
        }
      }
    }
  }

  // Samples in 16-bit words follow the byte order of the producer; the bytes stay in place.
  {
    onegen::Frame meta;
    meta.payload_type = 1;
    meta.width = 2;
    meta.height = 1;
    meta.pixel_format = 0x01100011; // BayerRG12
    meta.stride = 4;
    meta.pixel_endianness = 2;
    meta.payload = {0x0A, 0xBC, 0x01, 0x23};
    const auto swapped = convertOwned(reportFixture(meta), localSource);
    assert(swapped.frame && swapped.frame->hasImage());
    const auto ref = imageChannel(*swapped.frame, 0U, 0U);
    assert(storedValue(*swapped.frame, ref, 0, 0) == (0x0abc & 0xfff));
    assert(storedValue(*swapped.frame, ref, 1, 0) == (0x0123 & 0xfff));
    assert(bytesEqual(sourceComponent(*swapped.frame, 0).payload.partBytes.front(), meta.payload));
    assert(sourceComponent(*swapped.frame, 0).payload.layout.parts.front().byteOrder
        == GraphicsSampleByteOrder::BigEndian);
  }

  // Rows beginning inside a byte, and odd-width BiColor.
  struct Rows
  {
    std::uint64_t pfnc;
    unsigned bits;    // Of one sample.
    unsigned samples; // In one pixel.
    std::size_t count = 5U;
    std::size_t width = 3U;
    bool pairs = false; // GigE Vision "Packed": the outer bytes of a pair hold the high bits of its samples.
  };
  const std::vector<Rows> rowCases{
      {0x010c0047, 12U, 1U}, {0x010a0046, 10U, 1U}, {0x010e0104, 14U, 1U},
      {0x021400a8, 10U, 2U}, {0x021800ac, 12U, 2U}, {0x010a0046, 10U, 1U, 1U},
      {0x010a0046, 10U, 1U, 2U}, {0x010a0046, 10U, 1U, 3U},
      {0x010c0006, 12U, 1U, 5U, 7U, true}, {0x010c002b, 12U, 1U, 2U, 7U, true},
      {0x010c0004, 12U, 1U, 3U, 1U, true}, {0x010c0006, 12U, 1U, 5U, 8U, true}};
  for (const auto& rows : rowCases) {
    const std::size_t rowSamples = rows.width * rows.samples;
    const std::size_t rowBits = rowSamples * rows.bits;
    const std::size_t rowBytes = (rowBits + 7U) / 8U;
    const auto put = [&](std::uint8_t* const bytes, const std::size_t bit, const std::size_t sample) {
      const auto value = static_cast<unsigned>(0x29A3U + 0x111U * sample);
      if (rows.pairs) {
        auto* const pair = bytes + bit / 24U * 3U;
        const bool second = bit % 24U != 0U;
        pair[second ? 2U : 0U] = static_cast<std::uint8_t>(value >> 4U);
        pair[1] |= static_cast<std::uint8_t>((value & 0x0FU) << (second ? 4U : 0U));
        return;
      }
      for (unsigned i = 0; i < rows.bits; ++i)
        bytes[(bit + i) / 8U] |= static_cast<std::uint8_t>(((value >> i) & 1U) << ((bit + i) % 8U));
    };
    std::vector<std::uint8_t> continuous((rowBits * rows.count + 7U) / 8U), padded(rowBytes * rows.count);
    for (std::size_t i = 0; i < rowSamples * rows.count; ++i) {
      put(continuous.data(), i * rows.bits, i);
      put(padded.data() + i / rowSamples * rowBytes, i % rowSamples * rows.bits, i);
    }
    for (const auto* const payload : {&continuous, &padded}) {
      onegen::Frame meta;
      meta.payload_type = 1;
      meta.width = static_cast<std::uint32_t>(rows.width);
      meta.height = static_cast<std::uint32_t>(rows.count);
      meta.pixel_format = rows.pfnc;
      meta.stride = rowBytes;
      meta.payload = *payload;
      FixedTestSource buffer(padded.size());
      std::copy(payload->begin(), payload->end(), buffer.data());
      const auto reported = reportFixture(meta);
      GraphicsFrameBuilder fixedBuilder(buffer);
      const auto fixed = convertInBuilder(fixedBuilder, reported, {buffer.data(), payload->size()});
      const auto copied = convertOwned(reportFixture(meta), localSource);
      assert(fixed.frame && copied.frame);
      assertSameFrame(*copied.frame, *fixed.frame);

      const bool sameRows = rows.count == 1U || rowBits % 8U == 0U;
      const bool sameSize = !sameRows && padded.size() == continuous.size();
      const bool oddBicolor = rows.pfnc == 0x021400a8U || rows.pfnc == 0x021800acU;
      if (sameSize) {
        assert(fixed.anomalies.total() == 1U
            && fixed.anomalies.count(OneGenAnomaly::AmbiguousRows) == 1U);
        assert(copied.anomalies.total() == 1U
            && copied.anomalies.count(OneGenAnomaly::AmbiguousRows) == 1U);
        for (const auto* const frame : {&fixed.frame.value(), &*copied.frame}) {
          assert(frame->images().empty() && frame->sourceComponents().size() == 1U);
          const auto& original = sourceComponent(*frame, 0).payload;
          assert(!original.layout.parts.front().raster);
          assert(bytesEqual(original.partBytes.front(), *payload));
        }
        assert(buffer.fallbackCalls == 0U);
        continue;
      }
      if (oddBicolor) {
        const bool continuousOddBicolor = payload == &continuous && rows.count > 1U
            && rowBits % 8U != 0U && rows.width % 2U != 0U;
        if (continuousOddBicolor) {
          // The groups of two pixels continue in the next row.
          assert(fixed.anomalies.total() == 0U && copied.anomalies.total() == 0U && buffer.fallbackCalls == 0U);
          for (const auto* const frame : {&fixed.frame.value(), &*copied.frame}) {
            assert(frame->images().size() == 1U);
            const auto& shown = frame->images().front().payload;
            assert(activeChannelCount(shown) == 3U);
            for (std::size_t c = 0; c < 3U; ++c) {
              const auto role = frame->read(shown.channels[c]).channel().role;
              for (std::size_t pixel = 0; pixel < rows.width * rows.count; ++pixel) {
                const std::size_t sample = role == GraphicsChannelRole::Green ? pixel * 2U + 1U
                    : pixel / 2U * 4U + (role == GraphicsChannelRole::Blue ? 2U : 0U);
                const auto value = (0x29A3U + 0x111U * sample) & ((1U << rows.bits) - 1U);
                if (sample < rowSamples * rows.count)
                  assert(storedValue(*frame, shown.channels[c], int(pixel % rows.width), int(pixel / rows.width))
                      == double(value));
                else
                  assert(!frame->read(shown.channels[c]).value(int(pixel % rows.width), int(pixel / rows.width)));
              }
            }
            assert(bytesEqual(sourceComponent(*frame, 0).payload.partBytes.front(), *payload));
          }
          continue;
        }
        assert(fixed.anomalies.count(OneGenAnomaly::UnknownFormat) == 1U);
        assert(copied.anomalies.count(OneGenAnomaly::UnknownFormat) == 1U);
        for (const auto* const frame : {&fixed.frame.value(), &*copied.frame}) {
          assert(frame->images().empty() && frame->sourceComponents().size() == 1U);
          const auto& original = sourceComponent(*frame, 0).payload;
          assert(bytesEqual(original.partBytes.front(), *payload));
        }
        assert(buffer.fallbackCalls == 0U);
        continue;
      }
      const bool isContinuous = payload == &continuous;
      const bool gigePairs = rows.pairs;
      const bool pairStream = gigePairs && rows.width % 2U != 0U && isContinuous && rowBits % 8U != 0U;
      const auto gigeBits = [&]() -> unsigned {
        return rows.pfnc == 0x010c0004U ? 10U : 12U;
      };
      if (pairStream) {
        assert(fixed.anomalies.total() == 0U && copied.anomalies.total() == 0U);
        assert(buffer.fallbackCalls == 0U);
        for (const auto* const frame : {&fixed.frame.value(), &*copied.frame}) {
          assert(frame->images().size() == 1U);
          const auto& image = frame->images().front();
          assert(image.payload.width == static_cast<int>(rows.width));
          assert(image.payload.height == static_cast<int>(rows.count));
          assert(image.descriptor.derivedFromSources.empty() && frame->sourceComponents().size() == 1U);
          const auto ref = image.payload.channels[0];
          assert(ref.componentId == "source.0");
          assert(frame->read(ref).channel().bits == gigeBits());
          for (unsigned row = 0; row < rows.count; ++row)
            for (unsigned column = 0; column < rows.width; ++column) {
              const unsigned sample = row * unsigned(rows.width) + column;
              const std::size_t pairStart = sample / 2U * 3U;
              const unsigned lowBits = gigeBits() - 8U;
              const bool odd = sample % 2U != 0U;
              assert(pairStart + (odd ? 2U : 1U) < continuous.size());
              const unsigned low = (continuous[pairStart + 1U] >> (odd ? 4U : 0U))
                  & ((1U << lowBits) - 1U);
              const unsigned high = continuous[pairStart + (odd ? 2U : 0U)];
              const double expectedValue = double((high << lowBits) | low);
              assert(storedValue(*frame, ref, int(column), int(row)) == expectedValue);
            }
          assert(bytesEqual(sourceComponent(*frame, 0).payload.partBytes.front(), *payload));
        }
        continue;
      }
      assert(fixed.anomalies.total() == 0U && copied.anomalies.total() == 0U);
      assert(buffer.fallbackCalls == 0U);
      const auto& originalFixed = sourceComponent(*fixed.frame, 0).payload;
      assert(originalFixed.partBytes.front().data() == buffer.data());
      assert(originalFixed.layout.parts.front().raster.has_value());
      if (isContinuous && !sameRows)
        assert(originalFixed.layout.parts.front().raster->boundary == GraphicsSampleRowBoundary::ImageContinuous);
      else
        assert(originalFixed.layout.parts.front().raster->boundary == GraphicsSampleRowBoundary::LinePadded);
      for (const auto* const frame : {&fixed.frame.value(), &*copied.frame}) {
        assert(frame->images().size() == 1U);
        const auto& shown = frame->images().front().payload;
        assert(shown.width == static_cast<int>(rows.width)
            && shown.height == static_cast<int>(rows.count));
        const auto ref = shown.channels[0];
        assert(frame->read(ref).channel().bits == (gigePairs ? gigeBits() : rows.bits));
        const auto bitValue = [&](const unsigned row, const unsigned bitOffset) {
          std::uint64_t value = 0;
          for (unsigned i = 0; i < rows.bits; ++i) {
            const std::size_t bit = std::size_t(row) * rowBytes * 8U + bitOffset + i;
            const std::size_t byte = bit / 8U;
            assert(byte < payload->size());
            if (((*payload)[byte] >> (bit % 8U)) & 1U) value |= std::uint64_t{1} << i;
          }
          return static_cast<double>(value);
        };
        for (unsigned row = 0; row < rows.count; ++row)
          for (unsigned column = 0; column < rows.width; ++column) {
            double expectedValue = 0;
            if (gigePairs) {
              expectedValue = expectedGigePacked(*payload, row * rowBytes, gigeBits(), column);
            } else if (isContinuous && !sameRows && rows.count > 1U) {
              const std::size_t linear = std::size_t(row) * rows.width + column;
              const std::size_t bit = linear * rows.bits;
              std::uint64_t value = 0;
              for (unsigned i = 0; i < rows.bits; ++i) {
                const std::size_t at = bit + i;
                if (((*payload)[at / 8U] >> (at % 8U)) & 1U) value |= std::uint64_t{1} << i;
              }
              expectedValue = static_cast<double>(value);
            } else {
              expectedValue = bitValue(row, column * rows.bits);
            }
            assert(storedValue(*frame, ref, int(column), int(row)) == expectedValue);
          }
      }
    }
  }

  assert(compare({{confidence, 0x012000c8, 4, 4, 16, 64, 1}}, 1, 0) < big);
  assert(compare({{confidence, 0x012000c8, 4, 4, 16, 64, 1}, {image, 0x01080001, 4, 4, 4, 16, 2}}, 1, 0) < big);
  assert(compare({{image, 0x01080001, 4, 4, 4, 16, 2}, {confidence, 0x012000c8, 4, 4, 16, 64, 1}}, 1, 128) < big);
}

void addedCases()
{
  RecordingContextSource localSource;

  // Frames that need calculated samples are not built from their bytes alone.
  {
    onegen::Frame disparitySource;
    disparitySource.width = 2; disparitySource.height = 1; disparitySource.stride = 8;
    disparitySource.pixel_format = 0x012000bfU;
    disparitySource.payload.assign(8, 0);
    disparitySource.scan3d_geometry.emplace();
    disparitySource.scan3d_geometry->output_mode = "DisparityC";
    disparitySource.scan3d_geometry->distance_unit = "Pixel";
    disparitySource.scan3d_geometry->focal_length = 10;
    disparitySource.scan3d_geometry->baseline = 0.005;
    disparitySource = reportFixture(disparitySource);
    assert(!oneGenNeedsOnlyItsBytes(disparitySource, disparitySource.payload));

    onegen::Frame acSource;
    acSource.width = 1; acSource.height = 1; acSource.stride = 3;
    acSource.pixel_format = 0x021400f0U;
    acSource.payload = {0x01, 0x08, 0x00};
    acSource.scan3d_geometry.emplace();
    acSource.scan3d_geometry->output_mode = "CalibratedAC";
    acSource.scan3d_geometry->distance_unit = "Millimeter";
    acSource = reportFixture(acSource);
    assert(!oneGenNeedsOnlyItsBytes(acSource, acSource.payload));

    onegen::Frame packedOdd;
    packedOdd.width = 7; packedOdd.height = 2; packedOdd.stride = 11;
    packedOdd.pixel_format = 0x010c0006U;
    packedOdd.format_namespace = 1U;
    packedOdd.payload.assign(21, 0);
    packedOdd = reportFixture(packedOdd);
    assert(oneGenNeedsOnlyItsBytes(packedOdd, packedOdd.payload));
  }

  // Continuous rows with odd-width GigE Mono12Packed are an image of the original samples.
  {
    constexpr unsigned width = 7, height = 5;
    std::vector<std::uint8_t> payload((width * height * 12U + 7U) / 8U, 0U);
    for (unsigned sample = 0; sample < width * height; ++sample) {
      const unsigned value = 100U + sample * 7U;
      const std::size_t pairStart = sample / 2U * 3U;
      const bool odd = sample % 2U != 0U;
      if (!odd) payload[pairStart] = static_cast<std::uint8_t>(value >> 4U);
      else payload[pairStart + 2U] = static_cast<std::uint8_t>(value >> 4U);
      payload[pairStart + 1U] |= static_cast<std::uint8_t>((value & 0x0FU) << (odd ? 4U : 0U));
    }
    onegen::Frame meta;
    meta.width = width; meta.height = height; meta.stride = 11U;
    meta.pixel_format = 0x010c0006U;
    meta.format_namespace = 1U;
    meta.pixel_endianness = 1U;
    meta.payload = payload;
    const auto reported = reportFixture(meta);
    const auto converted = convertOwned(reported, localSource);
    assert(converted.frame && converted.anomalies.total() == 0U);
    assert(converted.frame->sourceComponents().size() == 1U);
    assert(bytesEqual(sourceComponent(*converted.frame, 0).payload.partBytes.front(), payload));
    assert(sourceComponent(*converted.frame, 0).payload.layout.parts.front().raster
        && sourceComponent(*converted.frame, 0).payload.layout.parts.front().raster->boundary
            == GraphicsSampleRowBoundary::ImageContinuous);
    assert(converted.frame->images().size() == 1U);
    const auto& image = converted.frame->images().front();
    assert(image.payload.width == static_cast<int>(width));
    assert(image.payload.height == static_cast<int>(height));
    assert(image.descriptor.derivedFromSources.empty());
    assert(image.payload.channels[0].componentId == sourceComponent(*converted.frame, 0).descriptor.id);
    assert(converted.frame->read(image.payload.channels[0]).channel().bits == 12U);
    for (unsigned row = 0; row < height; ++row)
      for (unsigned column = 0; column < width; ++column)
        assert(storedValue(*converted.frame, image.payload.channels[0], int(column), int(row))
            == 100.0 + double((row * width + column) * 7U));

    // A fixed buffer needs no more room than the received bytes.
    FixedTestSource fixed(payload.size());
    std::copy(payload.begin(), payload.end(), fixed.data());
    GraphicsFrameBuilder fixedBuilder(fixed);
    const auto fixedConv = convertInBuilder(fixedBuilder, reported, {fixed.data(), payload.size()});
    assert(fixedConv.frame && fixedConv.anomalies.total() == 0U && fixed.fallbackCalls == 0U);
    assert(sourceComponent(*fixedConv.frame, 0).payload.partBytes.front().data() == fixed.data());
    const auto& fixedImage = fixedConv.frame->images().front();
    assert(fixedImage.payload.width == static_cast<int>(width));
    assert(storedValue(*fixedConv.frame, fixedImage.payload.channels[0], 3, 2) == 100.0 + double((2 * width + 3) * 7U));
    assert(std::equal(payload.begin(), payload.end(), fixed.data()));
  }

  // An incomplete buffer with a calibrated Range keeps its declared size and invalidates missing samples.
  {
    onegen::Frame incomplete;
    incomplete.width = 4; incomplete.height = 2; incomplete.stride = 8;
    incomplete.pixel_format = 0x011000b8U;
    const std::uint16_t samples[] = {2, 4, 6, 8, 10, 12};
    incomplete.payload.resize(sizeof(samples));
    std::memcpy(incomplete.payload.data(), samples, sizeof(samples));
    incomplete.buffer_info.incomplete = true;
    incomplete.buffer_info.size_filled = 12;
    incomplete.buffer_info.data_size = 16;
    incomplete.scan3d_geometry.emplace();
    incomplete.scan3d_geometry->distance_unit = "Millimeter";
    incomplete.scan3d_geometry->output_mode = "CalibratedC";
    incomplete.scan3d_geometry->scale = {1, 1, 0.5};
    incomplete.scan3d_geometry->offset = {0, 0, -1};
    const auto converted = convertOwned(reportFixture(incomplete), localSource);
    assert(converted.frame && converted.frame->hasRangeFrame());
    assert(converted.anomalies.total() == 1U
        && converted.anomalies.count(OneGenAnomaly::MissingBytes) == 1U);
    const auto& frame = *converted.frame;
    const auto& range = frame.ranges().front();
    assert(range.payload.width == 4 && range.payload.height == 2);
    assert(range.payload.lengthUnit == GraphicsLengthUnit::Millimeter);
    for (unsigned row = 0; row < 2; ++row)
      for (unsigned column = 0; column < 4; ++column) {
        const unsigned index = row * 4U + column;
        if (index < 6U)
          assert(physicalValue(frame, range.payload.z, int(column), int(row))
              == (2.0 + 2.0 * index) * 0.5 - 1.0);
        else
          assert(!physical(frame, range.payload.z, int(column), int(row)).has_value());
      }
    assert(bytesEqual(sourceComponent(frame, 0).payload.partBytes.front(), incomplete.payload));
    assert(sourceComponent(frame, 0).payload.layout.extent
        && sourceComponent(frame, 0).payload.layout.extent->height == 2U);
    const auto markedIncomplete = [](const GraphicsCaptureInfo& capture) {
      const auto* incompleteAttr = capture.attributes.find("incomplete");
      const auto* received = capture.attributes.find("receivedBytes");
      const auto* expected = capture.attributes.find("expectedBytes");
      return incompleteAttr && incompleteAttr->integer == 1
          && received && received->integer == 12 && received->unit == "B"
          && expected && expected->integer == 16 && expected->unit == "B";
    };
    assert(markedIncomplete(range.descriptor.capture));
    assert(markedIncomplete(sourceComponent(frame, 0).descriptor.capture));
  }

  // Two parts sharing one buffer in fixed memory stay in place.
  {
    FixedTestSource shared(16U);
    shared.data()[0] = 10; shared.data()[1] = 20; shared.data()[2] = 30; shared.data()[3] = 40;
    onegen::Frame source;
    source.payload_type = 4U;
    onegen::Frame::Part a;
    a.width = 2; a.height = 2; a.stride = 2; a.data_type = 1; a.data_format = 0x01080001;
    a.purpose_id = 1;
    reportFixturePart(a);
    onegen::Frame::Part b = a;
    b.purpose_id = 2;
    reportFixturePart(b);
    source.parts = {a, b};
    source.components = {{1, "First"}, {2, "Second"}};
    const std::vector<OneGenPartView> views{{&a, shared.data(), 4U}, {&b, shared.data(), 4U}};
    GraphicsFrameBuilder builder(shared);
    const auto converted = convertInBuilder(builder, reportFixture(source), {}, views);
    assert(converted.frame && converted.anomalies.total() == 0U && shared.fallbackCalls == 0U);
    assert(converted.frame->sourceComponents().size() == 2U);
    assert(converted.frame->images().size() == 2U);
    for (std::size_t i = 0; i < 2U; ++i) {
      assert(sourceComponent(*converted.frame, i).payload.partBytes.front().data() == shared.data());
      assert(sourceComponent(*converted.frame, i).payload.partBytes.front().size() == 4U);
      assert(storedValue(*converted.frame, imageChannel(*converted.frame, i, 0U), 0, 0) == 10);
      assert(storedValue(*converted.frame, imageChannel(*converted.frame, i, 0U), 1, 1) == 40);
    }
  }

  // Mono8s is shown with signed samples.
  {
    onegen::Frame signedFrame;
    signedFrame.width = 2; signedFrame.height = 2; signedFrame.stride = 2;
    signedFrame.pixel_format = 0x01080002U;
    signedFrame.payload = {0x01, 0xFF, 0x80, 0x7F};
    const auto converted = convertOwned(reportFixture(signedFrame), localSource);
    assert(converted.frame && converted.frame->hasImage() && converted.anomalies.total() == 0U);
    const auto ref = imageChannel(*converted.frame, 0U, 0U);
    const auto reader = converted.frame->read(ref);
    assert(reader.channel().type == GraphicsSampleType::Signed && reader.channel().bits == 8U);
    assert(reader.value(0, 0) == 1.0);
    assert(reader.value(1, 0) == -1.0);
    assert(reader.value(0, 1) == -128.0);
    assert(reader.value(1, 1) == 127.0);
  }

  // Unassociated non-32f Confidence formats are shown as an image named "Confidence".
  for (const auto format : {0x010800c6ULL, 0x011000c7ULL}) {
    onegen::Frame confidence;
    confidence.payload_type = 4U;
    onegen::Frame::Part part;
    part.width = 2; part.height = 1; part.stride = format == 0x010800c6ULL ? 2U : 4U;
    part.data_type = 9U; part.data_format = format;
    part.payload = format == 0x010800c6ULL
        ? std::vector<std::uint8_t>{5, 6}
        : std::vector<std::uint8_t>{5, 0, 6, 0};
    confidence.parts = {part};
    const auto converted = convertOwned(reportFixture(confidence), localSource);
    assert(converted.frame && converted.frame->images().size() == 1U && !converted.frame->hasRangeFrame());
    const auto& image = converted.frame->images().front();
    assert(image.descriptor.displayName == "Confidence");
    const auto ref = image.payload.channels[0];
    assert(converted.frame->read(ref).channel().role == GraphicsChannelRole::Confidence);
    assert(converted.frame->read(ref).channel().bits == (format == 0x010800c6ULL ? 8U : 16U));
    assert(storedValue(*converted.frame, ref, 0, 0) == 5.0);
    assert(storedValue(*converted.frame, ref, 1, 0) == 6.0);
    assert(converted.anomalies.total() == 0U);
  }

  // Mono10p and Mono12p can be the intensity of a Range and stay packed in the source component.
  for (const auto format : {0x010a0046ULL, 0x010c0047ULL}) {
    const unsigned bits = format == 0x010a0046ULL ? 10U : 12U;
    const unsigned values[2] = {7U, format == 0x010a0046ULL ? 300U : 4095U};
    std::vector<std::uint8_t> packed((2U * bits + 7U) / 8U, 0U);
    for (unsigned s = 0; s < 2U; ++s)
      for (unsigned i = 0; i < bits; ++i) {
        const unsigned bit = s * bits + i;
        if ((values[s] >> i) & 1U) packed[bit / 8U] |= static_cast<std::uint8_t>(1U << (bit % 8U));
      }
    onegen::Frame ranged;
    ranged.scan3d_geometry.emplace();
    ranged.scan3d_geometry->distance_unit = "Millimeter";
    ranged.scan3d_geometry->output_mode = "CalibratedC";
    onegen::Frame::Part rangePart;
    rangePart.width = 2; rangePart.height = 1; rangePart.stride = 4;
    rangePart.data_type = 5U; rangePart.data_format = 0x011000b8U;
    rangePart.payload = {1, 0, 2, 0};
    onegen::Frame::Part intensityPart;
    intensityPart.width = 2; intensityPart.height = 1;
    intensityPart.stride = (2U * bits + 7U) / 8U;
    intensityPart.data_type = 1U; intensityPart.data_format = format;
    intensityPart.payload = packed;
    ranged.parts = {rangePart, intensityPart};
    const auto converted = convertOwned(reportFixture(ranged), localSource);
    assert(converted.frame && converted.frame->hasRangeFrame() && converted.anomalies.total() == 0U);
    const auto& range = converted.frame->ranges().front().payload;
    assert(range.intensity && range.intensityField.bitsPerSample == bits);
    assert(range.intensity.samples.componentId == sourceComponent(*converted.frame, 1).descriptor.id);
    assert(physicalValue(*converted.frame, range.intensity, 0, 0) == double(values[0]));
    assert(physicalValue(*converted.frame, range.intensity, 1, 0) == double(values[1]));
    assert(bytesEqual(sourceComponent(*converted.frame, 1).payload.partBytes.front(), packed));
    assert(converted.frame->images().size() == 1U);
    assert(converted.frame->read(imageChannel(*converted.frame, 0U, 0U)).channel().bits == bits);
  }

  // A Range too large for a frame keeps the original component instead of dropping the frame.
  {
    onegen::Frame hugeRange;
    hugeRange.width = 65536; hugeRange.height = 32768; hugeRange.stride = 65536U * 4U;
    hugeRange.pixel_format = 0x012000bfU;
    hugeRange.payload = {0, 0, 0, 0};
    const auto converted = convertOwned(reportFixture(hugeRange), localSource);
    assert(converted.frame && converted.frame->hasSourceComponents());
    assert(!converted.frame->hasRangeFrame() && !converted.frame->hasImage());
    assert(converted.anomalies.count(OneGenAnomaly::TooLarge) == 1U);
    assert(converted.anomalies.count(OneGenAnomaly::MissingBytes) == 1U);
    assert(bytesEqual(sourceComponent(*converted.frame, 0).payload.partBytes.front(), hugeRange.payload));
  }
}

int main(int argc, char** argv)
{
  if (argc == 2 && std::string_view(argv[1]) == "--reported-namespaces") {
    reportedFormatNamespaces();
    return 0;
  }
  if (argc == 2 && std::string_view(argv[1]) == "--engine-source-views") {
    engineSourceViews();
    return 0;
  }
  if (argc == 2 && std::string_view(argv[1]) == "--canonical-source-views") {
    canonicalSourceAliases();
    return 0;
  }
  if (argc == 2 && std::string_view(argv[1]) == "--planar-color") {
    planarColorIsNotCoordinates();
    planarColorWordsAreShown();
    incompletePlanarColorWords();
    return 0;
  }
  canonicalSourceAliases();
  planarColorIsNotCoordinates();
  planarColorWordsAreShown();
  incompletePlanarColorWords();
  engineSourceViews();
  reportedFormatNamespaces();
  directReservedAndFormatPaths();
  multipleImagesAndFormats();
  strideByteOrderAndPayloadCases();
  multipartGridIdentityUsesReportedFacts();
  multipartAuxiliaryUsesReportedPurpose();
  multipartRangesAndIncompleteCases();
  coordinateLayouts();
  rectifiedAndRangeModes();
  anomaliesAndShortBuffers();
  captureFacts();
  fixedMemoryCases();
  fixedMixedAndLayouts();
  addedCases();
  return 0;
}
