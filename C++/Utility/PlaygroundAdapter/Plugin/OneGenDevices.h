#pragma once

/** @file OneGenDevices.h @brief Plugin SDK v1 devices over the OneGen producer coordinator. */

#include <Playground/DevicePlugin.h>

#include "OneGenGraphicsFrameAdapter.h"
#include "OneGenLog.h"
#include "OneGenTypes.h"
#include "ParameterTypes.h"

#include <atomic>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace onegen::producer {
class Coordinator;
class Lease;
class DirectLeaseSink;
struct SharedFrame;
}  // namespace onegen::producer

namespace onegen::sdkplugin {

/** State shared by the plugin object and every device it created. */
struct SharedState {
    std::shared_ptr<producer::Coordinator> coordinator;
    mutable std::mutex mutex;
    /** Open cameras per producer-scoped Interface (producer key + '\0' + interface id). */
    std::map<std::string, int> openCameras;

    void cameraOpened(const std::string& interfaceKey);
    void cameraClosed(const std::string& interfaceKey);
    [[nodiscard]] bool camerasOpen(const std::string& interfaceKey) const;
};

/** One GenTL Interface: it holds the Interface and System/TL parameters and captures nothing. */
class InterfaceDevice final : public playground::Device {
public:
    InterfaceDevice(std::shared_ptr<SharedState> shared, InterfaceInfo info);

private:
    void open() override;
    void close() override;
    void start(playground::CaptureMode mode) override;
    void stop() override;
    void beforeReading() override;

    const InterfaceInfo& interfaceInfo() const { return info_; }
    [[nodiscard]] std::string interfaceKey() const;
    void declareModule(int module, const FeatureNode& root, const std::string& scope);
    void declareNode(int module, const std::string& scope, const FeatureNode& node,
                     const std::vector<std::string>& group);

    std::shared_ptr<SharedState> shared_;
    InterfaceInfo info_;
    std::map<std::string, FeatureNode> interfaceNodes_;
    std::map<std::string, FeatureNode> systemNodes_;
    std::string interfaceError_;
    std::string systemError_;
    bool cacheValid_ = false;
};

/** One GenTL camera: RemoteDevice, DataStream and Device parameters over one lease. */
class CameraDevice final : public playground::Device {
public:
    CameraDevice(std::shared_ptr<SharedState> shared, DeviceInfo device, InterfaceInfo interface);

private:
    void open() override;
    void close() override;
    void start(playground::CaptureMode mode) override;
    void stop() override;
    void beforeReading() override;

    [[nodiscard]] std::string interfaceKey() const;
    [[nodiscard]] std::string streamScope() const;
    void setStreamScope(const std::string& scope);
    void declareCameraParameters();
    void declareModule(int module, const FeatureNode& root, const std::string& scope);
    void declareNode(int module, const std::string& scope, const FeatureNode& node,
                     const std::vector<std::string>& group);
    [[nodiscard]] FeatureNode readNode(int module, const std::string& name);
    void evaluateCaptureAvailability();
    void applyAcquisitionMode(bool single);
    void configureDirectSink();
    void runSingle();
    void onOwnedFrame(const Frame& frame);
    void onDirectFrame(const producer::SharedFrame& frame);
    void handleConversion(const OneGenConversion& conversion, const Frame& source);
    void showError(const std::string& message, bool clear);

    std::shared_ptr<SharedState> shared_;
    DeviceInfo device_;
    InterfaceInfo interface_;
    std::shared_ptr<producer::Lease> lease_;

    std::atomic<bool> capturing_{false};
    std::atomic<bool> singleStop_{false};
    std::atomic<bool> modeSingle_{false};
    std::thread singleThread_;
    std::atomic<std::uint64_t> sequence_{0};
    std::atomic<std::uint64_t> fittedFrames_{0};
    std::atomic<std::uint64_t> rejectedFrames_{0};
    std::atomic<std::uint64_t> incompleteFrames_{0};

    producer::ParameterScopeSnapshot readCache_;
    bool readCacheValid_ = false;
    std::vector<DataStreamInfo> streams_;
    mutable std::mutex scopeMutex_;
    std::string streamScope_;
};

/** Finds GenTL Interfaces and cameras for the producer files the user chose. */
class OneGenPlugin : public playground::DevicePlugin {
public:
    OneGenPlugin();
    ~OneGenPlugin() override;
    OneGenPlugin(const OneGenPlugin&) = delete;
    OneGenPlugin& operator=(const OneGenPlugin&) = delete;

protected:
    std::vector<playground::DeviceInfo> findDevices() override;
    std::unique_ptr<playground::Device> createDevice(const playground::DeviceInfo& info) override;
    void setSearchFiles(const std::vector<std::string>& files) override;

private:
    /** Core diagnostic sink; one plugin object exists per worker process. */
    static void forwardLog(onegen::LogLevel level, std::string_view message) noexcept;
    static OneGenPlugin* logInstance_;
    std::shared_ptr<SharedState> shared_;
    std::mutex mutex_;
    std::map<std::string, InterfaceInfo> interfacesById_;
    std::map<std::string, DeviceInfo> devicesById_;
    std::map<std::string, InterfaceInfo> interfaceByKey_;
};

}  // namespace onegen::sdkplugin
