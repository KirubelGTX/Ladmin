// Config.h
// Holds runtime config loaded from /data/admin/Configuration/NetCon/config.txt.
// Fields: peerHost (tailscale hostname), port (tcp data), heartbeatPort (tcp
// ping/pong), name (self id for ping replies).
#pragma once
#include <string>

struct Config {
    std::string peerHost;
    int port = 7777;
    int heartbeatPort = 7778;
    std::string name;
};

bool loadConfig(const std::string& path, Config& out);