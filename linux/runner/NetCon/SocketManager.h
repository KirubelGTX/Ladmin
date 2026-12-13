// SocketManager.h
// Unix socket server for netcon. Owns /data/admin/NetCon/pipe.
// Accepts local apps as clients, exposes broadcast() so TCP side can push to all.
// onData callback fires per message received from any local client.
// Path lives under /data/admin so it survives reboots (not /dev tmpfs).
#pragma once
#include <atomic>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

class SocketManager {
public:
    using DataCallback = std::function<void(const std::string&)>;

    explicit SocketManager(const std::string& path);
    ~SocketManager();

    void setOnData(DataCallback cb);
    bool start();
    void stop();
    void broadcast(const std::string& data);

private:
    void acceptLoop();
    void clientLoop(int fd);

    std::string path_;
    int listenFd_ = -1;
    std::atomic<bool> running_{false};
    std::mutex clientsMtx_;
    std::vector<int> clients_;
    DataCallback onData_;
    std::thread acceptThread_;
};