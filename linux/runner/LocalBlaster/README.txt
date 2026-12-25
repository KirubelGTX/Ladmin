LocalBlaster — background daemon (Linux + Android). Two unix sockets (command + message) under /data/admin/LocalBlaster/,
walks a client through iface + MACs, then blasts messages / files / streams over pcap (raw ethertypes) or USB (usbc.so).

=== FILES (one line each) ===
Config.h        — all #define constants: ethertypes, paths, stream sizes, USB types, file-transfer sizes.
ModeState.h     — Mode enum + extern mode + mode_name() declaration.
ModeState.cc    — owns the global "mode" state machine variable and mode_name().
Globals.h       — extern declarations of shared state (macs, ft* transfer state, big mode, clients, sniff thread).
Globals.cc      — defines that shared state and reset_file_transfer_state().
Pack24.h        — declarations of pack_uint24 / unpack_uint24.
Pack24.cc       — packs/unpacks 24-bit big-endian numbers for packet headers.
SendAll.h       — declarations of the socket send + client broadcast helpers.
SendAll.cc      — reliable send, best-effort send, progress lines, stream debug lines, sampled packet logs.
MacParse.h      — declarations of number/MAC parsing + interface MAC lookup.
MacParse.cc     — parses numbers/MACs, reads an interface MAC from the kernel, reads receiver.txt.
PcapLink.h      — declarations of the pcap handles, safe send, interface list/find/open.
PcapLink.cc     — owns the libpcap capture + transmit handles and lists/finds/opens interfaces.
PhoneMac.h      — declaration of find_gateway_mac (phone hotspot MAC lookup).
PhoneMac.cc     — finds the phone's MAC when the phone is the hotspot (gateway): reads gateway IP from /proc/net/route, then its MAC from /proc/net/arp.
UsbLink.h       — LinkMode enum + g_linkMode + usbc.so function pointers (extern).
UsbLink.cc      — defines the USB link state (LOCAL pcap vs USB switch).
BlastSend.h     — declarations of the blast_* send functions.
BlastSend.cc    — builds frames and sends one payload per lane: 0x9999 handshake, 0x9997 file data, 0x9996 speed test, messages.
SpeedTest.h     — speed test state + sender/handler declarations.
SpeedTest.cc    — two-phase link speed test (5s flood forward, then backward) on the 0x9996 lane.
CashMem.h       — StreamBlock struct, shared stream blocks, their locks, CASHMEM function declarations.
CashMem.cc      — talks to the CASHMEM daemon: gets fds, maps/unmaps all 10 stream blocks, keeper retry loop.
StreamSend.h    — outgoing stream job queue state + function declarations.
StreamSend.cc   — reads frames from outgoing rings, chops them into chunks and sends them (async worker).
StreamRecv.h    — incoming stream writer queue state + function declarations.
StreamRecv.cc   — reassembles stream chunks, writes frames into incoming rings, then sends FRAME_ARRIVED (async writer).
HashDisk.h      — HashTask/DiskTask structs, their queues and worker declarations.
HashDisk.cc     — receiver workers: XXH64 verify thread + batch writer thread into the receive buffer.
BigChunk.h      — load_big_chunk declaration.
BigChunk.cc     — big mode (>500MB) sender helper: loads one 500MB chunk into a 505MB buffer.
FileSend.h      — sender side declarations (send thread control, packet builder, batch sender).
FileSend.cc     — file sender: loads file, sends one batch per call + BEND, controls/join transfer threads.
FileRecv.h      — ft_timer_thread_func declaration.
FileRecv.cc     — receiver timer: checks batches, sends BOK/DN/PR/PC, flushes finished chunks to disk.
Unfinished.h    — UnfinishedState struct + resume function declarations.
Unfinished.cc   — saves/reads/deletes unfinishedN.txt, saves partial downloads, restarts from saved state.
Watchdog.h      — ft_watchdog_thread_func declaration.
Watchdog.cc     — aborts any transfer idle for more than 10s and returns to BLASTING.
Listener.h      — blast_listener_thread declaration.
Listener.cc     — receive loop: reads pcap/USB packets and routes them by lane and mode.
AutoStart.h     — handle_auto_start + check_auto_file declarations.
AutoStart.cc    — START_D_WLAN / START_D_AP and the startup "auto" file: skip the manual questions.
Commands.h      — handle_command_data + handle_message_data declarations.
Commands.cc     — runs every command-socket line through the state machine (incl. STATUS, SWITCH WAN/USB/LOCAL) and blasts message-socket payloads.
PipeLink.h      — declarations of pipe_send/pipe_recv and pipe_link_start/stop/connected.
PipeLink.cc     — NetCon (WAN) pipe wire: framed send/recv, reconnects forever, start/stop/connected helpers.
Main.cc         — entry point: socket dir + both listen sockets, background threads, main select() loop.
build.sh        — builds static libpcap with the NDK, then compiles every .cc here into build/LocalBlaster.
README.txt      — this file.

=== HOW TO BUILD ===
./build.sh                      (needs cmake in PATH; NDK_DIR optional)
NDK: uses $NDK_DIR if set (gradle sets it), else $ANDROID_HOME/ndk/26.1.10909125 (or ~/Android/Sdk/ndk/26.1.10909125).
libpcap source:  ../libpcap  -> built into build/libpcap (static, first run is slow, next runs are fast).
xxhash.h:        ../xxhash.h (cc root folder, shared with other files, NOT inside this folder).
Output:          build/LocalBlaster  (gradle copies it to res/raw/localblaster).

=== OBSERVED PROBLEMS / WORKING PATHS ===
- Working: ./build.sh by hand on the Arch laptop finished: libpcap 100% built, build/LocalBlaster produced.
- Problem seen: build.sh said "NDK_DIR is not set" when run by hand -> now falls back to the SDK NDK path above.
- CMake prints many "deprecated cmake_minimum_required" warnings from the NDK toolchain files: harmless, not our code.
- Build was only compile-checked with stub pcap/xxhash headers before; the real NDK build above is the first real one.
- NOT tested yet: running the new binary on the phone (sockets, file transfer, streams, USB switch).
- NOT tested yet: STATUS and the 3 SWITCH commands on the phone.
- Known gap: a new SWITCH sent while SWITCH WAN is still waiting for the pipe is not blocked.
- Known gap: SWITCH LOCAL with bad args goes to NAPPING but leaves the old listener running.

- Fixed (NOT built/tested yet): FRAME_ARRIVED was sent before the frame was in the ring, so readers could miss it.
- Known gap: send_best_effort can drop or cut a FRAME_ARRIVED line if a client socket buffer is full.

=== WHAT IS BUILT ===
- Old single LocalBlaster.cc split into 23 units (.cc/.h), one job each, comments shrunk to 1 line per function.
- "static" removed only on things shared between files.
- build.sh with its own libpcap build and include path to ../xxhash.h.
- New commands: STATUS (replies NAPPING / LAN / USB / WAN), SWITCH WAN, SWITCH USB, SWITCH LOCAL "iface" <sender mac> <receiver mac> (plain SWITCH LOCAL now errors).
- Every SWITCH sets an in-transition flag, so message-socket payloads get "in transition" and are dropped. Any SWITCH failure -> NAPPING + SWITCHR FAIL.
- SWITCH WAN / SWITCH USB when already on that link just reply SWITCHR WAN / SWITCHR USB; SWITCH LOCAL always reconnects.
- Daemon boots in WAN (main calls pipe_link_start); SWITCH WAN replies SWITCHR WAN only after the pipe connects (side thread, 100ms checks).

- StreamRecv writer thread sends FRAME_ARRIVED only after ring_write_frame.
- Rule: CASHMEM and LocalBlaster stay 100% identical on Linux and Android.

=== WHAT IS LEFT ===
- Erase the LocalBlaster + libpcap block from CMakeLists.txt (regex given in chat, not confirmed applied).
- Add buildLocalBlaster task to build.gradle + add it to the stripResRaw list (given in chat, not confirmed applied).
- Delete the old src/main/cc/LocalBlaster.cc after the gradle build works.
- Listener.cc and Commands.cc are still one giant function each (split needs restructuring, not done).
- Dead code found, NOT touched: unused g_usbc_init (Commands.cc / UsbLink), unused bwdMs (SpeedTest.cc),
  unfinished_find_by_receiver_path (never called, Unfinished.cc).
- Multi-line "function:" block comments inside handle_command_data (Commands.cc) left as they were (not real functions).