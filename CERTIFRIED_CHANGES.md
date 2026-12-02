# CertiFried build of Veyra

This is a **modified version** of [Veyra](https://github.com/Likely7/Veyra-NRVideo) (GPL-3.0), built for CertiFried
Studio. It is not an official Veyra release. All of Veyra's licence terms and notices apply unchanged (see LICENSE and
THIRD_PARTY_NOTICES.md).

## Changes

- 2026-12-02: the virtual camera is remembered. Turning it on or off saves the choice (preference
  `virtualCameraRemember`), and when a session starts running with it remembered on (for example after
  "Automatically resume on startup"), it is switched back on once for that session. Files: `src/ui/bridge/Preferences.cpp`,
  `src/ui/bridge/VirtualCamera.cpp`, `src/ui/QmlPlayerBridge.cpp`, `src/ui/QmlPlayerBridge_p.h`.
