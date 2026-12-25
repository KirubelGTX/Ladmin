// clipboard_watcher.cc — Clipboard watcher for Ladmin runner, now fully
// self-contained for clipboard: watches local clipboard via wl-paste and
// writes changes into the clip_stream shared memory block (no size limit,
// no more pipe-delimited protocol), and also runs its own listener on
// LocalBlaster's command socket waiting for "FRAME_ARRIVED: clip <id>"
// to grab incoming clipboard frames from clip_stream_in and set them
// locally via xclip. Starts automatically at process startup.
#include <string>
#include <thread>
#include <chrono>
#include <atomic>
#include <mutex>
#include <cctype>
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <cstdint>
#include <unistd.h>
#include <poll.h>
#include <sys/wait.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/stat.h>
#include <sys/mman.h>

// forward declaration from logs.cc
extern "C" void push_log(const char* entry);
// forward declaration from Notification.cc
extern "C" void notification_post(const char* message);
#include "NotificationHistory.h"

#define CASHMEM_SOCK_PATH "/data/admin/SMD/command"
#define LocalBlaster_COMMAND_SOCKET "/data/admin/LocalBlaster/command"
#define STREAM_HEADER_SIZE 8
#define CLIP_MAX_SEND_BYTES (256 * 1024)

// running frame ID counter for outgoing clipboard frames, bumps by 1 every send
static std::atomic<uint32_t> g_clipFrameId(0);

// persistent mmap of clip_stream_in AND clip_stream_out 🗺️
static uint8_t* g_clipInPtr = nullptr;
static size_t g_clipInSize = 0;
static uint32_t g_clipInLastPos = 0;
static uint8_t* g_clipOutPtr = nullptr;
static size_t g_clipOutSize = 0;
static std::atomic<bool> g_clipMapped{false};
static std::mutex g_clipMapMutex;

// last text written to the local clipboard, from either direction, shared
// so the watcher doesn't bounce our own remote-set copies back out. 🔁
static std::string g_last_local_copy;
static std::mutex g_last_local_copy_mutex;

// function:cashmem_get_fd — connects fresh to CASHMEM, sends "give <name>",
// receives the real fd via recvmsg()/SCM_RIGHTS, closes the control socket,
// returns the fd or -1 on any failure. calls: socket, connect, send, recvmsg.
static int cashmem_get_fd(const char* name) {
  int sock = socket(AF_UNIX, SOCK_STREAM, 0);
  if (sock < 0) return -1;

  struct sockaddr_un addr;
  memset(&addr, 0, sizeof(addr));
  addr.sun_family = AF_UNIX;
  strncpy(addr.sun_path, CASHMEM_SOCK_PATH, sizeof(addr.sun_path) - 1);

  while (connect(sock, (struct sockaddr*)&addr, sizeof(addr)) < 0) {
    close(sock);
    sleep(3);
    sock = socket(AF_UNIX, SOCK_STREAM, 0);
    if (sock < 0) return -1;
  }

  std::string cmd = std::string("give ") + name + "\n";
  send(sock, cmd.c_str(), cmd.size(), 0);

  char textbuf[256];
  struct iovec io;
  io.iov_base = textbuf;
  io.iov_len = sizeof(textbuf) - 1;

  struct msghdr msg;
  memset(&msg, 0, sizeof(msg));
  msg.msg_iov = &io;
  msg.msg_iovlen = 1;

  char cbuf[CMSG_SPACE(sizeof(int))];
  memset(cbuf, 0, sizeof(cbuf));
  msg.msg_control = cbuf;
  msg.msg_controllen = sizeof(cbuf);

  ssize_t n = recvmsg(sock, &msg, 0);
  close(sock);
  if (n <= 0) {
    sleep(3);
    sock = socket(AF_UNIX, SOCK_STREAM, 0);
    if (sock < 0) return -1;
    while (connect(sock, (struct sockaddr*)&addr, sizeof(addr)) < 0) {
      close(sock);
      sleep(3);
      sock = socket(AF_UNIX, SOCK_STREAM, 0);
      if (sock < 0) return -1;
    }
    std::string cmd2 = std::string("give ") + name + "\n";
    send(sock, cmd2.c_str(), cmd2.size(), 0);
    n = recvmsg(sock, &msg, 0);
    close(sock);
    if (n <= 0) return -1;
  }

  struct cmsghdr* cmsg = CMSG_FIRSTHDR(&msg);
  if (!cmsg || cmsg->cmsg_level != SOL_SOCKET || cmsg->cmsg_type != SCM_RIGHTS) {
    return -1;
  }
  int fd = -1;
  memcpy(&fd, CMSG_DATA(cmsg), sizeof(int));
  return fd;
}

// function:cashmem_clip_stay_alive_loop — background thread. keeps a persistent
// connection to CASHMEM alive just to detect when it dies. on death unmaps both
// clip_stream and clip_stream_in and clears the mapped flag so next use remaps. 🗺️
static void cashmem_clip_stay_alive_loop() {
  while (true) {
    int sock = socket(AF_UNIX, SOCK_STREAM, 0);
    if (sock < 0) { sleep(3); continue; }

    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    strncpy(addr.sun_path, CASHMEM_SOCK_PATH, sizeof(addr.sun_path) - 1);

    while (connect(sock, (struct sockaddr*)&addr, sizeof(addr)) < 0) {
      close(sock);
      sleep(3);
      sock = socket(AF_UNIX, SOCK_STREAM, 0);
      if (sock < 0) { sock = -1; break; }
    }
    if (sock < 0) { sleep(3); continue; }

    // drain forever — recv returns 0 when CASHMEM dies 💀
    char drain[64];
    while (recv(sock, drain, sizeof(drain), 0) > 0) {}

    // CASHMEM died — unmap everything and clear 🧹
    std::lock_guard<std::mutex> lock(g_clipMapMutex);
    if (g_clipOutPtr) { munmap(g_clipOutPtr, g_clipOutSize); g_clipOutPtr = nullptr; g_clipOutSize = 0; }
    if (g_clipInPtr)  { munmap(g_clipInPtr,  g_clipInSize);  g_clipInPtr  = nullptr; g_clipInSize  = 0; }
    g_clipMapped.store(false);
    close(sock);
    sleep(3);
  }
}

// function:ensure_clip_mapped — maps clip_stream AND clip_stream_in ONCE.
// retries fd grab + mmap + size check until both are valid. starts
// stay-alive thread on first successful map. calls: cashmem_get_fd.
static bool ensure_clip_mapped() {
  std::lock_guard<std::mutex> lock(g_clipMapMutex);
  if (g_clipMapped.load()) return true;

  // retry clip_stream OUT 🔁
  while (true) {
    int fd = cashmem_get_fd("clip_stream");
    if (fd < 0) { sleep(3); continue; }
    struct stat st;
    if (fstat(fd, &st) != 0) { close(fd); sleep(3); continue; }
    void* p = mmap(nullptr, (size_t)st.st_size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);
    if (p == MAP_FAILED) { sleep(3); continue; }
    if ((size_t)st.st_size < STREAM_HEADER_SIZE) { munmap(p, (size_t)st.st_size); sleep(3); continue; }
    g_clipOutPtr  = (uint8_t*)p;
    g_clipOutSize = (size_t)st.st_size;
    push_log("✅ clip_stream mapped successfully");
    break;
  }

  // retry clip_stream_in 🔁
  while (true) {
    int fd = cashmem_get_fd("clip_stream_in");
    if (fd < 0) { sleep(3); continue; }
    struct stat st;
    if (fstat(fd, &st) != 0) { close(fd); sleep(3); continue; }
    void* p = mmap(nullptr, (size_t)st.st_size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);
    if (p == MAP_FAILED) { sleep(3); continue; }
    if ((size_t)st.st_size < STREAM_HEADER_SIZE) { munmap(p, (size_t)st.st_size); sleep(3); continue; }
    g_clipInPtr  = (uint8_t*)p;
    g_clipInSize = (size_t)st.st_size;
    push_log("✅ clip_stream_in mapped successfully");
    break;
  }

  g_clipMapped.store(true);

  // start stay-alive thread once 🔥
  static bool stayAliveStarted = false;
  if (!stayAliveStarted) {
    stayAliveStarted = true;
    std::thread(cashmem_clip_stay_alive_loop).detach();
  }
  return true;
}

// function:clip_write_frame — writes [4-byte frame ID][raw clipboard bytes]
// into clip_stream's ring buffer using persistent mmap. no fresh connect per
// call anymore. calls: ensure_clip_mapped.
static bool clip_write_frame(const std::string& data, uint32_t frameId) {
  if (!ensure_clip_mapped()) {
    push_log("❌ Clipboard send — clip_stream not mapped");
    return false;
  }

  std::lock_guard<std::mutex> lock(g_clipMapMutex);
  uint8_t* ptr      = g_clipOutPtr;
  size_t   size     = g_clipOutSize;
  size_t   ringSize = size - STREAM_HEADER_SIZE;
  uint8_t* ringData = ptr + STREAM_HEADER_SIZE;

  uint32_t frameLen = (uint32_t)(sizeof(uint32_t) + data.size());
  if ((size_t)frameLen + 4 > ringSize) {
    push_log("❌ Clipboard send — payload too big for clip_stream block size, increase it");
    return false;
  }

  uint32_t pos = 0;
  memcpy(&pos, ptr, sizeof(uint32_t));

  if (pos + 4 > ringSize) pos = 0;
  memcpy(ringData + pos, &frameLen, sizeof(uint32_t));
  pos += 4;

  if (pos + frameLen > ringSize) pos = 0;
  memcpy(ringData + pos, &frameId, sizeof(uint32_t));
  memcpy(ringData + pos + sizeof(uint32_t), data.data(), data.size());
  pos += frameLen;
  if (pos >= ringSize) pos = 0;

  memcpy(ptr, &pos, sizeof(uint32_t));
  return true;
}

// function:clip_tell_daemon_stream_send — connects to LocalBlaster's
// command socket, sends STREAM_SEND clip, reads+logs the reply, then
// disconnects (one-shot connection, same as StreamPoke's pattern). calls:
// socket, connect, send, recv.
static bool clip_tell_daemon_stream_send() {
  int sock = socket(AF_UNIX, SOCK_STREAM, 0);
  if (sock < 0) return false;

  struct sockaddr_un addr;
  memset(&addr, 0, sizeof(addr));
  addr.sun_family = AF_UNIX;
  strncpy(addr.sun_path, LocalBlaster_COMMAND_SOCKET, sizeof(addr.sun_path) - 1);

  while (connect(sock, (struct sockaddr*)&addr, sizeof(addr)) < 0) {
    close(sock);
    sleep(3);
    sock = socket(AF_UNIX, SOCK_STREAM, 0);
    if (sock < 0) { push_log("❌ Clipboard send — socket() failed on retry"); return false; }
  }

  const char* cmd = "STREAM_SEND clip\n";
  send(sock, cmd, strlen(cmd), 0);

  char reply[256];
  ssize_t n = recv(sock, reply, sizeof(reply) - 1, 0);
  close(sock);
  if (n > 0) {
    reply[n] = '\0';
    push_log(("📋 LocalBlaster said: " + std::string(reply)).c_str());
  }
  return true;
}

// function:clip_ensure_in_mapped — now just calls ensure_clip_mapped which
// handles both clip_stream and clip_stream_in with full retry + stay-alive. 🔥
static bool clip_ensure_in_mapped() {
  return ensure_clip_mapped();
}

// function:clip_try_grab_frame_by_id — reads every new frame written into
// clip_stream_in since g_clipInLastPos, same ring-walk math used everywhere
// else, and returns the raw data (frame ID stripped off) of whichever one
// matches expectedId. Returns empty string + false if never found among
// the new frames. calls: clip_ensure_in_mapped.
static bool clip_try_grab_frame_by_id(uint32_t expectedId, std::string* outData) {
  if (!clip_ensure_in_mapped()) return false;

  size_t ringSize = g_clipInSize - STREAM_HEADER_SIZE;
  uint8_t* ringData = g_clipInPtr + STREAM_HEADER_SIZE;

  uint32_t currentWritePos = 0;
  memcpy(&currentWritePos, g_clipInPtr, sizeof(uint32_t));

  uint32_t pos = g_clipInLastPos;
  bool found = false;
  while (pos != currentWritePos) {
    if (pos + 4 > ringSize) { pos = 0; if (pos == currentWritePos) break; }
    uint32_t frameLen = 0;
    memcpy(&frameLen, ringData + pos, sizeof(uint32_t));
    if (frameLen == 0 || frameLen > ringSize) break;
    pos += 4;
    if (pos + frameLen > ringSize) pos = 0;

    if (frameLen >= sizeof(uint32_t)) {
      uint32_t thisId = 0;
      memcpy(&thisId, ringData + pos, sizeof(uint32_t));
      if (thisId == expectedId) {
        outData->assign((const char*)(ringData + pos + sizeof(uint32_t)), frameLen - sizeof(uint32_t));
        memset(ringData + pos, 0, frameLen); // copied, now wipe this frame only (length + header stay) 🧽
        found = true;
      }
    }
    pos += frameLen;
    if (pos >= ringSize) pos = 0;
  }
  g_clipInLastPos = currentWritePos;
  return found;
}

// function:clip_set_local_clipboard — stores text as g_last_local_copy
// (so the watcher drops the echo), then pipes it into xclip. calls: popen.
static void clip_set_local_clipboard(const std::string& text) {
  {
    std::lock_guard<std::mutex> lock(g_last_local_copy_mutex);
    g_last_local_copy = text;
  }

  FILE* pipe = popen("xclip -selection clipboard", "w");
  if (pipe) {
    fwrite(text.data(), 1, text.size(), pipe);
    pclose(pipe);
    push_log("📋 Clipboard set from remote frame");
  } else {
    push_log("❌ Clipboard set failed — could not open xclip pipe");
  }
}

// function:clip_command_listener_loop — connects to LocalBlaster's
// command socket and just sits there reading forever (a bare connection is
// enough to receive its broadcast lines, no command needs sending), waiting
// for "FRAME_ARRIVED: clip <id>" lines. On a match, grabs that frame from
// clip_stream_in and sets it locally. Reconnects with a short sleep if the
// connection ever drops. calls: clip_try_grab_frame_by_id,
// clip_set_local_clipboard.
static void clip_command_listener_loop() {
  while (true) {
    int sock = socket(AF_UNIX, SOCK_STREAM, 0);
    if (sock < 0) { sleep(2); continue; }

    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    strncpy(addr.sun_path, LocalBlaster_COMMAND_SOCKET, sizeof(addr.sun_path) - 1);

    while (connect(sock, (struct sockaddr*)&addr, sizeof(addr)) < 0) {
      close(sock);
      sleep(3);
      sock = socket(AF_UNIX, SOCK_STREAM, 0);
      if (sock < 0) { sock = -1; break; }
    }
    if (sock < 0) { sleep(3); continue; }

    push_log("📋 Clipboard listener connected to LocalBlaster command socket");
    std::string buffer;
    char buf[512];
    while (true) {
      ssize_t n = recv(sock, buf, sizeof(buf), 0);
      if (n <= 0) break; // disconnected, fall out to reconnect loop
      buffer.append(buf, n);

      size_t nl;
      while ((nl = buffer.find('\n')) != std::string::npos) {
        std::string line = buffer.substr(0, nl);
        buffer.erase(0, nl + 1);

        const std::string prefix = "FRAME_ARRIVED: clip ";
        if (line.rfind(prefix, 0) == 0) {
          uint32_t frameId = (uint32_t)atoi(line.substr(prefix.size()).c_str());
          notification_report_clip_arrived(frameId);
          std::string frameData;
          if (clip_try_grab_frame_by_id(frameId, &frameData)) {
            bool isEcho = false;
            {
              std::lock_guard<std::mutex> lock(g_last_local_copy_mutex);
              if (frameData == g_last_local_copy) isEcho = true;
            }
            if (isEcho) {
              push_log("📋 Clipboard listener — matches g_last_local_copy, dropping");
            } else {
              clip_set_local_clipboard(frameData);
            }
          } else {
            push_log("❌ Clipboard listener — FRAME_ARRIVED but couldn't find matching frame ID");
          }
        }
      }
    }
    close(sock);
    push_log("❌ Clipboard listener — disconnected from LocalBlaster, retrying");
    sleep(3);
  }
}

// function:start_clip_command_listener_thread — detached thread starter
// for clip_command_listener_loop. calls: std::thread.
static void start_clip_command_listener_thread() {
  std::thread([](){
    clip_command_listener_loop();
  }).detach();
}

// function:spawn_wlpaste_watch — forks a child process running "wl-paste --watch cat",
// connected to us via a pipe, so every clipboard change prints one chunk of text to the
// pipe. Uses fork+exec+pipe directly (no shell in between) instead of popen(). Returns
// the readable file descriptor, or -1 on failure. calls: pipe, fork, execvp.
static int spawn_wlpaste_watch() {
  int fds[2];
  if (pipe(fds) != 0) {
    push_log("❌ Clipboard watcher — pipe() failed");
    return -1;
  }
  int readEnd = fds[0];
  int writeEnd = fds[1];

  pid_t pid = fork();
  if (pid < 0) {
    push_log("❌ Clipboard watcher — fork() failed");
    close(readEnd);
    close(writeEnd);
    return -1;
  }

  if (pid == 0) {
    // child: become "wl-paste --watch cat"
    close(readEnd);
    dup2(writeEnd, STDOUT_FILENO);
    close(writeEnd);
    execlp("wl-paste", "wl-paste", "--watch", "cat", (char*)nullptr);
    // only reached if execlp failed
    _exit(127);
  }

  // parent: keep the read end, close our copy of the write end
  close(writeEnd);
  return readEnd;
}

// function:read_clipboard_text — reads one copy until the pipe is quiet for 200ms; calls: read, poll.
static std::string read_clipboard_text(int pipeFd) {
  std::string result;
  char buf[4096];
  struct pollfd waiter = {pipeFd, POLLIN, 0};
  while (true) {
    ssize_t n = read(pipeFd, buf, sizeof(buf));
    if (n <= 0) return result; // pipe closed (wl-paste died) or error
    result.append(buf, n);
    if (poll(&waiter, 1, 200) <= 0) break; // quiet for 200ms = copy finished 🤫
  }
  return result;
}

// function:send_clipboard_protocol — trims the clipboard text, drops it if
// it matches g_last_local_copy (echo from a remote-set clipboard),
// otherwise stores it as g_last_local_copy, writes into clip_stream, and
// tells LocalBlaster to STREAM_SEND it. calls: clip_write_frame,
// clip_tell_daemon_stream_send.
static void send_clipboard_protocol(const std::string& utf8text) {
  if (utf8text.empty()) return;
  // trim whitespace
  size_t start = 0;
  while (start < utf8text.size() && isspace((unsigned char)utf8text[start])) start++;
  size_t end = utf8text.size();
  while (end > start && isspace((unsigned char)utf8text[end - 1])) end--;
  if (end <= start) return;
  std::string trimmed = utf8text.substr(start, end - start);
  if (trimmed.size() > CLIP_MAX_SEND_BYTES) return; // over 256 KB, never send 🚫

  {
    std::lock_guard<std::mutex> lock(g_last_local_copy_mutex);
    if (trimmed == g_last_local_copy) {
      push_log("📋 Clipboard send — matches g_last_local_copy, dropping");
      return;
    }
    if (g_last_local_copy.empty()) {
      // very first copy since startup — remember it, notify, but don't send 🚫
      g_last_local_copy = trimmed;
      push_log("📋 Clipboard — first copy after startup, not sending to phone");
      notification_post("copied");
      return;
    }
    g_last_local_copy = trimmed;
  }

  uint32_t frameId = ++g_clipFrameId;
  if (!clip_write_frame(trimmed, frameId)) return;
  if (!clip_tell_daemon_stream_send()) return;

  notification_post("copied");

  push_log(("📋 Clipboard sent — frame id " + std::to_string(frameId) + " | sent: " + trimmed).c_str());
}

// function:clipboard_watch_loop — spawns "wl-paste --watch cat" as a child process via
// spawn_wlpaste_watch, then blocks reading its pipe forever, firing once per clipboard
// change (same job XFixesSetSelectionOwnerNotify did on X11, just via Wayland's tool
// instead). calls: spawn_wlpaste_watch, read_clipboard_text, send_clipboard_protocol.
static void clipboard_watch_loop() {
  int pipeFd = spawn_wlpaste_watch();
  if (pipeFd < 0) {
    push_log("❌ Clipboard watcher — could not start wl-paste --watch");
    return;
  }

  push_log("📋 Clipboard watcher armed — waiting for changes");

  while (true) {
    std::string txt = read_clipboard_text(pipeFd);
    if (txt.empty()) {
      // pipe closed — wl-paste died, nothing more we can do
      push_log("❌ Clipboard watcher — wl-paste exited, watcher stopped");
      break;
    }

    // hand off to send_clipboard_protocol — it trims, checks
    // g_last_local_copy, and drops echoes itself. calls: send_clipboard_protocol.
    send_clipboard_protocol(txt);
  }

  close(pipeFd);
}

// function:start_clipboard_watcher_thread — detached thread starter that runs clipboard_watch_loop; calls: std::thread.
static void start_clipboard_watcher_thread() {
  std::thread([](){
    clipboard_watch_loop();
  }).detach();
}

// function:clipboard_send_cashmem_clean — connects to CASHMEM, sends "clean <name>",
// reads the reply, closes. returns true if reply contains "OK cleaned".
// calls: socket, connect, send, recv, close.
static bool clipboard_send_cashmem_clean(const char* name) {
  int sock = socket(AF_UNIX, SOCK_STREAM, 0);
  if (sock < 0) return false;
  struct sockaddr_un addr;
  memset(&addr, 0, sizeof(addr));
  addr.sun_family = AF_UNIX;
  strncpy(addr.sun_path, CASHMEM_SOCK_PATH, sizeof(addr.sun_path) - 1);
  if (connect(sock, (struct sockaddr*)&addr, sizeof(addr)) < 0) {
    close(sock);
    return false;
  }
  std::string cmd = std::string("clean ") + name + "\n";
  send(sock, cmd.c_str(), cmd.size(), 0);
  char reply[128] = {};
  ssize_t n = recv(sock, reply, sizeof(reply) - 1, 0);
  close(sock);
  if (n <= 0) return false;
  reply[n] = '\0';
  return std::string(reply).find("OK cleaned") != std::string::npos;
}

// function:clipboard_watcher_reset — wipes every clipboard-watcher state var back to
// startup default (last_copy empty, in-pos 0, frameId 0) and asks CASHMEM to zero out
// clip_stream + clip_stream_in. called by wifi_controller on device disconnect.
// calls: clipboard_send_cashmem_clean.
extern "C" __attribute__((visibility("default"))) void clipboard_watcher_reset() {
  {
    std::lock_guard<std::mutex> lock(g_last_local_copy_mutex);
    g_last_local_copy.clear();
  }
  g_clipInLastPos = 0;
  g_clipFrameId.store(0);
  bool outOk = clipboard_send_cashmem_clean("clip_stream");
  bool inOk  = clipboard_send_cashmem_clean("clip_stream_in");
  std::string summary = std::string("📋 clipboard_watcher reset — ") +
    "last_copy=cleared, in_pos=0, frameId=0, " +
    "clip_stream=" + (outOk ? "OK" : "FAIL") + ", " +
    "clip_stream_in=" + (inOk ? "OK" : "FAIL");
  push_log(summary.c_str());
}

// function:WatcherStarter constructor — global initializer that starts both
// the local clipboard watcher AND the LocalBlaster command-socket
// listener at process startup. calls: start_clipboard_watcher_thread,
// start_clip_command_listener_thread.
struct WatcherStarter {
  WatcherStarter() {
    start_clipboard_watcher_thread();
    start_clip_command_listener_thread();
  }
};

// global instance to auto-start both threads without touching other files
static WatcherStarter g_watcherStarter;