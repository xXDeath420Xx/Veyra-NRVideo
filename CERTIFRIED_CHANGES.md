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
