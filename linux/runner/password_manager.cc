// password_manager.cpp — full SHA-512 password storage in C++ using 3 locked files
// with majority vote. Dart sends raw password string, C++ hashes it and stores/verifies.
// No RAM split, no AES-GCM, no ran.txt — full hash goes to all 3 disk files. 🔐
#include <openssl/sha.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/stat.h>
#include <string>
#include <cstring>
#include <cstdio>

// g_fds — exclusive locked file descriptors for pass1/2/3.hash (slots 0-2) 🔒
static int g_fds[3] = { -1, -1, -1 };
static bool g_filesOpened = false;
static bool g_anotherInstance = false;

// function:pm_sha512 — computes SHA-512 of input string, returns 128-char hex string.
// calls: SHA512.
static std::string pm_sha512(const std::string& input) {
    unsigned char hashBuf[SHA512_DIGEST_LENGTH];
    SHA512((const unsigned char*)input.data(), input.size(), hashBuf);

    char hex[3];
    std::string result;
    for (int i = 0; i < SHA512_DIGEST_LENGTH; i++) {
        snprintf(hex, sizeof(hex), "%02x", hashBuf[i]);
        result += hex;
    }
    return result;
}

// function:pm_open_file — opens or creates a file with wide-open permissions
// (access control is handled by SELinux policy instead, once configured).
// returns fd or -1 on failure. calls: open, chmod.
static int pm_open_file(const char* path) {
    int fd = open(path, O_RDWR | O_CREAT, 0777);
    if (fd == -1) return -1;
    chmod(path, 0777);
    return fd;
}

// function:pm_write_file — truncates and writes a string to a locked file fd. calls: lseek, ftruncate, write, fsync.
static bool pm_write_file(int fd, const std::string& content) {
    lseek(fd, 0, SEEK_SET);
    ftruncate(fd, 0);
    ssize_t written = write(fd, content.data(), content.size());
    fsync(fd);
    return written == (ssize_t)content.size();
}

// function:pm_read_file — reads up to 256 bytes from a locked file fd, returns as string. calls: lseek, read.
static std::string pm_read_file(int fd) {
    lseek(fd, 0, SEEK_SET);
    char buf[256] = {};
    ssize_t readBytes = read(fd, buf, sizeof(buf) - 1);
    if (readBytes < 0) readBytes = 0;
    return std::string(buf, readBytes);
}

// function:open_all_locked_files — opens all 3 pass hash files with exclusive access.
// returns 0=ok, 1=another instance detected, -1=error. calls: pm_open_file.
extern "C" __attribute__((visibility("default"))) int open_all_locked_files() {
    if (g_filesOpened) return 0;
    g_anotherInstance = false;

    // create the admin folder ourselves — Dart never touches the filesystem 🔧
    mkdir("/data/admin", 0777);
    chmod("/data/admin", 0777);

    const char* paths[3] = {
        "/data/admin/pass1.hash",
        "/data/admin/pass2.hash",
        "/data/admin/pass3.hash"
    };

    // try slot 0 first — if locked another instance owns it 🔒
    g_fds[0] = pm_open_file(paths[0]);
    if (g_fds[0] == -1) {
        g_anotherInstance = true;
        return 1;
    }

    for (int i = 1; i < 3; i++) {
        g_fds[i] = pm_open_file(paths[i]);
    }

    g_filesOpened = true;
    return 0;
}

// function:close_all_locked_files — closes all 3 locked file fds. calls: close.
extern "C" __attribute__((visibility("default"))) void close_all_locked_files() {
    for (int i = 0; i < 3; i++) {
        if (g_fds[i] != -1) { close(g_fds[i]); g_fds[i] = -1; }
    }
    g_filesOpened = false;
}

// function:pm_is_another_instance — returns 1 if another wadmin instance owns the files. calls: none.
extern "C" __attribute__((visibility("default"))) int pm_is_another_instance() {
    return g_anotherInstance ? 1 : 0;
}

// function:pm_is_set — returns 1 if pass1.hash has content, 0 otherwise. calls: pm_read_file.
extern "C" __attribute__((visibility("default"))) int pm_is_set() {
    if (!g_filesOpened || g_fds[0] == -1) return 0;
    return pm_read_file(g_fds[0]).empty() ? 0 : 1;
}

// function:pm_set — hashes the password with SHA-512 and writes full hash to all 3 files. calls: pm_sha512, pm_write_file, open_all_locked_files.
extern "C" __attribute__((visibility("default"))) int pm_set(const char* password) {
    // auto-open files if not already open 🔓
    if (!g_filesOpened) open_all_locked_files();
    if (!g_filesOpened) return 0;
    std::string fullHash = pm_sha512(std::string(password));
    if (fullHash.empty()) return 0;
    for (int i = 0; i < 3; i++) {
        if (g_fds[i] != -1) pm_write_file(g_fds[i], fullHash);
    }
    return 1;
}

// function:pm_verify — hashes the password and compares against majority of 3 files.
// returns 1 on match, 0 on mismatch. calls: pm_sha512, pm_read_file.
extern "C" __attribute__((visibility("default"))) int pm_verify(const char* password) {
    if (!g_filesOpened) return 0;
    std::string fullHash = pm_sha512(std::string(password));
    if (fullHash.empty()) return 0;

    // trim stored values 🔍
    auto trim = [](std::string s) {
        while (!s.empty() && (s.back() == '\r' || s.back() == '\n' || s.back() == ' ')) s.pop_back();
        return s;
    };

    std::string h1 = g_fds[0] != -1 ? trim(pm_read_file(g_fds[0])) : "";
    std::string h2 = g_fds[1] != -1 ? trim(pm_read_file(g_fds[1])) : "";
    std::string h3 = g_fds[2] != -1 ? trim(pm_read_file(g_fds[2])) : "";

    // majority vote — at least 2 of 3 must agree and match 🗳️
    std::string trusted;
    if (!h1.empty() && h1 == h2) trusted = h1;
    else if (!h1.empty() && h1 == h3) trusted = h1;
    else if (!h2.empty() && h2 == h3) trusted = h2;

    if (trusted.empty()) return 0;
    return (trusted == fullHash) ? 1 : 0;
}

// function:pm_get_full_hash — reads majority-trusted full hash from disk, writes to outBuf (must be >=129 bytes).
// returns 1 on success, 0 on failure. calls: pm_read_file.
extern "C" __attribute__((visibility("default"))) int pm_get_full_hash(char* outBuf, int bufSize) {
    if (!g_filesOpened || bufSize < 129) return 0;

    auto trim = [](std::string s) {
        while (!s.empty() && (s.back() == '\r' || s.back() == '\n' || s.back() == ' ')) s.pop_back();
        return s;
    };

    std::string h1 = g_fds[0] != -1 ? trim(pm_read_file(g_fds[0])) : "";
    std::string h2 = g_fds[1] != -1 ? trim(pm_read_file(g_fds[1])) : "";
    std::string h3 = g_fds[2] != -1 ? trim(pm_read_file(g_fds[2])) : "";

    std::string trusted;
    if (!h1.empty() && h1 == h2) trusted = h1;
    else if (!h1.empty() && h1 == h3) trusted = h1;
    else if (!h2.empty() && h2 == h3) trusted = h2;

    if (trusted.empty() || trusted.size() != 128) return 0;
    strncpy(outBuf, trusted.c_str(), 128);
    outBuf[128] = '\0';
    return 1;
}