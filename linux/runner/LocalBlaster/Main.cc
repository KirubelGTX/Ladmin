// Main.cc — daemon entry: makes the socket dir + both listening sockets, starts the background threads,
// then runs the main select() loop over listen sockets and every connected client fd.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <string>
#include <thread>
#include <mutex>
#include "Config.h"
#include "Globals.h"
#include "PcapLink.h"
#include "CashMem.h"
#include "StreamSend.h"
#include "StreamRecv.h"
#include "Watchdog.h"
#include "PipeLink.h"
#include "Commands.h"

// function:make_socket_dir — creates /data/admin and the LocalBlaster folder one level at a time, ignores EEXIST, chmods both to 0777. calls: mkdir, chmod.
int make_socket_dir() {
    if (mkdir("/data/admin", 0700) == -1 && errno != EEXIST) {
        return -1;
    }
    chmod("/data/admin", 0777);
    if (mkdir(SOCKET_DIR, 0700) == -1 && errno != EEXIST) {
        return -1;
    }
    chmod(SOCKET_DIR, 0777);
    return 0;
}

// function:create_listen_socket — creates, binds and listens on a unix socket at path, removing any stale socket file first. calls: socket, unlink, bind, listen.
int create_listen_socket(const char* path) {
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd == -1) {
        return -1;
    }

    unlink(path); // clear stale socket file from a previous run, ignore errors

    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    strncpy(addr.sun_path, path, sizeof(addr.sun_path) - 1);

    if (bind(fd, (struct sockaddr*)&addr, sizeof(addr)) == -1) {
        close(fd);
        return -1;
    }

    chmod(path, 0777); // open access so any process can reach the socket file

    if (listen(fd, 16) == -1) {
        close(fd);
        return -1;
    }

    return fd;
}

// function:main — creates the socket dir + both listening sockets, starts the workers, then runs the select() loop handling new clients, command lines and message payloads. calls: make_socket_dir, create_listen_socket, check_auto_file, handle_command_data, handle_message_data.
int main() {
    if (make_socket_dir() != 0) return 1;

    mkdir(TRANSFER_DIR, 0777);
    chmod(TRANSFER_DIR, 0777);

    int commandListenFd = create_listen_socket(COMMAND_SOCKET_PATH);
    if (commandListenFd == -1) return 1;

    int messageListenFd = create_listen_socket(MESSAGE_SOCKET_PATH);
    if (messageListenFd == -1) {
        close(commandListenFd);
        return 1;
    }

    pipe_link_start(); // wire = NetCon pipe, retries forever 🔌
    std::thread(cashmem_keeper_loop).detach(); // persistent CASHMEM map + remap-on-death thread 🗺️
    std::thread(ft_watchdog_thread_func).detach(); // 10s idle watchdog, runs forever ⏱️

    // start async sender + receiver workers 🚀
    g_sendJobRunning = true;
    g_sendWorkerThread = std::thread(handle_stream_send_worker_thread);
    g_writeJobRunning = true;
    g_writeWorkerThread = std::thread(stream_writer_thread);

    while (true) {
        fd_set readfds;
        FD_ZERO(&readfds);
        FD_SET(commandListenFd, &readfds);
        FD_SET(messageListenFd, &readfds);
        int maxFd = commandListenFd > messageListenFd ? commandListenFd : messageListenFd;

        {
            std::lock_guard<std::mutex> lock(clientsMutex);
            for (auto& c : clients) {
                FD_SET(c.fd, &readfds);
                if (c.fd > maxFd) maxFd = c.fd;
            }
        }

        int ready = select(maxFd + 1, &readfds, nullptr, nullptr, nullptr);
        if (ready == -1) {
            if (errno == EINTR) continue;
            break;
        }

        // new connection on command listen socket
        if (FD_ISSET(commandListenFd, &readfds)) {
            int newFd = accept(commandListenFd, nullptr, nullptr);
            if (newFd != -1) {
                std::lock_guard<std::mutex> lock(clientsMutex);
                clients.push_back({newFd, true});
            }
        }

        // new connection on message listen socket
        if (FD_ISSET(messageListenFd, &readfds)) {
            int newFd = accept(messageListenFd, nullptr, nullptr);
            if (newFd != -1) {
                std::lock_guard<std::mutex> lock(clientsMutex);
                clients.push_back({newFd, false});
            }
        }

        // walk existing clients, handle data or disconnect
        for (size_t i = 0; i < clients.size(); ) {
            int fd = clients[i].fd;
            if (!FD_ISSET(fd, &readfds)) { i++; continue; }

            char buf[1100];
            ssize_t n = recv(fd, buf, sizeof(buf) - 1, 0);

            if (n <= 0) {
                // 0 = clean disconnect, <0 = error — either way, kernel is
                // telling us this client is gone. Close and drop it.
                close(fd);
                std::lock_guard<std::mutex> lock(clientsMutex);
                clients.erase(clients.begin() + i);
                continue;
            }

            buf[n] = '\0';

            if (clients[i].isCommand) {
                // command socket: accumulate into per-client buffer, split on newlines so
                // multiple STREAM_SEND commands arriving in one recv() are all handled 🔥
                clients[i].pendingBuf.append(buf, n);
                if (clients[i].pendingBuf.size() > 65536) {
                    clients[i].pendingBuf.clear();
                } else {
                    size_t linePos;
                    while ((linePos = clients[i].pendingBuf.find('\n')) != std::string::npos) {
                        std::string line = clients[i].pendingBuf.substr(0, linePos);
                        clients[i].pendingBuf.erase(0, linePos + 1);
                        while (!line.empty() && line.back() == '\r') line.pop_back();
                        if (!line.empty()) {
                            handle_command_data(fd, line);
                        }
                    }
                }
            } else {
                // message socket: single payload per recv, trim newline as before
                while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == '\r')) {
                    buf[--n] = '\0';
                }
                handle_message_data(fd, buf, (size_t)n);
            }
            i++;
        }
    }

    if (pcapHandle) pcap_close(pcapHandle);
    for (auto& c : clients) close(c.fd);
    close(commandListenFd);
    close(messageListenFd);

    // stop async workers cleanly 🛑
    {
        std::lock_guard<std::mutex> lk(g_sendJobMutex);
        g_sendJobRunning = false;
        g_sendJobCv.notify_all();
    }
    if (g_sendWorkerThread.joinable()) g_sendWorkerThread.join();
    {
        std::lock_guard<std::mutex> lk(g_writeJobMutex);
        g_writeJobRunning = false;
        g_writeJobCv.notify_all();
    }
    if (g_writeWorkerThread.joinable()) g_writeWorkerThread.join();
    return 0;
}
