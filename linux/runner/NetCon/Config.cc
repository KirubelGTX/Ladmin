// Config.cc
// Parses key=value lines from config.txt into a Config struct.
// Called once by Main.cc at startup.
#include "Config.h"
#include <fstream>

// function:loadConfig — reads key=value lines into Config, false if file missing.
bool loadConfig(const std::string& path, Config& out) {
    std::ifstream f(path);
    if (!f.is_open()) return false;
    std::string line;
    while (std::getline(f, line)) {
        auto eq = line.find('=');
        if (eq == std::string::npos) continue;
        std::string k = line.substr(0, eq);
        std::string v = line.substr(eq + 1);
        while (!k.empty() && (k.back() == ' ' || k.back() == '\r')) k.pop_back();
        while (!v.empty() && v.back() == '\r') v.pop_back();
        if (k == "peerHost") out.peerHost = v;
        else if (k == "port") out.port = std::stoi(v);
        else if (k == "heartbeatPort") out.heartbeatPort = std::stoi(v);
        else if (k == "name") out.name = v;
    }
    return true;
}