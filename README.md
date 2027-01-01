# OneGen

OneGen is a C++20 GenTL consumer library. It loads CTI producers at runtime,
enumerates cameras, acquires owned frame payloads, and exposes GenApi features.

## Build

Requirements: CMake 3.24+, a C++20 compiler, and network access for the pinned
EMVA GenICam package cached under `genicam/`. For extracted local packages, set
`ONEGEN_GENICAM_ROOT`, `ONEGEN_GENICAM_RUNTIME_ROOT`, and `ONEGEN_GENTL_INCLUDE`.
The Playground plugin additionally needs the installed Plugin SDK. SDK 1.0
ships source and needs no Qt to build the plugin library. Qt 6 is needed
for the optional plugin tests; the plugin target does not link Qt.

```sh
cmake -S . -B build
cmake --build build
cmake --build build --target check
```

## Installed consumer SDK plugin build

The standalone plugin is written against the Playground Plugin SDK v1
(`<Playground/DevicePlugin.h>`) and built by one
`playground_add_device_plugin()` call. It consumes the installed
`PlaygroundPluginSDK` through `find_package`; only this repository, the
installed SDK and the pinned EMVA GenICam package are needed. For a package
build without Qt, disable `ONEGEN_BUILD_TESTS`. If Qt Core is found during
configuration, the current CMake checks Concurrent as well; this does not
link Qt to the plugin. The optional plugin tests require Qt Core (and that
Concurrent configuration check).

Package only (no Qt required):

```sh
cmake -S . -B build/plugin -DCMAKE_PREFIX_PATH="<PluginSDK>" -DCMAKE_CONFIGURATION_TYPES=Release -DCMAKE_BUILD_TYPE=Release -DONEGEN_BUILD_PLAYGROUND_PLUGIN=ON -DONEGEN_BUILD_TESTS=OFF
cmake --build build/plugin --config Release --parallel 4
```

Independent module tests with a Qt kit:

```sh
cmake -S . -B build/plugin-tests -DCMAKE_PREFIX_PATH="<PluginSDK>;<Qt-prefix>" -DCMAKE_CONFIGURATION_TYPES=Release -DCMAKE_BUILD_TYPE=Release -DONEGEN_BUILD_PLAYGROUND_PLUGIN=ON -DONEGEN_BUILD_TESTS=ON
cmake --build build/plugin-tests --config Release --parallel 4
ctest --test-dir build/plugin-tests -C Release --output-on-failure
```

The generated package is `build/plugin/packages/Release/plugins/onegen/current`.
It contains the module, the GenICam runtime libraries and their license files
under `runtime/`, the manifest, the icon and the SDK build identity. The GenICam
license allows to distribute the libraries only together with these files, so
the build fails when the runtime does not have them. The package declares
`per-genTL-producer` instancing with `genTLConsumer` and
`genTLExternalProducers`, so the Host runs one worker per producer file the
user chose and namespaces the public device ids of each worker by CTI filename
and file digest. Use a source SDK 1.0
and a Release build for the target platform and architecture.
The plugin runs on a Playground of the same major version at or above its
SDK version. It need not use the Host's compiler or Qt; on Windows its MSVC
toolset must not be newer than the runtime shipped by Playground. This
consumer gate does not establish cross-platform binary compatibility. When
selecting another SDK in an existing build directory, update `PlaygroundPluginSDK_DIR` explicitly or
configure a fresh build directory.


### Pinned published SDK validation (standalone repository)

After the SDK is published, run the independent consumer entry point from a
OneGen checkout, with Python 3.11+, CMake/Ninja, and the native Release toolchain
(MSVC x64 on Windows or Apple Clang arm64 on macOS):

```sh
python3 -B .github/scripts/check_published_sdk.py --qt-prefix "<Qt-prefix>"
```

It pins `v1.0.0-sdk` on `Minu-Park/Basler-Playground` in source (no `latest`,
Playground checkout, credentials, or draft fallback). It checks the exact
stable public release, downloads `sdk-artifacts.json` and its exact ZIP,
verifies the SHA-256 before fresh extraction, checks the installed content
index and clean Release build identity, and uses only that extracted SDK for
CMake. It runs the full core and SDK owner-test roster (including plugin
capture/device tests) and stages `build/published-sdk/plugin/packages/Release/plugins/onegen/current`.
The staged `sdkCoreVersion` and `minimumCoreVersion` must both be the SDK
version; the staged build identity must match the verified extracted SDK. A
future 1.x SDK upgrade is a reviewed change to the pinned `SDK_VERSION`, not
an implicit newer download. Choose a fresh `--build-dir` for subsequent runs.

A locally prepared candidate can use the same verifier and build entry point
by providing the directory containing the release-format manifest and archive:

```sh
python3 -B .github/scripts/check_published_sdk.py --local-release-dir "<candidate-files>" --build-dir build/local-sdk-candidate --qt-prefix "<Qt-prefix>"
```

This is explicitly local candidate evidence, not public-release acceptance;
the override is unavailable in hosted CI. The independent
`OneGen Published SDK Validation` workflow is manual-only until the exact SDK
is published and the owner separately approves activation. The macOS job is
release-consumer validation, not a new routine Core PR merge gate. OneGen Core
CI runs the new offline verifier fixtures without downloading the SDK; its
existing core build/tests and Playground integrated pinned-consumer lane stay
unchanged. Linux remains a development test, not a released Playground binary.

This entry point stages a package for validation; it does not publish tags,
GitHub releases, catalog entries, or runtime archives. GenICam runtime and
license files come from the existing pinned EMVA distribution; authorization
for redistributing any third-party vendor CTI/runtime is separate. External
producer trees must be installed by their owner and are not bundled by OneGen.


## Runtime

The adapter retains the original readable transport bytes and reported GenTL
format identity, namespace, part layout and capture facts. It interprets
[GenTL 1.6 namespaces](https://www.emva.org/wp-content/uploads/GenICam_GenTL_1_6.pdf#page=151)
as follows.

- Namespace 4 (PFNC 32-bit) uses the full PFNC registry.
- Namespace 1 (GigE Vision) first uses exact GigE Vision registry entries,
  including `RGB12V1Packed` (`0x02240034`). Only if that lookup misses can the
  adapter consult PFNC for one of the 40 shared codes in
  [`isSharedLegacyGigEVisionFormat()`](C++/Utility/PlaygroundAdapter/OneGenGraphicsFrameAdapter.cpp).
  If neither lookup matches, the component stays original-only.
- Namespace 0 (unknown), 2 (IIDC), 3 (PFNC 16-bit), vendor-defined and missing
  namespaces keep the original component without interpreting the pixel format.

The namespace 1 fallback matches full codes without truncation. Its list pairs
[legacy GVSP values](https://help.intervalzero.com/product_help/RTX64_4/Content/Topics/Vision/APIs/GVSP_PIXEL_TYPE.htm)
with the corresponding [PFNC values](https://www.emva.org/wp-content/uploads/GenICamPixelFormatValues.pdf).
The [iBoost GigE camera manual](https://www.visiondatum.com/upload/down/iBoost/UM/User_Manual_iBoost_SWIR_GigE_Line_Scan_VT_Ver.2.4.11_EN.pdf#page=18)
documents the shared `Mono14` value (`0x01100025`).

A registry match identifies a format. Display also requires a layout whose samples
can be located. Every delivered part becomes one source component with its reported
identity and exactly its received bytes, and the image or Range refers to these
samples. Nothing is unpacked, swapped, padded or rounded on the way: packed, planar
and big-endian data stay as they are, and consumers read the stored values. Samples
that a buffer lacks are invalid; they are never filled in. This includes odd-width
formats whose rows begin inside a group of samples. Unknown formats, a missing format identity, and rows that lie closer
together than their samples need remain original components without an image. The
first such frame of each capture logs the reported component identity.
A payload with no readable image or part bytes, a
chunk payload that reports no image, and storage or transport refusals publish no
frame. A producer that cannot answer whether a chunk payload contains an image
is not treated as reporting that there is none: acquisition retains the image
only when bounded image evidence lies inside the delivered bytes, not from
announced buffer capacity alone.

Contradictions between a buffer and its description are counted per frame (`OneGenAnomalies`, without allocation) and become sampled log text in the plugin: the first such frame and every hundredth, and the first and every hundredth rejected frame. There are no structured rejection records in Plugin SDK v1.

Pass a vendor CTI file to `OneGen::loadCti()`, then enumerate devices or open a camera by ID, user-defined name, IP address, serial number, display name, or model. Loading a CTI executes vendor code, so only use trusted producers. Standalone discovery resolves `.cti` entries from `GENICAM_GENTL64_PATH` or `GENICAM_GENTL32_PATH`, without vendor-specific paths or filenames. The plugin uses the exact producer files the user chose (`setSearchFiles()`); an empty list never falls back to ambient paths. The package manifest declares `genTLConsumer`, `genTLExternalProducers` and per-CTI instancing. Producers load in the worker process, one OneGen system per canonical CTI, and control and feature calls are serialized by the producer lock; blocking Single and Live acquisition run outside it so stop and the software trigger can interrupt them. Each producer loads from its install directory so relative dependencies resolve. A CTI whose shipped libraries collide with different same-named libraries already loaded in the process is refused before load. On Windows, OneGen also follows the CTI's static and delay-load imports, registers the producer's library directories (including vendor runtimes found through `PATH`) for the producer lifetime, and refuses a CTI with an import it cannot find. Discovery reports such a module-guard refusal as a structural partial search problem with an empty target list, so other producers remain usable; initialization and enumeration failures stay hard failures. Retiring a drained producer closes its transport, releases its native mapping and removes its search registrations. A native fault in a producer terminates the process. Do not copy a CTI without its producer tree. The retired [in-process producer note](docs/IN_PROCESS_PRODUCERS.md) is module-owned history; the current worker-only session contract is the Plugin SDK v1 header in Playground.


The plugin presents each enumerated Interface as a parent device that cannot capture and each camera as its child. Interfaces without cameras are listed too. Device ids encode the escaped CTI filename, InterfaceID and DeviceID, not the producer directory, so they are unique in one search (including one camera seen on two network interfaces) and stay the same between searches, restarts and relocation of the producer file or a move to another computer. The full canonical producer path stays in the device details and internal routing. A search that would give the same public id to different producer paths is refused explicitly instead of overwriting entries. Opening a camera opens its Interface implicitly; an explicitly opened Interface stays open until it is closed. Several cameras of one Interface can be open at once in one session.

The claim key follows the GenTL Interface type: a CoaXPress or Camera Link board Interface takes `frameGrabberKey()` from the `SN_<serial>` token of its InterfaceID and its cameras inherit the claim, while GigE Vision and USB3 Vision Interfaces claim per camera with `cameraKey(serial)`. A board without a serial token and a camera without a serial number stay unclaimed. Unknown Interface types are treated as exclusive boards.

Single writes `AcquisitionMode=SingleFrame`, Live writes `AcquisitionMode=Continuous`; only `AcquisitionMode` is written, a changed value is logged, and a missing, unwritable or unsupported mode disables the corresponding capture with that reason instead of failing it later. A Single is a Live of one frame: both receive on the same thread and the same way, so parameters, the software trigger command and stop work during both. A Single completes after its frame is delivered or failed, or with `grab timeout` when none comes within ten seconds. A Single whose frame is dropped because no frame memory was free completes at once with the refusal reason.

When the camera or the producer does not end an acquisition cleanly, `Camera::stop()` finishes the whole cleanup and then throws the reason once, and the plugin reports it as the result of the stop. A Single still delivers its frame. The next start opens a new stream, because a stream that did not stop cannot be started again. Stopping twice, a counted acquisition that has already ended, and a camera to which the producer reports no access any more are not failures of the stop. A failed transfer alone does not count as a lost camera, so its error is reported.

`Camera::lost()` tells whether an open camera has disappeared. It reads one register that every GigE Vision, USB3 Vision, CoaXPress and GenCP camera has, past the GenApi caches, because a producer may go on to list a camera without power and to report it as open. The camera is lost once it has not answered for three seconds, or at once when the producer reports no access. A camera that waits for a trigger answers, so missing frames never count. A camera that does not have the register is only lost when the producer says so. The plugin asks once a second and reports the loss with `deviceLost()`; Playground then stops and closes the camera, and it can be opened again when it is back.

Live and Single announce the frame buffers of Playground to the producer (`DSAnnounceBuffer`), so the producer receives straight into them. The image and the Ranges of such a frame refer to the received bytes, multipart buffers included, so showing them copies nothing. Calculated samples need memory of their own; when they do not fit into the announced slot, the whole frame is copied once. A buffer returns to the producer when nobody reads its frame any more. Such a frame says the same as a copied one, incomplete frames included.

When the producer has no `DSAnnounceBuffer`, refuses the buffers or needs an alignment above 4096 bytes, the plugin logs the reason and uses the buffers of the producer and the direct frame path when the stream payload size is known: the GenTL buffer is written once into `GraphicsFrameBuilder` memory reserved in place (several builders can be open at a time), and when no memory or lease slot is free the buffer is requeued without copying and the drop is counted by the SDK. Frames that need calculated samples use the owned path.

`metadata.frameIndex` and `metadata.frameId` are the frame number that the producer reported, zero included, so gaps show frames that did not arrive. Without a number neither is set here, and Playground numbers the frames.

Every image and range carries the same capture information; no value is invented where nothing was reported:

- `time`, on the device clock: nanoseconds when the producer reports them, otherwise the raw ticks with the tick rate of the device (`DEVICE_INFO_TIMESTAMP_FREQUENCY`, read once at open). `ticksPerSecond` is zero when the rate is unknown, and the ticks then only give an order.
- `camera`: vendor, model and serial number as the device search reported them.
- `ExposureTime` in microseconds only from the `ChunkExposureTime` value of the same buffer. Exposure can change during capture, so without chunk data it is not stated.
- An incomplete buffer with received samples is still shown and has `incomplete` (true), `receivedBytes` (`BUFFER_INFO_SIZE_FILLED`) and `expectedBytes` (`BUFFER_INFO_DATA_SIZE`), the two counts when the producer reports them, zero included. Intended extent is not delivered bytes: a reported zero yields no image samples, and an unavailable filled count on an incomplete buffer refuses acquisition rather than reading old storage. A wholly empty frame is not published. Check `incomplete` before measuring: samples beyond the received extent are invalid, but a camera can also leave out bytes in between.

Parameters come from the five GenApi modules, one scope each: `RemoteDevice`, `DataStream`, `Device` on a camera, and `Interface` plus the producer-global `System/TL` on its Interface. Scope names are the same in every session, so scripts and favorites can rely on them. Writes to System/TL are marked `shared`. Interface parameters are read-only while any camera of that Interface is open. `DataStream` is the selected stream: the selection is the `SelectedDataStream` choice parameter in the Device scope, and its parameters are declared again under the same scope when it changes. A script that means one particular stream of a camera with several selects it first. Category paths become parameter groups, GenApi visibility becomes the Basic/Hidden level, hexadecimal, IPv4 and MAC integers use a text editor, and selecting features are declared so the SDK derives selector values and relations. GenApi invalidation callbacks only announce the changed parameter; every read observes its own node under the producer lock and keeps nothing stale. Commands such as `TriggerSoftware` run through the same checked write path.

The actions `onegen.copy-module-settings` and `onegen.restore-module-settings` serialize and restore one module's GenApi feature bag (camera modules on a camera, Interface and System/TL on the Interface) and take the module as a choice argument. Restoring stops while acquisition runs and refuses while the camera keeps the Interface busy; a failed restore can have applied earlier entries and is not transactional. Raw register nodes are not declared as parameters, and raw-register inspection remains outside the Plugin SDK v1 contract.


GenTL 1.5 multipart buffers are retained without a vendor SDK. The Playground
adapter assembles standard PFNC range data, including `Coord3D_ABC32f`,
`Coord3D_C16` and `Coord3D_C32f`, with matching mono intensity and confidence
parts. Multipart assembly requires an actually reported matching source ID and either a matching
reported region ID (GenTL 1.6 defines a region as having one offset/size) or, when both regions are
unreported, equal reported X and Y AOI offsets. Reported offsets must agree when present; asymmetric
offset reports are not silently matched. Unknown source or region does not stand for numeric zero.
Without sufficient identity evidence, data remains independent; no single-source fallback is inferred
just because all tags are absent. Viewer group IDs include grid dimensions, unlike resource IDs
which remain independent of changing AOI geometry. Source metadata retains the reports themselves.
A unique explicitly reported Intensity component takes precedence over other scalar parts on that grid.
A sole Reflectance or unspecified-purpose Mono auxiliary retains the existing intensity display
compatibility; different or ambiguous component purposes remain independent. Confidence is paired
only when unambiguous. Reported ComponentSelector identities and SFNC component IDs determine
purpose, not arrival order or the Mono format itself.
SFNC coordinate scale, offset, invalid-value, and distance-unit features are snapshotted before
acquisition; independently reported capture scale, offset and validity facts for each A/B/C axis are
retained, and a conflicting partial chunk is never replaced by the earlier snapshot. Missing
calibration is never guessed into physical units, so the data is published as an uncalibrated
pixel grid or as raw bytes and the anomaly is counted.

GenDC parsing, vendor motion/trigger recipes, and proprietary pixel formats are
not GenTL services and still require a documented standard payload or an explicit
device-family profile before removing their SDK paths.

## Vendor SDK replacement map

| Existing module capability | GenICam replacement in OneGen | Status |
| --- | --- | --- |
| Camera discovery, connection, feature tree, Single/Live/Stop | GenTL system/interface/device/stream plus remote GenApi | Implemented |
| Camera 2D image delivery | PFNC image payload, standard GenTL JPEG payload | Implemented; every format that GraphicsEngine can read is shown from its original samples, packed and big-endian ones included |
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

The standard device panel shows the declared parameters; it does not periodically poll the feature tree. Operation-boundary reads and queued GenApi invalidations remain. The explicit lease polling API can advance GenApi-declared intervals and drain events. Producers that
support `EVENT_FEATURE_INVALIDATE`, `EVENT_MODULE`, or `EVENT_REMOTE_DEVICE`
are handled with bounded event sizes and at most 32 drained messages per channel
per poll. Numeric and string generic event IDs are supported. Device event
notification features are not enabled automatically; producer compatibility and
real notification configuration still require device validation. Automatic
`EVENT_FEATURE_CHANGE` cache injection and `EVENT_ERROR` decoding are not provided.

Copied `FeatureNode` observations include direct GenApi selecting features,
including hidden or unreadable selectors. Selector records are shallow copies;
their readable flags and observation errors determine whether a value is known.
Integer values retain signed 64-bit precision through copied observations and
diagnostic JSON. Value/constraint observation failures are explicit rather than
successful default values. These observations do not change selectors or provide
an atomic write-validation/acquisition fence; writes revalidate access,
constraints and the complete selector context under the producer lock through
the SDK setter and observe the actual state afterwards.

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
delivered bytes keeps the delivered prefix. A known image end bounds this prefix even when a chunk payload
contains additional bytes. Planar images retain every declared plane position, including zero-byte planes.
A wholly empty multipart sibling retains its original ordinal and reported descriptor in `Frame::parts`;
when other siblings make the frame publishable, the adapter records its actual reported GenTL facts as
a frame attribute `GenTL.BUFFER_PART_INFO.missing.<index>` (semicolon-separated decimal fields; unreported
fields omitted). Its `retainedBytes=0` is the safe readable span, distinct from the
optional producer-reported `DATA_SIZE`. No separate entirely empty GF source component or sample is fabricated. If the frame
attribute count limit is reached, `GenTL.missingPartDescriptorsOmitted` counts further descriptors. An incomplete buffer keeps its declared height instead of shrinking to the complete rows, so the lost tail is invalid and counted as missing bytes. The declared height also stays when samples that share bytes follow each other across the rows and all of them arrived: a producer that divides their bytes by whole bytes for each row reports fewer rows than it delivered. A missing storage
pointer is an SDK failure and still fails the acquisition. Chunk-only and other non-image payloads retain
their raw bytes but are not interpreted as images by the graphics adapter.
Chunk geometry is read while attached to the GenApi node map; the only decoded
chunk value is `ChunkExposureTime` (`Frame::exposure_time_us`). Compressed images with
attached chunks require a known image boundary. Physical producer compatibility
still requires captured-buffer validation.

Ranges refer to the delivered samples of PFNC C, AC and ABC formats at 8/16-bit
integer and 32/64-bit float depth, plus packed 10/12-bit `p` layouts, interleaved or
planar and in either byte order. The calibration of each axis is the scale and offset
of its field, in double precision, and its invalid value marks missing samples; the
stored codes stay unchanged. Only values that are not a linear function of one stored
number are calculated: depth from disparity, and points from spherical or cylindrical
coordinates. Such a Range names the original components that it comes from. Direct
delivery and performance with real 3D cameras remain unverified.

CalibratedC needs only C calibration, including a readable
C-only selector or selector-free scalar calibration identified by an explicit CalibratedC
mode. RectifiedC requires all three calibrated axes and applies physical XY sampling. Only such a
range is `UniformPhysical` with X/Y scales and offsets; explicit X/Y values and pixel grids leave
them at their defaults.
CalibratedAC takes B from the row number and the declared row scale and offset.
ABC data keeps explicit XYZ for both CalibratedABC_Grid and CalibratedABC_PointCloud;
Playground derives the points from this Range and omits invalid ones. Separate
A/B/C planes must be unique within the reported source/region or source/AOI grid, with matching dimensions and namespace.
Auxiliary fields require the same reported grid evidence. UncalibratedC is a
native scalar preview with unspecified physical XY, not calibrated geometry.
DisparityC reconstructs Z as baseline*focal/disparity only from reported pixel disparities and usable stereo parameters. The baseline uses its declared length unit, or the SFNC metre convention for the standard node when no unit label is reported; derived depth and optional Cartesian X/Y are in millimetres, independent of the input disparity unit. Principal-point projection is applied when U/V are present. The original bytes and input Scan3d mode, unit, independently observed coordinate C scale/offset and invalid flag/value, and available stereo values remain capture facts (`GenICam.Scan3d*` attributes), not the derived Range calibration. A known enabled invalid marker applies to native samples even when physical calibration cannot be formed; an unavailable marker never substitutes zero. A partial chunk's missing C calibration may fall back to the acquisition snapshot only if every observed C value agrees with that snapshot. A missing/unsupported disparity conversion or unsupported scalar coordinate mode stays a native scalar preview; unsupported multiaxis geometry stays original-only. RectifiedAC uses the
same A/C samples and uniform B row reconstruction as CalibratedAC. Spherical and
Cylindrical ABC/AC/RectifiedC samples are converted to Cartesian using radians after
scale/offset. Without a known `Scan3dDistanceUnit` the length unit stays unspecified. Meter and inch distance units convert physical axes to millimetres
and leave PixelGrid X/Y as pixel indices. Confidence1 and Confidence1p stay 0 or 1. Calibration availability, output mode, coordinate system and
stereo parameters are retained in delivered frames.
PFNC does not define the byte order of samples with several bytes, and a producer may
leave `BUFFER_INFO_PIXEL_ENDIANNESS` out or report it as unknown. Such samples are read
in the byte order of the host, and the source component and what refers to it have the
attribute `byteOrderAssumed` (true). "Incomplete and assumed samples" of the Plugin SDK
guide defines it, like `incomplete`, for all plugins and consumers. Packed formats have a fixed byte order, whatever
the producer reports.
Known encoder-dependent Linescan modes are retained without inventing a physical Y coordinate from the row index; scalar parts may be previewed in their native domain and multiaxis parts remain original-only. Scan3d transform matrices, GenDC containers, multiple simultaneous range presentations and per-part calibration selector contexts are not implemented. They require their own metadata and presentation contracts;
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

The optional `OneGen::PlaygroundAdapter` target holds the frame conversion
library, and `OneGenPlugin` is the Plugin SDK v1 module built from it by one
`playground_add_device_plugin()` call, while OneGen keeps its implementation
and package identity independent. The plugin package stages no Qt or
`Playground::UI` (DesignSystem) library and has no OpenGL dependency.

The current worker-only Playground session state is described under
[Playground device panel](#playground-device-panel); the retired
[in-process producer note](docs/IN_PROCESS_PRODUCERS.md) is a short module-owned
historical pointer, not a Playground contract.

## Playground device panel

Playground owns the one standard device panel for every device. OneGen ships no
panel QML: the panel is drawn from the declared parameters, the copy/restore
actions and the connection-error status line of each camera. Feature search,
favorites, parameter editing and acquisition actions come from the common
panel. Aggregate start/stop over every connected camera is the Host session
route, which starts and stops each camera device of the session.
