// Daemon.h
// netcon daemon: TCP link with peer over tailscale + unix socket for local apps.
// States: IDLE (nothing), LISTENING (accept thread running), CONNECTED (tcp link live).
// Every 5-min clock-locked window picks one random instant to "ping" peer via TCP connect.
//   - connect ok  → become client, use that socket
//   - connect fail → become server (start listening)
// Once CONNECTED, skip pinging until link drops.
// Bidirectional: local unix client data → TCP peer, TCP peer data → all local unix clients.
#pragma once
#include "Config.h"
#include "SocketManager.h"
#include <atomic>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

class Daemon {
public:
    enum class State { IDLE, LISTENING, CONNECTED };

    explicit Daemon(const Config& cfg);
    ~Daemon();
    void start();
    void run();
    void stop();

private:
    Config cfg_;
    std::atomic<bool> running_{false};
    std::atomic<State> state_{State::IDLE};
    std::atomic<int> tcpFd_{-1};
    int listenFd_ = -1;
    std::mutex fdMutex_;
    std::unique_ptr<SocketManager> manager_;

    std::string resolvePeerIp();
    int tryConnectPeer();
    int createListenSocket();
    void acceptLoop();
    void tcpReaderLoop(int fd);
    void transitionToConnected(int fd, bool isClientRole);
    void transitionToIdle();
    void transitionToListening();
    void onLocalData(const std::string& data);
    void commandListenLoop();
    void pingAttemptThread();
    std::atomic<long> nextPingTime_{0};
    std::atomic<bool> pingInFlight_{false};

    // heartbeat (separate socket from the data link) — client role sends
    // "ping\n" every heartbeatIntervalSec_ and expects "pong\n" back within
    // heartbeatTimeoutSec_; server role accepts and replies to pings.
    // on timeout/disconnect, drops the DATA link too and goes back to pinging.
    void heartbeatClientLoop();
    void heartbeatServerListenLoop();
    void heartbeatServerConnLoop(int fd);
    void stopHeartbeat();
    std::atomic<int> heartbeatFd_{-1};
    std::atomic<int> heartbeatListenFd_{-1};
    std::atomic<bool> heartbeatRunning_{false};
    std::atomic<long> lastPongTime_{0};
    static constexpr int heartbeatIntervalSec_ = 2;
    static constexpr int heartbeatTimeoutSec_ = 6;
};