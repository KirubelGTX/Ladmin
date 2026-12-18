// phoneview.cc — standalone phone screen viewer for Ladmin PC side.
// Opens a resizable GTK3 window, mmaps ONE CASHMEM block, and renders frames
// as they arrive. Raw RGBA goes straight to screen, H.265 decoded via ffmpeg.
// Usage: phoneview <video|image> <raw|h265> <block>
// Ex:    phoneview video h265 vd_stream_in
//        phoneview image raw  vd_stream_in
// Read-only viewer — never writes to LocalBlaster, never sends commands.
#include <gtk/gtk.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>
#include <atomic>
#include <mutex>
#include <chrono>
#include <thread>
#include <memory>
#include <unistd.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include "H265Decoder.h"

#define CASHMEM_SOCK_PATH "/data/admin/SMD/command"
#define STREAM_HEADER_SIZE 8

static std::string g_mode;      // "video" or "image"
static std::string g_codec;     // "raw" or "h265"
static std::string g_blockName; // e.g. vd_stream_in
static uint32_t g_wantedFrameId = 0; // 0 = not filtering (video mode / no id given)

static uint8_t* g_ringPtr  = nullptr;
static size_t   g_ringSize = 0;
static uint32_t g_lastReadPos = 0;
static uint32_t g_lastSeenCounter = 0;

static H265Decoder* g_decoder = nullptr;

// current frame to display — shared_ptr so on_draw can copy the ref (not the
// 10MB data) under mutex, then paint from a stable snapshot while producer
// swaps in a new buffer for the next frame
static std::mutex                            g_frameMutex;
static std::shared_ptr<std::vector<uint8_t>> g_frameShared;
static int                                   g_frameW = 0;
static int                                   g_frameH = 0;
static std::atomic<bool>    g_newFrame{false};
static std::atomic<bool>    g_firstKeyframeSeen{false};
static std::atomic<bool>    g_decode_running{true};
static std::thread          g_decode_thread;

static GtkWidget* g_drawingArea = nullptr;

// --- input forwarding to phone (video mode only) ---
#define PHONE_W 1088
#define PHONE_H 2460
#define LB_MESSAGE_SOCKET "/data/admin/LocalBlaster/message"

static double g_layoutScale = 0.0;
static int    g_layoutOffX = 0;
static int    g_layoutOffY = 0;
static int    g_layoutDrawW = 0;
static int    g_layoutDrawH = 0;
static int    g_lastSentX = -1;
static int    g_lastSentY = -1;
static bool   g_rightDown = false;
static int    g_msgSock = -1;
static std::mutex g_msgSockMutex;

// function:msg_drain_thread — discards all bytes LocalBlaster sends back ("sent\n" replies) so the outbound buffer never fills and send() never blocks the GTK thread. on error, clears g_msgSock so next send reconnects. calls: recv, close.
static void msg_drain_thread(int fd) {
    char buf[512];
    while (true) {
        ssize_t n = recv(fd, buf, sizeof(buf), 0);
        if (n <= 0) break;
    }
    std::lock_guard<std::mutex> lock(g_msgSockMutex);
    if (g_msgSock == fd) g_msgSock = -1;
    close(fd);
}

// function:msg_send_line — sends one line to LocalBlaster message socket, auto-connects on first call and spawns the drain thread once. never closes fd on failure (drain thread owns cleanup). calls: socket, connect, send, std::thread.
static bool msg_send_line(const std::string& line) {
    std::lock_guard<std::mutex> lock(g_msgSockMutex);
    if (g_msgSock < 0) {
        int sock = socket(AF_UNIX, SOCK_STREAM, 0);
        if (sock < 0) return false;
        struct sockaddr_un addr{};
        addr.sun_family = AF_UNIX;
        strncpy(addr.sun_path, LB_MESSAGE_SOCKET, sizeof(addr.sun_path) - 1);
        if (connect(sock, (struct sockaddr*)&addr, sizeof(addr)) < 0) {
            close(sock);
            return false;
        }
        g_msgSock = sock;
        std::thread(msg_drain_thread, sock).detach();
    }
    std::string data = line + "\n";
    ssize_t n = send(g_msgSock, data.c_str(), data.size(), MSG_NOSIGNAL);
    if (n != (ssize_t)data.size()) return false;
    return true;
}

// function:send_emul — wraps "emul <cmd>" as cm:em line and forwards to LocalBlaster. calls: msg_send_line.
static void send_emul(const std::string& cmd) {
    msg_send_line("cm:em|LA:AA|[emul " + cmd + "]");
}

// function:phone_coords — converts widget pixel to phone pixel via saved draw layout, false if in letterbox. calls: nothing.
static bool phone_coords(int wx, int wy, int& px, int& py) {
    if (g_layoutDrawW <= 0 || g_layoutDrawH <= 0) return false;
    double normX = (double)(wx - g_layoutOffX) / (double)g_layoutDrawW;
    double normY = (double)(wy - g_layoutOffY) / (double)g_layoutDrawH;
    if (normX < 0.0 || normX > 1.0 || normY < 0.0 || normY > 1.0) return false;
    px = (int)(normX * PHONE_W);
    py = (int)(normY * PHONE_H);
    if (px < 0) px = 0;
    if (px >= PHONE_W) px = PHONE_W - 1;
    if (py < 0) py = 0;
    if (py >= PHONE_H) py = PHONE_H - 1;
    return true;
}

// callback:on_motion — forwards pointer motion as bare x,y ONLY while right button is held (drag-move, not hover). calls: phone_coords, send_emul.
static gboolean on_motion(GtkWidget* w, GdkEventMotion* ev, gpointer user_data) {
    (void)w; (void)user_data;
    if (!g_rightDown) return FALSE;
    int px, py;
    if (!phone_coords((int)ev->x, (int)ev->y, px, py)) return FALSE;
    if (px == g_lastSentX && py == g_lastSentY) return FALSE;
    g_lastSentX = px;
    g_lastSentY = py;
    send_emul(std::to_string(px) + "," + std::to_string(py));
    return FALSE;
}

// callback:on_button_press — left-click (button 1) sends touch-down at x,y. calls: phone_coords, send_emul.
static gboolean on_button_press(GtkWidget* w, GdkEventButton* ev, gpointer user_data) {
    (void)w; (void)user_data;
    if (ev->button != 1) return FALSE;
    if (g_rightDown) return FALSE;
    int px, py;
    if (!phone_coords((int)ev->x, (int)ev->y, px, py)) return FALSE;
    g_lastSentX = px;
    g_lastSentY = py;
    g_rightDown = true;
    send_emul("TD " + std::to_string(px) + "," + std::to_string(py));
    return FALSE;
}

// callback:on_button_release — left-click release sends touch-up. calls: send_emul.
static gboolean on_button_release(GtkWidget* w, GdkEventButton* ev, gpointer user_data) {
    (void)w; (void)user_data;
    if (ev->button != 1) return FALSE;
    if (!g_rightDown) return FALSE;
    g_rightDown = false;
    send_emul("TU");
    return FALSE;
}

// callback:on_window_destroy — flushes pending TU, closes msg socket, quits main loop. calls: send_emul, close, gtk_main_quit.
static void on_window_destroy(GtkWidget* w, gpointer user_data) {
    (void)w; (void)user_data;
    if (g_rightDown) {
        send_emul("TU");
        g_rightDown = false;
    }
    {
        std::lock_guard<std::mutex> lock(g_msgSockMutex);
        if (g_msgSock >= 0) { close(g_msgSock); g_msgSock = -1; }
    }
    gtk_main_quit();
}

// function:cashmem_get_fd — connect to CASHMEM, "give <name>", receive fd via SCM_RIGHTS. retries forever. calls: socket, connect, send, recvmsg, sleep.
static int cashmem_get_fd(const char* name) {
    while (true) {
        int sock = socket(AF_UNIX, SOCK_STREAM, 0);
        if (sock < 0) { sleep(2); continue; }
        struct sockaddr_un addr{};
        addr.sun_family = AF_UNIX;
        strncpy(addr.sun_path, CASHMEM_SOCK_PATH, sizeof(addr.sun_path) - 1);
        if (connect(sock, (struct sockaddr*)&addr, sizeof(addr)) < 0) {
            close(sock); sleep(2); continue;
        }
        std::string cmd = std::string("give ") + name + "\n";
        {
            size_t sent = 0;
            while (sent < cmd.size()) {
                ssize_t w = send(sock, cmd.c_str() + sent, cmd.size() - sent, MSG_NOSIGNAL);
                if (w <= 0) break;
                sent += (size_t)w;
            }
        }
        char textbuf[256];
        struct iovec io{};
        io.iov_base = textbuf;
        io.iov_len = sizeof(textbuf) - 1;
        char cbuf[CMSG_SPACE(sizeof(int))];
        memset(cbuf, 0, sizeof(cbuf));
        struct msghdr msg{};
        msg.msg_iov = &io;
        msg.msg_iovlen = 1;
        msg.msg_control = cbuf;
        msg.msg_controllen = sizeof(cbuf);
        ssize_t n = recvmsg(sock, &msg, 0);
        close(sock);
        if (n <= 0) { sleep(2); continue; }
        struct cmsghdr* cmsg = CMSG_FIRSTHDR(&msg);
        if (!cmsg || cmsg->cmsg_level != SOL_SOCKET || cmsg->cmsg_type != SCM_RIGHTS) {
            sleep(2); continue;
        }
        int fd = -1;
        memcpy(&fd, CMSG_DATA(cmsg), sizeof(int));
        return fd;
    }
}

// function:map_block — connects to CASHMEM, mmaps the block, stores ptr+size.
// retries forever but logs each retry so a frozen window is never a mystery.
// calls: cashmem_get_fd, fstat, mmap, fprintf.
static void map_block() {
    int attempt = 0;
    while (true) {
        attempt++;
        int fd = cashmem_get_fd(g_blockName.c_str());
        if (fd < 0) { fprintf(stderr, "[phoneview] map_block attempt %d: cashmem give failed, retrying in 2s\n", attempt); sleep(2); continue; }
        struct stat st{};
        if (fstat(fd, &st) != 0) { close(fd); fprintf(stderr, "[phoneview] map_block attempt %d: fstat failed, retrying in 2s\n", attempt); sleep(2); continue; }
        void* p = mmap(nullptr, (size_t)st.st_size, PROT_READ, MAP_SHARED, fd, 0);
        close(fd);
        if (p == MAP_FAILED) { fprintf(stderr, "[phoneview] map_block attempt %d: mmap failed, retrying in 2s\n", attempt); sleep(2); continue; }
        if ((size_t)st.st_size < STREAM_HEADER_SIZE) {
            munmap(p, (size_t)st.st_size);
            fprintf(stderr, "[phoneview] map_block attempt %d: block too small (%zu), retrying in 2s\n", attempt, (size_t)st.st_size);
            sleep(2);
            continue;
        }
        g_ringPtr = (uint8_t*)p;
        g_ringSize = (size_t)st.st_size;
        fprintf(stderr, "[phoneview] map_block OK on attempt %d, block=%zu bytes\n", attempt, g_ringSize);
        return;
    }
}

// callback:on_decoder_frame — h265 decoder result, moves into shared g_frameRgba buffer. calls: nothing.
static void on_decoder_frame(const uint8_t* bgra, int w, int h, uint64_t pts, void* user) {
    (void)pts; (void)user;
    // build fresh buffer OUTSIDE the lock, then swap pointer IN — lock held
    // for ~100ns instead of ~10ms, so decode_loop never waits on a draw
    auto fresh = std::make_shared<std::vector<uint8_t>>(bgra, bgra + (size_t)w * h * 4);
    std::lock_guard<std::mutex> lock(g_frameMutex);
    g_frameShared = std::move(fresh);
    g_frameW = w;
    g_frameH = h;
    g_newFrame.store(true);
}

// function:handle_ring_frame — parses one 22-byte-header frame from the ring, decodes or copies RGBA into shared buffer. calls: h265_decoder_feed.
static void handle_ring_frame(const uint8_t* frame, uint32_t frameLen) {
    if (frameLen < 22) return;
    uint64_t pts = 0;
    memcpy(&pts, frame + 4, 8);
    uint8_t fmt = frame[12];
    uint8_t flags = frame[13];
    uint32_t w = 0, h = 0;
    memcpy(&w, frame + 14, 4);
    memcpy(&h, frame + 18, 4);

    if (fmt == 0) {
        size_t expected = (size_t)w * h * 4;
        if (frameLen < 22 + expected) return;
        // build fresh buffer OUTSIDE the lock, swap pointer IN — no 10MB copy
        // held under mutex. source is RGBA from GlassSnap, Cairo ARGB32 (LE)
        // wants B,G,R,A so swap R and B during the one-time ingestion pass
        auto fresh = std::make_shared<std::vector<uint8_t>>(expected);
        const uint8_t* s = frame + 22;
        uint8_t* d = fresh->data();
        for (size_t i = 0; i < expected; i += 4) {
            d[i + 0] = s[i + 2];
            d[i + 1] = s[i + 1];
            d[i + 2] = s[i + 0];
            d[i + 3] = s[i + 3];
        }
        std::lock_guard<std::mutex> lock(g_frameMutex);
        g_frameShared = std::move(fresh);
        g_frameW = (int)w;
        g_frameH = (int)h;
        g_newFrame.store(true);
    } else if (fmt == 1) {
        if (g_codec != "h265") return;
        bool isKey = (flags & 1) != 0;
        // wait for first keyframe — decoder can't decode P-frames without refs
        if (!isKey && !g_firstKeyframeSeen.load()) return;
        if (isKey) g_firstKeyframeSeen.store(true);
        if (!g_decoder) {
            g_decoder = h265_decoder_create();
            if (!g_decoder) {
                fprintf(stderr, "[phoneview] failed to create h265 decoder\n");
                return;
            }
        }
        h265_decoder_feed(g_decoder, frame + 22, frameLen - 22, pts, on_decoder_frame, nullptr);
    }
}

// function:render_last_frame — walks the ring once. if g_wantedFrameId is set,
// finds that exact frame (by its 4-byte id prefix) and renders only that one;
// otherwise falls back to the last complete frame (old behavior). calls: handle_ring_frame.
static void render_last_frame() {
    if (!g_ringPtr || g_ringSize <= STREAM_HEADER_SIZE) return;
    uint32_t wp = 0;
    memcpy(&wp, g_ringPtr, 4);
    if (wp == 0) return;
    size_t ringSize = g_ringSize - STREAM_HEADER_SIZE;
    uint8_t* ring = g_ringPtr + STREAM_HEADER_SIZE;
    uint32_t pos = 0;
    const uint8_t* lastFrame = nullptr;
    uint32_t lastLen = 0;
    const uint8_t* wantedFrame = nullptr;
    uint32_t wantedLen = 0;
    while (pos != wp) {
        if (pos + 4 > ringSize) { pos = 0; if (pos == wp) break; }
        uint32_t frameLen = 0;
        memcpy(&frameLen, ring + pos, 4);
        if (frameLen == 0xFFFFFFFFu) {
            if (pos == 0) break;
            pos = 0;
            continue;
        }
        if (frameLen == 0 || frameLen > ringSize) break;
        pos += 4;
        if (pos + frameLen > ringSize) { pos = 0; if (pos == wp) break; }
        lastFrame = ring + pos;
        lastLen = frameLen;
        if (g_wantedFrameId != 0 && frameLen >= 4) {
            uint32_t thisId = 0;
            memcpy(&thisId, ring + pos, 4);
            if (thisId == g_wantedFrameId) {
                wantedFrame = ring + pos;
                wantedLen = frameLen;
            }
        }
        pos += frameLen;
        if (pos >= ringSize) pos = 0;
    }
    if (g_wantedFrameId != 0) {
        if (wantedFrame && wantedLen > 0) handle_ring_frame(wantedFrame, wantedLen);
        return;
    }
    if (lastFrame && lastLen > 0) handle_ring_frame(lastFrame, lastLen);
}

// function:idle_draw_cb — GTK idle callback. runs on the GTK main thread,
// queues a redraw of g_drawingArea, then self-removes. used by decode_loop
// to schedule draws from the worker thread since GTK is not thread-safe.
// calls: gtk_widget_queue_draw.
static gboolean idle_draw_cb(gpointer user_data) {
    (void)user_data;
    gtk_widget_queue_draw(g_drawingArea);
    return G_SOURCE_REMOVE;
}

// function:decode_loop — background worker thread. does the ring walk + H.265
// decode + frame publish (all heavy work) OFF the GTK main thread. when a new
// frame lands in g_frameRgba, schedules a draw via g_idle_add so queue_draw
// runs safely on the GTK main thread. sleeps 2ms when idle. calls:
// handle_ring_frame, g_idle_add.
static void decode_loop() {
    while (g_decode_running.load()) {
        if (!g_ringPtr || g_ringSize <= STREAM_HEADER_SIZE) {
            usleep(2000);
            continue;
        }
        // read writePos FIRST — writer publishes it with a release fence before
        // updating the counter, so reading it first is safest on ARM
        uint32_t writePos = 0;
        memcpy(&writePos, g_ringPtr, 4);
        uint32_t headerCounter = 0;
        memcpy(&headerCounter, g_ringPtr + 4, 4);
        // defensive: if the block was wiped (counter < last seen), reset our
        // read position so we don't get stuck forever skipping future frames
        if (headerCounter < g_lastSeenCounter) {
            g_lastSeenCounter = 0;
            g_lastReadPos = 0;
            usleep(2000);
            continue;
        }
        if (writePos == g_lastReadPos && headerCounter == g_lastSeenCounter) {
            usleep(2000);
            continue;
        }
        g_lastSeenCounter = headerCounter;

        size_t ringSize = g_ringSize - STREAM_HEADER_SIZE;
        uint8_t* ring = g_ringPtr + STREAM_HEADER_SIZE;

        uint32_t pos = g_lastReadPos;
        while (pos != writePos) {
            if (pos + 4 > ringSize) { pos = 0; if (pos == writePos) break; }
            uint32_t frameLen = 0;
            memcpy(&frameLen, ring + pos, 4);
            if (frameLen == 0xFFFFFFFFu) {
                if (pos == 0) break;
                pos = 0;
                continue;
            }
            if (frameLen == 0 || frameLen > ringSize) break;
            pos += 4;
            if (pos + frameLen > ringSize) { pos = 0; if (pos == writePos) break; }
            handle_ring_frame(ring + pos, frameLen);
            pos += frameLen;
            if (pos >= ringSize) pos = 0;
        }
        g_lastReadPos = writePos;

        if (g_newFrame.exchange(false)) {
            g_idle_add(idle_draw_cb, nullptr);
        }
    }
}
// function:on_draw — Cairo draw callback, scales current frame to fit window preserving aspect, letterbox black. calls: nothing.
static gboolean on_draw(GtkWidget* widget, cairo_t* cr, gpointer user_data) {
    (void)user_data;
    GtkAllocation alloc;
    gtk_widget_get_allocation(widget, &alloc);
    int winW = alloc.width;
    int winH = alloc.height;

    cairo_set_source_rgb(cr, 0, 0, 0);
    cairo_paint(cr);

    // take a shared_ptr snapshot under mutex (refcount bump only, no data
    // copy), then paint from that snapshot outside the lock
    std::shared_ptr<std::vector<uint8_t>> frameRef;
    int fw = 0, fh = 0;
    {
        std::lock_guard<std::mutex> lock(g_frameMutex);
        if (!g_frameShared || g_frameShared->empty() || g_frameW <= 0 || g_frameH <= 0) return FALSE;
        frameRef = g_frameShared;
        fw = g_frameW;
        fh = g_frameH;
    }

    double scaleX = (double)winW / fw;
    double scaleY = (double)winH / fh;
    double scale = scaleX < scaleY ? scaleX : scaleY;
    int drawW = (int)(fw * scale);
    int drawH = (int)(fh * scale);
    if (drawW <= 0 || drawH <= 0) return FALSE;
    int offX = (winW - drawW) / 2;
    int offY = (winH - drawH) / 2;
    g_layoutScale = scale;
    g_layoutOffX = offX;
    g_layoutOffY = offY;
    g_layoutDrawW = drawW;
    g_layoutDrawH = drawH;

    // frameCopy is BGRA (non-premultiplied, alpha=255) — Cairo ARGB32 on LE
    // expects exactly B,G,R,A bytes in memory, so pass frameCopy directly,
    // skip the per-pixel swap loop and the temporary native buffer entirely.
    cairo_surface_t* surf = cairo_image_surface_create_for_data(
        frameRef->data(), CAIRO_FORMAT_ARGB32, fw, fh, fw * 4);
    cairo_save(cr);
    cairo_translate(cr, offX, offY);
    cairo_scale(cr, scale, scale);
    cairo_set_source_surface(cr, surf, 0, 0);
    cairo_pattern_set_filter(cairo_get_source(cr), CAIRO_FILTER_BILINEAR);
    cairo_paint(cr);
    cairo_restore(cr);
    cairo_surface_destroy(surf);
    return FALSE;
}

// function:main — parses argv, opens GTK window, maps block, starts poll timer. calls: gtk_init, map_block, render_last_frame, gtk_main.
int main(int argc, char** argv) {
    if (argc != 4 && argc != 5) {
        fprintf(stderr, "usage: %s <video|image> <raw|h265> <block> [wantedFrameId]\n", argv[0]);
        return 1;
    }
    g_mode = argv[1];
    g_codec = argv[2];
    g_blockName = argv[3];
    if (argc == 5) g_wantedFrameId = (uint32_t)strtoul(argv[4], nullptr, 10);

    if (g_mode != "video" && g_mode != "image") {
        fprintf(stderr, "mode must be video or image\n");
        return 1;
    }
    if (g_codec != "raw" && g_codec != "h265") {
        fprintf(stderr, "codec must be raw or h265\n");
        return 1;
    }

    gtk_init(&argc, &argv);

    GtkWidget* window = gtk_window_new(GTK_WINDOW_TOPLEVEL);
    std::string title = "PhoneView — " + g_mode + " / " + g_codec + " / " + g_blockName;
    gtk_window_set_title(GTK_WINDOW(window), title.c_str());
    gtk_window_set_default_size(GTK_WINDOW(window), 400, 900);
    gtk_window_set_resizable(GTK_WINDOW(window), TRUE);
    g_signal_connect(window, "destroy", G_CALLBACK(on_window_destroy), nullptr);

    g_drawingArea = gtk_drawing_area_new();
    gtk_container_add(GTK_CONTAINER(window), g_drawingArea);
    g_signal_connect(G_OBJECT(g_drawingArea), "draw", G_CALLBACK(on_draw), nullptr);
    if (g_mode == "video") {
        gtk_widget_add_events(g_drawingArea,
            GDK_POINTER_MOTION_MASK | GDK_BUTTON_PRESS_MASK | GDK_BUTTON_RELEASE_MASK);
        g_signal_connect(G_OBJECT(g_drawingArea), "motion-notify-event", G_CALLBACK(on_motion), nullptr);
        g_signal_connect(G_OBJECT(g_drawingArea), "button-press-event", G_CALLBACK(on_button_press), nullptr);
        g_signal_connect(G_OBJECT(g_drawingArea), "button-release-event", G_CALLBACK(on_button_release), nullptr);
    }

    gtk_widget_show_all(window);

    GdkDisplay* display = gdk_display_get_default();
    GdkMonitor* monitor = gdk_display_get_primary_monitor(display);
    if (!monitor) monitor = gdk_display_get_monitor(display, 0);
    GdkRectangle geom = {0};
    gdk_monitor_get_geometry(monitor, &geom);
    gint screenH = geom.height;
    gint screenW = geom.width;
    int targetH = screenH * 95 / 100;
    int targetW = targetH * 1080 / 2460;
    if (targetW > screenW * 90 / 100) {
        targetW = screenW * 90 / 100;
        targetH = targetW * 2460 / 1080;
    }
    gtk_window_resize(GTK_WINDOW(window), targetW, targetH);

    map_block();
    if (g_mode == "image") {
        if (g_wantedFrameId != 0) {
            // retry up to 3s for the exact requested frame to land in the ring
            for (int i = 0; i < 30; i++) {
                render_last_frame();
                if (g_frameShared) break;
                usleep(100000);
            }
        } else {
            render_last_frame();
        }
    }
    {
        uint32_t wp = 0;
        uint32_t cnt = 0;
        if (g_ringPtr) {
            memcpy(&wp, g_ringPtr, 4);
            memcpy(&cnt, g_ringPtr + 4, 4);
        }
        g_lastReadPos = wp;
        g_lastSeenCounter = cnt;
    }
    g_firstKeyframeSeen.store(false);
    if (g_newFrame.load()) gtk_widget_queue_draw(g_drawingArea);
    g_decode_thread = std::thread(decode_loop);

    gtk_main();

    g_decode_running.store(false);
    if (g_decode_thread.joinable()) g_decode_thread.join();

    if (g_decoder) h265_decoder_destroy(g_decoder);
    if (g_ringPtr) munmap(g_ringPtr, g_ringSize);
    return 0;
}