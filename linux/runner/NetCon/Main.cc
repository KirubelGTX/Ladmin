// Main.cc
// Entry point for netcon standalone daemon.
// Loads config, boots Daemon, handles SIGINT/SIGTERM for clean shutdown.
#include "Config.h"
#include "Daemon.h"
#include <csignal>
#include <cstdio>
#include <unistd.h>

#define CONFIG_PATH "/data/admin/Configuration/NetCon/config.txt"

// g_daemon — global so signal handler can call stop().
static Daemon* g_daemon = nullptr;

// function:onSignal — SIGINT/SIGTERM handler, stops daemon cleanly. calls: Daemon::stop.
static void onSignal(int) {
    if (g_daemon) g_daemon->stop();
    _exit(0);
}

// function:main — loads config, boots daemon, runs forever. calls: loadConfig, Daemon::start, Daemon::run.
int main(int argc, char** argv) {
    const char* path = (argc > 1) ? argv[1] : CONFIG_PATH;
    Config cfg;
    while (!loadConfig(path, cfg)) {
        fprintf(stderr, "[netcon] waiting for config at %s...\n", path);
        sleep(3);
    }
    fprintf(stderr, "[netcon] peerHost=%s port=%d name=%s\n",
            cfg.peerHost.c_str(), cfg.port, cfg.name.c_str());

    signal(SIGINT, onSignal);
    signal(SIGTERM, onSignal);

    Daemon d(cfg);
    g_daemon = &d;
    d.start();
    fprintf(stderr, "[netcon] running\n");
    d.run();
    return 0;
}