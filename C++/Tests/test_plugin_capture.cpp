// A chunk payload of the synthetic GenTL producer through acquisition and the real
// Playground adapter: a missing image-present answer recovered from the delivered bytes
// is accepted as an image, a reported absence (and a descriptor range that ends the
// image early) is refused.
// Usage: test_plugin_capture <SyntheticGenTL.cti>
//   <ChunkImageDescriptor | ChunkImageDeclared | ChunkImageRangeShort | ChunkNoImage>
#include "OneGenGraphicsFrameAdapter.h"
#include "ProducerCoordinator.h"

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
    assert(conversion.frame);
    assert(conversion.rejection.empty());
    GraphicsFrame frame = std::move(conversion.frame).value();
    assert(frame.hasImage() && frame.images().size() == 1U);
    const auto& image = frame.images().front().payload;
    assert(image.width == 64 && image.height == 4 && image.stride == 64);
    assert(image.pixels.size() == 256U);
    // The synthetic producer fills the first buffer with (37 + 13 * index) & 0xff.
    for (std::size_t index = 0; index < image.pixels.size(); ++index)
      assert(image.pixels[index] == static_cast<std::uint8_t>((37U + 13U * index) & 0xffU));
  } else {
    assert(scenario == "ChunkNoImage" || scenario == "ChunkImageRangeShort");
    assert(captured.payload_type == 4 && !captured.buffer_info.image_present);
    assert(!conversion.frame);
    assert(conversion.rejection == "chunk payload contains no image");
  }

  std::cout << "Plugin capture of scenario " << scenario << " passed.\n";
  return 0;
}
