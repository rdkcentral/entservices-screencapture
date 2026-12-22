# ScreenCapture Plugin Specification

## Overview

The ScreenCapture plugin is a Thunder (WPEFramework) plugin with callsign `org.rdk.ScreenCapture`. It captures the current display output as a PNG image and uploads it over HTTP(S) to a remote URL. Completion is reported asynchronously through the `uploadComplete` event.

## Purpose

Capture the current display output as a PNG and upload it to a remote HTTP(S) endpoint on request. This heading is required by the OpenSpec CLI validator; the template's Overview above is the full summary.

## Description

This spec describes the **current, as-implemented behavior** of the plugin in `plugin/`. Behavior that is surprising or arguably defective is listed under [Known Limitations](#known-limitations) in Open Queries. That list is not normative.

### Out of Scope / Not Implemented

`PRODUCT.md` and `ARCHITECTURE.md` describe capabilities that are **not present** in the code. They are not requirements of this spec:

- Retry logic or backoff on upload failure (a single attempt is made; there is no upload timeout set).
- Privacy controls / configurable capture restrictions for sensitive content.
- Data retention or lifecycle management of captured images (images are never persisted; they exist only in memory).
- Plugin-level access control or authentication of callers (beyond Thunder's own security layer).
- A `screencaptureplatform.h` platform abstraction (VNC and DRM are hard-wired).
- Image format options (output is always PNG) and runtime-tunable capture parameters.
- Progress events (only `uploadComplete` exists).
- An `IARMBus` dependency (none exists in the plugin sources); `Information()` returns text unrelated to screen capture.

## Requirements

### Requirement: JSON-RPC interface

The plugin SHALL expose the `Exchange::IScreenCapture` interface over JSON-RPC under the callsign `org.rdk.ScreenCapture`, version 1 (plugin API version 1.0.0). It SHALL provide the methods `uploadScreenCapture`, `sendScreenshot` and `putScreenshot`, and the event `uploadComplete`. Every method SHALL return a `Result` object `{ "success": <bool> }` alongside the Thunder error code.

#### Scenario: Methods are registered
- **WHEN** the plugin is initialized successfully
- **THEN** `uploadScreenCapture`, `sendScreenshot` and `putScreenshot` are registered on the JSON-RPC handler
- **AND** they are callable as `org.rdk.ScreenCapture.1.<method>`

#### Scenario: Methods are unregistered on shutdown
- **WHEN** the plugin is deinitialized
- **THEN** the JSON-RPC methods are unregistered via `JScreenCapture::Unregister`

### Requirement: uploadScreenCapture

`uploadScreenCapture(url, callGUID)` SHALL schedule a screen capture and upload it by HTTP **POST** to the caller-supplied `url`. It SHALL NOT consult RFC parameters.

#### Scenario: Valid URL
- **WHEN** `uploadScreenCapture` is called with a non-empty `url`
- **THEN** the call returns `Core::ERROR_NONE` with `result.success == true`
- **AND** a capture job is scheduled for immediate execution (the capture and upload happen asynchronously after the call returns)

#### Scenario: Empty URL
- **WHEN** `uploadScreenCapture` is called with an empty `url`
- **THEN** the call returns `Core::ERROR_GENERAL`
- **AND** no capture job is scheduled

#### Scenario: callGUID omitted
- **WHEN** `uploadScreenCapture` is called with an empty `callGUID`
- **THEN** the call is still accepted
- **AND** the previously stored `callGUID` (if any) is retained and used in the resulting event

### Requirement: sendScreenshot

`sendScreenshot(callGUID)` SHALL schedule a screen capture and upload it by HTTP **POST** to the URL configured in RFC. It SHALL be subject to the gating defined in [RFC gating](#requirement-rfc-gating-for-sendscreenshot-and-putscreenshot).

#### Scenario: Accepted
- **WHEN** `sendScreenshot` is called with a non-empty `callGUID` and RFC gating passes
- **THEN** the call returns `Core::ERROR_NONE` with `result.success == true`
- **AND** a capture job is scheduled for immediate execution

### Requirement: putScreenshot

`putScreenshot(callGUID)` SHALL behave exactly like `sendScreenshot` except that the upload uses HTTP **PUT** (`CURLOPT_CUSTOMREQUEST "PUT"`) instead of POST.

#### Scenario: PUT upload
- **WHEN** `putScreenshot` is called and RFC gating passes
- **THEN** the scheduled upload is issued with the HTTP method `PUT`

### Requirement: RFC gating for sendScreenshot and putScreenshot

Before scheduling a capture, `sendScreenshot` and `putScreenshot` SHALL validate their input and RFC configuration in this order, failing with `Core::ERROR_GENERAL` and `result.success == false` on the first failure:

1. `callGUID` is not empty.
2. RFC `Device.DeviceInfo.X_RDKCENTRAL-COM_RFC.Feature.ScreenCapture.Enable` can be read.
3. That value, compared case-insensitively, equals `"true"`.
4. RFC `Device.DeviceInfo.X_RDKCENTRAL-COM_RFC.Feature.ScreenCapture.URL` can be read.
5. That URL is not empty.

RFC values are read through `Utils::getRFCConfig` (`UtilsgetRFCConfig.h`).

#### Scenario: Empty callGUID
- **WHEN** `sendScreenshot` is called with an empty `callGUID`
- **THEN** it returns `Core::ERROR_GENERAL` with `success == false` and RFC is not consulted

#### Scenario: Enable key unreadable
- **WHEN** the `...ScreenCapture.Enable` RFC read fails
- **THEN** it returns `Core::ERROR_GENERAL` with `success == false`

#### Scenario: Feature disabled
- **WHEN** the Enable value is anything other than `true` (case-insensitive), e.g. `false`
- **THEN** it returns `Core::ERROR_GENERAL` with `success == false`
- **AND** `TRUE` and `True` are treated as enabled

#### Scenario: URL key unreadable or empty
- **WHEN** the `...ScreenCapture.URL` RFC read fails, or the value is empty
- **THEN** it returns `Core::ERROR_GENERAL` with `success == false`

### Requirement: Asynchronous execution and scheduling

Capture and upload SHALL NOT run on the JSON-RPC calling thread. The implementation SHALL schedule a `ScreenShotJob` on a dedicated `Core::TimerType` (`"ScreenCaptureDispatcher"`) for immediate execution, and API calls SHALL be serialized by an internal mutex (`m_callMutex`).

#### Scenario: Immediate return
- **WHEN** any of the three methods accepts a request
- **THEN** it returns before the screenshot is taken or uploaded
- **AND** the outcome is delivered only through the `uploadComplete` event

### Requirement: Screen capture pipeline

When a `ScreenShotJob` runs, the plugin SHALL first try to obtain a PNG from the VNC screenshot endpoint and, only if that fails and the plugin was built with `USE_DRM_SCREENCAPTURE`, fall back to DRM/KMS capture.

**VNC source**: HTTP GET `http://127.0.0.1:5800/screenshot.png` via libcurl, 5 second timeout, `CURLOPT_FAILONERROR`. The response is accepted only if the HTTP code is 200 and the body is at least 8 bytes with a valid PNG signature. The body is used as-is (not re-encoded).

**DRM source**: `DRMScreenCapture_Init` → `_GetScreenInfo` → allocate `pitch × height` bytes → `_ScreenCapture` → swap B and R channels of each 4-byte pixel → encode with libpng (8-bit RGBA, non-interlaced) → `_Destroy`.

#### Scenario: VNC succeeds
- **WHEN** the VNC endpoint returns HTTP 200 with a valid PNG
- **THEN** that PNG is uploaded and DRM capture is not attempted

#### Scenario: VNC fails, DRM available
- **WHEN** VNC fails (connection error, non-200, timeout, or invalid PNG) and the build defines `USE_DRM_SCREENCAPTURE`
- **THEN** a warning is logged and the DRM path is attempted
- **AND** on DRM success the encoded PNG is uploaded

#### Scenario: No capture source succeeds
- **WHEN** VNC fails and DRM is not compiled in or also fails
- **THEN** no upload is attempted
- **AND** `uploadComplete` is raised with `status == false` and `message == "Failed to get screen data"`

### Requirement: Upload behavior

The plugin SHALL upload the PNG bytes as the HTTP request body with header `Content-Type: image/png` using libcurl (`CURLOPT_POSTFIELDS`/`POSTFIELDSIZE`). The method is POST by default and PUT when requested by `putScreenshot`. The upload is a blocking call on the timer thread.

An upload SHALL be considered failed when libcurl returns an error, or when the HTTP response code is in the range 400–599. Any other completed transfer (including 1xx/2xx/3xx) SHALL be considered successful.

#### Scenario: Successful upload
- **WHEN** libcurl completes and the response code is not in 400–599
- **THEN** `uploadComplete` is raised with `status == true`, `message == "Success"` and the stored `call_guid`

#### Scenario: HTTP error response
- **WHEN** the server responds with a code in 400–599
- **THEN** `uploadComplete` is raised with `status == false` and `message == "Upload Failed: response code:<code>"`

#### Scenario: Transport error
- **WHEN** libcurl fails (e.g. cannot connect)
- **THEN** `uploadComplete` is raised with `status == false` and `message == "Upload Failed: <curlcode>:'<curl error string>'"`

#### Scenario: Missing URL at upload time
- **WHEN** `uploadDataToUrl` is invoked with a null or empty URL
- **THEN** it returns failure without issuing a request

### Requirement: uploadComplete event

The plugin SHALL raise the `uploadComplete` event with parameters `status` (bool), `message` (string) and `call_guid` (string) once per completed capture job, whether it succeeded or failed. The implementation SHALL dispatch it on the Thunder worker pool to every registered `IScreenCapture::INotification`, and the plugin shell SHALL forward it to JSON-RPC subscribers via `JScreenCapture::Event::UploadComplete`.

| Outcome | `status` | `message` |
|---|---|---|
| Uploaded | `true` | `Success` |
| Upload failed | `false` | `Upload Failed: <details>` |
| No screenshot | `false` | `Failed to get screen data` |

#### Scenario: Event correlation
- **WHEN** a request is made with `callGUID = X` and completes
- **THEN** the event carries `call_guid == X`

#### Scenario: Notification registration
- **WHEN** the same notification pointer is registered twice
- **THEN** it is stored once and the duplicate is logged as an error
- **AND** `Unregister` of an unknown notification returns `Core::ERROR_GENERAL`

### Requirement: Plugin lifecycle

`ScreenCapture::Initialize` SHALL acquire the implementation, in-process or out-of-process according to the configured root `mode`, via `_service->Root<Exchange::IScreenCapture>(connectionId, 5000, "ScreenCaptureImplementation")`. It SHALL call `IConfiguration::Configure(service)` if available, register for notifications, and register the JSON-RPC methods. If the implementation cannot be created it SHALL return the message `ScreenCapture plugin could not be initialised` and run `Deinitialize`.

`Deinitialize` SHALL unregister notifications and JSON-RPC methods, release the implementation, terminate the remote connection if one exists, and release the shell.

The plugin SHALL observe `RPC::IRemoteConnection` deactivation; if the deactivated connection is its own, it SHALL submit a `DEACTIVATED`/`FAILURE` job for the plugin.

#### Scenario: Implementation fails to load
- **WHEN** `Root<IScreenCapture>` returns null
- **THEN** `Initialize` returns a non-empty error message

#### Scenario: Remote process crash
- **WHEN** the out-of-process implementation connection is deactivated
- **THEN** the plugin is deactivated with reason `FAILURE`

### Requirement: Plugin configuration

The plugin SHALL be configured with callsign `org.rdk.ScreenCapture`, `autostart = false`, precondition `Platform`, and a `root` object whose `mode` is `@PLUGIN_SCREENCAPTURE_MODE@` and whose `locator` is `lib${PLUGIN_IMPLEMENTATION}.so` (the `ScreenCaptureImplementation` library). If `PLUGIN_SCREENCAPTURE_STARTUPORDER` is set, it SHALL be applied as `startuporder`.

#### Scenario: Not started automatically
- **WHEN** Thunder starts
- **THEN** the plugin is not activated until requested (and the `Platform` precondition is met)

### Requirement: Build configuration

The build SHALL produce two shared libraries, `${NAMESPACE}ScreenCapture` (plugin) and `${NAMESPACE}ScreenCaptureImplementation`, using C++11, linking `-lpng` and `-lcurl` into the implementation. DRM capture SHALL be compiled in only when `find_package(LibDRM)` succeeds, which defines `USE_DRM_SCREENCAPTURE`, adds `Implementation/drm/{kms,drmsc}.cpp`, and links `drm`. With `RDK_SERVICE_L2_TEST` set, DRM sources are not compiled and `TestMocklib` is linked when found. `USE_THUNDER_R4` selects the proxy construction used for event jobs.

#### Scenario: libdrm absent
- **WHEN** LibDRM is not found at configure time
- **THEN** the plugin builds without DRM fallback and relies on VNC only

### Requirement: Test coverage

The behavior above SHALL be exercised by the existing L1 and L2 suites, as mapped below.

#### Scenario: Suites run
- **WHEN** the L1 (`Tests/L1Tests`) and L2 (`Tests/L2Tests`) suites are built and run
- **THEN** the covered areas below pass, and the rows marked *none* are known gaps

| Area | L1 (`Tests/L1Tests/tests/test_ScreenCapture.cpp`) | L2 (`Tests/L2Tests/tests/ScreenCapture_L2Test.cpp`) |
|---|---|---|
| Method registration | `RegisteredMethods` (upload, send) | – |
| uploadScreenCapture success / failure / no URL | `Upload` | `Upload_Success`, `Upload_Failed`, `No_URL` |
| sendScreenshot happy path | `SendScreenshot` | `SendScreenshot_Success` |
| RFC gating (empty GUID, Enable key failure, disabled, case-insensitive, URL key failure, empty URL) | `SendScreenshot_EmptyCallGUID`, `_RFCEnableKeyFailure`, `_RFCDisabled`, `_RFCDisabledCaseInsensitive`, `_RFCURLKeyFailure`, `_EmptyURL` | `SendScreenshot_RFCDisabled`, `_RFCEnableKeyFailure`, `_RFCURLKeyFailure`, `_EmptyCallGUID`, `_EmptyURL` |
| Upload failure event | – | `SendScreenshot_UploadFailure` |
| putScreenshot | *none* | *none* |
| Concurrency, VNC path, PNG encoding, HTTP-status mapping | *none* | *none* |

## Architecture / Design

```
 JSON-RPC client
       │  org.rdk.ScreenCapture.1.<method>
       ▼
┌──────────────────────┐  Root<IScreenCapture>   ┌──────────────────────────────┐
│ ScreenCapture        │ ──────────────────────► │ ScreenCaptureImplementation  │
│ (IPlugin, JSONRPC)   │  Configure / Register   │ (IScreenCapture,             │
│                      │ ◄───── UploadComplete ─ │  IConfiguration)             │
└──────────────────────┘                         └───────┬──────────────────────┘
                                   timer job (ScreenShotJob)
                                                         ▼
                              VNC GET ──fail──► DRM/KMS (if built) ──► PNG ──► libcurl POST/PUT
```

| Source | Role |
|---|---|
| `plugin/ScreenCapture.h`, `plugin/ScreenCapture.cpp` | Thunder plugin shell: lifecycle, JSON-RPC registration, event forwarding |
| `plugin/ScreenCaptureImplementation.h`, `plugin/ScreenCaptureImplementation.cpp` | Business logic: RFC checks, scheduling, capture, PNG encoding, upload, event dispatch |
| `plugin/Implementation/drm/drmsc.h`, `plugin/Implementation/drm/drmsc.cpp` | DRM screen-capture API (`DRMScreenCapture_*`), compiled only when libdrm is found |
| `plugin/Implementation/drm/kms.h`, `plugin/Implementation/drm/kms.cpp` | KMS helpers (`kms_*`) used by `drmsc.cpp` to find the encoder, connector, CRTC and plane |
| `plugin/Module.h`, `plugin/Module.cpp` | Thunder module name (`Plugin_ScreenCapture`) |
| `plugin/ScreenCapture.config`, `plugin/ScreenCapture.conf.in` | Plugin configuration |

Component responsibilities:
- `ScreenCapture` is a `PluginHost::IPlugin` and `PluginHost::JSONRPC`. It owns a `Core::Sink<Notification>`, where `Notification` implements `IScreenCapture::INotification` and `RPC::IRemoteConnection::INotification`.
- `ScreenCaptureImplementation` implements `Exchange::IScreenCapture` and `Exchange::IConfiguration`. It runs in the Thunder root process (in-process or out-of-process per `mode`) and keeps the registered notification list under `_adminLock`.
- `ScreenShotJob` is the timer job. Its `Timed` method runs the capture and then calls `doUploadScreenCapture`.
- `ScreenCaptureImplementation::Job` carries `uploadComplete` events onto the Thunder worker pool through `dispatchEvent` and `Dispatch`.
- Shared Thunder helper utilities (`UtilsLogging.h`, `UtilsJsonRpc.h`, `UtilsgetRFCConfig.h`) provide logging, JSON-RPC helpers and RFC reads.

## External Interfaces

| Interface | Details |
|---|---|
| JSON-RPC | `org.rdk.ScreenCapture.1.uploadScreenCapture(url, callGUID)`, `.sendScreenshot(callGUID)`, `.putScreenshot(callGUID)`; each returns `{ "success": <bool> }` |
| Event | `uploadComplete { status, message, call_guid }` |
| COM-RPC | `Exchange::IScreenCapture`, `Exchange::IScreenCapture::INotification`, `Exchange::IConfiguration` |
| RFC | `Device.DeviceInfo.X_RDKCENTRAL-COM_RFC.Feature.ScreenCapture.Enable` and `.URL` |
| VNC source | HTTP GET `http://127.0.0.1:5800/screenshot.png` |
| Upload | HTTP(S) POST or PUT, `Content-Type: image/png`, via libcurl |
| Libraries | libpng, libcurl, libdrm (optional) |

### Method parameters and results

Derived from `IScreenCapture.h` and the published API doc (`entservices-apis/docs/apis/ScreenCapture.md`).

| Method | Parameters | Result |
|---|---|---|
| `uploadScreenCapture` | `url` (string): destination URL; `callGUID` (string): identifier echoed in `uploadComplete` | `result.success` (bool): immediate status of the upload request |
| `sendScreenshot` | `callGUID` (string): identifier used to find the matching `uploadComplete` event | `result.success` (bool): immediate status of the capture request |
| `putScreenshot` | `callGUID` (string): same as `sendScreenshot` | `result.success` (bool): immediate status of the capture request |

`uploadComplete` parameters: `status` (bool, success of the upload), `message` (string, additional status information), `call_guid` (string, identifier of the originating call).

### Examples

Request:

```json
{
    "jsonrpc": "2.0",
    "id": 1,
    "method": "org.rdk.ScreenCapture.uploadScreenCapture",
    "params": {
        "url": "https://example.com/upload",
        "callGUID": "123e4567-e89b-12d3-a456-426614174000"
    }
}
```

Response (the call returns immediately; the upload happens afterwards):

```json
{
    "jsonrpc": "2.0",
    "id": 1,
    "result": {
        "success": true
    }
}
```

`sendScreenshot` request:

```json
{
    "jsonrpc": "2.0",
    "id": 0,
    "method": "org.rdk.ScreenCapture.sendScreenshot",
    "params": {
        "callGUID": "123e4567-e89b-12d3-a456-426614174000"
    }
}
```

`uploadComplete` event for a successful upload as the implementation emits it (the published API doc shows `"Upload completed successfully"` as the example message; the implementation sends `"Success"`):

```json
{
    "jsonrpc": "2.0",
    "method": "org.rdk.ScreenCapture.uploadComplete",
    "params": {
        "status": true,
        "message": "Success",
        "call_guid": "123e4567-e89b-12d3-a456-426614174000"
    }
}
```

curl usage (from `plugin/README.md`):

```
curl -d '{"jsonrpc":"2.0","id":"3","params": {"url":"http://10.0.0.233/cgi-bin/upload.cgi", "callGUID": "test_guid"},"method": "org.rdk.ScreenCapture.1.uploadScreenCapture"}' http://127.0.0.1:9998/jsonrpc
```

## Performance

- Capture and upload run asynchronously on a timer thread; JSON-RPC calls return immediately.
- The VNC fetch has a 5 second timeout (the only measurable latency bound); the upload has no timeout (see Known Limitations).
- Frame data is held fully in memory (`pitch × height` bytes for DRM, plus the encoded PNG).
- No performance targets or goals are defined for capture latency, upload throughput or memory use.
- No benchmark or performance test exists in the L1 or L2 suites, so no performance results are tracked; whether a latency target is needed is an Open Query.

## Security

- The plugin defines no access control of its own (see Out of Scope); callers are authorized only by Thunder's security layer.
- `sendScreenshot` and `putScreenshot` take their destination from RFC and are gated by the `Enable` flag; `uploadScreenCapture` takes an arbitrary caller URL and is not gated (see Known Limitations). This is the main risk: an authorized caller can send a screenshot of the device to any URL.
- HTTPS uploads use libcurl default TLS settings (certificate verification on, no explicit options set). Redirects are not followed.
- Captured images are held only in memory and are never written to disk.
- Validation: the RFC gating paths are covered by L1 and L2 tests (see Conformance Testing). There is no dedicated security test, audit or penetration test; the repository has a Coverity build script (`cov_build.sh`) for static analysis.

## Versioning & Compatibility

- Plugin API version 1.0.0 (`API_VERSION_NUMBER_MAJOR/MINOR/PATCH`), JSON-RPC version `1` (`org.rdk.ScreenCapture.1.<method>`); the published API doc lists the module as version 1.0.0 of `IScreenCapture.h`.
- `USE_THUNDER_R4` selects the proxy construction used for event jobs.
- A build requires an `entservices-apis` revision whose `IScreenCapture.h` declares `PutScreenshot` (see Known Limitations).
- Compatibility: `putScreenshot` is an additive method and is not in the published API doc, so clients written against the documented API (`sendScreenshot`, `uploadScreenCapture`, `uploadComplete`) are not affected. No other backward or forward compatibility guarantee is documented.
- Legacy and migration: the legacy API doc (`entservices-apis/docs/apis_legacy/ScreenCapturePlugin.md`) describes the earlier plugin. No migration path or deprecation plan is defined in this repository.

## Conformance Testing & Validation

Test coverage is defined by the [Test coverage](#requirement-test-coverage) requirement above: L1 tests in `Tests/L1Tests/tests/test_ScreenCapture.cpp` and L2 tests in `Tests/L2Tests/tests/ScreenCapture_L2Test.cpp`. Gaps are `putScreenshot`, the VNC path, PNG encoding, HTTP-status mapping and concurrency.

How to run: the L1, L2 and L2-OOP suites are built and run by the GitHub workflow (`.github/workflows/tests-trigger.yml`) using mocks from `entservices-testframework`. They can be run locally with `act`, as documented in `Tests/README.md`.

Results are tracked by the CI workflow runs. Pass/fail of each test is reported there, and L1 line coverage is configured through `Tests/L1Tests/.lcovrc_l1`.

Test helpers used by the suites (not behavior under test): `ScreenCaptureTest`/`ScreenCaptureDRMTest` fixtures, `CreateScreenCaptureInterfaceObject`, `WaitForRequestStatus`, and the `UploadComplete` notification hook that signals the waiting test.

## Covered Code

- plugin/ScreenCapture.h:
    - ScreenCapture
    - ~ScreenCapture
    - ScreenCapture::Deactivated
    - ScreenCapture::Notification::Activated
    - ScreenCapture::Notification::Deactivated
    - ScreenCapture::Notification::UploadComplete
- plugin/ScreenCapture.cpp:
    - ScreenCapture::ScreenCapture
    - ScreenCapture::~ScreenCapture
    - ScreenCapture::Initialize
    - ScreenCapture::Deinitialize
    - ScreenCapture::Information
    - ScreenCapture::Deactivated
- plugin/ScreenCaptureImplementation.h:
    - ScreenCaptureImplementation
    - ScreenCaptureImplementation::Register
    - ScreenCaptureImplementation::Unregister
    - ScreenCaptureImplementation::Configure
    - dispatchEvent
    - Dispatch
    - StartScreenCapture
    - SendScreenshot
    - PutScreenshot
    - UploadScreenCapture
    - doUploadScreenCapture
    - uploadDataToUrl
    - Timed
    - ScreenShotJob
    - ScreenCaptureImplementation::Job
- plugin/ScreenCaptureImplementation.cpp:
    - ScreenCaptureImplementation::ScreenCaptureImplementation
    - ScreenCaptureImplementation::~ScreenCaptureImplementation
    - ScreenCaptureImplementation::Register
    - ScreenCaptureImplementation::Unregister
    - ScreenCaptureImplementation::Configure
    - ScreenCaptureImplementation::dispatchEvent
    - ScreenCaptureImplementation::Dispatch
    - ScreenCaptureImplementation::SendScreenshot
    - ScreenCaptureImplementation::PutScreenshot
    - ScreenCaptureImplementation::StartScreenCapture
    - ScreenCaptureImplementation::UploadScreenCapture
    - ScreenCaptureImplementation::doUploadScreenCapture
    - ScreenCaptureImplementation::uploadDataToUrl
    - ScreenShotJob::Timed
    - guard (the `std::lock_guard` on `m_callMutex` that serializes StartScreenCapture and UploadScreenCapture)
    - getScreenContentVNC
    - getScreenContent
    - saveToPng
    - PngWriteCallback
    - curlWriteCallback
- plugin/Implementation/drm/drmsc.h:
    - DRMScreenCapture_Init
    - DRMScreenCapture_GetScreenInfo
    - DRMScreenCapture_ScreenCapture
    - DRMScreenCapture_Destroy
- plugin/Implementation/drm/drmsc.cpp:
    - DRMScreenCapture_Init
    - DRMScreenCapture_GetScreenInfo
    - DRMScreenCapture_ScreenCapture
    - DRMScreenCapture_Destroy
- plugin/Implementation/drm/kms.h:
    - kms_setup
    - kms_setup_encoder
    - kms_setup_connector
    - kms_setup_crtc
    - kms_get_properties
    - kms_get_plane
    - kms_cleanup_context
- plugin/Implementation/drm/kms.cpp:
    - kms_setup
    - kms_setup_encoder
    - kms_setup_connector
    - kms_setup_crtc
    - kms_get_properties
    - kms_get_plane
    - kms_cleanup_context
- plugin/Module.h:
    - MODULE_NAME
- plugin/Module.cpp:
    - MODULE_NAME
- plugin/ScreenCapture.config:
    - plugin configuration (callsign, autostart, preconditions, root)
- plugin/ScreenCapture.conf.in:
    - plugin configuration (callsign, autostart, preconditions, root)
- plugin/CMakeLists.txt:
    - build options (USE_DRM_SCREENCAPTURE, RDK_SERVICE_L2_TEST)
- Tests/L1Tests/tests/test_ScreenCapture.cpp:
    - ScreenCaptureTest::RegisteredMethods
    - ScreenCaptureDRMTest::Upload
    - ScreenCaptureDRMTest::SendScreenshot (and the SendScreenshot_* RFC and validation variants)
    - uploadComplete (test-local `Core::Event` signalled when the uploadComplete JSON-RPC event arrives)
    - reqHeader (test-local string holding the request header the mock HTTP server received, used to assert `Content-Type: image/png`)
- Tests/L2Tests/tests/ScreenCapture_L2Test.cpp:
    - ScreenCaptureTest::No_URL
    - ScreenCaptureTest::Upload_Success
    - ScreenCaptureTest::Upload_Failed
    - ScreenCaptureTest::SendScreenshot_Success (and the SendScreenshot_* RFC, EmptyCallGUID, EmptyURL and UploadFailure variants)
    - CreateScreenCaptureInterfaceObject
    - UploadComplete (notification hook recording the event)
    - WaitForRequestStatus
    - timeout (local `std::chrono::milliseconds` built from the `timeout_ms` argument of WaitForRequestStatus)
    - lock (`std::unique_lock` guarding the recorded event state)
    - reqHeader (test-local string holding the request header the mock HTTP server received)

---

## Open Queries

- Should `uploadScreenCapture` be subject to the RFC `Enable` flag (Known Limitation 4), or is bypassing it intentional?
- Should concurrent requests be supported? If so, request state must move out of the shared slot (Known Limitation 1).
- Which `entservices-apis` revision declares `PutScreenshot`? `IScreenCapture.h` in the clones inspected does not.
- Should the 5 second VNC timeout be mirrored by an upload timeout?
- `ScreenCapture.conf.in` and `ScreenCapture.config` use `PLUGIN_SCREENCAPTURE_MODE`, but its default is not defined in this repo. Where does it come from?
- Should `Information()` text be corrected to describe screen capture?
- The published API doc (`entservices-apis/docs/apis/ScreenCapture.md`) omits `putScreenshot`. Should it be added?
- The published API doc shows the `uploadComplete` example message `"Upload completed successfully"`, but the implementation sends `"Success"`. Which one is authoritative?
- The published API doc lists the plugin `locator` as `libWPEFrameworkScreenCapture.so`, while `ScreenCapture.config` sets the root `locator` to the Implementation library. Confirm both are intended (plugin library vs. root implementation library).
- Should a latency or memory target be defined for capture and upload (see Performance)?

### Known Limitations

Observed behaviors that deviate from what callers might reasonably expect. They are documented as-is and are candidates for future changes.

1. **Single shared request slot**: `url`, `callGUID` and `httpRequestType` are single member fields. A second request arriving before the first job reads them overwrites them, so events may carry the wrong `call_guid` or the upload may use the wrong URL or method. PRODUCT.md's "multiple simultaneous capture requests" is therefore not safe.
2. **Stale callGUID**: `uploadScreenCapture` with an empty `callGUID` reuses the previous request's GUID.
3. **Inconsistent failure result**: `uploadScreenCapture` with an empty URL returns `ERROR_GENERAL` without explicitly setting `result.success`.
4. **uploadScreenCapture bypasses RFC**: any caller can pick an arbitrary destination URL regardless of the `ScreenCapture.Enable` feature flag.
5. **Redirects and non-2xx success**: HTTP 1xx/3xx responses count as success; only 400–599 are failures. Redirects are not followed (default libcurl).
6. **PNG signature only**: the VNC response is checked only for the 8-byte PNG signature, not full validity.
7. **No upload timeout**: only the VNC fetch has a timeout (5 s); the upload can block the timer thread indefinitely.
8. **PNG encoder error handling**: `saveToPng` does not validate `width`/`height`, does not check the `malloc` of row pointers, and has no `setjmp` handler for libpng errors.
9. **Shell reference leak**: `Configure()` calls `mShell->AddRef()` and the implementation never releases it.
10. **Mixed log levels**: successful uploads are logged at warning level (`LOGWARN`).
11. **Event dispatch under lock**: `Dispatch` calls notification callbacks while holding `_adminLock`.
12. **Interface drift**: the `IScreenCapture.h` in the sibling `entservices-apis` clone inspected does not declare `PutScreenshot`; the plugin overrides it, so a build requires an `entservices-apis` revision that includes it.
13. **Test gaps**: `putScreenshot`, the VNC path, HTTP-status mapping and concurrent requests have no L1/L2 tests.

## References

- `entservices-apis/docs/apis/ScreenCapture.md` (published API doc, used as the reference for method parameters, results and examples)
- `entservices-apis/docs/apis_legacy/ScreenCapturePlugin.md` (legacy API doc)
- `Exchange::IScreenCapture` in `entservices-apis` (`apis/ScreenCapture/IScreenCapture.h`)
- `ARCHITECTURE.md`, `PRODUCT.md`, `plugin/README.md`, `plugin/CHANGELOG.md`
- `Tests/README.md`

## Change History

- [2026-12-22] - openspec-explore - Initial spec generated from the current plugin implementation.
- [2026-12-22] - openspec-templater - Restructured to match spec template.
- [2026-12-22] - openspec-coverage - Covered Code now lists every method found in plugin/ and Tests/ (including header declarations); added interface parameters and examples from the published API doc, and filled Performance, Security, Versioning and Conformance details.
