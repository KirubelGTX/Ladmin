// CASHMEM.cc - Centralized Admin Shared Memory daemon (SMD)
// Owns named memfd-backed shared memory blocks, hands out real fds via SCM_RIGHTS.
// Socket: /data/admin/SMD/command | Commands: list, create <size> <name>, give <name>, destroy <name>, clean <name>
// One client connection handled at a time (accept loop, sequential).
// Errors returned as text: "ERR not_found" / "ERR exists" / "ERR bad_cmd"
// List is a simple in-process linked list of {name, fd, size}.

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <linux/memfd.h>
#include <errno.h>
#include <sys/stat.h>

#define SOCK_PATH "/data/admin/SMD/command"
#define MAX_LINE 256
#define MAX_NAME 128

// one entry in our shared memory registry
typedef struct block_t {
    char name[MAX_NAME];
    int fd;
    size_t size;
    struct block_t *next;
} block_t;

static block_t *g_list = NULL; // head of registry linked list

// name -> what does what:
// find_block: search registry by name, returns NULL if not found
static block_t *find_block(const char *name) {
    for (block_t *b = g_list; b; b = b->next) {
        if (strcmp(b->name, name) == 0) return b;
    }
    return NULL;
}

// make_memfd: wraps memfd_create syscall, sizes it with ftruncate
static int make_memfd(const char *name, size_t size) {
    int fd = syscall(SYS_memfd_create, name, 0);
    if (fd < 0) return -1;
    if (ftruncate(fd, size) < 0) {
        close(fd);
        return -1;
    }
    return fd;
}

// send_fd: sends one fd + a text reply together over a unix socket using SCM_RIGHTS
static void send_fd(int conn, int fd, const char *text) {
    struct msghdr msg = {};
    struct iovec io;
    io.iov_base = (void *)text;
    io.iov_len = strlen(text);
    msg.msg_iov = &io;
    msg.msg_iovlen = 1;

    char cbuf[CMSG_SPACE(sizeof(int))];
    memset(cbuf, 0, sizeof(cbuf));
    msg.msg_control = cbuf;
    msg.msg_controllen = sizeof(cbuf);

    struct cmsghdr *cmsg = CMSG_FIRSTHDR(&msg);
    cmsg->cmsg_level = SOL_SOCKET;
    cmsg->cmsg_type = SCM_RIGHTS;
    cmsg->cmsg_len = CMSG_LEN(sizeof(int));
    memcpy(CMSG_DATA(cmsg), &fd, sizeof(int));

    sendmsg(conn, &msg, 0);
}

// send_text: plain text reply, no fd attached (used for list/destroy/errors)
static void send_text(int conn, const char *text) {
    char buf[MAX_LINE + 1];
    snprintf(buf, sizeof(buf), "%s\n", text);
    send(conn, buf, strlen(buf), 0);
}

// handle_list: build "name1,name2,name3" (or "EMPTY") and send it back
static void handle_list(int conn) {
    char out[2048] = "";
    int first = 1;
    for (block_t *b = g_list; b; b = b->next) {
        if (!first) strcat(out, "\n");
        strcat(out, b->name);
        first = 0;
    }
    if (first) strcpy(out, "EMPTY");
    send_text(conn, out);
}

// handle_create: make a new memfd block, reject if name already exists
static void handle_create(int conn, size_t size, const char *name) {
    if (find_block(name)) {
        send_text(conn, "ERR exists");
        return;
    }
    int fd = make_memfd(name, size);
    if (fd < 0) {
        send_text(conn, "ERR create_failed");
        return;
    }
    block_t *b = (block_t *)malloc(sizeof(block_t));
    strncpy(b->name, name, MAX_NAME - 1);
    b->name[MAX_NAME - 1] = '\0';
    b->fd = fd;
    b->size = size;
    b->next = g_list;
    g_list = b;

    char reply[MAX_LINE];
    snprintf(reply, sizeof(reply), "%s [%d]\n", name, fd);
    send_fd(conn, fd, reply);
}

// handle_give: look up existing block, send its fd (dup'd) to client
static void handle_give(int conn, const char *name) {
    block_t *b = find_block(name);
    if (!b) {
        send_text(conn, "ERR not_found");
        return;
    }
    char reply[MAX_LINE];
    snprintf(reply, sizeof(reply), "%s [%d]\n", b->name, b->fd);
    send_fd(conn, b->fd, reply);
}

// handle_destroy: close fd (kernel reclaims pages once refcount hits 0), remove from list
static void handle_destroy(int conn, const char *name) {
    block_t *prev = NULL;
    block_t *b = g_list;
    while (b) {
        if (strcmp(b->name, name) == 0) {
            close(b->fd);
            if (prev) prev->next = b->next;
            else g_list = b->next;
            free(b);
            send_text(conn, "OK destroyed");
            return;
        }
        prev = b;
        b = b->next;
    }
    send_text(conn, "ERR not_found");
}

// handle_clean: mmap block, memset full size to 0, munmap — size + fd stay same, only bytes wiped.
static void handle_clean(int conn, const char *name) {
    block_t *b = find_block(name);
    if (!b) {
        send_text(conn, "ERR not_found");
        return;
    }
    void *p = mmap(NULL, b->size, PROT_READ | PROT_WRITE, MAP_SHARED, b->fd, 0);
    if (p == MAP_FAILED) {
        send_text(conn, "ERR clean_failed");
        return;
    }
    memset(p, 0, b->size);
    munmap(p, b->size);
    send_text(conn, "OK cleaned");
}

// parse_and_dispatch: reads one line, splits into command + args, calls the right handler
static void parse_and_dispatch(int conn, char *line) {
    char cmd[32], a1[MAX_NAME], a2[MAX_NAME];
    int n = sscanf(line, "%31s %127s %127s", cmd, a1, a2);

    if (strcmp(cmd, "list") == 0 && n >= 1) {
        handle_list(conn);
    } else if (strcmp(cmd, "create") == 0 && n == 3) {
        size_t size = (size_t)strtoul(a1, NULL, 10);
        handle_create(conn, size, a2);
    } else if (strcmp(cmd, "give") == 0 && n == 2) {
        handle_give(conn, a1);
    } else if (strcmp(cmd, "destroy") == 0 && n == 2) {
        handle_destroy(conn, a1);
    } else if (strcmp(cmd, "clean") == 0 && n == 2) {
        handle_clean(conn, a1);
    } else {
        send_text(conn, "ERR bad_cmd");
    }
}

// handle_create_silent: same as handle_create but no conn to reply to — used
// for auto-loading blocks from /data/admin/SMD/auto at startup. calls: make_memfd.
static void handle_create_silent(size_t size, const char *name) {
    if (find_block(name)) {
        printf("auto: block '%s' already exists, skipping\n", name);
        return;
    }
    int fd = make_memfd(name, size);
    if (fd < 0) {
        printf("auto: failed to create block '%s'\n", name);
        return;
    }
    block_t *b = (block_t *)malloc(sizeof(block_t));
    strncpy(b->name, name, MAX_NAME - 1);
    b->name[MAX_NAME - 1] = '\0';
    b->fd = fd;
    b->size = size;
    b->next = g_list;
    g_list = b;
    printf("auto: created block '%s' size=%zu fd=%d\n", name, size, fd);
}

// load_auto_file: reads /data/admin/SMD/auto line by line, each valid
// line is "default <size> <name>" — strips "default" prefix and calls
// handle_create_silent. skips blank lines and lines that don't parse. calls: handle_create_silent.
static void load_auto_file(void) {
    const char *auto_path = "/data/admin/SMD/auto";
    FILE *f = fopen(auto_path, "r");
    if (!f) {
        printf("auto: no auto file found at %s, skipping\n", auto_path);
        return;
    }
    printf("auto: loading blocks from %s\n", auto_path);
    char line[MAX_LINE];
    while (fgets(line, sizeof(line), f)) {
        char *nl = strchr(line, '\n');
        if (nl) *nl = '\0';
        if (strlen(line) == 0) continue;
        char keyword[32], a1[MAX_NAME], a2[MAX_NAME];
        int n = sscanf(line, "%31s %127s %127s", keyword, a1, a2);
        if (n != 3 || strcmp(keyword, "default") != 0) {
            printf("auto: skipping invalid line: %s\n", line);
            continue;
        }
        size_t size = (size_t)strtoul(a1, NULL, 10);
        if (size == 0) {
            printf("auto: skipping zero-size block: %s\n", a2);
            continue;
        }
        handle_create_silent(size, a2);
    }
    fclose(f);
}

// main: warms up all blocks first, THEN opens the listening socket so any
// client that connects sees a fully-ready daemon. accepts clients one at a
// time, reads one command per connection.
int main(void) {
    // ensure parent dirs exist and are world-traversable, ignoring umask 📁
    mkdir("/data/admin", 0777);
    mkdir("/data/admin/SMD", 0777);
    chmod("/data/admin", 0777);
    chmod("/data/admin/SMD", 0777);

    // auto-create blocks from /data/admin/SMD/auto BEFORE opening the socket 📦
    load_auto_file();

    unlink(SOCK_PATH);

    int srv = socket(AF_UNIX, SOCK_STREAM, 0);
    if (srv < 0) { perror("socket"); return 1; }

    struct sockaddr_un addr = {};
    addr.sun_family = AF_UNIX;
    strncpy(addr.sun_path, SOCK_PATH, sizeof(addr.sun_path) - 1);

    if (bind(srv, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        perror("bind");
        return 1;
    }
    if (listen(srv, 8) < 0) {
        perror("listen");
        return 1;
    }

    // make socket world-accessible so non-root processes can connect 🔓
    chmod(SOCK_PATH, 0777);

    printf("CASHMEM daemon listening on %s\n", SOCK_PATH);

    // multi-client state — one fd + partial line buffer per connected client 📡
    typedef struct {
        int fd;
        char buf[MAX_LINE];
        int bufLen;
    } CashClient;

    CashClient clients[64];
    int clientCount = 0;
    memset(clients, 0, sizeof(clients));
    for (int i = 0; i < 64; i++) clients[i].fd = -1;

    while (1) {
        fd_set readfds;
        FD_ZERO(&readfds);
        FD_SET(srv, &readfds);
        int maxFd = srv;

        // watch all connected clients 👁️
        for (int i = 0; i < 64; i++) {
            if (clients[i].fd < 0) continue;
            FD_SET(clients[i].fd, &readfds);
            if (clients[i].fd > maxFd) maxFd = clients[i].fd;
        }

        int ready = select(maxFd + 1, &readfds, NULL, NULL, NULL);
        if (ready < 0) {
            if (errno == EINTR) continue;
            break;
        }

        // new client connecting 🤝
        if (FD_ISSET(srv, &readfds)) {
            int conn = accept(srv, NULL, NULL);
            if (conn >= 0) {
                int placed = 0;
                for (int i = 0; i < 64; i++) {
                    if (clients[i].fd < 0) {
                        clients[i].fd     = conn;
                        clients[i].bufLen = 0;
                        memset(clients[i].buf, 0, MAX_LINE);
                        placed = 1;
                        clientCount++;
                        printf("cashmem: client connected fd=%d total=%d\n", conn, clientCount);
                        break;
                    }
                }
                if (!placed) {
                    printf("cashmem: too many clients, rejecting fd=%d\n", conn);
                    close(conn);
                }
            }
        }

        // serve existing clients — each one only gets replies to its own commands 📬
        for (int i = 0; i < 64; i++) {
            if (clients[i].fd < 0) continue;
            if (!FD_ISSET(clients[i].fd, &readfds)) continue;

            char tmp[MAX_LINE];
            ssize_t r = recv(clients[i].fd, tmp, sizeof(tmp) - 1, 0);
            if (r <= 0) {
                // client disconnected 💀
                printf("cashmem: client disconnected fd=%d total=%d\n", clients[i].fd, --clientCount);
                close(clients[i].fd);
                clients[i].fd     = -1;
                clients[i].bufLen = 0;
                memset(clients[i].buf, 0, MAX_LINE);
                continue;
            }

            // append to per-client buffer and process complete lines 📝
            for (ssize_t j = 0; j < r; j++) {
                char c = tmp[j];
                if (c == '\n' || c == '\r') {
                    if (clients[i].bufLen > 0) {
                        clients[i].buf[clients[i].bufLen] = '\0';
                        // only THIS client's fd goes to parse_and_dispatch
                        // so only THIS client gets the reply 🎯
                        parse_and_dispatch(clients[i].fd, clients[i].buf);
                        clients[i].bufLen = 0;
                    }
                } else {
                    if (clients[i].bufLen < MAX_LINE - 1) {
                        clients[i].buf[clients[i].bufLen++] = c;
                    }
                    // line too long — silently drop overflow chars 🗑️
                }
            }
        }
    }

    return 0;
}