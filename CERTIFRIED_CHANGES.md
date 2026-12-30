# CertiFried build of Veyra

This is a **modified version** of [Veyra](https://github.com/Likely7/Veyra-NRVideo) (GPL-3.0), built for CertiFried
Studio. It is not an official Veyra release. All of Veyra's licence terms and notices apply unchanged (see LICENSE and
THIRD_PARTY_NOTICES.md).

## Changes

- 2026-12-02: the virtual camera is remembered. Turning it on or off saves the choice (preference
  `virtualCameraRemember`), and when a session starts running with it remembered on (for example after
  "Automatically resume on startup"), it is switched back on once for that session. Files: `src/ui/bridge/Preferences.cpp`,
  `src/ui/bridge/VirtualCamera.cpp`, `src/ui/QmlPlayerBridge.cpp`, `src/ui/QmlPlayerBridge_p.h`.
- 2026-12-11: shared-texture output for the CertiFried Studio source. Every presented frame (generated frames too)
  is copied into three named shared D3D12 textures with a named shared fence and a named shared-memory header
  (`Local\CertiFriedVeyra*-<session>`), which a D3D11 OBS source in another process reads. Published pictures are
  opaque (alpha 1); frames that are not R8G8B8A8 are converted to SDR R8G8B8A8 (HDR scaled to 203-nit white and
  clamped, no tone-mapping curve). Off
  unless `EngineController::setSharedOutput` turns it on. Files: `include/veyra/engine/SharedFrameHeader.h`,
  `include/veyra/engine/SharedTextureOutput.h`, `src/engine/SharedTextureOutput.cpp`, `shaders/SharedOutputRgba8.hlsl`,
  `tests/unit/SharedTextureOutputTests.cpp`, `include/veyra/engine/EngineController.h`, `src/engine/EngineController.cpp`,
  `CMakeLists.txt`, `.github/workflows/windows-build.yml`.
- 2026-12-11: `veyra-headless.exe`, Veyra's engine with no window and no Qt, for CertiFried Studio. It takes a session id
  and a control port on the command line and a token as one stdin line, prints one ready line on stdout, and is
  controlled over HTTP on 127.0.0.1 only (bearer token, exact Host check, browser requests refused): status, capture
  devices, presets, start, stop, apply a preset, quit. Frames go out through the shared-texture output, preview forced
  to SDR. It reads Veyra's own settings (presets, chain session, capture preferences, last capture session; only
  `lastSource` and `autoResume` from the window's QML preferences, read-only) and saves changes to the same files, so
  the Veyra window sees them. While the Veyra window holds the profile it does not open the capture device and reports
  "device busy", starting once the window closes. It ends within 2 s of `/quit` or of its parent process ending,
  even with a driver call or a request still running. No request waits on a capture driver (starts are prepared and
  devices listed in the background). A separate test build, `veyra-headless-test.exe` (CMake option
  `VEYRA_ENABLE_TEST_SWITCHES`, never shipped), alone honours three test switches: `VEYRA_TEST_ALLOW_WARP` (the
  engine may use the software adapter through `gfx::setSoftwareAdapterAllowedForTests`; CI has no GPU),
  `VEYRA_TEST_HEADLESS_REPLAY` (a file replayed through the live capture scheduler instead of a capture card) and
  `VEYRA_TEST_HEADLESS_STALL_MS` (a stuck driver). The Windows CI builds both, runs the tests on WARP against the
  test build, checks that the shipped exe contains none of the switches, and adds `veyra-headless.exe` to the
  portable package. The control contract (routes, status and error codes, the exit deadline, the shared-output
  names) is in [docs/HEADLESS.md](docs/HEADLESS.md). `CapturePreferenceStore` gains `tryLoad()`, which tells a file
  that cannot be read or parsed apart from a valid one (`load()` is unchanged). Files: `docs/HEADLESS.md`,
  `apps/veyra/ui/CapturePreferenceStore.h`, `apps/veyra-headless/main.cpp`, `apps/veyra-headless/HeadlessControl.h`,
  `apps/veyra-headless/HeadlessControl.cpp`, `tests/unit/HeadlessControlTests.cpp`,
  `tests/integration/HeadlessTests.cpp`, `include/veyra/gfx/D3D12DeviceContext.h`, `src/gfx/D3D12DeviceContext.cpp`,
  `CMakeLists.txt`, `.github/workflows/windows-build.yml`.
- 2026-12-11: upstream watcher, `.github/workflows/certifried-veyra-watch.yaml` (daily and on demand). `CERTIFRIED_BASE`
  holds the upstream release tag this branch is based on (first `v2.2.2`, the newest release published before the fork
  point, which was not on a release tag; since 2026-12-14 the branch is rebased onto the tag itself, see below).
  The workflow compares it with upstream's latest release (read only); when upstream is newer it rebases
  `certifried` onto that tag in `sync/<tag>` (setting `CERTIFRIED_BASE`), opens an issue and stops on a
  conflict, otherwise runs `windows-build.yml` on the branch (build, headless and shared-output tests) and on green
  publishes the prerelease `certifried-<tag>-<n>` (portable zip and `SHA256SUMS`). Merging `sync/<tag>` into `certifried`
  stays manual. It never pushes to or opens anything on upstream. Pushing workflow files needs the repository secret
  `VEYRA_SYNC_TOKEN`; a manual run has a `dry_run` input that only reports.
- 2026-12-13: `veyra-headless.exe --runtime-root <Veyra version folder>`. The NVIDIA (NGX), AMD FidelityFX, Intel XeSS,
  Magewell and other vendor runtimes are loaded from the user's installed Veyra, laid out as its version folder lays
  them out (`runtime::setRuntimeRoot`: the runtime paths resolve as if the executable were in that folder; shaders
  still come from next to the executable and logs stay with it, so nothing is written into the install). Without it,
  or when the folder has none of the NVIDIA, AMD and Intel runtimes, the status is `error` / `runtime_missing`
  ("Install Veyra to use this."), starts and autoResume are refused, and nothing is downloaded; the check runs again
  at every start. The path must be a local absolute folder (no UNC, `\\?\`, `..`, streams or device names). The
  package also carries zlib's licence (`licenses/zlib/LICENSE.txt`; `z.dll` ships with FFmpeg). Files:
  `include/veyra/RuntimePaths.h`, `src/base/RuntimePaths.cpp`, `src/source/MagewellCapture.cpp`,
  `apps/veyra-headless/main.cpp`, `apps/veyra-headless/HeadlessControl.h`, `apps/veyra-headless/HeadlessControl.cpp`,
  `tests/unit/HeadlessControlTests.cpp`, `tests/integration/HeadlessTests.cpp`, `docs/HEADLESS.md`,
  `licenses/zlib/LICENSE.txt`.
- 2026-12-13 (review fixes): with `--runtime-root`, `--data-dir` is required and may not be inside the runtime root,
  and a trailing separator is dropped (the managed-install lookup needs the folder's own name), so nothing is ever
  written into the install's version folder; a drive root alone is refused. `scripts/ci/make-ffmpeg-source.py` writes
  `FFmpeg-<version>-source.tar.gz` (the upstream FFmpeg archive vcpkg downloads, SHA512-checked, and the exact vcpkg
  overlay port with every patch), and `certifried-veyra-watch.yaml` attaches it to every prerelease next to the zip
  (LGPL-2.1: source from the same place as the binaries). Files: `apps/veyra-headless/HeadlessControl.h`,
  `apps/veyra-headless/HeadlessControl.cpp`, `src/base/RuntimePaths.cpp`, `tests/unit/HeadlessControlTests.cpp`,
  `tests/integration/HeadlessTests.cpp`, `docs/HEADLESS.md`, `scripts/ci/make-ffmpeg-source.py`,
  `.github/workflows/certifried-veyra-watch.yaml`.
- 2026-12-14: rebased onto upstream release `v2.2.5` (`CERTIFRIED_BASE` = `v2.2.5`; before, upstream main `f8e88cd2`
  with base `v2.2.2`). Every change above was re-applied by hand on top of v2.2.5, keeping upstream's behaviour:
  the remembered virtual camera goes after v2.2.5's new preference flags and tick code; the shared-texture output sits
  beside v2.2.5's new capture overlays in `EngineController`; `CapturePreferenceStore::tryLoad()` reads v2.2.5's
  version-5 file (5.1/7.1 audio channels). Adapted to v2.2.5: `veyra-headless` restores the capture audio as the
  v2.2.5 window does (embedded audio includes the GC573 HDMI pin, the saved surround channel count is passed to the
  capture path and saved again, and a device used for the first time gets the window's general capture-audio
  matcher instead of the Elgato-only one); the shared-output test uses v2.2.5's `PresentCapture::Frame` field names;
  `veyra-headless.exe` (and its test build) reserve the same 8 MiB stack as `veyra_qml_ui` (v2.2.5's engine thread
  overflowed the 1 MiB default at the first session). Files: `CERTIFRIED_BASE`, `apps/veyra-headless/main.cpp`,
  `tests/unit/SharedTextureOutputTests.cpp`, `CMakeLists.txt`, `CERTIFRIED_CHANGES.md`.
- 2026-12-14 (documentation): upstream v2.2.5's `NgxCoreHost` keeps NVIDIA NGX's cache in the data folder's parent,
  `cache\ngx` (for the app, `<install>\runtime_local\cache\ngx`). `docs/HEADLESS.md` now says so: nothing is written
  under `--runtime-root`, and that cache is the one place in the install outside the data folder that headless writes.
  No code change. Files: `docs/HEADLESS.md`, `CERTIFRIED_CHANGES.md`.
- 2026-12-30: `GET /devices` of `veyra-headless` no longer opens the devices it lists. CertiFried Studio asks for the
  list about every ten seconds, and `deviceDetails()` bound every video device's DirectShow filter to learn whether it has
  sound, which the list does not use. NVIDIA Broadcast's virtual camera leaves a 97,200 KB mapping in the process each
  time it is opened: after seven days that was 5,983 GB of address space and 11 GB of page tables, and Windows needed
  many minutes to take the process down, with its files locked. The new `CaptureCardSource::videoDeviceNames()` reads name
  and path only. Files: `include/veyra/source/CaptureCardSource.h`, `src/source/CaptureCardSource.cpp`,
  `apps/veyra-headless/main.cpp`, `CERTIFRIED_CHANGES.md`.
