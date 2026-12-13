// layer2_engine.cc — Layer-2 packet SEND for Ladmin PC side. Packet capture
// and receive is now owned entirely by the LocalBlaster subprocess (mirrors
// the phone side exactly) — file_watcher.cc picks up incoming messages from
// /data/admin/message.txt. This file only writes outgoing messages to the
// daemon's inbox so it can blast them as 0x9999 frames.
#include <string>
#include <cstring>
#include <cstdio>
#include <fcntl.h>
#include <unistd.h>
#include <sys/stat.h>
#include "Notification.h"

// forward declaration from DaemonSocketManager.cc 🔗
extern "C" __attribute__((visibility("default"))) bool daemon_socket_send_message(const char* message);

// forward declaration from DaemonSocketManager.cc 🔗
extern "C" __attribute__((visibility("default"))) bool daemon_socket_send_command(const char* message);

// function:send_packet — sends the message to LocalBlaster over the real
// unix message socket via DaemonSocketManager.cc, instead of the old
// file+watcher relay. calls: daemon_socket_send_message.
extern "C" __attribute__((visibility("default"))) bool send_packet(const char* message) {
    if (!daemon_socket_send_message(message)) {
        fprintf(stderr, "send_packet: failed to send via daemon socket\n");
        Notification::post("Send Failed — Could not reach LocalBlaster");
        return false;
    }
    return true;
}

// function:send_command — sends the message to LocalBlaster over the
// command socket instead of the message socket, for CM-mode sends. calls: daemon_socket_send_command.
extern "C" __attribute__((visibility("default"))) bool send_command(const char* message) {
    if (!daemon_socket_send_command(message)) {
        fprintf(stderr, "send_command: failed to send via daemon socket\n");
        Notification::post("Send Failed — Could not reach LocalBlaster");
        return false;
    }
    return true;
}