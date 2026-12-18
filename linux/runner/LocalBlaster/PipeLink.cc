// PipeLink.cc — wire over the NetCon pipe socket: each typed packet travels as [type][len hi][len lo][data],
// and the link reconnects forever (3s sleeps) when the pipe file is missing or the connection drops.
#include <errno.h>
#include <string.h>
#include <unistd.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/stat.h>
#include <atomic>
#include <mutex>
#include <thread>
#include <vector>
#include "PipeLink.h"
#include "Config.h"
#include "Globals.h"
#include "ModeState.h"
#include "UsbLink.h"
#include "Listener.h"
#include "SendAll.h"

static std::atomic<int> g_pipeFd(-1);   // connected pipe fd, -1 = no link
static std::mutex g_pipeSendMutex;      // keeps frames from different threads from mixing
static std::vector<uint8_t> g_pipeRx;   // received bytes not parsed yet (listener thread only)
static size_t g_pipeRxOff = 0;          // where the unparsed bytes start inside g_pipeRx

// function:pipe_try_connect — one attempt: connects a unix stream socket to the NetCon pipe, returns fd or -1. calls: socket, connect.
static int pipe_try_connect() {
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return -1;

    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    strncpy(addr.sun_path, NETCON_PIPE_PATH, sizeof(addr.sun_path) - 1);

    if (connect(fd, (struct sockaddr*)&addr, sizeof(addr)) < 0) {
        close(fd);
        return -1;
    }
    return fd;
}

// function:pipe_connect_forever — waits for the pipe file, connects, sleeps 3s after every failure, stops only if the listener is told to stop. calls: stat, pipe_try_connect, sleep.
static void pipe_connect_forever() {
    while (sniffThreadShouldRun) {
        struct stat st;
        if (stat(NETCON_PIPE_PATH, &st) == 0) {
            int fd = pipe_try_connect();
            if (fd >= 0) {
                g_pipeRx.clear();
                g_pipeRxOff = 0;
                std::lock_guard<std::mutex> lk(g_pipeSendMutex);
                g_pipeFd = fd;
                return;
            }
        }
        sleep(PIPE_RETRY_SECONDS);
    }
}

// function:pipe_drop — closes the current pipe fd under the send lock and marks the link as gone. calls: close.
static void pipe_drop() {
    std::lock_guard<std::mutex> lk(g_pipeSendMutex);
    int fd = g_pipeFd.exchange(-1);
    if (fd >= 0) close(fd);
}

// function:pipe_take_frame — pops one full frame from the buffer into type/buf, returns payload length, 0 if not complete yet, -1 if the length is bad. calls: memcpy.
static int pipe_take_frame(uint8_t* type, void* buf, size_t cap) {
    size_t avail = g_pipeRx.size() - g_pipeRxOff;
    if (avail < 3) return 0;

    const uint8_t* p = g_pipeRx.data() + g_pipeRxOff;
    size_t len = ((size_t)p[1] << 8) | p[2];
    if (len > cap) return -1;
    if (avail < 3 + len) return 0;

    *type = p[0];
    memcpy(buf, p + 3, len);
    g_pipeRxOff += 3 + len;
    if (g_pipeRxOff == g_pipeRx.size()) {
        g_pipeRx.clear();
        g_pipeRxOff = 0;
    }
    return (int)len;
}

// function:pipe_send — wraps one typed packet as [type][len hi][len lo][data] and writes it to the pipe, -1 if there is no link. calls: send_all.
int pipe_send(uint8_t type, const void* data, size_t len) {
    if (len > 65535) return -1;

    std::vector<uint8_t> frame(3 + len);
    frame[0] = type;
    frame[1] = (len >> 8) & 0xFF;
    frame[2] = len & 0xFF;
    memcpy(frame.data() + 3, data, len);

    std::lock_guard<std::mutex> lk(g_pipeSendMutex);
    int fd = g_pipeFd.load();
    if (fd < 0) return -1;
    return send_all(fd, frame.data(), frame.size(), MSG_NOSIGNAL) ? 0 : -1;
}

// function:pipe_recv — returns one typed packet from the pipe (USB-style), reconnects forever if the link is gone, returns 0 if nothing arrived within 100ms. calls: pipe_connect_forever, pipe_take_frame, pipe_drop, poll, recv.
int pipe_recv(uint8_t* type, void* buf, size_t cap) {
    if (g_pipeFd.load() < 0) {
        pipe_connect_forever();
        if (g_pipeFd.load() < 0) return 0;
    }

    int n = pipe_take_frame(type, buf, cap);
    if (n < 0) { pipe_drop(); return 0; } // bad length = stream out of sync, reconnect
    if (n > 0) return n;

    struct pollfd pfd;
    pfd.fd = g_pipeFd.load();
    pfd.events = POLLIN;
    pfd.revents = 0;
    if (poll(&pfd, 1, 100) <= 0) return 0;

    uint8_t tmp[16384];
    ssize_t r = recv(pfd.fd, tmp, sizeof(tmp), 0);
    if (r < 0 && errno == EINTR) return 0;
    if (r <= 0) { pipe_drop(); return 0; } // pipe closed or broken, reconnect

    if (g_pipeRxOff >= 65536) {
        g_pipeRx.erase(g_pipeRx.begin(), g_pipeRx.begin() + g_pipeRxOff);
        g_pipeRxOff = 0;
    }
    g_pipeRx.insert(g_pipeRx.end(), tmp, tmp + r);

    n = pipe_take_frame(type, buf, cap);
    if (n < 0) { pipe_drop(); return 0; }
    return n;
}

// function:pipe_link_connected — returns true if the NetCon pipe fd is live. calls: nothing.
bool pipe_link_connected() {
    return g_pipeFd.load() >= 0;
}

// function:pipe_link_stop — closes the NetCon pipe fd so nothing stays open and unread. calls: pipe_drop.
void pipe_link_stop() {
    pipe_drop();
}

// function:pipe_link_start — plugs the pipe wire into the USB send/recv slots, sets BLASTING and starts the listener thread. calls: std::thread.
void pipe_link_start() {
    g_usbc_send_fn = pipe_send;
    g_usbc_recv_fn = pipe_recv;
    g_linkMode = LINK_USB;
    mode = BLASTING;
    sniffThreadShouldRun = true;
    sniffThread = std::thread(blast_listener_thread);
}
