// SocketManager.cc — single unix socket manager for Ladmin PC side.
// Create() is the only public entry point: spins up /data/admin/mainsocket
// on a detached background thread (non-blocking) and loops forever
// accepting clients. Currently only understands "TEST" -> replies
// "test successful" to every connected client. Pure C++ only, no
// Flutter, no Dart. 🧠

#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/stat.h>
#include <vector>
#include <string>
#include <thread>
#include <mutex>

#define SOCKET_DIR "/data/admin"
#define SOCKET_PATH "/data/admin/mainsocket"

// Status — "dead" until Create() finishes setup, then "live". Checked at
// the top of Create() so calling it twice is a safe no-op the second time.
static std::string Status = "dead";

static std::vector<int> Clients;
static std::mutex ClientsMutex; // protects Clients, touched by loop thread only for now

// forward declaration from wifi_controller.cc 🔗
extern "C" const char* start_auto_connect_loop();


// function:MakeSocketDir — creates /data/admin if it doesn't exist yet, ignores EEXIST, chmods it to 777 so any process can reach the socket file.
static int MakeSocketDir() {
    if (mkdir(SOCKET_DIR, 0700) == -1 && errno != EEXIST) {
        fprintf(stderr, "SocketManager: mkdir %s failed: %s\n", SOCKET_DIR, strerror(errno));
        return -1;
    }
    chmod(SOCKET_DIR, 0777);
    return 0;
}

// function:CreateListenSocket — creates, binds, and listens on a unix domain socket at SOCKET_PATH. deletes any stale socket file left over from a previous run first. chmods it to 777.
static int CreateListenSocket() {
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd == -1) {
        fprintf(stderr, "SocketManager: socket() failed: %s\n", strerror(errno));
        return -1;
    }

    unlink(SOCKET_PATH); // delete if it already exists, ignore errors if it didn't

    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    strncpy(addr.sun_path, SOCKET_PATH, sizeof(addr.sun_path) - 1);

    if (bind(fd, (struct sockaddr*)&addr, sizeof(addr)) == -1) {
        fprintf(stderr, "SocketManager: bind() failed: %s\n", strerror(errno));
        close(fd);
        return -1;
    }

    chmod(SOCKET_PATH, 0777);

    if (listen(fd, 16) == -1) {
        fprintf(stderr, "SocketManager: listen() failed: %s\n", strerror(errno));
        close(fd);
        return -1;
    }

    return fd;
}

// function:SendToClient — writes a string reply to one client fd.
static void SendToClient(int fd, const std::string& msg) {
    send(fd, msg.c_str(), msg.size(), MSG_NOSIGNAL);
}

// function:HandleClientData — filters one incoming message. only "TEST" is understood right now: replies "test successful" to every connected client.
static void HandleClientData(const std::string& data) {
    // caller (ListenLoop) already holds ClientsMutex — do NOT lock again here
    if (data == "TEST") {
        for (int fd : Clients) {
            SendToClient(fd, "test successful\n");
        }
    } else if (data == "START_WIFI_SCAN") {
        for (int fd : Clients) {
            SendToClient(fd, "disabled\n");
        }
    } else {
        for (int fd : Clients) {
            SendToClient(fd, "unknown command\n");
        }
    }
}

// function:ListenLoop — runs forever on the detached thread: select() over the listen socket and every connected client, accepts new clients, reads incoming data, hands it to HandleClientData, drops clients that disconnect.
static void ListenLoop(int listenFd) {
    while (true) {
        fd_set readfds;
        FD_ZERO(&readfds);
        FD_SET(listenFd, &readfds);
        int maxFd = listenFd;

        {
            std::lock_guard<std::mutex> lock(ClientsMutex);
            for (int fd : Clients) {
                FD_SET(fd, &readfds);
                if (fd > maxFd) maxFd = fd;
            }
        }

        int ready = select(maxFd + 1, &readfds, nullptr, nullptr, nullptr);
        if (ready == -1) {
            if (errno == EINTR) continue;
            fprintf(stderr, "SocketManager: select() failed: %s\n", strerror(errno));
            break;
        }

        // new client connecting
        if (FD_ISSET(listenFd, &readfds)) {
            int newFd = accept(listenFd, nullptr, nullptr);
            if (newFd != -1) {
                std::lock_guard<std::mutex> lock(ClientsMutex);
                Clients.push_back(newFd);
                FD_SET(newFd, &readfds); // catch data in THIS same cycle, not next select()
            }
        }

        // walk existing clients, handle data or disconnect
        std::lock_guard<std::mutex> lock(ClientsMutex);
        for (size_t i = 0; i < Clients.size(); ) {
            int fd = Clients[i];
            if (!FD_ISSET(fd, &readfds)) { i++; continue; }

            char buf[1100];
            ssize_t n = recv(fd, buf, sizeof(buf) - 1, 0);

            if (n <= 0) {
                // 0 = clean disconnect, <0 = error — either way client is gone
                close(fd);
                Clients.erase(Clients.begin() + i);
                continue;
            }

            buf[n] = '\0';
            // trim trailing newline if a client sent one
            while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == '\r')) {
                buf[--n] = '\0';
            }

            HandleClientData(std::string(buf, n));
            i++;
        }
    }
}

// function:SetupAndListen — runs on the detached thread: makes the folder, (re)creates the socket, flips Status to "live", then hands off to ListenLoop forever.
static void SetupAndListen() {
    if (MakeSocketDir() != 0) return;

    int listenFd = CreateListenSocket();
    if (listenFd == -1) return;

    Status = "live";

    ListenLoop(listenFd);
}

// function:Create — public entry point. if Status is already "live", does nothing and returns immediately. otherwise launches SetupAndListen on a detached background thread so the caller never blocks. calls: SetupAndListen.
extern "C" __attribute__((visibility("default"))) void Create() {
    if (Status == "live") {
        printf("SocketManager: already turned on\n");
        return;
    }

    std::thread(SetupAndListen).detach();
}
