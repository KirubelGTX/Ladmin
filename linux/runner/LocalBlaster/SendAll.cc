// SendAll.cc — everything that writes text to connected unix-socket clients: reliable send, best-effort send,
// progress lines, stream debug lines and sampled packet logs.
#include <errno.h>
#include <sys/socket.h>
#include <string>
#include <mutex>
#include <atomic>
#include "SendAll.h"
#include "Globals.h"
#include "Config.h"

// function:send_all — writes len bytes to fd in a loop, handling partial writes and EINTR; true when all delivered. calls: send.
bool send_all(int fd, const void* data, size_t len, int flags) {
    const char* p = (const char*)data;
    size_t sent = 0;
    while (sent < len) {
        ssize_t n = send(fd, p + sent, len - sent, flags);
        if (n < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (n == 0) return false;
        sent += (size_t)n;
    }
    return true;
}

// function:send_to_client — writes a string reply to one client fd. calls: send_all.
void send_to_client(int fd, const std::string& msg) {
    send_all(fd, msg.c_str(), msg.size(), MSG_NOSIGNAL);
}

// function:send_best_effort — non-blocking diagnostic send that drops the unsent bytes instead of stalling. calls: send.
void send_best_effort(int fd, const void* data, size_t len) {
    const char* p = static_cast<const char*>(data);
    size_t sent = 0;

    while (sent < len) {
        ssize_t n = send(
            fd,
            p + sent,
            len - sent,
            MSG_NOSIGNAL | MSG_DONTWAIT
        );

        if (n > 0) {
            sent += static_cast<size_t>(n);
            continue;
        }

        if (n < 0 && errno == EINTR) continue;

        // EAGAIN/EWOULDBLOCK, closed socket, etc.
        // Drop the remaining diagnostic bytes instead of blocking.
        break;
    }
}

// function:send_progress — sends a "PROGRESS:current/total" line to every connected message-socket client. calls: send_best_effort.
void send_progress(uint32_t current, uint32_t total) {
    std::string msg;
    if (ftBigMode.load()) {
        // big mode: current/total are whole-file BYTES for end-to-end progress 🧩
        uint64_t fileSize = ftBigFileSize.load();
        uint64_t chunkOffset = (uint64_t)ftBigCurrentChunk.load() * FT_BIG_CHUNK_SIZE;
        uint64_t bytesInChunk = (uint64_t)current * FT_DATA_SIZE;
        uint64_t bytesDone = chunkOffset + bytesInChunk;
        if (bytesDone > fileSize) bytesDone = fileSize;
        msg = "PROGRESS:" + std::to_string(bytesDone) + "/" + std::to_string(fileSize) + " bytes\n";
    } else {
        msg = "PROGRESS:" + std::to_string(current) + "/" + std::to_string(total) + "\n";
    }
    std::lock_guard<std::mutex> lock(clientsMutex);

    for (auto& c : clients) {
        if (!c.isCommand) {
            send_best_effort(c.fd, msg.data(), msg.size());
        }
    }
}

// function:send_stream_debug_msg — broadcasts a debug line to every connected COMMAND-socket client. calls: send_best_effort.
void send_stream_debug_msg(const std::string& msg) {
    std::string line = msg + "\n";
    std::lock_guard<std::mutex> lock(clientsMutex);

    for (auto& c : clients) {
        if (c.isCommand) {
            send_best_effort(c.fd, line.data(), line.size());
        }
    }
}

static std::atomic<uint32_t> ftPacketLogCounter{0};

// function:maybe_log_packet_event — counts packet events and every 1000th sends a LOG line to message-socket clients. calls: send_best_effort.
void maybe_log_packet_event(const std::string& msg) {
    const uint32_t count =
        ftPacketLogCounter.fetch_add(1, std::memory_order_relaxed) + 1;

    if (count % 1000 != 0) return;

    std::string line = "LOG:" + msg + "\n";

    std::lock_guard<std::mutex> lock(clientsMutex);

    for (auto& c : clients) {
        if (!c.isCommand) {
            send_best_effort(c.fd, line.data(), line.size());
        }
    }
}
