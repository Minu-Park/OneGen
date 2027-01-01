# Release Notes

## Unreleased

- Preserve independently reported A/B Scan3d calibration facts and refuse conflicting partial capture transforms instead of reinstating stale metric grid axes from the acquisition snapshot.

- Associate Range intensity and confidence by unambiguous reported component purpose, preserving independently delivered scalar images instead of overwriting auxiliary fields in multipart arrival order.

- Preserve a reported zero delivered count instead of reading intended buffer size as current samples, and bound a short image by its reported chunk boundary. Keep missing RGB planar slots and declared multipart sibling facts without fabricating bytes.

- Treat a scale of 0 of a Scan3d axis as no calibration, like a scale that is not a number. A Range of C alone keeps its codes without a unit. Before, all heights became one value. The rows of a `CalibratedAC` or `RectifiedAC` profile can still have a B scale of 0, because the device can stand still between them.

- Deliver the original samples of each part and let images and Ranges refer to them. Nothing is unpacked, swapped, padded or rounded:
  - Packed, planar and big-endian data are shown and measured as they arrive, odd-width GigE `Packed` images included. More formats have an image now, for example planar RGB8, RGB10, RGB12 and RGB16, and `Mono8s`.
  - Coordinates keep their type, with scale and offset in double precision. Only depth from disparity and points from spherical or cylindrical coordinates are calculated.
  - Bit depths are those of the samples, for example 12 instead of 16.
  - Samples that did not arrive are invalid instead of zero. A contradictory row stride, or a Range that is too large, leaves only the originals.
  - A Confidence part that belongs to no Range is shown as an image named `Confidence`; `Confidence32f` stays a pixel grid of its numbers.
  - A Range claims a length unit only when the camera reports one. It said millimeters before.
  - Samples of several bytes whose byte order the producer does not report are read as before, and their capture information says `byteOrderAssumed`.

- Report a producer refused before load by the module guard as a structural discovery problem with no targets instead of a hard search failure, so healthy producers keep their results and a per-producer worker stays partial; load, initialization and enumeration failures remain hard errors. The module guard and its conflict and missing-import checks are unchanged. Discovery tests cover the refusal classification, healthy sibling results, hard failures and the plugin's empty partial report.
- Keep the image of a chunk payload when the producer cannot answer `BUFFER_INFO_IMAGEPRESENT`, as the pylon GEV producer does not: acquisition distinguishes a missing answer from a reported absence and resolves only the missing one from a bounded chunk descriptor at the image offset or the complete declared image inside the delivered bytes and inside the earliest valid image end, never from buffer capacity alone, never for an incomplete buffer and never from a layout whose stride overflows, on the owned, direct and in-place routes. A payload that reports no image is still rejected. Synthetic-producer tests cover both outcomes; checking a real camera in chunk mode with both the pylon GEV and Gigelink producers remains pending.

- Let the producer receive Live images straight into Playground's frame memory, so an image is not copied any more. Producers that do not accept foreign buffers work as before, and the log says why frames are copied.

- Show GigE `Packed` images of an odd width with all their rows and without a shift. Their rows follow each other inside a byte, and producers report fewer rows than they deliver.

- Give a frame the number that the device reports as its frame index, zero included, and set none without one.

- State X/Y scales and offsets only for a range with a uniform physical grid. Ranges with explicit X/Y from a device that measures in meters or inches, and rectified polar ranges, carried a pitch that did not apply.

- Name the parameter scope of the selected stream `DataStream` in every session. It was `DataStream:<index>:<generation>`, which changed with every stream selection, so scripts and favorites lost their stream parameters. A failed stream selection no longer leaves the parameters of the closed stream behind. They appear again as soon as the selected stream opens.

- Mark an incomplete frame in its capture information (`incomplete`, `receivedBytes`, `expectedBytes`). It is still shown, but no longer looks like a complete one to a consumer.

- State the capture time in nanoseconds when the producer reports them, otherwise in device ticks with their rate when the device reports it. Fill in camera vendor, model and serial number, and the exposure time when the frame carries it as chunk data.

- Send nothing to the standard streams from code that runs inside the plugin, because a user never sees them. Messages of closing the producers now reach the log. The `ONEGEN_SINGLE_DIAGNOSTICS_DIR` and `ONEGEN_DIAGNOSTIC_CHUNK_*` diagnostics are removed.

- Mark a range without physical X/Y, and the preview of a confidence map, only as a pixel grid. They also carried X/Y scales that are not a number, which a `GraphicsFrame` refuses.

- Read a camera whose enumeration feature has a value that is none of its entries, as an unconfigured camera can report. The feature shows no value and can be set. The device process crashed before.

- Keep Live and Single available after a capture. A camera locks `AcquisitionMode` while it captures, and that was reported as a camera that cannot capture, so Live could neither be stopped from the device panel nor be started again. A camera with a fixed `AcquisitionMode` can capture in that mode.

- Notice a camera that loses its power or cable, while idle, during Live and during a waiting Single. It is shown as disconnected after about four seconds and can be connected again when it is back.

- Ship the license files of the GenICam runtime (`License_ReadMe.txt`, `GenICam_License.pdf` and the licenses of its third-party code) next to its libraries in the plugin package. The GenICam license requires them.

- Report a Single or Live that the camera or the producer did not end cleanly instead of showing a normal stop. The next start opens a new stream. Starting Live no longer ends at once when it had to open its stream anew, for example because the payload had grown.

- Port the Playground plugin to Plugin SDK v1: devices are declared with `playground_add_device_plugin()` (module `OneGenPlugin`, id `onegen`, version 0.5.0, `SUPPORTS_3D` and `GENTL_PRODUCERS` unchanged, subtitle `GenTL / GenApi`), GenTL Interfaces are parent devices and cameras their children with readable producer/interface/device ids, parameters come from the five GenApi scopes with stream selection as a choice parameter, copy/restore settings are actions, and the standard panel replaces the package QML. The old source controller, parameter control, tools, session and package files are deleted; frame conversion behavior (images, multipart ranges, confidence, packed formats and repaired data) is unchanged and now writes through `GraphicsFrameBuilder` with frame id and device timestamp in the frame.


- Preserve standard PFNC Mono14p as a typed 14-bit packed image in the Playground adapter, including the direct frame path when its rows are byte-aligned.

- Add standalone core GitHub Actions validation across Linux, Windows and macOS (`core-validation.yml` and `.github/scripts/check_core.py`) covering the full core CTest roster with EMVA GenICam package caching.

- Publish checked standard frame metadata with the standard revision-1 dictionary on device frames. `capture.frameId` and `capture.timestampTicks` come from the same GenTL buffer, preserve valid zero values, and are omitted when the producer does not report them; raw timestamp ticks remain distinct from normalized nanoseconds and the adapter sequence. Frame ID and timestamp facts require a valid GenTL integer type with its exact reported size, so pointer, boolean, zero-length and mismatched-size results are omitted while unrelated generic buffer fields keep their existing reading. The fields are attached on owned and direct frame delivery paths and survive child-to-composite source mapping.

- Implement optional read-only `IDeviceParameterQuery/1.0` on the OneGen controller: exact live connection and case-sensitive scope/name filters over RemoteDevice, current DataStream generation, Device, Interface and System/TL scopes, bounded 128-descriptor pages with read-only failures, coherent inventory revision covering added, removed and reordered exact targets (scope, name and selectors) plus reconnect, while descriptor-only changes advance only the leaf revision below another leaf's maximum, scoped module observation without public-inventory fallback, and no selector, connection, acquisition or stream-selection side effects. Query storage keeps only ordered scope/name/selector keys for live supported scopes, shares one nonzero empty-inventory revision per connection for missing scopes, retires obsolete DataStream generations without reusing revisions, treats absent optional Interface/System/TL maps as empty, and fails real optional-map enumeration errors instead of returning partial wildcard success. The same query path reports `parameters.query` through capability discovery; optional parameter batch, event and structured-value capabilities remain unimplemented.

- Deliver the frame payload and producer sequence through DeviceFrame in the device adapter.

- Move failed GenTL port-read diagnostics from warning to debug and carry the read code, address, transfer sizes and producer error detail in the thrown exception, so optional feature probes around Live start/stop no longer flood System Logs while real read failures keep the cause.

- Snapshot each parameter-inventory node once with cached selector context, reuse the module 1 observation instead of a second per-node observe, replace the per-node DataStream observation erase scan with one pass, and make the initial change-subscription inventory cancellable between node reads so releasing a subscription stops stale work without waiting for the full inventory or leaving admission busy.

- Preserve camera keys while ordering connection snapshots by source index, avoiding repeated reverse lookups.

- Reuse the device key within each camera connection phase and remove an unused discovery error setter. Connection and recovery behavior is unchanged.

- Ship the contract-2 full-panel QML (`ui/DevicePanel.qml`) composed from the Host `Playground.DevicePanel` Hierarchical panel, with the declared `onegen.*` actions rendering in the Host header declared-actions row and invoking through the bridge: Interface/Camera inventory selection, per-connection lifecycle glyphs, aggregate start/stop over every streaming camera (the session `source.start`/`source.stop` route), declared actions and the counter status bar. Prompts, faults, failures and active operations stay in the Host safety frame; the native panel remains the fallback.

- Implement `IDeviceRuntime::requestDeviceTargets` from the retained camera discovery and the coordinator's Interface list, so reading the catalog no longer creates a session. Requires Core with the session-free catalog read in `IDeviceRuntime/8.0`.

- Fit device data into the GraphicsEngine format and publish it instead of rejecting it for validation: unknown PFNC maps to the nearest format or raw Mono8, short buffers are zero-filled at the declared size, stride mismatches are rewritten row by row, an incomplete buffer keeps its declared height with a zero-filled tail, a bad or uncalibrated part never removes another part, transport descriptors outside the delivered data are repaired, and every fit is counted in a fixed per-frame anomaly record reported through the existing sinks and a rate-limited warning; a refused Single already completes at once with the refusal reason and is now pinned by a test.

- Drop a frame refused by the frame context (ClassRefused or Capacity) without latching a refusal so the run continues and the next frame asks again, byte-swap big-endian 16/32-bit direct images in place, and skip only the multipart part that overflows or fails to write while recording it as dropped.

- Implement `org.playground.DeviceRuntime.FrameContextClient/1` (`IFrameContextClient`) in `OneGenSourceController`, remove `IFrameStorageClient`/`frame_storage_` and the Borrow rewrap path, reserve live direct frames into `GraphicsFrameBuilder::reserve<uint8_t>` and publish `GraphicsSpan::subspan(0, usedBytes)` with zero copies (releasing open regions before layout-transition fallback and pooling `FrameLease` and `DirectDestinationState` blocks), bind each run with `DirectRunRecord` + `GraphicsFrameCallbackGate` to reject stale runs/tokens and release open direct state on stop without waiting for credits, map typed readiness errors (`NoReadyCredit`, `ClassNotPrepared`, sticky `ClassRefused`/`Capacity`), and cover stale run binding, stop-before-completion, and late callback rearm in standalone controller/adapter tests.

- Return `GraphicsAllocationSlice` from `RecordingStorage` and `RefusingStorage` in `GraphicsFrameAdapterTest`, drop the removed `GraphicsRangeFrameWriterFailure::MisalignedStorage` branch and the unreachable `RangeStorageMisaligned` planar rejection in `OneGenGraphicsFrameAdapter`, and adopt `DevicePluginSessionCapability::GraphicsViewer`.

- Publish immutable GraphicsFrame handles using frame contexts for image and range storage, preserving direct lease and storage refusal behavior.

- Report the first failed planar multipart assembly rule, affected input metadata and surviving resources through the optional consumer sink.
- Report observed 2D assembly failures with their conversion and input layout through the optional consumer diagnostic sink.
- Verify that Live direct-input assembly rejections report the first failure and every hundredth failure per acquisition, including after restart.
- Gate first-frame input metadata and conversion details through the consumer-controlled acquisition diagnostic category. Limit the output to layout fields and part ordinals, with Scan3d geometry reported as present or absent.

- Declare device panel presentation in package session metadata.

- Ship the package icon from this repository (`C++/Utility/PlaygroundAdapter/Package/icon.png`) instead of the SDK-installed Resources brand asset. Include `DeviceRuntime/Contract/DevicePluginSession.h` from the contract include root; the SDK no longer installs a `PlaygroundWidget` header path or vendor icons.

- Rename `FramePool` to `DirectLeaseSink` and the `Lease` attachment API to `attach_lease_sink`, `detach_lease_sink` and `lease_sink`. This is not a plugin-owned frame pool: it owns no frame memory, leases the consumer's provided storage for the pinned direct copy, and bounds in-flight frames while the camera owns the GenTL announced buffers. Drop accounting and diagnostics are unchanged.

- Declare `runtime.genTLExternalProducers` in the package manifest and implement the transport-neutral `IDeviceRuntimeDiscovery/1.0` capability in place of the four deleted ABI-7.0 `IDevicePluginGenTL*` interfaces. Apply & Rescan, disabled paths, retry and per-CTI discovery status keep their existing behavior.
- Build against the renamed `DeviceDiscoverySnapshot` and `DeviceDiscoveryState` contract types. The copied discovery status, transition log and package behavior are unchanged.

- Document the widget-free, worker-only current state in the README and retire `docs/IN_PROCESS_PRODUCERS.md` to a short module-owned historical pointer. Playground's device runtime contract is authoritative; the plugin creates no session widget or dock and the Host device panel owns the session UI.

- Clarify the README layout section: producer coordination and the frame pool are module-internal code that runs inside the Playground device worker, with no in-process Host path.

- Make the macOS plugin package relocatable: the absolute GenICam SDK directory stays on build-tree consumers only, so the staged `OneGenPlugin` Mach-O carries no absolute `LC_RPATH` and resolves the staged dylibs through `@loader_path/runtime`.

- Adopt the widget-free device runtime ABI: `discoverDevices` and `createSession` take only an error string, and discovery devices are retained inside the plugin under its existing mutex instead of being passed through a `QVariantMap`. The session no longer overrides `createDockWidgets`.

- Remove the OneGen widget library and every widget-only target. `QOneGenWidget`, `QOneGenDeviceWidget`, `OneGenControlUi`, `OneGenFeatureTree`, the dialogs, numeric editor and widget tests are gone; `OneGen::QtWidget` and `OneGenPresentation` no longer exist. The plugin session returns no docks; Playground's common device panel owns the session UI and favorites use its default `Plugins/<packageId>/Favorites` store, with no migration of the retired OneGen node list. The package builds and stages without Qt Widgets, Resources widget or dialog libraries, and OpenGL.

- Refresh GenTL producer paths and retry discovery through the session controller instead of the widget library. The block reason and retry now derive from the live session state, a path change or retry refreshes each open session through the same discovery and inventory path as `device.discover`, and a session without a widget still receives the updated inventory. Connected cameras or Interfaces are refused with an explicit message.

- Build against the widget-free device runtime SDK: the contract target is `Playground::DeviceRuntimeContract`, headers live under `DeviceRuntime/Contract`, and the interface is `IDeviceRuntime`. The package links Qt Core/Concurrent and the widget-free contract only.
- Model one session as a hierarchical GenTL connection: one Interface plus N cameras. A camera connect opens its Interface implicitly, the Interface is ref-counted and listed in `device.connections` until its last camera disconnects, and an explicit Interface connect stays until explicitly disconnected. Several cameras can stream on one Interface; a duplicate camera is still refused. Single/Live admission is per connection while connect, disconnect, discovery and Interface close keep the session-wide gate. Discovery while connected only annotates lost or new cameras, and `source.start`/`source.stop` list the cameras that failed. The claim key follows the Interface type: frame-grabber Interfaces claim one exclusive board inherited by their cameras, network and USB Interfaces claim per camera with the shared `camera:<serial>` key, an unknown type is exclusive with its reason recorded, and a camera without a reported serial stays unclaimed with the reason recorded. The Interface now loads its own port XML through `IFGetPort` when the producer exports it.

- Expose the Interface and producer-global System/TL parameter scopes through the Interface connection. Interface reads and writes use `Coordinator::interface_features`/`write_interface`; System/TL uses a producer-scoped node map and marks every descriptor `producerShared`. Camera connections refuse both scopes, and an Interface write is refused while a camera of that Interface is leased. Descriptors now carry category paths, visibility, representation and selector relations, and `requestParameterChanges` delivers a snapshot plus revision-stamped deltas through the bounded queue, replacing overflow with an explicit resync snapshot.

- Declare `onegen.stream-select` with an enum data-stream prompt, plus `onegen.copy-module-settings` and `onegen.restore-module-settings`, all with semantic `ToolPresentation` metadata. The SyntheticGenTL fixture now exposes Interface, System/TL and streamable feature XML, and the controller tests cover scopes, tree fields, revision fencing, notifications and the declared actions. Raw-register API writes and cancellation of pending Single remain out of scope.

- Select the acquisition mode from the requested action on the remote device node map. Single (`device.single` and the Host panel's Single) writes `AcquisitionMode=SingleFrame` before it acquires one native frame; Live (`source.start`, `device.live-start` and the Host panel's Live) writes `AcquisitionMode=Continuous`. Only `AcquisitionMode` is written, so trigger and other user settings stay. A changed value is logged at INFO and recorded in `diagnostics.OneGen`; Single is declared unavailable with the node-map reason when `AcquisitionMode` is missing, unwritable or has no `SingleFrame`, and an unwritable mode refuses the action instead of stopping a continuous stream.

- Store Live frames only in the consumer's provided frame storage. The plugin-owned frame pool, its 10/12-slot and 2 GiB planning, and the `producerCapabilities().poolSize` report are removed. An empty provided lease drops and counts the frame instead of copying it into plugin memory, and the direct pinned path waits for the consumer's first pool grant instead of relying on a plugin fallback slot.

- Deliver GenTL 3D range parts through the GraphicsEngine range writer into Playground shared frame storage. Range and scalar channels are written once into provided storage, including big-endian sources; an empty result drops the range. A `CalibratedABC_PointCloud` frame now keeps the range and no longer builds a second explicit point cloud of the same points; GraphicsEngine derives that view when a 3D point view or a Script asks for it.

- Associate multipart 3D, intensity and confidence only on a known shared source and compatible reported region/AOI grid. Preserve unknown IDs and offsets as unreported rather than treating them as numeric zero.

## v0.5.0 (2026-11-14)

- Require Playground 0.7.0 or later; this package uses the frame storage interface introduced in that release.

- Deliver live 2D images directly into Playground's shared frame storage, including converted images, so scripts and viewers can reuse each frame without an extra copy. The frame pool no longer allocates its own slots when Playground provides storage.

## v0.4.0 (2026-11-13)

- Require Playground 0.6.6 or later; this package uses the device plugin interface introduced in that release.

- Publish acquisition state changes from direct `start()`/`stopLive()` calls. Host source tools that bypass the GUI operation watcher now refresh the camera panel's live controls and Debug FPS/failed bubbles, and stop or disconnect clears them on the GUI thread.

- Release a retired producer's CTI mapping and scoped DLL search registrations after devices, Interfaces and transport teardown. Failed loads and initialization release the same resources. Reopening initializes a fresh runtime; synthetic tests cover repeated close/reopen, mapping release and transferred ownership. Consumers must drain discovery, calls and frame references before plugin unload; vendor-specific handoff requires hardware validation.

- Apply terminal punctuation once when an inactive-producer refusal is followed by retry guidance, so existing refusal text that already ends a sentence no longer produces `producer.. Retry ...` in discovery failures.

- Limit Windows system-library conflict exemptions to the actual system directory, excluding Windows Temp; align the README and coordinator lock contract with interruptible acquisition.

- Document that the producer-load lock coordinates OneGen loads only: concurrent independent consumer loaders can still introduce a conflicting library between inspection and load. Sequential activation and parallel OneGen discovery tests do not prove exclusion across those loaders.

- Serialize producer conflict inspection, directory registration and library initialization across parallel discovery; a conflicting producer is refused before loading. Add simultaneous conflicting-producer discovery coverage.

- Load GenTL producers in the consumer process and remove the per-CTI worker process, its protocol and the shared-memory frame path. Each canonical CTI gets one OneGen system whose lock serializes control and feature calls; blocking Single and Live acquisition run outside that lock so stop can interrupt them; discovery still probes producers in parallel and reports per-producer failures. A native fault inside a producer now terminates the consumer process.
- Refuse a CTI before load when its shipped libraries would bind to different same-named libraries already loaded in the process; the error names each library and the loaded path. Identical files, compiler runtime redistributables and Windows-directory modules are accepted.
- On Windows, follow the CTI's static and delay-load import closure before load: register the producer's non-system library directories (including vendor runtimes found through `PATH`) with `AddDllDirectory` for the producer lifetime, refuse a CTI with an import that cannot be found instead of terminating on its first delay-loaded call, and refuse closure libraries that a different same-named loaded module, application-directory file or registered-directory file would replace. pylon `ProducerCXP.cti` previously terminated the consumer on its delay-loaded `GCBase_MD_VC142_v3_5_Basler_pylon_v1.dll`.
- Deliver Live frames through a plugin-owned frame pool: one copy from the pinned GenTL buffer into a slot, exactly-once requeue, and a lease that returns the slot when the consumer drops its last reference. The pool plans 12 slots (10 minimum) within a 2 GiB per-source budget and refuses Live with an explicit error for a payload that cannot fit 10 slots. A full pool drops and counts the frame instead of waiting; drops are included in `source.diagnostics` `failed`, the stop summary and `producerCapabilities().poolSize` reports the slot count. Unsupported layouts use the same-pin owned path. `ONEGEN_DIRECT_SHM_TEST` and `ONEGEN_WORKER_PATH` are removed.
- Route OneGen diagnostics to the consumer's Qt log through `onegen::set_log_sink`, with probe-time records at Debug. Add `Camera::payload_size()`.
- Replace the worker tests with `test_producer`, `test_frame_pool` and `test_module_guard`; `test_plugin_discovery` now loads the synthetic producer in process. The previous direct-path acquisition correctness evidence on `boA13440-19ccCST` covers the same pinned writer and is not a performance claim for this layout.
- Claim the host-owned `siso-board:<serial>` resource before a Siso Interface opens. The Playground plugin passes the host claim callback into `Coordinator`, so the in-process producer claims from the InterfaceID's `SN_<serial>` token before `TLOpenInterface` and releases it when the Interface closes. A board held by Framegrabber is rejected with that plugin's package id and display name. Non-Siso interfaces are unchanged. Requires the ABI 7.0 host resource-claim contract.

- Show live `fps`/`failed` statusbar bubbles, the five-second diagnostics line, first-frame detail and the bound-lease component inventory only while the consumer's Debug switch is on (the `diagnostics.OneGen` debug output). The switch is re-read each telemetry tick, so a mid-run toggle applies immediately. The acquisition stop summary, warnings and errors are always logged. With Debug off, binding a lease no longer reads the feature tree for the component inventory.

- Assert that consumer failures increment both producer and callable failure observations.

- Separate delivered diagnostics from conversion counts, including parent camera forwarding; expose per-camera counters through the common source diagnostics query.

- Show live producer telemetry in each camera statusbar: an `fps` bubble over the delivered-frame delta and a warning `failed` bubble only when a frame was rejected. Counters reset when a live run starts, and both bubbles stay hidden while not grabbing.
- Validate the real Basler CXP path (`boA13440-19ccCST`, `iF-CXP12-P`, pylon `ProducerCXP.cti`): owned and direct 13376x9528 BayerRG8 metadata, BufferInfo and nonzero timestamps matched; a temporary static `TestPattern=Testimage1` produced identical owned/direct bytes across separate deterministic acquisitions and was restored to `Off` with readback verification. Mono8, camera-enum RGB8, BayerRG10 and BayerRG12 full-resolution parity passed with the original PixelFormat restored. The camera's `RGB8` enum (GenApi value `0x02180014`) was delivered by the producer as source PFNC `0x02180015` (BGR8); the pipeline preserved the source PFNC and bytes without byte-order reinterpretation or relabeling. This is acquisition correctness, not a performance or default-enablement claim.

- Connect, disconnect, discover and acquire through Playground's standard device connection tools, which use the same arguments and results for every device: connect takes a target id and returns a connection id that later calls use. Target details (device, producer and interface) are listed as descriptive attributes. Builds against Plugin SDK 0.2 and requires a Playground release with the standard device connection interface.
- Declare what kind of data each automation tool returns, so Playground can limit what connected assistants receive. Requires a Playground release with the updated automation interface; earlier releases do not list this package's automation tools.
- Take the binary display name from the package definition.

## v0.3.4 (2026-10-29)

- Disable connection and Live commands while any asynchronous control operation is pending, including Live start/stop, so the UI does not offer commands rejected by the operation gate.

- Show the next Live grab command with cameras/stop artwork in all pointer and focus states, and keep its tooltip and accessible name synchronized with acquisition state.

- Connect icons name the current state (`disconnected`/`connect`); a consumer theme can preview the other state on hover.

- Open the Register Inspector through a consumer `OneGenDialogShellFactory`; the Playground plugin supplies the themed dialog shell, and standalone widgets keep a plain Qt dialog. Raw-write consent, exact-length hexadecimal validation, register access and logging are unchanged and covered by widget tests.

- Keep tabbed camera layout renaming and its semantic role assignment in the same conditional scope, restoring optional Qt widget/plugin builds.

- Declare semantic layout, device-panel and action-density scopes through Qt properties; preserve independent plain-Qt builds without a theme dependency.

- Share the SDK-independent Qt control composition between the runtime widget and isolated presentation consumers.

- Keep camera search logs to start/completion summaries and one concise reason per failed producer; retain worker lifecycle, raw producer output and per-producer results at Debug.
- Contain standard and unknown C++ failures at worker IO, request and acquisition boundaries, preserving contextual failure diagnostics and waking affected client requests. Frame consumer failures retain detailed logs and the existing acknowledgement behavior.
- Report worker startup paths, native exit codes and trailing tagged errors. Inactive-producer regression failures now exit with explicit observed state and arguments instead of an opaque assertion abort. Standard request failures log at INFO; unknown request exceptions retain WARN diagnostics.

## v0.3.3 (2026-10-21)

- Require Core 0.6.0 or newer for on-demand discovery and its session-loading contract.
- Request on-demand discovery, expose copied CTI/camera progress, and wait for the first camera or full scan. Retain the scan for later controls and cooperative cancellation.
- Record completed producer outcomes and failure reasons as informational logs. Discovery-only worker diagnostics retain their original text without warning severity; opened device/interface operations retain normal diagnostic severity.

## v0.3.2 (2026-10-20)

- Use the neutral GenICam artwork for the package icon.

- Use the shared connect and disconnect artwork for connection controls.

- Use the shared refresh, single-grab, and live glyphs on the device toolbar.

- Preserve failed GenTL initialization codes without querying or closing an uninitialized producer runtime; clear loaded symbols before a subsequent attempt.
- Keep a failed producer's worker alive in an explicit inactive state. Repeated requests report the original initialization error; only explicit discovery retry replaces an inactive or dead worker, without an automatic restart loop.
- Preserve each failing GenTL operation's returned code separately from optional SDK error detail. Worker failures before an API return report the process exit code instead. Worker/client protocol 14 adds the inactive response and must be staged together.

## v0.3.1 (2026-10-15)

- Publish the independently built device package with installed SDK validation.

- Document Release-only installed SDK configuration and static support boundaries.
- Build and stage the standalone device plugin against an installed consumer SDK, including its isolated worker and GenICam runtime; keep theme installation in the host.

## v0.3.0 (2026-10-13)

- Allow the consumer's cancelled discovery wait to return promptly without destroying the shared producer scan or publishing a late session result. Producer scan lifetime remains joined before unload.

- Retry an unchanged producer inventory through a fresh shared scan without resetting healthy workers. Retain discovered targets during retry progress and preserve connected/busy operation guards and session controls.

- Qualify DataStream parameter targets with selected-stream index and generation, rejecting stale targets after selection changes and return-to-original selection. Revalidate complete selector/access/constraint context under the existing node-map lock through the SDK setter; return actual post-preparation observations and explicit effect outcomes in matching worker/client protocol 13. Preserve the existing software-trigger receive path.
- Connect the source controller to the optional typed parameter capability through existing Lease getters/setters. Preserve exact integers, current transitive selector context, observed revisions, actual readback and none/applied/unknown outcomes; share GUI/API admission and drain accepted feature work before teardown. Cover feature-widget parity and malformed, stale, inaccessible and uncertain-effect requests with isolated peers. Core node and worker interfaces are unchanged by this adapter integration.
- Read actual state through the existing getter after setter preparation completes; preserve applied effects when the subsequent observation fails.

- Copy GenApi-declared selecting-feature state, including hidden/unreadable selectors, through node observations, worker responses and diagnostics without losing signed 64-bit precision. Report value/constraint observation errors explicitly.

- Preserve producer queue failures with stream identity, payload/announced capacity, buffer index/count and readable streaming/GenDC mode observations. Diagnostic failure never replaces the original backend error.

- Expose declared producer-scoped device discovery, connection, single-acquisition and Live tools on the source controller with connection-generation fences and explicit busy/failure outcomes. Consumer views observe copied controller state and share the existing Coordinator/Lease commands.
- Own device leases in the source controller; drain accepted external work before view/controller teardown, close channels explicitly, and reject RPCs through closed leases even after reconnect. Preserve connection/Live state when native close/stop is refused.
- Cover standard tool schema/invocation, GUI command parity, stale generations, single/Live exclusion, callback completion and failure recovery with isolated test peers.

## v0.2.0 (2026-10-08)

- Expose copied discovery phases and failure details independently of start admission. Preserve partial producer results, distinguish failed enumeration from successful empty inventories, and log scan transitions through the consumer adapter. Join stopping scans without allowing late completion to revive them; keep standalone discovery tests independent of consumer SDK headers.

- Report acquisition lifecycle to consumers and retain opt-in stopped-device feature snapshots at the current selector state; expose parameter requests and operation outcomes through diagnostics without changing capture policy.

- Use the shared Resources::Widgets search/favorites browser through a thin GenICam identity adapter. Keep existing favorite identities and consumer-selected stores; anchor the search surface independently of scrollbars. Remove implicit import between standalone and consumer favorite stores.

- Label multipart images using unique SFNC ComponentIDValue identities matched to GenTL data-purpose IDs; retain numbered fallbacks for unavailable or ambiguous identities.

- Number unidentified multipart images in delivered image order to distinguish sibling channels without assuming component semantics.

- Keep attached-buffer diagnostic node inventories consumer-configured; vendor chunk names do not participate in standard frame conversion. Preserve the SFNC CalibratedC versus RectifiedC XY contract.

- Offer opt-in Single capture dossiers with complete copied feature metadata, restored selector inventories, raw multipart/chunk bytes and attached-buffer chunk part diagnostics.

- Log selector-preserving component feature inventory on connection and first-frame part indices to support multipart channel identification.

- Report effective first-frame Scan3d mode, system, units, axis calibration and delivered chunk count for geometry diagnosis.

- Report every adapter rejection, discarded multipart/confidence part and missing frame consumer, including repeated failures, with camera/frame identity and layout/calibration diagnostics.

- Identify the first received/converted frame and multipart layout, including missing presentation consumers, to distinguish adapter rejection from acquisition failure.
- Accept declared GenTL 3D planar parts and report each rejected part's layout and calibration cause while preserving supported sibling resources.

- Publish scalar Coord3D parts that lack Scan3d calibration, including parts labeled as 2D images, as a native PixelGrid height map. Multi-axis payloads without calibration stay rejected.

- Accept exact consumer-owned CTI file lists, including an authoritative empty list. Share asynchronous startup discovery across later sessions and disconnected-control rescans; return completed empty results without another startup wait. Preserve standalone directory/environment discovery and protect active operations during reconfiguration.

- Keep search and Interface operations busy until their GUI completion callbacks are applied, including the initially queued search, to prevent premature reconfiguration.
- Show unsaved feature-row stars only on hover; keep saved favorites visible at all times. Center the visible star outline vertically in feature rows and favorite controls.

- Support consumer-requested GenTL path reconfiguration while disconnected, releasing idle workers and refreshing device inventories without restarting the consumer.

- Accept consumer-provided favorite storage and preserve standalone storage and unrelated settings.

- Use canonical temporary producer paths in worker regression fixtures, keeping pinned Interface identities consistent with discovery on symlinked temporary directories.

- Preserve leading producer NOTICE/INFO, DEBUG/TRACE and ERROR/FATAL severity fields without interpreting message-body text as a severity.
- Report Interface discovery failures alongside surviving Devices through worker protocol v10; retain Interface inventory, stop retrying failures as empty inventories, and retire failed idle discovery workers while preserving connected or opening sessions.

- Align feature-search clearing with the result count and favorites control; retain focus and filtering state when cleared.

- Declare the GenTL / GenApi subtitle and discovery, feature, and acquisition summary in package metadata.

- Preserve worker diagnostic severity, producer messages, and final partial lines; serialize complete stage records through a capturable standard diagnostic stream.

- Add a compact floating bottom feature search with the feature-header surface and a subtle shadow, name/category filtering, result counts, Ctrl+F and Escape shortcuts; omit surrounding gradient/blur.
- Share favorites by node-map/internal-name across devices; silently omit absent nodes while retaining the saved list. Toggle row stars or Ctrl+D and combine favorites-only browsing with search without rebuilding editors.
- Restore expansion and scrolling after filtering and let the last feature scroll above the search bubble.

- Let the outer panel own embedded page minimum sizes so tabs and status bars fit at the supported minimum window size.
- Select Data Streams asynchronously; keep stream changes and Live start disabled during Single while explicit triggers and disconnect remain available.
- Drain pending Single requests before releasing their camera lease and reject stream reconfiguration during active acquisition.

- Preserve Interface feature rows and editors across writes and rescans; safely track focus when a refreshed feature disappears.
- Keep the selected target during incomplete discovery, remove inventories for removed Producers, and restore Interface settings and Device choices after a failed native close.
- Prevent an old worker lease from releasing a camera that has reconnected through a replacement worker.
- Retain the current feature panel across discovery updates with the same producer-scoped target identity, including reordered lists and updated labels.
- Show target names without role prefixes or icons; distinguish Devices and Interfaces with full-name tooltips and accessible role labels.
- Preserve the empty feature tree for disconnected Interfaces and move the same panel beneath tabs only after connection succeeds.
- Keep camera and Interface selectors sized by their available layout width; long discovery labels no longer inflate their size hints or popup width.
- List all producer-scoped Interfaces and Devices explicitly; expose Interface settings and independent Device tabs without inferring hardware types or changing connections on tab selection.
- Share the board Interface in one producer worker, route camera sessions with protocol v9, and preserve sibling acquisition when a camera closes.
- Allow camera-less Interface settings/rescan, release temporary discovery handles, guard shared reconfiguration, and preserve producer-specific device IDs during fallback.
- Preserve the original single-camera control row and one status bar for direct cameras; show tabs only after an Interface connects and remove drained camera presentation sources when changing targets.
- Scope device identity to Producer/Interface/Device, preserve candidate InterfaceIDs, continue discovery after an individual Interface failure, and retire failed idle producer workers after an unsuccessful Interface open.
- Remove manufacturer-specific CTI discovery, the pylon-only defaults API, physical-board alias inference, and adapter requirements for Interface connection; defer physical resource arbitration to the Producer/SDK.
- Preserve opaque InterfaceIDs, including address-like strings; compare DeviceIDs exactly and obtain IP metadata only from verified GenTL SFNC selector features.
- Reuse shared device control sizing, selector grouping, and flat tab panes; preserve the common rounded feature-tree frame, direct-camera layout, and board header background.

## v0.1.1

- Read GenTL interface IDs, device IDs, and optional device strings with bounded retry when the producer reports a larger buffer; keep malformed optional metadata from hiding a discovered device.
- Preserve every supported GenTL multipart image and range as an independently identified resource grouped by standard source and region metadata.
- Collapse calibrated point-cloud output into the corresponding resource group and retain confidence-only identities.

- Collapse verbose producer stage boundaries into CTI initialization and interface-scan summaries with per-stage elapsed milliseconds.
- Keep the ten-second no-camera startup budget while probing every GenTL producer in one-second slices, returning as soon as that producer reports a camera.
- Include the port-read sequence, time since the last successful read, and producer `GCGetLastError` details when a GenTL port read fails; do not query stale producer errors for successful empty transfers.
- Forward worker `[GenICam]` stage lines through the host log and record LoadLibrary, GCInitLib, TLOpen, and enumerate boundaries so a hung producer probe can be located.
- Keep Probe replies long enough for sequential per-interface device lists, and skip loopback interfaces so a camera found on a later NIC is not discarded as a host timeout.
- Ignore feature-editor writes while the tree is rebuilt so a checkbox write cannot be undone by destroyed line-edit `editingFinished` signals.
- Refresh the feature tree in place after writes: update existing editors, add newly visible leaves, prune vanished rows, and keep the current item, focus, and top-visible viewport when only values change. Rebuild only when the camera root is missing or an editor cannot be reused.
- Edit integer and floating GenApi features with spin boxes so range, increment, and committed values match Camera/Gocator controls instead of free-form `QLineEdit` text. Integers keep the full signed 64-bit range.
- Run feature writes, post-write snapshots, and module restore on the worker pool so the GUI thread does not wait on NodeWrite or DescribeFeatures.
- Keep a dead producer worker from poisoning later errors: process exit is a short `Worker process exited`/`crashed` cause plus an exit-code log, not the accumulated stage dump. Drop that camera lease so reconnect is not `already in use`.
- Stop Live and session teardown must not throw into the host destructor; clear frame callbacks before joining the delivery thread so a closed session cannot force-crash the application.
- Keep the feature tree usable during Single: do not disable editors while waiting for a frame, run acquisition off the control loop so TriggerSoftware and other writes still reach the camera, keep the connection open when a frame never arrives, and suspend synchronous invalidation draining until the post-Single snapshot replaces queued changes.
- Keep Single and Live trigger-neutral: neither mode issues `TriggerSoftware` implicitly. Route an explicit Remote Device `TriggerSoftware` Execute action through the acquisition trigger operation without a post-command feature snapshot between trigger and buffer receive.
- Hide the top-bar Data Stream selector when the connected device exposes only one stream; retain it for actual multi-stream selection and keep Data Stream diagnostics in the feature tree.
- Accept a GenTL short port read on `GC_ERR_SUCCESS`: the port callback now treats a producer-reported partial transfer as valid for variable-length register regions, zero-filling the unread tail, and fails only on a producer error code or a zero-byte transfer. XML node-map body reads keep their exact-length check.
- Keep GenApi invalidation callbacks exception-safe so a dead producer channel or failed host notification cannot escape the callback boundary and terminate the worker process.

## v0.1.0

- Leave PixelGrid CalibratedC X/Y without a stored pitch; `xScale` remains UniformPhysical sampling only.
- Read C-only and explicit selector-free CalibratedC metadata without requiring unused axes; preserve calibration availability, output mode, coordinate system and stereo parameters through worker protocol v6.
- Decode unpacked C/AC/ABC8,16,32f/64f and packed 10/12-bit `p` layouts, including planar storage and both byte orders; apply RectifiedC physical XY sampling, assemble uniquely matched coordinate planes, and preserve native UncalibratedC previews.
- Reconstruct DisparityC with focal length and baseline, accept RectifiedAC like CalibratedAC, convert Spherical/Cylindrical samples to Cartesian, map meter/inch physical units to millimetres without rescaling PixelGrid X/Y, preserve Confidence1/1p, and byte-swap unpacked 2D images.
- Keep chunk Scan3d overlays from dropping stereo parameters; emit CalibratedABC_PointCloud coordinates from `physicalXAt`/`physicalYAt`/`physicalZAt` so unit conversion cannot split XYZ.
- Present unorganized calibrated ABC data as points without invented grid surfaces; align auxiliary fields and reject unsupported geometry modes and unsafe layouts.

- Separate single-image bytes from transport prefixes and chunk metadata; validate chunks and parts against delivered storage, retain owned raw chunks through worker protocol version 5, and reject non-image payloads in graphics conversion.
- Support all four documented Gen4 PixelFormat entries in single and multipart payloads, including native Confidence32f-only previews without fabricated depth calibration.
- Decode calibrated multipart Coord3D_C32f range and Confidence32f samples without integer truncation; preserve finite-sample masks and reject unsafe layouts and unknown endian identifiers.
- Keep graphics-adapter assertions enabled in Release test builds.

- Use the target platform's executable suffix for the packaged worker environment binding; verify it against the built worker in CTest.

- Isolate cameras sharing a CTI in separate retained workers, reusing the discovery worker for the first camera. Include model/serial in Live completion and asynchronous device-error logs.

- Include the connected camera model and serial in Single acquisition completion logs.

- Defer GUI-thread invalidation node reads during control/acquisition operations; retain the complete post-acquisition feature snapshot without blocking early frame painting. Extend opt-in timing to Single acquisition and stop stages.

- Retain successfully closed producer workers and their discovery cache across Disconnect/Connect; discard workers after failed Close and release retained workers at shutdown.

- Open discovered device IDs directly using their retained producer/interface association; refresh only for uncached queries or failed device opening, avoiding the recurring ten-second Connect scan.

- Add opt-in `ONEGEN_TRACE_CONNECT=1` stage timings for device opening, XML loading, stream preparation, feature snapshots, worker round trips, and GUI tree construction.

- Summarize discovery at start/completion and at most every five seconds; keep producer paths/results at Debug and group optional-producer unavailability at Info. Include camera, stream, and attempted feature-write details in control failures.

- Hide feature categories and module groups with no displayed children after access filtering.

- Remove periodic control-panel feature polling so refreshes do not interrupt item selection or editing.

- Separate local XML URL query metadata such as `?SchemaVersion=1.0.0` from the hexadecimal length before validation.

- Preserve semicolon-delimited local XML lengths and padded hexadecimal fields while retaining strict numeric and transfer bounds.

- Limit the control statusbar to Idle, Connected, and Live; route operation messages to application logs.

- Expose writable-only features, preserve signed 64-bit integers and double precision in numeric editors, and carry unit, representation, and increment metadata through worker protocol version 3.
- Try all bounded local/file/HTTP(S) XML URLs, retrieve variable-length URL and port names, and reject malformed lengths and short port reads. Use native WinHTTP on Windows and installed libcurl where available on other platforms.
- Add System/TL features, GenApi polling, and supported generic/invalidation producer events with bounded draining and node-map-owned adapter lifetimes.
- Add explicit bounded raw-register inspection/writes and selector-aware, verified GenApi feature-bag copy/restore; stop Live before restoring settings or writing raw registers.

- Report module XML/node-map load failures through the error callback, including worker errors before a camera controller is attached, while preserving optional-module fallback.

- Place remote-device feature categories directly below the model-and-serial camera root, alongside Data Stream, Device, Interface, and System/TL.

- Prefix control, discovery, and acquisition logs with `[GenICam]`.

- Keep the startup loading overlay until the first camera is found or ten seconds elapse; hand the same ongoing scan to the controls for remaining producer results.

- Keep the control statusbar limited to Idle, Connected, and Live; route discovery progress, operation results, and feature-write diagnostics to application logs.
- Open the control panel before hardware discovery completes; publish merged devices as each isolated producer finishes, without gating connection on slower producers. Deduplicate physical CTI file aliases before probing, without collapsing different producer binaries by filename.
- Remove the unused in-process host, vendor-specific dump tool, and uncalled public wrappers; refresh the feature tree only at acquisition and feature-write state boundaries.
- Refresh the selected stream after remote feature writes so payload changes apply to the first acquisition.
- Keep Windows workers in kill-on-close jobs so they cannot outlive the host.
- Decode feature module identifiers before their trees so MSVC argument evaluation cannot corrupt snapshots.
- Fold the GenApi feature tree into `QOneGenWidget`, matching Camera/Gocator control widgets.
- Align the module with Camera/Gocator: public headers sit in `C++/` next to sources, Qt UI is `Utility/Qt/QOneGenWidget`, Playground code stays under `Utility/PlaygroundAdapter`, and the EMVA GenICam cache is `genicam/` instead of `third_party`. Remove the unused viewer app and vendored `cti/` producers.
- Isolate every discovered CTI in its own Qt-free `OneGenWorker` process using a versioned binary stdin/stdout protocol; keep discovery vendor-neutral and remove the package `cti/` overlay and `ONEGEN_CTI_ROOT`.
- Resolve a CTI's sibling DLLs from its install directory on Windows when the host uses a restricted DLL search path.
- Remove the Software Trigger toolbar button; execute `TriggerSoftware` from the feature tree.
- Announce 10 stream buffers by default, raise a present `MaxNumBuffer`, and enable present `AutoPacketSize` / `EnableResend` before `ProbePacketSize` so GigE resend does not underrun the queue.
- Deliver incomplete frames with one diagnostic warning; reject a buffer only when it cannot form an image.
- Put GenTL buffer and stream counters, plus a present DataStream Statistic category, into incomplete-frame errors and refresh that tree after Single.
- Execute a present DataStream `ProbePacketSize` command when preparing the stream so GigE packet size can match the path before the first grab.
- Present the Playground device entry and session as GenICam.
- Log the system GenTL search path and inventoried producers.
- Keep GenTL interface handles after probe so Connect reuses the current GigE list instead of closing it and waiting another update.
- Open a camera from the producer's current device list instead of waiting another 1 s GigE update that can miss it.
- Keep discovery usable when one producer fails after another loads successfully.
- Reuse prepared GenTL streams and buffers across acquisitions, rebuilding them only after stream or feature changes.
- Keep operational state in the device status bar and route errors to System Logs.
- Recreate the GenTL new-buffer event for every acquisition so stale or killed notifications cannot corrupt the first frame of the next run.
- Decode GenTL `BOOL8` buffer metadata so incomplete and image-present diagnostics reflect the producer's actual flags.
- Expose the selected GenTL DataStream NodeMap with the other module trees, including producer transport controls and statistics when available.
- Wait for the standard GenTL stream-grabbing state before starting remote acquisition so the first packets cannot race receiver startup.
- Identify Single, Live start, Live stop, and Connect failures separately in System Logs.
- Refresh the feature access snapshot after both Live start and stop so editors follow the producer's current writable state.
- Refresh a feature editor after a successful write so the UI shows the value read back from the device.
- Size reusable acquisition buffers from GenTL or standard `PayloadSize` metadata instead of a fixed fallback, and remove producer-specific custom device-info probing.
- Recover interrupted GenICam downloads instead of reusing a corrupt cache.
- Reject invalid IPv4 octets in camera queries and device metadata.
- Support explicit runtime and GenTL paths with local GenICam SDK roots.
- Prevent local SDK configuration from scanning the filesystem root.
- Keep CMake paths correct when OneGen is added from another project.
- Document standalone build and runtime usage.
- Add the optional Playground PFNC image adapter, source controller, feature controls, and device plugin package.
- Deduplicate canonical default CTI paths before plugin discovery.
- Match Camera's device toolbar layout and open CTI producers through the host-themed file picker.
- Run CTI loading, discovery, connection, and acquisition controls outside the GUI thread.
- Reject incomplete GenTL buffers, always return acquired buffers to the producer, and preserve frame IDs.
- Display common PFNC Mono, RGB, RGBA, and 8/10/12/14/16-bit Bayer acquisitions in Playground.
- Clean up partial stream startup failures so acquisition can be retried without reconnecting.
- Surface live GenTL and unsupported-format errors in the device controls without per-frame log spam.
- Propagate a present remote `AcquisitionStart` failure instead of arming a stream that can only time out.
- Allow live callbacks to request stop without destroying the camera, serialize callback replacement, and clean up if camera creation fails.
- Discover trusted CTIs registered through the standard GenTL environment paths.
- Preserve GenTL multipart parts and convert calibrated PFNC Coord3D ABC32f/C16 with intensity and confidence to Playground RangeFrame.
- Read interface, device, and remote-device GenApi module maps so CTIs can expose frame-grabber and camera controls without SDK wrappers.
- Enumerate and select GenTL data streams, route their source index, and preserve nanosecond timestamps.
- Read generic per-buffer chunk metadata and prefer its SFNC Scan3d calibration over a pre-acquisition snapshot.
- Save and restore standard streamable GenApi feature configurations with optional readback verification.
- Preserve GenTL payload type, pixel-format namespace, and endianness; deliver standard JPEG payloads and reject unsupported big-endian multi-byte images.
- Fall back to the camera's GenApi Width, Height, and PixelFormat when a producer omits per-buffer image metadata.
- Show Remote Device, Device, and Interface controls together below a model-and-serial camera root.
- Report the exact frame rejection reason with PFNC, layout, payload size, and endianness.
- Preserve and report standard GenTL buffer metadata for incomplete-frame diagnosis.
- Document the process-isolated multi-vendor CTI Playground session contract.
