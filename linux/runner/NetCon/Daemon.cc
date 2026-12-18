// Daemon.cc
// Implements Daemon: window scheduler picks a random ping per 2s window,
// tries TCP connect to peer; success → CONNECTED, fail → LISTENING.
// Accept thread and reader thread run detached and self-exit on state change.
// Unix socket lives at /data/admin/NetCon/pipe via SocketManager.
#include "Daemon.h"
#include <arpa/inet.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <fcntl.h>
#include <poll.h>
#include <unistd.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <chrono>
#include <ctime>
#include <random>

#define NETCON_DIR   "/data/admin/NetCon"
#define PIPE_PATH    "/data/admin/NetCon/pipe"

// function:windowSeconds — reads NETCON_WINDOW_SEC env override (min 1s), defaults to 2s. calls: getenv, atol.
static long windowSeconds() {
    const char* e = getenv("NETCON_WINDOW_SEC");
    if (e) { long v = atol(e); return v < 1 ? 1 : v; }
    return 2;
}

// function:Daemon — stores config, no side effects. calls: nothing.
Daemon::Daemon(const Config& cfg) : cfg_(cfg) {}

// function:~Daemon — stops loop and cleans fds. calls: stop.
Daemon::~Daemon() { stop(); }

// function:resolvePeerIp — runs tailscale status, greps peerHost line, takes first token as IP. calls: popen, fgets, pclose.
std::string Daemon::resolvePeerIp() {
    if (cfg_.peerHost.empty()) return "";
    if (cfg_.peerHost == "localhost" || cfg_.peerHost == "127.0.0.1") return "127.0.0.1";
    
#ifdef __ANDROID__
    std::string cmd = "/data/admin/NetCon/bin/tailscale --socket=/data/admin/NetCon/tailscaled.sock ip -4 " + cfg_.peerHost + " 2>/dev/null";
#else
    std::string cmd = "tailscale ip -4 " + cfg_.peerHost + " 2>/dev/null";
#endif
    FILE* p = popen(cmd.c_str(), "r");
    if (!p) return "";
    char buf[128];
    std::string ip;
    if (fgets(buf, sizeof(buf), p)) {
        ip = buf;
        while (!ip.empty() && (ip.back() == '\n' || ip.back() == '\r' || ip.back() == ' ')) ip.pop_back();
    }
    pclose(p);
    return ip;
}

// function:tryConnectPeer — resolves peer IP, opens TCP, connects with 2s timeout. returns fd or -1. calls: resolvePeerIp, socket, setsockopt, connect.
int Daemon::tryConnectPeer() {
    std::string ip = resolvePeerIp();
    if (ip.empty()) return -1;

    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;

    // Set to non-blocking for the connect
    int flags = fcntl(fd, F_GETFL, 0);
    fcntl(fd, F_SETFL, flags | O_NONBLOCK);

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(cfg_.port);
    if (inet_pton(AF_INET, ip.c_str(), &addr.sin_addr) != 1) { close(fd); return -1; }

    int res = connect(fd, (sockaddr*)&addr, sizeof(addr));
    if (res < 0 && errno != EINPROGRESS) {
        close(fd);
        return -1;
    }

    // 2-second timeout using poll
    struct pollfd pfd;
    pfd.fd = fd;
    pfd.events = POLLOUT;
    res = poll(&pfd, 1, 2000); // 2000ms = 2 seconds

    if (res <= 0) {
        close(fd); // timed out or error
        return -1;
    }

    // Check if connect actually succeeded
    int err = 0;
    socklen_t len = sizeof(err);
    getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &len);
    if (err != 0) {
        close(fd);
        return -1;
    }

    // Set back to blocking for the rest of the TCP lifecycle
    fcntl(fd, F_SETFL, flags);
    return fd;
}

// function:createListenSocket — creates listening TCP socket on cfg_.port. returns fd or -1. calls: socket, setsockopt, bind, listen.
int Daemon::createListenSocket() {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;

    int yes = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(cfg_.port);
    addr.sin_addr.s_addr = INADDR_ANY;

    if (bind(fd, (sockaddr*)&addr, sizeof(addr)) < 0) { close(fd); return -1; }
    if (listen(fd, 4) < 0) { close(fd); return -1; }
    return fd;
}

// function:transitionToConnected — mutex-guarded: closes listen fd if any, sets state CONNECTED, stores tcp fd, spawns reader thread + the matching heartbeat role. calls: close, std::thread.
void Daemon::transitionToConnected(int fd, bool isClientRole) {
    std::lock_guard<std::mutex> lk(fdMutex_);
    if (state_.load() == State::CONNECTED) { close(fd); return; }
    if (listenFd_ >= 0) { close(listenFd_); listenFd_ = -1; }
    state_ = State::CONNECTED;
    tcpFd_ = fd;
    fprintf(stderr, "[netcon] → CONNECTED\n");
    std::thread(&Daemon::tcpReaderLoop, this, fd).detach();

    heartbeatRunning_ = true;
    lastPongTime_ = 0;
    if (isClientRole) {
        std::thread(&Daemon::heartbeatClientLoop, this).detach();
    } else {
        std::thread(&Daemon::heartbeatServerListenLoop, this).detach();
    }
}

// function:transitionToIdle — mutex-guarded: closes both fds, sets state IDLE, stops heartbeat. calls: close, stopHeartbeat.
void Daemon::transitionToIdle() {
    stopHeartbeat();
    std::lock_guard<std::mutex> lk(fdMutex_);
    if (tcpFd_ >= 0) { close(tcpFd_); tcpFd_ = -1; }
    if (listenFd_ >= 0) { close(listenFd_); listenFd_ = -1; }
    if (state_.exchange(State::IDLE) != State::IDLE) {
        fprintf(stderr, "[netcon] → IDLE\n");
    }
}

// function:acceptLoop — blocks on accept() while LISTENING, transitions to CONNECTED on success, exits when state changes. calls: accept, transitionToConnected.
void Daemon::acceptLoop() {
    while (running_.load()) {
        int lfd;
        {
            std::lock_guard<std::mutex> lk(fdMutex_);
            if (state_.load() != State::LISTENING) return;
            lfd = listenFd_;
        }
        if (lfd < 0) return;

        int fd = accept(lfd, nullptr, nullptr);
        if (fd < 0) return;  // listen fd closed by ping or shutdown
        transitionToConnected(fd, false); // accepted inbound → server role
        return;  // one connection only, thread exits
    }
}

// function:tcpReaderLoop — recv from tcp peer, broadcast to all local unix clients. on close, transition to IDLE. calls: recv, manager_->broadcast, transitionToIdle.
void Daemon::tcpReaderLoop(int fd) {
    char buf[4096];
    while (running_.load()) {
        ssize_t n = recv(fd, buf, sizeof(buf), 0);
        if (n <= 0) break;
        if (manager_) manager_->broadcast(std::string(buf, n));
    }
    fprintf(stderr, "[netcon] link dropped → going back to server\n");
    transitionToIdle();
    transitionToListening(); // immediately become a server again for the next connection
}

// function:pingAttemptThread — runs tryConnectPeer() off the window-scheduler
// thread so a slow/stuck connect attempt never eats the 2s window. guarded by
// pingInFlight_ so only one attempt runs at a time; clears the flag when done
// whatever the outcome. calls: tryConnectPeer, transitionToConnected, transitionToListening.
void Daemon::pingAttemptThread() {
    int fd = tryConnectPeer();
    if (fd >= 0) {
        transitionToConnected(fd, true); // our own outbound connect → client role
    } else {
        transitionToListening();
    }
    pingInFlight_ = false;
}

// function:stopHeartbeat — signals heartbeat threads to exit and closes their fds. calls: close.
void Daemon::stopHeartbeat() {
    heartbeatRunning_ = false;
    int hfd = heartbeatFd_.exchange(-1);
    if (hfd >= 0) close(hfd);
    int hlfd = heartbeatListenFd_.exchange(-1);
    if (hlfd >= 0) close(hlfd);
}

// function:heartbeatClientLoop — client role: connects to peer's heartbeatPort,
// sends "ping\n" every heartbeatIntervalSec_, expects "pong\n" within
// heartbeatTimeoutSec_. on failure to connect or timeout, drops the data link
// too and goes back to pinging. calls: resolvePeerIp, socket, connect, send, recv,
// transitionToIdle, transitionToListening.
void Daemon::heartbeatClientLoop() {
    std::string ip = resolvePeerIp();
    if (ip.empty()) { transitionToIdle(); transitionToListening(); return; }

    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) { transitionToIdle(); transitionToListening(); return; }

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(cfg_.heartbeatPort);
    if (inet_pton(AF_INET, ip.c_str(), &addr.sin_addr) != 1) {
        close(fd);
        transitionToIdle();
        transitionToListening();
        return;
    }
    if (connect(fd, (sockaddr*)&addr, sizeof(addr)) < 0) {
        close(fd);
        transitionToIdle();
        transitionToListening();
        return;
    }
    heartbeatFd_ = fd;
    lastPongTime_ = (long)time(nullptr);

    // reader sub-thread: fills lastPongTime_ whenever "pong" arrives
    std::thread([this, fd]() {
        char buf[64];
        while (heartbeatRunning_.load()) {
            ssize_t n = recv(fd, buf, sizeof(buf), 0);
            if (n <= 0) break;
            lastPongTime_ = (long)time(nullptr);
        }
    }).detach();

    while (heartbeatRunning_.load() && state_.load() == State::CONNECTED) {
        const char* msg = "ping\n";
        if (send(fd, msg, strlen(msg), MSG_NOSIGNAL) < 0) break;
        std::this_thread::sleep_for(std::chrono::seconds(heartbeatIntervalSec_));
        long since = (long)time(nullptr) - lastPongTime_.load();
        if (since > heartbeatTimeoutSec_) {
            fprintf(stderr, "[netcon] heartbeat timeout — peer unreachable\n");
            break;
        }
    }

    stopHeartbeat();
    if (state_.load() == State::CONNECTED) {
        transitionToIdle();
        transitionToListening();
    }
}

// function:heartbeatServerListenLoop — server role: opens heartbeatPort, accepts
// one connection, hands off to heartbeatServerConnLoop. calls: socket, bind, listen,
// accept, close.
void Daemon::heartbeatServerListenLoop() {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) { transitionToIdle(); transitionToListening(); return; }

    int yes = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(cfg_.heartbeatPort);
    addr.sin_addr.s_addr = INADDR_ANY;

    if (bind(fd, (sockaddr*)&addr, sizeof(addr)) < 0 || listen(fd, 1) < 0) {
        close(fd);
        transitionToIdle();
        transitionToListening();
        return;
    }
    heartbeatListenFd_ = fd;

    int connFd = accept(fd, nullptr, nullptr);
    if (connFd < 0) return; // listen fd closed by stopHeartbeat
    heartbeatFd_ = connFd;
    heartbeatServerConnLoop(connFd);
}

// function:heartbeatServerConnLoop — server role: reads "ping\n" lines, replies
// "pong\n" each time. on disconnect, drops the data link too and goes back to
// pinging. calls: recv, send, transitionToIdle, transitionToListening.
void Daemon::heartbeatServerConnLoop(int fd) {
    char buf[64];
    while (heartbeatRunning_.load()) {
        ssize_t n = recv(fd, buf, sizeof(buf), 0);
        if (n <= 0) break;
        const char* pong = "pong\n";
        send(fd, pong, strlen(pong), MSG_NOSIGNAL);
    }
    stopHeartbeat();
    if (state_.load() == State::CONNECTED) {
        fprintf(stderr, "[netcon] heartbeat link dropped — peer unreachable\n");
        transitionToIdle();
        transitionToListening();
    }
}

// function:onLocalData — forwards data from a local unix client over TCP peer. drops if no active link. calls: send.
void Daemon::onLocalData(const std::string& data) {
    int fd = tcpFd_.load();
    if (fd >= 0) send(fd, data.data(), data.size(), MSG_NOSIGNAL);
}

// function:start — creates dir, boots SocketManager on pipe path, wires local-data callback. calls: mkdir, std::make_unique, SocketManager::setOnData, SocketManager::start.
void Daemon::start() {
    mkdir("/data/admin", 0777);
    mkdir(NETCON_DIR, 0777);
    manager_ = std::make_unique<SocketManager>(PIPE_PATH);
    manager_->setOnData([this](const std::string& d) { onLocalData(d); });
    manager_->start();
    running_ = true;

    // start as a server, let the 2s window handle the first ping
    transitionToListening();

    std::thread(&Daemon::commandListenLoop, this).detach();
}

// function:transitionToListening — safely opens the TCP listen socket and starts the accept thread if not already connected. calls: createListenSocket, std::thread.
void Daemon::transitionToListening() {
    std::lock_guard<std::mutex> lk(fdMutex_);
    if (state_.load() == State::CONNECTED) return;
    if (listenFd_ < 0) {
        int lfd = createListenSocket();
        if (lfd >= 0) {
            listenFd_ = lfd;
            state_ = State::LISTENING;
            fprintf(stderr, "[netcon] → LISTENING (server)\n");
            std::thread(&Daemon::acceptLoop, this).detach();
        } else {
            fprintf(stderr, "[netcon] ERROR: failed to bind to port %d (already in use?)\n", cfg_.port);
        }
    }
}

// function:commandListenLoop — listens on /data/admin/NetCon/command, replies to "INFO" with state. calls: socket, bind, accept, send.
void Daemon::commandListenLoop() {
    std::string cmdPath = "/data/admin/NetCon/command";
    unlink(cmdPath.c_str());
    int srv = socket(AF_UNIX, SOCK_STREAM, 0);
    if (srv < 0) return;

    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    strncpy(addr.sun_path, cmdPath.c_str(), sizeof(addr.sun_path) - 1);
    
    if (bind(srv, (sockaddr*)&addr, sizeof(addr)) == 0) {
        chmod(cmdPath.c_str(), 0777);
        listen(srv, 8);
        while (running_.load()) {
            int cli = accept(srv, nullptr, nullptr);
            if (cli < 0) continue;
            char buf[128] = {0};
            recv(cli, buf, sizeof(buf) - 1, 0);
            if (std::string(buf).find("INFO") != std::string::npos) {
                const char* stateStr = "PINGING";
                State s = state_.load();
                if (s == State::LISTENING) stateStr = "SERVER (LISTENING)";
                else if (s == State::CONNECTED) stateStr = "CLIENT (CONNECTED)";
                
                int conns = (s == State::CONNECTED) ? 1 : 0;
                long nextTime = nextPingTime_.load();
                
                char reply[256];
                if (s == State::CONNECTED) {
                    snprintf(reply, sizeof(reply), "Role: %s | Connections: %d | Next ping: SKIPPED (link alive)\n", stateStr, conns);
                } else if (nextTime > 0) {
                    struct tm tm_buf;
                    localtime_r(&nextTime, &tm_buf);
                    char timeStr[32];
                    strftime(timeStr, sizeof(timeStr), "%H:%M:%S", &tm_buf);
                    snprintf(reply, sizeof(reply), "Role: %s | Connections: %d | Next ping at: %s\n", stateStr, conns, timeStr);
                } else {
                    snprintf(reply, sizeof(reply), "Role: %s | Connections: %d | Next ping: picking window...\n", stateStr, conns);
                }
                send(cli, reply, strlen(reply), 0);
            }
            close(cli);
        }
    }
    close(srv);
}

// function:run — window scheduler loop. per 2s clock window: pick random ping instant, try connect, adjust state, sleep to window end. calls: tryConnectPeer, createListenSocket, transitionToConnected, acceptLoop.
void Daemon::run() {
    using clock = std::chrono::steady_clock;
    auto boot = clock::now();
    long lastWindow = -1;
    clock::time_point pingAt;
    std::mt19937 rng(std::random_device{}());

    while (running_.load()) {
        auto now = clock::now();
        long ws = windowSeconds();
        long window = std::chrono::duration_cast<std::chrono::seconds>(now - boot).count() / ws;
        auto windowStart = boot + std::chrono::seconds(window * ws);
        auto windowEnd   = windowStart + std::chrono::seconds(ws);

        // if already connected to peer → skip ping until link drops
        if (state_.load() == State::CONNECTED) {
            while (running_.load() && clock::now() < windowEnd) {
                std::this_thread::sleep_for(std::chrono::seconds(1));
            }
            continue;
        }

        // pick random ping time inside this window, once per window
        if (window != lastWindow) {
            lastWindow = window;
            std::uniform_int_distribution<long> dist(0, ws - 1);
            pingAt = windowStart + std::chrono::seconds(dist(rng));
            // convert to epoch seconds for the INFO socket
            auto epoch = std::chrono::system_clock::now() + std::chrono::duration_cast<std::chrono::system_clock::duration>(pingAt - clock::now());
            nextPingTime_ = std::chrono::system_clock::to_time_t(epoch);
        }

        // sleep to ping time (or window end if already past)
        auto target = (pingAt < windowEnd) ? pingAt : windowEnd;
        while (running_.load() && clock::now() < target) {
            std::this_thread::sleep_for(std::chrono::seconds(1));
        }
        if (!running_.load()) break;
        if (clock::now() >= windowEnd) continue;

        // re-check state — accept thread might have won the race while sleeping
        if (state_.load() == State::CONNECTED) continue;

        // ALARM FIRED: temporarily stop being a server
        {
            std::lock_guard<std::mutex> lk(fdMutex_);
            if (listenFd_ >= 0) {
                close(listenFd_);
                listenFd_ = -1;
            }
            state_ = State::IDLE;
        }

        // fire the ping attempt off-thread so it never eats the window; skip
        // if a previous attempt is still in flight (guard against overlap)
        bool expected = false;
        if (pingInFlight_.compare_exchange_strong(expected, true)) {
            std::thread(&Daemon::pingAttemptThread, this).detach();
        } else {
            // previous attempt still running → go back to being a server for now
            transitionToListening();
        }

        // wait until the end of this window so we don't spam the ping
        while (running_.load() && clock::now() < windowEnd) {
            std::this_thread::sleep_for(std::chrono::seconds(1));
        }
    }
}

// function:stop — flips running flag, stops SocketManager, closes fds. calls: SocketManager::stop, close.
void Daemon::stop() {
    if (!running_.exchange(false)) return;
    if (manager_) manager_->stop();
    std::lock_guard<std::mutex> lk(fdMutex_);
    if (tcpFd_ >= 0) { close(tcpFd_); tcpFd_ = -1; }
    if (listenFd_ >= 0) { close(listenFd_); listenFd_ = -1; }
}