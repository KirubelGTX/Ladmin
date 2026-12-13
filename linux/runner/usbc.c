// usbc.c — PC userspace implementation of usbc.h using libusb async.
// Device 1d6b:0104, EP 0x81 (in), 0x01 (out). Two threads inside:
// event thread runs libusb_handle_events, send thread fills idle OUT
// transfers from send_buf. usbc_send appends + signals. usbc_recv blocks
// on recv_buf until one full [type][len][payload] message available.
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <unistd.h>
#include <errno.h>
#include <time.h>
#include <pthread.h>
#include <libusb-1.0/libusb.h>

#include "usbc.h"

#define VID             0x1d6b
#define PID             0x0104
#define EP_IN           0x81
#define EP_OUT          0x01
#define IFACE           0
#define XFER_SIZE       65536
#define SEND_POOL       16
#define RECV_POOL       8
#define SEND_BUF_SIZE   (4 * 1024 * 1024)
#define RECV_BUF_SIZE   (4 * 1024 * 1024)
#define HEADER_SIZE     5
#define MAX_MSG_LEN     (64 * 1024 * 1024)

static struct {
    libusb_context       *ctx;
    libusb_device_handle *h;
    volatile int          running;
    volatile int          shutting_down;

    pthread_mutex_t       send_lock;
    pthread_cond_t        send_cv;
    uint8_t              *send_data;
    size_t                send_size;
    size_t                send_start;
    size_t                send_end;
    struct libusb_transfer *send_xfer[SEND_POOL];
    int                    send_idle[SEND_POOL];
    pthread_t              send_thread;

    pthread_mutex_t       recv_lock;
    pthread_cond_t        recv_cv;
    uint8_t              *recv_data;
    size_t                recv_size;
    size_t                recv_start;
    size_t                recv_end;
    struct libusb_transfer *recv_xfer[RECV_POOL];
    pthread_t              event_thread;
} g;

// function:send_cb — send transfer done: mark idle, wake send thread. calls: pthread_cond_broadcast.
static void LIBUSB_CALL send_cb(struct libusb_transfer *t) {
    int idx = (int)(intptr_t)t->user_data;
    if (t->status == LIBUSB_TRANSFER_NO_DEVICE || t->status == LIBUSB_TRANSFER_ERROR) {
        pthread_mutex_lock(&g.send_lock);
        pthread_mutex_lock(&g.recv_lock);
        g.shutting_down = 1;
        pthread_cond_broadcast(&g.send_cv);
        pthread_cond_broadcast(&g.recv_cv);
        pthread_mutex_unlock(&g.recv_lock);
        pthread_mutex_unlock(&g.send_lock);
        return;
    }
    pthread_mutex_lock(&g.send_lock);
    g.send_idle[idx] = 1;
    pthread_cond_broadcast(&g.send_cv);
    pthread_mutex_unlock(&g.send_lock);
}

// function:recv_cb — recv transfer done: append bytes to recv_buf, wake recv waiters, resubmit. calls: memmove, pthread_cond_broadcast, libusb_submit_transfer.
static void LIBUSB_CALL recv_cb(struct libusb_transfer *t) {
    if (t->status == LIBUSB_TRANSFER_NO_DEVICE || t->status == LIBUSB_TRANSFER_ERROR) {
        pthread_mutex_lock(&g.recv_lock);
        g.shutting_down = 1;
        pthread_cond_broadcast(&g.recv_cv);
        pthread_mutex_unlock(&g.recv_lock);
        return;
    }
    if (t->status == LIBUSB_TRANSFER_COMPLETED && t->actual_length > 0) {
        pthread_mutex_lock(&g.recv_lock);
        size_t avail = g.recv_end - g.recv_start;
        if (g.recv_start > 0 && avail + (size_t)t->actual_length > g.recv_size - g.recv_start) {
            memmove(g.recv_data, g.recv_data + g.recv_start, avail);
            g.recv_start = 0;
            g.recv_end = avail;
        }
        if (g.recv_end + (size_t)t->actual_length <= g.recv_size) {
            memcpy(g.recv_data + g.recv_end, t->buffer, (size_t)t->actual_length);
            g.recv_end += (size_t)t->actual_length;
        }
        pthread_cond_broadcast(&g.recv_cv);
        pthread_mutex_unlock(&g.recv_lock);
    }
    if (g.running && !g.shutting_down) libusb_submit_transfer(t);
}

// function:event_thread_func — runs libusb_handle_events forever with 100ms tick. calls: libusb_handle_events_timeout.
static void *event_thread_func(void *arg) {
    (void)arg;
    while (g.running) {
        struct timeval tv = { 0, 100000 };
        libusb_handle_events_timeout(g.ctx, &tv);
    }
    return NULL;
}

// function:send_thread_func — drains send_buf into idle transfers, submits. waits on cv when no work. calls: memcpy, libusb_submit_transfer, pthread_cond_wait.
static void *send_thread_func(void *arg) {
    (void)arg;
    while (g.running) {
        pthread_mutex_lock(&g.send_lock);
        int filled = 0;
        for (int i = 0; i < SEND_POOL; i++) {
            if (!g.send_idle[i]) continue;
            size_t avail = g.send_end - g.send_start;
            if (avail == 0) break;
            size_t chunk = (avail < XFER_SIZE) ? avail : XFER_SIZE;
            memcpy(g.send_xfer[i]->buffer, g.send_data + g.send_start, chunk);
            g.send_xfer[i]->length = (int)chunk;
            g.send_idle[i] = 0;
            g.send_start += chunk;
            libusb_submit_transfer(g.send_xfer[i]);
            filled++;
        }
        if (g.send_start > 0 && g.send_start > g.send_size / 2) {
            size_t avail = g.send_end - g.send_start;
            memmove(g.send_data, g.send_data + g.send_start, avail);
            g.send_start = 0;
            g.send_end = avail;
        }
        if (filled == 0) pthread_cond_wait(&g.send_cv, &g.send_lock);
        pthread_mutex_unlock(&g.send_lock);
    }
    return NULL;
}

// function:usbc_init — libusb init, open, claim, alloc pools, start threads. 0 = success.
int usbc_init(void) {
    if (g.ctx) return 0;

    if (libusb_init(&g.ctx) < 0) return -EIO;
    g.h = libusb_open_device_with_vid_pid(g.ctx, VID, PID);
    if (!g.h) { libusb_exit(g.ctx); g.ctx = NULL; return -ENODEV; }
    if (libusb_kernel_driver_active(g.h, IFACE) == 1) libusb_detach_kernel_driver(g.h, IFACE);
    if (libusb_claim_interface(g.h, IFACE) < 0) {
        libusb_close(g.h); libusb_exit(g.ctx); g.ctx = NULL; return -EIO;
    }

    g.send_data = malloc(SEND_BUF_SIZE);
    g.recv_data = malloc(RECV_BUF_SIZE);
    if (!g.send_data || !g.recv_data) goto fail_bufs;
    g.send_size = SEND_BUF_SIZE; g.send_start = g.send_end = 0;
    g.recv_size = RECV_BUF_SIZE; g.recv_start = g.recv_end = 0;

    pthread_mutex_init(&g.send_lock, NULL);
    pthread_cond_init(&g.send_cv, NULL);
    pthread_mutex_init(&g.recv_lock, NULL);
    pthread_cond_init(&g.recv_cv, NULL);

    g.running = 1;
    g.shutting_down = 0;

    for (int i = 0; i < SEND_POOL; i++) {
        g.send_xfer[i] = libusb_alloc_transfer(0);
        uint8_t *b = malloc(XFER_SIZE);
        if (!g.send_xfer[i] || !b) goto fail_xfers;
        libusb_fill_bulk_transfer(g.send_xfer[i], g.h, EP_OUT, b, XFER_SIZE,
                                  send_cb, (void*)(intptr_t)i, 0);
        g.send_idle[i] = 1;
    }
    for (int i = 0; i < RECV_POOL; i++) {
        g.recv_xfer[i] = libusb_alloc_transfer(0);
        uint8_t *b = malloc(XFER_SIZE);
        if (!g.recv_xfer[i] || !b) goto fail_xfers;
        libusb_fill_bulk_transfer(g.recv_xfer[i], g.h, EP_IN, b, XFER_SIZE,
                                  recv_cb, NULL, 0);
        libusb_submit_transfer(g.recv_xfer[i]);
    }

    pthread_create(&g.event_thread, NULL, event_thread_func, NULL);
    pthread_create(&g.send_thread, NULL, send_thread_func, NULL);
    return 0;

fail_xfers:
    for (int i = 0; i < SEND_POOL; i++) {
        if (g.send_xfer[i]) { free(g.send_xfer[i]->buffer); libusb_free_transfer(g.send_xfer[i]); g.send_xfer[i] = NULL; }
    }
    for (int i = 0; i < RECV_POOL; i++) {
        if (g.recv_xfer[i]) { free(g.recv_xfer[i]->buffer); libusb_free_transfer(g.recv_xfer[i]); g.recv_xfer[i] = NULL; }
    }
    pthread_mutex_destroy(&g.send_lock); pthread_cond_destroy(&g.send_cv);
    pthread_mutex_destroy(&g.recv_lock); pthread_cond_destroy(&g.recv_cv);
fail_bufs:
    free(g.send_data); free(g.recv_data);
    libusb_release_interface(g.h, IFACE); libusb_close(g.h); libusb_exit(g.ctx);
    g.ctx = NULL; g.h = NULL;
    return -ENOMEM;
}

// function:usbc_send — frame message, append to send_buf, signal. waits if full. returns payload bytes.
int usbc_send(uint8_t type, const void *buf, size_t len) {
    if (!g.ctx) return -EBADF;
    if (len > MAX_MSG_LEN) return -EMSGSIZE;
    size_t framed = HEADER_SIZE + len;

    pthread_mutex_lock(&g.send_lock);
    if (g.shutting_down) { pthread_mutex_unlock(&g.send_lock); return -ESHUTDOWN; }

    while (g.send_end + framed > g.send_size) {
        size_t avail = g.send_end - g.send_start;
        if (g.send_start > 0) {
            memmove(g.send_data, g.send_data + g.send_start, avail);
            g.send_start = 0; g.send_end = avail;
        }
        if (g.send_end + framed > g.send_size) {
            if (g.shutting_down) { pthread_mutex_unlock(&g.send_lock); return -ESHUTDOWN; }
            pthread_cond_wait(&g.send_cv, &g.send_lock);
        }
    }

    g.send_data[g.send_end++] = type;
    g.send_data[g.send_end++] = (uint8_t)((len >> 24) & 0xFF);
    g.send_data[g.send_end++] = (uint8_t)((len >> 16) & 0xFF);
    g.send_data[g.send_end++] = (uint8_t)((len >>  8) & 0xFF);
    g.send_data[g.send_end++] = (uint8_t)( len        & 0xFF);
    if (len > 0) { memcpy(g.send_data + g.send_end, buf, len); g.send_end += len; }

    pthread_cond_broadcast(&g.send_cv);
    pthread_mutex_unlock(&g.send_lock);
    return (int)len;
}

// function:usbc_recv — block until one full framed message in recv_buf, extract it. returns payload bytes, 0 = EOF.
int usbc_recv(uint8_t *type, void *buf, size_t maxlen) {
    if (!g.ctx) return -EBADF;

    pthread_mutex_lock(&g.recv_lock);
    while (1) {
        if (g.shutting_down) { pthread_mutex_unlock(&g.recv_lock); return 0; }
        size_t avail = g.recv_end - g.recv_start;
        if (avail < HEADER_SIZE) { pthread_cond_wait(&g.recv_cv, &g.recv_lock); continue; }

        uint8_t *h = g.recv_data + g.recv_start;
        uint8_t t = h[0];
        uint32_t mlen = ((uint32_t)h[1] << 24) | ((uint32_t)h[2] << 16) |
                        ((uint32_t)h[3] <<  8) | (uint32_t)h[4];
        if (mlen > MAX_MSG_LEN) {
            g.recv_start = g.recv_end = 0;
            pthread_mutex_unlock(&g.recv_lock);
            return -EMSGSIZE;
        }
        if (avail < HEADER_SIZE + mlen) { pthread_cond_wait(&g.recv_cv, &g.recv_lock); continue; }

        size_t copy_len = (mlen < maxlen) ? mlen : maxlen;
        if (copy_len > 0) memcpy(buf, g.recv_data + g.recv_start + HEADER_SIZE, copy_len);
        if (type) *type = t;
        g.recv_start += HEADER_SIZE + mlen;
        if (g.recv_start == g.recv_end) { g.recv_start = g.recv_end = 0; }
        pthread_mutex_unlock(&g.recv_lock);
        return (int)mlen;
    }
}

// function:usbc_deinit — stop threads, cancel+free transfers, release iface, libusb exit.
void usbc_deinit(void) {
    if (!g.ctx) return;
    g.shutting_down = 1;
    g.running = 0;

    pthread_mutex_lock(&g.send_lock);  pthread_cond_broadcast(&g.send_cv);  pthread_mutex_unlock(&g.send_lock);
    pthread_mutex_lock(&g.recv_lock);  pthread_cond_broadcast(&g.recv_cv);  pthread_mutex_unlock(&g.recv_lock);

    pthread_join(g.send_thread, NULL);

    for (int i = 0; i < SEND_POOL; i++) {
        if (g.send_xfer[i] && !g.send_idle[i]) libusb_cancel_transfer(g.send_xfer[i]);
    }
    for (int i = 0; i < RECV_POOL; i++) {
        if (g.recv_xfer[i]) libusb_cancel_transfer(g.recv_xfer[i]);
    }
    for (int k = 0; k < 20; k++) {
        struct timeval tv = { 0, 50000 };
        libusb_handle_events_timeout(g.ctx, &tv);
    }
    pthread_join(g.event_thread, NULL);

    for (int i = 0; i < SEND_POOL; i++) {
        if (g.send_xfer[i]) { free(g.send_xfer[i]->buffer); libusb_free_transfer(g.send_xfer[i]); }
    }
    for (int i = 0; i < RECV_POOL; i++) {
        if (g.recv_xfer[i]) { free(g.recv_xfer[i]->buffer); libusb_free_transfer(g.recv_xfer[i]); }
    }
    pthread_mutex_destroy(&g.send_lock); pthread_cond_destroy(&g.send_cv);
    pthread_mutex_destroy(&g.recv_lock); pthread_cond_destroy(&g.recv_cv);
    free(g.send_data); free(g.recv_data);

    libusb_release_interface(g.h, IFACE);
    libusb_close(g.h);
    libusb_exit(g.ctx);
    memset(&g, 0, sizeof(g));
}