/**
 * @file SourceControllerTest.cpp
 * @brief Drives OneGen Single and Live through the source controller against the synthetic producer.
 *
 * Each action must write AcquisitionMode before it starts: Single selects SingleFrame and
 * delivers one converted frame, Live selects Continuous. An unwritable mode is refused with
 * an explicit reason instead of being emulated by stopping a continuous stream.
 */
#include "DirectLeaseSink.h"
#include "OneGenSourceController.h"
#include "ProducerCoordinator.h"
#include "DeviceRuntime/Contract/DeviceCapabilityCatalog.h"
#include "DeviceRuntime/Contract/DeviceEventSource.h"
#include "DeviceRuntime/Contract/DeviceParameterBatch.h"
#include "DeviceRuntime/Contract/DeviceParameterQuery.h"
#include "DeviceRuntime/Contract/DeviceStructuredValue.h"
#include "DeviceRuntime/Contract/HardwareResourceKey.h"
#include "Tools/ToolProvider.h"

#include <QCoreApplication>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QLibrary>
#include <QScopeGuard>
#include <QTest>
#include <QThread>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <future>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace {

std::mutex imageRejectionMutex;
std::vector<DeviceImageRejectionObservation> imageRejections;
std::vector<DevicePlanarRejectionObservation> planarRejections;

class ScriptedContextSource final : public GraphicsFrameContextSource {
public:
    explicit ScriptedContextSource(GraphicsFrameError error = GraphicsFrameError::None)
        : _error(error)
        , _state(std::make_shared<TrackingState>())
    {
    }

    void setError(GraphicsFrameError error) noexcept
    {
        _error.store(error, std::memory_order_release);
    }

    void setCredits(std::optional<std::size_t> credits) noexcept
    {
        std::lock_guard<std::mutex> lock(_state->mutex);
        _state->credits = credits;
    }

    [[nodiscard]] std::optional<std::size_t> remainingCredits() const noexcept
    {
        std::lock_guard<std::mutex> lock(_state->mutex);
        return _state->credits;
    }

    [[nodiscard]] std::size_t calls() const noexcept
    {
        return _calls.load(std::memory_order_acquire);
    }

    [[nodiscard]] int aliveContexts() const noexcept
    {
        return _state->aliveContexts.load(std::memory_order_acquire);
    }

    [[nodiscard]] int aliveAllocations() const noexcept
    {
        return _state->aliveAllocations.load(std::memory_order_acquire);
    }

    [[nodiscard]] std::thread::id lastContextReleaseThread() const noexcept
    {
        std::lock_guard<std::mutex> lock(_state->mutex);
        return _state->lastContextReleaseThread;
    }

    [[nodiscard]] std::thread::id lastAllocationReleaseThread() const noexcept
    {
        std::lock_guard<std::mutex> lock(_state->mutex);
        return _state->lastAllocationReleaseThread;
    }

    [[nodiscard]] std::vector<const std::uint8_t*> reservedPointers() const
    {
        std::lock_guard<std::mutex> lock(_state->mutex);
        return _state->pointers;
    }

    [[nodiscard]] GraphicsResult<GraphicsFrameContext> beginFrame(const std::size_t) noexcept override
    {
        _calls.fetch_add(1U, std::memory_order_relaxed);
        const auto err = _error.load(std::memory_order_acquire);
        if (err != GraphicsFrameError::None) {
            return err;
        }
        {
            std::lock_guard<std::mutex> lock(_state->mutex);
            if (_state->credits.has_value()) {
                if (*_state->credits == 0U) {
                    return GraphicsFrameError::NoReadyCredit;
                }
                --(*_state->credits);
            }
        }
        return GraphicsFrameContext(std::make_shared<TrackingAllocator>(_state));
    }

private:
    struct TrackingState {
        std::atomic<int> aliveContexts{0};
        std::atomic<int> aliveAllocations{0};
        mutable std::mutex mutex;
        std::optional<std::size_t> credits;
        std::vector<const std::uint8_t*> pointers;
        std::thread::id lastContextReleaseThread{};
        std::thread::id lastAllocationReleaseThread{};
    };

    class TrackedAllocation final : public GraphicsAllocation {
    public:
        TrackedAllocation(std::shared_ptr<TrackingState> state, GraphicsAllocationSlice inner) noexcept
            : GraphicsAllocation(const_cast<std::byte*>(inner.backing->base() + inner.offset),
                                 inner.size,
                                 GraphicsAllocationOrigin::LocalHeap,
                                 0U,
                                 GraphicsAllocationState::Writable)
            , _state(std::move(state))
            , _inner(std::move(inner))
        {
            _state->aliveAllocations.fetch_add(1, std::memory_order_acq_rel);
        }

        ~TrackedAllocation() override
        {
            {
                std::lock_guard<std::mutex> lock(_state->mutex);
                _state->lastAllocationReleaseThread = std::this_thread::get_id();
            }
            _state->aliveAllocations.fetch_sub(1, std::memory_order_acq_rel);
        }

        void destroy() noexcept override { delete this; }

    private:
        std::shared_ptr<TrackingState> _state;
        GraphicsAllocationSlice _inner;
    };

    class TrackingAllocator final : public GraphicsFrameAllocator {
    public:
        explicit TrackingAllocator(std::shared_ptr<TrackingState> state) noexcept
            : _state(std::move(state))
        {
            _state->aliveContexts.fetch_add(1, std::memory_order_acq_rel);
        }

        ~TrackingAllocator() override
        {
            {
                std::lock_guard<std::mutex> lock(_state->mutex);
                _state->lastContextReleaseThread = std::this_thread::get_id();
            }
            _state->aliveContexts.fetch_sub(1, std::memory_order_acq_rel);
        }

        GraphicsResult<GraphicsAllocationSlice> allocate(
            const std::size_t bytes, const std::size_t alignment) noexcept override
        {
            auto slice = GraphicsFrameContext::local().allocate(bytes, alignment);
            if (!slice) return slice.error();
            auto* tracked = new (std::nothrow) TrackedAllocation(_state, slice.value());
            if (tracked == nullptr) return GraphicsFrameError::Allocation;
            const auto* ptr = reinterpret_cast<const std::uint8_t*>(tracked->base());
            {
                std::lock_guard<std::mutex> lock(_state->mutex);
                _state->pointers.push_back(ptr);
            }
            return GraphicsAllocationSlice{
                GraphicsAllocationRef::adoptNew(tracked), 0U, slice.value().size};
        }

    private:
        std::shared_ptr<TrackingState> _state;
    };

    std::atomic<GraphicsFrameError> _error{GraphicsFrameError::None};
    std::atomic<std::size_t> _calls{0};
    std::shared_ptr<TrackingState> _state;
};

void rememberImageRejection(const DeviceImageRejectionObservation& observation) noexcept
{
    try {
        std::lock_guard lock(imageRejectionMutex);
        imageRejections.push_back(observation);
    } catch (...) {}
}

void rememberPlanarRejection(const DevicePlanarRejectionObservation& observation) noexcept
{
    try {
        std::lock_guard lock(imageRejectionMutex);
        planarRejections.push_back(observation);
    } catch (...) {}
}

std::atomic<int> firstInputLogs{0};
std::atomic<int> firstConversionLogs{0};

void countAcquisitionDetails(QtMsgType type, const QMessageLogContext& context, const QString& message)
{
    if (type != QtDebugMsg || QLatin1String(context.category) != QLatin1String("playground.device.acquisition.details")) return;
    if (message.startsWith(QLatin1String("[GenICam] first input:"))) ++firstInputLogs;
    if (message.startsWith(QLatin1String("[GenICam] first frame converted:"))) ++firstConversionLogs;
}

bool waitFor(const std::function<bool()>& predicate, const int timeoutMs)
{
    QElapsedTimer timer;
    timer.start();
    while (!predicate() && timer.elapsed() < timeoutMs) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 10);
        QThread::msleep(5);
    }
    return predicate();
}

/** @brief Restores one environment variable when the test leaves its scope. */
class EnvironmentVariable {
public:
    EnvironmentVariable(const char* name, const char* value) : _name(name)
    {
        _hadValue = qEnvironmentVariableIsSet(name);
        _previous = qgetenv(name);
        qputenv(name, value);
    }
    ~EnvironmentVariable()
    {
        if (_hadValue) qputenv(_name, _previous);
        else qunsetenv(_name);
    }
    EnvironmentVariable(const EnvironmentVariable&) = delete;
    EnvironmentVariable& operator=(const EnvironmentVariable&) = delete;

private:
    QByteArray _name;
    QByteArray _previous;
    bool _hadValue = false;
};

struct SyntheticTestControls {
    SyntheticTestControls() : library(QString::fromUtf8(ONEGEN_TEST_PRODUCER))
    {
        if (!library.load()) return;
        validValue = resolve(resetFn, "onegen_synthetic_test_reset")
            && resolve(blockFn, "onegen_synthetic_test_block")
            && resolve(waitBlockedFn, "onegen_synthetic_test_wait_blocked")
            && resolve(releaseFn, "onegen_synthetic_test_release")
            && resolve(readCountFn, "onegen_synthetic_test_read_count")
            && resolve(totalReadsFn, "onegen_synthetic_test_total_reads")
            && resolve(setCaptureFactsFn, "onegen_synthetic_test_set_capture_facts")
            && resolve(clearCaptureFactsFn, "onegen_synthetic_test_clear_capture_facts");
    }
    template <class Fn>
    bool resolve(Fn& fn, const char* name)
    {
        fn = reinterpret_cast<Fn>(library.resolve(name));
        return fn != nullptr;
    }
    void reset() const { resetFn(); }
    void block(const std::uint32_t tag, const std::uint64_t address) const
    {
        blockFn(tag, address);
    }
    bool waitBlocked(const std::uint32_t timeoutMs) const
    {
        return waitBlockedFn(timeoutMs) != 0;
    }
    void release() const { releaseFn(); }
    std::uint64_t readCount(const std::uint32_t tag, const std::uint64_t address) const
    {
        return readCountFn(tag, address);
    }
    std::uint64_t totalReads(const std::uint32_t tag) const { return totalReadsFn(tag); }
    void setCaptureFacts(const std::uint32_t device, const bool frameIdAvailable,
        const std::uint64_t frameId, const bool timestampAvailable,
        const std::uint64_t timestamp, const bool timestampNsAvailable,
        const std::uint64_t timestampNs) const
    {
        setCaptureFactsFn(device, frameIdAvailable ? 1 : 0, frameId,
            timestampAvailable ? 1 : 0, timestamp, timestampNsAvailable ? 1 : 0, timestampNs);
    }
    void clearCaptureFacts() const { clearCaptureFactsFn(); }

    QLibrary library;
    void (*resetFn)() = nullptr;
    void (*blockFn)(std::uint32_t, std::uint64_t) = nullptr;
    int (*waitBlockedFn)(std::uint32_t) = nullptr;
    void (*releaseFn)() = nullptr;
    std::uint64_t (*readCountFn)(std::uint32_t, std::uint64_t) = nullptr;
    std::uint64_t (*totalReadsFn)(std::uint32_t) = nullptr;
    void (*setCaptureFactsFn)(std::uint32_t, int, std::uint64_t, int, std::uint64_t, int, std::uint64_t) = nullptr;
    void (*clearCaptureFactsFn)() = nullptr;
    bool validValue = false;
};

const std::shared_ptr<SyntheticTestControls>& syntheticControls()
{
    static const auto controls = std::make_shared<SyntheticTestControls>();
    return controls;
}

struct Fixture {
    Fixture(const std::function<std::shared_ptr<void>(const onegen::InterfaceInfo&)>& interfaceClaim = {},
        const std::function<std::shared_ptr<void>(const onegen::InterfaceInfo&, const onegen::DeviceInfo&)>&
            cameraClaim = {})
    {
        _coordinator = std::make_shared<onegen::producer::Coordinator>(
            std::filesystem::path{}, std::chrono::milliseconds{10000}, interfaceClaim, cameraClaim);
        if (!_coordinator->set_producer_files({ONEGEN_TEST_PRODUCER}))
            throw std::runtime_error("The synthetic producer could not be selected.");
        _controller = std::make_unique<OneGenSourceController>();
        _controller->configureControl(_coordinator, {});
        _controller->setFrameContextSource(std::make_shared<GraphicsLocalFrameContextSource>());
        _controller->setFrameConsumer([this](DeviceFrame&&, unsigned int index) {
            _frames.fetch_add(1);
            std::lock_guard lock(_framesMutex);
            ++_framesByIndex[index];
        });
    }
    ~Fixture()
    {
        _controller.reset();
        _coordinator->shutdown();
    }
    DeviceConnectionTargets discover()
    {
        auto promise = std::make_shared<std::promise<DeviceConnectionTargets>>();
        auto future = promise->get_future();
        const auto admitted = _controller->requestDiscover([promise](DeviceConnectionTargets result) {
            promise->set_value(std::move(result));
        });
        if (admitted.error != DeviceConnectionError::None)
            return {{admitted.error, admitted.message}, {}};
        if (future.wait_for(std::chrono::seconds(30)) != std::future_status::ready)
            return {{DeviceConnectionError::Timeout, "Discovery completion timed out."}, {}};
        return future.get();
    }
    DeviceConnectionResult invoke(
        const std::function<DeviceConnectionResult(IDeviceConnectionControl::Completion)>& admit,
        std::future<DeviceConnectionResult>* pending = nullptr)
    {
        auto promise = std::make_shared<std::promise<DeviceConnectionResult>>();
        auto future = promise->get_future();
        const auto admitted = admit([promise](DeviceConnectionResult result) {
            promise->set_value(std::move(result));
        });
        if (admitted.error != DeviceConnectionError::None) return admitted;
        if (pending) {
            *pending = std::move(future);
            return {};
        }
        if (future.wait_for(std::chrono::seconds(30)) != std::future_status::ready)
            return {DeviceConnectionError::Timeout, "Lifecycle completion timed out."};
        return future.get();
    }
    DeviceConnectionResult connect(const std::string& target)
    {
        return invoke([&](auto done) { return _controller->requestConnect(target, done); });
    }
    DeviceConnectionResult disconnect(const std::string& connection)
    {
        return invoke([&](auto done) { return _controller->requestDisconnect(connection, done); });
    }
    std::vector<DeviceConnectionState> states() const
    {
        auto promise = std::make_shared<std::promise<DeviceConnectionStates>>();
        auto future = promise->get_future();
        const auto admitted = _controller->requestConnectionStates(
            [promise](DeviceConnectionStates value) { promise->set_value(std::move(value)); });
        if (admitted.error != DeviceConnectionError::None) return {};
        if (future.wait_for(std::chrono::seconds(10)) != std::future_status::ready) return {};
        return future.get().connections;
    }
    int frames() const { return _frames.load(); }
    int framesFor(const unsigned index) const
    {
        std::lock_guard lock(_framesMutex);
        return _framesByIndex.count(index) ? _framesByIndex.at(index) : 0;
    }
    DeviceParameterInventory inventory()
    {
        auto promise = std::make_shared<std::promise<DeviceParameterInventory>>();
        auto future = promise->get_future();
        const auto admitted = _controller->requestParameters([promise](DeviceParameterInventory value) {
            promise->set_value(std::move(value));
        });
        if (admitted.error != DeviceParameterError::None) return {{admitted.error, admitted.message}, {}};
        if (future.wait_for(std::chrono::seconds(30)) != std::future_status::ready)
            return {{DeviceParameterError::BackendFailure, "Parameter inventory timed out."}, {}};
        return future.get();
    }
    DeviceParameterResult readParameter(const DeviceParameterTarget& target)
    {
        auto promise = std::make_shared<std::promise<DeviceParameterResult>>();
        auto future = promise->get_future();
        const auto admitted = _controller->requestReadParameter(target,
            [promise](DeviceParameterResult value) { promise->set_value(std::move(value)); });
        if (admitted.error != DeviceParameterError::None) return admitted;
        if (future.wait_for(std::chrono::seconds(30)) != std::future_status::ready)
            return {DeviceParameterError::BackendFailure, "Parameter read timed out.",
                    DeviceParameterEffect::None, std::nullopt};
        return future.get();
    }
    DeviceParameterResult writeParameter(const DeviceParameterTarget& target,
        const DeviceParameterValue& value, const std::optional<std::uint64_t> revision = {})
    {
        auto promise = std::make_shared<std::promise<DeviceParameterResult>>();
        auto future = promise->get_future();
        const auto admitted = _controller->requestWriteParameter(target, value, revision,
            [promise](DeviceParameterResult result) { promise->set_value(std::move(result)); });
        if (admitted.error != DeviceParameterError::None) return admitted;
        if (future.wait_for(std::chrono::seconds(30)) != std::future_status::ready)
            return {DeviceParameterError::BackendFailure, "Parameter write timed out.",
                    DeviceParameterEffect::None, std::nullopt};
        return future.get();
    }
    DeviceParameterQueryPage queryPage(const DeviceParameterQueryFilter& filter,
        const std::optional<DeviceParameterQueryContinuation>& continuation = {})
    {
        auto promise = std::make_shared<std::promise<DeviceParameterQueryPage>>();
        auto future = promise->get_future();
        const auto admitted = _controller->requestParameterPage(filter, continuation,
            [promise](DeviceParameterQueryPage page) { promise->set_value(std::move(page)); });
        if (admitted.error != DeviceParameterError::None) {
            DeviceParameterQueryPage page;
            page.connectionId = filter.connectionId;
            page.result = admitted;
            return page;
        }
        if (future.wait_for(std::chrono::seconds(30)) != std::future_status::ready) {
            DeviceParameterQueryPage page;
            page.connectionId = filter.connectionId;
            page.result = {DeviceParameterError::BackendFailure,
                "Parameter query timed out.", DeviceParameterEffect::None, std::nullopt};
            return page;
        }
        auto page = future.get();
        _controller->drainControl();
        return page;
    }
    std::shared_ptr<onegen::producer::Coordinator> _coordinator;
    std::unique_ptr<OneGenSourceController> _controller;
    std::atomic<int> _frames{0};
    mutable std::mutex _framesMutex;
    std::map<unsigned, int> _framesByIndex;
};

const DeviceConnectionTarget* targetOfKind(const DeviceConnectionTargets& targets,
    const DeviceConnectionTargetKind kind, const std::size_t position)
{
    std::size_t seen = 0;
    for (const auto& target : targets.targets) {
        if (target.kind != kind) continue;
        if (seen++ == position) return &target;
    }
    return nullptr;
}

bool readCaptureUInt64(const DeviceFrameMetadata& metadata,
    const DeviceFrameFieldDictionary& dictionary, const std::string_view name,
    std::uint64_t* value)
{
    std::string error;
    if (!deviceFrameFieldDictionaryValid(dictionary, &error)) return false;
    DeviceFrameMetadataReader reader;
    if (!DeviceFrameMetadataReader::open(metadata, dictionary, &reader, &error)) return false;
    return reader.readUInt64(name, value);
}

bool captureFieldsMatch(const DeviceFrameMetadata& metadata,
    const DeviceFrameFieldDictionary& dictionary, const bool frameIdPresent,
    const std::uint64_t frameId, const bool timestampPresent,
    const std::uint64_t timestamp)
{
    if (!dictionary.same(standardDeviceFrameFieldDictionary())) return false;
    std::string error;
    if (!deviceFrameFieldDictionaryValid(dictionary, &error)) return false;
    DeviceFrameMetadataReader reader;
    if (!DeviceFrameMetadataReader::open(metadata, dictionary, &reader, &error)) return false;
    const auto expectedCount = (frameIdPresent ? std::size_t{1} : std::size_t{0})
        + (timestampPresent ? std::size_t{1} : std::size_t{0});
    if (reader.fieldCount() != expectedCount) return false;
    std::uint64_t value = 0;
    if (reader.readUInt64(deviceFrameFieldCaptureFrameName, &value) != frameIdPresent) return false;
    if (frameIdPresent && value != frameId) return false;
    if (reader.readUInt64(deviceFrameFieldCaptureTimestampTicksName, &value) != timestampPresent)
        return false;
    return !timestampPresent || value == timestamp;
}

bool sameDescriptorFields(const DeviceParameterDescriptor& left,
                          const DeviceParameterDescriptor& right)
{
    return left.kind == right.kind && left.displayName == right.displayName
        && left.description == right.description && left.unit == right.unit
        && left.available == right.available && left.readable == right.readable
        && left.writable == right.writable && left.unavailableReason == right.unavailableReason
        && left.observationError == right.observationError && left.value == right.value
        && left.integerMinimum == right.integerMinimum
        && left.integerMaximum == right.integerMaximum
        && left.integerIncrement == right.integerIncrement
        && left.floatMinimum == right.floatMinimum && left.floatMaximum == right.floatMaximum
        && left.floatIncrement == right.floatIncrement && left.enumEntries == right.enumEntries
        && left.target.selectors == right.target.selectors
        && left.categoryPath == right.categoryPath && left.visibility == right.visibility
        && left.representation == right.representation
        && left.selectorRelations == right.selectorRelations
        && left.producerShared == right.producerShared;
}

const DeviceParameterDescriptor* findDescriptor(
    const std::vector<DeviceParameterDescriptor>& descriptors, const std::string& scope,
    const std::string& name, const std::string& connection = {})
{
    for (const auto& descriptor : descriptors) {
        if (descriptor.target.scope != scope || descriptor.target.name != name) continue;
        if (!connection.empty() && descriptor.target.connectionId != connection) continue;
        return &descriptor;
    }
    return nullptr;
}

} // namespace

class OneGenSourceControllerTests final : public QObject {
    Q_OBJECT
private slots:
    void initTestCase();
    void singleAndLiveFollowTheSelectedAction();
    void singleWithUnusableImageReportsAssemblyFailure();
    void liveSamplesRejectedDirectImagesAndResetsOnRestart();
    void firstInputDetailsFollowCategory();
    void singleWithIncompletePlanarGroupKeepsImage();
    void liveSamplesPlanarRejectionAndResetsOnRestart();
    void unwritableModeRefusesSingleAndLive();
    void severalCamerasShareOneInterface();
    void explicitInterfaceStaysOpenUntilDisconnect();
    void discoveryAnnotatesLossWithoutTeardown();
    void pathChangeUsesSessionStateAndRefreshesInventory();
    void claimsFollowInterfaceType();
    void claimDenialRetiresTheCameraConnection();
    void interfaceFeaturesFallBackWithoutIfGetPort();
    void partialStartReportsFailures();
    void perConnectionAdmissionIsolation();
    void interfaceAndSystemParametersUseTheInterfaceConnection();
    void parameterTreeStructureAndRevisionFencing();
    void parameterInventoryReadsEachNodeOnce();
    void cancelledInventoryDoesNotPublishAndSelectionRecovers();
    void parameterChangeNotificationsResyncOnOverflow();
    void concurrentParameterRequestsAreRefused();
    void parameterQueryCapabilityAndAdmission();
    void parameterQueryScopesSelectorsAndNoEffects();
    void parameterQueryMultipleCamerasAndInterface();
    void parameterQueryPaginationValueAndSelectorChanges();
    void parameterQueryDataStreamGeneration();
    void parameterQueryStorageBoundsAndRevisionOverflow();
    void parameterQueryAbsentAndFailedOptionalModules();
    void parameterQueryCallbackAndTeardown();
    void moduleActionsNotifySubscribers();
    void declaredModuleActions();
    void frameContextContractAndReadinessMappings();
    void staleDirectRunBindingIsRefusedAndCounted();
    void stopBeforeDirectCompletionReleasesOnLiveLoopAndRestarts();
    void lateCallbackAfterRearmIsIgnored();
    void captureMetadataFollowsBufferFacts();
    void captureMetadataSourceMapping();
    void cleanupTestCase();

private:
    DeviceConnectionResult invoke(const std::function<DeviceConnectionResult(IDeviceConnectionControl::Completion)>& admit);
    DeviceConnectionTargets discover();
    void connectTarget();
    DeviceParameterInventory inventory();
    ApiResult<QJsonValue> invokeTool(IToolProvider& provider, const QString& name,
        const QJsonObject& arguments = {});
    std::string readAcquisitionMode();
    void disconnect();

    std::shared_ptr<onegen::producer::Coordinator> _coordinator;
    std::unique_ptr<OneGenSourceController> _controller;
    QString _connectionId;
    std::atomic<int> _frames{0};
};

void OneGenSourceControllerTests::initTestCase()
{
    _coordinator = std::make_shared<onegen::producer::Coordinator>();
    QVERIFY(_coordinator->set_producer_files({ONEGEN_TEST_PRODUCER}));
    _controller = std::make_unique<OneGenSourceController>(nullptr, &rememberImageRejection, &rememberPlanarRejection);
    _controller->configureControl(_coordinator, {});
    _controller->setFrameContextSource(std::make_shared<GraphicsLocalFrameContextSource>());
    _controller->setFrameConsumer([this](DeviceFrame&&, unsigned) { _frames.fetch_add(1); });
}

DeviceConnectionResult OneGenSourceControllerTests::invoke(
    const std::function<DeviceConnectionResult(IDeviceConnectionControl::Completion)>& admit)
{
    auto promise = std::make_shared<std::promise<DeviceConnectionResult>>();
    auto future = promise->get_future();
    const auto admitted = admit([promise](DeviceConnectionResult result) {
        promise->set_value(std::move(result));
    });
    if (admitted.error != DeviceConnectionError::None) return admitted;
    if (future.wait_for(std::chrono::seconds(30)) != std::future_status::ready)
        return {DeviceConnectionError::Timeout, "Lifecycle completion timed out."};
    return future.get();
}

DeviceConnectionTargets OneGenSourceControllerTests::discover()
{
    auto promise = std::make_shared<std::promise<DeviceConnectionTargets>>();
    auto future = promise->get_future();
    const auto admitted = _controller->requestDiscover([promise](DeviceConnectionTargets result) {
        promise->set_value(std::move(result));
    });
    if (admitted.error != DeviceConnectionError::None) return {{admitted.error, admitted.message}, {}};
    if (future.wait_for(std::chrono::seconds(30)) != std::future_status::ready)
        return {{DeviceConnectionError::Timeout, "Discovery completion timed out."}, {}};
    return future.get();
}

void OneGenSourceControllerTests::connectTarget()
{
    const auto targets = discover();
    QCOMPARE(targets.result.error, DeviceConnectionError::None);
    QVERIFY(!targets.targets.empty());
    const auto connected = invoke([&](auto done) {
        return _controller->requestConnect(targets.targets.front().targetId, done);
    });
    QVERIFY2(connected.error == DeviceConnectionError::None, connected.message.c_str());
    QVERIFY(connected.state && connected.state->connected);
    _connectionId = QString::fromStdString(connected.state->connectionId);
}

DeviceParameterInventory OneGenSourceControllerTests::inventory()
{
    auto promise = std::make_shared<std::promise<DeviceParameterInventory>>();
    auto future = promise->get_future();
    const auto admitted = _controller->requestParameters([promise](DeviceParameterInventory value) {
        promise->set_value(std::move(value));
    });
    if (admitted.error != DeviceParameterError::None) return {{admitted.error, admitted.message}, {}};
    if (future.wait_for(std::chrono::seconds(30)) != std::future_status::ready)
        return {{DeviceParameterError::BackendFailure, "Parameter inventory timed out."}, {}};
    return future.get();
}

ApiResult<QJsonValue> OneGenSourceControllerTests::invokeTool(IToolProvider& provider,
    const QString& name, const QJsonObject& arguments)
{
    std::optional<ApiResult<QJsonValue>> result;
    const auto admitted = provider.requestTool(name, 1, arguments,
        [&result](ApiResult<QJsonValue> value) { result = std::move(value); });
    if (!admitted.succeeded()) {
        const auto* error = admitted.error();
        return ApiResult<QJsonValue>::failure(error ? error->code : ApiErrorCode::Internal,
            error ? error->message : QStringLiteral("The tool was not admitted."));
    }
    if (!result && !waitFor([&] { return result.has_value(); }, 30000))
        return ApiResult<QJsonValue>::failure(ApiErrorCode::Timeout, "The tool did not complete.");
    return result ? std::move(*result)
                  : ApiResult<QJsonValue>::failure(ApiErrorCode::Internal, "The tool did not complete.");
}

std::string OneGenSourceControllerTests::readAcquisitionMode()
{
    const auto listed = inventory();
    if (listed.result.error != DeviceParameterError::None) return {};
    const auto found = std::find_if(listed.parameters.begin(), listed.parameters.end(),
        [](const auto& parameter) { return parameter.target.name == "AcquisitionMode"; });
    if (found == listed.parameters.end()) return {};
    auto promise = std::make_shared<std::promise<DeviceParameterResult>>();
    auto future = promise->get_future();
    const auto admitted = _controller->requestReadParameter(found->target,
        [promise](DeviceParameterResult value) { promise->set_value(std::move(value)); });
    if (admitted.error != DeviceParameterError::None) return {};
    if (future.wait_for(std::chrono::seconds(30)) != std::future_status::ready) return {};
    const auto read = future.get();
    if (read.error != DeviceParameterError::None || !read.descriptor || !read.descriptor->value) return {};
    return std::get<std::string>(*read.descriptor->value);
}

void OneGenSourceControllerTests::disconnect()
{
    const auto disconnected = invoke([&](auto done) {
        return _controller->requestDisconnect(_connectionId.toStdString(), done);
    });
    QCOMPARE(disconnected.error, DeviceConnectionError::None);
}

void OneGenSourceControllerTests::singleAndLiveFollowTheSelectedAction()
{
    if (qEnvironmentVariableIsSet("ONEGEN_TEST_ACQ_MODE"))
        QSKIP("The unwritable-mode run covers only its own refusal.");

    const auto disconnected = _controller->connectionCapabilities();
    QVERIFY(!disconnected.single.available);
    QVERIFY(!disconnected.single.reason.empty());

    connectTarget();
    const auto connected = _controller->connectionCapabilities();
    QVERIFY2(connected.single.available, connected.single.reason.c_str());

    _frames.store(0);
    auto single = invoke([&](auto done) {
        return _controller->requestSingle(_connectionId.toStdString(), done);
    });
    QVERIFY2(single.error == DeviceConnectionError::None, single.message.c_str());
    QCOMPARE(_frames.load(), 1);
    QCOMPARE(readAcquisitionMode(), std::string("SingleFrame"));

    _frames.store(0);
    auto live = invoke([&](auto done) {
        return _controller->requestLiveStart(_connectionId.toStdString(), done);
    });
    QVERIFY2(live.error == DeviceConnectionError::None, live.message.c_str());
    QVERIFY(waitFor([this] { return _frames.load() >= 2; }, 30000));
    QCOMPARE(readAcquisitionMode(), std::string("Continuous"));
    auto stopped = invoke([&](auto done) {
        return _controller->requestLiveStop(_connectionId.toStdString(), done);
    });
    QVERIFY2(stopped.error == DeviceConnectionError::None, stopped.message.c_str());

    _frames.store(0);
    single = invoke([&](auto done) {
        return _controller->requestSingle(_connectionId.toStdString(), done);
    });
    QVERIFY2(single.error == DeviceConnectionError::None, single.message.c_str());
    QCOMPARE(_frames.load(), 1);
    QCOMPARE(readAcquisitionMode(), std::string("SingleFrame"));

    QCOMPARE(invoke([&](auto done) {
        return _controller->requestLiveStart(_connectionId.toStdString(), done);
    }).error, DeviceConnectionError::None);
    const auto refused = invoke([&](auto done) {
        return _controller->requestSingle(_connectionId.toStdString(), done);
    });
    QCOMPARE(refused.error, DeviceConnectionError::Busy);
    QVERIFY(!refused.message.empty());
    QCOMPARE(invoke([&](auto done) {
        return _controller->requestLiveStop(_connectionId.toStdString(), done);
    }).error, DeviceConnectionError::None);

    disconnect();
}

void OneGenSourceControllerTests::singleWithUnusableImageReportsAssemblyFailure()
{
    if (!qEnvironmentVariableIsSet("ONEGEN_TEST_IMAGE_REJECTION"))
        QSKIP("This case uses the synthetic big-endian packed image.");
    connectTarget();
    _frames.store(0);
    const auto single = invoke([&](auto done) {
        return _controller->requestSingle(_connectionId.toStdString(), done);
    });
    // The big-endian packed image is published as delivered; the conversion it cannot perform is counted.
    QVERIFY2(single.error == DeviceConnectionError::None, single.message.c_str());
    QCOMPARE(_frames.load(), 1);
    {
        std::lock_guard lock(imageRejectionMutex);
        QCOMPARE(imageRejections.size(), std::size_t{1});
        QCOMPARE(imageRejections.front().reason, DeviceImageRejection::UnsupportedConversion);
        QCOMPARE(imageRejections.front().pixelFormat, std::uint64_t{0x010a0046});
        QCOMPARE(imageRejections.front().width, std::uint32_t{64});
        QVERIFY(imageRejections.front().readableBytes > 0);
    }
    disconnect();
}

void OneGenSourceControllerTests::liveSamplesRejectedDirectImagesAndResetsOnRestart()
{
    if (!qEnvironmentVariableIsSet("ONEGEN_TEST_IMAGE_REJECTION"))
        QSKIP("This case uses the synthetic big-endian packed image.");
    _controller->setFrameContextSource(std::make_shared<GraphicsLocalFrameContextSource>());
    connectTarget();

    std::uint64_t firstSequence = 0;
    for (const std::size_t minimumSamples : {3U, 1U}) {
        _frames.store(0);
        QCOMPARE(invoke([&](auto done) {
            return _controller->requestLiveStart(_connectionId.toStdString(), done);
        }).error, DeviceConnectionError::None);
        const auto sampled = waitFor([minimumSamples] {
            std::lock_guard lock(imageRejectionMutex);
            return imageRejections.size() >= minimumSamples;
        }, 10000);
        QCOMPARE(invoke([&](auto done) {
            return _controller->requestLiveStop(_connectionId.toStdString(), done);
        }).error, DeviceConnectionError::None);
        QVERIFY(sampled);

        std::vector<DeviceImageRejectionObservation> observations;
        {
            std::lock_guard lock(imageRejectionMutex);
            observations.swap(imageRejections);
        }
        // Every frame is published and counts one anomaly; the first and every hundredth is reported.
        const auto stats = _controller->runtimeDiagnostics(observations.front().sourceIndex);
        const auto published = static_cast<std::uint64_t>(_frames.load());
        QVERIFY(published > 0);
        QCOMPARE(stats.delivered, published);
        QCOMPARE(observations.size(), std::size_t{1} + static_cast<std::size_t>(published / 100));
        for (std::size_t index = 0; index < observations.size(); ++index) {
            const auto& observation = observations[index];
            QCOMPARE(observation.reason, DeviceImageRejection::UnsupportedConversion);
            QVERIFY(observation.directInput);
            const auto offset = index == 0 ? 0 : index * 100 - 1;
            QCOMPARE(observation.frameSequence, firstSequence + offset);
        }
        firstSequence += published;
        _frames.store(0);
    }
    disconnect();
    _controller->setFrameContextSource(std::make_shared<GraphicsLocalFrameContextSource>());
}

void OneGenSourceControllerTests::firstInputDetailsFollowCategory()
{
    const auto expected = qgetenv("ONEGEN_TEST_ACQUISITION_DETAILS");
    if (expected != "on" && expected != "off")
        QSKIP("This case runs with an explicit acquisition detail category rule.");
    connectTarget();
    _frames.store(0);
    firstInputLogs.store(0);
    firstConversionLogs.store(0);
    const auto single = [&] {
        const auto previous = qInstallMessageHandler(countAcquisitionDetails);
        const auto restore = qScopeGuard([previous] { qInstallMessageHandler(previous); });
        return invoke([&](auto done) { return _controller->requestSingle(_connectionId.toStdString(), done); });
    }();
    QCOMPARE(single.error, DeviceConnectionError::None);
    QCOMPARE(_frames.load(), 1);
    const int expectedLogs = expected == "on" ? 1 : 0;
    QCOMPARE(firstInputLogs.load(), expectedLogs);
    QCOMPARE(firstConversionLogs.load(), expectedLogs);
    disconnect();
}

void OneGenSourceControllerTests::singleWithIncompletePlanarGroupKeepsImage()
{
    if (qgetenv("ONEGEN_SYNTHETIC_SCENARIO") != "PlanarPartial")
        QSKIP("This case uses the synthetic multipart image with a missing coordinate axis.");
    connectTarget();
    _frames.store(0);
    const auto single = invoke([&](auto done) {
        return _controller->requestSingle(_connectionId.toStdString(), done);
    });
    QCOMPARE(single.error, DeviceConnectionError::None);
    QCOMPARE(_frames.load(), 1);
    {
        // MissingAxis is reported first; the two plane parts are fitted as images and each unknown
        // plane format is counted as a layout anomaly.
        std::lock_guard lock(imageRejectionMutex);
        QCOMPARE(planarRejections.size(), std::size_t{3});
        QCOMPARE(planarRejections[1].reason, DevicePlanarRejection::InvalidLayout);
        QCOMPARE(planarRejections[2].reason, DevicePlanarRejection::InvalidLayout);
        const auto& observation = planarRejections.front();
        QCOMPARE(observation.reason, DevicePlanarRejection::MissingAxis);
        QCOMPARE(observation.partCount, std::uint32_t{3});
        QCOMPARE(observation.anchorPart, std::uint32_t{1});
        QCOMPARE(observation.matchedAxes, std::uint8_t{3});
        QVERIFY(observation.frameRetained);
        QVERIFY(observation.imageRetained);
        QVERIFY(!observation.rangeRetained);
    }
    disconnect();
}

void OneGenSourceControllerTests::liveSamplesPlanarRejectionAndResetsOnRestart()
{
    if (qgetenv("ONEGEN_SYNTHETIC_SCENARIO") != "PlanarPartial")
        QSKIP("This case uses the synthetic multipart image with a missing coordinate axis.");
    connectTarget();
    std::uint64_t firstSequence = 0;
    for (const std::size_t minimumSamples : {3U, 1U}) {
        _frames.store(0);
        QCOMPARE(invoke([&](auto done) {
            return _controller->requestLiveStart(_connectionId.toStdString(), done);
        }).error, DeviceConnectionError::None);
        const auto sampled = waitFor([minimumSamples] {
            std::lock_guard lock(imageRejectionMutex);
            return std::count_if(planarRejections.begin(), planarRejections.end(), [](const auto& entry) {
                return entry.reason == DevicePlanarRejection::MissingAxis;
            }) >= static_cast<std::ptrdiff_t>(minimumSamples);
        }, 10000);
        QCOMPARE(invoke([&](auto done) {
            return _controller->requestLiveStop(_connectionId.toStdString(), done);
        }).error, DeviceConnectionError::None);
        QVERIFY(sampled);
        std::vector<DevicePlanarRejectionObservation> observations;
        {
            std::lock_guard lock(imageRejectionMutex);
            // The plane-format anomalies share the sink; this run follows the MissingAxis counter.
            std::copy_if(planarRejections.begin(), planarRejections.end(), std::back_inserter(observations),
                [](const auto& entry) { return entry.reason == DevicePlanarRejection::MissingAxis; });
            planarRejections.clear();
        }
        const auto delivered = static_cast<std::uint64_t>(_frames.load());
        QCOMPARE(observations.size(), std::size_t{1} + static_cast<std::size_t>(delivered / 100));
        for (std::size_t index = 0; index < observations.size(); ++index) {
            QCOMPARE(observations[index].reason, DevicePlanarRejection::MissingAxis);
            QVERIFY(observations[index].imageRetained);
            QVERIFY(!observations[index].rangeRetained);
            const auto offset = index == 0 ? 0 : index * 100 - 1;
            QCOMPARE(observations[index].frameSequence, firstSequence + offset);
        }
        firstSequence += delivered;
    }
    disconnect();
}

void OneGenSourceControllerTests::unwritableModeRefusesSingleAndLive()
{
    if (!qEnvironmentVariableIsSet("ONEGEN_TEST_ACQ_MODE"))
        QSKIP("The writable-mode run covers applied acquisition modes.");

    connectTarget();
    const auto capabilities = _controller->connectionCapabilities();
    QVERIFY(!capabilities.single.available);
    QVERIFY(!capabilities.single.reason.empty());
    _frames.store(0);
    const auto single = invoke([&](auto done) {
        return _controller->requestSingle(_connectionId.toStdString(), done);
    });
    QCOMPARE(single.error, DeviceConnectionError::Unavailable);
    QVERIFY(!single.message.empty());
    const auto live = invoke([&](auto done) {
        return _controller->requestLiveStart(_connectionId.toStdString(), done);
    });
    QCOMPARE(live.error, DeviceConnectionError::Unavailable);
    QVERIFY(!live.message.empty());
    QCOMPARE(_frames.load(), 0);
    disconnect();
}

void OneGenSourceControllerTests::severalCamerasShareOneInterface()
{
    if (qEnvironmentVariableIsSet("ONEGEN_TEST_ACQ_MODE"))
        QSKIP("The unwritable-mode run covers only its own refusal.");
    EnvironmentVariable devices("ONEGEN_SYNTHETIC_DEVICES", "2");
    EnvironmentVariable type("ONEGEN_SYNTHETIC_INTERFACE_TYPE", "CXP");
    Fixture fixture;
    const auto targets = fixture.discover();
    QCOMPARE(targets.result.error, DeviceConnectionError::None);
    const auto* interfaceTarget = targetOfKind(targets, DeviceConnectionTargetKind::Interface, 0);
    // Connect in reverse discovery order so key order cannot stand in for source-index order.
    const auto* firstCameraTarget = targetOfKind(targets, DeviceConnectionTargetKind::Device, 1);
    const auto* secondCameraTarget = targetOfKind(targets, DeviceConnectionTargetKind::Device, 0);
    QVERIFY(interfaceTarget && firstCameraTarget && secondCameraTarget);
    QCOMPARE(QString::fromStdString(firstCameraTarget->parentTargetId),
        QString::fromStdString(interfaceTarget->targetId));
    QVERIFY(interfaceTarget->interfaceInfo.has_value());
    QCOMPARE(QString::fromStdString(interfaceTarget->interfaceInfo->type), QStringLiteral("CXP"));
    QVERIFY(interfaceTarget->interfaceInfo->exclusive);

    const auto first = fixture.connect(firstCameraTarget->targetId);
    QVERIFY2(first.error == DeviceConnectionError::None, first.message.c_str());
    QVERIFY(first.state && first.state->connected);
    QVERIFY(first.state->parentConnectionId.empty() == false);
    QCOMPARE(first.state->sources.size(), std::size_t(1));
    const auto second = fixture.connect(secondCameraTarget->targetId);
    QVERIFY2(second.error == DeviceConnectionError::None, second.message.c_str());
    const auto duplicate = fixture.connect(firstCameraTarget->targetId);
    QCOMPARE(duplicate.error, DeviceConnectionError::Conflict);

    auto states = fixture.states();
    QCOMPARE(states.size(), std::size_t(3));
    QCOMPARE(states.front().kind, DeviceConnectionTargetKind::Interface);
    QVERIFY(states.front().implicitlyOpened);
    QVERIFY(states.front().capabilities);
    QVERIFY(!states.front().capabilities->single.available);
    QVERIFY(states.front().parentConnectionId.empty());
    const auto interfaceConnection = states.front().connectionId;
    QCOMPARE(states.at(1).parentConnectionId, interfaceConnection);
    QCOMPARE(states.at(2).parentConnectionId, interfaceConnection);
    QCOMPARE(states.at(1).targetId, firstCameraTarget->targetId);
    QCOMPARE(states.at(2).targetId, secondCameraTarget->targetId);
    const auto descriptors = fixture._controller->sourceDescriptors();
    QCOMPARE(descriptors.size(), std::size_t(2));
    for (std::size_t i = 1; i < states.size(); ++i) {
        QCOMPARE(states.at(i).sources.size(), std::size_t(1));
        const auto& source = states.at(i).sources.front();
        QVERIFY(std::any_of(descriptors.begin(), descriptors.end(), [&](const auto& descriptor) {
            return descriptor.index == source.sourceIndex && descriptor.id == source.sourceId;
        }));
    }
    QCOMPARE(states.at(1).sources.at(0).sourceIndex + 1, states.at(2).sources.at(0).sourceIndex);
    const auto firstIndex = states.at(1).sources.at(0).sourceIndex;
    const auto secondIndex = states.at(2).sources.at(0).sourceIndex;

    auto single = fixture.invoke([&](auto done) {
        return fixture._controller->requestSingle(states.at(1).connectionId, done);
    });
    QVERIFY2(single.error == DeviceConnectionError::None, single.message.c_str());
    QVERIFY(fixture.framesFor(firstIndex) >= 1);
    auto live = fixture.invoke([&](auto done) {
        return fixture._controller->requestLiveStart(states.at(2).connectionId, done);
    });
    QVERIFY2(live.error == DeviceConnectionError::None, live.message.c_str());
    QVERIFY(waitFor([&] { return fixture.framesFor(secondIndex) >= 2; }, 30000));
    QVERIFY2(fixture.invoke([&](auto done) {
        return fixture._controller->requestLiveStop(states.at(2).connectionId, done);
    }).error == DeviceConnectionError::None, "The second camera did not stop.");

    fixture._controller->start();
    QVERIFY(fixture._controller->sourceOperationFailures().empty());
    QVERIFY(waitFor([&] {
        return fixture.framesFor(firstIndex) >= 2 && fixture.framesFor(secondIndex) >= 2;
    }, 30000));
    fixture._controller->stop();
    QVERIFY(fixture._controller->sourceOperationFailures().empty());

    QVERIFY2(fixture.disconnect(states.at(1).connectionId).error == DeviceConnectionError::None,
        "The first camera did not disconnect.");
    states = fixture.states();
    QCOMPARE(states.size(), std::size_t(2));
    QVERIFY2(fixture.disconnect(states.at(1).connectionId).error == DeviceConnectionError::None,
        "The last camera did not disconnect.");
    QVERIFY(fixture.states().empty());
    QCOMPARE(fixture._controller->connectionCapabilities().connectionModel,
        DeviceConnectionModel::Hierarchical);
}

void OneGenSourceControllerTests::explicitInterfaceStaysOpenUntilDisconnect()
{
    if (qEnvironmentVariableIsSet("ONEGEN_TEST_ACQ_MODE"))
        QSKIP("The unwritable-mode run covers only its own refusal.");
    EnvironmentVariable devices("ONEGEN_SYNTHETIC_DEVICES", "2");
    EnvironmentVariable type("ONEGEN_SYNTHETIC_INTERFACE_TYPE", "CXP");
    Fixture fixture;
    const auto targets = fixture.discover();
    QCOMPARE(targets.result.error, DeviceConnectionError::None);
    const auto* interfaceTarget = targetOfKind(targets, DeviceConnectionTargetKind::Interface, 0);
    QVERIFY(interfaceTarget);
    const auto opened = fixture.connect(interfaceTarget->targetId);
    QVERIFY2(opened.error == DeviceConnectionError::None, opened.message.c_str());
    QVERIFY(opened.state && opened.state->kind == DeviceConnectionTargetKind::Interface);
    QVERIFY(!opened.state->implicitlyOpened);
    QVERIFY(opened.state->capabilities && !opened.state->capabilities->live.available);
    const auto interfaceConnection = opened.state->connectionId;
    const auto firstCamera = fixture.connect(targetOfKind(targets, DeviceConnectionTargetKind::Device, 0)->targetId);
    QVERIFY2(firstCamera.error == DeviceConnectionError::None, firstCamera.message.c_str());
    const auto secondCamera = fixture.connect(targetOfKind(targets, DeviceConnectionTargetKind::Device, 1)->targetId);
    QVERIFY2(secondCamera.error == DeviceConnectionError::None, secondCamera.message.c_str());
    QCOMPARE(firstCamera.state->parentConnectionId, interfaceConnection);

    QVERIFY2(fixture.disconnect(firstCamera.state->connectionId).error == DeviceConnectionError::None,
        "The first camera did not disconnect.");
    QVERIFY2(fixture.disconnect(secondCamera.state->connectionId).error == DeviceConnectionError::None,
        "The second camera did not disconnect.");
    auto states = fixture.states();
    QCOMPARE(states.size(), std::size_t(1));
    QCOMPARE(states.front().connectionId, interfaceConnection);
    QVERIFY(!states.front().implicitlyOpened);
    QVERIFY2(fixture.disconnect(interfaceConnection).error == DeviceConnectionError::None,
        "The explicit Interface did not disconnect.");
    QVERIFY(fixture.states().empty());
}

void OneGenSourceControllerTests::discoveryAnnotatesLossWithoutTeardown()
{
    if (qEnvironmentVariableIsSet("ONEGEN_TEST_ACQ_MODE"))
        QSKIP("The unwritable-mode run covers only its own refusal.");
    EnvironmentVariable devices("ONEGEN_SYNTHETIC_DEVICES", "2");
    EnvironmentVariable type("ONEGEN_SYNTHETIC_INTERFACE_TYPE", "CXP");
    Fixture fixture;
    const auto targets = fixture.discover();
    QCOMPARE(targets.result.error, DeviceConnectionError::None);
    QVERIFY2(fixture.connect(targetOfKind(targets, DeviceConnectionTargetKind::Device, 0)->targetId).error
        == DeviceConnectionError::None, "The first camera did not connect.");
    QVERIFY2(fixture.connect(targetOfKind(targets, DeviceConnectionTargetKind::Device, 1)->targetId).error
        == DeviceConnectionError::None, "The second camera did not connect.");
    auto states = fixture.states();
    QCOMPARE(states.size(), std::size_t(3));
    const auto firstIndex = states.at(1).sources.at(0).sourceIndex;
    const auto secondIndex = states.at(2).sources.at(0).sourceIndex;
    fixture._controller->start();
    QVERIFY(waitFor([&] {
        return fixture.framesFor(firstIndex) >= 2 && fixture.framesFor(secondIndex) >= 2;
    }, 30000));

    qputenv("ONEGEN_SYNTHETIC_HIDDEN_DEVICES", "1");
    QCOMPARE(fixture.discover().result.error, DeviceConnectionError::None);
    states = fixture.states();
    QCOMPARE(states.size(), std::size_t(3));
    QVERIFY(states.at(1).connected);
    QVERIFY(states.at(1).error.empty());
    QVERIFY(states.at(2).connected);
    QVERIFY(states.at(2).error.find("not discovered") != std::string::npos);
    const auto before = fixture.framesFor(firstIndex);
    QVERIFY(waitFor([&] { return fixture.framesFor(firstIndex) > before; }, 30000));

    qunsetenv("ONEGEN_SYNTHETIC_HIDDEN_DEVICES");
    QCOMPARE(fixture.discover().result.error, DeviceConnectionError::None);
    states = fixture.states();
    QVERIFY(states.at(2).error.empty());

    qputenv("ONEGEN_SYNTHETIC_HIDDEN_INTERFACE", "1");
    QCOMPARE(fixture.discover().result.error, DeviceConnectionError::None);
    states = fixture.states();
    QCOMPARE(states.size(), std::size_t(3));
    QCOMPARE(states.front().kind, DeviceConnectionTargetKind::Interface);
    QVERIFY(!states.front().error.empty());
    QVERIFY(states.at(1).connected);
    QVERIFY(states.at(1).error.find("not discovered") != std::string::npos);
    QVERIFY(states.at(2).error.find("not discovered") != std::string::npos);
    qunsetenv("ONEGEN_SYNTHETIC_HIDDEN_INTERFACE");
    QCOMPARE(fixture.discover().result.error, DeviceConnectionError::None);
    QVERIFY(fixture.states().front().error.empty());
    fixture._controller->stop();
}

void OneGenSourceControllerTests::pathChangeUsesSessionStateAndRefreshesInventory()
{
    if (qEnvironmentVariableIsSet("ONEGEN_TEST_ACQ_MODE"))
        QSKIP("The unwritable-mode run covers only its own refusal.");
    EnvironmentVariable devices("ONEGEN_SYNTHETIC_DEVICES", "2");
    EnvironmentVariable type("ONEGEN_SYNTHETIC_INTERFACE_TYPE", "CXP");
    Fixture fixture;
    QVERIFY(fixture._controller->genTLPathChangeBlockReason().isEmpty());
    // Selecting a camera without opening it creates a child controller but no connection.
    fixture._controller->cameraController("selected-camera", "Selected camera");
    QVERIFY(fixture._controller->genTLPathChangeBlockReason().isEmpty());

    const auto targets = fixture.discover();
    QCOMPARE(targets.result.error, DeviceConnectionError::None);
    const auto* camera = targetOfKind(targets, DeviceConnectionTargetKind::Device, 0);
    QVERIFY(camera);
    QVERIFY2(fixture.connect(camera->targetId).error == DeviceConnectionError::None,
        "The camera did not connect.");
    QVERIFY(fixture._controller->genTLPathChangeBlockReason().contains("Disconnect"));
    QString error;
    QVERIFY(!fixture._controller->retryDiscovery(&error));
    QVERIFY(error.contains("Disconnect"));

    const auto states = fixture.states();
    QVERIFY(!states.empty());
    QVERIFY2(fixture.disconnect(states.back().connectionId).error == DeviceConnectionError::None,
        "The connection did not close.");
    QVERIFY(fixture._controller->genTLPathChangeBlockReason().isEmpty());

    const auto targetCount = [&]() -> std::size_t {
        DeviceConnectionTargets value;
        const auto admitted = fixture._controller->requestConnectionTargets(
            [&value](DeviceConnectionTargets result) { value = std::move(result); });
        if (admitted.error != DeviceConnectionError::None) return 0;
        return static_cast<std::size_t>(std::count_if(value.targets.cbegin(), value.targets.cend(),
            [](const auto& target) { return target.kind == DeviceConnectionTargetKind::Device; }));
    };
    {
        EnvironmentVariable hidden("ONEGEN_SYNTHETIC_HIDDEN_DEVICES", "0");
        QVERIFY2(fixture._controller->retryDiscovery(&error), qPrintable(error));
        QVERIFY(waitFor([&] { return targetCount() == 1; }, 30000));
    }
    QVERIFY2(fixture._controller->retryDiscovery(&error), qPrintable(error));
    QVERIFY(waitFor([&] { return targetCount() > 1; }, 30000));
}

void OneGenSourceControllerTests::claimsFollowInterfaceType()
{
    if (qEnvironmentVariableIsSet("ONEGEN_TEST_ACQ_MODE"))
        QSKIP("The unwritable-mode run covers only its own refusal.");
    {
        EnvironmentVariable devices("ONEGEN_SYNTHETIC_DEVICES", "1");
        EnvironmentVariable type("ONEGEN_SYNTHETIC_INTERFACE_TYPE", "CXP");
        std::vector<std::string> interfaceClaims;
        std::vector<std::string> cameraClaims;
        Fixture fixture(
            [&](const onegen::InterfaceInfo& info) {
                interfaceClaims.push_back(info.id);
                return std::shared_ptr<void>(new int(1), [](void* value) { delete static_cast<int*>(value); });
            },
            [&](const onegen::InterfaceInfo&, const onegen::DeviceInfo& device) {
                cameraClaims.push_back(device.serial);
                if (device.serial.empty()) return std::shared_ptr<void>{};
                return std::shared_ptr<void>(new int(1), [](void* value) { delete static_cast<int*>(value); });
            });
        const auto targets = fixture.discover();
        QCOMPARE(targets.result.error, DeviceConnectionError::None);
        const auto baseline = interfaceClaims.size();
        QVERIFY2(fixture.connect(targetOfKind(targets, DeviceConnectionTargetKind::Device, 0)->targetId).error
            == DeviceConnectionError::None, "The frame-grabber camera did not connect.");
        QVERIFY(interfaceClaims.size() > baseline);
        QVERIFY(cameraClaims.empty());
    }
    {
        EnvironmentVariable devices("ONEGEN_SYNTHETIC_DEVICES", "1");
        EnvironmentVariable type("ONEGEN_SYNTHETIC_INTERFACE_TYPE", "GEV");
        std::vector<std::string> interfaceClaims;
        std::vector<std::string> cameraClaims;
        Fixture fixture(
            [&](const onegen::InterfaceInfo& info) {
                interfaceClaims.push_back(info.id);
                return std::shared_ptr<void>(new int(1), [](void* value) { delete static_cast<int*>(value); });
            },
            [&](const onegen::InterfaceInfo&, const onegen::DeviceInfo& device) {
                cameraClaims.push_back(device.serial);
                if (device.serial.empty()) return std::shared_ptr<void>{};
                return std::shared_ptr<void>(new int(1), [](void* value) { delete static_cast<int*>(value); });
            });
        const auto targets = fixture.discover();
        QCOMPARE(targets.result.error, DeviceConnectionError::None);
        QVERIFY2(fixture.connect(targetOfKind(targets, DeviceConnectionTargetKind::Device, 0)->targetId).error
            == DeviceConnectionError::None, "The network camera did not connect.");
        QVERIFY(interfaceClaims.empty());
        QCOMPARE(cameraClaims.size(), std::size_t(1));
        QCOMPARE(cameraClaims.front(), std::string("SYNTH-0001"));
    }
    {
        EnvironmentVariable devices("ONEGEN_SYNTHETIC_DEVICES", "1");
        EnvironmentVariable type("ONEGEN_SYNTHETIC_INTERFACE_TYPE", "GEV");
        EnvironmentVariable noSerial("ONEGEN_SYNTHETIC_NO_SERIAL", "1");
        std::vector<std::string> interfaceClaims;
        std::vector<std::string> cameraClaims;
        Fixture fixture(
            [&](const onegen::InterfaceInfo& info) {
                interfaceClaims.push_back(info.id);
                return std::shared_ptr<void>(new int(1), [](void* value) { delete static_cast<int*>(value); });
            },
            [&](const onegen::InterfaceInfo&, const onegen::DeviceInfo& device) {
                cameraClaims.push_back(device.serial);
                return std::shared_ptr<void>{};
            });
        const auto targets = fixture.discover();
        QCOMPARE(targets.result.error, DeviceConnectionError::None);
        QVERIFY2(fixture.connect(targetOfKind(targets, DeviceConnectionTargetKind::Device, 0)->targetId).error
            == DeviceConnectionError::None, "An unclaimed camera without a serial did not connect.");
        QVERIFY(interfaceClaims.empty());
        QCOMPARE(cameraClaims.size(), std::size_t(1));
        QVERIFY(cameraClaims.front().empty());
        // The shared key rule produces no key, so the module records an unclaimed camera.
        QVERIFY(playgroundCameraResourceKey(QString::fromStdString(cameraClaims.front())).isEmpty());
    }
}

void OneGenSourceControllerTests::claimDenialRetiresTheCameraConnection()
{
    if (qEnvironmentVariableIsSet("ONEGEN_TEST_ACQ_MODE"))
        QSKIP("The unwritable-mode run covers only its own refusal.");
    EnvironmentVariable devices("ONEGEN_SYNTHETIC_DEVICES", "1");
    EnvironmentVariable type("ONEGEN_SYNTHETIC_INTERFACE_TYPE", "GEV");
    bool deny = true;
    Fixture fixture({}, [&](const onegen::InterfaceInfo&, const onegen::DeviceInfo& device) {
        if (deny) throw onegen::DeviceClaimRefused("camera:synth-0001 is in use by another session.");
        return std::shared_ptr<void>(new int(1), [](void* value) { delete static_cast<int*>(value); });
    });
    const auto targets = fixture.discover();
    QCOMPARE(targets.result.error, DeviceConnectionError::None);
    const auto* camera = targetOfKind(targets, DeviceConnectionTargetKind::Device, 0);
    QVERIFY(camera);
    const auto refused = fixture.connect(camera->targetId);
    QCOMPARE(refused.error, DeviceConnectionError::Conflict);
    QCOMPARE(refused.effect, DeviceConnectionEffect::None);
    QVERIFY(refused.message.find("in use") != std::string::npos);
    QVERIFY(refused.state == std::nullopt || !refused.state->connected);
    // The failed attempt retires its child and implicit Interface, so the same camera can retry.
    QVERIFY(fixture.states().empty());
    deny = false;
    const auto connected = fixture.connect(camera->targetId);
    QVERIFY2(connected.error == DeviceConnectionError::None, connected.message.c_str());
    QCOMPARE(fixture.states().size(), std::size_t(2));
}

void OneGenSourceControllerTests::interfaceFeaturesFallBackWithoutIfGetPort()
{
    if (qEnvironmentVariableIsSet("ONEGEN_TEST_ACQ_MODE"))
        QSKIP("The unwritable-mode run covers only its own refusal.");
    EnvironmentVariable devices("ONEGEN_SYNTHETIC_DEVICES", "1");
    EnvironmentVariable type("ONEGEN_SYNTHETIC_INTERFACE_TYPE", "CXP");
    EnvironmentVariable noPort("ONEGEN_SYNTHETIC_NO_IF_GET_PORT", "1");
    Fixture fixture;
    const auto targets = fixture.discover();
    QCOMPARE(targets.result.error, DeviceConnectionError::None);
    const auto interfaces = fixture._coordinator->interfaces();
    QVERIFY(!interfaces.empty());
    fixture._coordinator->open_interface(interfaces.front());
    const auto features = fixture._coordinator->interface_features(interfaces.front());
    QVERIFY(!features.children.empty());
    fixture._coordinator->close_interface(interfaces.front());
}

void OneGenSourceControllerTests::partialStartReportsFailures()
{
    if (qEnvironmentVariableIsSet("ONEGEN_TEST_ACQ_MODE"))
        QSKIP("The unwritable-mode run covers only its own refusal.");
    EnvironmentVariable devices("ONEGEN_SYNTHETIC_DEVICES", "2");
    EnvironmentVariable type("ONEGEN_SYNTHETIC_INTERFACE_TYPE", "CXP");
    Fixture fixture;
    const auto targets = fixture.discover();
    QCOMPARE(targets.result.error, DeviceConnectionError::None);
    QVERIFY2(fixture.connect(targetOfKind(targets, DeviceConnectionTargetKind::Device, 0)->targetId).error
        == DeviceConnectionError::None, "The first camera did not connect.");
    QVERIFY2(fixture.connect(targetOfKind(targets, DeviceConnectionTargetKind::Device, 1)->targetId).error
        == DeviceConnectionError::None, "The second camera did not connect.");
    auto states = fixture.states();
    const auto firstIndex = states.at(1).sources.at(0).sourceIndex;
    const auto secondIndex = states.at(2).sources.at(0).sourceIndex;

    EnvironmentVariable failure("ONEGEN_SYNTHETIC_START_FAILURE", "1");
    fixture._controller->start();
    const auto failures = fixture._controller->sourceOperationFailures();
    QCOMPARE(failures.size(), std::size_t(1));
    QCOMPARE(failures.front().sourceIndex, secondIndex);
    QCOMPARE(failures.front().sourceId, states.at(2).sources.at(0).sourceId);
    QVERIFY(waitFor([&] { return fixture.framesFor(firstIndex) >= 2; }, 30000));
    QCOMPARE(fixture.framesFor(secondIndex), 0);
    fixture._controller->stop();
    QVERIFY(fixture._controller->sourceOperationFailures().empty());
}

void OneGenSourceControllerTests::perConnectionAdmissionIsolation()
{
    if (qEnvironmentVariableIsSet("ONEGEN_TEST_ACQ_MODE"))
        QSKIP("The unwritable-mode run covers only its own refusal.");
    EnvironmentVariable devices("ONEGEN_SYNTHETIC_DEVICES", "2");
    EnvironmentVariable type("ONEGEN_SYNTHETIC_INTERFACE_TYPE", "CXP");
    Fixture fixture;
    const auto targets = fixture.discover();
    QCOMPARE(targets.result.error, DeviceConnectionError::None);
    QVERIFY2(fixture.connect(targetOfKind(targets, DeviceConnectionTargetKind::Device, 0)->targetId).error
        == DeviceConnectionError::None, "The first camera did not connect.");
    QVERIFY2(fixture.connect(targetOfKind(targets, DeviceConnectionTargetKind::Device, 1)->targetId).error
        == DeviceConnectionError::None, "The second camera did not connect.");
    const auto states = fixture.states();
    EnvironmentVariable delay("ONEGEN_SYNTHETIC_ACQUISITION_DELAY_MS", "400");
    std::future<DeviceConnectionResult> first;
    QCOMPARE(fixture.invoke([&](auto done) {
        return fixture._controller->requestSingle(states.at(1).connectionId, done);
    }, &first).error, DeviceConnectionError::None);
    std::future<DeviceConnectionResult> second;
    const auto admitted = fixture.invoke([&](auto done) {
        return fixture._controller->requestSingle(states.at(2).connectionId, done);
    }, &second);
    QVERIFY2(admitted.error == DeviceConnectionError::None,
        "One camera's operation parked another connection's admission.");
    const auto structural = fixture._controller->requestDiscover([](DeviceConnectionTargets) {});
    QCOMPARE(structural.error, DeviceConnectionError::Busy);
    QCOMPARE(first.wait_for(std::chrono::seconds(30)), std::future_status::ready);
    QCOMPARE(second.wait_for(std::chrono::seconds(30)), std::future_status::ready);
    QCOMPARE(first.get().error, DeviceConnectionError::None);
    QCOMPARE(second.get().error, DeviceConnectionError::None);
    QVERIFY(fixture.framesFor(states.at(1).sources.at(0).sourceIndex) >= 1);
    QVERIFY(fixture.framesFor(states.at(2).sources.at(0).sourceIndex) >= 1);
}

void OneGenSourceControllerTests::interfaceAndSystemParametersUseTheInterfaceConnection()
{
    if (qEnvironmentVariableIsSet("ONEGEN_TEST_ACQ_MODE"))
        QSKIP("The unwritable-mode run covers only its own refusal.");
    EnvironmentVariable devices("ONEGEN_SYNTHETIC_DEVICES", "1");
    EnvironmentVariable type("ONEGEN_SYNTHETIC_INTERFACE_TYPE", "CXP");
    Fixture fixture;
    const auto targets = fixture.discover();
    QCOMPARE(targets.result.error, DeviceConnectionError::None);
    const auto opened = fixture.connect(targetOfKind(targets, DeviceConnectionTargetKind::Interface, 0)->targetId);
    QVERIFY2(opened.error == DeviceConnectionError::None, opened.message.c_str());
    const auto interfaceConnection = opened.state->connectionId;
    const auto listed = fixture.inventory();
    QCOMPARE(listed.result.error, DeviceParameterError::None);
    const auto findParameter = [&](const std::string& scope, const std::string& name)
        -> const DeviceParameterDescriptor* {
        for (const auto& parameter : listed.parameters)
            if (parameter.target.scope == scope && parameter.target.name == name) return &parameter;
        return nullptr;
    };
    const auto* interfaceSpeed = findParameter("Interface", "InterfaceSpeed");
    QVERIFY(interfaceSpeed);
    QCOMPARE(interfaceSpeed->target.connectionId, interfaceConnection);
    QVERIFY(interfaceSpeed->categoryPath == std::vector<std::string>({"Root"}));
    QVERIFY(interfaceSpeed->representation == DeviceParameterRepresentation::Number);
    const auto* systemHeartbeat = findParameter("System/TL", "SystemHeartbeat");
    QVERIFY(systemHeartbeat);
    QCOMPARE(systemHeartbeat->target.connectionId, interfaceConnection);
    QVERIFY(systemHeartbeat->producerShared);
    QVERIFY(!interfaceSpeed->producerShared);
    QVERIFY(interfaceSpeed->value);
    QCOMPARE(std::get<std::int64_t>(*interfaceSpeed->value), std::int64_t(1000));

    const auto written = fixture.writeParameter(interfaceSpeed->target, std::int64_t(2001),
        interfaceSpeed->revision);
    QVERIFY2(written.error == DeviceParameterError::None, written.message.c_str());
    QCOMPARE(written.effect, DeviceParameterEffect::Applied);
    QVERIFY(written.descriptor && written.descriptor->value);
    QCOMPARE(std::get<std::int64_t>(*written.descriptor->value), std::int64_t(2001));
    const auto stale = fixture.writeParameter(interfaceSpeed->target, std::int64_t(2002),
        interfaceSpeed->revision);
    QCOMPARE(stale.error, DeviceParameterError::Conflict);
    QCOMPARE(stale.effect, DeviceParameterEffect::None);

    const auto systemWritten = fixture.writeParameter(systemHeartbeat->target, std::int64_t(7),
        systemHeartbeat->revision);
    QVERIFY2(systemWritten.error == DeviceParameterError::None, systemWritten.message.c_str());
    QCOMPARE(systemWritten.effect, DeviceParameterEffect::Applied);
    QVERIFY(systemWritten.descriptor && systemWritten.descriptor->value);
    QCOMPARE(std::get<std::int64_t>(*systemWritten.descriptor->value), std::int64_t(7));
    const auto systemStale = fixture.writeParameter(systemHeartbeat->target, std::int64_t(8),
        systemHeartbeat->revision);
    QCOMPARE(systemStale.error, DeviceParameterError::Conflict);

    const auto camera = fixture.connect(targetOfKind(targets, DeviceConnectionTargetKind::Device, 0)->targetId);
    QVERIFY2(camera.error == DeviceConnectionError::None, camera.message.c_str());
    const auto cameraConnection = camera.state->connectionId;
    const auto afterCamera = fixture.inventory();
    QCOMPARE(afterCamera.result.error, DeviceParameterError::None);
    for (const auto& parameter : afterCamera.parameters)
        if (parameter.target.connectionId == cameraConnection)
            QVERIFY(parameter.target.scope != "Interface" && parameter.target.scope != "System/TL");
    auto cameraInterface = *interfaceSpeed;
    cameraInterface.target.connectionId = cameraConnection;
    const auto cameraRefused = fixture.writeParameter(cameraInterface.target, std::int64_t(9), std::nullopt);
    QCOMPARE(cameraRefused.error, DeviceParameterError::Conflict);
    QVERIFY(cameraRefused.message.find("Interface connection") != std::string::npos);
    const auto systemWhileCamera = fixture.writeParameter(systemHeartbeat->target, std::int64_t(9), std::nullopt);
    QVERIFY2(systemWhileCamera.error == DeviceParameterError::None, systemWhileCamera.message.c_str());
    const auto busyInterface = fixture.writeParameter(interfaceSpeed->target, std::int64_t(2003), std::nullopt);
    QCOMPARE(busyInterface.error, DeviceParameterError::Unavailable);
    QVERIFY(busyInterface.message.find("Disconnect all cameras") != std::string::npos);
    QVERIFY2(fixture.disconnect(cameraConnection).error == DeviceConnectionError::None,
        "The camera did not disconnect.");
    const auto afterDisconnect = fixture.writeParameter(interfaceSpeed->target, std::int64_t(2004), std::nullopt);
    QVERIFY2(afterDisconnect.error == DeviceParameterError::None, afterDisconnect.message.c_str());
    QCOMPARE(afterDisconnect.effect, DeviceParameterEffect::Applied);
    QVERIFY2(fixture.disconnect(interfaceConnection).error == DeviceConnectionError::None,
        "The Interface did not disconnect.");
}

void OneGenSourceControllerTests::parameterTreeStructureAndRevisionFencing()
{
    if (qEnvironmentVariableIsSet("ONEGEN_TEST_ACQ_MODE"))
        QSKIP("The unwritable-mode run covers only its own refusal.");
    EnvironmentVariable devices("ONEGEN_SYNTHETIC_DEVICES", "1");
    EnvironmentVariable type("ONEGEN_SYNTHETIC_INTERFACE_TYPE", "CXP");
    Fixture fixture;
    const auto targets = fixture.discover();
    QCOMPARE(targets.result.error, DeviceConnectionError::None);
    const auto connected = fixture.connect(targetOfKind(targets, DeviceConnectionTargetKind::Device, 0)->targetId);
    QVERIFY2(connected.error == DeviceConnectionError::None, connected.message.c_str());
    const auto connection = connected.state->connectionId;
    const auto listed = fixture.inventory();
    QCOMPARE(listed.result.error, DeviceParameterError::None);
    const auto findParameter = [&](const std::string& scope, const std::string& name)
        -> const DeviceParameterDescriptor* {
        for (const auto& parameter : listed.parameters)
            if (parameter.target.connectionId == connection && parameter.target.scope == scope
                && parameter.target.name == name) return &parameter;
        return nullptr;
    };
    const auto* width = findParameter("RemoteDevice", "Width");
    QVERIFY(width);
    QVERIFY(width->categoryPath == std::vector<std::string>({"Root"}));
    QVERIFY(width->visibility == DeviceParameterVisibility::Primary);
    QVERIFY(width->representation == DeviceParameterRepresentation::Number);
    const auto* pixelFormat = findParameter("RemoteDevice", "PixelFormat");
    QVERIFY(pixelFormat);
    QVERIFY(pixelFormat->representation == DeviceParameterRepresentation::Choice);
    const auto* trigger = findParameter("RemoteDevice", "TriggerSoftware");
    QVERIFY(trigger);
    QVERIFY(trigger->representation == DeviceParameterRepresentation::Automatic);
    const auto* componentId = findParameter("RemoteDevice", "ComponentIDValue");
    QVERIFY(componentId);
    const auto selectedBy = std::find_if(componentId->selectorRelations.begin(),
        componentId->selectorRelations.end(), [](const auto& relation) {
            return relation.name == "ComponentSelector"
                && relation.role == DeviceParameterSelectorRole::SelectedBy;
        });
    QVERIFY(selectedBy != componentId->selectorRelations.end());
    const auto* componentSelector = findParameter("RemoteDevice", "ComponentSelector");
    QVERIFY(componentSelector);
    const auto selects = std::find_if(componentSelector->selectorRelations.begin(),
        componentSelector->selectorRelations.end(), [](const auto& relation) {
            return relation.name == "ComponentIDValue"
                && relation.role == DeviceParameterSelectorRole::Selects;
        });
    QVERIFY(selects != componentSelector->selectorRelations.end());

    const auto applied = fixture.writeParameter(width->target, std::int64_t(321), std::nullopt);
    QVERIFY2(applied.error == DeviceParameterError::None, applied.message.c_str());
    const auto stale = fixture.writeParameter(width->target, std::int64_t(322), width->revision);
    QCOMPARE(stale.error, DeviceParameterError::Conflict);
    const auto current = fixture.readParameter(width->target);
    QVERIFY2(current.error == DeviceParameterError::None, current.message.c_str());
    QVERIFY(current.descriptor && current.descriptor->value);
    QCOMPARE(std::get<std::int64_t>(*current.descriptor->value), std::int64_t(321));
    const auto fresh = fixture.writeParameter(width->target, std::int64_t(322),
        current.descriptor->revision);
    QVERIFY2(fresh.error == DeviceParameterError::None, fresh.message.c_str());
    QCOMPARE(fresh.effect, DeviceParameterEffect::Applied);
}

void OneGenSourceControllerTests::parameterInventoryReadsEachNodeOnce()
{
    if (qEnvironmentVariableIsSet("ONEGEN_TEST_ACQ_MODE"))
        QSKIP("The unwritable-mode run covers only its own refusal.");
    EnvironmentVariable devices("ONEGEN_SYNTHETIC_DEVICES", "1");
    EnvironmentVariable type("ONEGEN_SYNTHETIC_INTERFACE_TYPE", "CXP");
    Fixture fixture;
    const auto targets = fixture.discover();
    QCOMPARE(targets.result.error, DeviceConnectionError::None);
    const auto connected = fixture.connect(targetOfKind(targets, DeviceConnectionTargetKind::Device, 0)->targetId);
    QVERIFY2(connected.error == DeviceConnectionError::None, connected.message.c_str());
    const auto connection = connected.state->connectionId;
    const auto controls = syntheticControls();
    QVERIFY2(controls->validValue, "The synthetic producer test controls are unavailable.");
    controls->reset();
    std::promise<DeviceParameterChange> snapshotPromise;
    auto snapshotFuture = snapshotPromise.get_future();
    std::atomic<bool> delivered{false};
    QCOMPARE(fixture._controller->requestParameterChanges(connection, "read-count-watch",
        [&](DeviceParameterChange change) {
            if (!delivered.exchange(true)) snapshotPromise.set_value(std::move(change));
        }).error, DeviceParameterError::None);
    QCOMPARE(snapshotFuture.wait_for(std::chrono::seconds(30)), std::future_status::ready);
    const auto snapshot = snapshotFuture.get();
    QCOMPARE(snapshot.kind, DeviceParameterChangeKind::Snapshot);
    QVERIFY(!snapshot.resync);

    // Handle tags: 4 RemoteDevice, 3 DataStream, 2 Device. Each node's value register is read once.
    const std::vector<std::uint32_t> tags{4, 3, 2};
    const std::vector<std::uint64_t> addresses{4096, 4100, 4104, 4352, 4112, 4116, 4364};
    const std::vector<std::uint64_t> typedValueAddresses{4096, 4100, 4104, 4112, 4116, 4364};
    for (const auto tag : tags) {
        for (const auto address : addresses) {
            QVERIFY2(controls->readCount(tag, address) <= 1,
                qPrintable(QStringLiteral("tag %1 address %2 was read %3 times")
                    .arg(tag).arg(address).arg(controls->readCount(tag, address))));
        }
        for (const auto address : typedValueAddresses)
            QCOMPARE(controls->readCount(tag, address), std::uint64_t(1));
        QVERIFY(controls->totalReads(tag) >= typedValueAddresses.size());
        QVERIFY(controls->totalReads(tag) <= addresses.size());
    }
    QCOMPARE(controls->totalReads(1), std::uint64_t(0));
    QCOMPARE(controls->totalReads(0), std::uint64_t(0));

    const std::vector<std::string> scopes{"RemoteDevice", "DataStream:0:1", "Device"};
    const std::vector<std::string> names{"Width", "Height", "PixelFormat", "TriggerSoftware",
        "ComponentSelector", "ComponentIDValue", "AcquisitionMode"};
    QCOMPARE(snapshot.descriptors.size(), scopes.size() * names.size());
    std::size_t index = 0;
    std::uint64_t previousRevision = 0;
    for (const auto& scope : scopes) {
        for (const auto& name : names) {
            const auto& descriptor = snapshot.descriptors.at(index++);
            QCOMPARE(descriptor.target.connectionId, connection);
            QCOMPARE(descriptor.target.scope, scope);
            QCOMPARE(descriptor.target.name, name);
            QVERIFY(descriptor.revision > previousRevision);
            previousRevision = descriptor.revision;
            QVERIFY(descriptor.categoryPath == std::vector<std::string>({"Root"}));
            QCOMPARE(descriptor.visibility, DeviceParameterVisibility::Primary);
        }
    }
    const auto find = [&](const std::string& scope, const std::string& name)
        -> const DeviceParameterDescriptor* {
        for (const auto& candidate : snapshot.descriptors)
            if (candidate.target.scope == scope && candidate.target.name == name) return &candidate;
        return nullptr;
    };
    for (const auto& scope : scopes) {
        const auto* width = find(scope, "Width");
        QVERIFY(width);
        QCOMPARE(width->kind, DeviceParameterKind::Integer);
        QVERIFY(width->value && std::get<std::int64_t>(*width->value) == 64);
        const auto* height = find(scope, "Height");
        QVERIFY(height && height->value && std::get<std::int64_t>(*height->value) == 4);
        const auto* pixelFormat = find(scope, "PixelFormat");
        QVERIFY(pixelFormat && pixelFormat->value
            && std::get<std::string>(*pixelFormat->value) == "Mono8");
        const auto* trigger = find(scope, "TriggerSoftware");
        QVERIFY(trigger);
        QCOMPARE(trigger->kind, DeviceParameterKind::Command);
        QVERIFY(!trigger->value);
        const auto* selector = find(scope, "ComponentSelector");
        QVERIFY(selector && selector->value
            && std::get<std::string>(*selector->value) == "Intensity");
        QVERIFY((selector->selectorRelations == std::vector<DeviceParameterSelectorRelation>{
            {"ComponentIDValue", DeviceParameterSelectorRole::Selects}}));
        const auto* componentId = find(scope, "ComponentIDValue");
        QVERIFY(componentId && componentId->value
            && std::get<std::int64_t>(*componentId->value) == 7);
        QVERIFY((componentId->target.selectors == std::vector<DeviceParameterSelector>{
            {"ComponentSelector", std::string("Intensity")}}));
        QVERIFY((componentId->selectorRelations == std::vector<DeviceParameterSelectorRelation>{
            {"ComponentSelector", DeviceParameterSelectorRole::SelectedBy}}));
        const auto* mode = find(scope, "AcquisitionMode");
        QVERIFY(mode && mode->value && std::get<std::string>(*mode->value) == "Continuous");
    }
    std::promise<DeviceParameterResult> released;
    auto releasedFuture = released.get_future();
    QCOMPARE(fixture._controller->releaseParameterChanges(connection, "read-count-watch",
        [&](DeviceParameterResult result) { released.set_value(std::move(result)); }).error,
        DeviceParameterError::None);
    QCOMPARE(releasedFuture.wait_for(std::chrono::seconds(30)), std::future_status::ready);
}

void OneGenSourceControllerTests::cancelledInventoryDoesNotPublishAndSelectionRecovers()
{
    if (qEnvironmentVariableIsSet("ONEGEN_TEST_ACQ_MODE"))
        QSKIP("The unwritable-mode run covers only its own refusal.");
    EnvironmentVariable devices("ONEGEN_SYNTHETIC_DEVICES", "2");
    EnvironmentVariable type("ONEGEN_SYNTHETIC_INTERFACE_TYPE", "CXP");
    Fixture fixture;
    const auto targets = fixture.discover();
    QCOMPARE(targets.result.error, DeviceConnectionError::None);
    const auto first = fixture.connect(targetOfKind(targets, DeviceConnectionTargetKind::Device, 0)->targetId);
    QVERIFY2(first.error == DeviceConnectionError::None, first.message.c_str());
    const auto second = fixture.connect(targetOfKind(targets, DeviceConnectionTargetKind::Device, 1)->targetId);
    QVERIFY2(second.error == DeviceConnectionError::None, second.message.c_str());
    const std::string firstConnection = first.state->connectionId;
    const std::string secondConnection = second.state->connectionId;
    const auto controls = syntheticControls();
    QVERIFY2(controls->validValue, "The synthetic producer test controls are unavailable.");
    controls->reset();
    controls->block(4, 4096);

    std::mutex firstMutex;
    std::vector<DeviceParameterChange> firstChanges;
    QCOMPARE(fixture._controller->requestParameterChanges(firstConnection, "cancel-watch",
        [&](DeviceParameterChange change) {
            std::lock_guard lock(firstMutex);
            firstChanges.push_back(std::move(change));
        }).error, DeviceParameterError::None);
    QVERIFY(controls->waitBlocked(5000));

    std::promise<DeviceParameterResult> releasePromise;
    auto releaseFuture = releasePromise.get_future();
    std::thread releaseThread([&] {
        releasePromise.set_value(fixture._controller->releaseParameterChanges(
            firstConnection, "cancel-watch", [](DeviceParameterResult) {}));
    });
    const auto cleanup = QScopeGuard([&] {
        controls->release();
        if (releaseThread.joinable()) releaseThread.join();
        controls->reset();
    });
    bool removed = false;
    {
        std::unique_lock lock(fixture._controller->parameter_watch_mutex_);
        removed = fixture._controller->parameter_watch_condition_.wait_for(lock, std::chrono::seconds(5),
            [&] {
                return fixture._controller->parameter_watches_.find(firstConnection + "/cancel-watch")
                    == fixture._controller->parameter_watches_.end();
            });
    }
    QVERIFY2(removed, "The cancellation request was not observed.");
    controls->release();
    releaseThread.join();
    QCOMPARE(releaseFuture.wait_for(std::chrono::seconds(5)), std::future_status::ready);
    QCOMPARE(releaseFuture.get().error, DeviceParameterError::None);

    // Only the blocked node was read; no later node ran and the cancelled snapshot published nothing.
    QCOMPARE(controls->totalReads(4), std::uint64_t(1));
    QCOMPARE(controls->readCount(4, 4096), std::uint64_t(1));
    QCOMPARE(controls->totalReads(3), std::uint64_t(0));
    QCOMPARE(controls->totalReads(2), std::uint64_t(0));
    {
        std::lock_guard lock(firstMutex);
        QVERIFY(firstChanges.empty());
    }
    QVERIFY(!fixture._controller->externalBusy());

    std::mutex secondMutex;
    std::condition_variable secondCondition;
    DeviceParameterChange secondSnapshot;
    bool haveSecondSnapshot = false;
    QCOMPARE(fixture._controller->requestParameterChanges(secondConnection, "next-watch",
        [&](DeviceParameterChange change) {
            std::lock_guard lock(secondMutex);
            if (change.kind != DeviceParameterChangeKind::Snapshot) return;
            secondSnapshot = std::move(change);
            haveSecondSnapshot = true;
            secondCondition.notify_all();
        }).error, DeviceParameterError::None);
    {
        std::unique_lock lock(secondMutex);
        QVERIFY(secondCondition.wait_for(lock, std::chrono::seconds(30), [&] {
            return haveSecondSnapshot;
        }));
    }
    QCOMPARE(secondSnapshot.connectionId, secondConnection);
    QVERIFY(!secondSnapshot.descriptors.empty());
    bool foundWidth = false;
    for (const auto& descriptor : secondSnapshot.descriptors) {
        QCOMPARE(descriptor.target.connectionId, secondConnection);
        if (descriptor.target.scope == "RemoteDevice" && descriptor.target.name == "Width") {
            foundWidth = true;
            QVERIFY(descriptor.value && std::get<std::int64_t>(*descriptor.value) == 64);
        }
    }
    QVERIFY(foundWidth);
    {
        std::lock_guard lock(firstMutex);
        QVERIFY(firstChanges.empty());
    }
    std::promise<DeviceParameterResult> secondRelease;
    auto secondReleaseFuture = secondRelease.get_future();
    QCOMPARE(fixture._controller->releaseParameterChanges(secondConnection, "next-watch",
        [&](DeviceParameterResult result) { secondRelease.set_value(std::move(result)); }).error,
        DeviceParameterError::None);
    QCOMPARE(secondReleaseFuture.wait_for(std::chrono::seconds(30)), std::future_status::ready);
    QCOMPARE(secondReleaseFuture.get().error, DeviceParameterError::None);
}

void OneGenSourceControllerTests::parameterChangeNotificationsResyncOnOverflow()
{
    if (qEnvironmentVariableIsSet("ONEGEN_TEST_ACQ_MODE"))
        QSKIP("The unwritable-mode run covers only its own refusal.");
    EnvironmentVariable devices("ONEGEN_SYNTHETIC_DEVICES", "1");
    EnvironmentVariable type("ONEGEN_SYNTHETIC_INTERFACE_TYPE", "CXP");
    EnvironmentVariable queueLimit("ONEGEN_PARAMETER_CHANGE_QUEUE_LIMIT", "2");
    Fixture fixture;
    const auto targets = fixture.discover();
    QCOMPARE(targets.result.error, DeviceConnectionError::None);
    const auto connected = fixture.connect(targetOfKind(targets, DeviceConnectionTargetKind::Device, 0)->targetId);
    QVERIFY2(connected.error == DeviceConnectionError::None, connected.message.c_str());
    const auto connection = connected.state->connectionId;
    std::mutex changesMutex;
    std::mutex gateMutex;
    std::vector<DeviceParameterChange> changes;
    const auto collect = [&](DeviceParameterChange change) {
        std::lock_guard gate(gateMutex);
        std::lock_guard lock(changesMutex);
        changes.push_back(std::move(change));
    };
    QCOMPARE(fixture._controller->requestParameterChanges(connection, "test-watch", collect).error,
        DeviceParameterError::None);
    QVERIFY(waitFor([&] {
        std::lock_guard lock(changesMutex);
        return !changes.empty();
    }, 30000));
    {
        std::lock_guard lock(changesMutex);
        QVERIFY(changes.front().kind == DeviceParameterChangeKind::Snapshot);
        QCOMPARE(changes.front().sequence, std::uint64_t(1));
        QVERIFY(!changes.front().descriptors.empty());
        QVERIFY(!changes.front().descriptors.front().categoryPath.empty());
        changes.clear();
    }

    const auto listed = fixture.inventory();
    QCOMPARE(listed.result.error, DeviceParameterError::None);
    const auto width = std::find_if(listed.parameters.begin(), listed.parameters.end(),
        [&](const auto& parameter) {
            return parameter.target.connectionId == connection
                && parameter.target.scope == "RemoteDevice"
                && parameter.target.name == "Width";
        });
    QVERIFY(width != listed.parameters.end());
    const auto written = fixture.writeParameter(width->target, std::int64_t(100), std::nullopt);
    QVERIFY2(written.error == DeviceParameterError::None, written.message.c_str());
    QVERIFY(waitFor([&] {
        std::lock_guard lock(changesMutex);
        return !changes.empty();
    }, 30000));
    {
        std::lock_guard lock(changesMutex);
        QVERIFY(changes.front().kind == DeviceParameterChangeKind::Delta);
        QCOMPARE(changes.front().sequence, std::uint64_t(2));
        QCOMPARE(changes.front().descriptors.size(), std::size_t(1));
        QVERIFY(changes.front().descriptors.front().revision > width->revision);
        changes.clear();
    }

    {
        std::unique_lock gate(gateMutex);
        for (int step = 0; step < 4; ++step) {
            const auto applied = fixture.writeParameter(width->target,
                std::int64_t(200 + step), std::nullopt);
            QVERIFY2(applied.error == DeviceParameterError::None, applied.message.c_str());
        }
    }
    QVERIFY(waitFor([&] {
        std::lock_guard lock(changesMutex);
        return std::any_of(changes.begin(), changes.end(),
            [](const auto& change) { return change.resync; });
    }, 30000));
    {
        std::lock_guard lock(changesMutex);
        std::uint64_t previousSequence = 2;
        bool sawResync = false;
        for (const auto& change : changes) {
            QVERIFY(change.sequence > previousSequence);
            previousSequence = change.sequence;
            if (!change.resync) continue;
            sawResync = true;
            QVERIFY(change.kind == DeviceParameterChangeKind::Snapshot);
            QVERIFY(!change.overflowReason.empty());
        }
        QVERIFY(sawResync);
        changes.clear();
    }

    std::promise<DeviceParameterResult> released;
    auto releasedFuture = released.get_future();
    QCOMPARE(fixture._controller->releaseParameterChanges(connection, "test-watch",
        [&released](DeviceParameterResult result) { released.set_value(std::move(result)); }).error,
        DeviceParameterError::None);
    QCOMPARE(releasedFuture.wait_for(std::chrono::seconds(30)), std::future_status::ready);
    QCOMPARE(releasedFuture.get().error, DeviceParameterError::None);
    QCOMPARE(fixture.writeParameter(width->target, std::int64_t(300), std::nullopt).error,
        DeviceParameterError::None);
    QTest::qWait(100);
    QCoreApplication::processEvents();
    {
        std::lock_guard lock(changesMutex);
        QVERIFY(changes.empty());
    }
}

void OneGenSourceControllerTests::concurrentParameterRequestsAreRefused()
{
    if (qEnvironmentVariableIsSet("ONEGEN_TEST_ACQ_MODE"))
        QSKIP("The unwritable-mode run covers only its own refusal.");
    EnvironmentVariable devices("ONEGEN_SYNTHETIC_DEVICES", "1");
    EnvironmentVariable type("ONEGEN_SYNTHETIC_INTERFACE_TYPE", "CXP");
    EnvironmentVariable delay("ONEGEN_SYNTHETIC_PARAMETER_DELAY_MS", "100");
    Fixture fixture;
    const auto targets = fixture.discover();
    QCOMPARE(targets.result.error, DeviceConnectionError::None);
    const auto connected = fixture.connect(targetOfKind(targets, DeviceConnectionTargetKind::Device, 0)->targetId);
    QVERIFY2(connected.error == DeviceConnectionError::None, connected.message.c_str());

    auto firstPromise = std::make_shared<std::promise<DeviceParameterInventory>>();
    auto firstFuture = firstPromise->get_future();
    const auto first = fixture._controller->requestParameters(
        [firstPromise](DeviceParameterInventory value) { firstPromise->set_value(std::move(value)); });
    QCOMPARE(first.error, DeviceParameterError::None);
    const auto second = fixture._controller->requestParameters([](DeviceParameterInventory) {});
    QCOMPARE(second.error, DeviceParameterError::Busy);
    const auto structural = fixture._controller->requestDiscover([](DeviceConnectionTargets) {});
    QCOMPARE(structural.error, DeviceConnectionError::Busy);
    QCOMPARE(firstFuture.wait_for(std::chrono::seconds(60)), std::future_status::ready);
    QCOMPARE(firstFuture.get().result.error, DeviceParameterError::None);

    auto thirdPromise = std::make_shared<std::promise<DeviceParameterInventory>>();
    auto thirdFuture = thirdPromise->get_future();
    const auto third = fixture._controller->requestParameters(
        [thirdPromise](DeviceParameterInventory value) { thirdPromise->set_value(std::move(value)); });
    QCOMPARE(third.error, DeviceParameterError::None);
    QCOMPARE(thirdFuture.wait_for(std::chrono::seconds(60)), std::future_status::ready);
    QCOMPARE(thirdFuture.get().result.error, DeviceParameterError::None);
}

void OneGenSourceControllerTests::parameterQueryCapabilityAndAdmission()
{
    if (qEnvironmentVariableIsSet("ONEGEN_TEST_ACQ_MODE"))
        QSKIP("The unwritable-mode run covers only its own refusal.");
    using Error = DeviceParameterError;
    using Effect = DeviceParameterEffect;
    Fixture fixture;
    auto* controller = fixture._controller.get();
    QVERIFY(qobject_cast<IDeviceParameterQuery*>(controller) != nullptr);
    QVERIFY(qobject_cast<IDeviceParameterControl*>(controller) != nullptr);
    QVERIFY(qobject_cast<IDeviceParameterBatch*>(controller) == nullptr);
    QVERIFY(qobject_cast<IDeviceEventSource*>(controller) == nullptr);
    QVERIFY(qobject_cast<IDeviceStructuredValue*>(controller) == nullptr);

    DeviceCapabilityCatalog catalog;
    DeviceCapabilityCatalogError error;
    QVERIFY(discoverDeviceCapabilities(nullptr, controller, "connection", 1, {}, &catalog, &error));
    const auto* descriptor = catalog.find(DeviceCapabilityKeys::ParameterQuery);
    QVERIFY(descriptor != nullptr);
    QVERIFY(descriptor->available);
    QCOMPARE(descriptor->major, std::uint16_t{1});
    QCOMPARE(descriptor->minor, std::uint16_t{0});
    QCOMPARE(descriptor->dependencies.size(), std::size_t{1});
    QCOMPARE(descriptor->dependencies.front().key, std::string(DeviceCapabilityKeys::Parameters));
    QCOMPARE(descriptor->dependencies.front().major, std::uint16_t{1});
    QVERIFY(catalog.check(DeviceCapabilityKeys::ParameterQuery, 1).available());
    QCOMPARE(catalog.check(DeviceCapabilityKeys::ParameterBatch, 1).status,
        DeviceCapabilityStatus::Absent);
    QCOMPARE(catalog.check(DeviceCapabilityKeys::Events, 1).status,
        DeviceCapabilityStatus::Absent);
    QCOMPARE(catalog.check(DeviceCapabilityKeys::StructuredValues, 1).status,
        DeviceCapabilityStatus::Absent);

    int completions = 0;
    const auto done = [&](DeviceParameterQueryPage) { ++completions; };
    const DeviceParameterQueryFilter valid{"id", "RemoteDevice", ""};
    const auto noCompletion = controller->requestParameterPage(valid, std::nullopt, {});
    QCOMPARE(noCompletion.error, Error::InvalidArgument);
    QCOMPARE(noCompletion.effect, Effect::None);
    QVERIFY(!noCompletion.descriptor);
    QCOMPARE(controller->requestParameterPage({"", "RemoteDevice", ""}, std::nullopt, done).error,
        Error::InvalidArgument);
    QCOMPARE(controller->requestParameterPage({"id", "", "Width"}, std::nullopt, done).error,
        Error::InvalidArgument);
    QCOMPARE(controller->requestParameterPage(
        {"id", "RemoteDevice", std::string(deviceParameterQueryNameLimit + 1, 'a')},
        std::nullopt, done).error, Error::InvalidArgument);
    QCOMPARE(controller->requestParameterPage(
        {"id", std::string(deviceParameterQueryScopeLimit + 1, 'a'), ""},
        std::nullopt, done).error, Error::InvalidArgument);
    QCOMPARE(controller->requestParameterPage({std::string("id\0x", 4), "RemoteDevice", ""},
        std::nullopt, done).error, Error::InvalidArgument);
    DeviceParameterQueryContinuation continuation;
    continuation.filter = valid;
    continuation.revision = 1;
    continuation.nextOffset = 1;
    const auto mismatched = controller->requestParameterPage(
        {"id", "Device", ""}, continuation, done);
    QCOMPARE(mismatched.error, Error::InvalidArgument);
    QCOMPARE(mismatched.effect, Effect::None);
    QVERIFY(!mismatched.descriptor);
    auto zeroRevision = continuation;
    zeroRevision.revision = 0;
    QCOMPARE(controller->requestParameterPage(valid, zeroRevision, done).error,
        Error::InvalidArgument);
    auto zeroOffset = continuation;
    zeroOffset.nextOffset = 0;
    QCOMPARE(controller->requestParameterPage(valid, zeroOffset, done).error,
        Error::InvalidArgument);
    const auto disconnected = controller->requestParameterPage(valid, std::nullopt, done);
    QCOMPARE(disconnected.error, Error::Disconnected);
    QCOMPARE(disconnected.effect, Effect::None);
    QVERIFY(!disconnected.descriptor);
    QCOMPARE(completions, 0);
}

void OneGenSourceControllerTests::parameterQueryScopesSelectorsAndNoEffects()
{
    if (qEnvironmentVariableIsSet("ONEGEN_TEST_ACQ_MODE"))
        QSKIP("The unwritable-mode run covers only its own refusal.");
    using Error = DeviceParameterError;
    using Effect = DeviceParameterEffect;
    EnvironmentVariable devices("ONEGEN_SYNTHETIC_DEVICES", "1");
    EnvironmentVariable type("ONEGEN_SYNTHETIC_INTERFACE_TYPE", "CXP");
    Fixture fixture;
    const auto targets = fixture.discover();
    QCOMPARE(targets.result.error, DeviceConnectionError::None);
    const auto connected = fixture.connect(
        targetOfKind(targets, DeviceConnectionTargetKind::Device, 0)->targetId);
    QVERIFY2(connected.error == DeviceConnectionError::None, connected.message.c_str());
    const auto connection = connected.state->connectionId;
    const auto listed = fixture.inventory();
    QCOMPARE(listed.result.error, Error::None);

    std::vector<DeviceParameterDescriptor> expectedRemote;
    for (const auto& parameter : listed.parameters)
        if (parameter.target.connectionId == connection
            && parameter.target.scope == "RemoteDevice") expectedRemote.push_back(parameter);
    QVERIFY(!expectedRemote.empty());
    const auto controls = syntheticControls();
    QVERIFY2(controls->validValue, "The synthetic producer test controls are unavailable.");
    controls->reset();

    const DeviceParameterQueryFilter remoteFilter{connection, "RemoteDevice", ""};
    const auto remotePage = fixture.queryPage(remoteFilter);
    QCOMPARE(remotePage.result.error, Error::None);
    QCOMPARE(remotePage.result.effect, Effect::None);
    QVERIFY(!remotePage.result.descriptor);
    QCOMPARE(remotePage.connectionId, connection);
    QVERIFY(remotePage.revision > 0);
    QCOMPARE(remotePage.offset, std::uint64_t{0});
    QVERIFY(!remotePage.continuation);
    QCOMPARE(remotePage.parameters.size(), expectedRemote.size());
    for (std::size_t index = 0; index < expectedRemote.size(); ++index) {
        const auto& actual = remotePage.parameters[index];
        const auto& expected = expectedRemote[index];
        QCOMPARE(actual.target.connectionId, connection);
        QCOMPARE(actual.target.scope, expected.target.scope);
        QCOMPARE(actual.target.name, expected.target.name);
        QCOMPARE(actual.revision, expected.revision);
        QVERIFY(sameDescriptorFields(actual, expected));
    }
    QCOMPARE(controls->totalReads(3), std::uint64_t{0});
    QCOMPARE(controls->totalReads(2), std::uint64_t{0});
    QVERIFY(controls->totalReads(4) > 0);
    const auto* componentId = findDescriptor(remotePage.parameters, "RemoteDevice",
        "ComponentIDValue");
    const auto* componentSelector = findDescriptor(remotePage.parameters, "RemoteDevice",
        "ComponentSelector");
    const auto* width = findDescriptor(remotePage.parameters, "RemoteDevice", "Width");
    QVERIFY(componentId && componentSelector && width);
    QVERIFY(!componentId->target.selectors.empty());
    QCOMPARE(componentId->target.selectors.front().name, std::string("ComponentSelector"));
    QVERIFY(std::holds_alternative<std::string>(componentId->target.selectors.front().value));
    QCOMPARE(std::get<std::string>(componentId->target.selectors.front().value),
        std::string("Intensity"));
    QVERIFY(!componentSelector->selectorRelations.empty());

    const auto named = fixture.queryPage({connection, "RemoteDevice", "Width"});
    QCOMPARE(named.result.error, Error::None);
    QCOMPARE(named.parameters.size(), std::size_t{1});
    QCOMPARE(named.connectionId, connection);
    QCOMPARE(named.parameters.front().target.name, std::string("Width"));
    QCOMPARE(named.parameters.front().revision, width->revision);
    QVERIFY(sameDescriptorFields(named.parameters.front(), *width));
    QVERIFY(!named.continuation);

    // The existing scalar read control observes the same unchanged descriptor.
    const auto read = fixture.readParameter(width->target);
    QCOMPARE(read.error, Error::None);
    QVERIFY(read.descriptor);
    QCOMPARE(read.descriptor->revision, width->revision);
    QVERIFY(read.descriptor->value && std::get<std::int64_t>(*read.descriptor->value) == 64);

    // Exact case and wildcard text are mismatches, never patterns.
    controls->reset();
    const auto wrongCaseName = fixture.queryPage({connection, "RemoteDevice", "width"});
    QCOMPARE(wrongCaseName.result.error, Error::None);
    QVERIFY(wrongCaseName.parameters.empty());
    QVERIFY(!wrongCaseName.continuation);
    QCOMPARE(wrongCaseName.revision, remotePage.revision);
    QVERIFY(controls->totalReads(4) > 0);
    const auto wildcardName = fixture.queryPage({connection, "RemoteDevice", "*"});
    QCOMPARE(wildcardName.result.error, Error::None);
    QVERIFY(wildcardName.parameters.empty());
    QVERIFY(!wildcardName.continuation);

    const auto expectEmptyWithoutReads = [&](const DeviceParameterQueryFilter& filter) {
        controls->reset();
        const auto page = fixture.queryPage(filter);
        QCOMPARE(page.result.error, Error::None);
        QCOMPARE(page.result.effect, Effect::None);
        QVERIFY(!page.result.descriptor);
        QVERIFY(page.parameters.empty());
        QVERIFY(!page.continuation);
        QCOMPARE(page.connectionId, connection);
        QVERIFY(page.revision > 0);
        for (std::uint32_t tag = 0; tag <= 4; ++tag)
            QCOMPARE(controls->totalReads(tag), std::uint64_t{0});
    };
    expectEmptyWithoutReads({connection, "remotedevice", ""});
    expectEmptyWithoutReads({connection, "Remote*", ""});
    expectEmptyWithoutReads({connection, "Interface", ""});
    expectEmptyWithoutReads({connection, "RemoteDevice:", ""});

    // Queries do not mutate selectors, acquisition, connections or frame delivery.
    const auto selectorRead = fixture.readParameter(componentSelector->target);
    QCOMPARE(selectorRead.error, Error::None);
    QVERIFY(selectorRead.descriptor && selectorRead.descriptor->value);
    QCOMPARE(std::get<std::string>(*selectorRead.descriptor->value), std::string("Intensity"));
    QCOMPARE(fixture.frames(), 0);
    const auto states = fixture.states();
    const auto cameraState = std::find_if(states.begin(), states.end(),
        [&](const auto& state) { return state.connectionId == connection; });
    QVERIFY(cameraState != states.end());
    QVERIFY(cameraState->connected);
    QVERIFY(!cameraState->live);
}

void OneGenSourceControllerTests::parameterQueryMultipleCamerasAndInterface()
{
    if (qEnvironmentVariableIsSet("ONEGEN_TEST_ACQ_MODE"))
        QSKIP("The unwritable-mode run covers only its own refusal.");
    using Error = DeviceParameterError;
    using Effect = DeviceParameterEffect;
    EnvironmentVariable devices("ONEGEN_SYNTHETIC_DEVICES", "2");
    EnvironmentVariable type("ONEGEN_SYNTHETIC_INTERFACE_TYPE", "CXP");
    Fixture fixture;
    const auto targets = fixture.discover();
    QCOMPARE(targets.result.error, DeviceConnectionError::None);
    const auto firstDevice = targetOfKind(targets, DeviceConnectionTargetKind::Device, 0);
    const auto secondDevice = targetOfKind(targets, DeviceConnectionTargetKind::Device, 1);
    QVERIFY(firstDevice && secondDevice);
    const auto first = fixture.connect(firstDevice->targetId);
    QVERIFY2(first.error == DeviceConnectionError::None, first.message.c_str());
    const auto second = fixture.connect(secondDevice->targetId);
    QVERIFY2(second.error == DeviceConnectionError::None, second.message.c_str());
    const auto firstConnection = first.state->connectionId;
    const auto secondConnection = second.state->connectionId;
    QVERIFY(firstConnection != secondConnection);
    const auto states = fixture.states();
    std::string interfaceConnection;
    for (const auto& state : states)
        if (state.kind == DeviceConnectionTargetKind::Interface) interfaceConnection = state.connectionId;
    QVERIFY(!interfaceConnection.empty());

    const auto firstWidth = fixture.queryPage({firstConnection, "RemoteDevice", "Width"});
    const auto secondWidth = fixture.queryPage({secondConnection, "RemoteDevice", "Width"});
    QCOMPARE(firstWidth.result.error, Error::None);
    QCOMPARE(secondWidth.result.error, Error::None);
    QCOMPARE(firstWidth.parameters.size(), std::size_t{1});
    QCOMPARE(secondWidth.parameters.size(), std::size_t{1});
    QCOMPARE(firstWidth.parameters.front().target.connectionId, firstConnection);
    QCOMPARE(secondWidth.parameters.front().target.connectionId, secondConnection);
    QVERIFY(firstWidth.parameters.front().value
        && std::get<std::int64_t>(*firstWidth.parameters.front().value) == 64);
    QVERIFY(secondWidth.parameters.front().value
        && std::get<std::int64_t>(*secondWidth.parameters.front().value) == 64);

    const auto written = fixture.writeParameter(firstWidth.parameters.front().target,
        std::int64_t{111}, std::nullopt);
    QVERIFY2(written.error == Error::None, written.message.c_str());
    const auto firstAfter = fixture.queryPage({firstConnection, "RemoteDevice", "Width"});
    const auto secondAfter = fixture.queryPage({secondConnection, "RemoteDevice", "Width"});
    QVERIFY(firstAfter.parameters.front().value
        && std::get<std::int64_t>(*firstAfter.parameters.front().value) == 111);
    QVERIFY(secondAfter.parameters.front().value
        && std::get<std::int64_t>(*secondAfter.parameters.front().value) == 64);

    const auto controls = syntheticControls();
    QVERIFY2(controls->validValue, "The synthetic producer test controls are unavailable.");
    controls->reset();
    const auto interfacePage = fixture.queryPage({interfaceConnection, "Interface", ""});
    QCOMPARE(interfacePage.result.error, Error::None);
    QCOMPARE(interfacePage.parameters.size(), std::size_t{2});
    QCOMPARE(interfacePage.parameters.at(0).target.name, std::string("InterfaceSpeed"));
    QCOMPARE(interfacePage.parameters.at(1).target.name, std::string("InterfaceType"));
    for (const auto& parameter : interfacePage.parameters) {
        QCOMPARE(parameter.target.connectionId, interfaceConnection);
        QCOMPARE(parameter.target.scope, std::string("Interface"));
        QVERIFY(!parameter.producerShared);
    }
    QVERIFY(controls->readCount(4, 8192) > 0);
    QVERIFY(controls->readCount(4, 8196) > 0);
    QCOMPARE(controls->totalReads(0), std::uint64_t{0});
    QCOMPARE(controls->readCount(4, 4096), std::uint64_t{0});

    controls->reset();
    const auto systemPage = fixture.queryPage({interfaceConnection, "System/TL", "SystemHeartbeat"});
    QCOMPARE(systemPage.result.error, Error::None);
    QCOMPARE(systemPage.parameters.size(), std::size_t{1});
    const auto& heartbeat = systemPage.parameters.front();
    QCOMPARE(heartbeat.target.connectionId, interfaceConnection);
    QCOMPARE(heartbeat.target.scope, std::string("System/TL"));
    QCOMPARE(heartbeat.target.name, std::string("SystemHeartbeat"));
    QVERIFY(heartbeat.producerShared);
    QVERIFY(controls->totalReads(0) > 0);
    QCOMPARE(controls->readCount(4, 8192), std::uint64_t{0});
    QVERIFY(controls->readCount(0, 9216) > 0);

    controls->reset();
    const auto unsupported = fixture.queryPage({interfaceConnection, "RemoteDevice", ""});
    QCOMPARE(unsupported.result.error, Error::None);
    QVERIFY(unsupported.parameters.empty());
    QVERIFY(!unsupported.continuation);
    for (std::uint32_t tag = 0; tag <= 4; ++tag)
        QCOMPARE(controls->totalReads(tag), std::uint64_t{0});
    controls->reset();
    const auto cameraInterface = fixture.queryPage({firstConnection, "Interface", ""});
    QCOMPARE(cameraInterface.result.error, Error::None);
    QVERIFY(cameraInterface.parameters.empty());
    for (std::uint32_t tag = 0; tag <= 4; ++tag)
        QCOMPARE(controls->totalReads(tag), std::uint64_t{0});

    int rejectedCallbacks = 0;
    const auto reject = [&](const std::string& id) {
        return fixture._controller->requestParameterPage({id, "RemoteDevice", ""}, std::nullopt,
            [&](DeviceParameterQueryPage) { ++rejectedCallbacks; });
    };
    const auto wrongConnection = reject(firstConnection + "-stale");
    QCOMPARE(wrongConnection.error, Error::Conflict);
    QCOMPARE(wrongConnection.effect, Effect::None);
    QVERIFY(!wrongConnection.descriptor);
    QCOMPARE(rejectedCallbacks, 0);

    QVERIFY2(fixture.disconnect(firstConnection).error == DeviceConnectionError::None,
        "The first camera did not disconnect.");
    QCOMPARE(reject(firstConnection).error, Error::Conflict);
    const auto secondStill = fixture.queryPage({secondConnection, "RemoteDevice", "Width"});
    QCOMPARE(secondStill.result.error, Error::None);
    QVERIFY(secondStill.parameters.front().value
        && std::get<std::int64_t>(*secondStill.parameters.front().value) == 64);
    QVERIFY2(fixture.disconnect(secondConnection).error == DeviceConnectionError::None,
        "The second camera did not disconnect.");
    QCOMPARE(reject(secondConnection).error, Error::Disconnected);
    QCOMPARE(reject(interfaceConnection).error, Error::Disconnected);

    const auto reconnected = fixture.connect(firstDevice->targetId);
    QVERIFY2(reconnected.error == DeviceConnectionError::None, reconnected.message.c_str());
    const auto newConnection = reconnected.state->connectionId;
    QVERIFY(newConnection != firstConnection);
    QCOMPARE(reject(firstConnection).error, Error::Conflict);
    QCOMPARE(reject(secondConnection).error, Error::Conflict);
    QCOMPARE(rejectedCallbacks, 0);
    const auto fresh = fixture.queryPage({newConnection, "RemoteDevice", "Width"});
    QCOMPARE(fresh.result.error, Error::None);
    QCOMPARE(fresh.connectionId, newConnection);
    QCOMPARE(fresh.parameters.size(), std::size_t{1});
    QVERIFY(fresh.revision > 0);
}

void OneGenSourceControllerTests::parameterQueryPaginationValueAndSelectorChanges()
{
    if (qEnvironmentVariableIsSet("ONEGEN_TEST_ACQ_MODE"))
        QSKIP("The unwritable-mode run covers only its own refusal.");
    using Error = DeviceParameterError;
    using Effect = DeviceParameterEffect;
    EnvironmentVariable devices("ONEGEN_SYNTHETIC_DEVICES", "1");
    EnvironmentVariable type("ONEGEN_SYNTHETIC_INTERFACE_TYPE", "CXP");
    EnvironmentVariable extras("ONEGEN_SYNTHETIC_EXTRA_FEATURES", "140");
    Fixture fixture;
    const auto targets = fixture.discover();
    QCOMPARE(targets.result.error, DeviceConnectionError::None);
    const auto connected = fixture.connect(
        targetOfKind(targets, DeviceConnectionTargetKind::Device, 0)->targetId);
    QVERIFY2(connected.error == DeviceConnectionError::None, connected.message.c_str());
    const auto connection = connected.state->connectionId;
    const auto listed = fixture.inventory();
    QCOMPARE(listed.result.error, Error::None);
    std::vector<DeviceParameterDescriptor> expected;
    for (const auto& parameter : listed.parameters)
        if (parameter.target.connectionId == connection
            && parameter.target.scope == "RemoteDevice") expected.push_back(parameter);
    QCOMPARE(expected.size(), std::size_t{147});

    const auto controls = syntheticControls();
    QVERIFY2(controls->validValue, "The synthetic producer test controls are unavailable.");
    controls->reset();
    const DeviceParameterQueryFilter remoteFilter{connection, "RemoteDevice", ""};
    const auto first = fixture.queryPage(remoteFilter);
    QCOMPARE(first.result.error, Error::None);
    QCOMPARE(first.result.effect, Effect::None);
    QVERIFY(!first.result.descriptor);
    QCOMPARE(first.connectionId, connection);
    QCOMPARE(first.offset, std::uint64_t{0});
    QCOMPARE(first.parameters.size(), deviceParameterQueryPageLimit);
    QVERIFY(first.continuation);
    QVERIFY(first.continuation->filter == remoteFilter);
    QCOMPARE(first.continuation->revision, first.revision);
    QCOMPARE(first.continuation->nextOffset, std::uint64_t{128});
    for (std::size_t index = 0; index < first.parameters.size(); ++index) {
        QCOMPARE(first.parameters[index].target.name, expected[index].target.name);
        QCOMPARE(first.parameters[index].revision, expected[index].revision);
        QVERIFY(sameDescriptorFields(first.parameters[index], expected[index]));
    }
    QVERIFY(controls->totalReads(4) > 0);
    QCOMPARE(controls->totalReads(3), std::uint64_t{0});
    QCOMPARE(controls->totalReads(2), std::uint64_t{0});

    controls->reset();
    const auto second = fixture.queryPage(remoteFilter, first.continuation);
    QCOMPARE(second.result.error, Error::None);
    QCOMPARE(second.connectionId, connection);
    QCOMPARE(second.revision, first.revision);
    QCOMPARE(second.offset, std::uint64_t{128});
    QCOMPARE(second.parameters.size(), std::size_t{19});
    QVERIFY(!second.continuation);
    for (std::size_t index = 0; index < second.parameters.size(); ++index) {
        QCOMPARE(second.parameters[index].target.name, expected[128 + index].target.name);
        QCOMPARE(second.parameters[index].revision, expected[128 + index].revision);
        QVERIFY(sameDescriptorFields(second.parameters[index], expected[128 + index]));
    }
    QVERIFY(controls->totalReads(4) > 0);
    QCOMPARE(controls->totalReads(3), std::uint64_t{0});
    QCOMPARE(controls->totalReads(2), std::uint64_t{0});

    const auto fresh = fixture.queryPage(remoteFilter);
    QCOMPARE(fresh.result.error, Error::None);
    QCOMPARE(fresh.revision, first.revision);
    QCOMPARE(fresh.parameters.size(), deviceParameterQueryPageLimit);
    QVERIFY(fresh.continuation);
    QCOMPARE(fresh.continuation->nextOffset, std::uint64_t{128});

    // Raise one leaf's per-feature revision so a subsequent change to another leaf stays below
    // that maximum. A leaf revision alone is not inventory identity: the coherent
    // inventory revision must not advance.
    {
        std::lock_guard lock(fixture._controller->parameter_mutex_);
        const auto key = connection + "/RemoteDevice/Width";
        const auto found = fixture._controller->parameter_observations_.find(key);
        QVERIFY(found != fixture._controller->parameter_observations_.end());
        found->second.revision = 1000;
    }
    const auto raised = fixture.queryPage(remoteFilter);
    QCOMPARE(raised.result.error, Error::None);
    QCOMPARE(raised.revision, fresh.revision);
    QVERIFY(raised.continuation);
    const auto* raisedWidth = findDescriptor(raised.parameters, "RemoteDevice", "Width");
    const auto* raisedHeight = findDescriptor(raised.parameters, "RemoteDevice", "Height");
    QVERIFY(raisedWidth && raisedHeight);
    QCOMPARE(raisedWidth->revision, std::uint64_t{1000});
    const auto raisedContinuation = *raised.continuation;
    const auto changedHeight = fixture.writeParameter(raisedHeight->target, std::int64_t{9},
        std::nullopt);
    QVERIFY2(changedHeight.error == Error::None, changedHeight.message.c_str());
    QCOMPARE(changedHeight.effect, Effect::Applied);

    // The Height write advances only its descriptor revision: the continuation
    // stays valid and page 2 follows with no gap or duplicate.
    const auto continued = fixture.queryPage(remoteFilter, raisedContinuation);
    QCOMPARE(continued.result.error, Error::None);
    QCOMPARE(continued.result.effect, Effect::None);
    QVERIFY(!continued.result.descriptor);
    QCOMPARE(continued.connectionId, connection);
    QCOMPARE(continued.revision, raised.revision);
    QCOMPARE(continued.offset, std::uint64_t{128});
    QCOMPARE(continued.parameters.size(), std::size_t{19});
    QVERIFY(!continued.continuation);
    for (std::size_t index = 0; index < continued.parameters.size(); ++index) {
        QCOMPARE(continued.parameters[index].target.name, expected[128 + index].target.name);
        QCOMPARE(continued.parameters[index].revision, expected[128 + index].revision);
    }

    const auto changed = fixture.queryPage(remoteFilter);
    QCOMPARE(changed.result.error, Error::None);
    QCOMPARE(changed.revision, raised.revision);
    QVERIFY(changed.continuation);
    const auto* changedWidth = findDescriptor(changed.parameters, "RemoteDevice", "Width");
    const auto* changedHeightDescriptor = findDescriptor(changed.parameters, "RemoteDevice",
        "Height");
    QVERIFY(changedWidth && changedHeightDescriptor);
    QCOMPARE(changedWidth->revision, std::uint64_t{1000});
    QVERIFY(changedHeightDescriptor->revision > raisedHeight->revision);
    QVERIFY(changedHeightDescriptor->revision < changedWidth->revision);
    QVERIFY(changedHeightDescriptor->value
        && std::get<std::int64_t>(*changedHeightDescriptor->value) == 9);

    DeviceParameterQueryContinuation outside = *changed.continuation;
    outside.nextOffset = 999999;
    const auto outsidePage = fixture.queryPage(remoteFilter, outside);
    QCOMPARE(outsidePage.result.error, Error::Conflict);
    QCOMPARE(outsidePage.result.effect, Effect::None);
    QVERIFY(outsidePage.parameters.empty());
    QVERIFY(!outsidePage.continuation);

    // Writing the selecting feature changes ComponentIDValue's exact target
    // selectors, so the earlier continuation is refused with Conflict.
    const auto* componentSelector = findDescriptor(changed.parameters, "RemoteDevice",
        "ComponentSelector");
    const auto* componentId = findDescriptor(changed.parameters, "RemoteDevice",
        "ComponentIDValue");
    QVERIFY2(componentSelector && componentId, "The synthetic selector pair is unavailable.");
    QVERIFY(componentSelector->value && std::holds_alternative<std::string>(*componentSelector->value));
    std::string otherEntry;
    for (const auto& entry : componentSelector->enumEntries) {
        if (entry != std::get<std::string>(*componentSelector->value)) otherEntry = entry;
    }
    QVERIFY2(!otherEntry.empty(), "ComponentSelector exposes no other enum entry.");
    const auto selectorContinuation = *changed.continuation;
    const auto selectorWrite = fixture.writeParameter(componentSelector->target, otherEntry,
        std::nullopt);
    QVERIFY2(selectorWrite.error == Error::None, selectorWrite.message.c_str());
    QCOMPARE(selectorWrite.effect, Effect::Applied);
    const auto selectorStale = fixture.queryPage(remoteFilter, selectorContinuation);
    QCOMPARE(selectorStale.result.error, Error::Conflict);
    QCOMPARE(selectorStale.result.effect, Effect::None);
    QVERIFY(!selectorStale.result.descriptor);
    QCOMPARE(selectorStale.connectionId, connection);
    QVERIFY(selectorStale.parameters.empty());
    QVERIFY(!selectorStale.continuation);
    const auto selectorFresh = fixture.queryPage(remoteFilter);
    QCOMPARE(selectorFresh.result.error, Error::None);
    QVERIFY(selectorFresh.revision > changed.revision);
    QVERIFY(selectorFresh.continuation);
    const auto* changedComponent = findDescriptor(selectorFresh.parameters, "RemoteDevice",
        "ComponentIDValue");
    QVERIFY(changedComponent && !changedComponent->target.selectors.empty());
    QCOMPARE(changedComponent->target.selectors.front().name, std::string("ComponentSelector"));
    QVERIFY(changedComponent->target.selectors.front().value == DeviceParameterValue{otherEntry});
    const auto selectorRevision = selectorFresh.revision;
    const auto freshContinuation = *selectorFresh.continuation;

    // A reconnect mints a new connection generation: queries carrying the old
    // filter or the old revision are refused with Conflict.
    QCOMPARE(fixture.disconnect(connection).error, DeviceConnectionError::None);
    const auto reconnectTargets = fixture.discover();
    QCOMPARE(reconnectTargets.result.error, DeviceConnectionError::None);
    const auto reconnected = fixture.connect(
        targetOfKind(reconnectTargets, DeviceConnectionTargetKind::Device, 0)->targetId);
    QVERIFY2(reconnected.error == DeviceConnectionError::None, reconnected.message.c_str());
    const auto reconnectedConnection = reconnected.state->connectionId;
    QVERIFY(reconnectedConnection != connection);
    const auto staleAfterReconnect = fixture.queryPage(remoteFilter, freshContinuation);
    QCOMPARE(staleAfterReconnect.result.error, Error::Conflict);
    QCOMPARE(staleAfterReconnect.result.effect, Effect::None);
    QVERIFY(!staleAfterReconnect.result.descriptor);
    QCOMPARE(staleAfterReconnect.connectionId, connection);
    QVERIFY(staleAfterReconnect.parameters.empty());
    QVERIFY(!staleAfterReconnect.continuation);
    DeviceParameterQueryContinuation oldRevisionOnNewConnection = freshContinuation;
    const DeviceParameterQueryFilter reconnectedFilter{reconnectedConnection, "RemoteDevice", ""};
    oldRevisionOnNewConnection.filter = reconnectedFilter;
    const auto forgedRevision = fixture.queryPage(reconnectedFilter, oldRevisionOnNewConnection);
    QCOMPARE(forgedRevision.result.error, Error::Conflict);
    QCOMPARE(forgedRevision.result.effect, Effect::None);
    QVERIFY(forgedRevision.parameters.empty());
    QVERIFY(!forgedRevision.continuation);
    QVERIFY(selectorRevision > 0);
}

void OneGenSourceControllerTests::parameterQueryDataStreamGeneration()
{
    if (qEnvironmentVariableIsSet("ONEGEN_TEST_ACQ_MODE"))
        QSKIP("The unwritable-mode run covers only its own refusal.");
    using Error = DeviceParameterError;
    EnvironmentVariable devices("ONEGEN_SYNTHETIC_DEVICES", "1");
    EnvironmentVariable type("ONEGEN_SYNTHETIC_INTERFACE_TYPE", "CXP");
    EnvironmentVariable extras("ONEGEN_SYNTHETIC_EXTRA_FEATURES", "140");
    EnvironmentVariable streams("ONEGEN_SYNTHETIC_STREAMS", "2");
    Fixture fixture;
    const auto targets = fixture.discover();
    QCOMPARE(targets.result.error, DeviceConnectionError::None);
    const auto connected = fixture.connect(
        targetOfKind(targets, DeviceConnectionTargetKind::Device, 0)->targetId);
    QVERIFY2(connected.error == DeviceConnectionError::None, connected.message.c_str());
    const auto connection = connected.state->connectionId;
    const auto controls = syntheticControls();
    QVERIFY2(controls->validValue, "The synthetic producer test controls are unavailable.");

    controls->reset();
    const DeviceParameterQueryFilter oldFilter{connection, "DataStream:0:1", ""};
    const auto first = fixture.queryPage(oldFilter);
    QCOMPARE(first.result.error, Error::None);
    QCOMPARE(first.parameters.size(), deviceParameterQueryPageLimit);
    QVERIFY(first.continuation);
    QCOMPARE(first.continuation->nextOffset, std::uint64_t{128});
    for (const auto& parameter : first.parameters)
        QCOMPARE(parameter.target.scope, std::string("DataStream:0:1"));
    QVERIFY(controls->totalReads(3) > 0);
    QCOMPARE(controls->totalReads(4), std::uint64_t{0});
    QCOMPARE(controls->totalReads(2), std::uint64_t{0});
    const auto oldRevision = first.revision;
    const auto oldContinuation = *first.continuation;
    const auto oldScopeFilter = oldFilter;

    const auto selectStream = [&](const char* stream) {
        std::optional<ApiResult<QJsonValue>> result;
        const auto admitted = fixture._controller->requestTool(
            QStringLiteral("onegen.stream-select"), 1,
            QJsonObject{{QStringLiteral("connectionId"), QString::fromStdString(connection)},
                {QStringLiteral("stream"), QString::fromLatin1(stream)}},
            [&](ApiResult<QJsonValue> value) { result = std::move(value); });
        if (!admitted.succeeded()) return false;
        if (!waitFor([&] { return result.has_value(); }, 30000)) return false;
        return result->succeeded();
    };
    QVERIFY2(selectStream("1"), "Selecting the second stream failed.");

    const auto staleOld = fixture.queryPage(oldScopeFilter, oldContinuation);
    QCOMPARE(staleOld.result.error, Error::Conflict);
    QVERIFY(staleOld.parameters.empty());
    QVERIFY(!staleOld.continuation);
    const auto oldAfterSelection = fixture.queryPage(oldScopeFilter);
    QCOMPARE(oldAfterSelection.result.error, Error::None);
    QVERIFY(oldAfterSelection.parameters.empty());
    QVERIFY(!oldAfterSelection.continuation);
    QVERIFY(oldAfterSelection.revision > oldRevision);

    const DeviceParameterQueryFilter secondFilter{connection, "DataStream:1:2", ""};
    const auto second = fixture.queryPage(secondFilter);
    QCOMPARE(second.result.error, Error::None);
    QCOMPARE(second.parameters.size(), deviceParameterQueryPageLimit);
    QVERIFY(second.continuation);
    for (const auto& parameter : second.parameters)
        QCOMPARE(parameter.target.scope, std::string("DataStream:1:2"));
    const auto secondContinuation = *second.continuation;
    // A stale-scope query does not implicitly select the old stream.
    const auto secondAgain = fixture.queryPage(secondFilter);
    QCOMPARE(secondAgain.result.error, Error::None);
    QCOMPARE(secondAgain.revision, second.revision);
    QCOMPARE(secondAgain.parameters.size(), deviceParameterQueryPageLimit);

    QVERIFY2(selectStream("0"), "Selecting the first stream again failed.");
    const auto staleSecond = fixture.queryPage(secondFilter, secondContinuation);
    QCOMPARE(staleSecond.result.error, Error::Conflict);
    QVERIFY(staleSecond.parameters.empty());
    QVERIFY(!staleSecond.continuation);
    const auto thirdFilter = DeviceParameterQueryFilter{connection, "DataStream:0:3", ""};
    const auto third = fixture.queryPage(thirdFilter);
    QCOMPARE(third.result.error, Error::None);
    QCOMPARE(third.parameters.size(), deviceParameterQueryPageLimit);
    QVERIFY(third.continuation);
    for (const auto& parameter : third.parameters)
        QCOMPARE(parameter.target.scope, std::string("DataStream:0:3"));
    const auto staleOldAgain = fixture.queryPage(oldScopeFilter, oldContinuation);
    QCOMPARE(staleOldAgain.result.error, Error::Conflict);
    QCOMPARE(fixture.frames(), 0);
}

void OneGenSourceControllerTests::parameterQueryStorageBoundsAndRevisionOverflow()
{
    if (qEnvironmentVariableIsSet("ONEGEN_TEST_ACQ_MODE"))
        QSKIP("The unwritable-mode run covers only its own refusal.");
    using Error = DeviceParameterError;
    using Effect = DeviceParameterEffect;
    EnvironmentVariable devices("ONEGEN_SYNTHETIC_DEVICES", "1");
    EnvironmentVariable type("ONEGEN_SYNTHETIC_INTERFACE_TYPE", "CXP");
    EnvironmentVariable streams("ONEGEN_SYNTHETIC_STREAMS", "2");
    Fixture fixture;
    const auto targets = fixture.discover();
    QCOMPARE(targets.result.error, DeviceConnectionError::None);
    const auto connected = fixture.connect(
        targetOfKind(targets, DeviceConnectionTargetKind::Device, 0)->targetId);
    QVERIFY2(connected.error == DeviceConnectionError::None, connected.message.c_str());
    const auto connection = connected.state->connectionId;
    auto& controller = *fixture._controller;

    std::uint64_t emptyRevision = 0;
    for (int index = 0; index < 24; ++index) {
        const auto scope = std::string(index % 3 == 0 ? "remotedevice" : "UnknownScope")
            + std::to_string(index) + (index % 2 ? "*" : "");
        const auto page = fixture.queryPage({connection, scope, ""});
        QCOMPARE(page.result.error, Error::None);
        QCOMPARE(page.result.effect, Effect::None);
        QVERIFY(!page.result.descriptor);
        QVERIFY(page.parameters.empty());
        QVERIFY(!page.continuation);
        QCOMPARE(page.connectionId, connection);
        QVERIFY(page.revision > 0);
        if (!emptyRevision) emptyRevision = page.revision;
        else QCOMPARE(page.revision, emptyRevision);
        DeviceParameterQueryContinuation stale{
            DeviceParameterQueryFilter{connection, scope, ""}, page.revision, 1};
        const auto refused = fixture.queryPage({connection, scope, ""}, stale);
        QCOMPARE(refused.result.error, Error::Conflict);
        QCOMPARE(refused.result.effect, Effect::None);
        QVERIFY(refused.parameters.empty());
        QVERIFY(!refused.continuation);
    }
    {
        std::lock_guard lock(controller.parameter_mutex_);
        const auto found = controller.query_inventories_.find(connection);
        QVERIFY(found != controller.query_inventories_.end());
        QCOMPARE(found->second.emptyRevision, emptyRevision);
        QVERIFY(found->second.scopes.empty());
    }

    const auto remote = fixture.queryPage({connection, "RemoteDevice", ""});
    const auto device = fixture.queryPage({connection, "Device", ""});
    const auto dataStream = fixture.queryPage({connection, "DataStream:0:1", ""});
    QCOMPARE(remote.result.error, Error::None);
    QCOMPARE(device.result.error, Error::None);
    QCOMPARE(dataStream.result.error, Error::None);
    QCOMPARE(remote.parameters.size(), std::size_t{7});
    QCOMPARE(device.parameters.size(), std::size_t{7});
    QCOMPARE(dataStream.parameters.size(), std::size_t{7});
    {
        std::lock_guard lock(controller.parameter_mutex_);
        const auto& scopes = controller.query_inventories_.at(connection).scopes;
        QCOMPARE(scopes.size(), std::size_t{3});
        QVERIFY(scopes.contains("RemoteDevice"));
        QVERIFY(scopes.contains("Device"));
        QVERIFY(scopes.contains("DataStream:0:1"));
        QCOMPARE(scopes.at("RemoteDevice").leaves.size(), std::size_t{7});
        QCOMPARE(scopes.at("Device").leaves.size(), std::size_t{7});
        QCOMPARE(scopes.at("DataStream:0:1").leaves.size(), std::size_t{7});
    }

    const auto selectStream = [&](const char* stream) {
        std::optional<ApiResult<QJsonValue>> result;
        const auto admitted = controller.requestTool(QStringLiteral("onegen.stream-select"), 1,
            QJsonObject{{QStringLiteral("connectionId"), QString::fromStdString(connection)},
                {QStringLiteral("stream"), QString::fromLatin1(stream)}},
            [&](ApiResult<QJsonValue> value) { result = std::move(value); });
        if (!admitted.succeeded()) return false;
        if (!waitFor([&] { return result.has_value(); }, 30000)) return false;
        return result->succeeded();
    };
    std::string previousScope = "DataStream:0:1";
    std::uint64_t previousRevision = dataStream.revision;
    int streamIndex = 0;
    std::uint64_t generation = 1;
    for (int step = 0; step < 6; ++step) {
        const int nextIndex = 1 - streamIndex;
        QVERIFY2(selectStream(nextIndex == 0 ? "0" : "1"), "Stream generation change failed.");
        ++generation;
        streamIndex = nextIndex;
        const std::string currentScope = "DataStream:" + std::to_string(streamIndex) + ":"
            + std::to_string(generation);
        const auto current = fixture.queryPage({connection, currentScope, ""});
        QCOMPARE(current.result.error, Error::None);
        QCOMPARE(current.parameters.size(), std::size_t{7});
        for (const auto& parameter : current.parameters)
            QCOMPARE(parameter.target.scope, currentScope);
        QVERIFY(current.revision > 0);

        const auto staleEmpty = fixture.queryPage({connection, previousScope, ""});
        QCOMPARE(staleEmpty.result.error, Error::None);
        QVERIFY(staleEmpty.parameters.empty());
        QVERIFY(!staleEmpty.continuation);
        QVERIFY(staleEmpty.revision > 0);
        DeviceParameterQueryContinuation stale{
            DeviceParameterQueryFilter{connection, previousScope, ""}, previousRevision, 1};
        const auto staleContinuation = fixture.queryPage(
            {connection, previousScope, ""}, stale);
        QCOMPARE(staleContinuation.result.error, Error::Conflict);
        QCOMPARE(staleContinuation.result.effect, Effect::None);
        QVERIFY(staleContinuation.parameters.empty());
        QVERIFY(!staleContinuation.continuation);

        std::lock_guard lock(controller.parameter_mutex_);
        const auto& scopes = controller.query_inventories_.at(connection).scopes;
        std::size_t dataStreamScopes = 0;
        for (const auto& [key, state] : scopes) {
            Q_UNUSED(state);
            if (key.starts_with("DataStream:")) ++dataStreamScopes;
        }
        QCOMPARE(dataStreamScopes, std::size_t{1});
        QVERIFY(scopes.contains(currentScope));
        QVERIFY(!scopes.contains(previousScope));
        QCOMPARE(scopes.at(currentScope).leaves.size(), std::size_t{7});
        QVERIFY(scopes.size() <= 3);
        previousScope = currentScope;
        previousRevision = current.revision;
    }

    const auto remoteBeforeOverflow = fixture.queryPage({connection, "RemoteDevice", ""});
    QCOMPARE(remoteBeforeOverflow.result.error, Error::None);
    const auto overflow = std::numeric_limits<std::uint64_t>::max();
    {
        std::lock_guard lock(controller.parameter_mutex_);
        controller.query_revision_ = overflow;
        controller.query_inventories_.at(connection).emptyRevision = 0;
    }
    const auto unchanged = fixture.queryPage({connection, "RemoteDevice", ""});
    QCOMPARE(unchanged.result.error, Error::None);
    QCOMPARE(unchanged.revision, remoteBeforeOverflow.revision);
    const auto emptyOverflow = fixture.queryPage({connection, "UnknownOverflow", ""});
    QCOMPARE(emptyOverflow.result.error, Error::BackendFailure);
    QCOMPARE(emptyOverflow.result.effect, Effect::None);
    QVERIFY(emptyOverflow.parameters.empty());
    QVERIFY(!emptyOverflow.continuation);
    const auto newScopeOverflow = fixture.queryPage({connection, "", ""});
    QCOMPARE(newScopeOverflow.result.error, Error::BackendFailure);
    QVERIFY(newScopeOverflow.parameters.empty());
    QVERIFY(!newScopeOverflow.continuation);
    const auto* width = findDescriptor(remoteBeforeOverflow.parameters, "RemoteDevice", "Width");
    QVERIFY(width != nullptr);
    const auto written = fixture.writeParameter(width->target, std::int64_t{222}, std::nullopt);
    QVERIFY2(written.error == Error::None, written.message.c_str());
    // A value-only change needs no new inventory revision, so the exhausted
    // counter is not consulted and the page succeeds with the same revision
    // and the written descriptor's new leaf revision.
    const auto changedOverflow = fixture.queryPage({connection, "RemoteDevice", ""});
    QCOMPARE(changedOverflow.result.error, Error::None);
    QCOMPARE(changedOverflow.revision, remoteBeforeOverflow.revision);
    const auto* changedWidth = findDescriptor(changedOverflow.parameters, "RemoteDevice", "Width");
    QVERIFY(changedWidth != nullptr);
    QVERIFY(changedWidth->revision > width->revision);
    QVERIFY(changedWidth->value && std::get<std::int64_t>(*changedWidth->value) == 222);
    {
        std::lock_guard lock(controller.parameter_mutex_);
        QCOMPARE(controller.query_revision_, overflow);
        const auto& scopes = controller.query_inventories_.at(connection).scopes;
        QVERIFY(!scopes.contains(""));
        QVERIFY(!scopes.contains("UnknownOverflow"));
        QCOMPARE(controller.query_inventories_.at(connection).emptyRevision,
            std::uint64_t{0});
        QVERIFY(scopes.size() <= 3);
    }
}

void OneGenSourceControllerTests::parameterQueryAbsentAndFailedOptionalModules()
{
    if (qEnvironmentVariableIsSet("ONEGEN_TEST_ACQ_MODE"))
        QSKIP("The unwritable-mode run covers only its own refusal.");
    using Error = DeviceParameterError;
    using Effect = DeviceParameterEffect;
    EnvironmentVariable devices("ONEGEN_SYNTHETIC_DEVICES", "1");
    EnvironmentVariable type("ONEGEN_SYNTHETIC_INTERFACE_TYPE", "CXP");
    {
        EnvironmentVariable absent("ONEGEN_SYNTHETIC_NO_SYSTEM_XML", "1");
        Fixture fixture;
        const auto targets = fixture.discover();
        QCOMPARE(targets.result.error, DeviceConnectionError::None);
        const auto connected = fixture.connect(
            targetOfKind(targets, DeviceConnectionTargetKind::Interface, 0)->targetId);
        QVERIFY2(connected.error == DeviceConnectionError::None, connected.message.c_str());
        const auto connection = connected.state->connectionId;
        const auto all = fixture.queryPage({connection, "", ""});
        QCOMPARE(all.result.error, Error::None);
        QCOMPARE(all.parameters.size(), std::size_t{2});
        for (const auto& parameter : all.parameters)
            QCOMPARE(parameter.target.scope, std::string("Interface"));
        QVERIFY(!all.continuation);
        const auto absentSystem = fixture.queryPage({connection, "System/TL", ""});
        QCOMPARE(absentSystem.result.error, Error::None);
        QVERIFY(absentSystem.parameters.empty());
        QVERIFY(!absentSystem.continuation);
        QVERIFY(absentSystem.revision > 0);
        DeviceParameterQueryContinuation stale{
            DeviceParameterQueryFilter{connection, "System/TL", ""}, absentSystem.revision, 1};
        const auto stalePage = fixture.queryPage({connection, "System/TL", ""}, stale);
        QCOMPARE(stalePage.result.error, Error::Conflict);
        QCOMPARE(stalePage.result.effect, Effect::None);
        QVERIFY(stalePage.parameters.empty());
        QVERIFY(!stalePage.continuation);

        const auto interfaceOnly = fixture.queryPage({connection, "Interface", "InterfaceSpeed"});
        QCOMPARE(interfaceOnly.result.error, Error::None);
        QCOMPARE(interfaceOnly.parameters.size(), std::size_t{1});
        QCOMPARE(interfaceOnly.parameters.front().target.scope, std::string("Interface"));
    }
    {
        EnvironmentVariable absent("ONEGEN_SYNTHETIC_NO_INTERFACE_XML", "1");
        Fixture fixture;
        const auto targets = fixture.discover();
        QCOMPARE(targets.result.error, DeviceConnectionError::None);
        const auto connected = fixture.connect(
            targetOfKind(targets, DeviceConnectionTargetKind::Interface, 0)->targetId);
        QVERIFY2(connected.error == DeviceConnectionError::None, connected.message.c_str());
        const auto connection = connected.state->connectionId;
        const auto all = fixture.queryPage({connection, "", ""});
        QCOMPARE(all.result.error, Error::None);
        QCOMPARE(all.parameters.size(), std::size_t{2});
        for (const auto& parameter : all.parameters) {
            QCOMPARE(parameter.target.scope, std::string("System/TL"));
            QVERIFY(parameter.producerShared);
        }
        QVERIFY(!all.continuation);
        const auto absentInterface = fixture.queryPage({connection, "Interface", ""});
        QCOMPARE(absentInterface.result.error, Error::None);
        QVERIFY(absentInterface.parameters.empty());
        QVERIFY(!absentInterface.continuation);
        QVERIFY(absentInterface.revision > 0);
    }
    {
        EnvironmentVariable failed("ONEGEN_SYNTHETIC_FAIL_SYSTEM_XML", "1");
        Fixture fixture;
        const auto targets = fixture.discover();
        QCOMPARE(targets.result.error, DeviceConnectionError::None);
        const auto connected = fixture.connect(
            targetOfKind(targets, DeviceConnectionTargetKind::Interface, 0)->targetId);
        QVERIFY2(connected.error == DeviceConnectionError::None, connected.message.c_str());
        const auto connection = connected.state->connectionId;
        const auto all = fixture.queryPage({connection, "", ""});
        QCOMPARE(all.result.error, Error::BackendFailure);
        QCOMPARE(all.result.effect, Effect::None);
        QVERIFY(!all.result.descriptor);
        QCOMPARE(all.connectionId, connection);
        QVERIFY(all.parameters.empty());
        QVERIFY(!all.continuation);
        const auto exactSystem = fixture.queryPage({connection, "System/TL", ""});
        QCOMPARE(exactSystem.result.error, Error::BackendFailure);
        QVERIFY(exactSystem.parameters.empty());
        QVERIFY(!exactSystem.continuation);
        const auto interfaceOnly = fixture.queryPage({connection, "Interface", ""});
        QCOMPARE(interfaceOnly.result.error, Error::None);
        QCOMPARE(interfaceOnly.parameters.size(), std::size_t{2});
        QVERIFY(!interfaceOnly.continuation);
    }
    {
        EnvironmentVariable failed("ONEGEN_SYNTHETIC_FAIL_INTERFACE_XML", "1");
        Fixture fixture;
        const auto targets = fixture.discover();
        QCOMPARE(targets.result.error, DeviceConnectionError::None);
        const auto connected = fixture.connect(
            targetOfKind(targets, DeviceConnectionTargetKind::Interface, 0)->targetId);
        QVERIFY2(connected.error == DeviceConnectionError::None, connected.message.c_str());
        const auto connection = connected.state->connectionId;
        const auto all = fixture.queryPage({connection, "", ""});
        QCOMPARE(all.result.error, Error::BackendFailure);
        QCOMPARE(all.result.effect, Effect::None);
        QVERIFY(all.parameters.empty());
        QVERIFY(!all.continuation);
        const auto exactInterface = fixture.queryPage({connection, "Interface", ""});
        QCOMPARE(exactInterface.result.error, Error::BackendFailure);
        QVERIFY(exactInterface.parameters.empty());
        QVERIFY(!exactInterface.continuation);
        const auto systemOnly = fixture.queryPage({connection, "System/TL", ""});
        QCOMPARE(systemOnly.result.error, Error::None);
        QCOMPARE(systemOnly.parameters.size(), std::size_t{2});
        QVERIFY(!systemOnly.continuation);
    }
}

void OneGenSourceControllerTests::parameterQueryCallbackAndTeardown()
{
    if (qEnvironmentVariableIsSet("ONEGEN_TEST_ACQ_MODE"))
        QSKIP("The unwritable-mode run covers only its own refusal.");
    using Error = DeviceParameterError;
    using Effect = DeviceParameterEffect;
    EnvironmentVariable devices("ONEGEN_SYNTHETIC_DEVICES", "1");
    EnvironmentVariable type("ONEGEN_SYNTHETIC_INTERFACE_TYPE", "CXP");
    Fixture fixture;
    const auto targets = fixture.discover();
    QCOMPARE(targets.result.error, DeviceConnectionError::None);
    const auto connected = fixture.connect(
        targetOfKind(targets, DeviceConnectionTargetKind::Device, 0)->targetId);
    QVERIFY2(connected.error == DeviceConnectionError::None, connected.message.c_str());
    const auto connection = connected.state->connectionId;
    const auto controls = syntheticControls();
    QVERIFY2(controls->validValue, "The synthetic producer test controls are unavailable.");
    controls->reset();
    controls->block(4, 4096);
    const auto cleanup = qScopeGuard([&] {
        controls->release();
        controls->reset();
    });

    std::atomic<int> completions{0};
    std::atomic<int> completionErrors{0};
    const DeviceParameterQueryFilter filter{connection, "RemoteDevice", ""};
    const auto admitted = fixture._controller->requestParameterPage(filter, std::nullopt,
        [&](DeviceParameterQueryPage page) {
            if (page.result.error != Error::None || page.result.effect != Effect::None
                || page.result.descriptor || page.connectionId != connection) {
                completionErrors.fetch_add(1);
            }
            completions.fetch_add(1);
        });
    QCOMPARE(admitted.error, Error::None);
    QCOMPARE(admitted.effect, Effect::None);
    QVERIFY(!admitted.descriptor);
    QVERIFY(controls->waitBlocked(5000));

    int busyCallbacks = 0;
    const auto busy = fixture._controller->requestParameterPage(filter, std::nullopt,
        [&](DeviceParameterQueryPage) { ++busyCallbacks; });
    QCOMPARE(busy.error, Error::Busy);
    QCOMPARE(busy.effect, Effect::None);
    QVERIFY(!busy.descriptor);
    QCOMPARE(busyCallbacks, 0);
    QCOMPARE(completions.load(), 0);

    std::thread releaseThread([&] {
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        controls->release();
    });
    fixture._controller.reset();
    releaseThread.join();
    QCOMPARE(completions.load(), 1);
    QCOMPARE(completionErrors.load(), 0);
    QCOMPARE(busyCallbacks, 0);
}

void OneGenSourceControllerTests::moduleActionsNotifySubscribers()
{
    if (qEnvironmentVariableIsSet("ONEGEN_TEST_ACQ_MODE"))
        QSKIP("The unwritable-mode run covers only its own refusal.");
    EnvironmentVariable devices("ONEGEN_SYNTHETIC_DEVICES", "1");
    EnvironmentVariable type("ONEGEN_SYNTHETIC_INTERFACE_TYPE", "CXP");
    Fixture fixture;
    const auto targets = fixture.discover();
    QCOMPARE(targets.result.error, DeviceConnectionError::None);
    const auto connected = fixture.connect(targetOfKind(targets, DeviceConnectionTargetKind::Device, 0)->targetId);
    QVERIFY2(connected.error == DeviceConnectionError::None, connected.message.c_str());
    const auto cameraConnection = connected.state->connectionId;
    std::string interfaceConnection;
    for (const auto& state : fixture.states())
        if (state.kind == DeviceConnectionTargetKind::Interface) interfaceConnection = state.connectionId;
    QVERIFY(!interfaceConnection.empty());
    auto* tools = dynamic_cast<IToolProvider*>(fixture._controller.get());
    QVERIFY(tools);
    std::mutex changesMutex;
    std::vector<DeviceParameterChange> changes;
    const auto collect = [&](DeviceParameterChange change) {
        std::lock_guard lock(changesMutex);
        changes.push_back(std::move(change));
    };
    const auto clearChanges = [&] {
        std::lock_guard lock(changesMutex);
        changes.clear();
    };
    const auto waitForResync = [&] {
        return waitFor([&] {
            std::lock_guard lock(changesMutex);
            return std::any_of(changes.begin(), changes.end(),
                [](const auto& change) { return change.resync; });
        }, 30000);
    };
    const auto hasDescriptor = [&](const std::string& name, const std::string& value) {
        std::lock_guard lock(changesMutex);
        for (const auto& change : changes)
            for (const auto& descriptor : change.descriptors)
                if (descriptor.target.name == name && descriptor.value
                    && std::holds_alternative<std::string>(*descriptor.value)
                    && std::get<std::string>(*descriptor.value) == value) return true;
        return false;
    };

    QCOMPARE(fixture._controller->requestParameterChanges(cameraConnection, "action-watch",
        collect).error, DeviceParameterError::None);
    QVERIFY(waitFor([&] {
        std::lock_guard lock(changesMutex);
        return !changes.empty();
    }, 30000));
    clearChanges();
    const auto copied = invokeTool(*tools, QStringLiteral("onegen.copy-module-settings"),
        QJsonObject{{"connectionId", QString::fromStdString(cameraConnection)},
                    {"module", QStringLiteral("Device")}});
    QVERIFY2(copied.succeeded(), copied.error() ? qPrintable(copied.error()->message) : "");
    const auto settings = copied.value().toObject().value("settings").toString();
    const auto listed = fixture.inventory();
    QCOMPARE(listed.result.error, DeviceParameterError::None);
    const auto acquisitionMode = std::find_if(listed.parameters.begin(), listed.parameters.end(),
        [&](const auto& parameter) {
            return parameter.target.connectionId == cameraConnection
                && parameter.target.scope == "Device"
                && parameter.target.name == "AcquisitionMode";
        });
    QVERIFY(acquisitionMode != listed.parameters.end());
    QVERIFY2(fixture.writeParameter(acquisitionMode->target, std::string("SingleFrame"),
        std::nullopt).error == DeviceParameterError::None, "The acquisition mode write failed.");
    clearChanges();
    const auto restored = invokeTool(*tools, QStringLiteral("onegen.restore-module-settings"),
        QJsonObject{{"connectionId", QString::fromStdString(cameraConnection)},
                    {"module", QStringLiteral("Device")}, {"settings", settings}});
    QVERIFY2(restored.succeeded(), restored.error() ? qPrintable(restored.error()->message) : "");
    QVERIFY(waitForResync());
    QVERIFY(hasDescriptor("AcquisitionMode", "Continuous"));
    {
        std::lock_guard lock(changesMutex);
        for (const auto& change : changes)
            if (change.resync) QVERIFY(!change.overflowReason.empty());
    }

    clearChanges();
    QCOMPARE(fixture._controller->releaseParameterChanges(cameraConnection, "action-watch",
        [](DeviceParameterResult) {}).error, DeviceParameterError::None);
    QCOMPARE(fixture._controller->requestParameterChanges(interfaceConnection, "system-watch",
        collect).error, DeviceParameterError::None);
    QVERIFY(waitFor([&] {
        std::lock_guard lock(changesMutex);
        return !changes.empty();
    }, 30000));
    clearChanges();
    const auto systemCopy = invokeTool(*tools, QStringLiteral("onegen.copy-module-settings"),
        QJsonObject{{"connectionId", QString::fromStdString(interfaceConnection)},
                    {"module", QStringLiteral("System/TL")}});
    QVERIFY2(systemCopy.succeeded(), systemCopy.error() ? qPrintable(systemCopy.error()->message) : "");
    const auto systemSettings = systemCopy.value().toObject().value("settings").toString();
    const auto systemRestore = invokeTool(*tools, QStringLiteral("onegen.restore-module-settings"),
        QJsonObject{{"connectionId", QString::fromStdString(interfaceConnection)},
                    {"module", QStringLiteral("System/TL")}, {"settings", systemSettings}});
    QVERIFY2(systemRestore.succeeded(), systemRestore.error() ? qPrintable(systemRestore.error()->message) : "");
    QVERIFY(waitForResync());
    QCOMPARE(fixture._controller->releaseParameterChanges(interfaceConnection, "system-watch",
        [](DeviceParameterResult) {}).error, DeviceParameterError::None);

    clearChanges();
    QCOMPARE(fixture._controller->requestParameterChanges(cameraConnection, "stream-watch",
        collect).error, DeviceParameterError::None);
    QVERIFY(waitFor([&] {
        std::lock_guard lock(changesMutex);
        return !changes.empty();
    }, 30000));
    clearChanges();
    const auto selected = invokeTool(*tools, QStringLiteral("onegen.stream-select"),
        QJsonObject{{"connectionId", QString::fromStdString(cameraConnection)},
                    {"stream", QStringLiteral("0")}});
    QVERIFY2(selected.succeeded(), selected.error() ? qPrintable(selected.error()->message) : "");
    QVERIFY(waitForResync());
    QCOMPARE(fixture._controller->releaseParameterChanges(cameraConnection, "stream-watch",
        [](DeviceParameterResult) {}).error, DeviceParameterError::None);
}

void OneGenSourceControllerTests::declaredModuleActions()
{
    if (qEnvironmentVariableIsSet("ONEGEN_TEST_ACQ_MODE"))
        QSKIP("The unwritable-mode run covers only its own refusal.");
    EnvironmentVariable devices("ONEGEN_SYNTHETIC_DEVICES", "1");
    EnvironmentVariable type("ONEGEN_SYNTHETIC_INTERFACE_TYPE", "CXP");
    Fixture fixture;
    const auto targets = fixture.discover();
    QCOMPARE(targets.result.error, DeviceConnectionError::None);
    const auto connected = fixture.connect(targetOfKind(targets, DeviceConnectionTargetKind::Device, 0)->targetId);
    QVERIFY2(connected.error == DeviceConnectionError::None, connected.message.c_str());
    const auto cameraConnection = connected.state->connectionId;
    std::string interfaceConnection;
    for (const auto& state : fixture.states())
        if (state.kind == DeviceConnectionTargetKind::Interface) interfaceConnection = state.connectionId;
    QVERIFY(!interfaceConnection.empty());
    auto* tools = dynamic_cast<IToolProvider*>(fixture._controller.get());
    QVERIFY(tools);
    const auto descriptors = tools->toolDescriptors();
    const auto findTool = [&](const QString& name) -> const ToolDescriptor* {
        for (const auto& descriptor : descriptors)
            if (descriptor.name == name) return &descriptor;
        return nullptr;
    };
    const auto* streamTool = findTool(QStringLiteral("onegen.stream-select"));
    QVERIFY(streamTool);
    QCOMPARE(streamTool->presentation.actionId, QStringLiteral("onegen.stream-select"));
    QCOMPARE(streamTool->presentation.group, QStringLiteral("onegen"));
    const auto* copyTool = findTool(QStringLiteral("onegen.copy-module-settings"));
    QVERIFY(copyTool);
    QCOMPARE(copyTool->presentation.actionId, QStringLiteral("onegen.copy-module-settings"));
    const auto* restoreTool = findTool(QStringLiteral("onegen.restore-module-settings"));
    QVERIFY(restoreTool);
    QCOMPARE(restoreTool->presentation.actionId, QStringLiteral("onegen.restore-module-settings"));

    const auto missingStream = invokeTool(*tools, QStringLiteral("onegen.stream-select"),
        QJsonObject{{"connectionId", QString::fromStdString(cameraConnection)}});
    QVERIFY(!missingStream.succeeded());
    QVERIFY(missingStream.error());
    QCOMPARE(missingStream.error()->code, ApiErrorCode::ArgumentRequired);
    const auto prompt = missingStream.error()->details.value("argumentRequired").toObject();
    QCOMPARE(prompt.value("argument").toString(), QStringLiteral("stream"));
    QCOMPARE(prompt.value("format").toString(), QStringLiteral("enum"));
    QVERIFY(prompt.value("options").toArray().contains(QStringLiteral("0")));
    const auto selected = invokeTool(*tools, QStringLiteral("onegen.stream-select"),
        QJsonObject{{"connectionId", QString::fromStdString(cameraConnection)},
                    {"stream", QStringLiteral("0")}});
    QVERIFY2(selected.succeeded(), selected.error() ? qPrintable(selected.error()->message) : "");
    QCOMPARE(selected.value().toObject().value("stream").toObject().value("index").toInt(), 0);

    const auto copied = invokeTool(*tools, QStringLiteral("onegen.copy-module-settings"),
        QJsonObject{{"connectionId", QString::fromStdString(cameraConnection)},
                    {"module", QStringLiteral("Device")}});
    QVERIFY2(copied.succeeded(), copied.error() ? qPrintable(copied.error()->message) : "");
    const auto settings = copied.value().toObject().value("settings").toString();
    QVERIFY(!settings.isEmpty());
    const auto listed = fixture.inventory();
    QCOMPARE(listed.result.error, DeviceParameterError::None);
    const auto acquisitionMode = std::find_if(listed.parameters.begin(), listed.parameters.end(),
        [&](const auto& parameter) {
            return parameter.target.connectionId == cameraConnection
                && parameter.target.scope == "Device"
                && parameter.target.name == "AcquisitionMode";
        });
    QVERIFY(acquisitionMode != listed.parameters.end());
    QVERIFY(acquisitionMode->value);
    QCOMPARE(std::get<std::string>(*acquisitionMode->value), std::string("Continuous"));
    QVERIFY2(fixture.writeParameter(acquisitionMode->target, std::string("SingleFrame"), std::nullopt).error
        == DeviceParameterError::None, "The acquisition mode write failed.");
    const auto restored = invokeTool(*tools, QStringLiteral("onegen.restore-module-settings"),
        QJsonObject{{"connectionId", QString::fromStdString(cameraConnection)},
                    {"module", QStringLiteral("Device")}, {"settings", settings}});
    QVERIFY2(restored.succeeded(), restored.error() ? qPrintable(restored.error()->message) : "");
    const auto readBack = fixture.readParameter(acquisitionMode->target);
    QVERIFY2(readBack.error == DeviceParameterError::None, readBack.message.c_str());
    QVERIFY(readBack.descriptor && readBack.descriptor->value);
    QCOMPARE(std::get<std::string>(*readBack.descriptor->value), std::string("Continuous"));

    const auto missingModule = invokeTool(*tools, QStringLiteral("onegen.copy-module-settings"),
        QJsonObject{{"connectionId", QString::fromStdString(cameraConnection)}});
    QVERIFY(!missingModule.succeeded());
    QCOMPARE(missingModule.error()->code, ApiErrorCode::ArgumentRequired);
    QCOMPARE(missingModule.error()->details.value("argumentRequired").toObject()
        .value("format").toString(), QStringLiteral("enum"));
    const auto missingSettings = invokeTool(*tools, QStringLiteral("onegen.restore-module-settings"),
        QJsonObject{{"connectionId", QString::fromStdString(cameraConnection)},
                    {"module", QStringLiteral("Device")}});
    QVERIFY(!missingSettings.succeeded());
    QCOMPARE(missingSettings.error()->code, ApiErrorCode::ArgumentRequired);
    QCOMPARE(missingSettings.error()->details.value("argumentRequired").toObject()
        .value("format").toString(), QStringLiteral("text"));

    const auto interfaceCopy = invokeTool(*tools, QStringLiteral("onegen.copy-module-settings"),
        QJsonObject{{"connectionId", QString::fromStdString(interfaceConnection)}, {"module", QStringLiteral("Interface")}});
    QVERIFY2(interfaceCopy.succeeded(), interfaceCopy.error() ? qPrintable(interfaceCopy.error()->message) : "");
    const auto systemCopy = invokeTool(*tools, QStringLiteral("onegen.copy-module-settings"),
        QJsonObject{{"connectionId", QString::fromStdString(interfaceConnection)}, {"module", QStringLiteral("System/TL")}});
    QVERIFY2(systemCopy.succeeded(), systemCopy.error() ? qPrintable(systemCopy.error()->message) : "");
    const auto systemSettings = systemCopy.value().toObject().value("settings").toString();
    QVERIFY(!systemSettings.isEmpty());
    const auto systemRestore = invokeTool(*tools, QStringLiteral("onegen.restore-module-settings"),
        QJsonObject{{"connectionId", QString::fromStdString(interfaceConnection)}, {"module", QStringLiteral("System/TL")},
                    {"settings", systemSettings}});
    QVERIFY2(systemRestore.succeeded(), systemRestore.error() ? qPrintable(systemRestore.error()->message) : "");
    const auto invalidModule = invokeTool(*tools, QStringLiteral("onegen.copy-module-settings"),
        QJsonObject{{"connectionId", QString::fromStdString(cameraConnection)},
                    {"module", QStringLiteral("Interface")}});
    QVERIFY(!invalidModule.succeeded());
    QCOMPARE(invalidModule.error()->code, ApiErrorCode::InvalidArgument);
}

void OneGenSourceControllerTests::frameContextContractAndReadinessMappings()
{
    if (qEnvironmentVariableIsSet("ONEGEN_TEST_ACQ_MODE"))
        QSKIP("The unwritable-mode run covers only its own refusal.");

    Fixture fixture;
    auto* client = qobject_cast<IFrameContextClient*>(fixture._controller.get());
    QVERIFY(client != nullptr);
    QCOMPARE(QString::fromLatin1(qobject_interface_iid<IFrameContextClient*>()),
             QStringLiteral("org.playground.DeviceRuntime.FrameContextClient/1"));

    const auto targets = fixture.discover();
    QCOMPARE(targets.result.error, DeviceConnectionError::None);
    const auto* device = targetOfKind(targets, DeviceConnectionTargetKind::Device, 0);
    QVERIFY(device != nullptr);
    const auto connected = fixture.connect(device->targetId);
    QVERIFY2(connected.error == DeviceConnectionError::None, connected.message.c_str());
    const std::string connectionId = connected.state->connectionId;
    const auto states = fixture.states();
    const auto cameraIt = std::find_if(states.begin(), states.end(),
        [&](const auto& st) { return st.connectionId == connectionId; });
    QVERIFY(cameraIt != states.end() && !cameraIt->sources.empty());
    const unsigned sourceIndex = cameraIt->sources.front().sourceIndex;

    // Null source must refuse both Single and Live without falling back to Local.
    client->setFrameContextSource({});
    const auto missingSingle = fixture.invoke([&](auto done) {
        return fixture._controller->requestSingle(connectionId, done);
    });
    QCOMPARE(missingSingle.error, DeviceConnectionError::BackendFailure);
    const auto missingLive = fixture.invoke([&](auto done) {
        return fixture._controller->requestLiveStart(connectionId, done);
    });
    QCOMPARE(missingLive.error, DeviceConnectionError::BackendFailure);
    QCOMPARE(fixture.frames(), 0);

    // Tracked context source verifies direct reservation reuse (0 copies) and NoReadyCredit drops.
    auto source = std::make_shared<ScriptedContextSource>();
    std::vector<const std::uint8_t*> deliveredPointers;
    std::mutex pointerMutex;
    fixture._controller->setFrameConsumer([&](DeviceFrame&& frame, unsigned int index) {
        fixture._frames.fetch_add(1);
        {
            std::lock_guard lock(fixture._framesMutex);
            ++fixture._framesByIndex[index];
        }
        if (frame.payload.hasImage()) {
            std::lock_guard lock(pointerMutex);
            deliveredPointers.push_back(frame.payload.images().front().payload.pixels.data());
        }
    });
    client->setFrameContextSource(source);

    // Direct Live: delivered pixels point directly into the reserved region with no Borrow rewrap.
    QCOMPARE(fixture.invoke([&](auto done) {
        return fixture._controller->requestLiveStart(connectionId, done);
    }).error, DeviceConnectionError::None);
    QVERIFY(waitFor([&] { return fixture.frames() >= 2; }, 10000));
    {
        std::lock_guard lock(pointerMutex);
        const auto& reserved = source->reservedPointers();
        QVERIFY(!deliveredPointers.empty());
        for (const auto* ptr : deliveredPointers) {
            QVERIFY(std::find(reserved.begin(), reserved.end(), ptr) != reserved.end());
        }
    }

    // Transient NoReadyCredit counts drop-before-copy without falling back to owned acquisition,
    // and recovers cleanly when ready credit returns.
    source->setError(GraphicsFrameError::NoReadyCredit);
    const auto failedBefore = fixture._controller->runtimeDiagnostics(sourceIndex).failed;
    QVERIFY(waitFor([&] {
        return fixture._controller->runtimeDiagnostics(sourceIndex).failed > failedBefore + 1;
    }, 10000));
    const int framesDuringBusy = fixture.frames();
    source->setError(GraphicsFrameError::None);
    QVERIFY(waitFor([&] { return fixture.frames() > framesDuringBusy; }, 10000));
    QCOMPARE(fixture.invoke([&](auto done) {
        return fixture._controller->requestLiveStop(connectionId, done);
    }).error, DeviceConnectionError::None);

    // ClassRefused drops only the refused frame: a refused Single fails once, and the next request
    // asks the source again instead of latching a refusal.
    source->setError(GraphicsFrameError::ClassRefused);
    const auto refusedSingle = fixture.invoke([&](auto done) {
        return fixture._controller->requestSingle(connectionId, done);
    });
    QCOMPARE(refusedSingle.error, DeviceConnectionError::BackendFailure);
    // A Single whose frame is dropped for a refusal completes at once with that refusal as its reason;
    // it never waits for a deadline or for the user to end it.
    const std::pair<GraphicsFrameError, const char*> singleRefusals[] = {
        {GraphicsFrameError::ClassRefused, "class refused"},
        {GraphicsFrameError::Capacity, "capacity exceeded"},
        {GraphicsFrameError::ClassNotPrepared, "class not prepared"},
    };
    for (const auto& [refusal, expectedReason] : singleRefusals) {
        source->setError(refusal);
        QElapsedTimer elapsed;
        elapsed.start();
        const auto refused = fixture.invoke([&](auto done) {
            return fixture._controller->requestSingle(connectionId, done);
        });
        QCOMPARE(refused.error, DeviceConnectionError::BackendFailure);
        QVERIFY2(QString::fromStdString(refused.message).contains(QLatin1String(expectedReason)),
                 refused.message.c_str());
        QVERIFY2(elapsed.elapsed() < 5000, "a refused Single must not wait for a deadline");
    }
    source->setError(GraphicsFrameError::None);
    const std::size_t callsBeforeRetry = source->calls();
    const int framesBeforeRetry = fixture.frames();
    QCOMPARE(fixture.invoke([&](auto done) {
        return fixture._controller->requestLiveStart(connectionId, done);
    }).error, DeviceConnectionError::None);
    QVERIFY(waitFor([&] { return fixture.frames() > framesBeforeRetry; }, 10000));
    QVERIFY(source->calls() > callsBeforeRetry);

    // A refusal in the middle of a Live run drops and counts each refused frame while the run
    // keeps acquiring; frames publish again once the Host accepts the class.
    for (const auto refusal : {GraphicsFrameError::ClassRefused, GraphicsFrameError::Capacity}) {
        const auto failedBeforeRefusal = fixture._controller->runtimeDiagnostics(sourceIndex).failed;
        source->setError(refusal);
        QVERIFY(waitFor([&] {
            return fixture._controller->runtimeDiagnostics(sourceIndex).failed > failedBeforeRefusal + 1;
        }, 10000));
        const int framesDuringRefusal = fixture.frames();
        source->setError(GraphicsFrameError::None);
        QVERIFY(waitFor([&] { return fixture.frames() > framesDuringRefusal; }, 10000));
        const auto liveStates = fixture.states();
        const auto liveIt = std::find_if(liveStates.begin(), liveStates.end(),
            [&](const auto& st) { return st.connectionId == connectionId; });
        QVERIFY(liveIt != liveStates.end() && liveIt->live);
    }
    QCOMPARE(fixture.invoke([&](auto done) {
        return fixture._controller->requestLiveStop(connectionId, done);
    }).error, DeviceConnectionError::None);

    // Injecting a fresh source still replaces the context source.
    client->setFrameContextSource(std::make_shared<GraphicsLocalFrameContextSource>());
    const int framesBeforeFresh = fixture.frames();
    const auto recoveredSingle = fixture.invoke([&](auto done) {
        return fixture._controller->requestSingle(connectionId, done);
    });
    QVERIFY2(recoveredSingle.error == DeviceConnectionError::None, recoveredSingle.message.c_str());
    QCOMPARE(fixture.frames(), framesBeforeFresh + 1);

    QCOMPARE(fixture.disconnect(connectionId).error, DeviceConnectionError::None);
}

void OneGenSourceControllerTests::staleDirectRunBindingIsRefusedAndCounted()
{
    if (qEnvironmentVariableIsSet("ONEGEN_TEST_ACQ_MODE"))
        QSKIP("The unwritable-mode run covers only its own refusal.");

    Fixture fixture;
    auto source = std::make_shared<ScriptedContextSource>();
    fixture._controller->setFrameContextSource(source);

    std::vector<std::string> deliveredFrameIds;
    std::mutex deliveredMutex;
    std::atomic<int> deliveredCount{0};
    fixture._controller->setFrameConsumer([&](DeviceFrame&& frame, unsigned int index) {
        deliveredCount.fetch_add(1, std::memory_order_relaxed);
        fixture._frames.fetch_add(1);
        {
            std::lock_guard lock(fixture._framesMutex);
            ++fixture._framesByIndex[index];
        }
        std::lock_guard lock(deliveredMutex);
        deliveredFrameIds.push_back(frame.payload.metadata().frameId);
    });

    const auto targets = fixture.discover();
    QCOMPARE(targets.result.error, DeviceConnectionError::None);
    const auto* device = targetOfKind(targets, DeviceConnectionTargetKind::Device, 0);
    QVERIFY(device != nullptr);
    const auto connected = fixture.connect(device->targetId);
    QVERIFY2(connected.error == DeviceConnectionError::None, connected.message.c_str());
    const std::string connectionId = connected.state->connectionId;
    const auto disconnectGuard = qScopeGuard([&] {
        (void)fixture.invoke([&](auto done) { return fixture._controller->requestLiveStop(connectionId, done); });
        (void)fixture.disconnect(connectionId);
    });

    const auto states = fixture.states();
    const auto cameraIt = std::find_if(states.begin(), states.end(),
        [&](const auto& st) { return st.connectionId == connectionId; });
    QVERIFY(cameraIt != states.end() && !cameraIt->sources.empty());
    const unsigned sourceIndex = cameraIt->sources.front().sourceIndex;

    QCOMPARE(fixture._controller->children_.size(), std::size_t{1});
    const auto& childEntry = fixture._controller->children_.begin()->second;
    OneGenSourceController* camera = childEntry.controller.get();
    QVERIFY(camera != nullptr);
    const auto lease = camera->deviceLease();
    QVERIFY(lease != nullptr);

    // Arm run N and hold an open direct reservation before stopping and rearming to run N+1.
    camera->configureDirectSink(*lease, childEntry.label);
    auto sinkN = std::const_pointer_cast<onegen::producer::DirectLeaseSink>(camera->lease_sink_);
    QVERIFY(sinkN != nullptr);
    const auto runN = camera->active_direct_run_;
    QVERIFY(runN != nullptr);

    onegen::detail::DirectReservation staleReservation;
    QCOMPARE(sinkN->reserve(staleReservation), onegen::detail::ReserveStatus::Reserved);
    QVERIFY(!staleReservation.destination.empty());
    std::fill_n(staleReservation.destination.data(),
                std::min<std::size_t>(staleReservation.destination.size(), 16U),
                std::uint8_t{0x3C});

    // Stop run N and start live acquisition on run N+1 before publishing the run N reservation.
    sinkN->request_stop();
    camera->stopOwnAcquisition();
    QCOMPARE(fixture.invoke([&](auto done) {
        return fixture._controller->requestLiveStart(connectionId, done);
    }).error, DeviceConnectionError::None);
    QVERIFY(waitFor([&] { return deliveredCount.load() >= 1; }, 10000));
    QVERIFY(camera->active_direct_run_ != nullptr);
    QVERIFY(camera->active_direct_run_.get() != runN.get());

    const auto rejectedBefore = camera->rejected_frames_.load(std::memory_order_acquire);
    const auto diagFailedBefore = fixture._controller->runtimeDiagnostics(sourceIndex).failed;

    onegen::Frame staleMeta;
    staleMeta.payload_type = 1U;
    staleMeta.pixel_format = 0x01080001ULL;
    staleMeta.width = 4;
    staleMeta.height = 4;
    staleMeta.stride = 4;
    staleMeta.frame_id = 987654ULL;
    sinkN->publish(staleReservation, staleMeta, 16U);
    staleReservation.owner.reset();

    QCOMPARE(camera->rejected_frames_.load(std::memory_order_acquire), rejectedBefore + 1U);
    QVERIFY(fixture._controller->runtimeDiagnostics(sourceIndex).failed >= diagFailedBefore + 1U);

    const int countAfterStale = deliveredCount.load();
    QVERIFY(waitFor([&] { return deliveredCount.load() >= countAfterStale + 2; }, 10000));
    {
        std::lock_guard lock(deliveredMutex);
        QVERIFY(std::find(deliveredFrameIds.begin(), deliveredFrameIds.end(), std::string("987654"))
                == deliveredFrameIds.end());
    }

    QCOMPARE(fixture.invoke([&](auto done) {
        return fixture._controller->requestLiveStop(connectionId, done);
    }).error, DeviceConnectionError::None);
}

void OneGenSourceControllerTests::stopBeforeDirectCompletionReleasesOnLiveLoopAndRestarts()
{
    if (qEnvironmentVariableIsSet("ONEGEN_TEST_ACQ_MODE"))
        QSKIP("The unwritable-mode run covers only its own refusal.");

    Fixture fixture;
    auto source = std::make_shared<ScriptedContextSource>();
    source->setCredits(1U);
    fixture._controller->setFrameContextSource(source);

    std::atomic<int> deliveredCount{0};
    fixture._controller->setFrameConsumer([&](DeviceFrame&&, unsigned int index) {
        deliveredCount.fetch_add(1, std::memory_order_relaxed);
        fixture._frames.fetch_add(1);
        std::lock_guard lock(fixture._framesMutex);
        ++fixture._framesByIndex[index];
    });

    const auto targets = fixture.discover();
    QCOMPARE(targets.result.error, DeviceConnectionError::None);
    const auto* device = targetOfKind(targets, DeviceConnectionTargetKind::Device, 0);
    QVERIFY(device != nullptr);
    const auto connected = fixture.connect(device->targetId);
    QVERIFY2(connected.error == DeviceConnectionError::None, connected.message.c_str());
    const std::string connectionId = connected.state->connectionId;
    const auto disconnectGuard = qScopeGuard([&] {
        (void)fixture.invoke([&](auto done) { return fixture._controller->requestLiveStop(connectionId, done); });
        (void)fixture.disconnect(connectionId);
    });

    QCOMPARE(fixture._controller->children_.size(), std::size_t{1});
    const auto& childEntry = fixture._controller->children_.begin()->second;
    OneGenSourceController* camera = childEntry.controller.get();
    QVERIFY(camera != nullptr);
    const auto lease = camera->deviceLease();
    QVERIFY(lease != nullptr);

    camera->configureDirectSink(*lease, childEntry.label);
    auto sink = std::const_pointer_cast<onegen::producer::DirectLeaseSink>(camera->lease_sink_);
    QVERIFY(sink != nullptr);

    std::mutex loopMutex;
    std::condition_variable loopCv;
    bool reservationOpen = false;
    bool allowCancel = false;
    std::thread::id liveLoopId{};
    onegen::detail::ReserveStatus reserveStatus = onegen::detail::ReserveStatus::NoPool;

    std::thread liveLoop([&] {
        liveLoopId = std::this_thread::get_id();
        onegen::detail::DirectReservation res;
        reserveStatus = sink->reserve(res);
        {
            std::lock_guard lock(loopMutex);
            reservationOpen = true;
        }
        loopCv.notify_one();
        {
            std::unique_lock lock(loopMutex);
            loopCv.wait(lock, [&] { return allowCancel; });
        }
        sink->cancel(res, onegen::detail::CancelCause::Stop);
        res.owner.reset();
    });

    const auto joinGuard = qScopeGuard([&] {
        {
            std::lock_guard lock(loopMutex);
            allowCancel = true;
        }
        loopCv.notify_all();
        if (liveLoop.joinable()) liveLoop.join();
    });

    {
        std::unique_lock lock(loopMutex);
        QVERIFY(loopCv.wait_for(lock, std::chrono::seconds(5), [&] { return reservationOpen; }));
    }
    QCOMPARE(reserveStatus, onegen::detail::ReserveStatus::Reserved);
    QCOMPARE(source->aliveContexts(), 1);
    QCOMPARE(source->aliveAllocations(), 1);
    QCOMPARE(source->remainingCredits(), std::optional<std::size_t>{0U});

    // Stop while the single credit is exhausted and the direct reservation is still unsealed;
    // stop must return promptly without publishing or waiting for another credit.
    QElapsedTimer stopTimer;
    stopTimer.start();
    sink->request_stop();
    camera->stopOwnAcquisition();
    QVERIFY2(stopTimer.elapsed() < 500, qPrintable(QString("stop took %1 ms").arg(stopTimer.elapsed())));
    QCOMPARE(deliveredCount.load(), 0);
    QCOMPARE(sink->counters().published, std::uint64_t{0});

    {
        std::lock_guard lock(loopMutex);
        allowCancel = true;
    }
    loopCv.notify_all();
    liveLoop.join();

    QCOMPARE(source->aliveAllocations(), 0);
    QCOMPARE(source->aliveContexts(), 0);
    QCOMPARE(source->lastAllocationReleaseThread(), liveLoopId);
    QCOMPARE(source->lastContextReleaseThread(), liveLoopId);
    QCOMPARE(deliveredCount.load(), 0);
    QCOMPARE(sink->counters().published, std::uint64_t{0});

    // Restore credits and verify a following Live starts and delivers frames cleanly.
    source->setCredits(std::nullopt);
    QCOMPARE(fixture.invoke([&](auto done) {
        return fixture._controller->requestLiveStart(connectionId, done);
    }).error, DeviceConnectionError::None);
    QVERIFY(waitFor([&] { return deliveredCount.load() >= 2; }, 10000));
    QCOMPARE(fixture.invoke([&](auto done) {
        return fixture._controller->requestLiveStop(connectionId, done);
    }).error, DeviceConnectionError::None);
}

void OneGenSourceControllerTests::lateCallbackAfterRearmIsIgnored()
{
    if (qEnvironmentVariableIsSet("ONEGEN_TEST_ACQ_MODE"))
        QSKIP("The unwritable-mode run covers only its own refusal.");

    Fixture fixture;
    auto source = std::make_shared<ScriptedContextSource>();
    fixture._controller->setFrameContextSource(source);

    std::atomic<int> deliveredCount{0};
    fixture._controller->setFrameConsumer([&](DeviceFrame&&, unsigned int index) {
        deliveredCount.fetch_add(1, std::memory_order_relaxed);
        fixture._frames.fetch_add(1);
        std::lock_guard lock(fixture._framesMutex);
        ++fixture._framesByIndex[index];
    });

    const auto targets = fixture.discover();
    QCOMPARE(targets.result.error, DeviceConnectionError::None);
    const auto* device = targetOfKind(targets, DeviceConnectionTargetKind::Device, 0);
    QVERIFY(device != nullptr);
    const auto connected = fixture.connect(device->targetId);
    QVERIFY2(connected.error == DeviceConnectionError::None, connected.message.c_str());
    const std::string connectionId = connected.state->connectionId;
    const auto disconnectGuard = qScopeGuard([&] {
        (void)fixture.invoke([&](auto done) { return fixture._controller->requestLiveStop(connectionId, done); });
        (void)fixture.disconnect(connectionId);
    });

    QCOMPARE(fixture._controller->children_.size(), std::size_t{1});
    const auto& childEntry = fixture._controller->children_.begin()->second;
    OneGenSourceController* camera = childEntry.controller.get();
    QVERIFY(camera != nullptr);
    const auto lease = camera->deviceLease();
    QVERIFY(lease != nullptr);

    // Arm run N, capture its acquisition callback carrying CallbackGate::Token, then stop and rearm to run N+1.
    camera->configureDirectSink(*lease, childEntry.label);
    QVERIFY(camera->callback_gate_ != nullptr);
    const auto oldToken = camera->callback_gate_->token();
    const auto lateAcquisitionCallback = camera->makeAcquisitionCallback(childEntry.label, oldToken);
    QVERIFY(camera->lease_sink_ != nullptr);

    camera->stopOwnAcquisition();
    camera->configureDirectSink(*lease, childEntry.label);
    QVERIFY(camera->callback_gate_ != nullptr);
    QVERIFY(camera->callback_gate_->token() != oldToken);

    const std::size_t callsBefore = source->calls();
    const int framesBefore = deliveredCount.load();
    const int aliveBefore = source->aliveContexts();
    const auto publishedBefore = camera->lease_sink_->counters().published;

    // Late acquisition callback carrying the stale token must be ignored without reservation or beginFrame.
    onegen::Frame lateFrame;
    lateFrame.payload_type = 1U;
    lateFrame.pixel_format = 0x01080001ULL;
    lateFrame.width = 4;
    lateFrame.height = 4;
    lateFrame.stride = 4;
    lateFrame.frame_id = 777ULL;
    lateFrame.payload.assign(16U, std::uint8_t{0x2A});
    lateAcquisitionCallback(lateFrame);

    QCOMPARE(source->calls(), callsBefore);
    QCOMPARE(source->aliveContexts(), aliveBefore);
    QCOMPARE(source->aliveAllocations(), 0);
    QCOMPARE(camera->lease_sink_->counters().held, std::uint32_t{0});
    QCOMPARE(camera->lease_sink_->counters().published, publishedBefore);
    QCOMPARE(deliveredCount.load(), framesBefore);

    // The rearmed run N+1 must still start and deliver frames unaffected.
    QCOMPARE(fixture.invoke([&](auto done) {
        return fixture._controller->requestLiveStart(connectionId, done);
    }).error, DeviceConnectionError::None);
    QVERIFY(waitFor([&] { return deliveredCount.load() >= framesBefore + 2; }, 10000));
    QVERIFY(source->calls() > callsBefore);
    QCOMPARE(fixture.invoke([&](auto done) {
        return fixture._controller->requestLiveStop(connectionId, done);
    }).error, DeviceConnectionError::None);
}

void OneGenSourceControllerTests::captureMetadataFollowsBufferFacts()
{
    if (qEnvironmentVariableIsSet("ONEGEN_TEST_ACQ_MODE"))
        QSKIP("The unwritable-mode run covers only its own refusal.");
    EnvironmentVariable devices("ONEGEN_SYNTHETIC_DEVICES", "1");
    EnvironmentVariable type("ONEGEN_SYNTHETIC_INTERFACE_TYPE", "CXP");

    struct Captured {
        unsigned int sourceIndex = 0;
        std::uint64_t sequence = 0;
        DeviceFrameMetadata metadata;
        DeviceFrameFieldDictionary dictionary;
        std::string graphicsFrameId;
    };
    std::mutex captureMutex;
    std::vector<Captured> captured;
    const auto capturedCount = [&] {
        std::lock_guard lock(captureMutex);
        return captured.size();
    };
    const auto captureAt = [&](const std::size_t index) {
        std::lock_guard lock(captureMutex);
        return captured.at(index);
    };
    {
        Fixture fixture;
        const auto controls = syntheticControls();
        QVERIFY2(controls->validValue, "The synthetic producer test controls are unavailable.");
        controls->clearCaptureFacts();
        fixture._controller->setFrameConsumer([&](DeviceFrame&& frame, unsigned int index) {
            Captured item;
            item.sourceIndex = index;
            item.sequence = frame.frameSeq;
            item.metadata = frame.metadata;
            item.dictionary = frame.frameFieldDictionary;
            item.graphicsFrameId = frame.payload.metadata().frameId;
            std::lock_guard lock(captureMutex);
            captured.push_back(std::move(item));
        });

        const auto targets = fixture.discover();
        QCOMPARE(targets.result.error, DeviceConnectionError::None);
        const auto* device = targetOfKind(targets, DeviceConnectionTargetKind::Device, 0);
        QVERIFY(device != nullptr);
        const auto connected = fixture.connect(device->targetId);
        QVERIFY2(connected.error == DeviceConnectionError::None, connected.message.c_str());
        const std::string connectionId = connected.state->connectionId;
        QVERIFY(connected.state && !connected.state->sources.empty());
        const unsigned int sourceIndex = connected.state->sources.front().sourceIndex;

        // Owned Single path: native frame ID and raw ticks come from the same buffer, not the
        // normalized nanoseconds or the worker sequence.
        QVERIFY2(fixture.invoke([&](auto done) {
            return fixture._controller->requestSingle(connectionId, done);
        }).error == DeviceConnectionError::None, "Single did not complete.");
        QCOMPARE(capturedCount(), std::size_t{1});
        {
            const auto item = captureAt(0);
            QCOMPARE(item.sourceIndex, sourceIndex);
            QCOMPARE(item.sequence, std::uint64_t{0});
            QVERIFY2(captureFieldsMatch(item.metadata, item.dictionary, true, 1, true, 1007),
                "Owned frame metadata did not preserve the raw buffer facts.");
            QCOMPARE(item.graphicsFrameId, std::string("1"));
        }

        // Direct Live path carries the same two fields per buffer.
        const auto liveStart = fixture.invoke([&](auto done) {
            return fixture._controller->requestLiveStart(connectionId, done);
        });
        QVERIFY2(liveStart.error == DeviceConnectionError::None, liveStart.message.c_str());
        QVERIFY(waitFor([&] { return capturedCount() >= 3; }, 30000));
        QCOMPARE(fixture.invoke([&](auto done) {
            return fixture._controller->requestLiveStop(connectionId, done);
        }).error, DeviceConnectionError::None);
        const auto liveCount = capturedCount();
        QVERIFY(liveCount > 1);
        for (std::size_t index = 1; index < liveCount; ++index) {
            const auto item = captureAt(index);
            QCOMPARE(item.sourceIndex, sourceIndex);
            QVERIFY(item.dictionary.same(standardDeviceFrameFieldDictionary()));
            std::uint64_t frameId = 0;
            std::uint64_t ticks = 0;
            QVERIFY2(readCaptureUInt64(item.metadata, item.dictionary,
                    deviceFrameFieldCaptureFrameName, &frameId),
                "Direct frame metadata omitted the native frame ID.");
            QVERIFY2(readCaptureUInt64(item.metadata, item.dictionary,
                    deviceFrameFieldCaptureTimestampTicksName, &ticks),
                "Direct frame metadata omitted the raw timestamp ticks.");
            QVERIFY(frameId > 0);
            QCOMPARE(ticks, std::uint64_t{1000} + frameId * 7U);
            QVERIFY(ticks != std::uint64_t{2000} + frameId * 9U);
            QCOMPARE(item.graphicsFrameId, std::to_string(frameId));
        }

        // Valid zero is present on both delivery paths and does not substitute timestamp_ns.
        controls->setCaptureFacts(0, true, 0, true, 0, true, 777);
        QVERIFY2(fixture.invoke([&](auto done) {
            return fixture._controller->requestSingle(connectionId, done);
        }).error == DeviceConnectionError::None, "Zero-fact Single did not complete.");
        const auto zeroSingleIndex = capturedCount() - 1;
        const auto zeroSingle = captureAt(zeroSingleIndex);
        QVERIFY2(captureFieldsMatch(zeroSingle.metadata, zeroSingle.dictionary, true, 0, true, 0),
            "Valid zero facts were omitted or replaced by normalized time.");
        const auto zeroLiveBefore = capturedCount();
        const auto zeroLiveStart = fixture.invoke([&](auto done) {
            return fixture._controller->requestLiveStart(connectionId, done);
        });
        QVERIFY2(zeroLiveStart.error == DeviceConnectionError::None, zeroLiveStart.message.c_str());
        QVERIFY(waitFor([&] { return capturedCount() >= zeroLiveBefore + 2; }, 30000));
        QCOMPARE(fixture.invoke([&](auto done) {
            return fixture._controller->requestLiveStop(connectionId, done);
        }).error, DeviceConnectionError::None);
        const auto zeroLiveEnd = capturedCount();
        for (std::size_t index = zeroLiveBefore; index < zeroLiveEnd; ++index) {
            const auto item = captureAt(index);
            QVERIFY2(captureFieldsMatch(item.metadata, item.dictionary, true, 0, true, 0),
                "Direct path did not retain valid zero facts.");
        }

        // Unsupported buffer commands are missing: no field is synthesized from timestamp_ns.
        controls->setCaptureFacts(0, false, 123, false, 456, true, 789);
        QVERIFY2(fixture.invoke([&](auto done) {
            return fixture._controller->requestSingle(connectionId, done);
        }).error == DeviceConnectionError::None, "Missing-fact Single did not complete.");
        const auto missingSingle = captureAt(capturedCount() - 1);
        QVERIFY2(captureFieldsMatch(missingSingle.metadata, missingSingle.dictionary,
                false, 0, false, 0),
            "Missing buffer facts were synthesized.");
        QVERIFY(missingSingle.dictionary.same(standardDeviceFrameFieldDictionary()));
        const auto missingLiveBefore = capturedCount();
        const auto missingLiveStart = fixture.invoke([&](auto done) {
            return fixture._controller->requestLiveStart(connectionId, done);
        });
        QVERIFY2(missingLiveStart.error == DeviceConnectionError::None,
            missingLiveStart.message.c_str());
        QVERIFY(waitFor([&] { return capturedCount() >= missingLiveBefore + 2; }, 30000));
        QCOMPARE(fixture.invoke([&](auto done) {
            return fixture._controller->requestLiveStop(connectionId, done);
        }).error, DeviceConnectionError::None);
        const auto missingLiveEnd = capturedCount();
        for (std::size_t index = missingLiveBefore; index < missingLiveEnd; ++index) {
            const auto item = captureAt(index);
            QVERIFY2(captureFieldsMatch(item.metadata, item.dictionary, false, 0, false, 0),
                "Direct path synthesized missing buffer facts.");
            QVERIFY(item.dictionary.same(standardDeviceFrameFieldDictionary()));
        }
        controls->clearCaptureFacts();
    }

    // Retained metadata and dictionary handles stay owned and unchanged after the fixture closes.
    QVERIFY(capturedCount() >= 6);
    const auto first = captureAt(0);
    QVERIFY2(captureFieldsMatch(first.metadata, first.dictionary, true, 1, true, 1007),
        "Retained metadata changed after the session ended.");
    QVERIFY(first.dictionary.same(standardDeviceFrameFieldDictionary()));
}

void OneGenSourceControllerTests::captureMetadataSourceMapping()
{
    if (qEnvironmentVariableIsSet("ONEGEN_TEST_ACQ_MODE"))
        QSKIP("The unwritable-mode run covers only its own refusal.");
    EnvironmentVariable devices("ONEGEN_SYNTHETIC_DEVICES", "2");
    EnvironmentVariable type("ONEGEN_SYNTHETIC_INTERFACE_TYPE", "CXP");

    struct Captured {
        unsigned int sourceIndex = 0;
        DeviceFrameMetadata metadata;
        DeviceFrameFieldDictionary dictionary;
        std::string graphicsFrameId;
    };
    std::mutex captureMutex;
    std::vector<Captured> captured;
    const auto snapshot = [&] {
        std::lock_guard lock(captureMutex);
        return captured;
    };

    Fixture fixture;
    fixture._controller->setFrameConsumer([&](DeviceFrame&& frame, unsigned int index) {
        Captured item;
        item.sourceIndex = index;
        item.metadata = frame.metadata;
        item.dictionary = frame.frameFieldDictionary;
        item.graphicsFrameId = frame.payload.metadata().frameId;
        std::lock_guard lock(captureMutex);
        captured.push_back(std::move(item));
    });

    const auto targets = fixture.discover();
    QCOMPARE(targets.result.error, DeviceConnectionError::None);
    const auto* firstDevice = targetOfKind(targets, DeviceConnectionTargetKind::Device, 1);
    const auto* secondDevice = targetOfKind(targets, DeviceConnectionTargetKind::Device, 0);
    QVERIFY(firstDevice && secondDevice);
    const auto first = fixture.connect(firstDevice->targetId);
    QVERIFY2(first.error == DeviceConnectionError::None, first.message.c_str());
    const auto second = fixture.connect(secondDevice->targetId);
    QVERIFY2(second.error == DeviceConnectionError::None, second.message.c_str());
    const auto controls = syntheticControls();
    QVERIFY2(controls->validValue, "The synthetic producer test controls are unavailable.");
    controls->setCaptureFacts(0, true, 100, true, 1100, true, 9000);
    controls->setCaptureFacts(1, true, 200, true, 2200, true, 9100);
    const std::string firstConnection = first.state->connectionId;
    const std::string secondConnection = second.state->connectionId;
    const auto states = fixture.states();
    const auto sourceIndexFor = [&](const std::string& connectionId) -> unsigned int {
        const auto found = std::find_if(states.begin(), states.end(), [&](const auto& state) {
            return state.connectionId == connectionId;
        });
        return found != states.end() && !found->sources.empty()
            ? found->sources.front().sourceIndex : 9999U;
    };
    const unsigned int firstIndex = sourceIndexFor(firstConnection);
    const unsigned int secondIndex = sourceIndexFor(secondConnection);
    QVERIFY(firstIndex != secondIndex);
    QCOMPARE(firstIndex, 0U);
    QCOMPARE(secondIndex, 1U);

    QVERIFY2(fixture.invoke([&](auto done) {
        return fixture._controller->requestSingle(firstConnection, done);
    }).error == DeviceConnectionError::None, "First camera Single did not complete.");
    QVERIFY2(fixture.invoke([&](auto done) {
        return fixture._controller->requestSingle(secondConnection, done);
    }).error == DeviceConnectionError::None, "Second camera Single did not complete.");
    {
        const auto frames = snapshot();
        QCOMPARE(frames.size(), std::size_t{2});
        QCOMPARE(frames[0].sourceIndex, firstIndex);
        QVERIFY2(captureFieldsMatch(frames[0].metadata, frames[0].dictionary,
                true, 200, true, 2200),
            "First composite source lost its connection's capture facts.");
        QCOMPARE(frames[0].graphicsFrameId, std::string("200"));
        QCOMPARE(frames[1].sourceIndex, secondIndex);
        QVERIFY2(captureFieldsMatch(frames[1].metadata, frames[1].dictionary,
                true, 100, true, 1100),
            "Second composite source lost its connection's capture facts.");
        QCOMPARE(frames[1].graphicsFrameId, std::string("100"));
    }

    fixture._controller->start();
    QVERIFY(waitFor([&] { return snapshot().size() >= 6; }, 30000));
    fixture._controller->stop();
    const auto frames = snapshot();
    QVERIFY(frames.size() >= 6);
    for (const auto& item : frames) {
        QVERIFY(item.dictionary.same(standardDeviceFrameFieldDictionary()));
        if (item.sourceIndex == firstIndex) {
            QVERIFY2(captureFieldsMatch(item.metadata, item.dictionary, true, 200, true, 2200),
                "First composite source was mismatched during Live.");
            QCOMPARE(item.graphicsFrameId, std::string("200"));
        } else {
            QCOMPARE(item.sourceIndex, secondIndex);
            QVERIFY2(captureFieldsMatch(item.metadata, item.dictionary, true, 100, true, 1100),
                "Second composite source was mismatched during Live.");
            QCOMPARE(item.graphicsFrameId, std::string("100"));
        }
    }
    controls->clearCaptureFacts();
    (void)fixture.disconnect(firstConnection);
    (void)fixture.disconnect(secondConnection);
}

void OneGenSourceControllerTests::cleanupTestCase()
{
    _controller.reset();
    if (_coordinator) _coordinator->shutdown();
}

QTEST_GUILESS_MAIN(OneGenSourceControllerTests)
#include "SourceControllerTest.moc"
