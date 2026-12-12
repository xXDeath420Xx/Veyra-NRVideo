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
  "device busy", starting once the window closes. It exits within 2 s when its parent process ends. Two test-only
  environment switches: `VEYRA_TEST_ALLOW_WARP` lets the engine use the software adapter (CI has no GPU) and
  `VEYRA_TEST_HEADLESS_REPLAY` replays a file through the live capture scheduler instead of a capture card. The
  Windows CI builds it, runs its tests on WARP and adds it to the portable package. Files:
  `apps/veyra-headless/main.cpp`, `apps/veyra-headless/HeadlessControl.h`, `apps/veyra-headless/HeadlessControl.cpp`,
  `tests/unit/HeadlessControlTests.cpp`, `tests/integration/HeadlessTests.cpp`, `src/gfx/D3D12DeviceContext.cpp`,
  `CMakeLists.txt`, `.github/workflows/windows-build.yml`.
