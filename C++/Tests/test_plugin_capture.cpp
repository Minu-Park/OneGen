// A chunk payload of the synthetic GenTL producer through acquisition and the real
// Playground adapter: a missing image-present answer recovered from the delivered bytes
// is accepted as an image, a reported absence (and a descriptor range that ends the
// image early) is refused.
// Usage: test_plugin_capture <SyntheticGenTL.cti>
//   <ChunkImageDescriptor | ChunkImageDeclared | ChunkImageRangeShort | ChunkNoImage>
#include "OneGenGraphicsFrameAdapter.h"
#include "ProducerCoordinator.h"

#include <algorithm>
#include <cassert>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

using namespace std::chrono_literals;
using onegen::producer::Coordinator;

int main(int argc, char** argv) {
  assert(argc == 3);
  const std::string_view scenario = argv[2];
#ifdef _WIN32
  _putenv_s("ONEGEN_SYNTHETIC_SCENARIO", argv[2]);
#else
  setenv("ONEGEN_SYNTHETIC_SCENARIO", argv[2], 1);
#endif

  Coordinator coordinator({}, 2s);
  assert(coordinator.set_producer_files({std::filesystem::canonical(argv[1])}));
  const auto found = coordinator.discover();
  assert(found.devices.size() == 1);
  auto lease = coordinator.open(found.devices.front());
  assert(lease);

  onegen::Frame captured;
  int frames = 0;
  lease->grab_one([&](const onegen::Frame& frame) {
    captured = frame;
    ++frames;
  });
  assert(frames == 1);
  lease->close();

  GraphicsLocalFrameContextSource context_source;
  GraphicsFrameBuilder builder(context_source);
  OneGenConversion conversion = oneGenFillFrame(builder, captured);

  if (scenario == "ChunkImageDescriptor" || scenario == "ChunkImageDeclared") {
    // The recovered frame is the complete 64x4 Mono8 image, without its chunk trailer.
    assert(captured.payload_type == 4 && captured.buffer_info.image_present);
    assert(captured.payload.size() == 256U);
    assert(captured.reported_layout.format == 0x01080001U); // PFNC Mono8
    assert(captured.reported_layout.format_namespace == 4U); // GenTL PFNC_32BIT
    assert(conversion.frame);
    assert(conversion.rejection.empty());
    GraphicsFrame frame = std::move(conversion.frame).value();
    assert(frame.hasImage() && frame.images().size() == 1U);
    assert(frame.sourceComponents().size() == 1U);
    const auto& original = frame.sourceComponents().front().payload;
    assert(original.layout.format && original.layout.format->authority == GraphicsFormatAuthority::GenTL);
    assert(original.layout.format->code == 0x01080001U && original.layout.format->namespaceCode == 4U);
    assert(original.partBytes.size() == 1U && original.partBytes.front().size() == captured.payload.size());
    assert(std::equal(captured.payload.begin(), captured.payload.end(), original.partBytes.front().begin()));
    const auto& image = frame.images().front().payload;
    assert(image.channels.front().componentId == frame.sourceComponents().front().descriptor.id);
    const auto pixels = frame.read(image.channels.front());
    assert(pixels.problem() == nullptr && pixels.width() == 64 && pixels.height() == 4 && pixels.isComplete());
    // The synthetic producer fills the first buffer with (37 + 13 * index) & 0xff.
    for (int row = 0; row < 4; ++row)
      for (int column = 0; column < 64; ++column)
        assert(pixels.value(column, row) == double((37 + 13 * (row * 64 + column)) & 0xff));

    // A producer that reports the same numeric code under UNKNOWN has not
    // declared PFNC. Replay the same ordinary captured bytes without that
    // namespace and verify the original remains available, not a guessed image.
    captured.format_namespace = 0U;
    captured.reported_layout.format_namespace = 0U;
    GraphicsFrameBuilder unknownBuilder(context_source);
    auto unknown = oneGenFillFrame(unknownBuilder, captured);
    assert(unknown.frame && unknown.rejection.empty());
    const auto rawOnly = std::move(unknown.frame).value();
    assert(!rawOnly.hasImage() && rawOnly.sourceComponents().size() == 1U);
    const auto& raw = rawOnly.sourceComponents().front().payload;
    assert(raw.layout.format && raw.layout.format->code == 0x01080001U
           && raw.layout.format->namespaceCode == 0U);
    assert(raw.partBytes.size() == 1U && raw.partBytes.front().size() == captured.payload.size());
    assert(std::equal(captured.payload.begin(), captured.payload.end(), raw.partBytes.front().begin()));
  } else {
    assert(scenario == "ChunkNoImage" || scenario == "ChunkImageRangeShort");
    assert(captured.payload_type == 4 && !captured.buffer_info.image_present);
    assert(!conversion.frame);
    assert(conversion.rejection == "chunk payload contains no image");
  }

  std::cout << "Plugin capture of scenario " << scenario << " passed.\n";
  return 0;
}
