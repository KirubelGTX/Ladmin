# Ladmin

### PC/Linux Companion App for Admin — Remote Android Device Management from the Desktop

**Ladmin** is a Flutter desktop app (Linux target) with a native C++ backend that pairs with the [Admin](../Admin) Android app over the network, letting a PC mirror, control, and manage a rooted Android device from the desktop.

It shares its core networking conventions (raw Layer-2 framing, NetCon tunnel, CASHMEM shared memory, password derivation) directly with the Admin project, acting as the PC-side half of the same system.

---

## Architecture

| Layer | Technology | Responsibility |
|---|---|---|
| UI | Flutter (Dart) | Desktop windows, dashboard, file manager, notifications, settings |
| FFI bridge | Dart FFI (`dart_api_dl`) | Zero-polling event delivery from native callbacks into Dart streams |
| Native backend | C, C++17, GTK3 | Networking, file transfer, video/clipboard mirroring, security, daemons |
| Transport | libpcap (raw Ethernet), Tailscale (NetCon) | Talking to the phone over WiFi sniffer frames or a tunnel |

```text
Dart UI (lib/)
    ⇅  layer2_bridge.dart (FFI)
Native runner (linux/runner/)
    ⇅  unix sockets
LocalBlaster daemon  ──libpcap──▶  raw 0x9999 frames  ──▶  phone
NetCon daemon         ──tailscale TCP──▶  tunnel         ──▶  phone
```

---

## Features

### Remote Screen & Focus Mirroring
- Live mirror of the phone's current foreground app (package name + icon), driven by `cm:AC` packets (`ActiveWindow.cc`, `ActiveWindow.dart`).
- Full screen mirroring via a standalone GTK3 viewer (`phoneview.cc`) that mmaps a shared-memory video block and renders either raw RGBA or H.265/HEVC (decoded through ffmpeg in `H265Decoder.cc`).
- `VideoManager.cc` spawns/kills the `phoneview` process on demand (one video daemon at a time; snapshots spawn a lightweight image-only daemon).
- `CASHMEM.cc` is the shared-memory broker behind all of this — a small daemon that hands out named `memfd` blocks over a unix socket so video/clipboard/icon data never has to go through the main protocol socket.

### File Manager & Transfer
- Chrome-style tabbed file browser (`FileManagerPage.dart`) with per-tab path/history and a hidden-files toggle.
- `FileBrowser.cc` implements directory listing, symlink create/resolve, and plain DAC permission handling (no SELinux — that's Admin's job, not Ladmin's).
- `FileManager.cc` receives files pushed from the phone over the `fo:` protocol (currently an `adb pull`-based v1 implementation).
- `AvalancheEngine.cc` runs an XXH3 64-bit hash over reassembled transfer bytes to verify integrity.
- `TransferState.dart` is a global singleton that keeps one persistent transfer-progress card alive across the Flutter file manager page's open/close lifecycle, for both phone-started and PC-started transfers.

### Layer-2 Networking (shared with Admin)
- `layer2_engine.cc` writes outgoing packets to `LocalBlaster`'s inbox; the `LocalBlaster/` folder is the actual framer/blaster — a background daemon (shared design with the Android side) that fires raw `0x9999` Ethernet frames via libpcap once a client picks an interface and sender/receiver MAC (or auto-picks one via `START_D_WLAN` / `START_D_AP`).
- `protocol.cc` is the traffic cop: dispatches incoming `cm:`, `FL:`, and `fo:` signals to the right handler (file transfer, active window, notifications, dancer echo, etc).
- `wifi_controller.cc` drives WiFi scan/connect/radio control via NetworkManager over D-Bus; `connection_handler.cc` automates reconnecting to a phone-hosted `Admin-<code>` hotspot SSID; `ssid_picker.cc` is a tiny GTK popup for picking one by hand.
- `Reconstruction.cc` is a dependency-free password re-deriver — given a master password hash and an SSID like `Admin-A1B2C3D4`, it rebuilds the exact same hotspot password that Android's `HotspotManager.kt` generates, with its own bundled SHA-256 so it compiles anywhere.
- `dancer_helper.cc` handles the echo/handshake ("dancer") flow used to confirm a live link.

### NetCon (Tailscale Tunnel)
A standalone daemon under `linux/runner/NetCon/`, built and run independently of the main app:
- `Daemon.cc` runs a window-scheduled link: every 5 minutes it picks a random instant to try a TCP connect to the peer over Tailscale; success makes it the client, failure flips it into server/listening mode. Once connected it stops pinging until the link drops.
- `SocketManager.cc` exposes a local unix socket (`/data/admin/NetCon/pipe`) that other local apps can read/write; traffic is bridged bidirectionally between that socket and the TCP peer link.
- `setup.sh` provisions `tailscaled`/`tailscale` on the PC side and writes `config.txt`; `build.sh` auto-detects host vs. Android NDK cross-compile.

### Notifications & Clipboard
- `Notification.cc` posts native desktop toasts through the standard freedesktop.org D-Bus notification service (KDE/GNOME/XFCE all work out of the box).
- `NotificationHistory.cc` archives every notification permanently (icon, image, text) in a timestamped folder and pushes new ones live to the Dart `NotificationPage`.
- `clipboard_watcher.cc` is a fully self-contained clipboard sync — watches the local clipboard via `wl-paste`, writes changes into shared memory, and applies incoming clipboard frames from the phone via `xclip`.

### Security
- `password_manager.cc` stores the master password as a full SHA-512 hash, replicated across 3 locked files with majority-vote verification (no RAM split, no AES-GCM — that scheme was simplified out of the current version per its own header comment).
- `Reconstruction.cc` (see above) keeps the hotspot-password derivation in sync with the Android side without needing OpenSSL.

### Alert Mode
- `AlertMode.dart` is a simple "find my phone" trigger — a volume slider + seconds box that sends `al:<volume>:<seconds>|LA:AA|0` to make the phone scream.

### USB Connector
- `usbc.c` / `usbc.h` / `usbc.so` — the PC-side client for the raw USB bulk link (counterpart to Admin's `Connector.ko` gadget driver on the phone).

### Shared Infrastructure
- `Loader.cc` stages `LocalBlaster` and other daemons from wherever they ship alongside the main binary into their `/data/admin` runtime locations, re-copying only on a hash mismatch (via `AvalancheEngine`).
- `logs.cc` is a 200-entry ring-buffer log store exposed to Dart over FFI, fed live via `Dart_Port`.
- `dart_bridge_init.cc` / `dart_api_dl.c` / `dart_api.h` are the shared Dart-native dynamic-linking glue that every FFI-emitting file (packets, WiFi, Bluetooth, logs...) initializes once at startup.
- `my_application.cc` / `main.cc` are the GTK/Flutter-on-Linux app entry point; `main.cc` first relaunches the app as root via `pkexec`, then starts `SocketManager`.
- `xxhash.h` is the vendored XXH3 implementation used by `AvalancheEngine`.

---

## Technology Stack

**UI**
- Flutter / Dart
- Provider (`ChangeNotifier`) for state management

**Native Backend**
- C, C++17
- GTK3 (window chrome, `phoneview`, `ssid_picker`)
- Dart FFI (`dart_api_dl`, native ports)

**Networking**
- libpcap (raw Layer-2 `0x9999` frames via `LocalBlaster`)
- Tailscale (NetCon TCP tunnel)
- NetworkManager over D-Bus (WiFi)
- sdbus-c++ (D-Bus bindings)
- Unix domain sockets (local IPC throughout)

**Media & Data**
- ffmpeg (H.265/HEVC decode)
- OpenSSL (SHA-512 password storage)
- XXH3 / `xxhash.h` (transfer integrity)
- freedesktop.org D-Bus notifications
- `wl-paste` / `xclip` (clipboard)

**Build System**
- Flutter build tooling (`flutter build linux`)
- CMake (`linux/runner/CMakeLists.txt`, `NetCon/CMakeLists.txt`)
- Standalone shell builds (`NetCon/build.sh`, auto-detecting host g++ vs. Android NDK cross-compile)

---

## Project Structure

```text
ladmin/
├── lib/                     # Flutter/Dart UI — pages, FFI bridge, state
├── linux/
│   └── runner/              # Native C++ backend (GTK3 app, protocol, daemons)
│       ├── CMakeLists.txt
│       ├── LocalBlaster/    # Raw Layer-2 blaster daemon — sockets, file/stream transfer, pcap/USB/pipe links
│       └── NetCon/          # Standalone Tailscale-tunnel daemon (PC + Android)
```

*Simplified overview — see **Full File Listing** below for every file (4 folders, 123 files).*

---

## Build Requirements

| Component | Notes |
|---|---|
| Flutter SDK | Linux desktop target enabled |
| CMake + a C++17 compiler | For `linux/runner` and `linux/runner/NetCon` |
| GTK3 dev headers | Window chrome, `phoneview`, `ssid_picker` |
| ffmpeg dev libraries | H.265 decode in `H265Decoder.cc` |
| OpenSSL dev headers | `password_manager.cc`, `connection_handler.cc` |
| sdbus-c++ | `wifi_controller.cc` (NetworkManager over D-Bus) |
| libpcap | `LocalBlaster/` raw frame transport |
| Tailscale (`tailscaled`, `tailscale` binaries) | `NetCon/setup.sh` provisioning |
| Android NDK (optional) | Only needed to cross-compile `NetCon` for the Android side |

### Building

```bash
flutter build linux       # builds the Dart UI + triggers the CMake native build
```

The standalone NetCon daemon can also be built on its own:

```bash
cd linux/runner/NetCon
./build.sh                 # auto-detects PC (g++) vs Android (NDK) target
```

---

## Notes From Source Comments

A few things worth knowing when reading the code, straight from the files' own headers:

- Some files still refer to the project as **"wadmin"** (`main.dart`, `activity_page.dart`) — an older name left over from before the rename to Ladmin; purely cosmetic, no functional difference.
- A few subsystems were deliberately simplified or removed during development, per their own header comments: the RAM/disk-split AES-GCM password scheme was replaced by a plain SHA-512/majority-vote scheme (`password_manager.cc`), a "Guard" watchdog process pair was removed entirely (`app_state.dart`), and the old pipe-delimited clipboard protocol was replaced by a fully self-contained shared-memory watcher (`clipboard_watcher.cc`).
- `pc_broker.dart` and `protocol.dart` are effectively retired stub files — their logic moved into C++ (`password_manager.cc`, `protocol.cc`).

---

## Runtime Requirements

- A Linux desktop environment (KDE, GNOME, or XFCE confirmed via D-Bus notification support).
- Wayland clipboard tooling (`wl-paste`) and `xclip` for clipboard sync.
- NetworkManager running (for WiFi control via D-Bus).
- A paired Admin-side Android device for most features to do anything — Ladmin's dashboard, file manager, and mirroring all depend on an active Layer-2 or NetCon link to the phone.

---

## Status

**Working:**
- ADB device list reaches the phone with full `ip:port`.

---

## Disclaimer

Ladmin is the desktop half of a system that can mirror a phone's screen and foreground app, transfer and browse its files, sync its clipboard, and send it raw commands. Use it only with devices you own or are explicitly authorized to manage.

---

## License

No license information has been established in this project documentation. Refer to the repository's license file or contact the project maintainer before redistributing or reusing its source code.


---

## Appendix: Full File Listing

Every file in the project tree (4 folders, 123 files), one line each, grouped by folder — generated from a full directory dump so it stays in sync with what's actually on disk. Headers and vendored files that the dump skipped are described from their paired source file; real binaries are labeled by file type.

<details>
<summary><strong>Click to expand full file listing</strong></summary>

#### `lib/`

- **ActiveWindow.dart** — lib/ActiveWindow.dart Active Window page — shows the phone's currently active app package name, live...
- **AlertMode.dart** — AlertMode.dart — PC-side alert screen for making the phone scream. Shows a volume slider and a seconds input box...
- **FileManagerPage.dart** — lib/FileManagerPage.dart File Manager page — Chrome-style tabbed file browser starting at "/". Each tab holds its own path, entries, and hidden-file setting...
- **NotificationPage.dart** — lib/NotificationPage.dart Notification page — shows the permanent notification history as separate cards, newest first...
- **SymlinkDestinationPage.dart** — lib/SymlinkDestinationPage.dart Small folder-only browser used to pick where a new symlink should be created...
- **TransferState.dart** — lib/transferState.dart Global transfer state singleton for Ladmin...
- **activity_page.dart** — Flutter UI page for the wadmin PC-side Activity tab...
- **app_state.dart** — Central state management for the Ladmin PC-side admin tool using ChangeNotifier/Provider...
- **file_receiver_page.dart** — Flutter UI page for receiving files from Android over the fo: protocol. Shows incoming file transfer status — waiting, receiving chunks, done...
- **layer2_bridge.dart** — Dart FFI bridge to the native C++ layer2_engine/wifi_controller/BluetoothManager compiled into the Ladmin runner executable...
- **main.dart** — Entry point and root widget for the wadmin PC-side admin tool...
- **pc_broker.dart** — password_manager.dart — removed. C++ password_manager.cpp handles everything now. 🔐
- **ConnectionsPage.dart** — box shows connMode (NAPPING/LAN/USB/WAN) from command-socket replies via logStream; button opens mode picker; WAN/USB send SWITCH+spinner; LOCAL lists PC interfaces via "ip link" and sends SWITCH LOCAL "<iface>" <mac> ff:ff:ff:ff:ff:ff. Working, not yet wired into main.dart nav.

#### `linux/runner/`

- **ActiveWindow.cc** — ActiveWindow.cc — holds the phone's currently active app/window package name for Ladmin PC side...
- **ActiveWindow.h** — declarations for ActiveWindow.cc (the phone's active app package).
- **AdbManager.cc** — runs adb list/connect/disconnect as uid 1000, oblivion (killall adb) as root.
- **AdbManager.h** — declarations for the ADB operations in AdbManager.cc.
- **AvalancheEngine.cc** — AvalancheEngine.cpp — XXH3 64-bit file integrity engine for wadmin PC side. Computes XXH3 64-bit hash of reassembled file bytes for transfer verification...
- **AvalancheEngine.h** — declarations for the XXH3 hash functions in AvalancheEngine.cc.
- **CASHMEM.cc** — CASHMEM.cc - Centralized Admin Shared Memory daemon (SMD) Owns named memfd-backed shared memory blocks, hands out real fds via SCM_RIGHTS...
- **CMakeLists.txt** — CMake build file for the Flutter runner and its native files.
- **DaemonSocketManager.cc** — DaemonSocketManager.cc — owns the REAL unix domain socket connections to LocalBlaster (command + message) for Ladmin PC side...
- **FileBrowser.cc** — runner/FileBrowser.cc Implements directory listing, symlink create/resolve, and file permission (DAC) helpers for Ladmin's file manager...
- **FileBrowser.h** — declarations for the listing, symlink and permission helpers in FileBrowser.cc.
- **FileManager.cc** — FileManager.cc — PC-side fo protocol file receiver (v1 simple, adb pull based)...
- **FileManager.h** — declarations for the fo: file receiver in FileManager.cc.
- **H265Decoder.cc** — H265Decoder.cc — ffmpeg H.265/HEVC decoder wrapper for VideoManager. create() opens decoder with AV_CODEC_FLAG_LOW_DELAY (no frame buffering)...
- **H265Decoder.h** — declarations for the ffmpeg H.265 decoder wrapper in H265Decoder.cc.
- **Loader.cc** — Loader.cc — single door for staging LocalBlaster + daemons from wherever they shipped alongside the main binary into their /data/admin runtime locations...
- **Notification.cc** — Notification.cc — permanent desktop toast poster for Ladmin, via the standard freedesktop.org D-Bus notification service (works on KDE, GNOME, XFCE...
- **Notification.h** — declarations for the desktop toast poster in Notification.cc.
- **NotificationHistory.cc** — NotificationHistory.cc — permanent notification archive for Ladmin PC side. protocol.cc calls notification_handle() on every cm:NT packet...
- **NotificationHistory.h** — declarations for the notification archive in NotificationHistory.cc.
- **Reconstruction.cc** — Reconstruction.cc — pure math password reconstructor, zero dependencies. Given the masterPasswordHash and the full SSID (e.g...
- **Reconstruction.h** — declarations for the hotspot password reconstructor in Reconstruction.cc.
- **SingleInstance.cc** — quits-check: runs `pidof ladmin`, ignores own pid, says if another copy is alive.
- **SingleInstance.h** — declares OtherCopyAlive() from SingleInstance.cc.
- **SocketManager.cc** — SocketManager.cc — single unix socket manager for Ladmin PC side...
- **VideoManager.cc** — VideoManager.cc — vd:cn / vd:sn / vd:cs handler. Spawns phoneview daemon (standalone GTK3+ffmpeg viewer) instead of decoding in-process...
- **VideoManager.h** — declarations for the phoneview spawner in VideoManager.cc.
- **clipboard_watcher.cc** — clipboard_watcher.cc — Clipboard watcher for Ladmin runner...
- **connection_handler.cc** — connection_handler.cc — handles the rrr command coming from protocol.cc. takes the payload from cm:rrr (e.g...
- **connection_handler.h** — declarations for the rrr hotspot reconnect handler in connection_handler.cc.
- **dancer_helper.cc** — dancer_helper.cc — owns all dancer logic for Ladmin...
- **dancer_helper.h** — declarations for the dancer echo/handshake logic in dancer_helper.cc.
- **dart_api.h** — vendored Dart SDK header (Dart C API).
- **dart_api_dl.c** — vendored Dart SDK source that resolves the dynamic-link Dart API at startup.
- **dart_api_dl.h** — vendored Dart SDK header for the dynamic-link Dart API.
- **dart_bridge_init.cc** — dart_bridge_init.cc — shared Dart API dynamic-linking setup for Ladmin...
- **dart_native_api.h** — vendored Dart SDK header for native ports (Dart_PostCObject).
- **dart_version.h** — vendored Dart SDK header with the Dart API version numbers.
- **layer2_engine.cc** — layer2_engine.cc — Layer-2 packet SEND for Ladmin PC side...
- **logs.cc** — logs.cc — simple ring buffer log store for Ladmin PC side. Stores up to 200 log entries, exposes get_log_count and get_log_entry so Dart can pull logs via FFI...
- **main.cc** — entry point: relaunches as root via pkexec, exits if another ladmin is alive, starts SocketManager, runs the GTK app.
- **my_application.cc** — GTK/Flutter window setup: starts Loader + WiFi monitor, X button minimizes.
- **my_application.h** — GtkApplication class declaration for my_application.cc.
- **password_manager.cc** — password_manager.cpp — full SHA-512 password storage in C++ using 3 locked files with majority vote...
- **phoneview.cc** — phoneview.cc — standalone phone screen viewer for Ladmin PC side. Opens a resizable GTK3 window, mmaps ONE CASHMEM block, and renders frames as they arrive...
- **protocol.cc** — protocol.cc — PC-side protocol traffic cop. receives cm:drq, cm:ech, FL:, fo: signals from Android and dispatches to the right handler... Forwards cm:adb to AdbManager.cc.
- **protocol.h** — declarations for the protocol traffic cop in protocol.cc (protocol_handle).
- **ssid_picker.cc** — ssid_picker.cc — tiny standalone popup tool for Ladmin...
- **usbc.c** — PC-side raw USB bulk client source, built into usbc.so.
- **usbc.h** — declarations for the PC-side USB bulk client in usbc.c.
- **usbc.so** — Compiled native shared library (binary)
- **wifi_controller.cc** — wifi_controller.cc — WiFi radio control, scanning, and connecting for Ladmin PC side, via NetworkManager over D-Bus (system bus)...
- **xxhash.h** — vendored XXH3 hash library used by AvalancheEngine.

#### `linux/runner/LocalBlaster/`

LocalBlaster: too wide for 1 line, read `/linux/runner/LocalBlaster/README.txt`

- **AutoStart.cc** — START_D_WLAN / START_D_AP and the startup "auto" file: skip the manual questions.
- **AutoStart.h** — handle_auto_start + check_auto_file declarations.
- **BigChunk.cc** — big mode (>500MB) sender helper: loads one 500MB chunk into a 505MB buffer.
- **BigChunk.h** — load_big_chunk declaration.
- **BlastSend.cc** — builds frames and sends one payload per lane: 0x9999 handshake, 0x9997 file data, 0x9996 speed test, messages.
- **BlastSend.h** — declarations of the blast_* send functions.
- **CashMem.cc** — talks to the CASHMEM daemon: gets fds, maps/unmaps all 10 stream blocks, keeper retry loop.
- **CashMem.h** — StreamBlock struct, shared stream blocks, their locks, CASHMEM function declarations.
- **Commands.cc** — runs every command-socket line through the state machine and blasts message-socket payloads.
- **Commands.h** — handle_command_data + handle_message_data declarations.
- **Config.h** — all #define constants: ethertypes, paths, stream sizes, USB types, file-transfer sizes.
- **FileRecv.cc** — receiver timer: checks batches, sends BOK/DN/PR/PC, flushes finished chunks to disk.
- **FileRecv.h** — ft_timer_thread_func declaration.
- **FileSend.cc** — file sender: loads file, sends one batch per call + BEND, controls/join transfer threads.
- **FileSend.h** — sender side declarations (send thread control, packet builder, batch sender).
- **Globals.cc** — defines the shared state and reset_file_transfer_state().
- **Globals.h** — extern declarations of shared state (macs, ft* transfer state, big mode, clients, sniff thread).
- **HashDisk.cc** — receiver workers: XXH64 verify thread + batch writer thread into the receive buffer.
- **HashDisk.h** — HashTask/DiskTask structs, their queues and worker declarations.
- **Listener.cc** — receive loop: reads pcap/USB packets and routes them by lane and mode.
- **Listener.h** — blast_listener_thread declaration.
- **MacParse.cc** — parses numbers/MACs, reads an interface MAC from the kernel, reads receiver.txt.
- **MacParse.h** — declarations of number/MAC parsing + interface MAC lookup.
- **Main.cc** — entry point: socket dir + both listen sockets, background threads, main select() loop.
- **ModeState.cc** — owns the global "mode" state machine variable and mode_name().
- **ModeState.h** — Mode enum + extern mode + mode_name() declaration.
- **Pack24.cc** — packs/unpacks 24-bit big-endian numbers for packet headers.
- **Pack24.h** — declarations of pack_uint24 / unpack_uint24.
- **PcapLink.cc** — owns the libpcap capture + transmit handles and lists/finds/opens interfaces.
- **PcapLink.h** — declarations of the pcap handles, safe send, interface list/find/open.
- **PipeLink.cc** — wire over the NetCon pipe socket: typed packets as [type][len hi][len lo][data], reconnects forever (3s sleeps).
- **PipeLink.h** — declarations for the NetCon pipe wire: pipe_send, pipe_recv, pipe_link_start.
- **README.txt** — the folder's own file list, build steps, observed problems, built/left notes.
- **SendAll.cc** — reliable send, best-effort send, progress lines, stream debug lines, sampled packet logs.
- **SendAll.h** — declarations of the socket send + client broadcast helpers.
- **SpeedTest.cc** — two-phase link speed test (5s flood forward, then backward) on the 0x9996 lane.
- **SpeedTest.h** — speed test state + sender/handler declarations.
- **StreamRecv.cc** — reassembles incoming stream chunks and writes finished frames into the incoming rings (async writer).
- **StreamRecv.h** — incoming stream writer queue state + function declarations.
- **StreamSend.cc** — reads frames from outgoing rings, chops them into chunks and sends them (async worker).
- **StreamSend.h** — outgoing stream job queue state + function declarations.
- **Unfinished.cc** — saves/reads/deletes unfinishedN.txt, saves partial downloads, restarts from saved state.
- **Unfinished.h** — UnfinishedState struct + resume function declarations.
- **UsbLink.cc** — defines the USB link state (LOCAL pcap vs USB switch).
- **UsbLink.h** — LinkMode enum + g_linkMode + usbc.so function pointers (extern).
- **Watchdog.cc** — aborts any transfer idle for more than 10s and returns to BLASTING.
- **Watchdog.h** — ft_watchdog_thread_func declaration.
- **build.sh** — builds static libpcap with the NDK, then compiles every .cc here into build/LocalBlaster.

#### `linux/runner/NetCon/`

- **CMakeLists.txt** — CMakeLists.txt Standalone build for netcon daemon (PC + Android). Globs *.cc in this folder so files added/removed during dev are auto-picked.
- **Config.cc** — Config.cc Parses key=value lines from config.txt into a Config struct. Called once by Main.cc at startup. include "Config.h" include <fstream
- **Config.h** — Config.h Holds runtime config loaded from /data/admin/Configuration/NetCon/config.txt...
- **Daemon.cc** — Daemon.cc Implements Daemon: window scheduler picks a random ping per 5-min window, tries TCP connect to peer; success → CONNECTED, fail → LISTENING...
- **Daemon.h** — Daemon.h netcon daemon: TCP link with peer over tailscale + unix socket for local apps...
- **Main.cc** — Main.cc Entry point for netcon standalone daemon. Loads config, boots Daemon, handles SIGINT/SIGTERM for clean shutdown...
- **SocketManager.cc** — SocketManager.cc Implements SocketManager: creates parent dir, binds unix socket, accepts clients, spawns a reader thread per client...
- **SocketManager.h** — SocketManager.h Unix socket server for netcon. Owns /data/admin/NetCon/pipe. Accepts local apps as clients, exposes broadcast() so TCP side can push to all...
- **build.sh** — build.sh Quick standalone build of netcon. Globs all *.cc in this folder...
- **netcon** — Compiled binary (content not extracted)
- **setup.sh** — setup.sh One-shot netcon setup for PC. Usage: sudo ./setup.sh <authkey> <peer_hostname

</details>