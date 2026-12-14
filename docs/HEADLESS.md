# veyra-headless.exe: control contract (CertiFried build)

`veyra-headless.exe` runs Veyra's engine with no window and no Qt, for the CertiFried Studio app. The app starts it,
controls it over a local HTTP API, and reads its frames from shared GPU textures.

Source: `apps/veyra-headless/main.cpp`, `apps/veyra-headless/HeadlessControl.h/.cpp`.
Tests: `tests/unit/HeadlessControlTests.cpp`, `tests/integration/HeadlessTests.cpp`.

## Launch

```
veyra-headless.exe --session <16 hex> --control-port <0..65535> [--data-dir <folder>] [--parent-pid <pid>]
                   [--runtime-root <Veyra version folder>]
```

- **`--session`:** names the shared-output objects (see "Frames").
- **`--control-port 0`:** picks a free port.
- **`--data-dir`:** defaults to the Veyra profile next to the executable (`runtime_local\user-data-2.0.0`). **Required
  with `--runtime-root`, and it must not be inside the runtime root** (else the ready line reports an error and the
  exit code is 2), so nothing is ever written into the install's version folder. The app always passes it (the
  install's profile, `<install>\runtime_local\user-data-2.0.0`, is beside the version folder and allowed).
- **`--runtime-root`:** the user's installed Veyra version folder (for a managed install
  `<install>\versions\<version>`, the folder `current-version.txt` names). The vendor runtimes are loaded from it,
  laid out as that folder lays them out; none ships with `veyra-headless.exe`:
  - NVIDIA NGX (DLSS, RTX Video, DLSS-G, NR, TrueHDR): `runtime\experimental\` with `runtime\config\ngx-local.json`
    (or `runtime_local\nvidia\` when there is no `runtime\`), NVIDIA VFG in `runtime\nvidia-vfg\`;
  - AMD FidelityFX: `runtime_local\amd\fidelityfx\`; Intel XeSS: `runtime_local\intel\experimental\`;
  - Magewell `runtime\magewell\`, RIFE `runtime\rife\`, face models `runtime\models\`.

  It must be a local absolute folder (`X:\...`, not a drive root; no UNC, `\\?\`, `.`/`..` parts, `:` streams or
  device names), else the ready line reports an error and the exit code is 2. A trailing separator is dropped. Shaders still come from `shaders\` next to the executable.
  Nothing is written into the runtime root (the install's version folder). Since v2.2.5 one place inside the install,
  beside the data folder, is written: NVIDIA NGX's cache, `<install>\runtime_local\cache\ngx` (the data folder's parent
  `cache\ngx`, created at the first NGX start; upstream `NgxCoreHost` passes it to NGX as its application data path).
  A folder that does not exist is not used (and not created). **Without `--runtime-root`, or when the folder has none of the NVIDIA, AMD and Intel runtimes, the
  state is `error` with `errorCode` `runtime_missing` and `statusText` "Install Veyra to use this."**; `/start` answers
  **409** `runtime_missing`, autoResume does not start, and nothing is downloaded. The runtimes are checked again at
  every start, so installing Veyra later is seen without a restart. When only some families are missing, starts run;
  if the engine then fails, `statusText` adds which families were not in the install.
- **`--parent-pid`:** when that process ends, Veyra stops and the process ends within 2 s. Its handle is opened
  before anything else. If it cannot be opened, the ready line reports an error and the exit code is 2.
- **Token:** written by the app to **stdin as one line**, 16 to 256 characters of `[A-Za-z0-9-_.~+/=]`. It is never on
  the command line, never logged, and never echoed in a response. stdin is closed after it is read.
- **Ready line:** **stdout** carries one JSON line, then closes:
  - `{"ready":true,"port":<p>}`, or
  - `{"ready":false,"error":"..."}`, after which the process exits with code 2 (arguments, token or parent) or 3
    (shared output, window, server).
- **Log:** `<data-dir>\headless.log`.

## Requests

HTTP/1.1 on `127.0.0.1:<port>` only. Every request must carry:

- `Host: 127.0.0.1:<port>` exactly. Anything else gets **403**, checked before the token.
- `Authorization: Bearer <token>`, else **401**.
- No `Origin` or `Sec-Fetch-*` headers. Browsers get **403**.
- A JSON body (`Content-Type: application/json`) when there is a body, else **415**. At most 64 KiB (**413**).
  Headers at most 8 KiB, and the whole request within 5 s (**408**).

Each connection answers one request and closes. Up to 8 connections are served at once; more get **503**. No
request waits on a capture driver: start preparation and the device list run on background threads, one of each at
a time.

Error bodies look like `{"ok":false,"error":"<code>","message":"<plain English>"}`.

| Route | Answer |
|---|---|
| `GET /status` | **200** `{"state","device","preset","fps","width","height","statusText","errorCode"}` (see "Status") |
| `GET /devices` | **200** `{"devices":[{"id","name","selected"}],"stale":bool,"refreshing":bool}` |
| `GET /presets` | **200** `{"presets":["name", ...]}`, read only from the window's `presets.v1` |
| `POST /start` `{"device"?: id or name, "preset"?: name}` | **202** with the status body, state `starting`. **200** with state `device_busy` while the Veyra window is open. **404** `preset_not_found`, **409** `runtime_missing` (no Veyra install; see `--runtime-root`), `node_preset` / `preset_rejected` / `preset_invalid` / `preset_refused` (the named preset could not be applied; nothing is started) |
| `POST /stop` | **200** with the status body. Stops the engine whatever it is doing, and cancels any start being prepared or queued |
| `POST /preset` `{"name"}` | **200** `{"ok":true,"preset","saved"}`. **400** `name_required`. **404** `preset_not_found`. **409** `device_busy` (window open; nothing is written), `node_preset`, `preset_rejected`, `preset_invalid`, `preset_refused`, `session_invalid` |
| `POST /quit` | **200** `{"ok":true}`; the process ends within 2 s |

Other paths get **404** `not_found`, and other methods **405**. A main-thread command that cannot be answered within
10 s, or while Veyra is closing, gets **503** `busy` / `quitting`.

### `/start` is asynchronous

`/start` only admits the request. The device is checked and opened in the background, so the app polls `/status`.
The states follow `starting` → `running` (frames flow) or `starting` → `error`.

- **One preparation at a time.** A `/start` that arrives while one is being prepared also answers 202. It is
  **queued**: it replaces the earlier start, which is dropped when it finishes (internally "superseded"; never sent
  to the app). No second preparation runs in parallel.
- **No 409 `starting`.** `/start` never answers 409 `starting`; it queues instead.
- **`/stop`** cancels both the preparation and the queued start. A cancelled preparation never opens the device.
- **Restart.** A restart while running keeps the old session rendering until the new one opens. A `/stop` in that
  window stops the old session as well.

### Status

| `state` | Meaning |
|---|---|
| `idle` | Nothing is open. Header status `no_signal`. |
| `starting` | A start is being prepared or opening. Header status `no_signal`. |
| `running` | Frames are published. Header status `ok`. |
| `stopping` | The engine is closing. Header status `no_signal`. |
| `device_busy` | The Veyra window holds this profile. The device is not opened, and the start runs on its own once the window closes. Header status `device_busy`. |
| `error` | The last start failed, or there is no Veyra install (`runtime_missing`). Header status `error`. |

`statusText` is plain English for the user. The header's `statusText` carries the same text, except while running.

`errorCode` is machine-readable and empty when nothing is wrong:

| `errorCode` | Cause |
|---|---|
| `runtime_missing` | No Veyra install: no `--runtime-root`, or none of the NVIDIA, AMD and Intel runtimes in it (state `error`, starts refused). |
| `device_busy` | The Veyra window is open with this profile. |
| `no_device` | No device was given and none is remembered. |
| `device_not_found` | The device is not connected. |
| `format_needed` | The device has no remembered capture format. Choose one once in Veyra. |
| `format_unavailable`, `format_unsupported` | The remembered format is not offered by the device now, or cannot be used. |
| `audio_missing` | The remembered audio input is not connected. |
| `com_failed`, `capture_path` | Windows or Veyra could not set up the capture. |
| `source_failed` | The source opened but produced no frames before it ended. |
| `engine_failed` | The engine reported a failure; its own message is in `statusText`. |
| `capture_ended` | A running capture ended by itself (state `idle`). |

`fps` is presented frames per second, generated frames included. `width` and `height` are the published frame size,
0 until frames publish.

### `/devices` is a cache; the app must poll

`/devices` answers at once from a cached list.

- **`stale: true`:** the list is older than 5 s, or was never filled.
- **`refreshing: true`:** a background refresh is running (at most one at a time); it starts automatically when the
  list is stale.

The first answer after launch can be `{"devices":[],"stale":true,"refreshing":true}`. Poll until `refreshing` is
false. `selected` marks the device of the last start.

## Settings

Veyra's own files in the data folder, so the Veyra window and the headless mode see the same settings:

- **Reads:** `presets.v1` (read only), `chain-session.v1`, `capture-preferences.v1`, `ui-session.v1`, and only
  `lastSource` / `autoResume` from `qml-preferences.v1.json` (read only).
- **Writes:** a successful start updates `capture-preferences.v1` and `ui-session.v1`. A preset updates
  `chain-session.v1`. A file that cannot be read or parsed is never overwritten. The log is `headless.log` in the data
  folder. Outside the data folder, only NVIDIA NGX's cache is written, in `<data folder>\..\cache\ngx` (v2.2.5's
  `NgxCoreHost`; for the app, `<install>\runtime_local\cache\ngx`).
- **While the Veyra window holds the profile:** nothing is written, and the older preset stores are not migrated.
- **autoResume:** with `autoResume` true and a capture `lastSource`, the remembered capture starts at launch.
- **Display:** the preview is forced to SDR (display only; the saved effects keep their HDR choices).
- **Presets:** list-mode presets only. Node-editor presets answer `node_preset`.

## Exit

- **Deadline:** `/quit`, the parent's exit, or the end of the message loop arms one deadline of 1.8 s. Shutdown runs
  against it:
  1. stop the engine;
  2. close the shared output (`producerAlive` = 0, names released);
  3. stop the server, shutting down every open connection.
- **Forced end:** whatever is still running at the deadline (a stuck driver call, a request thread) is ended with
  `TerminateProcess`.
- **Exit code:** 0 after `/quit` or the parent's exit.

## Frames

Every presented frame, generated frames included, is copied to shared GPU objects named after the session:

- the header: shared memory `Local\CertiFriedVeyra-<session>`;
- the textures: `Local\CertiFriedVeyraTex<0..2>-<session>`;
- the fence: `Local\CertiFriedVeyraFence-<session>`.

The header layout, the status values and the consumer protocol are in
[`include/veyra/engine/SharedFrameHeader.h`](../include/veyra/engine/SharedFrameHeader.h).

## Test build

`veyra-headless-test.exe` is built only with the CMake option `VEYRA_ENABLE_TEST_SWITCHES` and is never shipped. It
alone honours:

- `VEYRA_TEST_ALLOW_WARP=1`: the engine may use the software adapter;
- `VEYRA_TEST_HEADLESS_REPLAY=<file>`: starts replay that file instead of opening a capture card;
- `VEYRA_TEST_HEADLESS_STALL_MS=<ms>`: start preparation and device listing first wait that long.

The CI checks that the shipped `veyra-headless.exe` contains none of these names.
