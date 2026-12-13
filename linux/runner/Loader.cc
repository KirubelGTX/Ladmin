// Loader.cc — single door for staging LocalBlaster + daemons from
// wherever they shipped alongside the main binary into their /data/admin
// runtime locations. If missing, copies fresh. If already there, hashes
// both copies via AvalancheEngine and re-copies only on mismatch.
// Never throws upward — always returns true. Pure C++ only. 🧠
#include <string>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/time.h>
#include <thread>
#include <vector>
#include <sys/wait.h>
#include <sys/file.h>
#include <fcntl.h>
#include "AvalancheEngine.h"

// forward declaration from logs.cc 🔗
extern "C" __attribute__((visibility("default"))) void push_log(const char* msg);

// forward declarations from DaemonSocketManager.cc 🔗
extern "C" void daemon_socket_reset_and_clean();
extern "C" bool daemon_socket_wait_for_sockets();
extern "C" bool daemon_socket_connect_all();

// function:loader_get_self_dir — resolves the folder this binary lives in via /proc/self/exe. calls: readlink.
static std::string loader_get_self_dir() {
    char selfPath[4096];
    ssize_t len = readlink("/proc/self/exe", selfPath, sizeof(selfPath) - 1);
    if (len == -1) return "";
    selfPath[len] = '\0';
    std::string selfDir(selfPath);
    size_t slash = selfDir.find_last_of('/');
    if (slash != std::string::npos) selfDir = selfDir.substr(0, slash);
    return selfDir;
}

// function:loader_hash_file — reads the whole file at path into memory and
// returns its XXH3 hex hash via AvalancheEngine. returns empty string if the
// file can't be opened/read. calls: fopen, fread, fclose, avalanche_xxh3_hex.
static std::string loader_hash_file(const std::string& path) {
    FILE* f = fopen(path.c_str(), "rb");
    if (!f) return "";

    fseek(f, 0, SEEK_END);
    long size = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (size < 0) { fclose(f); return ""; }

    std::string buf;
    buf.resize(static_cast<size_t>(size));
    size_t readBytes = fread(&buf[0], 1, static_cast<size_t>(size), f);
    fclose(f);
    if (readBytes != static_cast<size_t>(size)) return "";

    return avalanche_xxh3_hex(reinterpret_cast<const uint8_t*>(buf.data()), buf.size());
}

// function:loader_copy_one — runs the cp+chmod command from srcPath to
// destPath, logs "copied" on success. calls: system, push_log.
static void loader_copy_one(const char* name, const std::string& srcPath, const std::string& destPath) {
    std::string cmd = "cp '" + srcPath + "' '" + destPath + "' && chmod 755 '" + destPath + "'";
    int result = system(cmd.c_str());
    if (result == 0) {
        std::string msg = "loader: " + std::string(name) + " copied";
        push_log(msg.c_str());
    } else {
        std::string msg = "loader: " + std::string(name) + " copy failed";
        push_log(msg.c_str());
    }
}

// function:loader_stage_one — checks if destPath already exists. if not,
// copies fresh and logs "copied", done. if it exists, hashes both srcPath
// and destPath via AvalancheEngine: match logs "hash matched", mismatch
// logs "hash mismatch" then re-copies. if srcPath can't be hashed at all,
// logs an error and skips (no copy). calls: stat, loader_hash_file, loader_copy_one, push_log.
static void loader_stage_one(const char* name, const std::string& srcPath, const std::string& destPath) {
    struct stat st;
    if (stat(destPath.c_str(), &st) != 0) {
        // not staged yet — fresh copy, nothing more to check 📦
        loader_copy_one(name, srcPath, destPath);
        return;
    }

    // already there — verify integrity via hash 🔍
    std::string srcHash = loader_hash_file(srcPath);
    if (srcHash.empty()) {
        std::string msg = "loader: " + std::string(name) + " source unreadable, skipped";
        push_log(msg.c_str());
        return;
    }

    std::string destHash = loader_hash_file(destPath);
    if (srcHash == destHash) {
        std::string msg = "loader: " + std::string(name) + " hash matched";
        push_log(msg.c_str());
    } else {
        std::string msg = "loader: " + std::string(name) + " hash mismatch";
        push_log(msg.c_str());
        loader_copy_one(name, srcPath, destPath);
    }
}

// function:loader_copy_auto — copies /data/admin/auto to /data/admin/LocalBlaster/auto, no-op if src missing. calls: system.
static void loader_copy_auto() {
    system("cp /data/admin/auto /data/admin/LocalBlaster/auto 2>/dev/null");
}

// function:supervise_daemon — dedicated thread that copies its own binary, forks, execs, and blocks on waitpid (no polling). respawns immediately on death. calls: loader_stage_one, fork, open, dup2, execl, waitpid, usleep, push_log.
static void supervise_daemon(const std::string& name, const std::string& srcPath, const std::string& dstPath, const std::string& args) {
    while (true) {
        // thread copies/verifies its own binary before spawning (parallel boot)
        loader_stage_one(name.c_str(), srcPath, dstPath);
        
        // MIMIC ALMIGHTY: kill any zombie left from a previous run before forking a fresh one.
        std::string killCmd = "killall -9 " + name + " 2>/dev/null";
        system(killCmd.c_str());
        usleep(100 * 1000); // 100ms (same as almighty)
        
        pid_t pid = fork();
        if (pid == 0) {
            int devnull = open("/dev/null", O_WRONLY);
            if (devnull >= 0) {
                dup2(devnull, STDOUT_FILENO);
                dup2(devnull, STDERR_FILENO);
                close(devnull);
            }
            if (args.empty()) {
                execl(dstPath.c_str(), dstPath.c_str(), (char*)nullptr);
            } else {
                execl("/bin/sh", "sh", "-c", args.c_str(), (char*)nullptr);
            }
            _exit(127);
        }
        if (pid > 0) {
            int status = 0;
            waitpid(pid, &status, 0); // blocks until process exits (no polling)
            push_log(("supervisor: " + name + " died, respawning...").c_str());
            usleep(500000); // 500ms debounce
        } else {
            usleep(1000000); // fork failed
        }
    }
}

// function:loader_supervisor_thread — stages binaries, spawns detached supervise_daemon threads for all 4 daemons, then sleeps forever. calls: loader_stage_one, mkdir, std::thread, push_log.
static void loader_supervisor_thread() {
    std::string selfDir = loader_get_self_dir();

    // Prep dirs first so threads can copy into them
    mkdir("/data/admin", 0777);
    mkdir("/data/admin/NetCon", 0777);
    mkdir("/data/admin/LocalBlaster", 0777);
    mkdir("/data/admin/SMD", 0777);
    mkdir("/var/lib/tailscale", 0755); // tailscaled needs this on PC

    loader_copy_auto();
    daemon_socket_reset_and_clean();

    // Spawn dedicated supervisors (each copies its own binary, then waitpid)
    std::thread(supervise_daemon, "LocalBlaster", selfDir + "/LocalBlaster", "/data/admin/daemons/LocalBlaster", "").detach();
    std::thread(supervise_daemon, "CASHMEM", selfDir + "/CASHMEM", "/data/admin/daemons/CASHMEM", "").detach();
    std::thread(supervise_daemon, "tailscaled", selfDir + "/tailscaled", "/data/admin/daemons/tailscaled", "/data/admin/daemons/tailscaled --state=/var/lib/tailscale/tailscaled.state --socket=/var/run/tailscale/tailscaled.sock").detach();
    std::thread(supervise_daemon, "netcon", selfDir + "/netcon", "/data/admin/daemons/netcon", "").detach();

    // Wait for sockets to appear, then connect
    std::thread([](){
        usleep(500000);
        daemon_socket_wait_for_sockets();
        daemon_socket_connect_all();
    }).detach();

    // Main supervisor thread sleeps forever, the detached threads do the work
    while (true) sleep(3600);
}

// function:loader_supervise_all — spawns the supervisor thread detached and returns immediately. calls: std::thread.
extern "C" __attribute__((visibility("default"))) void loader_supervise_all() {
    // LOCK: ensure this only ever runs ONCE per process lifetime.
    static std::atomic<bool> g_supervisorStarted(false);
    if (g_supervisorStarted.exchange(true)) return; 

    std::thread(loader_supervisor_thread).detach();
}

// function:kill_localblaster — best-effort RESUME (max 3s wait for RESUMED/ER01) then killall -9 LocalBlaster, supervisor thread restages + redeploys. calls: socket, connect, send, recv, system, push_log.
extern "C" __attribute__((visibility("default"))) bool kill_localblaster() {
    int sock = socket(AF_UNIX, SOCK_STREAM, 0);
    if (sock >= 0) {
        struct sockaddr_un addr;
        memset(&addr, 0, sizeof(addr));
        addr.sun_family = AF_UNIX;
        strncpy(addr.sun_path, "/data/admin/LocalBlaster/command", sizeof(addr.sun_path) - 1);
        if (connect(sock, (struct sockaddr*)&addr, sizeof(addr)) == 0) {
            struct timeval tv;
            tv.tv_sec = 3;
            tv.tv_usec = 0;
            setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

            const char* cmd = "RESUME\n";
            send(sock, cmd, strlen(cmd), MSG_NOSIGNAL);
            push_log("kill_localblaster: RESUME sent, waiting...");

            std::string buf;
            char tmp[256];
            while (true) {
                ssize_t n = recv(sock, tmp, sizeof(tmp), 0);
                if (n <= 0) break;
                buf.append(tmp, (size_t)n);
                if (buf.find("RESUMED") != std::string::npos) break;
                if (buf.find("ER01") != std::string::npos) break;
            }
            if (buf.find("RESUMED") != std::string::npos) {
                push_log("kill_localblaster: RESUME ok (RESUMED)");
            } else if (buf.find("ER01") != std::string::npos) {
                push_log("kill_localblaster: RESUME ok (ER01)");
            } else {
                push_log("kill_localblaster: RESUME no reply (3s), proceeding");
            }
        } else {
            push_log("kill_localblaster: RESUME skipped (daemon socket unavailable)");
        }
        close(sock);
    }

    system("killall -9 LocalBlaster 2>/dev/null");
    push_log("kill_localblaster: killed LocalBlaster, supervisor will redeploy");
    return true;
}

// function:loader_stage_all — makes sure /data/admin folders exist, then stages
// LocalBlaster and BleScreamer.py one at a time via loader_stage_one.
// always returns true no matter what happens in either step.
// calls: mkdir, loader_get_self_dir, loader_stage_one.
extern "C" __attribute__((visibility("default"))) bool loader_stage_all() {
    mkdir("/data/admin", 0755);
    mkdir("/data/admin/daemons", 0755);
    mkdir("/data/admin/Scripts", 0755);
    mkdir("/data/admin/lib64", 0755);
    mkdir("/data/admin/NetCon", 0755);


    std::string selfDir = loader_get_self_dir();

    std::vector<std::thread> threads;

    threads.emplace_back([selfDir]() {
        loader_stage_one(
            "LocalBlaster",
            selfDir + "/LocalBlaster",
            "/data/admin/daemons/LocalBlaster"
        );
    });

    threads.emplace_back([selfDir]() {
        loader_stage_one(
            "CASHMEM",
            selfDir + "/CASHMEM",
            "/data/admin/daemons/CASHMEM"
        );
    });


    threads.emplace_back([selfDir]() {
        loader_stage_one(
            "usbc.so",
            selfDir + "/usbc.so",
            "/data/admin/lib64/usbc.so"
        );
    });

    threads.emplace_back([selfDir]() {
        loader_stage_one(
            "netcon",
            selfDir + "/netcon",
            "/data/admin/daemons/netcon"
        );
    });

    threads.emplace_back([selfDir]() {
        loader_stage_one(
            "setup.sh",
            selfDir + "/setup.sh",
            "/data/admin/NetCon/setup.sh"
        );
    });

    for (auto& t : threads) t.join();

    return true;
}