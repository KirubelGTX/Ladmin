// SocketManager.cc
// Implements SocketManager: creates parent dir, binds unix socket, accepts clients,
// spawns a reader thread per client, calls onData_ per incoming message.
// broadcast() writes to every connected local client and drops dead ones.
// Path is /data/admin/NetCon/pipe, chmod 0777 so any local app can connect.
#include "SocketManager.h"
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>
#include <algorithm>
#include <cstring>

// function:SocketManager — stores socket path, no side effects. calls: nothing.
SocketManager::SocketManager(const std::string& path) : path_(path) {}

// function:~SocketManager — stops everything on destruct. calls: stop.
SocketManager::~SocketManager() { stop(); }

// function:setOnData — registers callback for incoming client data. calls: nothing.
void SocketManager::setOnData(DataCallback cb) { onData_ = std::move(cb); }

// function:start — creates parent dir, binds unix socket, chmods 0777, spawns accept thread. calls: mkdir, socket, unlink, bind, listen, chmod, std::thread.
bool SocketManager::start() {
    auto slash = path_.find_last_of('/');
    if (slash != std::string::npos) {
        std::string dir = path_.substr(0, slash);
        mkdir(dir.c_str(), 0777);
    }

    listenFd_ = socket(AF_UNIX, SOCK_STREAM, 0);
    if (listenFd_ < 0) return false;

    unlink(path_.c_str());

    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    std::strncpy(addr.sun_path, path_.c_str(), sizeof(addr.sun_path) - 1);

    if (bind(listenFd_, (sockaddr*)&addr, sizeof(addr)) < 0) return false;
    if (listen(listenFd_, 8) < 0) return false;

    chmod(path_.c_str(), 0777);

    running_ = true;
    acceptThread_ = std::thread(&SocketManager::acceptLoop, this);
    return true;
}

// function:acceptLoop — accepts new clients forever, spawns reader thread per client. calls: accept, std::thread.
void SocketManager::acceptLoop() {
    while (running_) {
        int fd = accept(listenFd_, nullptr, nullptr);
        if (fd < 0) continue;
        {
            std::lock_guard<std::mutex> lk(clientsMtx_);
            clients_.push_back(fd);
        }
        std::thread(&SocketManager::clientLoop, this, fd).detach();
    }
}

// function:clientLoop — reads from one client, calls onData_, removes on exit. calls: recv, onData_, close, erase.
void SocketManager::clientLoop(int fd) {
    char buf[4096];
    while (running_) {
        ssize_t n = recv(fd, buf, sizeof(buf), 0);
        if (n <= 0) break;
        if (onData_) onData_(std::string(buf, n));
    }
    close(fd);
    std::lock_guard<std::mutex> lk(clientsMtx_);
    clients_.erase(std::remove(clients_.begin(), clients_.end(), fd),
                   clients_.end());
}

// function:broadcast — sends data to every connected client, drops dead ones. calls: send, close, erase.
void SocketManager::broadcast(const std::string& data) {
    std::lock_guard<std::mutex> lk(clientsMtx_);
    std::vector<int> dead;
    for (int fd : clients_) {
        ssize_t n = send(fd, data.data(), data.size(), MSG_NOSIGNAL);
        if (n <= 0) dead.push_back(fd);
    }
    for (int fd : dead) {
        close(fd);
        clients_.erase(std::remove(clients_.begin(), clients_.end(), fd),
                       clients_.end());
    }
}

// function:stop — closes listen fd + all clients, joins accept thread, unlinks path. calls: close, join, unlink.
void SocketManager::stop() {
    running_ = false;
    if (listenFd_ >= 0) { close(listenFd_); listenFd_ = -1; }
    {
        std::lock_guard<std::mutex> lk(clientsMtx_);
        for (int fd : clients_) close(fd);
        clients_.clear();
    }
    if (acceptThread_.joinable()) acceptThread_.join();
    unlink(path_.c_str());
}