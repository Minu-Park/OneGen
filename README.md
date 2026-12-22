# OneGen

OneGen is a C++20 GenTL consumer library. It loads CTI producers at runtime,
enumerates cameras, acquires owned frame payloads, and exposes GenApi features.

## Build

Requirements: CMake 3.24+, a C++20 compiler, and network access for the pinned
EMVA GenICam package cached under `genicam/`. For extracted local packages, set
`ONEGEN_GENICAM_ROOT`, `ONEGEN_GENICAM_RUNTIME_ROOT`, and `ONEGEN_GENTL_INCLUDE`.
Qt 6 Core and Concurrent are required by the Playground adapter and plugin; no
Qt Widgets target is built.

```sh
cmake -S . -B build
cmake --build build
cmake --build build --target check
```

## Installed consumer SDK plugin build

The standalone plugin consumes `PlaygroundPluginSDK` through `find_package`.
Only this repository, the installed SDK, Qt and the pinned EMVA GenICam package
are needed; no host checkout, renderer, VTK or theme installation is required.
The plugin switch enables its adapter and the widget-free device plugin.

```sh
cmake -S . -B build/plugin -DCMAKE_PREFIX_PATH="<PluginSDK>;<Qt-prefix>" -DCMAKE_CONFIGURATION_TYPES=Release -DCMAKE_BUILD_TYPE=Release -DONEGEN_BUILD_PLAYGROUND_PLUGIN=ON -DONEGEN_BUILD_TESTS=ON
cmake --build build/plugin --config Release --parallel 4
ctest --test-dir build/plugin -C Release --output-on-failure
cmake --build build/plugin --config Release --target OneGenPluginPackageStage
```

The generated package is `build/plugin/packages/Release/plugins/onegen/current`
for a multi-configuration generator. It contains the module, runtime,
manifest, icon and SDK build identity. Staging reconciles only this generated
package and never writes to installed user packages. Use a Release SDK with
the recorded platform, architecture, compiler and exact Qt version; this first
consumer gate rejects non-Release configurations and does not establish
cross-platform binary compatibility. MSVC consumers use a 14.x toolset at least
as new as the SDK producer; the SDK ships machine code without /GL or LTCG.
Static support is private to each binary: do not use support-class metaobject
identity or shared static state across the consumer/plugin boundary. Exchange
objects through the declared plugin interfaces and Qt base classes.
For single-configuration generators, configure with `-DCMAKE_BUILD_TYPE=Release`.
When selecting another SDK in an existing build directory, update
`PlaygroundPluginSDK_DIR` explicitly or configure a fresh build directory;
CMake retains discovered package directories in its cache.

## Runtime

In the consumer adapter, optional first-frame diagnostics use the `playground.device.acquisition.details` Qt DEBUG category. When disabled, the adapter skips descriptor formatting and part iteration. When enabled, it logs the input layout and up to 16 part descriptors without pixel data or device names. Incomplete frames and rejected conversions remain operational observations. `ONEGEN_FRAME_TRACE` controls the separate development timing trace.

The first-frame layout reports whether Scan3d geometry is present. The log excludes raw Scan3d configuration and calibration values and producer-supplied source, region and purpose IDs. Part ordinals identify entries within the bounded input summary.

The adapter never rejects device data for a validation reason: data that exists is fitted into a GraphicsEngine layout and published, and a broken-looking image is left to the user to judge. An unknown PFNC maps to the GraphicsEngine format with the same bytes per element (Mono8, Mono16, RGB24, Mono32) and otherwise to raw Mono8 rows; an unusable extent publishes the bytes as a raw row layout; a short buffer is planned at its declared size, copied only as far as the delivered bytes reach and zero-filled; a stride below the row size or beyond the integer range is rewritten row by row into a valid stride; a big-endian packed pixel the adapter cannot swap is published as delivered. Only a part with no bytes, a chunk payload that reports no image, an extent the allocation bounds cannot represent, and transport readiness or storage refusals publish nothing.

Every fit is an anomaly counted in a fixed-capacity per-frame record (`OneGenFrameAnomalies`, eight entries per kind plus per-reason overflow counters, no allocation per frame). The optional image rejection sink reports the conversion and rule for each 2D anomaly, including short stride, truncated data and refused destination storage, with the numeric format and input layout in bytes. Each Single reports every anomaly it observed. Live reports the first and every hundredth occurrence of each reason per camera controller during a run. A published frame with anomalies also logs a rate-limited warning. These observations are independent of the detail category.

The optional planar rejection sink reports the anomalies of multipart and range inputs. A group whose axes cannot be joined (a missing or duplicated axis, or an unusable layout) is reported and each of its planes is published on its own, as a range for a scalar C plane and otherwise as a fitted image. Matching B and C planes can identify a group with a missing A plane. The sink identifies matching and duplicate axes, same-group namespace or shape mismatches, and the failing part ordinal and byte extent for stride and truncation errors; a plane with a short buffer or a small stride is joined row by row and keeps zeros where it has no bytes. A calibration, geometry or unit the range model cannot use never rejects the part: a scalar C part falls back to an uncalibrated pixel grid, an unsupported mode or coordinate system is read as the default interpretation of its component count, an unknown unit keeps the values labeled millimeters, and a multi-axis part without usable calibration is published as raw bytes. Range samples the buffer does not hold are zero and marked invalid. An auxiliary part never removes its range: what it lacks stays zero, and an auxiliary part that matches no range is published as an image. A different source or region is a separate group. The observation records whether an image or range survived. The host contract has no dedicated rule for an unknown part format, invalid part dimensions or a repaired transport descriptor, so they are reported with the nearest layout rule and the numeric format. The planar sink follows the same Single and Live rules as the 2D sink.

The consumer package declares on-demand discovery. Loading its metadata does not
load producers. Explicit session discovery starts one shared scan and waits for
the first camera or scan completion, with cooperative caller cancellation.
Copied running status includes checked/total CTIs and camera count for consumer
loading views. Remaining producers continue after the first camera is available;
later controls replay the retained scan. Full completion records each producer's
outcome and original failure reason at INFO. Records emitted while a producer is
being probed are reported at Debug; device/interface operations retain their
normal warning/error levels.

Each `DeviceFrame` carries checked capture metadata built with the standard revision-1 field dictionary. `capture.frameId` and `capture.timestampTicks` are taken from the same GenTL buffer's `BUFFER_INFO_FRAMEID` and raw `BUFFER_INFO_TIMESTAMP` commands. A reported zero is preserved as a present field only when the producer returns a valid GenTL integer type with its exact size; pointer, boolean, non-integer, zero-length, mismatched-size or unavailable results omit that field instead of substituting normalized nanoseconds, the worker sequence or another counter. Both fields are kept independently and travel unchanged on owned and direct delivery paths, including child-camera frames forwarded with their composite source index.

Pass a vendor CTI file to `OneGen::loadCti()`, then enumerate devices or open a camera by ID, user-defined name, IP address, serial number, display name, or model. Loading a CTI executes vendor code, so only use trusted producers. Standalone discovery resolves `.cti` entries from `GENICAM_GENTL64_PATH` or `GENICAM_GENTL32_PATH`, without vendor-specific paths or filenames. The consumer adapter uses the exact injected producer inventory; an empty list never falls back to ambient paths. The package manifest declares `genTLConsumer`, `genTLExternalProducers` and per-CTI instancing, and the adapter exposes the transport-neutral `IDeviceRuntimeDiscovery/1.0` capability for source handoff, change preflight, idle reset, background scan start, retry, rescan and copied status. The Host resolves the external-producer owner from installed manifests alone; two declarers are refused explicitly and neither receives external CTIs. Producers load in the consumer process, one OneGen system per canonical CTI, and control and feature calls are serialized by the producer lock; blocking Single and Live acquisition run outside it so stop can interrupt them. Each producer loads from its install directory so relative dependencies resolve. A CTI whose shipped libraries collide with different same-named libraries already loaded in the process is refused before load. On Windows, OneGen also follows the CTI's static and delay-load imports, registers the producer's library directories (including vendor runtimes found through `PATH`) for the producer lifetime, and refuses a CTI with an import it cannot find. Retiring a drained producer closes its transport, releases its native mapping and removes its search registrations. A native fault in a producer terminates the process. Do not copy a CTI without its producer tree. The retired [in-process producer note](docs/IN_PROCESS_PRODUCERS.md) is module-owned history; the current worker-only session contract is in this README and the Playground device runtime contract.

The selector explicitly distinguishes every enumerated Interface from Device entries.
InterfaceIDs are opaque and producer-scoped; DeviceIDs are Interface-scoped.
Opening an Interface requires no manufacturer adapter or attached Device. Connected
Interfaces share their producer with their independent Device/DataStream sessions.
Physical-board equivalence across producers or SDKs is not inferred; native
Producer/SDK resource arbitration determines whether a connection is available.

The optional consumer adapter's `OneGenSourceController` owns Device leases and
implements the SDK `IDeviceConnectionControl` capability, from which Playground
declares the canonical `device.targets`, `device.connection`, `device.connections`,
`device.discover`, `device.connect`, `device.disconnect`, `device.single`,
`device.live-start` and `device.live-stop` tools; views borrow lease references
and use the same module commands. The session model is `hierarchical`: one
Interface connection plus N camera connections. A camera connect opens its
Interface implicitly; the Interface is listed with `implicitlyOpened`, is
ref-counted by its cameras, and closes when its last implicit camera disconnects.
An explicit Interface connect stays open until it is explicitly disconnected.
Camera connections share the Interface and each keeps its own connection id,
capabilities, error and owned source. A duplicate camera is refused. A target
retains producer, Interface and Device identity, and each connection gets a fresh
UUID. Structural work (connect, disconnect, discovery, Interface close) uses the
session-wide gate, while Single/Live admission is per connection so one camera's
operation does not park another. Discovery while connected never opens, closes or
reconnects anything; it annotates lost or new cameras, and an Interface loss
annotates its cameras. `source.start`/`source.stop` report the cameras that failed
in the `failures` list. Accepted external work drains before teardown.
The claim key follows the GenTL Interface type: a frame-grabber Interface takes
one exclusive board claim inherited by its cameras, while network and USB
Interfaces claim per camera with the shared `camera:<serial>` key; an unknown
type is exclusive with its reason recorded, and a camera whose producer reports
no serial stays unclaimed with that reason recorded. Explicit close and Live stop retain state on backend refusal. Closed
leases reject every request even when their camera is reused for a later
connection.
Single and Live follow the action: Single writes
`AcquisitionMode=SingleFrame` before it starts one native frame, and Live or
`source.start` writes `AcquisitionMode=Continuous` before continuous acquisition.
Only `AcquisitionMode` is written, a changed value is logged at INFO and recorded in
the `diagnostics.OneGen` structured journal, and a missing, unwritable or unsupported
mode refuses the action with that reason. Single availability is derived from the
remote node map, so it is never emulated by stopping Live. Single completes after
frame conversion; consumer presentation and artifact export remain separate
authorities.

A Single whose frame is dropped for a storage refusal (`ClassRefused`, `Capacity`, `ClassNotPrepared` or `NoReadyCredit`) completes immediately with a backend failure that carries the refusal reason: the frame is delivered synchronously after the one native frame (`OneGenSourceController::deliver` records the reason for the pending Single), so no deadline or user stop is involved.

The source controller also implements the consumer's optional
`IDeviceParameterControl` contract. Existing `Lease::describe_features`,
`observe_node` and `write_node_checked` provide typed inventory, reads, writes and
commands for `RemoteDevice`, `DataStream` and `Device` scopes on a camera
connection. The Interface connection adds the `Interface` scope through
`Coordinator::interface_features`/`write_interface` and the producer-global
`System/TL` scope through `Coordinator::system_features`/`write_system`; every
System/TL descriptor is marked `producerShared` because a write affects all
interfaces and sessions of the CTI. A camera connection refuses Interface and
System/TL targets, and an Interface write is refused while any camera of that
Interface is leased. DataStream targets
use `DataStream:<index>:<generation>`; changing away and back invalidates old
targets. Connection UUIDs, current
transitive selector values and query-observed revisions qualify targets. Integer
values remain signed 64-bit; SDK readback may differ from a requested value.
Descriptors carry bounded category paths, visibility, representation and
selector relations for the consumer tree. The checked write revalidates access,
constraints and complete selector context under the producer lock through the SDK
setter. After setter
preparation completes, the lease observes actual state. Failed observation retains an applied effect
and explicitly unavailable readback.
Unreadable values are absent and incomplete selector observations refuse writes.
`requestParameterChanges` serves one snapshot and revision-stamped deltas per
connection through a bounded queue; overflow replaces pending deltas with an
explicit resync snapshot. A pending initial inventory observes each node once,
checks cancellation between node reads, and never publishes or records
observations after its subscription is released. GUI operations and external
requests share control admission; raw-register modal
inspection also holds that admission. Writes never select a context or stop Live
implicitly. TriggerSoftware retains the existing trigger/receive path.
Revisions count observed changes; stream generations additionally fence selection
ABA. The producer lock serializes consumer SDK access, but does not make an
autonomously changing physical device transactional. The module also declares
`onegen.stream-select` (enum data-stream prompt), `onegen.copy-module-settings`
and `onegen.restore-module-settings` with semantic `ToolPresentation` metadata.
Raw-register API writes and cancellation of pending Single remain outside this
contract.

The same controller implements the optional read-only `IDeviceParameterQuery`
interface (`Playground.IDeviceParameterQuery/1.0`). A query resolves only the
requested live connection identity and optional exact, case-sensitive scope and
name (`RemoteDevice`, `DataStream:<index>:<generation>`, `Device`, `Interface`,
`System/TL`); an unmatched or unknown scope/name or wildcard text returns an
empty successful page, never a pattern or another connection. Camera queries
observe only the requested module map and Interface/System queries only the
requested Interface or System/TL map; a stale DataStream generation observes no
map and matches nothing. Pages copy at most 128 descriptors in stable owner
order with preserved access, units, errors, values, revisions, selector context
and selector relations, plus an optional continuation bound to the exact filter,
a nonzero coherent inventory revision and the next offset. The inventory revision
advances only when the connection generation changes or the ordered exact
targets change — an entry is added, removed or reordered, a target's selectors
change, or the observed DataStream scope's selection generation changes; a
value or other descriptor-field change advances only that leaf's revision and
keeps a continuation valid. Stale
continuations and out-of-range offsets complete with a read-only `Conflict` page
whose failed result carries no descriptors or continuation. Missing scopes and
stale DataStream generations return a successful empty page without continuation
and a `Conflict` page with one, without retaining per-scope state or duplicating
descriptor payloads: storage keeps only ordered scope/name/selector keys for live
supported scopes, retires obsolete DataStream generations, and never reuses a
revision after counter exhaustion. A missing optional Interface or System/TL map
is treated as absent without masking a real optional-map enumeration error, which
fails the query instead of returning a partial wildcard success. Admission and
callbacks use the existing parameter-control scheduling and drain policy; queries
change no selector, connection, acquisition or stream selection and never call the
public full-inventory operation. Optional parameter batch, event and
structured-value capabilities are not implemented.

GenTL 1.5 multipart buffers are retained without a vendor SDK. The Playground
adapter assembles standard PFNC `Coord3D_ABC32f` and `Coord3D_C16` range data
with matching mono intensity and confidence parts. SFNC coordinate scale,
offset, invalid-value, and distance-unit features are snapshotted before
acquisition; missing calibration is never guessed into physical units, so the data is
published as an uncalibrated pixel grid or as raw bytes and the anomaly is counted.

GenDC parsing, vendor motion/trigger recipes, and proprietary pixel formats are
not GenTL services and still require a documented standard payload or an explicit
device-family profile before removing their SDK paths.

## Vendor SDK replacement map

| Existing module capability | GenICam replacement in OneGen | Status |
| --- | --- | --- |
| Camera discovery, connection, feature tree, Single/Live/Stop | GenTL system/interface/device/stream plus remote GenApi | Implemented |
| Camera 2D image delivery | PFNC image payload, standard GenTL JPEG payload, and owned buffer copy | Implemented; unpacked multi-byte pixels convert both byte orders; packed `p` stays LSB-first |
| Camera multipart XYZ, intensity, confidence | GenTL parts plus PFNC and SFNC Scan3d metadata | Implemented for unpacked/packed C/AC/ABC, 64f, disparity, RectifiedAC, and spherical/cylindrical reconstruction |
| Camera stereo DisparityC | SFNC baseline, focal length, and optional principal-point reconstruction | Implemented; hardware pending |
| Camera GenDC | GenDC descriptor parsing | Pending payload evidence |
| Framegrabber board/applet/camera feature access | GenTL interface/device/remote-device module node maps | Implemented when exposed by the CTI |
| Framegrabber DMA selection and source routing | GenTL data-stream enumeration and selection | Implemented one active stream at a time |
| Framegrabber applet/configuration files | CTI-owned GenApi features and standard feature persistence | Feature bags implemented with selector-aware verification; native applet loaders remain producer-owned |
| Gocator discovery/configuration/acquisition | A vendor GenTL producer exposing equivalent devices and features | Blocked: current module uses GoPxL/GDP and includes no CTI |
| Gocator uniform/profile/surface messages | Standard PFNC multipart range or a documented GenDC layout | Pending producer contract |
| Heliotis discovery, features, trigger, multipart acquisition | Diaphus CTI, GenApi, software trigger, GenTL parts, and generic chunk metadata | Implemented generic path; hardware validation pending |
| Heliotis stage/profile commands | GenApi nodes exported by Diaphus | Available through the feature tree; profile automation pending hardware validation |

## Feature access and XML loading

The feature tree exposes Remote Device, Data Stream, Device, Interface, and
System/TL node maps. Remote-device categories appear directly under the
`model (serial)` root. Visible readable or writable features are shown;
writable-only values remain blank/indeterminate until explicitly supplied.
Integer editors preserve signed 64-bit decimal values. Float editors preserve
double precision; node range, increment, unit, and preferred representation are
available in their tooltip. GenApi verifies numeric writes and constraints.

XML retrieval tries up to 16 advertised URLs, with variable-length URL and port
names. Local and file XML/ZIP reads are limited to 32 MiB and checked for short
reads. HTTP(S) retrieval rejects redirects, empty responses, non-200 status, and
transfers above 32 MiB. Windows uses WinHTTP with bounded phase timeouts and a
15-second deadline checked between reads; other platforms use installed libcurl
when found at configure time, with a 15-second total timeout. HTTPS certificate
verification stays enabled. Without libcurl, HTTP URLs report an explicit error
and subsequent URLs are still tried. The transfer limit does not bound ZIP
expansion inside GenApi. File URL paths decode percent escapes and use UTF-8 filesystem paths.

Set `ONEGEN_TRACE_CONNECT=1` before starting the consumer to enable monotonic
Connect stage timings. The producer layer reports device refresh/open, per-module
XML, stream preparation, and feature snapshots; the Host device panel reports the
open call and panel construction. Timing lines go to the consumer log. Timings are
disabled by default.

The common panel does not periodically poll or refresh the feature tree.
Operation-boundary refreshes and queued GenApi invalidations remain. The explicit
lease polling API can advance GenApi-declared intervals and drain events; the Host
panel does not invoke it on a timer. Producers that
support `EVENT_FEATURE_INVALIDATE`, `EVENT_MODULE`, or `EVENT_REMOTE_DEVICE`
are handled with bounded event sizes and at most 32 drained messages per channel
per poll. Numeric and string generic event IDs are supported. Device event
notification features are not enabled automatically; producer compatibility and
real notification configuration still require device validation. Automatic
`EVENT_FEATURE_CHANGE` cache injection and `EVENT_ERROR` decoding are not provided.

Raw Register nodes require explicit inspection; writes require an explicit opt-in,
exact hexadecimal byte length, write access, and stopped Live. Raw access is
bounded to 64 KiB and registers are not read eagerly during tree snapshots.
The feature-tree context menu copies/restores the selected module's GenApi feature
bag through the clipboard. Restoration uses selector state and verifies values.
A failed restore can have applied earlier entries; it is not transactional.

Copied `FeatureNode` observations include direct GenApi selecting features,
including hidden or unreadable selectors. Selector records are shallow copies;
their readable flags and observation errors determine whether a value is known.
Integer values retain signed 64-bit precision through copied observations and
diagnostic JSON. Value/constraint observation failures are explicit rather than
successful default values. These observations do not change selectors or provide
an atomic write-validation/acquisition fence; consumer feature commands must
revalidate connection and selector context at their owning execution boundary.

Single-image payloads are copied from the producer's image offset using the
declared row stride and delivered height; prefix bytes, Y padding and trailing
chunk metadata are excluded. Available chunk descriptors are checked against
delivered bytes and retained in `Frame::chunks` as owned ID/offset/raw-byte data,
including in delivered frames; a descriptor outside the delivered bytes is skipped and
recorded in `Frame::BufferInfo::repaired` without removing the image. A buffer whose
announced data exceeds its storage is cut at the storage end, a part that reaches past the
delivered bytes keeps only the bytes that exist, and an image layout larger than the
delivered bytes keeps the delivered prefix for the adapter to zero-fill. An incomplete buffer keeps its declared height instead of shrinking to the complete rows, so the lost tail is zero-filled and counted as truncation. A missing storage
pointer is an SDK failure and still fails the acquisition. Chunk-only and other non-image payloads retain
their raw bytes but are not interpreted as images by the graphics adapter.
Chunk geometry is read while attached to the GenApi node map; general decoded
chunk values are not exposed by this raw-byte contract. Compressed images with
attached chunks require a known image boundary. Physical producer compatibility
still requires captured-buffer validation.

3D conversion supports unpacked PFNC C, AC and ABC at 8/16-bit integer and 32/64-bit
float depth, plus packed 10/12-bit `p` layouts. AC/ABC support interleaved and planar
storage in either byte order. CalibratedC needs only C calibration, including a readable
C-only selector or selector-free scalar calibration identified by an explicit CalibratedC
mode. RectifiedC requires all three calibrated axes and applies physical XY sampling.
CalibratedAC reconstructs B from the declared uniform row scale/offset. ABC grid
payloads retain explicit XYZ; CalibratedABC_PointCloud produces only unorganized
points from the RangeFrame world domain so meter/inch conversion cannot split Z
from XY, with invalid points removed and auxiliary fields kept aligned. Separate
A/B/C planes must have unique matching source/region IDs, dimensions and namespace.
Auxiliary fields must match the selected range source/region. UncalibratedC is a
native scalar preview with unspecified physical XY, not calibrated geometry.
DisparityC reconstructs Z as baseline*focal/disparity when those nodes exist;
principal-point projection is applied when U/V are present. RectifiedAC uses the
same A/C samples and uniform B row reconstruction as CalibratedAC. Spherical and
Cylindrical ABC/AC/RectifiedC samples are converted to Cartesian using radians after
scale/offset. Meter and inch distance units convert physical axes to millimetres
and leave PixelGrid X/Y as pixel indices. Confidence1 and Confidence1p are preserved
as 0/1 auxiliaries. Calibration availability, output mode, coordinate system and
stereo parameters are retained in delivered frames.
Endian identifier 0 retains the legacy native-host interpretation; explicit
little/big endian identifiers use byte-order conversion for unpacked multi-byte
coordinates and 2D images. Packed `p` formats stay LSB-first.
Known encoder-dependent Linescan modes, Scan3d transform matrices, GenDC containers,
multiple simultaneous range presentations and per-part calibration selector contexts
are not implemented. They require their own metadata and presentation contracts;
no vendor-specific acquisition bypass or invented physical calibration is used.

OneGen intentionally does not emulate frame-grabber applet loaders, GoPxL REST/GDP,
or C4Hdl calls. A CTI must expose the equivalent operation through GenTL/GenApi;
otherwise that operation is not portable GenICam functionality.

```cpp
#include "OneGen.h"
#include <iostream>

onegen::OneGen gentl;
gentl.loadCti("/path/to/Producer.cti");
for (const auto& device : gentl.enumerate())
  std::cout << device.id << '\n';
```

The repository follows the Camera/Gocator layout: public headers live next to
sources in `C++/`, internals in `C++/Internal/`, and the Playground plugin under
`C++/Utility/PlaygroundAdapter/`. Producer coordination and the pinned direct lease sink live in `C++/Utility/Producer/`; at runtime they execute inside the Playground device worker. The EMVA GenICam fetch cache is `genicam/`; vendor `.cti` files are not stored in the module.

Playground composes the optional `OneGen::PlaygroundAdapter` and `OneGenPlugin`
targets while OneGen keeps its implementation and package identity independent.
The plugin package stages no Qt Widgets, `Playground::UI` (DesignSystem) library, and
no OpenGL dependency.

The current worker-only Playground session state is described under
[Playground device panel](#playground-device-panel); the retired
[in-process producer note](docs/IN_PROCESS_PRODUCERS.md) is a short module-owned
historical pointer, not a Playground contract.

## Playground device panel

Playground owns the one device panel for every device session. OneGen no longer
ships a widget library, creates no session widget or dock, and returns only
value data and its source controller. Favorites live in the Host panel's default
`Plugins/<packageId>/Favorites` store; the retired OneGen node list has no
migration. Feature search, favorites, connection controls, parameter editing and
acquisition actions come from the common panel and the controller's declared tools.
The package ships contract-2 full-panel QML
(`Utility/PlaygroundAdapter/Package/Payload/ui/DevicePanel.qml`) composed from
the Host `Playground.DevicePanel` Hierarchical panel, with the declared
`onegen.*` actions rendering in the Host header declared-actions row and
invoking through the bridge; aggregate
start/stop uses the session `source.start`/`source.stop` route, which starts
and stops every connected camera stream.
