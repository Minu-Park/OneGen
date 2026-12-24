// The parameters of a data stream that did not open when it was selected, against the synthetic GenTL producer.
// Usage: test_stream_selection <SyntheticGenTL.cti>
#include "ProducerCoordinator.h"

#include <cassert>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <stdexcept>

using namespace std::chrono_literals;
using onegen::producer::Coordinator;
using onegen::producer::Lease;

namespace {

void setEnvironment(const char* name, const char* value) {
#ifdef _WIN32
  _putenv_s(name, value);
#else
  setenv(name, value, 1);
#endif
}

std::size_t streamParameters(const Lease& lease) {
  return lease.parameter_scopes({1}).modules.front().nodes.size();
}

}  // namespace

int main(int argc, char** argv) {
  assert(argc == 2);
  setEnvironment("ONEGEN_SYNTHETIC_STREAMS", "2");
  setEnvironment("ONEGEN_SYNTHETIC_REFUSE_STREAM_ONCE", "stream1");

  Coordinator coordinator({}, 2s);
  assert(coordinator.set_producer_files({std::filesystem::canonical(argv[1])}));
  const auto found = coordinator.discover();
  assert(found.devices.size() == 1);
  auto lease = coordinator.open(found.devices.front());
  const auto parameters = streamParameters(*lease);
  assert(parameters > 0);

  // The selection stays, but nothing of the stream before may be left.
  bool refused = false;
  try { lease->select_data_stream(1); } catch (const std::exception&) { refused = true; }
  assert(refused);
  assert(lease->parameter_scopes({1}).stream.index == 1);
  assert(streamParameters(*lease) == 0);

  // A capture opens the selected stream, whose parameters are then there.
  std::size_t frames = 0;
  lease->grab_one([&](const onegen::Frame&) { ++frames; });
  assert(frames == 1);
  assert(lease->parameter_scopes({1}).stream.index == 1);
  assert(streamParameters(*lease) == parameters);

  std::cout << "Data stream selection passed.\n";
  return 0;
}
