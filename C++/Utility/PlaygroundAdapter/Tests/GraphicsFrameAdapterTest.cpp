#include "OneGenGraphicsFrameAdapter.h"
#include "GraphicsJpegSourceFixture.h"
#include "Internal/CoordinateFormat.h"
#include "Internal/FramePayload.h"
#include <type_traits>
#include <array>
#include <algorithm>
#include <bit>
#include <memory>
#include <span>
#include <string_view>

#include <cassert>
#include <cmath>
#include <cstring>
#include <cstdlib>
#include <limits>
#include <new>
#include <vector>

namespace {
/** Largest block requested from operator new since it was set to zero; shows whether an image was copied. */
std::size_t g_largestAllocation = 0;
}

void* operator new(const std::size_t bytes)
{
  g_largestAllocation = (std::max)(g_largestAllocation, bytes);
  if (void* const memory = std::malloc(bytes ? bytes : 1U)) return memory;
  throw std::bad_alloc();
}
void operator delete(void* const memory) noexcept { std::free(memory); }
void operator delete(void* const memory, std::size_t) noexcept { std::free(memory); }

namespace {

/** Asserts that two frames of the same buffer show the same, wherever their samples lie. */
void assertSameFrame(const GraphicsFrame& copied, const GraphicsFrame& fixed)
{
  const auto same = [](const auto& a, const auto& b) {
    return a.size() == b.size() && std::equal(a.begin(), a.end(), b.begin());
  };
  assert(copied.sourceComponents().size() == fixed.sourceComponents().size());
  for (std::size_t i = 0; i < copied.sourceComponents().size(); ++i) {
    const auto& a = copied.sourceComponents()[i];
    const auto& b = fixed.sourceComponents()[i];
    assert(a.descriptor.id == b.descriptor.id && a.payload.layout.format == b.payload.layout.format);
    assert(a.payload.layout.parts.size() == b.payload.layout.parts.size());
    assert(a.payload.partBytes.size() == b.payload.partBytes.size());
    for (std::size_t part = 0; part < a.payload.partBytes.size(); ++part)
      assert(same(a.payload.partBytes[part], b.payload.partBytes[part]));
  }
  assert(copied.images().size() == fixed.images().size() && copied.ranges().size() == fixed.ranges().size());
  for (std::size_t i = 0; i < copied.images().size(); ++i) {
    const auto& a = copied.images()[i];
    const auto& b = fixed.images()[i];
    assert(a.descriptor.id == b.descriptor.id && a.descriptor.displayName == b.descriptor.displayName);
    assert(a.payload.width == b.payload.width && a.payload.height == b.payload.height);
    assert(a.payload.pixelFormat == b.payload.pixelFormat && a.payload.sourceFormat == b.payload.sourceFormat);
    assert(a.payload.packing == b.payload.packing
           && a.payload.declaredMonoSourceBits == b.payload.declaredMonoSourceBits);
    const auto row = GraphicsImageValidation::minimumRowBytes(a.payload.pixelFormat, a.payload.packing, a.payload.width);
    for (int y = 0; y < a.payload.height; ++y)
      assert(std::memcmp(a.payload.pixels.data() + y * a.payload.stride,
                         b.payload.pixels.data() + y * b.payload.stride, row) == 0);
  }
  for (std::size_t i = 0; i < copied.ranges().size(); ++i) {
    const auto& a = copied.ranges()[i];
    const auto& b = fixed.ranges()[i];
    assert(a.descriptor.id == b.descriptor.id && a.descriptor.displayName == b.descriptor.displayName);
    assert(a.payload.width == b.payload.width && a.payload.height == b.payload.height);
    assert(a.payload.zScale == b.payload.zScale && a.payload.zOffset == b.payload.zOffset);
    assert(a.payload.xyCoordinateMode == b.payload.xyCoordinateMode);
    assert(same(a.payload.zValues, b.payload.zValues) && same(a.payload.xValues, b.payload.xValues));
    assert(same(a.payload.yValues, b.payload.yValues) && same(a.payload.validMask, b.payload.validMask));
    assert(same(a.payload.rangeRaw, b.payload.rangeRaw) && same(a.payload.intensity, b.payload.intensity));
    assert(same(a.payload.confidence, b.payload.confidence));
  }
}

using graphics_frame_detail::GraphicsAllocationSlice;
using graphics_frame_detail::GraphicsFrameAllocator;
using graphics_frame_detail::GraphicsFrameContext;

template <typename T>
bool samplesEqual(const GraphicsSpan<T>& actual, const std::vector<T>& expected)
{
  return actual.size() == expected.size() && std::equal(actual.begin(), actual.end(), expected.begin());
}

static_assert(std::is_const_v<std::remove_reference_t<decltype(*std::declval<GraphicsSpan<std::uint8_t>>().data())>>);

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

/** Owned conversion through one context source, keeping the historical call shape of this test. */
[[nodiscard]] std::optional<GraphicsFrame> oneGenGraphicsFrame(
    const onegen::Frame& source, std::uint64_t sequence, GraphicsFrameContextSource& context_source,
    std::string* rejection_reason = nullptr,
    std::optional<OneGenImageRejection>* image_rejection = nullptr,
    std::optional<OneGenPlanarRejection>* planar_rejection = nullptr,
    const std::string& source_name = {}, GraphicsFrameError* storage_error = nullptr,
    OneGenFrameAnomalies* anomalies = nullptr)
{
  GraphicsFrameBuilder builder(context_source);
  (void)sequence; (void)source_name;
  OneGenConversion conversion = oneGenFillFrame(builder, source);
  if (rejection_reason) *rejection_reason = conversion.rejection;
  if (image_rejection) *image_rejection = conversion.imageRejection;
  if (planar_rejection) *planar_rejection = conversion.planarRejection;
  if (anomalies) *anomalies = conversion.anomalies;
  if (storage_error)
    *storage_error = conversion.frame ? GraphicsFrameError::None : conversion.frame.error();
  if (!conversion.frame) return std::nullopt;
  return std::move(conversion.frame).value();
}

/** Direct conversion through an already-reserved builder region, keeping the historical call shape. */
[[nodiscard]] std::optional<GraphicsFrame> oneGenBuildDirectImageFrame(
    const onegen::Frame& source, std::uint64_t sequence, GraphicsFrameBuilder& builder,
    std::uint8_t* reserved, std::size_t reserved_bytes, std::size_t used_bytes,
    std::string* rejection_reason = nullptr,
    std::optional<OneGenImageRejection>* image_rejection = nullptr,
    const std::string& source_name = {}, OneGenFrameAnomalies* anomalies = nullptr)
{
  (void)sequence;
  (void)source_name;
  OneGenConversion conversion =
      oneGenFillDirectFrame(builder, source, reserved, reserved_bytes, used_bytes);
  if (rejection_reason) *rejection_reason = conversion.rejection;
  if (image_rejection) *image_rejection = conversion.imageRejection;
  if (anomalies) *anomalies = conversion.anomalies;
  if (!conversion.frame) return std::nullopt;
  return std::move(conversion.frame).value();
}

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
  const auto copied = oneGenGraphicsFrame(mono, 1U, ownedSource);
  assert(copied && copied->sourceComponents().size() == 1U && copied->images().size() == 1U);
  const auto& raw = copied->sourceComponents().front().payload;
  assert(raw.layout.format->authority == GraphicsFormatAuthority::GenTL);
  assert(raw.layout.format->namespaceCode == 4U && raw.layout.format->code == mono.pixel_format);
  assert(raw.layout.parts.front().source.reportedYOffset == 7U);
  assert(raw.layout.parts.front().source.reportedXOffset == 0U);
  assert(samplesEqual(raw.partBytes.front(), mono.payload));
  assert(raw.partBytes.front().data() == copied->images().front().payload.pixels.data());
  assert(ownedSource.allocations == 1U);

  RecordingContextSource directSource;
  GraphicsFrameBuilder builder(directSource);
  auto* reserve = builder.reserve(mono.payload.size());
  assert(reserve);
  std::memcpy(reserve, mono.payload.data(), mono.payload.size());
  const auto direct = oneGenBuildDirectImageFrame(mono, 1U, builder, reserve,
                                                  mono.payload.size(), mono.payload.size());
  assert(direct && direct->sourceComponents().size() == 1U);
  assert(direct->sourceComponents().front().payload.partBytes.front().data() == reserve);
  assert(direct->images().front().payload.pixels.data() == reserve);
  assert(samplesEqual(direct->sourceComponents().front().payload.partBytes.front(), mono.payload));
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
  const auto range = oneGenGraphicsFrame(depth, 2U, rangeSource);
  assert(range && range->sourceComponents().size() == 1U && range->ranges().size() == 1U);
  const auto& source = range->sourceComponents().front().payload;
  const auto& view = range->ranges().front().payload;
  assert(samplesEqual(source.partBytes.front(), depth.payload));
  assert(reinterpret_cast<const void*>(source.partBytes.front().data()) == view.zValues.data());
  assert(samplesEqual(view.zValues, std::vector<float>(samples.begin(), samples.end())));
  assert(samplesEqual(view.validMask, std::vector<std::uint8_t>{1,1,1,1}));
  assert(view.rangeField.domain == MeasurementValueDomain::Native);
  onegen::Frame packed = mono;
  packed.pixel_format = 0x010c0047U; packed.width = 4U; packed.stride = 6U;
  packed.reported_layout.format = packed.pixel_format; packed.reported_layout.width = packed.width;
  packed.reported_layout.x_padding = 0U;
  packed.payload = {1,2,3,4,5,6,7,8,9,10,11,12};
  RecordingContextSource packedSource;
  const auto packedFrame = oneGenGraphicsFrame(packed, 3U, packedSource);
  assert(packedFrame && packedFrame->sourceComponents().size() == 1U && packedFrame->images().size() == 1U);
  const auto& packedRaw = packedFrame->sourceComponents().front().payload.partBytes.front();
  assert(samplesEqual(packedRaw, packed.payload));
  assert(packedRaw.data() == packedFrame->images().front().payload.pixels.data());
  assert(packedSource.allocations == 1U);

  onegen::Frame gev = mono;
  gev.pixel_format = 0x010c0006U; gev.format_namespace = 1U; gev.stride = 3U;
  gev.pixel_endianness = 1U;
  gev.reported_layout.format = gev.pixel_format;
  gev.reported_layout.format_namespace = gev.format_namespace;
  gev.reported_layout.x_padding = 0U;
  gev.reported_layout.pixel_endianness = gev.pixel_endianness;
  gev.payload = {0x12,0x43,0x56,0x78,0xa9,0xbc};
  const auto gevFrame = oneGenGraphicsFrame(gev, 11U, ownedSource);
  assert(gevFrame && gevFrame->sourceComponents().size() == 1U && gevFrame->images().size() == 1U);
  const auto& gevResource = gevFrame->sourceComponents().front();
  assert(gevResource.payload.layout.format->namespaceCode == 1U);
  assert(!gevResource.payload.layout.standardLayoutFormat);
  assert(gevResource.payload.layout.parts.front().byteOrder == GraphicsSampleByteOrder::NotApplicable);
  const auto* reportedOrder = gevResource.descriptor.capture.attributes.find("GenTL.BUFFER_INFO_PIXEL_ENDIANNESS");
  assert(reportedOrder && reportedOrder->integer == 1);
  assert(gevFrame->images().front().payload.packing == GraphicsImagePacking::PackedPairs);
  assert(gevResource.payload.partBytes.front().data() == gevFrame->images().front().payload.pixels.data());
  assert(samplesEqual(gevResource.payload.partBytes.front(), gev.payload));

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
    const auto frame = oneGenGraphicsFrame(rgb, 12U, ownedSource);
    assert(frame && frame->sourceComponents().size() == 1U && frame->images().size() == 1U);
    const auto& rawView = frame->sourceComponents().front().payload.partBytes.front();
    assert(rawView.data() == frame->images().front().payload.pixels.data());
    assert(samplesEqual(rawView, rgb.payload));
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
  assert(!oneGenCanFillDirectFrame(words, {wordReserve, words.payload.size()}));
  RecordingContextSource fallbackSource;
  GraphicsFrameBuilder fallbackBuilder(fallbackSource);
  const auto fallback = oneGenFillBorrowedFrame(fallbackBuilder, words, {wordReserve, words.payload.size()});
  assert(fallback.frame);
  const auto wordFrame = fallback.frame.value();
  assert(wordFrame.sourceComponents().size() == 1U && wordFrame.images().size() == 1U);
  const auto& rawWords = wordFrame.sourceComponents().front().payload.partBytes.front();
  const auto& derived = wordFrame.images().front();
  assert(samplesEqual(rawWords, words.payload));
  assert(std::equal(words.payload.begin(), words.payload.end(), wordReserve));
  assert(rawWords.data() != derived.payload.pixels.data());
  assert(samplesEqual(derived.payload.pixels, std::vector<std::uint8_t>{0x34,0x12,0x67,0x45,0xab,0x89,0xef,0xcd}));
  assert(derived.descriptor.derivedFromSources.size() == 1U);
  assert(derived.descriptor.derivedFromSources.front().sourceComponentId
      == wordFrame.sourceComponents().front().descriptor.id);

  FixedTestSource fixedMono(mono.payload.size());
  std::memcpy(fixedMono.data(), mono.payload.data(), mono.payload.size());
  GraphicsFrameBuilder fixedMonoBuilder(fixedMono);
  const auto fixedMonoResult = oneGenFillFixedFrame(fixedMonoBuilder, mono, fixedMono.data(), fixedMono.size(),
      {fixedMono.data(), mono.payload.size()});
  assert(fixedMonoResult.frame && fixedMono.fallbackCalls == 0U);
  assert(fixedMonoResult.frame.value().sourceComponents().front().payload.partBytes.front().data() == fixedMono.data());
  assert(fixedMonoResult.frame.value().images().front().payload.pixels.data() == fixedMono.data());

  FixedTestSource fixedWords(words.payload.size());
  std::memcpy(fixedWords.data(), words.payload.data(), words.payload.size());
  GraphicsFrameBuilder fixedWordsBuilder(fixedWords);
  const auto fixedWordsResult = oneGenFillFixedFrame(fixedWordsBuilder, words, fixedWords.data(), fixedWords.size(),
      {fixedWords.data(), words.payload.size()});
  assert(fixedWordsResult.frame && fixedWords.fallbackCalls == 1U);
  const auto& fixedWordFrame = fixedWordsResult.frame.value();
  assert(fixedWordFrame.sourceComponents().front().payload.partBytes.front().data() != fixedWords.data());
  assert(samplesEqual(fixedWordFrame.sourceComponents().front().payload.partBytes.front(), words.payload));
  assert(samplesEqual(fixedWordFrame.images().front().payload.pixels, std::vector<std::uint8_t>{0x34,0x12,0x67,0x45,0xab,0x89,0xef,0xcd}));
  assert(std::equal(words.payload.begin(), words.payload.end(), fixedWords.data()));

  onegen::Frame jpeg;
  jpeg.payload_type = 5U;
  jpeg.width = GraphicsJpegSourceFixture::width;
  jpeg.height = GraphicsJpegSourceFixture::height;
  jpeg.reported_layout.width = jpeg.width;
  jpeg.reported_layout.height = jpeg.height;
  jpeg.payload.assign(GraphicsJpegSourceFixture::bytes.begin(), GraphicsJpegSourceFixture::bytes.end());
  RecordingContextSource jpegSource;
  const auto jpegFrame = oneGenGraphicsFrame(jpeg, 7U, jpegSource);
  assert(jpegFrame && jpegFrame->sourceComponents().size() == 1U && jpegFrame->images().size() == 1U);
  const auto& compressed = jpegFrame->sourceComponents().front().payload;
  assert(!compressed.layout.format);
  assert(compressed.layout.parts.front().encoding->authority == GraphicsFormatAuthority::GenTLPayloadType);
  assert(compressed.layout.parts.front().encoding->code == 5U && !compressed.layout.parts.front().encoding->namespaceCode);
  assert(compressed.layout.parts.front().kind == GraphicsSampleStorageKind::Encoded);
  assert(!compressed.layout.parts.front().raster);
  assert(jpegFrame->images().front().payload.pixelFormat == GraphicsImagePixelFormat::Jpeg);
  assert(jpegFrame->images().front().payload.width == jpeg.width);
  assert(jpegFrame->images().front().payload.height == jpeg.height);
  assert(compressed.partBytes.front().data() == jpegFrame->images().front().payload.pixels.data());
  assert(samplesEqual(compressed.partBytes.front(), jpeg.payload));
  assert(jpegSource.allocations == 1U);
  RecordingContextSource jpegDirectSource;
  GraphicsFrameBuilder jpegDirectBuilder(jpegDirectSource);
  auto* jpegReserve = jpegDirectBuilder.reserve(jpeg.payload.size());
  assert(jpegReserve);
  std::memcpy(jpegReserve, jpeg.payload.data(), jpeg.payload.size());
  assert(oneGenCanFillDirectFrame(jpeg, {jpegReserve, jpeg.payload.size()}));
  const auto jpegDirect = oneGenBuildDirectImageFrame(jpeg, 8U, jpegDirectBuilder, jpegReserve,
                                                     jpeg.payload.size(), jpeg.payload.size());
  assert(jpegDirect && jpegDirect->images().front().payload.pixels.data() == jpegReserve);
  assert(jpegDirect->sourceComponents().front().payload.partBytes.front().data() == jpegReserve);
  assert(jpegDirectSource.allocations == 1U);

  onegen::Frame multipartJpeg;
  onegen::Frame::Part jpegPart;
  jpegPart.data_type = 10U; jpegPart.reported_layout.part_type = 10U;
  jpegPart.width = jpeg.width; jpegPart.height = jpeg.height;
  jpegPart.reported_layout.width = jpeg.width; jpegPart.reported_layout.height = jpeg.height;
  jpegPart.payload = jpeg.payload;
  multipartJpeg.parts.push_back(jpegPart);
  const auto jpegMixed = oneGenGraphicsFrame(multipartJpeg, 9U, jpegSource);
  assert(jpegMixed && jpegMixed->images().size() == 1U && jpegMixed->sourceComponents().size() == 1U);
  const auto& mixedBytes = jpegMixed->sourceComponents().front().payload;
  assert(!mixedBytes.layout.format);
  assert(mixedBytes.layout.parts.front().encoding->authority == GraphicsFormatAuthority::GenTLPartDataType);
  assert(mixedBytes.layout.parts.front().encoding->code == 10U);
  assert(mixedBytes.partBytes.front().data() == jpegMixed->images().front().payload.pixels.data());
  assert(samplesEqual(mixedBytes.partBytes.front(), jpeg.payload));

  // A camera's Width/Height feature fallback is not a report about this JPEG.
  // Keep the exact valid compressed bytes, not a guessed typed image.
  auto featureFallback = jpeg;
  featureFallback.reported_layout.width.reset();
  featureFallback.reported_layout.height.reset();
  assert(featureFallback.width > 0 && featureFallback.height > 0);
  const auto fallbackJpeg = oneGenGraphicsFrame(featureFallback, 10U, jpegSource);
  assert(fallbackJpeg && fallbackJpeg->images().empty() && fallbackJpeg->sourceComponents().size() == 1U);
  const auto& fallbackOriginal = fallbackJpeg->sourceComponents().front().payload;
  assert(!fallbackOriginal.layout.extent && !fallbackOriginal.layout.parts.front().extent);
  assert(samplesEqual(fallbackOriginal.partBytes.front(), jpeg.payload));
  assert(!oneGenCanFillDirectFrame(featureFallback, featureFallback.payload));
  // One reported dimension is not a complete raster extent.
  featureFallback.reported_layout.width = jpeg.width;
  const auto oneDimension = oneGenGraphicsFrame(featureFallback, 10U, jpegSource);
  assert(oneDimension && oneDimension->images().empty() && oneDimension->sourceComponents().size() == 1U);
  assert(!oneDimension->sourceComponents().front().payload.layout.extent);
  assert(samplesEqual(oneDimension->sourceComponents().front().payload.partBytes.front(), jpeg.payload));
  auto multipartFallback = multipartJpeg;
  multipartFallback.parts.front().reported_layout.height.reset();
  const auto fallbackPart = oneGenGraphicsFrame(multipartFallback, 10U, jpegSource);
  assert(fallbackPart && fallbackPart->images().empty() && fallbackPart->sourceComponents().size() == 1U);
  assert(!fallbackPart->sourceComponents().front().payload.layout.extent);
  assert(samplesEqual(fallbackPart->sourceComponents().front().payload.partBytes.front(), jpeg.payload));

  jpeg.width = jpeg.height = 0U;
  jpeg.reported_layout.width.reset(); jpeg.reported_layout.height.reset();
  const auto jpegWithoutGeometry = oneGenGraphicsFrame(jpeg, 10U, jpegSource);
  assert(jpegWithoutGeometry && jpegWithoutGeometry->sourceComponents().size() == 1U);
  assert(jpegWithoutGeometry->images().empty());
  assert(samplesEqual(jpegWithoutGeometry->sourceComponents().front().payload.partBytes.front(), jpeg.payload));

  onegen::Frame proprietary = mono;
  proprietary.pixel_format = 0x10001080099ULL; proprietary.format_namespace = 1000U;
  proprietary.reported_layout.format = proprietary.pixel_format;
  proprietary.reported_layout.format_namespace = proprietary.format_namespace;
  OneGenFrameAnomalies originalOnlyAnomalies;
  const auto rawOnly = oneGenGraphicsFrame(proprietary, 5U, ownedSource, nullptr, nullptr, nullptr, {}, nullptr, &originalOnlyAnomalies);
  assert(rawOnly && rawOnly->sourceComponents().size() == 1U && rawOnly->images().empty());
  assert(originalOnlyAnomalies.total() == 1U && originalOnlyAnomalies.images[0].failure == GraphicsImageFailure::UnsupportedFormat);
  assert(rawOnly->sourceComponents().front().payload.layout.format->code == proprietary.pixel_format);
  assert(rawOnly->sourceComponents().front().payload.layout.format->namespaceCode == 1000U);
  assert(samplesEqual(rawOnly->sourceComponents().front().payload.partBytes.front(), proprietary.payload));

  // A vendor code may resemble a published PFNC value; its declared namespace is authoritative.
  proprietary.pixel_format = mono.pixel_format;
  proprietary.reported_layout.format = proprietary.pixel_format;
  const auto vendorCollision = oneGenGraphicsFrame(proprietary, 13U, ownedSource);
  assert(vendorCollision && vendorCollision->images().empty());
  assert(vendorCollision->sourceComponents().front().payload.layout.format->namespaceCode == 1000U);
  onegen::Frame unreported = mono;
  unreported.reported_layout.format.reset();
  unreported.reported_layout.format_namespace.reset();
  const auto absentFormat = oneGenGraphicsFrame(unreported, 14U, ownedSource);
  assert(absentFormat && absentFormat->images().empty());
  assert(!absentFormat->sourceComponents().front().payload.layout.format);
  assert(samplesEqual(absentFormat->sourceComponents().front().payload.partBytes.front(), mono.payload));
  unreported.reported_layout.format = 0U;
  const auto reportedZero = oneGenGraphicsFrame(unreported, 15U, ownedSource);
  assert(reportedZero && reportedZero->images().empty());
  assert(reportedZero->sourceComponents().front().payload.layout.format->code == 0U);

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
  OneGenFrameAnomalies mixedAnomalies;
  const auto mixed = oneGenGraphicsFrame(multi, 6U, ownedSource, nullptr, nullptr, nullptr, {}, nullptr, &mixedAnomalies);
  assert(mixed && mixed->sourceComponents().size() == 2U && mixed->images().size() == 1U);
  assert(mixedAnomalies.total() == 1U && mixedAnomalies.parts[0].reason == OneGenPlanarRejection::Reason::UnsupportedPartFormat
         && mixedAnomalies.parts[0].affectedPart == 1U);
  assert(mixed->sourceComponents().front().payload.partBytes.front().data() == mixed->images().front().payload.pixels.data());
  assert(samplesEqual(mixed->sourceComponents().back().payload.partBytes.front(), proprietary.payload));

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
  const auto confidenceFrame = oneGenGraphicsFrame(withConfidence, 16U, ownedSource);
  assert(confidenceFrame && confidenceFrame->images().size() == 1U && confidenceFrame->ranges().size() == 1U);
  const auto& originalConfidence = confidenceFrame->sourceComponents()[1];
  const auto& preview = confidenceFrame->ranges().front();
  assert(samplesEqual(originalConfidence.payload.partBytes.front(), confidence.payload));
  assert(preview.payload.rangeField.domain == MeasurementValueDomain::Native);
  assert(preview.payload.usesPixelGridXY() && preview.payload.xValues.empty() && preview.payload.yValues.empty());
  assert(samplesEqual(preview.payload.zValues, std::vector<float>(values.begin(), values.end())));
  assert(preview.descriptor.derivedFromSources.size() == 1U);
  assert(preview.descriptor.derivedFromSources.front().sourceComponentId == originalConfidence.descriptor.id);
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

// A 3D sensor can deliver independent color and calibrated coordinate data.
// RGB8_Planar and Coord3D_ABC8_Planar have the same storage shape but never the same meaning.
void planarColorIsNotCoordinates()
{
  constexpr std::uint64_t rgb = 0x02180021U;
  constexpr std::uint64_t abc = 0x021800b3U;
  assert(!onegen::coordinate_format(rgb).components);
  assert(onegen::coordinate_format(abc).components == 3U);
  for (const auto format : {rgb, abc}) {
    const auto physical = onegen::transport_image_layout(format);
    assert(physical.row_bits_per_pixel == 8U && physical.planes == 3U);
  }
  onegen::Frame color;
  color.payload_type = GenTL::PAYLOAD_TYPE_IMAGE;
  color.width = 2; color.height = 2; color.stride = 3;
  color.pixel_format = rgb; color.format_namespace = GenTL::PIXELFORMAT_NAMESPACE_PFNC_32BIT;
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
  const auto strictSpan = onegen::single_image_span(color, color.payload.data(), color.payload.size());
  const auto fittedSpan = onegen::fitted_image_span(color, color.payload.size());
  assert(strictSpan.offset == 0U && strictSpan.end == color.payload.size());
  assert(fittedSpan.offset == 0U && fittedSpan.end == color.payload.size());
  RecordingContextSource source;
  const auto colorFrame = oneGenGraphicsFrame(color, 701, source);
  assert(colorFrame && colorFrame->sourceComponents().size() == 1U);
  assert(!colorFrame->hasRangeFrame()); // RGB bytes must never be interpreted as coordinates.
  const auto& original = colorFrame->sourceComponents().front().payload;
  assert(original.layout.format && original.layout.format->code == rgb
      && original.layout.format->namespaceCode == GenTL::PIXELFORMAT_NAMESPACE_PFNC_32BIT);
  assert(original.partBytes.size() == 1U && samplesEqual(original.partBytes.front(), color.payload));
  assert(!colorFrame->hasImage()); // No planar color decoder is implemented in this adapter.
  const auto notice = oneGenRawOnlyNotice(*colorFrame);
  assert(notice.find("original source bytes retained") != std::string::npos);
  assert(notice.find("code=0x2180021 namespace=4") != std::string::npos);

  auto coordinates = color;
  coordinates.pixel_format = abc;
  coordinates.reported_layout.format = abc;
  const auto coordinateFrame = oneGenGraphicsFrame(coordinates, 702, source);
  assert(coordinateFrame && coordinateFrame->hasRangeFrame() && !coordinateFrame->hasImage());
  assert(coordinateFrame->ranges().front().payload.physicalZAt(0) == 14.5);
  assert(samplesEqual(coordinateFrame->sourceComponents().front().payload.partBytes.front(), color.payload));

  // In a normal multipart capture color remains independent of a calibrated coordinate part.
  auto multipart = color;
  multipart.payload.clear(); multipart.payload_type = GenTL::PAYLOAD_TYPE_MULTI_PART;
  onegen::Frame::Part colorPart;
  colorPart.width = color.width; colorPart.height = color.height; colorPart.stride = color.stride;
  colorPart.data_type = GenTL::PART_DATATYPE_2D_IMAGE;
  colorPart.data_format = rgb; colorPart.format_namespace = color.format_namespace;
  colorPart.payload = color.payload; colorPart.purpose_id = 1;
  reportFixturePart(colorPart); colorPart.reported_layout.x_padding = 1U;
  auto coordPart = colorPart;
  coordPart.data_type = GenTL::PART_DATATYPE_3D_IMAGE; coordPart.data_format = abc;
  coordPart.purpose_id = 2; reportFixturePart(coordPart);
  multipart.parts = {colorPart, coordPart};
  const auto combined = oneGenGraphicsFrame(multipart, 703, source);
  assert(combined && combined->sourceComponents().size() == 2U);
  assert(combined->ranges().size() == 1U && !combined->hasImage());
  assert(combined->ranges().front().payload.physicalZAt(0) == 14.5);
  for (std::size_t i = 0; i < 2U; ++i) {
    const auto& raw = combined->sourceComponents()[i].payload;
    assert(raw.layout.format && raw.layout.format->code == (i == 0U ? rgb : abc));
    assert(samplesEqual(raw.partBytes.front(), color.payload));
  }
}

// These are existing GE interpretations, not a second decoder table. Each
// case has complete, byte-aligned rows with genuine reported PFNC metadata.
void engineSourceViews()
{
  const std::array<std::string_view, 25> names{
      "Mono1p", "Mono32", "Mono32f", "YCbCr422_8", "YCbCr422_8_CbYCrY",
      "RGB10p", "RGB12p", "RGB14", "BGR10p", "BGR12p", "BGR14", "BGR16", "RGB8a32",
      "RGBa10", "RGBa10p", "RGBa12", "RGBa12p", "RGBa14", "RGBa16",
      "BGRa10", "BGRa10p", "BGRa12", "BGRa12p", "BGRa14", "BGRa16"};
  for (const auto name : names) {
    const auto entry = std::find_if(GraphicsFormatRegistry::begin(), GraphicsFormatRegistry::end(),
        [name](const auto& f) { return f.authority == GraphicsFormatAuthority::Pfnc && f.name == name; });
    assert(entry != GraphicsFormatRegistry::end());
    onegen::Frame source;
    source.payload_type = GenTL::PAYLOAD_TYPE_IMAGE;
    source.buffer_info.image_present = true;
    source.width = 64U; source.height = 2U;
    source.pixel_format = entry->code;
    source.format_namespace = GenTL::PIXELFORMAT_NAMESPACE_PFNC_32BIT;
    source.pixel_endianness = std::endian::native == std::endian::little ? 1U : 2U;
    const auto rowBytes = (source.width * ((entry->code >> 16U) & 0xffU)) / 8U;
    source.stride = rowBytes + 8U;
    source.payload.resize(source.stride * source.height, 0U);
    for (std::size_t y = 0; y < source.height; ++y)
      std::fill_n(source.payload.begin() + y * source.stride + rowBytes, 8U, 0xabU);
    source = reportFixture(std::move(source));

    // The independent test-side descriptor proves the current GE query can
    // interpret this ordinary layout, even when the old adapter map cannot.
    GraphicsSampleComponentLayout layout;
    layout.format = GraphicsFormatIdentity{GraphicsFormatAuthority::GenTL, entry->code, 4U, {}};
    layout.extent = GraphicsSampleExtent{source.width, source.height};
    GraphicsSamplePartLayout part;
    part.kind = GraphicsSampleStorageKind::Raster;
    part.extent = layout.extent;
    part.raster = GraphicsRasterLayout{GraphicsSampleRowBoundary::LinePadded, source.stride * 8U};
    part.byteOrder = source.pixel_endianness == 1U ? GraphicsSampleByteOrder::LittleEndian : GraphicsSampleByteOrder::BigEndian;
    layout.parts.push_back(part);
    assert(graphicsSourceCanAliasImage(layout, 0U, source.payload.size()));
    const auto verify = [&](const GraphicsFrame& frame) {
      assert(frame.sourceComponents().size() == 1U && frame.images().size() == 1U);
      const auto& raw = frame.sourceComponents().front();
      const auto& image = frame.images().front();
      assert(raw.payload.layout.format == layout.format);
      assert(!raw.payload.layout.standardLayoutFormat);
      assert(samplesEqual(raw.payload.partBytes.front(), source.payload));
      assert(image.payload.pixels.data() == raw.payload.partBytes.front().data());
      assert(image.descriptor.sampleAliases.size() == 1U);
      assert(image.payload.stride == static_cast<int>(source.stride));
      assert(oneGenRawOnlyNotice(frame).empty());
    };
    assert(oneGenCanFillDirectFrame(source, source.payload));
    RecordingContextSource owned;
    const auto frame = oneGenGraphicsFrame(source, 1U, owned);
    assert(frame); verify(*frame);
    FixedTestSource fixed(source.payload.size());
    std::memcpy(fixed.data(), source.payload.data(), source.payload.size());
    GraphicsFrameBuilder builder(fixed);
    const auto direct = oneGenFillFixedFrame(builder, source, fixed.data(), fixed.size(),
                                            {fixed.data(), fixed.size()});
    assert(direct.frame && fixed.fallbackCalls == 0U); verify(direct.frame.value());
    assert(direct.frame.value().firstImage()->payload.pixels.data() == fixed.data());

    onegen::Frame multi = source;
    multi.payload.clear(); multi.payload_type = GenTL::PAYLOAD_TYPE_MULTI_PART;
    onegen::Frame::Part item;
    item.data_type = GenTL::PART_DATATYPE_2D_IMAGE;
    item.data_format = source.pixel_format; item.format_namespace = source.format_namespace;
    item.width = source.width; item.height = source.height; item.stride = source.stride;
    item.payload = source.payload;
    reportFixturePart(item);
    multi.parts = {item};
    const auto multipart = oneGenGraphicsFrame(multi, 2U, owned);
    assert(multipart); verify(*multipart);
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
    frame.payload_type = GenTL::PAYLOAD_TYPE_IMAGE;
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
    part.data_type = GenTL::PART_DATATYPE_2D_IMAGE;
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

  struct SharedImageCase
  {
    std::uint64_t format;
    GraphicsImagePixelFormat expectedFormat;
    GraphicsImagePacking expectedPacking;
    std::uint32_t width;
    std::uint32_t height;
    std::size_t stride;
  };
  const std::array<SharedImageCase, 4> sharedCases{{
      {mono8, GraphicsImagePixelFormat::Mono8, GraphicsImagePacking::Packed, 4U, 1U, 4U},
      {mono16, GraphicsImagePixelFormat::Mono16, GraphicsImagePacking::Packed, 4U, 1U, 8U},
      {bayerRg8, GraphicsImagePixelFormat::BayerRG8, GraphicsImagePacking::Packed, 4U, 1U, 4U},
      {rgb8, GraphicsImagePixelFormat::RGB24, GraphicsImagePacking::Packed, 2U, 1U, 6U},
  }};

  for (const auto& item : sharedCases) {
    const auto source = explicitFrame(item.format, 1U, item.width, item.height, item.stride);
    RecordingContextSource context;
    OneGenFrameAnomalies anomalies;
    const auto converted = oneGenGraphicsFrame(source, 1U, context, nullptr, nullptr, nullptr, {}, nullptr, &anomalies);
    assert(converted && converted->sourceComponents().size() == 1U && converted->images().size() == 1U);
    const auto& original = converted->sourceComponents().front();
    const auto& image = converted->images().front();
    assert(original.payload.layout.format && original.payload.layout.format->authority == GraphicsFormatAuthority::GenTL);
    assert(original.payload.layout.format->code == item.format);
    assert(original.payload.layout.format->namespaceCode == std::optional<std::uint64_t>(1U));
    assert(samplesEqual(original.payload.partBytes.front(), source.payload));
    assert(image.payload.pixelFormat == item.expectedFormat && image.payload.packing == item.expectedPacking);
    assert(image.payload.width == static_cast<int>(item.width) && image.payload.height == static_cast<int>(item.height));
    assert(samplesEqual(image.payload.pixels, source.payload));
    assert(image.descriptor.derivedFromSources.size() == 1U
        && image.descriptor.derivedFromSources.front().sourceComponentId == original.descriptor.id);
    assert(anomalies.total() == 0U);

    onegen::Frame multipart;
    multipart.payload_type = GenTL::PAYLOAD_TYPE_MULTI_PART;
    multipart.pixel_endianness = 1U;
    multipart.reported_layout.pixel_endianness = 1U;
    multipart.parts.push_back(explicitPart(item.format, 1U, item.width, item.height, item.stride, source.payload));
    RecordingContextSource multipartContext;
    OneGenFrameAnomalies multipartAnomalies;
    const auto combined = oneGenGraphicsFrame(multipart, 1U, multipartContext, nullptr, nullptr, nullptr, {}, nullptr, &multipartAnomalies);
    assert(combined && combined->sourceComponents().size() == 1U && combined->images().size() == 1U);
    const auto& multipartOriginal = combined->sourceComponents().front();
    const auto& multipartImage = combined->images().front();
    assert(multipartOriginal.payload.layout.format && multipartOriginal.payload.layout.format->code == item.format);
    assert(multipartOriginal.payload.layout.format->namespaceCode == std::optional<std::uint64_t>(1U));
    assert(samplesEqual(multipartOriginal.payload.partBytes.front(), multipart.parts.front().payload));
    assert(multipartImage.payload.pixelFormat == item.expectedFormat && multipartImage.payload.packing == item.expectedPacking);
    assert(samplesEqual(multipartImage.payload.pixels, multipart.parts.front().payload));
    assert(multipartImage.descriptor.derivedFromSources.size() == 1U
        && multipartImage.descriptor.derivedFromSources.front().sourceComponentId == multipartOriginal.descriptor.id);
    assert(multipartAnomalies.total() == 0U);
  }

  // Legacy GVSP ID 0x25 (Mono14) uses Mono16 storage with four valid 14-bit samples.
  {
    auto source = explicitFrame(0x01100025ULL, 1U, 4U, 1U, 8U);
    source.payload = {0x01U, 0x00U, 0x34U, 0x12U, 0xAAU, 0x2AU, 0xFFU, 0x3FU};
    RecordingContextSource context;
    const auto converted = oneGenGraphicsFrame(source, 1U, context);
    assert(converted && converted->sourceComponents().size() == 1U && converted->images().size() == 1U);
    const auto& original = converted->sourceComponents().front();
    const auto& image = converted->images().front();
    assert(original.payload.layout.format && original.payload.layout.format->code == 0x01100025ULL
        && original.payload.layout.format->namespaceCode == std::optional<std::uint64_t>(1U));
    assert(samplesEqual(original.payload.partBytes.front(), source.payload));
    assert(image.payload.pixelFormat == GraphicsImagePixelFormat::Mono16);
    assert(image.payload.packing == GraphicsImagePacking::Packed);
    assert(image.payload.declaredMonoSourceBits == 14U);
    assert(samplesEqual(image.payload.pixels, source.payload));
    assert(image.descriptor.derivedFromSources.size() == 1U
        && image.descriptor.derivedFromSources.front().sourceComponentId == original.descriptor.id);

    onegen::Frame multipart;
    multipart.payload_type = GenTL::PAYLOAD_TYPE_MULTI_PART;
    multipart.pixel_endianness = 1U;
    multipart.reported_layout.pixel_endianness = 1U;
    multipart.parts.push_back(explicitPart(0x01100025ULL, 1U, 4U, 1U, 8U, source.payload));
    RecordingContextSource multipartContext;
    const auto combined = oneGenGraphicsFrame(multipart, 1U, multipartContext);
    assert(combined && combined->sourceComponents().size() == 1U && combined->images().size() == 1U);
    const auto& multipartOriginal = combined->sourceComponents().front();
    const auto& multipartImage = combined->images().front();
    assert(multipartOriginal.payload.layout.format && multipartOriginal.payload.layout.format->code == 0x01100025ULL
        && multipartOriginal.payload.layout.format->namespaceCode == std::optional<std::uint64_t>(1U));
    assert(samplesEqual(multipartOriginal.payload.partBytes.front(), multipart.parts.front().payload));
    assert(multipartImage.payload.pixelFormat == GraphicsImagePixelFormat::Mono16);
    assert(multipartImage.payload.packing == GraphicsImagePacking::Packed);
    assert(multipartImage.payload.declaredMonoSourceBits == 14U);
    assert(samplesEqual(multipartImage.payload.pixels, multipart.parts.front().payload));
    assert(multipartImage.descriptor.derivedFromSources.size() == 1U
        && multipartImage.descriptor.derivedFromSources.front().sourceComponentId == multipartOriginal.descriptor.id);
  }

  // Namespace 4 stays the PFNC 32-bit namespace.
  {
    const auto source = explicitFrame(mono8, 4U, 4U, 1U, 4U);
    RecordingContextSource context;
    const auto converted = oneGenGraphicsFrame(source, 1U, context);
    assert(converted && converted->sourceComponents().size() == 1U && converted->images().size() == 1U);
    assert(converted->images().front().payload.pixelFormat == GraphicsImagePixelFormat::Mono8);
    const auto& original = converted->sourceComponents().front().payload;
    assert(original.layout.format && original.layout.format->code == mono8
        && original.layout.format->namespaceCode == std::optional<std::uint64_t>(4U));
    assert(samplesEqual(original.partBytes.front(), source.payload));
  }

  // Exact GigE Vision registry entries keep priority over the shared-code fallback.
  {
    const auto source = explicitFrame(packedMono12, 1U, 4U, 2U, 6U);
    RecordingContextSource context;
    const auto converted = oneGenGraphicsFrame(source, 1U, context);
    assert(converted && converted->sourceComponents().size() == 1U && converted->images().size() == 1U);
    const auto& original = converted->sourceComponents().front();
    const auto& image = converted->images().front();
    assert(original.payload.layout.format && original.payload.layout.format->code == packedMono12
        && original.payload.layout.format->namespaceCode == std::optional<std::uint64_t>(1U));
    assert(image.payload.pixelFormat == GraphicsImagePixelFormat::Mono12);
    assert(image.payload.packing == GraphicsImagePacking::PackedPairs);
    assert(image.descriptor.sampleAliases.size() == 1U
        && image.descriptor.sampleAliases.front().sourceComponentId == original.descriptor.id);
    assert(image.payload.pixels.data() == original.payload.partBytes.front().data());
    assert(samplesEqual(original.payload.partBytes.front(), source.payload));
  }

  const auto expectOriginalOnly = [&](const onegen::Frame& source,
                                      std::optional<std::uint64_t> expectedNamespace,
                                      bool formatReported = true) {
    RecordingContextSource context;
    OneGenFrameAnomalies anomalies;
    const auto converted = oneGenGraphicsFrame(source, 1U, context, nullptr, nullptr, nullptr, {}, nullptr, &anomalies);
    assert(converted && converted->sourceComponents().size() == 1U && converted->images().empty());
    const auto& original = converted->sourceComponents().front().payload;
    assert(samplesEqual(original.partBytes.front(), source.payload));
    if (formatReported) {
      assert(original.layout.format && original.layout.format->authority == GraphicsFormatAuthority::GenTL);
      assert(original.layout.format->code == *source.reported_layout.format);
      assert(original.layout.format->namespaceCode == expectedNamespace);
    } else {
      assert(!original.layout.format);
    }
    assert(anomalies.total() == 1U && anomalies.imageCount == 1U
        && anomalies.images[0].failure == GraphicsImageFailure::UnsupportedFormat);
  };

  // PFNC-only formats outside the legacy GVSP set, undocumented full codes, and wider values are not GigE Vision formats.
  expectOriginalOnly(explicitFrame(0x010C0047ULL, 1U, 4U, 1U, 6U), 1U); // Mono12p, outside the legacy GVSP set
  expectOriginalOnly(explicitFrame(0x010C0001U, 1U, 4U, 1U, 4U), 1U); // wrong full code for GVSP ID 1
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
    return 0;
  }
  canonicalSourceAliases();
  planarColorIsNotCoordinates();
  engineSourceViews();
  reportedFormatNamespaces();
  RecordingContextSource localSource;

  onegen::Frame source;
  source.width = 2;
  source.height = 2;
  source.stride = 4;
  source.pixel_format = 0x01080001;
  source.payload = {1, 2, 0, 0, 3, 4, 0, 0};

  const auto frame = oneGenGraphicsFrame(reportFixture(source), 7, localSource);
  assert(frame && frame->hasImage());
  assert(frame->images().front().payload.pixelFormat == GraphicsImagePixelFormat::Mono8);
  assert(frame->images().front().payload.stride == 4);
  assert(frame->images().front().payload.frameSequence == 0); // Numbering is the SDK's, not the adapter's.

  // Direct destination path: the source is asked once for slotBytes; the frame uses the reserved bytes in place.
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
    const auto direct = oneGenBuildDirectImageFrame(reportFixture(directMeta), 8, builder, reservedPtr, slotBytes, usedBytes);
    assert(directSource.calls == 1 && directSource.beginSizes.front() == slotBytes);
    assert(direct && direct->hasImage());
    assert(direct->images().front().payload.pixels.data() == reservedPtr);
    assert(direct->images().front().payload.pixels.size() == usedBytes);
    assert(direct->images().front().payload.pixels[0] == 1 && direct->images().front().payload.pixels[3] == 4);
  }

  // Big-endian receipt keeps the reserved bytes and derives a separate presentation in a fresh plan.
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
    assert(!oneGenCanFillDirectFrame(reported, {swapPtr, raw.size()}));
    GraphicsFrameBuilder derivedBuilder(swapSource);
    const auto result = oneGenFillBorrowedFrame(derivedBuilder, reported, {swapPtr, raw.size()});
    assert(result.frame && !result.imageRejection);
    const auto& swapped = result.frame.value();
    assert(swapped.hasImage());
    const auto px = swapped.images().front().payload.pixels;
    assert(px.data() != swapPtr && px.size() == raw.size());
    assert(std::equal(raw.begin(), raw.end(), swapPtr));
    assert(samplesEqual(swapped.sourceComponents().front().payload.partBytes.front(),
                        std::vector<std::uint8_t>(raw.begin(), raw.end())));
    const std::array<std::uint8_t, 12> expectedSwap{2, 1, 4, 3, 9, 9, 6, 5, 8, 7, 9, 9};
    assert(std::equal(px.begin(), px.end(), expectedSwap.begin()));
  }

  // Normal little-endian PFNC Mono14p remains a typed image without a copy.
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
    std::optional<OneGenImageRejection> rejection;
    const auto imageFrame = oneGenBuildDirectImageFrame(reportFixture(meta), 10, builder, bytes, 16U, values.size(), nullptr, &rejection);
    assert(imageFrame && imageFrame->hasImage() && !rejection);
    const auto& image = imageFrame->images().front().payload;
    assert(image.pixelFormat == GraphicsImagePixelFormat::Mono14 && image.declaredMonoSourceBits == 14);
    assert(image.pixels.data() == bytes && image.pixels.size() == values.size());
    assert(std::equal(image.pixels.begin(), image.pixels.end(), values.begin()));
  }

  // A receipt that needs layout repair is not published through the already-open
  // reservation. Preserve its original bytes, and plan the available presentation
  // from a fresh destination, as the production direct callback does.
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
    assert(!oneGenCanFillDirectFrame(reported, {packedPtr, 16U}));
    GraphicsFrameBuilder fresh(packedSource);
    const auto packedFrame = oneGenFillBorrowedFrame(fresh, reported, {packedPtr, 16U});
    assert(packedFrame.frame);
    const auto& result = packedFrame.frame.value();
    assert(result.sourceComponents().size() == 1U);
    assert(samplesEqual(result.sourceComponents().front().payload.partBytes.front(),
                        std::vector<std::uint8_t>(16U, 0x37U)));
    assert(std::all_of(packedPtr, packedPtr + 16U, [](auto value) { return value == 0x37U; }));
    assert(packedFrame.anomalies.imageCount >= 1U);
  }

  // A direct receipt with a narrow reported stride uses a fresh plan.
  {
    onegen::Frame badDirect;
    badDirect.width = 2;
    badDirect.height = 2;
    badDirect.stride = 1;
    badDirect.pixel_format = 0x01080001;
    GraphicsFrameBuilder builder(localSource);
    std::uint8_t* const badPtr = builder.reserve(16U);
    assert(badPtr != nullptr);
    std::fill_n(badPtr, 4U, 0x21U);
    const auto reported = reportFixture(badDirect);
    assert(!oneGenCanFillDirectFrame(reported, {badPtr, 4U}));
    GraphicsFrameBuilder fresh(localSource);
    const auto result = oneGenFillBorrowedFrame(fresh, reported, {badPtr, 4U});
    assert(result.frame && result.frame.value().hasImage());
    assert(result.imageRejection && result.imageRejection->failure == GraphicsImageFailure::StrideBelowMinimum);
    assert(samplesEqual(result.frame.value().sourceComponents().front().payload.partBytes.front(),
                        std::vector<std::uint8_t>(4U, 0x21U)));
  }

  onegen::Frame multipleImages;
  onegen::Frame::Part imagePart;
  imagePart.width = 2; imagePart.height = 2; imagePart.stride = 2;
  imagePart.data_type = 1; imagePart.data_format = 0x01080001;
  imagePart.payload = {1, 2, 3, 4};
  multipleImages.parts = {imagePart, imagePart, imagePart};
  const auto labeled = oneGenGraphicsFrame(reportFixture(multipleImages), 7, localSource);
  assert(labeled && labeled->images().size() == 3);
  for (std::size_t i = 0; i < 3; ++i) {
    assert(labeled->images()[i].descriptor.displayName == "Image " + std::to_string(i + 1));
    assert(labeled->images()[i].descriptor.id == "image.0:0." + std::to_string(i));
  }
  multipleImages.parts[0].purpose_id = 1;
  multipleImages.parts[1].purpose_id = 65281;
  multipleImages.parts[2].purpose_id = 5;
  multipleImages.components = {{1, "Intensity"}, {65281, "Phase"}, {5, "Reflectance"}};
  const auto named = oneGenGraphicsFrame(reportFixture(multipleImages), 7, localSource);
  assert(named && named->images()[0].descriptor.displayName == "Intensity");
  assert(named->images()[1].descriptor.displayName == "Phase");
  assert(named->images()[2].descriptor.displayName == "Reflectance");
  multipleImages.components.push_back({1, "Ambiguous"});
  const auto ambiguousNames = oneGenGraphicsFrame(reportFixture(multipleImages), 7, localSource);
  assert(ambiguousNames && ambiguousNames->images()[0].descriptor.displayName == "Image 1");
  assert(ambiguousNames->images()[1].descriptor.displayName == "Phase");
  // The builder takes one memory block per frame, so a failure of a later allocation cannot
  // drop a single part: the whole frame is refused instead (here the first allocation succeeds
  // and the frame publishes complete).
  {
    multipleImages.components.clear();
    FailingNthAllocationContextSource failSecond(2U);
    std::string droppedDiagnostic;
    const auto partial = oneGenGraphicsFrame(reportFixture(multipleImages), 7, failSecond, &droppedDiagnostic);
    assert(partial && partial->images().size() == 3U);
    assert(droppedDiagnostic.empty());
  }

  multipleImages.components.clear();
  multipleImages.parts.resize(1);
  const auto singleImage = oneGenGraphicsFrame(reportFixture(multipleImages), 7, localSource);
  assert(singleImage && singleImage->images().front().descriptor.displayName == "Image");

  source.width = 4;
  source.height = 1;
  source.stride = 8;
  source.frame_id = 42;
  source.frame_id_present = true;
  source.pixel_format = 0x0110000d;
  source.payload.resize(8);
  const auto bayer = oneGenGraphicsFrame(reportFixture(source), 8, localSource);
  assert(bayer && bayer->images().front().payload.pixelFormat == GraphicsImagePixelFormat::BayerRG10);
  assert(bayer->metadata().frameId == "42" && bayer->metadata().frameIndex == 42U);
  // Zero is a frame number like any other; without one from the device none is made up.
  source.frame_id = 0;
  const auto numberZero = oneGenGraphicsFrame(reportFixture(source), 8, localSource);
  assert(numberZero && numberZero->metadata().frameId == "0" && numberZero->metadata().frameIndex == 0U);
  source.frame_id_present = false;
  source.frame_id = 42;
  const auto unnumbered = oneGenGraphicsFrame(reportFixture(source), 8, localSource);
  assert(unnumbered && unnumbered->metadata().frameId.empty()
      && unnumbered->metadata().frameIndex == GraphicsFrameMetadata{}.frameIndex);
  source.frame_id_present = true;

  source.stride = 5;
  source.pixel_format = 0x010a0046;
  source.payload.resize(5);
  const auto packed = oneGenGraphicsFrame(reportFixture(source), 9, localSource);
  assert(packed && packed->images().front().payload.pixelFormat == GraphicsImagePixelFormat::Mono10);

  source.pixel_format = 0x010e0104; // PFNC Mono14p.
  const std::array<std::uint8_t, 7> mono14Bytes{1, 2, 3, 4, 5, 6, 7};
  // Owned publication accepts both a byte-aligned group and a partial final byte.
  for (const auto width : {4U, 3U}) {
    source.width = width;
    source.stride = (width * 14U + 7U) / 8U;
    source.payload.assign(mono14Bytes.begin(), mono14Bytes.begin() + source.stride);
    const auto packed14 = oneGenGraphicsFrame(reportFixture(source), 9, localSource);
    assert(packed14 && packed14->hasImage());
    const auto& image = packed14->images().front().payload;
    assert(image.pixelFormat == GraphicsImagePixelFormat::Mono14 && image.declaredMonoSourceBits == 14);
    assert(image.packing == GraphicsImagePacking::Packed);
    assert(image.width == static_cast<int>(width) && image.height == 1);
    assert(image.pixels.size() == source.payload.size());
    assert(std::equal(image.pixels.begin(), image.pixels.end(), source.payload.begin()));
  }

  source.width = 2;
  source.stride = 12;
  source.pixel_format = 0x02300018;
  source.payload.resize(12);
  const auto rgb10 = oneGenGraphicsFrame(reportFixture(source), 10, localSource);
  assert(rgb10 && rgb10->images().front().payload.pixelFormat == GraphicsImagePixelFormat::RGB10);
  assert(rgb10->images().front().payload.packing == GraphicsImagePacking::LowBits);

  source.width = 4;
  source.stride = 8;
  source.pixel_format = 0x02100032;
  source.payload.resize(8);
  assert(oneGenGraphicsFrame(reportFixture(source), 11, localSource)->images().front().payload.pixelFormat
         == GraphicsImagePixelFormat::YCbCr422_8);

  // An unknown PFNC is fitted: 12 bits per pixel has no whole element size, so rows become raw Mono8 bytes.
  source.pixel_format = 0x010c0fff;
  {
    OneGenFrameAnomalies unknownAnomalies;
    const auto unknown = oneGenGraphicsFrame(reportFixture(source), 12, localSource, nullptr, nullptr, nullptr, {}, nullptr, &unknownAnomalies);
    assert(unknown && !unknown->hasImage() && unknown->sourceComponents().size() == 1U);
    assert(samplesEqual(unknown->sourceComponents().front().payload.partBytes.front(), source.payload));
    assert(unknownAnomalies.imageCount >= 1 && unknownAnomalies.images[0].failure == GraphicsImageFailure::UnsupportedFormat);
  }

  source.pixel_format = 0;
  {
    const auto unknown = oneGenGraphicsFrame(reportFixture(source), 13, localSource);
    assert(unknown && !unknown->hasImage() && unknown->sourceComponents().size() == 1U);
    assert(samplesEqual(unknown->sourceComponents().front().payload.partBytes.front(), source.payload));
  }

  source.payload_type = 5;
  source.width = 640;
  source.height = 480;
  source.stride = source.payload.size();
  assert(oneGenGraphicsFrame(reportFixture(source), 13, localSource)->images().front().payload.pixelFormat == GraphicsImagePixelFormat::Jpeg);
  source.payload_type = 0;

  source.pixel_format = 0x01100007;
  source.width = 2;
  source.height = 1;
  source.stride = 4;
  source.payload = {1, 2, 3, 4};
  source.pixel_endianness = 2;
  const auto swapped = oneGenGraphicsFrame(reportFixture(source), 13, localSource);
  assert(swapped && swapped->hasImage());
  const auto* bytes = swapped->images().front().payload.pixels.data();
  if (std::endian::native == std::endian::little)
    assert(bytes[0] == 2 && bytes[1] == 1 && bytes[2] == 4 && bytes[3] == 3);
  else
    assert(bytes[0] == 1 && bytes[1] == 2 && bytes[2] == 3 && bytes[3] == 4);
  source.pixel_endianness = 0;

  RecordingContextSource copyStorage;
  const auto copied = oneGenGraphicsFrame(reportFixture(source), 70, copyStorage);
  assert(copied && copied->hasImage());
  assert(copyStorage.calls == 1 && copyStorage.buffers.size() == 1);
  assert(copied->images().front().payload.pixels.data() == copyStorage.buffers.front());
  assert(copyStorage.sizes.front() == source.payload.size() && std::equal(source.payload.begin(), source.payload.end(), copyStorage.buffers.front()));

  RecordingContextSource swapStorage;
  source.pixel_endianness = 2;
  const auto swappedIntoStorage = oneGenGraphicsFrame(reportFixture(source), 71, swapStorage);
  assert(swappedIntoStorage && swappedIntoStorage->hasImage());
  assert(swapStorage.calls == 1 && swapStorage.buffers.size() == 1);
  const auto& sourceBytes = swappedIntoStorage->sourceComponents().front().payload.partBytes.front();
  const auto& convertedBytes = swappedIntoStorage->images().front().payload.pixels;
  assert(samplesEqual(sourceBytes, source.payload));
  assert(samplesEqual(convertedBytes, std::vector<std::uint8_t>{2, 1, 4, 3}));
  assert(sourceBytes.data() != convertedBytes.data());
  source.pixel_endianness = 0;

  onegen::Frame wordSource;
  wordSource.width = 1;
  wordSource.height = 1;
  wordSource.stride = 4;
  wordSource.pixel_format = 0x022000a7;
  wordSource.pixel_endianness = 2;
  wordSource.payload = {1, 2, 3, 4};
  RecordingContextSource wordStorage;
  const auto wordSwapped = oneGenGraphicsFrame(reportFixture(wordSource), 72, wordStorage);
  assert(wordSwapped && wordSwapped->hasImage());
  assert(wordSwapped->images().front().payload.pixelFormat
      == GraphicsImagePixelFormat::BiColorRGBG10);
  assert(wordStorage.calls == 1 && wordStorage.buffers.size() == 1);
  // A pixel of this format is two samples of one 16-bit word each, so the bytes change places within each word.
  assert(samplesEqual(wordSwapped->sourceComponents().front().payload.partBytes.front(), wordSource.payload));
  assert(samplesEqual(wordSwapped->images().front().payload.pixels, std::vector<std::uint8_t>{2, 1, 4, 3}));

  RefusingContextSource refusedClass(GraphicsFrameError::ClassRefused);
  GraphicsFrameError storageErr = GraphicsFrameError::None;
  const auto dropped = oneGenGraphicsFrame(reportFixture(source), 73, refusedClass, nullptr, nullptr, nullptr, {}, &storageErr);
  assert(!dropped && storageErr == GraphicsFrameError::ClassRefused);

  // Images of a multipart payload that got no memory are no payload without data.
  onegen::Frame imageParts;
  imageParts.parts = {imagePart};
  std::string refusedReason;
  const auto droppedParts = oneGenGraphicsFrame(
      imageParts, 74, refusedClass, &refusedReason, nullptr, nullptr, {}, &storageErr);
  assert(!droppedParts && storageErr == GraphicsFrameError::ClassRefused && refusedReason.empty());

  onegen::Frame mono16;
  mono16.width = 4;
  mono16.height = 2;
  mono16.stride = 7;
  mono16.pixel_format = 0x01100007;
  mono16.payload.resize(16);
  using Conversion = OneGenImageRejection::Conversion;
  std::optional<OneGenImageRejection> observation;
  RecordingContextSource invalidPlanSource;
  const auto narrowStride = oneGenGraphicsFrame(reportFixture(mono16), 75, invalidPlanSource, nullptr, &observation);
  assert(narrowStride && narrowStride->hasImage());
  assert(invalidPlanSource.calls == 1);
  assert(narrowStride->images().front().payload.stride == 8 && narrowStride->images().front().payload.height == 2);
  assert(observation && observation->failure == GraphicsImageFailure::StrideBelowMinimum);
  assert(observation->conversion == Conversion::Copy && observation->effectiveStride == 7);
  assert(observation->minimumRowBytes == 8 && observation->requiredBytes == 16);
  mono16.stride = 8;
  mono16.payload.resize(15);
  mono16.payload.assign(15, 0xff);
  OneGenFrameAnomalies shortAnomalies;
  const auto shortFrame = oneGenGraphicsFrame(reportFixture(mono16), 78, invalidPlanSource, nullptr, &observation, nullptr, {}, nullptr, &shortAnomalies);
  assert(shortFrame && shortFrame->hasImage());
  assert(invalidPlanSource.calls == 2);
  {
    // Planned at the declared 16 bytes: the 15 delivered bytes are copied and the last one is zero.
    const auto pixels = shortFrame->images().front().payload.pixels;
    assert(pixels.size() == 16 && pixels[14] == 0xff && pixels[15] == 0);
  }
  assert(shortAnomalies.total() == 1 && shortAnomalies.imageCount == 1);
  assert(observation && observation->failure == GraphicsImageFailure::TruncatedBytes);
  assert(observation->conversion == Conversion::Copy && observation->requiredBytes == 16);
  mono16.payload.resize(16);
  RefusingContextSource refuse(GraphicsFrameError::NoReadyCredit);
  GraphicsFrameError monoErr = GraphicsFrameError::None;
  assert(!oneGenGraphicsFrame(reportFixture(mono16), 79, refuse, nullptr, &observation, nullptr, {}, &monoErr));
  assert(monoErr == GraphicsFrameError::NoReadyCredit);
  assert(observation && observation->failure == GraphicsImageFailure::StorageRefused);
  mono16.stride = 0;
  assert(oneGenGraphicsFrame(reportFixture(mono16), 81, localSource, nullptr, &observation));
  assert(!observation);

  std::string rejectionReason;
  source.payload_type = 8;
  assert(oneGenGraphicsFrame(reportFixture(source), 13, localSource, &rejectionReason)->hasImage());
  source.payload_type = 4;
  source.buffer_info.image_present = false;
  assert(!oneGenGraphicsFrame(reportFixture(source), 13, localSource, &rejectionReason));
  source.buffer_info.image_present = true;
  assert(oneGenGraphicsFrame(reportFixture(source), 13, localSource)->hasImage());
  source.payload_type = 2;
  assert(oneGenGraphicsFrame(reportFixture(source), 13, localSource)->hasImage());
  source.payload_type = 0;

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

  const auto scene = oneGenGraphicsFrame(reportFixture(multipart), 14, localSource);
  assert(scene && scene->hasRangeFrame());
  assert(scene->ranges().front().payload.xyCoordinateMode == RangeFrameXYCoordinateMode::ExplicitXY);
  assert(scene->ranges().front().payload.zValues[0] == 2.0F);
  assert(samplesEqual(scene->ranges().front().payload.confidence, std::vector<float>({10.0F, 20.0F})));
  assert(scene->metadata().frameId == "77" && scene->metadata().frameIndex == 77U);
  assert(scene->ranges().front().payload.frameId == "77");

  // Provided storage receives every range channel once; the sealed spans share the block.
  RecordingContextSource rangeStorage;
  const auto storedScene = oneGenGraphicsFrame(reportFixture(multipart), 14, rangeStorage, nullptr);
  assert(storedScene && storedScene->hasRangeFrame());
  assert(rangeStorage.calls == 1 && rangeStorage.buffers.size() == 1);
  const auto& storedRange = storedScene->ranges().front().payload;
  assert(storedRange.zValues.allocation()->base()
      == reinterpret_cast<const std::byte*>(rangeStorage.buffers.front()));
  for (std::size_t index = 0; index < multipart.parts.size(); ++index) {
    const auto& raw = storedScene->sourceComponents()[index].payload.partBytes.front();
    assert(samplesEqual(raw, multipart.parts[index].payload));
    assert(raw.allocation()->base() == storedRange.zValues.allocation()->base());
  }
  assert(storedRange.zValues[0] == 2.0F && storedRange.zValues[1] == 3.0F);
  assert(storedRange.xValues[0] == 1.0F && storedRange.xValues[1] == 4.0F);
  assert(storedRange.yValues[0] == 2.0F && storedRange.yValues[1] == 5.0F);
  assert(samplesEqual(storedRange.validMask, std::vector<std::uint8_t>({1, 1})));
  assert(storedRange.confidence[0] == 10.0F && storedRange.confidence[1] == 20.0F);

  RecordingContextSource refusedRangeStorage;
  const auto refusedScene = oneGenGraphicsFrame(reportFixture(multipart), 14, refuse);
  assert(!refusedScene);

  // A frame that is one Range or one confidence map reports refused memory as such.
  onegen::Frame oneRange;
  oneRange.width = xyz.width;
  oneRange.height = xyz.height;
  oneRange.pixel_format = xyz.data_format;
  oneRange.payload = xyz.payload;
  oneRange.scan3d_geometry = multipart.scan3d_geometry;
  assert(oneGenGraphicsFrame(reportFixture(oneRange), 15, localSource)->hasRangeFrame());
  assert(!oneGenGraphicsFrame(reportFixture(oneRange), 15, refuse, nullptr, nullptr, nullptr, {}, &storageErr));
  assert(storageErr == GraphicsFrameError::NoReadyCredit);
  onegen::Frame oneConfidence;
  oneConfidence.width = 2;
  oneConfidence.height = 1;
  oneConfidence.pixel_format = 0x012000c8;
  oneConfidence.payload.resize(2 * sizeof(float));
  assert(oneGenGraphicsFrame(reportFixture(oneConfidence), 16, localSource)->hasRangeFrame());
  assert(!oneGenGraphicsFrame(reportFixture(oneConfidence), 16, refuse, nullptr, nullptr, nullptr, {}, &storageErr));
  assert(storageErr == GraphicsFrameError::NoReadyCredit);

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
  std::optional<OneGenPlanarRejection> standalonePlanarRejection;
  const auto c16Scene = oneGenGraphicsFrame(reportFixture(c16Frame), 15, localSource, &rejectionReason, nullptr, &standalonePlanarRejection);
  assert(c16Scene && c16Scene->hasRangeFrame()
      && rejectionReason.empty() && !standalonePlanarRejection);
  assert(c16Scene->ranges().front().payload.xyCoordinateMode == RangeFrameXYCoordinateMode::PixelGrid);
  for (const auto type : {6U, 7U, 8U}) {
    auto planarC = c16Frame;
    planarC.parts.front().data_type = type;
    const auto plane = oneGenGraphicsFrame(reportFixture(planarC), 15, localSource, &rejectionReason, nullptr, &standalonePlanarRejection);
    assert(plane && plane->hasRangeFrame() && rejectionReason.empty() && !standalonePlanarRejection);
  }
  RecordingContextSource c16Storage;
  const auto c16Stored = oneGenGraphicsFrame(reportFixture(c16Frame), 15, c16Storage, nullptr);
  assert(c16Stored && c16Stored->hasRangeFrame());
  const auto& c16Range = c16Stored->ranges().front().payload;
  assert(c16Range.zValues[0] == 6.0F && c16Range.rangeRaw[0] == 6U);
  auto c16BigEndian = c16Frame;
  c16BigEndian.pixel_endianness = 2;
  c16BigEndian.parts[0].payload = {0, 6, 0, 0};
  RecordingContextSource c16BigEndianStorage;
  const auto c16BigEndianScene = oneGenGraphicsFrame(reportFixture(c16BigEndian), 15, c16BigEndianStorage, nullptr);
  assert(c16BigEndianScene && c16BigEndianScene->hasRangeFrame());
  assert(c16BigEndianScene->ranges().front().payload.rangeRaw[0] == 6U);
  auto missingCalibration = c16Frame;
  missingCalibration.scan3d_geometry->calibrated_axes[2] = false;
  // Without usable Z calibration the scalar part is published as an uncalibrated pixel grid and counted.
  const auto uncalibratedC = oneGenGraphicsFrame(reportFixture(missingCalibration), 15, localSource, &rejectionReason, nullptr, &standalonePlanarRejection);
  assert(uncalibratedC && uncalibratedC->hasRangeFrame() && rejectionReason.empty());
  assert(uncalibratedC->ranges().front().payload.rangeField.domain == MeasurementValueDomain::Native);
  assert(standalonePlanarRejection && standalonePlanarRejection->reason == OneGenPlanarRejection::Reason::InvalidCalibration);
  onegen::Frame::Part survivingImage;
  survivingImage.data_type = 1;
  survivingImage.data_format = 0x01080001;
  survivingImage.width = 2; survivingImage.height = 1; survivingImage.stride = 2;
  survivingImage.payload = {1, 2};
  missingCalibration.parts.push_back(survivingImage);
  const auto partial = oneGenGraphicsFrame(reportFixture(missingCalibration), 15, localSource, &rejectionReason);
  assert(partial && partial->hasImage() && partial->hasRangeFrame() && rejectionReason.empty());
  missingCalibration.scan3d_geometry.reset();
  const auto native = oneGenGraphicsFrame(reportFixture(missingCalibration), 15, localSource, &rejectionReason);
  assert(native && native->hasRangeFrame() && rejectionReason.empty()
      && native->ranges().front().payload.canDeriveSurface()
      && !native->ranges().front().payload.canDerivePointCloud());
  assert(c16Scene->ranges().front().payload.physicalZAt(0) == 2.0);
  assert(samplesEqual(c16Scene->ranges().front().payload.validMask, std::vector<std::uint8_t>({1, 0})));
  auto discardedParts = c16Frame;
  auto unsupportedPart = survivingImage;
  unsupportedPart.data_type = 2;
  discardedParts.parts.push_back(unsupportedPart);
  auto orphanConfidence = survivingImage;
  orphanConfidence.data_type = 9;
  orphanConfidence.source_id = 999;
  discardedParts.parts.push_back(orphanConfidence);
  const auto retainedRange = oneGenGraphicsFrame(reportFixture(discardedParts), 16, localSource, &rejectionReason);
  // A part of an unsupported type and a confidence part without a range are fitted and published as images.
  assert(retainedRange && retainedRange->hasRangeFrame() && retainedRange->images().size() == 2);
  assert(rejectionReason.empty());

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
  const auto floatScene = oneGenGraphicsFrame(reportFixture(floating), 17, localSource);
  assert(floatScene && floatScene->hasRangeFrame());
  const auto& range = floatScene->ranges().front().payload;
  assert(range.xyCoordinateMode == RangeFrameXYCoordinateMode::PixelGrid);
  assert(range.physicalZAt(0) == -1 && range.physicalZAt(1) == -2 && range.physicalZAt(3) == 2);
  assert(samplesEqual(range.validMask, std::vector<std::uint8_t>({1, 1, 0, 1})));
  assert(range.rangeRaw.empty() && range.confidenceRaw.empty());
  assert(range.rangeBits == 32 && range.confidenceBits == 32);
  assert(range.confidence[0] == 0.25F && range.confidence[3] == 2);
  assert(samplesEqual(range.confidenceValidMask, std::vector<std::uint8_t>({1, 1, 0, 1})));
  assert(range.confidenceField.bitsPerSample == 32);
  onegen::Frame single;
  single.width = 2; single.height = 2; single.stride = 12;
  single.pixel_format = 0x012000bf;
  single.payload = floating.parts[0].payload;
  single.scan3d_geometry = floating.scan3d_geometry;
  const auto singleRange = oneGenGraphicsFrame(reportFixture(single), 23, localSource);
  assert(singleRange && singleRange->ranges().front().payload.physicalZAt(3) == 2);
  single.scan3d_geometry.reset();
  const auto preview = oneGenGraphicsFrame(reportFixture(single), 24, localSource);
  assert(preview && preview->ranges().front().payload.xyCoordinateMode == RangeFrameXYCoordinateMode::PixelGrid);
  assert(preview->ranges().front().payload.rangeField.domain == MeasurementValueDomain::Native);
  assert(preview->ranges().front().payload.zValues[3] == 6);
  assert(preview->ranges().front().payload.canDeriveSurface());
  assert(!preview->ranges().front().payload.canDerivePointCloud());
  single.parts = {floating.parts[0]};
  single.parts[0].data_type = 1;
  single.scan3d_geometry.reset();
  assert(oneGenGraphicsFrame(reportFixture(single), 24, localSource)->ranges().front().payload.canDeriveSurface());
  single.parts.clear();
  single.pixel_format = 0x012000c8;
  single.payload = floating.parts[1].payload;
  const auto confidencePreview = oneGenGraphicsFrame(reportFixture(single), 25, localSource);
  assert(confidencePreview && confidencePreview->hasRangeFrame());
  assert(confidencePreview->ranges().front().payload.rangeField.domain == MeasurementValueDomain::Native);
  assert(confidencePreview->ranges().front().payload.zValues[3] == 2);
  assert(confidencePreview->ranges().front().payload.usesPixelGridXY());
  assert(samplesEqual(confidencePreview->ranges().front().payload.validMask, std::vector<std::uint8_t>({1, 1, 0, 1})));
  single.parts = {floating.parts[1]};
  assert(oneGenGraphicsFrame(reportFixture(single), 26, localSource)->ranges().front().payload.rangeField.displayName == "Confidence");
  single.pixel_endianness = 3;
  {
    OneGenFrameAnomalies endianAnomalies;
    const auto endianFrame = oneGenGraphicsFrame(reportFixture(single), 27, localSource, nullptr, nullptr, nullptr, {}, nullptr, &endianAnomalies);
    assert(endianFrame && endianFrame->hasRangeFrame());
    assert(endianAnomalies.partCount == 1 && endianAnomalies.parts[0].reason == OneGenPlanarRejection::Reason::InvalidLayout);
  }
  // The complete vendor PixelFormat enumeration, including padded monochrome rows.
  for (const auto format : {0x01080001U, 0x01100007U}) {
    onegen::Frame mono;
    mono.width = 2; mono.height = 2; mono.stride = 6;
    mono.pixel_format = format; mono.payload.resize(12);
    assert(oneGenGraphicsFrame(reportFixture(mono), 28, localSource)->hasImage());
    onegen::Frame::Part imagePart;
    imagePart.width = 2; imagePart.height = 2; imagePart.stride = 6;
    imagePart.data_type = 1; imagePart.data_format = format; imagePart.payload = mono.payload;
    mono.parts = {imagePart};
    assert(oneGenGraphicsFrame(reportFixture(mono), 29, localSource)->hasImage());
    mono.scan3d_geometry = floating.scan3d_geometry;
    mono.parts.insert(mono.parts.begin(), floating.parts[0]);
    const auto paired = oneGenGraphicsFrame(reportFixture(mono), 30, localSource);
    assert(paired && paired->hasImage() && paired->hasRangeFrame());
    assert(paired->images().front().descriptor.groupId == "0:0");
    assert(paired->ranges().front().descriptor.groupId == "0:0");
    assert(samplesEqual(paired->ranges().front().payload.intensity, std::vector<float>({0, 0, 0, 0})));
    assert(paired->ranges().front().payload.intensityField.bitsPerSample == (format == 0x01080001U ? 8 : 16));

    auto secondRangePart = floating.parts[0];
    secondRangePart.region_id = 1;
    auto secondImagePart = imagePart;
    secondImagePart.region_id = 1;
    mono.parts.push_back(std::move(secondRangePart));
    mono.parts.push_back(std::move(secondImagePart));
    const auto multiple = oneGenGraphicsFrame(reportFixture(mono), 31, localSource);
    assert(multiple && multiple->ranges().size() == 2 && multiple->images().size() == 2);
    assert(multiple->ranges()[0].descriptor.id != multiple->ranges()[1].descriptor.id);
    assert(multiple->images()[0].descriptor.id != multiple->images()[1].descriptor.id);
    assert(multiple->ranges()[1].descriptor.groupId == "0:1");
    assert(multiple->images()[1].descriptor.groupId == "0:1");
  }
  floating.scan3d_geometry->invalid_enabled[2] = true;
  floating.scan3d_geometry->invalid_value[2] = -2;
  assert(oneGenGraphicsFrame(reportFixture(floating), 18, localSource)->ranges().front().payload.validMask[1] == 0);
  floating.parts[1].payload.pop_back();
  {
    // The confidence part lacks its last padding byte: the channel stays, the shortfall is counted.
    OneGenFrameAnomalies confidenceAnomalies;
    const auto shortConfidence = oneGenGraphicsFrame(reportFixture(floating), 19, localSource, nullptr, nullptr, nullptr, {}, nullptr, &confidenceAnomalies);
    assert(shortConfidence && shortConfidence->ranges().front().payload.confidence.size() == 4);
    assert(confidenceAnomalies.partCount == 1
        && confidenceAnomalies.parts[0].reason == OneGenPlanarRejection::Reason::AuxiliaryLayoutRejected);
  }
  floating.pixel_endianness = 3;
  {
    OneGenFrameAnomalies endianAnomalies;
    const auto endianScene = oneGenGraphicsFrame(reportFixture(floating), 20, localSource, nullptr, nullptr, nullptr, {}, nullptr, &endianAnomalies);
    assert(endianScene && endianScene->hasRangeFrame() && endianAnomalies.partCount >= 1);
    assert(endianAnomalies.parts[0].reason == OneGenPlanarRejection::Reason::InvalidLayout);
  }
  floating.pixel_endianness = 0;
  floating.parts[0].payload.pop_back();
  {
    OneGenFrameAnomalies truncatedAnomalies;
    const auto truncatedRange = oneGenGraphicsFrame(reportFixture(floating), 21, localSource, nullptr, nullptr, nullptr, {}, nullptr, &truncatedAnomalies);
    assert(truncatedRange && truncatedRange->hasRangeFrame());
    assert(truncatedAnomalies.partCount >= 1
        && truncatedAnomalies.parts[0].reason == OneGenPlanarRejection::Reason::TruncatedPlane);
  }
  floating.parts[0].payload.resize(24);
  floating.scan3d_geometry.reset();
  const auto uncalibrated = oneGenGraphicsFrame(reportFixture(floating), 22, localSource);
  assert(uncalibrated && uncalibrated->hasRangeFrame());
  assert(uncalibrated->ranges().front().payload.xyCoordinateMode == RangeFrameXYCoordinateMode::PixelGrid);
  assert(uncalibrated->ranges().front().payload.canDeriveSurface());

  // Independent PFNC fixtures exercise every unpacked C/AC/ABC layout in both byte orders.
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
    const auto converted = oneGenGraphicsFrame(reportFixture(coordinates), 31, localSource);
    assert(converted && converted->hasRangeFrame());
    const auto& decoded = converted->ranges().front().payload;
    assert(decoded.physicalZAt(0) == 9.5 && decoded.physicalZAt(1) == -1);
    assert(samplesEqual(decoded.validMask, std::vector<std::uint8_t>({1, 1, 1, 1}))); // Zero is valid unless declared invalid.
    if (layout.components > 1) {
      assert(decoded.xValues[0] == 12 && decoded.xValues[3] == 18);
      assert(decoded.yValues[0] == (layout.components == 3 ? 53 : 20));
      assert(decoded.yValues[3] == (layout.components == 3 ? 62 : 23));
    }
    onegen::Frame::Part coordinatePart;
    coordinatePart.width = 2; coordinatePart.height = 2; coordinatePart.stride = coordinates.stride;
    coordinatePart.data_type = 5; coordinatePart.data_format = layout.format; coordinatePart.payload = coordinates.payload;
    coordinates.parts = {coordinatePart};
    assert(oneGenGraphicsFrame(reportFixture(coordinates), 32, localSource)->ranges().front().payload.physicalZAt(0) == 9.5);
    if (layout.components == 3 && layout.planar) {
      const std::array<std::uint64_t, 3> planeFormats = layout.bytes == 1
          ? std::array<std::uint64_t, 3>{0x010800af, 0x010800b0, 0x010800b1}
          : (layout.bytes == 2 ? std::array<std::uint64_t, 3>{0x011000b6, 0x011000b7, 0x011000b8}
                              : std::array<std::uint64_t, 3>{0x012000bd, 0x012000be, 0x012000bf});
      coordinates.parts.clear();
      for (unsigned axis = 0; axis < 3; ++axis) {
        auto plane = coordinatePart;
        plane.data_format = planeFormats[axis];
        plane.payload.assign(coordinates.payload.begin() + axis * planeSize,
                             coordinates.payload.begin() + (axis + 1) * planeSize);
        coordinates.parts.push_back(std::move(plane));
      }
      const auto separated = oneGenGraphicsFrame(reportFixture(coordinates), 42, localSource);
      assert(separated && separated->ranges().front().payload.xValues[0] == 12 && separated->ranges().front().payload.physicalZAt(0) == 9.5);
      for (auto& plane : coordinates.parts) plane.data_type = 7;
      const auto declaredPlanes = oneGenGraphicsFrame(reportFixture(coordinates), 42, localSource);
      assert(declaredPlanes && declaredPlanes->hasRangeFrame()
          && declaredPlanes->ranges().front().payload.xValues[0] == 12);
      const auto firstPlanarGroup = coordinates.parts;
      for (auto plane : firstPlanarGroup) {
        plane.region_id = 1;
        coordinates.parts.push_back(std::move(plane));
      }
      const auto multiplePlanar = oneGenGraphicsFrame(reportFixture(coordinates), 68, localSource);
      assert(multiplePlanar && multiplePlanar->ranges().size() == 2);
      assert(multiplePlanar->ranges()[0].descriptor.groupId == "0:0");
      assert(multiplePlanar->ranges()[1].descriptor.groupId == "0:1");
      coordinates.parts.resize(firstPlanarGroup.size());

      using PlanarReason = OneGenPlanarRejection::Reason;
      std::optional<OneGenPlanarRejection> planarRejection;
      const auto inspectPlanar = [&] {
        return oneGenGraphicsFrame(reportFixture(coordinates), 43, localSource, nullptr, nullptr, &planarRejection);
      };
      coordinates.parts[1].source_id = 9;
      assert(inspectPlanar());
      assert(planarRejection && planarRejection->reason == PlanarReason::MissingAxis);
      assert(planarRejection->anchorPart == 0 && planarRejection->matchedAxes == 0b101U);
      assert(planarRejection->shapeMismatchAxes == 0 && planarRejection->namespaceMismatchAxes == 0);
      coordinates.parts[1].source_id = 0;

      coordinates.parts.erase(coordinates.parts.begin());
      assert(inspectPlanar());
      assert(planarRejection && planarRejection->reason == PlanarReason::MissingAxis);
      assert(planarRejection->anchorPart == 0 && planarRejection->matchedAxes == 0b110U);
      coordinates.parts = firstPlanarGroup;

      ++coordinates.parts[1].width;
      // Explicitly declare an incompatible namespace, not an absent metadata field.
      coordinates.parts[1].format_namespace = 1000U;
      OneGenFrameAnomalies mismatchAnomalies;
      const auto mismatched = oneGenGraphicsFrame(reportFixture(coordinates), 43, localSource,
          nullptr, nullptr, &planarRejection, {}, nullptr, &mismatchAnomalies);
      assert(mismatched);
      assert(planarRejection && planarRejection->reason == PlanarReason::MissingAxis);
      assert(planarRejection->matchedAxes == 0b101U);
      const auto& unmatched = mismatched->sourceComponents()[1].payload;
      assert(unmatched.layout.format->namespaceCode == 1000U);
      assert(samplesEqual(unmatched.partBytes.front(), coordinates.parts[1].payload));
      assert(std::any_of(mismatchAnomalies.parts.begin(), mismatchAnomalies.parts.begin() + mismatchAnomalies.partCount,
          [](const auto& evidence) { return evidence.reason == PlanarReason::UnsupportedPartFormat && evidence.affectedPart == 1U; }));
      coordinates.parts = firstPlanarGroup;

      coordinates.parts.push_back(coordinates.parts.front());
      assert(inspectPlanar());
      assert(planarRejection && planarRejection->reason == PlanarReason::DuplicateAxis);
      assert(planarRejection->duplicateAxes == 0b001U && planarRejection->affectedPart == 3);
      coordinates.parts.pop_back();

      coordinates.parts[1].stride = 2 * layout.bytes - 1;
      {
        // The plane is joined row by row; the missing byte of each row is zero and the stride is counted.
        const auto joinedNarrow = inspectPlanar();
        assert(joinedNarrow && joinedNarrow->hasRangeFrame());
      }
      assert(planarRejection && planarRejection->reason == PlanarReason::StrideBelowMinimum);
      assert(planarRejection->affectedPart == 1);
      assert(planarRejection->minimumRowBytes == 2 * layout.bytes);
      assert(planarRejection->requiredBytes == 4 * layout.bytes);
      coordinates.parts = firstPlanarGroup;

      coordinates.parts[1].payload.pop_back();
      {
        const auto joinedShort = inspectPlanar();
        assert(joinedShort && joinedShort->hasRangeFrame());
      }
      assert(planarRejection && planarRejection->reason == PlanarReason::TruncatedPlane);
      assert(planarRejection->affectedPart == 1 && planarRejection->readableBytes == planeSize - 1);
      assert(planarRejection->requiredBytes == planeSize);

      onegen::Frame::Part survivingImage;
      survivingImage.width = 2; survivingImage.height = 2; survivingImage.stride = 2;
      survivingImage.data_type = 1; survivingImage.data_format = 0x01080001;
      survivingImage.payload = {1, 2, 3, 4};
      coordinates.parts.push_back(survivingImage);
      const auto partial = inspectPlanar();
      assert(partial && partial->hasImage() && partial->hasRangeFrame());
      assert(planarRejection && planarRejection->reason == PlanarReason::TruncatedPlane);

      auto unusableImage = survivingImage;
      unusableImage.payload.clear();
      coordinates.parts.push_back(std::move(unusableImage));
      std::string otherRejections;
      const auto mixed = oneGenGraphicsFrame(reportFixture(coordinates), 43, localSource, &otherRejections, nullptr, &planarRejection);
      assert(mixed && mixed->hasImage() && planarRejection);
      assert(otherRejections.find("part=4 ") != std::string::npos);
      assert(otherRejections.find("part=1 ") == std::string::npos);

      coordinates.parts = firstPlanarGroup;
      assert(inspectPlanar()->hasRangeFrame());
      assert(!planarRejection);
      auto missingCalibration = coordinates;
      missingCalibration.scan3d_geometry.reset();
      (void)oneGenGraphicsFrame(reportFixture(missingCalibration), 44, localSource, nullptr, nullptr, &planarRejection);
      assert(planarRejection && planarRejection->reason == PlanarReason::MissingCalibration);
      assert(planarRejection->matchedAxes == 0b111U && !planarRejection->affectedPart);

      assert(!oneGenGraphicsFrame(reportFixture(coordinates), 45, refuse, nullptr, nullptr, &planarRejection));
      assert(planarRejection && planarRejection->reason == PlanarReason::RangeStorageRefused);
    }
    if (layout.components == 3) {
      coordinates.parts = {coordinatePart};
      coordinates.parts.push_back(scalarPart(0x012000c8, 9, {0.25F, 0.75F, nan, 2}));
      if (endian == 2) {
        auto& bytes = coordinates.parts.back().payload;
        for (unsigned row = 0; row < 2; ++row) for (unsigned col = 0; col < 2; ++col)
          std::reverse(bytes.begin() + row * 12 + col * 4, bytes.begin() + row * 12 + col * 4 + 4);
      }
      coordinates.parts.back().source_id = 1;
      assert(oneGenGraphicsFrame(reportFixture(coordinates), 45, localSource)->ranges().front().payload.confidence.empty());
      coordinates.parts.back().source_id = 0;
      assert(oneGenGraphicsFrame(reportFixture(coordinates), 46, localSource)->ranges().front().payload.confidence[0] == 0.25F);
      geometry.output_mode = "CalibratedABC_PointCloud";
      const auto cloudFrame = oneGenGraphicsFrame(reportFixture(coordinates), 47, localSource);
      assert(cloudFrame && cloudFrame->hasRangeFrame() && !cloudFrame->hasPointCloud()
          && !cloudFrame->hasSurfaceMesh());
      const RangeFrame& cloudRange = cloudFrame->ranges().front().payload;
      assert(cloudRange.canDerivePointCloud());
      assert(cloudRange.xValues.size() == 4 && cloudRange.xValues[0] == 12
          && cloudRange.yValues[0] == 53 && cloudRange.physicalZAt(0) == 9.5);
      assert(cloudRange.confidence.size() == 4 && cloudRange.confidence[0] == 0.25F);
      geometry.invalid_enabled[2] = true;
      const auto filteredFrame = oneGenGraphicsFrame(reportFixture(coordinates), 48, localSource);
      assert(filteredFrame && filteredFrame->hasRangeFrame() && !filteredFrame->hasPointCloud());
      assert(samplesEqual(filteredFrame->ranges().front().payload.validMask, std::vector<std::uint8_t>({1, 0, 1, 1})));
      geometry.invalid_enabled[2] = false;
      coordinates.parts.clear();
      const auto singleCloudFrame = oneGenGraphicsFrame(reportFixture(coordinates), 49, localSource);
      assert(singleCloudFrame && singleCloudFrame->hasRangeFrame()
          && singleCloudFrame->ranges().front().payload.canDerivePointCloud());
      geometry.output_mode = "CalibratedABC_Grid";
    }
    coordinates.parts.clear();
    geometry.invalid_enabled[2] = true; geometry.invalid_value[2] = 0;
    assert(oneGenGraphicsFrame(reportFixture(coordinates), 33, localSource)->ranges().front().payload.validMask[1] == 0);
    coordinates.payload.pop_back();
    {
      std::optional<OneGenPlanarRejection> shortCoordinates;
      const auto shortScene = oneGenGraphicsFrame(reportFixture(coordinates), 34, localSource, nullptr, nullptr, &shortCoordinates);
      assert(shortScene && shortScene->hasRangeFrame());
      assert(shortCoordinates && shortCoordinates->reason == OneGenPlanarRejection::Reason::TruncatedPlane);
    }
  }
  onegen::Frame rectifiedFrame;
  rectifiedFrame.scan3d_geometry = multipart.scan3d_geometry;
  rectifiedFrame.scan3d_geometry->output_mode = "RectifiedC";
  rectifiedFrame.scan3d_geometry->coordinate_system = "Cartesian";
  rectifiedFrame.scan3d_geometry->scale = {2, -3, 0.5};
  rectifiedFrame.scan3d_geometry->offset = {10, 20, -1};
  rectifiedFrame.parts = {scalarPart(0x012000bf, 5, {0, 1, 2, 3})};
  auto rectifiedScene = oneGenGraphicsFrame(reportFixture(rectifiedFrame), 35, localSource);
  assert(rectifiedScene && rectifiedScene->ranges().front().payload.xyCoordinateMode == RangeFrameXYCoordinateMode::UniformPhysical);
  assert(rectifiedScene->ranges().front().payload.xScale == 2 && rectifiedScene->ranges().front().payload.yScale == -3);
  assert(rectifiedScene->ranges().front().payload.xOffset == 10 && rectifiedScene->ranges().front().payload.yOffset == 20);
  rectifiedFrame.scan3d_geometry->distance_unit = "Meter";
  const auto meterRectified = oneGenGraphicsFrame(reportFixture(rectifiedFrame), 35, localSource);
  assert(meterRectified && meterRectified->ranges().front().payload.xScale == 2000
      && meterRectified->ranges().front().payload.yOffset == 20000);
  rectifiedFrame.scan3d_geometry->distance_unit = "Millimeter";
  rectifiedFrame.scan3d_geometry->calibrated_axes[0] = false;
  // Rectified C without all axes is fitted as an uncalibrated pixel grid; each fit is counted.
  const auto reasonOf = [&](std::uint64_t sequence) {
    std::optional<OneGenPlanarRejection> evidence;
    const auto fitted = oneGenGraphicsFrame(reportFixture(rectifiedFrame), sequence, localSource, nullptr, nullptr, &evidence);
    assert(fitted && fitted->hasRangeFrame());
    return evidence ? std::optional(evidence->reason) : std::nullopt;
  };
  assert(reasonOf(36) == OneGenPlanarRejection::Reason::InvalidCalibration);
  rectifiedFrame.scan3d_geometry->output_mode = "CalibratedC";
  assert(!reasonOf(37));
  rectifiedFrame.scan3d_geometry->coordinate_system = "Spherical";
  assert(reasonOf(38) == OneGenPlanarRejection::Reason::UnsupportedGeometry);
  rectifiedFrame.scan3d_geometry->coordinate_system = "Cartesian";
  rectifiedFrame.scan3d_geometry->output_mode = "DisparityC";
  assert(reasonOf(39) == OneGenPlanarRejection::Reason::InvalidCalibration);
  rectifiedFrame.scan3d_geometry->output_mode = "RectifiedC_Linescan";
  assert(reasonOf(40) == OneGenPlanarRejection::Reason::UnsupportedGeometry);
  rectifiedFrame.scan3d_geometry->output_mode = "UncalibratedC";
  rectifiedFrame.scan3d_geometry->distance_unit.clear();
  const auto rawScene = oneGenGraphicsFrame(reportFixture(rectifiedFrame), 41, localSource);
  assert(rawScene && rawScene->ranges().front().payload.rangeField.domain == MeasurementValueDomain::Native);
  assert(rawScene->ranges().front().payload.zValues[3] == 3 && rawScene->ranges().front().payload.usesPixelGridXY());

  rectifiedFrame.scan3d_geometry->output_mode = "CalibratedC";
  rectifiedFrame.scan3d_geometry->distance_unit = "Millimeter";
  rectifiedFrame.scan3d_geometry->scale[2] = 1e100;
  const auto overflowScene = oneGenGraphicsFrame(reportFixture(rectifiedFrame), 50, localSource);
  assert(overflowScene && samplesEqual(overflowScene->ranges().front().payload.validMask, std::vector<std::uint8_t>({1, 0, 0, 0})));

  rectifiedFrame.scan3d_geometry->output_mode = "CalibratedABC_PointCloud";
  rectifiedFrame.parts = {scalarPart(0x012000c8, 9, {0.25F, 0.75F, nan, 2})};
  const auto confidenceOnly = oneGenGraphicsFrame(reportFixture(rectifiedFrame), 51, localSource);
  assert(confidenceOnly && confidenceOnly->hasRangeFrame() && !confidenceOnly->hasPointCloud());
  assert(confidenceOnly->ranges().front().payload.rangeField.domain == MeasurementValueDomain::Native);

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
  const auto packedScene = oneGenGraphicsFrame(reportFixture(packedC), 52, localSource);
  assert(packedScene && packedScene->ranges().front().payload.physicalZAt(0) == 0 && packedScene->ranges().front().payload.physicalZAt(1) == 1);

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
  const auto f64Scene = oneGenGraphicsFrame(reportFixture(f64), 53, localSource);
  assert(f64Scene && f64Scene->ranges().front().payload.physicalZAt(0) == 1 && f64Scene->ranges().front().payload.physicalZAt(1) == 5);
  auto be64 = f64;
  be64.pixel_endianness = 2;
  if (std::endian::native == std::endian::little)
    for (std::size_t i = 0; i + 8 <= be64.payload.size(); i += 8)
      std::reverse(be64.payload.begin() + i, be64.payload.begin() + i + 8);
  assert(oneGenGraphicsFrame(reportFixture(be64), 67, localSource)->ranges().front().payload.physicalZAt(0) == 1);
  f64.scan3d_geometry->distance_unit = "Meter";
  f64.scan3d_geometry->scale[2] = 1;
  f64.scan3d_geometry->offset[2] = 0;
  const auto meterScene = oneGenGraphicsFrame(reportFixture(f64), 54, localSource);
  assert(meterScene && meterScene->ranges().front().payload.physicalZAt(0) == 1000);
  assert(meterScene->ranges().front().payload.xyCoordinateMode == RangeFrameXYCoordinateMode::PixelGrid);
  f64.scan3d_geometry->distance_unit = "Inch";
  assert(oneGenGraphicsFrame(reportFixture(f64), 60, localSource)->ranges().front().payload.physicalZAt(0) == 25.4F);

  onegen::Frame disparity;
  disparity.parts = {scalarPart(0x012000bf, 5, {2, 4, 2, 4})};
  disparity.scan3d_geometry.emplace();
  disparity.scan3d_geometry->output_mode = "DisparityC";
  disparity.scan3d_geometry->distance_unit = "Millimeter";
  disparity.scan3d_geometry->scale = {1, 1, 1};
  disparity.scan3d_geometry->focal_length = 10;
  disparity.scan3d_geometry->baseline = 5;
  const auto disparityScene = oneGenGraphicsFrame(reportFixture(disparity), 55, localSource);
  assert(disparityScene && disparityScene->ranges().front().payload.physicalZAt(0) == 25);
  assert(disparityScene->ranges().front().payload.physicalZAt(1) == 12.5F);
  disparity.scan3d_geometry->principal_u = 0;
  disparity.scan3d_geometry->principal_v = 0;
  const auto projected = oneGenGraphicsFrame(reportFixture(disparity), 56, localSource);
  assert(projected && projected->ranges().front().payload.xyCoordinateMode == RangeFrameXYCoordinateMode::ExplicitXY);
  assert(projected->ranges().front().payload.xValues[1] == 1.25F);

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
  const auto sphere = oneGenGraphicsFrame(reportFixture(spherical), 57, localSource);
  assert(sphere && sphere->ranges().front().payload.xValues[0] == 0 && sphere->ranges().front().payload.yValues[0] == 0);
  assert(sphere->ranges().front().payload.zValues[0] == 2);

  onegen::Frame cylindrical = spherical;
  cylindrical.scan3d_geometry->coordinate_system = "Cylindrical";
  const float cyl[] = {0.F, 3.F, 2.F};
  std::memcpy(cylindrical.parts[0].payload.data(), cyl, sizeof(cyl));
  const auto cylinder = oneGenGraphicsFrame(reportFixture(cylindrical), 58, localSource);
  assert(cylinder && cylinder->ranges().front().payload.xValues[0] == 2 && cylinder->ranges().front().payload.yValues[0] == 3);
  assert(cylinder->ranges().front().payload.zValues[0] == 0);

  onegen::Frame meterCloud = spherical;
  meterCloud.scan3d_geometry->output_mode = "CalibratedABC_PointCloud";
  meterCloud.scan3d_geometry->coordinate_system = "Cartesian";
  meterCloud.scan3d_geometry->distance_unit = "Meter";
  const float meterAbc[] = {1.F, 2.F, 3.F};
  std::memcpy(meterCloud.parts[0].payload.data(), meterAbc, sizeof(meterAbc));
  const auto meterPoints = oneGenGraphicsFrame(reportFixture(meterCloud), 66, localSource);
  assert(meterPoints && meterPoints->hasRangeFrame() && !meterPoints->hasPointCloud());
  const RangeFrame& meterRange = meterPoints->ranges().front().payload;
  assert(meterRange.canDerivePointCloud());
  assert(meterRange.lengthUnit == GraphicsLengthUnit::Millimeter);
  assert(meterRange.xValues[0] == 1000 && meterRange.yValues[0] == 2000);
  assert(meterRange.physicalZAt(0) == 3000);
  // Explicit X/Y are converted themselves; a pitch would claim a grid that the range does not have.
  assert(meterRange.xyCoordinateMode == RangeFrameXYCoordinateMode::ExplicitXY);
  assert(meterRange.xScale == 1 && meterRange.yScale == 1 && meterRange.xOffset == 0 && meterRange.yOffset == 0);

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
  const auto bitConfidence = oneGenGraphicsFrame(reportFixture(confidenceBits), 59, localSource);
  assert(bitConfidence && samplesEqual(bitConfidence->ranges().front().payload.confidence, std::vector<float>({1, 0, 1, 0})));
  assert(bitConfidence->ranges().front().payload.confidenceBits == 1);
  confidenceBits.parts[1].data_format = 0x010100c5;
  confidenceBits.parts[1].stride = 1;
  confidenceBits.parts[1].payload = {0x05, 0x05};
  const auto packedConfidence = oneGenGraphicsFrame(reportFixture(confidenceBits), 61, localSource);
  assert(packedConfidence && samplesEqual(packedConfidence->ranges().front().payload.confidence, std::vector<float>({1, 0, 1, 0})));
  assert(packedConfidence->ranges().front().payload.confidenceBits == 1);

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
  const auto rectifiedAc = oneGenGraphicsFrame(reportFixture(packedAc), 62, localSource);
  assert(rectifiedAc && rectifiedAc->ranges().front().payload.xValues[0] == 1);
  assert(rectifiedAc->ranges().front().payload.yValues[0] == 5 && rectifiedAc->ranges().front().payload.zValues[0] == 2);
  packedAc.scan3d_geometry->output_mode = "CalibratedAC";
  assert(oneGenGraphicsFrame(reportFixture(packedAc), 63, localSource)->ranges().front().payload.zValues[0] == 2);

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
  const auto assembled64 = oneGenGraphicsFrame(reportFixture(planar64), 64, localSource);
  assert(assembled64 && assembled64->ranges().front().payload.xValues[0] == 1);
  assert(assembled64->ranges().front().payload.yValues[0] == 2 && assembled64->ranges().front().payload.zValues[0] == 3);

  onegen::Frame sphereRectified;
  sphereRectified.parts = {scalarPart(0x012000bf, 5, {2, 2, 2, 2})};
  sphereRectified.scan3d_geometry.emplace();
  sphereRectified.scan3d_geometry->output_mode = "RectifiedC";
  sphereRectified.scan3d_geometry->coordinate_system = "Spherical";
  sphereRectified.scan3d_geometry->distance_unit = "Millimeter";
  sphereRectified.scan3d_geometry->scale = {2, 3, 1};
  sphereRectified.scan3d_geometry->offset = {0, 0, 0};
  const auto sphereGrid = oneGenGraphicsFrame(reportFixture(sphereRectified), 65, localSource);
  assert(sphereGrid && sphereGrid->ranges().front().payload.xValues[0] == 0);
  assert(sphereGrid->ranges().front().payload.yValues[0] == 0 && sphereGrid->ranges().front().payload.zValues[0] == 2);
  // The angles per column and row are not a pitch of X/Y.
  assert(sphereGrid->ranges().front().payload.xyCoordinateMode == RangeFrameXYCoordinateMode::ExplicitXY);
  assert(sphereGrid->ranges().front().payload.xScale == 1 && sphereGrid->ranges().front().payload.yScale == 1);

  multipart.scan3d_geometry->distance_unit.clear();
  {
    // An unknown distance unit keeps the values, labeled millimeters, and counts the anomaly.
    OneGenFrameAnomalies unitAnomalies;
    const auto unitScene = oneGenGraphicsFrame(reportFixture(multipart), 16, localSource, nullptr, nullptr, nullptr, {}, nullptr, &unitAnomalies);
    assert(unitScene && unitScene->hasRangeFrame());
    assert(unitScene->ranges().front().payload.lengthUnit == GraphicsLengthUnit::Millimeter);
    assert(unitAnomalies.partCount == 1 && unitAnomalies.parts[0].reason == OneGenPlanarRejection::Reason::UnsupportedUnit);
  }

  // ---- Fit instead of reject: every anomaly is counted, the data is published. ----
  // The per-frame record is fixed-size: it never allocates per frame.
  static_assert(std::is_trivially_destructible_v<OneGenFrameAnomalies>
      && std::is_trivially_copyable_v<OneGenFrameAnomalies>);
  {
    // An unknown reported format retains its original identity and complete bytes.
    struct UnknownCase { std::uint64_t pfnc; };
    const UnknownCase unknownCases[] = {
      {0x01080999},
      {0x01100999},
      {0x02180999},
      {0x02200999},
      {0x01400999}, // 64 bits per pixel: eight raw bytes per pixel
    };
    for (const auto& unknownCase : unknownCases) {
      onegen::Frame frameSource;
      frameSource.width = 4; frameSource.height = 2;
      frameSource.pixel_format = unknownCase.pfnc;
      const auto bytesPerPixel = static_cast<std::size_t>((unknownCase.pfnc >> 16U) & 0xffU) / 8U;
      frameSource.stride = 4 * bytesPerPixel;
      frameSource.payload.assign(frameSource.stride * 2, 0x5a);
      OneGenFrameAnomalies counted;
      const auto fitted = oneGenGraphicsFrame(reportFixture(frameSource), 90, localSource, nullptr, nullptr, nullptr, {}, nullptr, &counted);
      assert(fitted && !fitted->hasImage() && fitted->sourceComponents().size() == 1U);
      const auto& original = fitted->sourceComponents().front().payload;
      assert(original.layout.format && original.layout.format->code == unknownCase.pfnc);
      assert(samplesEqual(original.partBytes.front(), frameSource.payload));
      assert(counted.total() == 1 && counted.imageCount == 1);
      assert(counted.images[0].failure == GraphicsImageFailure::UnsupportedFormat);
    }
  }
  {
    // A short buffer is planned at its declared size: delivered bytes are copied, the rest is zero.
    onegen::Frame shortFrame;
    shortFrame.width = 4; shortFrame.height = 4; shortFrame.stride = 4;
    shortFrame.pixel_format = 0x01080001;
    shortFrame.payload.assign(10, 0x7f);
    OneGenFrameAnomalies counted;
    const auto fitted = oneGenGraphicsFrame(reportFixture(shortFrame), 91, localSource, nullptr, nullptr, nullptr, {}, nullptr, &counted);
    assert(fitted && fitted->hasImage());
    const auto pixels = fitted->images().front().payload.pixels;
    assert(pixels.size() == 16 && pixels[9] == 0x7f && pixels[10] == 0 && pixels[15] == 0);
    assert(counted.total() == 1 && counted.images[0].failure == GraphicsImageFailure::TruncatedBytes);
    assert(counted.images[0].requiredBytes == 16);

    // A range part with fewer bytes than its layout keeps zeros and marks the missing samples invalid.
    onegen::Frame shortRange;
    shortRange.width = 2; shortRange.height = 2; shortRange.stride = 4;
    shortRange.pixel_format = 0x011000b8;
    shortRange.payload = {5, 0, 6, 0, 7, 0}; // the last sample is missing
    shortRange.scan3d_geometry.emplace();
    shortRange.scan3d_geometry->distance_unit = "Millimeter";
    shortRange.scan3d_geometry->output_mode = "CalibratedC";
    OneGenFrameAnomalies rangeCounted;
    const auto rangeFrame = oneGenGraphicsFrame(reportFixture(shortRange), 92, localSource, nullptr, nullptr, nullptr, {}, nullptr, &rangeCounted);
    assert(rangeFrame && rangeFrame->hasRangeFrame());
    const auto& shortRangePayload = rangeFrame->ranges().front().payload;
    assert(shortRangePayload.zValues[3] == 0.0F);
    assert(samplesEqual(shortRangePayload.validMask, std::vector<std::uint8_t>({1, 1, 1, 0})));
    assert(rangeCounted.partCount == 1 && rangeCounted.parts[0].reason == OneGenPlanarRejection::Reason::TruncatedPlane);
  }
  {
    // An incomplete buffer is published at its declared height: the delivered bytes (including a partial
    // last row) are copied, the missing tail is zero, and the truncation is counted.
    onegen::Frame incomplete;
    incomplete.width = 4; incomplete.height = 4; incomplete.stride = 4;
    incomplete.pixel_format = 0x01080001;
    incomplete.buffer_info.incomplete = true;
    incomplete.buffer_info.delivered_image_height = 3;
    incomplete.payload.assign(14, 0x33);
    OneGenFrameAnomalies counted;
    const auto fitted = oneGenGraphicsFrame(reportFixture(incomplete), 89, localSource, nullptr, nullptr, nullptr, {}, nullptr, &counted);
    assert(fitted && fitted->hasImage());
    const auto& image = fitted->images().front().payload;
    assert(image.height == 4 && image.pixels.size() == 16);
    assert(image.pixels[13] == 0x33 && image.pixels[14] == 0 && image.pixels[15] == 0);
    assert(counted.total() == 1 && counted.images[0].failure == GraphicsImageFailure::TruncatedBytes);
    assert(counted.images[0].requiredBytes == 16);
  }
  {
    // A stride below the row size or beyond the integer range is rewritten row by row into a valid stride.
    onegen::Frame narrow;
    narrow.width = 4; narrow.height = 3; narrow.stride = 2;
    narrow.pixel_format = 0x01080001;
    narrow.payload = {1, 2, 3, 4, 5, 6};
    OneGenFrameAnomalies counted;
    const auto fitted = oneGenGraphicsFrame(reportFixture(narrow), 93, localSource, nullptr, nullptr, nullptr, {}, nullptr, &counted);
    assert(fitted && fitted->hasImage());
    const auto& image = fitted->images().front().payload;
    assert(image.stride == 4 && image.height == 3 && image.pixels.size() == 12);
    assert(samplesEqual(image.pixels, std::vector<std::uint8_t>({1, 2, 0, 0, 3, 4, 0, 0, 5, 6, 0, 0})));
    assert(counted.images[0].failure == GraphicsImageFailure::StrideBelowMinimum);

    onegen::Frame huge = narrow;
    huge.stride = static_cast<std::size_t>(std::numeric_limits<int>::max()) + 100U;
    OneGenFrameAnomalies hugeCounted;
    const auto hugeFrame = oneGenGraphicsFrame(reportFixture(huge), 94, localSource, nullptr, nullptr, nullptr, {}, nullptr, &hugeCounted);
    assert(hugeFrame && hugeFrame->hasImage() && hugeFrame->images().front().payload.stride == 4);
    assert(hugeCounted.images[0].failure == GraphicsImageFailure::InvalidStride);

    // Unknown dimensions retain source bytes without an invented raster.
    onegen::Frame empty = narrow;
    empty.width = 0;
    OneGenFrameAnomalies dimensionCounted;
    const auto dimensionFrame = oneGenGraphicsFrame(reportFixture(empty), 95, localSource, nullptr, nullptr, nullptr, {}, nullptr, &dimensionCounted);
    assert(dimensionFrame && !dimensionFrame->hasImage() && dimensionFrame->sourceComponents().size() == 1U);
    assert(samplesEqual(dimensionFrame->sourceComponents().front().payload.partBytes.front(), empty.payload));
    assert(dimensionCounted.images[0].failure == GraphicsImageFailure::InvalidDimensions);
  }
  {
    // One bad part never removes another: every other part still publishes, and an absent part is only described.
    onegen::Frame parts;
    onegen::Frame::Part good;
    good.width = 2; good.height = 2; good.stride = 2; good.data_type = 1; good.data_format = 0x01080001;
    good.payload = {1, 2, 3, 4};
    auto truncated = good; truncated.payload = {9, 9, 9};
    auto unknown = good; unknown.data_format = 0x01100999; unknown.stride = 4; unknown.payload.assign(8, 7);
    auto absent = good; absent.payload.clear();
    parts.parts = {good, truncated, unknown, absent};
    OneGenFrameAnomalies counted;
    std::string description;
    const auto fitted = oneGenGraphicsFrame(reportFixture(parts), 96, localSource, &description, nullptr, nullptr, {}, nullptr, &counted);
    assert(fitted && fitted->images().size() == 2 && fitted->sourceComponents().size() == 3U);
    assert(samplesEqual(fitted->sourceComponents()[2].payload.partBytes.front(), unknown.payload));
    assert(description.find("part=3 ") != std::string::npos && description.find("part=1 ") == std::string::npos);
    assert(counted.partCount == 2 && counted.total() == 2);
    assert(counted.parts[0].reason == OneGenPlanarRejection::Reason::TruncatedPlane && counted.parts[0].affectedPart == 1);
    assert(counted.parts[1].reason == OneGenPlanarRejection::Reason::UnsupportedPartFormat && counted.parts[1].affectedPart == 2);
    assert(fitted->images()[1].payload.pixels[3] == 0 && fitted->images()[1].payload.pixels[2] == 9);

    // Nothing is published only when no part has any bytes.
    auto none = parts;
    for (auto& part : none.parts) part.payload.clear();
    std::string noneDescription;
    assert(!oneGenGraphicsFrame(reportFixture(none), 97, localSource, &noneDescription));
    assert(noneDescription.find("no part with data") != std::string::npos);

    // Entries beyond the fixed capacity are still counted per reason.
    onegen::Frame many;
    for (int i = 0; i < 12; ++i) many.parts.push_back(unknown);
    OneGenFrameAnomalies overflow;
    const auto manyFrame = oneGenGraphicsFrame(reportFixture(many), 98, localSource, nullptr, nullptr, nullptr, {}, nullptr, &overflow);
    assert(manyFrame && manyFrame->images().empty() && manyFrame->sourceComponents().size() == 12);
    for (const auto& resource : manyFrame->sourceComponents())
      assert(samplesEqual(resource.payload.partBytes.front(), unknown.payload));
    assert(overflow.partCount == OneGenFrameAnomalies::capacity && overflow.total() == 12);
    assert(overflow.partOverflow[static_cast<std::size_t>(OneGenPlanarRejection::Reason::UnsupportedPartFormat)] == 4);
  }
  {
    // An auxiliary part never removes its range; a range without calibration is published as raw bytes.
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
    OneGenFrameAnomalies counted;
    const auto scene = oneGenGraphicsFrame(reportFixture(ranged), 99, localSource, nullptr, nullptr, nullptr, {}, nullptr, &counted);
    assert(scene && scene->hasRangeFrame());
    assert(samplesEqual(scene->ranges().front().payload.intensity, std::vector<float>({3.0F, 0.0F})));
    // The intensity part is also an image of its own; both uses of the short part are counted.
    assert(counted.partCount == 2 && counted.total() == 2);
    assert(counted.parts[0].reason == OneGenPlanarRejection::Reason::TruncatedPlane);
    assert(counted.parts[1].reason == OneGenPlanarRejection::Reason::AuxiliaryLayoutRejected);

    onegen::Frame abc;
    onegen::Frame::Part abcPart;
    abcPart.width = 1; abcPart.height = 1; abcPart.stride = 12; abcPart.data_type = 5; abcPart.data_format = 0x026000c0;
    abcPart.payload.assign(12, 1);
    abc.parts = {abcPart};
    OneGenFrameAnomalies abcCounted;
    const auto rawAbc = oneGenGraphicsFrame(reportFixture(abc), 100, localSource, nullptr, nullptr, nullptr, {}, nullptr, &abcCounted);
    assert(rawAbc && !rawAbc->hasImage() && !rawAbc->hasRangeFrame() && rawAbc->sourceComponents().size() == 1U);
    assert(samplesEqual(rawAbc->sourceComponents().front().payload.partBytes.front(), abcPart.payload));
    assert(abcCounted.partCount >= 1 && abcCounted.parts[0].reason == OneGenPlanarRejection::Reason::MissingCalibration);
  }
  {
    // The time in nanoseconds comes first, then the ticks with their rate, then the ticks alone.
    onegen::Frame timed = source;
    const auto captureOf = [&]() {
      const auto result = oneGenGraphicsFrame(reportFixture(timed), 101, localSource);
      assert(result);
      return result->images().front().descriptor.capture;
    };
    assert(captureOf().time.clock == GraphicsClock::None);
    assert(captureOf().camera.model.empty());
    const auto initialCapture = captureOf();
    assert(!initialCapture.attributes.find(GraphicsAttributeName::ExposureTime) && !initialCapture.attributes.find("incomplete"));
    const auto* order = initialCapture.attributes.find("GenTL.BUFFER_INFO_PIXEL_ENDIANNESS");
    assert(order && order->integer == 1);
    timed.timestamp = 500;
    timed.timestamp_present = true;
    assert(captureOf().time.ticks == 500 && captureOf().time.ticksPerSecond == 0);
    assert(captureOf().time.clock == GraphicsClock::Device && !captureOf().time.nanoseconds());
    timed.timestamp_frequency = 1000;
    assert(captureOf().time.ticksPerSecond == 1000 && captureOf().time.nanoseconds() == 500000000U);
    timed.timestamp_ns = 1234;
    timed.timestamp_ns_present = true;
    assert(captureOf().time.ticks == 1234 && captureOf().time.ticksPerSecond == 1000000000U);

    timed.exposure_time_us = 2500.5;
    const auto exposed = captureOf();
    const auto* exposure = exposed.attributes.find(GraphicsAttributeName::ExposureTime);
    assert(exposure && exposure->real == 2500.5 && exposure->unit == "us");
    assert(!exposed.attributes.find("incomplete"));
  }
  {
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

    onegen::Frame image = source;
    incomplete(image);
    GraphicsFrameBuilder imageBuilder(localSource);
    const auto imageResult = oneGenFillFrame(imageBuilder, reportFixture(image), camera);
    assert(imageResult.frame && marked(imageResult.frame.value().images().front().descriptor.capture));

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
    GraphicsFrameBuilder multipartBuilder(localSource);
    const auto multipartResult = oneGenFillFrame(multipartBuilder, reportFixture(multipart), camera);
    assert(multipartResult.frame);
    const auto parts = multipartResult.frame.value();
    assert(!parts.ranges().empty() && !parts.images().empty());
    for (const auto& range : parts.ranges()) assert(marked(range.descriptor.capture));
    for (const auto& partImage : parts.images()) assert(marked(partImage.descriptor.capture));

    onegen::Frame directMeta;
    directMeta.width = 4;
    directMeta.height = 2;
    directMeta.stride = 4;
    directMeta.pixel_format = 0x01080001;
    incomplete(directMeta);
    GraphicsFrameBuilder directBuilder(localSource);
    std::uint8_t* const reserved = directBuilder.reserve(8U);
    assert(reserved);
    std::memset(reserved, 1, 8U);
    const auto direct = oneGenFillDirectFrame(directBuilder, reportFixture(directMeta), reserved, 8U, 8U, camera);
    assert(direct.frame && marked(direct.frame.value().images().front().descriptor.capture));

    // A count that the producer did not give is left out.
    onegen::Frame unknown = source;
    unknown.buffer_info.incomplete = true;
    const auto flagged = oneGenGraphicsFrame(reportFixture(unknown), 102, localSource);
    assert(flagged);
    const auto& attributes = flagged->images().front().descriptor.capture.attributes;
    assert(attributes.find("incomplete") && !attributes.find("receivedBytes") && !attributes.find("expectedBytes"));
  }
  {
    // Fixed-slot original receipt, including Mono12 LSB and a separate repaired presentation.
    FixedTestSource mono12Fixed(16U);
    GraphicsFrameBuilder mono12Builder(mono12Fixed);
    std::uint8_t* const mono12Buf = mono12Fixed.data();
    assert(mono12Buf);
    std::memset(mono12Buf, 0xAB, 16U);
    const std::uint16_t pixels[4] = {0x0123U, 0x0456U, 0x0789U, 0x0ABCU};
    std::memcpy(mono12Buf, pixels, 6U); // Short payload: 6 of 8 bytes written, last 2 bytes still 0xAB.
    onegen::Frame mono12Meta;
    mono12Meta.width = 2;
    mono12Meta.height = 2;
    mono12Meta.stride = 4;
    mono12Meta.pixel_format = 0x01100005; // Mono12 in 16-bit container
    const auto mono12Conv = oneGenFillFixedFrame(mono12Builder, reportFixture(mono12Meta), mono12Buf, 16U, {mono12Buf, 6U});
    assert(mono12Conv.frame);
    const GraphicsImage& mono12Img = mono12Conv.frame.value().firstImage()->payload;
    assert(mono12Img.pixelFormat == GraphicsImagePixelFormat::Mono16);
    assert(mono12Img.packing == GraphicsImagePacking::Packed); // 16-bit samples have no gaps.
    assert(mono12Img.declaredMonoSourceBits == 12);
    const auto& mono12Raw = mono12Conv.frame.value().sourceComponents().front().payload.partBytes.front();
    assert(mono12Raw.data() == mono12Buf && mono12Raw.size() == 6U);
    assert(mono12Img.pixels.data() != mono12Buf);
    assert(std::memcmp(mono12Buf, pixels, 6U) == 0); // Delivered source bytes never repaired in place.
    assert(mono12Img.pixels[0] == 0x23U && mono12Img.pixels[5] == 0x07U);
    assert(mono12Img.pixels[6] == 0x00U && mono12Img.pixels[7] == 0x00U); // Short-payload tail cleared!

    // An incomplete fixed frame retains the received bytes, derives a cleared tail, and keeps its marker.
    FixedTestSource incompleteFixed(16U);
    GraphicsFrameBuilder incompleteBuilder(incompleteFixed);
    std::uint8_t* const incBuf = incompleteFixed.data();
    assert(incBuf);
    std::memcpy(incBuf, pixels, 6U);
    std::memset(incBuf + 6U, 0xAB, 10U);
    onegen::Frame incMeta = mono12Meta;
    incMeta.buffer_info.incomplete = true;
    const auto incConv = oneGenFillFixedFrame(incompleteBuilder, reportFixture(incMeta), incBuf, 16U, {incBuf, 6U});
    assert(incConv.frame && incConv.rejection.empty());
    const GraphicsImage& incImg = incConv.frame.value().firstImage()->payload;
    assert(incConv.frame.value().sourceComponents().front().payload.partBytes.front().data() == incBuf);
    assert(incImg.pixels.data() != incBuf);
    assert(incImg.pixels.size() == 8U && incImg.pixels[6] == 0U && incImg.pixels[7] == 0U);
    assert(std::memcmp(incBuf, pixels, 6U) == 0);
    const auto* const incMark = incConv.frame.value().firstImage()->descriptor.capture.attributes.find("incomplete");
    assert(incMark && incMark->integer == 1);

    // Big-endian multi-byte fixed frame converts cleanly via one-copy fallback
    // without touching the fixed buffer bytes.


    FixedTestSource beFixed(32U);
    beFixed.data()[0] = 0x12U; beFixed.data()[1] = 0x34U;
    beFixed.data()[2] = 0x56U; beFixed.data()[3] = 0x78U;
    beFixed.data()[4] = 0x9AU; beFixed.data()[5] = 0xBCU;
    beFixed.data()[6] = 0xDEU; beFixed.data()[7] = 0xF0U;
    GraphicsFrameBuilder beBuilder(beFixed);
    onegen::Frame beMeta = mono12Meta;
    beMeta.pixel_endianness = 2;
    const auto beConv = oneGenFillFixedFrame(beBuilder, reportFixture(beMeta), beFixed.data(), beFixed.size(), {beFixed.data(), 8U});
    assert(beConv.frame);
    const GraphicsImage& beImg = beConv.frame.value().firstImage()->payload;
    assert(beImg.pixels.data() != beFixed.data()); // Converted into ordinary frame memory.
    assert(beImg.pixels[0] == 0x34U && beImg.pixels[1] == 0x12U);
    assert(beFixed.data()[0] == 0x12U && beFixed.data()[1] == 0x34U); // Fixed buffer untouched!

    // A multipart fixed buffer keeps an aligned unconverted 2D image part IN PLACE!
    FixedTestSource mpFixed(256U);
    for (std::size_t i = 0U; i < 16U; ++i) mpFixed.data()[i] = static_cast<std::uint8_t>(0x50U + i);
    onegen::Frame mpMeta;
    onegen::Frame::Part imgPart;
    imgPart.data_type = 1U; // PART_DATATYPE_2D_IMAGE
    imgPart.data_format = 0x01080001U; // Mono8
    imgPart.width = 4U;
    imgPart.height = 4U;
    imgPart.stride = 4U;
    reportFixturePart(imgPart);
    std::vector<OneGenFixedPartView> mpViews{{&imgPart, mpFixed.data(), 16U}};
    GraphicsFrameBuilder mpBuilder(mpFixed);
    const auto mpConv = oneGenFillFixedFrame(mpBuilder, reportFixture(mpMeta), mpFixed.data(), mpFixed.size(), {}, mpViews);
    assert(mpConv.frame && mpConv.frame.value().firstImage() != nullptr);
    assert(mpConv.frame.value().firstImage()->payload.pixels.data() == mpFixed.data());
    assert(mpConv.frame.value().firstImage()->payload.pixels[0] == 0x50U);

    // A buffer with many kinds of parts gives the same frame in place as from a copy, in either byte order.
    struct PartShape { std::uint64_t type, format; std::uint32_t width, height; std::size_t stride, bytes; std::uint64_t region; };
    // What is converted shares the memory of the frame, so images stay in place only with @p spare bytes for it.
    const auto compare = [&](const std::vector<PartShape>& shapes, const std::uint32_t endianness,
                             const std::size_t spare, const std::vector<std::size_t>& inPlace) {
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
      std::vector<OneGenFixedPartView> views;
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

      GraphicsFrameBuilder copyBuilder(localSource);
      const auto copied = oneGenFillFrame(copyBuilder, reportFixture(copy));
      assert(copied.frame);
      GraphicsFrameBuilder fixedBuilder(buffer);
      g_largestAllocation = 0;
      const auto fixed = oneGenFillFixedFrame(fixedBuilder, reportFixture(meta), buffer.data(), buffer.size(), {}, views);
      const auto largest = g_largestAllocation;
      assert(fixed.frame && fixed.rejection == copied.rejection);
      assert(fixed.anomalies.total() == copied.anomalies.total());
      assertSameFrame(copied.frame.value(), fixed.frame.value());
      for (std::size_t i = 0; i < views.size(); ++i) {
        const auto& raw = fixed.frame.value().sourceComponents()[i].payload.partBytes.front();
        assert(raw.size() == views[i].size);
        assert(samplesEqual(raw, copy.parts[i].payload));
        assert((raw.data() == views[i].data) == (buffer.fallbackCalls == 0U));
      }
      std::vector<std::size_t> kept;
      for (std::size_t i = 0; i < fixed.frame.value().images().size(); ++i) {
        const auto* const pixels = fixed.frame.value().images()[i].payload.pixels.data();
        for (const auto& view : views)
          if (view.data == pixels) kept.push_back(i);
      }
      assert(kept == inPlace);
      return largest;
    };
    constexpr std::uint64_t image = 1, range = 5, confidence = 9; // PART_DATATYPE_*
    constexpr std::size_t big = 1024U * 1024U;
    const std::vector<PartShape> mixed{
        {image, 0x01080001, 1024, 1024, 1024, big, 1},   // Mono8, stays in place
        {image, 0x01080001, 4, 4, 4, 10, 2},             // ends early, directly in front of the next part
        {image, 0x01080001, 4, 4, 0, 18, 3},             // complete, with bytes behind it
        {range, 0x011000b8, 8, 4, 16, 64, 4},            // Coord3D_C16
        {confidence, 0x010800c6, 8, 4, 8, 32, 4},        // its Confidence8
        {range, 0x011000b6, 8, 4, 16, 64, 5},            // Coord3D_A16, B16 and C16 of one region
        {range, 0x011000b7, 8, 4, 16, 64, 5},
        {range, 0x011000b8, 8, 4, 16, 60, 5},            // ends early
        {image, 0x01100005, 8, 4, 20, 80, 6},            // Mono12 with row padding
        {image, 0x010c0047, 8, 4, 12, 48, 7}};           // Mono12p, shown as it is
    // Neither the big image nor any other image passes through memory of its own on the way.
    assert(compare(mixed, 1, 8192, {0, 3, 4}) < big);
    assert(compare(mixed, 2, 8192, {0}) < big); // Mono8 still aliases; converted word planes occupy spare storage.
    assert(compare(mixed, 1, 0, {}) < big);
    // Every layout of 10, 12 and 14-bit samples keeps all its bytes, in the buffer of the device and copied.
    using Format = GraphicsImagePixelFormat;
    using Packing = GraphicsImagePacking;
    struct Layout
    {
      std::uint64_t pfnc;
      Format format;
      Packing packing;
      std::size_t rowBytes; // Of 4 pixels.
    };
    for (const auto& layout : std::vector<Layout>{
             {0x0110000d, Format::BayerRG10, Packing::LowBits, 8}, {0x01100011, Format::BayerRG12, Packing::LowBits, 8},
             {0x0110010a, Format::BayerRG14, Packing::LowBits, 8}, {0x010e0106, Format::BayerRG14, Packing::Packed, 7}, {0x010a0058, Format::BayerRG10, Packing::Packed, 5},
             {0x010c0059, Format::BayerRG12, Packing::Packed, 6}, {0x010c0027, Format::BayerRG10, Packing::PackedPairs, 6},
             {0x010c002b, Format::BayerRG12, Packing::PackedPairs, 6}, {0x010a0046, Format::Mono10, Packing::Packed, 5},
             {0x010e0104, Format::Mono14, Packing::Packed, 7}, {0x010c0004, Format::Mono10, Packing::PackedPairs, 6},
             {0x010c0006, Format::Mono12, Packing::PackedPairs, 6}, {0x02300018, Format::RGB10, Packing::LowBits, 24},
             {0x0230001b, Format::BGR12, Packing::LowBits, 24}, {0x022000a7, Format::BiColorRGBG10, Packing::LowBits, 16},
             {0x021800ac, Format::BiColorRGBG12, Packing::Packed, 12}, {0x021000a5, Format::BiColorRGBG8, Packing::Packed, 8}}) {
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
        GraphicsFrameBuilder fixedBuilder(buffer);
        const auto fixed = oneGenFillFixedFrame(fixedBuilder, reportFixture(meta), buffer.data(), buffer.size(),
                                                {buffer.data(), buffer.size()});
        const auto copied = oneGenGraphicsFrame(reportFixture(meta), 1, localSource);
        assert(fixed.frame && !fixed.anomalies.total() && copied);
        assert(fixed.frame.value().images().front().payload.pixels.data() == buffer.data());
        for (const auto* const frame : {&fixed.frame.value(), &*copied}) {
          const auto& shown = frame->images().front().payload;
          assert(shown.pixelFormat == layout.format && shown.packing == layout.packing && shown.width == 4);
          for (std::size_t y = 0; y < meta.height; ++y)
            assert(std::memcmp(shown.pixels.data() + y * static_cast<std::size_t>(shown.stride),
                               meta.payload.data() + y * meta.stride, layout.rowBytes) == 0);
        }
      }
    }
    // Samples in 16-bit words follow the byte order of the producer.
    {
      onegen::Frame meta;
      meta.payload_type = 1;
      meta.width = 2;
      meta.height = 1;
      meta.pixel_format = 0x01100011; // BayerRG12
      meta.stride = 4;
      meta.pixel_endianness = 2;
      meta.payload = {0x0A, 0xBC, 0x01, 0x23};
      const auto swapped = oneGenGraphicsFrame(reportFixture(meta), 1, localSource);
      const std::array<std::uint8_t, 4> expected{0xBC, 0x0A, 0x23, 0x01};
      assert(swapped && std::equal(expected.begin(), expected.end(), swapped->images().front().payload.pixels.begin()));
    }
    // Without line padding, a row starts inside a byte when the bits of the row before do not fill its last byte.
    struct Rows
    {
      std::uint64_t pfnc;
      unsigned bits;    // Of one sample.
      unsigned samples; // In one pixel.
      std::size_t count = 5U; // Enough rows that the missing bits make the buffer shorter.
      std::size_t width = 3U;
      bool pairs = false; // GigE Vision "Packed": the outer bytes of a pair hold the high bits of its samples.
    };
    // Two or three rows of three Mono10p samples take the same size either way. Neither is shown as the other:
    // the frame keeps the bytes and says that the row layout is not known.
    for (const auto& rows : {Rows{0x010c0047, 12U, 1U}, Rows{0x010a0046, 10U, 1U}, Rows{0x010e0104, 14U, 1U},
                             Rows{0x021400a8, 10U, 2U}, Rows{0x021800ac, 12U, 2U}, Rows{0x010a0046, 10U, 1U, 1U},
                             Rows{0x010a0046, 10U, 1U, 2U}, Rows{0x010a0046, 10U, 1U, 3U},
                             Rows{0x010c0006, 12U, 1U, 5U, 7U, true}, Rows{0x010c002b, 12U, 1U, 2U, 7U, true},
                             Rows{0x010c0004, 12U, 1U, 3U, 1U, true}, Rows{0x010c0006, 12U, 1U, 5U, 8U, true}}) {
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
        GraphicsFrameBuilder fixedBuilder(buffer);
        const auto fixed = oneGenFillFixedFrame(fixedBuilder, reportFixture(meta), buffer.data(), buffer.size(),
                                                {buffer.data(), payload->size()});
        const auto copied = oneGenGraphicsFrame(reportFixture(meta), 1, localSource);
        assert(fixed.frame && copied);
        const bool sameRows = rows.count == 1U || rowBits % 8U == 0U;
        const bool sameSize = !sameRows && padded.size() == continuous.size();
        assert(oneGenRowsStartAtBytes(meta, payload->size()) == (sameRows || (payload == &padded && !sameSize)));
        if (sameSize) {
          assert(fixed.anomalies.total() == 1 && fixed.anomalies.images[0].failure == GraphicsImageFailure::InvalidStride);
          for (const auto* const frame : {&fixed.frame.value(), &*copied}) {
            assert(frame->images().empty() && frame->sourceComponents().size() == 1U);
            const auto& original = frame->sourceComponents().front().payload;
            assert(!original.layout.parts.front().raster);
            assert(samplesEqual(original.partBytes.front(), *payload));
          }
          continue;
        }
        assert(!fixed.anomalies.total());
        for (const auto* const frame : {&fixed.frame.value(), &*copied}) {
          const auto& shown = frame->images().front().payload;
          assert(shown.width == static_cast<int>(rows.width));
          assert(shown.packing == (rows.pairs ? Packing::PackedPairs : Packing::Packed));
          assert(shown.stride == static_cast<int>(rowBytes) && shown.pixels.size() == padded.size());
          assert(std::equal(padded.begin(), padded.end(), shown.pixels.begin()));
        }
      }
    }
    // Float32 confidence remains a semantic preview with or without a separate image.
    compare({{confidence, 0x012000c8, 4, 4, 16, 64, 1}}, 1, 0, {});
    compare({{confidence, 0x012000c8, 4, 4, 16, 64, 1}, {image, 0x01080001, 4, 4, 4, 16, 2}}, 1, 0, {});
    compare({{image, 0x01080001, 4, 4, 4, 16, 2}, {confidence, 0x012000c8, 4, 4, 16, 64, 1}}, 1, 128, {0});
  }
}
