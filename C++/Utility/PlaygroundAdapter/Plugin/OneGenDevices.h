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
};

/**
 * @brief Common GenApi parameter declaration and module-settings actions.
 *
 * The endpoint differs (camera lease versus Interface coordinator); reads, writes and
 * commands of one node are observed live, never cached across calls.
 */
class GenApiDevice : public playground::Device {
protected:
    GenApiDevice() = default;

    /** Observes one node now; throws DeviceError when it cannot be observed. */
    virtual FeatureNode readNode(int module, const std::string& name) = 0;
    /** Writes one parameter through the checked setter path. */
    virtual void writeNode(int module, const std::string& name, playground::ParameterType type,
                           const playground::ParameterValue& value) = 0;
    /** Executes one command node. */
    virtual void runNode(int module, const std::string& name) = 0;
    virtual bool paramWritable(int module, const FeatureNode& node);
    virtual std::string saveFeatures(int module) = 0;
    virtual void loadFeatures(int module, const std::string& settings) = 0;
    virtual std::string restoreRefused(int module);

    /**
     * The module name is the scope of its parameters, the same in every session. DataStream is the
     * selected stream: only that one has parameters, and SelectedDataStream names it.
     */
    [[nodiscard]] static std::string scopeOf(int module);
    /** Maps the observed feature representation to the SDK editor hint. */
    [[nodiscard]] static playground::ParameterEditor editorOf(const FeatureNode& node);

    void declareTree(int module, const FeatureNode& root);
    void declareNode(int module, const FeatureNode& node, const std::vector<std::string>& group);
    /** Declares the copy/restore module-settings actions for the given module choices. */
    void addSettingsActions(const std::vector<std::string>& modules);
};

/** One GenTL Interface: it holds the Interface and System/TL parameters and captures nothing. */
class InterfaceDevice final : public GenApiDevice {
public:
    InterfaceDevice(std::shared_ptr<SharedState> shared, InterfaceInfo info);

private:
    void open() override;
    void close() override;
    void start(playground::CaptureMode mode) override;
    void stop() override;

    FeatureNode readNode(int module, const std::string& name) override;
    void writeNode(int module, const std::string& name, playground::ParameterType type,
                   const playground::ParameterValue& value) override;
    void runNode(int module, const std::string& name) override;
    bool paramWritable(int module, const FeatureNode& node) override;
    std::string saveFeatures(int module) override;
    void loadFeatures(int module, const std::string& settings) override;
    std::string restoreRefused(int module) override;

    /** Cameras of this Interface opened by the SDK tree; changed only by real open/close. */
    void cameraOpened();
    void cameraClosed();
    [[nodiscard]] bool camerasOpen() const { return openCameras_.load() > 0; }

    friend class CameraDevice;

    std::shared_ptr<SharedState> shared_;
    InterfaceInfo info_;
    std::atomic<int> openCameras_{0};
    bool opened_ = false;
};

/**
 * Why a camera cannot capture with the given AcquisitionMode, or nothing when it can. A camera that is in this mode
 * already does not have to let it be written.
 */
[[nodiscard]] std::string acquisitionModeProblem(const FeatureNode& mode, const std::string& wanted);

/** One GenTL camera: RemoteDevice, DataStream and Device parameters over one lease. */
class CameraDevice final : public GenApiDevice {
public:
    CameraDevice(std::shared_ptr<SharedState> shared, DeviceInfo device, InterfaceInfo interface);

private:
    void open() override;
    void close() override;
    void start(playground::CaptureMode mode) override;
    void stop() override;

    FeatureNode readNode(int module, const std::string& name) override;
    void writeNode(int module, const std::string& name, playground::ParameterType type,
                   const playground::ParameterValue& value) override;
    void runNode(int module, const std::string& name) override;
    std::string saveFeatures(int module) override;
    void loadFeatures(int module, const std::string& settings) override;

    void declareCameraParameters();
    /** Declares what the open stream has. Without an open stream it is tried again until there is one. */
    void declareStreamParameters();
    /** Tells Playground whether Live and Single can start. Not during a capture, which locks AcquisitionMode. */
    void evaluateCaptureAvailability();
    /**
     * Asks once a second whether the camera still answers, and declares the parameters of a stream that
     * did not open when it was selected and is open now.
     */
    void watchCamera();
    void applyAcquisitionMode(bool single);
    void configureDirectSink();
    void configureFixedSink();
    void detachSinks();
    void onOwnedFrame(const Frame& frame);
    void onDirectFrame(const producer::SharedFrame& frame);
    void handleConversion(const OneGenConversion& conversion, const Frame& source);
    void showError(const std::string& message, bool clear);
    [[nodiscard]] InterfaceDevice* interfaceDevice();

    struct FixedSink;
    std::shared_ptr<FixedSink> fixedSink_;

    std::shared_ptr<SharedState> shared_;
    DeviceInfo device_;
    InterfaceInfo interface_;
    /** For the capture information of every frame; the search reported it and it cannot change. */
    GraphicsCamera camera_;
    std::shared_ptr<producer::Lease> lease_;
    /** True only between this camera's successful open and its close. */
    bool counted_ = false;
    /** The selected stream did not open, so its parameters are not declared yet. */
    bool streamUndeclared_ = false;

    std::atomic<bool> capturing_{false};
    /** The running or last capture is a Single, whose end without its frame is the failure of that frame. */
    std::atomic<bool> single_{false};
    /** Playground already knows why the Single has no frame. Used on the acquisition thread while it runs. */
    bool singleDropped_ = false;
    /** The acquisition thread reports an original-only presentation once per capture. */
    bool rawOnlyNoticeEmitted_ = false;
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
