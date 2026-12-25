#pragma once

#include "OneGenTypes.h"
#include "OneGenNode.h"

#include <cstddef>
#include <functional>
#include <memory>
#include <string_view>
#include <vector>

namespace onegen {

class OneGen;
class Camera;

namespace detail {
class DirectFrameSink;
class FixedBufferSink;
void set_direct_frame_sink(Camera& camera, std::shared_ptr<DirectFrameSink> sink);
void set_fixed_buffer_sink(Camera& camera, std::shared_ptr<FixedBufferSink> sink);
}  // namespace detail

class Camera {
public:
  enum class Module { Interface, Device, DataStream, RemoteDevice, System };
  Camera(const Camera&) = delete;
  Camera& operator=(const Camera&) = delete;
  ~Camera();

  void open(std::string_view query);
  /** Opens an enumerated device using its complete GenTL hierarchy identity. */
  void open(const DeviceInfo& device);
  void close();
  bool is_open() const;

  const DeviceInfo& info() const;
  std::vector<DataStreamInfo> data_streams() const;
  void select_data_stream(std::uint32_t index);
  /** @brief Copies the currently selected stream index without changing acquisition. */
  std::uint32_t selected_data_stream() const;

  /** Reopens the selected GenTL stream and allocates buffers for the current feature state. */
  void prepare();
  /**
   * Acquires n frames. Control operations such as trigger remain available while waiting. The
   * frames are returned also when the acquisition did not end cleanly; stop() then throws why.
   */
  std::vector<Frame> single(std::size_t n);
  /**
   * Starts acquiring into the frame callbacks and returns: until stop(), or @p frames frames when it is
   * not 0. An acquisition of a given number of frames also ends, with the reason in the live-ended
   * callback, when one of them fails or does not come. stop() follows in every case.
   */
  void live(std::uint64_t frames = 0);
  void trigger();
  /**
   * Ends Single or Live. Throws when the camera or the producer did not end the last acquisition
   * cleanly, once and after the whole cleanup; the next acquisition then opens a new stream.
   * Stopping again does not throw, nor does stopping a camera whose loss the producer confirms.
   */
  void stop();
  bool is_live() const;
  /** Reports active Single or Live acquisition before stream reconfiguration. */
  bool is_acquiring() const;
  /** Bytes one stream buffer must hold: the producer-defined size, else PayloadSize. */
  std::size_t payload_size();

  using FrameFn = std::function<void(const Frame&)>;
  using ErrorFn = std::function<void(std::string_view)>;
  /** Replaces the live-frame callback. The callback may call stop(), but must not destroy this camera. */
  void set_frame_callback(FrameFn cb);
  /** Replaces the live-error callback. The callback may call stop(), but must not destroy this camera. */
  void set_error_callback(ErrorFn cb);
  using LiveEndedFn = std::function<void(std::string_view)>;
  /** Replaces the callback for Live ending by itself (never after a requested stop). */
  void set_live_ended_callback(LiveEndedFn cb);

  NodeMap& features();
  NodeMap& features(Module module);
  /** Polls GenApi intervals and drains supported events on the owning worker thread. */
  void poll_features(std::int64_t elapsed_ms);
  /**
   * Asks the camera whether it still answers. Call it about once a second while the camera is open,
   * also during an acquisition. True, until the camera is closed, once it has not answered for three
   * seconds or the producer reports no access to it. A camera that waits for a trigger answers.
   */
  bool lost();

private:
  void open_impl(std::string_view query, std::string_view producer, std::string_view interface_id);
  friend class OneGen;
  friend void detail::set_direct_frame_sink(Camera&, std::shared_ptr<detail::DirectFrameSink>);
  friend void detail::set_fixed_buffer_sink(Camera&, std::shared_ptr<detail::FixedBufferSink>);
  explicit Camera(OneGen* owner);
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace onegen
