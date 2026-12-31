/*
 * q100_host.c - Headunit-side XG10 v1 host for the Q100 instrument vid10010 patch.
 *
 * Modes:
 *   q100_host --dir <dir>     stream *.jpg from directory at --fps
 *   q100_host --screen        capture the headunit screen (screencap raw) -> 1280x480 JPEG -> XG10
 *   q100_host --sr            SR-only PiP: capture autoivi SR area -> scale/tint -> composite
 *                             into the 400x384 centre hole (keeps AWTK layer1 on top) -> XG10
 *   q100_host --srfull        SR full-screen background: capture autoivi SR area -> cover-fill /
 *                             dim / purple-tint -> 1280x480 JPEG -> XG10 START keep_layer1=2
 *                             (instrument luma-keys AWTK layer1 and shows this as bottom layer)
 *
 * --sr options: --sr-base <raw RGB 400x384> --sr-mask <raw u8 400x384> --sr-gain R G B (x256, default 364 348 499 = purple tint)
 * --srfull options: --sr-gain R G B (x256) --sf-th <luma-key th 1..255, default 110>
 *                   --sf-dim <bg brightness %, default 46> --sf-vig <side darkening %, default 55>
 *                   --sf-top <top row in 2249-high cover image, default 1281>
 *
 * Always: listen 0.0.0.0:<port> (default 10010) -> accept instrument -> read hello ->
 *   SET_GATE(enable=1) -> START_SESSION -> stream -> STOP_SESSION -> SET_GATE(enable=0).
 *
 * Options: --port N  --fps N  --seconds N  --quality N  --save <file>  --no-gate-off
 *
 * Build (zig cc): see build_host.ps1 / build_host.sh in this directory.
 */
#include <arpa/inet.h>
#include <errno.h>
#include <math.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define STB_IMAGE_WRITE_IMPLEMENTATION
#include "stb_image_write.h"

#define XG10_MAGIC          0x30314758U
#define XG10_VERSION        1U
#define MSG_HELLO_TELEMETRY 0x01U
#define MSG_START_SESSION   0x10U
#define MSG_STOP_SESSION    0x11U
#define MSG_PING            0x12U
#define MSG_SET_GATE        0x14U
#define MSG_VIDEO_MJPEG     0x21U
#define MSG_ACK             0x81U
#define SET_GATE_MAGIC      0x00CCFFEEU
#define FLAG_WANT_ACK       0x0004U
#define MAX_JPEG_SIZE       393216U

#define OUT_W 1280
#define OUT_H 480

/* ---- SR PiP mode geometry (all in 1920x1080 headunit screenshot coords) ---- */
#define HOLE_X   440
#define HOLE_Y   96
#define HOLE_W   400
#define HOLE_H   384
#define SR_SX0   102
#define SR_SY0   96
#define SR_SX1   604
#define SR_SY1   978
#define SR_SW    348
#define SR_SH    611
#define SR_OX    14
#define SR_OY    (-132)

typedef struct __attribute__((packed)) {
    uint32_t magic;
    uint8_t  version;
    uint8_t  msg_type;
    uint16_t flags;
    uint32_t seq;
    uint32_t payload_len;
    uint32_t crc32;
} xg10_hdr_t;

typedef struct __attribute__((packed)) {
    uint16_t screen_w, screen_h;
    uint32_t caps;
    uint32_t free_heap, min_ever_heap, alloc_count, free_count, uptime_ticks;
    uint32_t vbuf0_addr, vbuf0_state, vbuf1_addr, vbuf1_state;
    uint32_t reconnects, decoded_frames;
    uint8_t  anim_done, active_mode;
    uint16_t err_frames;
} xg10_telemetry_t;

typedef struct __attribute__((packed)) {
    uint8_t req_type, err_code;
    uint16_t reserved;
    uint32_t free_heap, min_ever_heap, uptime_ticks;
} xg10_ack_t;

typedef struct __attribute__((packed)) {
    uint16_t x, y;
    uint8_t keep_layer1, l1_alpha, l0_alpha, flags;
    uint32_t blend_reg;
} xg10_start_cfg_t;

typedef struct __attribute__((packed)) {
    uint32_t magic;
    uint8_t enable, play_splash;
    uint16_t reserved;
} xg10_set_gate_t;

static volatile sig_atomic_t g_stop = 0;
static void on_sig(int s) { (void)s; g_stop = 1; }
/* v17f (2026-12-29): --trace <file> per-frame timing log: "t_ms dt_ms cap_ms comp_ms" per sent frame */
static FILE *g_trace = NULL; static uint64_t g_trace_t0 = 0, g_trace_last = 0;
static double g_tr_cap = 0, g_tr_comp = 0, g_tr_snd = 0;
/* v18 (2026-12-29): timestamps for TELEM/STAT prints so log lines can be lined up with wall/uptime */
static uint64_t g_run_t0_us = 0; static uint64_t g_telem_prev_us = 0;
/* v20 (2026-12-29): srvd frame-starve diagnostics.  When SrVd/autoivi stops producing frames the
 * capture call blocks (5 s socket timeout) and the main loop used to `continue` silently, so
 * run_boot.log went stale and nobody could tell whether host or source stalled.  Log once per
 * second of stall (flush) + one line on resume.  Watchdog heartbeat is trace.log mtime (written
 * once per sent frame), NOT run_boot.log, so these lines do not mask a stall. */
static int g_cap_stall = 0; static uint64_t g_cap_stall_t0 = 0, g_cap_stall_last_sec = 0; static uint32_t g_cap_fail = 0;

static uint64_t now_us(void) {
    struct timeval tv; gettimeofday(&tv, NULL);
    return (uint64_t)tv.tv_sec * 1000000ULL + (uint64_t)tv.tv_usec;
}

static int send_all(int fd, const void *buf, size_t len) {
    const uint8_t *p = (const uint8_t *)buf; size_t off = 0;
    while (off < len) {
        ssize_t r = send(fd, p + off, len - off, MSG_NOSIGNAL);
        if (r <= 0) { if (r < 0 && errno == EINTR) continue; return -1; }
        off += (size_t)r;
    }
    return 0;
}

static int recv_exact(int fd, void *buf, size_t len, int timeout_ms) {
    uint8_t *p = (uint8_t *)buf; size_t off = 0;
    while (off < len) {
        fd_set rfds; FD_ZERO(&rfds); FD_SET(fd, &rfds);
        struct timeval tv; tv.tv_sec = timeout_ms / 1000; tv.tv_usec = (timeout_ms % 1000) * 1000;
        int sr = select(fd + 1, &rfds, NULL, NULL, &tv);
        if (sr < 0) { if (errno == EINTR) continue; return -1; }
        if (sr == 0) return 0;
        ssize_t r = recv(fd, p + off, len - off, 0);
        if (r <= 0) return -1;
        off += (size_t)r;
    }
    return 1;
}

static int send_pkt(int fd, uint8_t msg_type, uint16_t flags, uint32_t seq,
                    const void *payload, uint32_t plen) {
    xg10_hdr_t h;
    memset(&h, 0, sizeof(h));
    h.magic = XG10_MAGIC; h.version = XG10_VERSION; h.msg_type = msg_type;
    h.flags = flags; h.seq = seq; h.payload_len = plen;
    if (send_all(fd, &h, sizeof(h)) < 0) return -1;
    if (plen > 0 && payload != NULL && send_all(fd, payload, plen) < 0) return -1;
    return 0;
}

/* returns: 1 = waited ack found (out_err filled), 0 = timeout, -1 = conn error.
 * wait_ack_type < 0: just drain for wait_ms and return 1. */
static int drain_rx(int fd, int wait_ms, int wait_ack_type, uint8_t *out_err) {
    uint64_t deadline = now_us() + (uint64_t)wait_ms * 1000ULL;
    for (;;) {
        int rem_ms;
        if (wait_ms <= 0 && wait_ack_type < 0) {
            rem_ms = 0;
        } else {
            uint64_t t = now_us();
            if (t >= deadline) return (wait_ack_type >= 0) ? 0 : 1;
            rem_ms = (int)((deadline - t) / 1000ULL);
            if (rem_ms <= 0) rem_ms = 1;
        }
        fd_set rfds; FD_ZERO(&rfds); FD_SET(fd, &rfds);
        struct timeval tv; tv.tv_sec = rem_ms / 1000; tv.tv_usec = (rem_ms % 1000) * 1000;
        int sr = select(fd + 1, &rfds, NULL, NULL, &tv);
        if (sr < 0) { if (errno == EINTR) continue; return -1; }
        if (sr == 0) return (wait_ack_type >= 0) ? 0 : 1;
        xg10_hdr_t h;
        int rr = recv_exact(fd, &h, sizeof(h), 1000);
        if (rr <= 0) return -1;
        if (h.magic != XG10_MAGIC || h.payload_len > 4096) return -1;
        uint8_t body[4096];
        if (h.payload_len > 0 && recv_exact(fd, body, h.payload_len, 1000) <= 0) return -1;
        if (h.msg_type == MSG_HELLO_TELEMETRY && h.payload_len == sizeof(xg10_telemetry_t)) {
            xg10_telemetry_t t; memcpy(&t, body, sizeof(t));
            uint64_t tu = now_us();
            double tt = g_run_t0_us ? (double)(tu - g_run_t0_us) / 1e6 : 0.0;
            double tgap = g_telem_prev_us ? (double)(tu - g_telem_prev_us) / 1000.0 : 0.0;
            g_telem_prev_us = tu;
            printf("[TELEM] t=%.2f gap=%.0f seq=%u %ux%u caps=0x%x mode=%u allow=%u anim=%u free=%u%% dec=%u err=%u vbuf=[%u,%u] mfc=%u vs=%u cut=%u push=%u cutmax=%u\n",
                   tt, tgap,
                   h.seq, t.screen_w, t.screen_h, t.caps, t.active_mode & 3,
                   (t.active_mode >> 7) & 1, t.anim_done, t.free_heap, t.decoded_frames,
                   t.err_frames, t.vbuf0_state, t.vbuf1_state,
                   t.vbuf0_addr, t.vbuf1_addr, t.min_ever_heap, t.alloc_count, t.free_count); /* v19: v15 split timers */
            fflush(stdout);
        } else if (h.msg_type == MSG_ACK && h.payload_len == sizeof(xg10_ack_t)) {
            xg10_ack_t a; memcpy(&a, body, sizeof(a));
            printf("[ACK]   seq=%u req=0x%02x err=%u free=%u ticks=%u\n",
                   h.seq, a.req_type, a.err_code, a.free_heap, a.uptime_ticks);
            fflush(stdout);
            if (wait_ack_type >= 0 && a.req_type == (uint8_t)wait_ack_type) {
                if (out_err) *out_err = a.err_code;
                return 1;
            }
        }
        if (wait_ms <= 0 && wait_ack_type < 0) return 1; /* non-blocking drain is one pass */
    }
}

/* ---------------- screen capture (screencap raw) ---------------- */

static uint8_t *g_raw = NULL; static size_t g_raw_cap = 0;
/* v21: two compose buffers (ping-pong with the encoder thread) - no per-frame 1.8MB memcpy. */
static uint8_t g_rgb_buf[2][OUT_W * OUT_H * 3];
static uint8_t *g_rgb = g_rgb_buf[0];

static int capture_screen(int *out_w, int *out_h) {
    FILE *fp = popen("/system/bin/screencap", "r");
    if (!fp) { perror("popen screencap"); return -1; }
    uint8_t hdr[16];
    size_t n = fread(hdr, 1, 16, fp);
    if (n != 16) { fprintf(stderr, "screencap: short header (%zu)\n", n); pclose(fp); return -1; }
    uint32_t W, H, F, DS;
    memcpy(&W, hdr, 4); memcpy(&H, hdr + 4, 4); memcpy(&F, hdr + 8, 4); memcpy(&DS, hdr + 12, 4);
    if (W == 0 || H == 0 || W > 4096 || H > 4096 || F != 1) {
        fprintf(stderr, "screencap: unexpected fmt w=%u h=%u f=%u ds=%u\n", W, H, F, DS);
        pclose(fp); return -1;
    }
    size_t sz = (size_t)W * H * 4;
    if (sz > g_raw_cap) {
        uint8_t *p = (uint8_t *)realloc(g_raw, sz);
        if (!p) { pclose(fp); return -1; }
        g_raw = p; g_raw_cap = sz;
    }
    size_t got = 0;
    while (got < sz) {
        size_t r = fread(g_raw + got, 1, sz - got, fp);
        if (r == 0) break;
        got += r;
    }
    pclose(fp);
    if (got != sz) { fprintf(stderr, "screencap: short read %zu/%zu\n", got, sz); return -1; }
    *out_w = (int)W; *out_h = (int)H;
    return 0;
}

/* ---------------- srvd frame source: SrVd.java (headless virtual display) ---------------- */
static int g_srvd_fd = -1;
static const char *g_srvd_addr = NULL;
static uint32_t g_srvd_sq = 0;

static int srvd_open(const char *addr) {
    char host[64]; int port = 9998;
    const char *c = strchr(addr, ':');
    if (c) {
        size_t hl = (size_t)(c - addr); if (hl > 63) hl = 63;
        memcpy(host, addr, hl); host[hl] = 0; port = atoi(c + 1);
    } else { strncpy(host, addr, 63); host[63] = 0; }
    for (int i = 0; i < 60; i++) {
        int fd = socket(AF_INET, SOCK_STREAM, 0);
        if (fd >= 0) {
            struct sockaddr_in sa; memset(&sa, 0, sizeof(sa));
            sa.sin_family = AF_INET; sa.sin_port = htons((uint16_t)port);
            if (inet_pton(AF_INET, host, &sa.sin_addr) == 1 &&
                connect(fd, (struct sockaddr *)&sa, sizeof(sa)) == 0) {
                int one = 1; setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
                return fd;
            }
            close(fd);
        }
        usleep(200000);
    }
    return -1;
}

static int capture_srvd(int *out_w, int *out_h) {
    uint8_t hdr[16];
    if (recv_exact(g_srvd_fd, hdr, 16, 5000) != 1) return -1;
    uint32_t magic, w, h, sq;
    memcpy(&magic, hdr, 4); memcpy(&w, hdr + 4, 4); memcpy(&h, hdr + 8, 4); memcpy(&sq, hdr + 12, 4);
    g_srvd_sq = sq;
    if (magic != 0x53525631u || w == 0 || h == 0 || w > 4096 || h > 4096) {
        fprintf(stderr, "srvd: bad hdr magic=%08x w=%u h=%u\n", magic, w, h); return -1;
    }
    size_t sz = (size_t)w * h * 4;
    if (sz > g_raw_cap) {
        uint8_t *p = (uint8_t *)realloc(g_raw, sz);
        if (!p) return -1;
        g_raw = p; g_raw_cap = sz;
    }
    if (recv_exact(g_srvd_fd, g_raw, sz, 5000) != 1) return -1;
    *out_w = (int)w; *out_h = (int)h;
    return 0;
}

static int capture_frame(int *out_w, int *out_h) {
    if (g_srvd_fd >= 0) return capture_srvd(out_w, out_h);
    return capture_screen(out_w, out_h);
}

/* crop center band to 8:3, nearest-neighbour resize to 1280x480, RGBA -> RGB */
static void convert_to_rgb(const uint8_t *raw, int W, int H) {
    int cw, ch, x0 = 0, y0 = 0;
    if (W * OUT_H > H * OUT_W) {          /* source wider than target: crop width */
        ch = H; cw = (H * OUT_W) / OUT_H; x0 = (W - cw) / 2;
    } else {                              /* source taller: crop height */
        cw = W; ch = (W * OUT_H) / OUT_W; y0 = (H - ch) / 2;
    }
    uint8_t *dst = g_rgb;
    for (int y = 0; y < OUT_H; y++) {
        int sy = y0 + (y * ch) / OUT_H;
        const uint8_t *row = raw + ((size_t)sy * W) * 4;
        for (int x = 0; x < OUT_W; x++) {
            int sx = x0 + (x * cw) / OUT_W;
            const uint8_t *p = row + (size_t)sx * 4;
            dst[0] = p[0]; dst[1] = p[1]; dst[2] = p[2];
            dst += 3;
        }
    }
}

typedef struct { uint8_t *buf; size_t len, cap; } membuf_t;
static void mb_write(void *ctx, void *data, int size) {
    membuf_t *m = (membuf_t *)ctx;
    if (m->len + (size_t)size > m->cap) {
        size_t nc = m->cap ? m->cap * 2 : (512u * 1024u);
        while (nc < m->len + (size_t)size) nc *= 2;
        uint8_t *p = (uint8_t *)realloc(m->buf, nc);
        if (!p) return;
        m->buf = p; m->cap = nc;
    }
    memcpy(m->buf + m->len, data, (size_t)size);
    m->len += (size_t)size;
}

static membuf_t g_mb = {0, 0, 0};

static int encode_jpeg_buf(int quality, int w, int h, const uint8_t * rgb, uint8_t **out, size_t *out_len) {
    g_mb.len = 0;
    if (!stbi_write_jpg_to_func(mb_write, &g_mb, w, h, 3, rgb, quality)) return -1;
    *out = g_mb.buf; *out_len = g_mb.len;
    return 0;
}

static int encode_jpeg(int quality, uint8_t **out, size_t *out_len) {
    return encode_jpeg_buf(quality, OUT_W, OUT_H, g_rgb, out, out_len);
}

/* ---------------- v15: async JPEG encode worker (pipeline with capture+compose) ----------------
 * Goal: raise throughput from ~25fps (40ms/frame single thread: compose 20ms + encode 18ms) to
 * 30fps (source cadence) without extra latency-sensitive work on the main loop.
 * Flow (1-frame delay, v21 ping-pong zero-copy): main captures+composes frame k into g_rgb ->
 * hands that buffer to g_enc_in and swaps g_rgb to the other buffer -> worker encodes in
 * parallel -> at the next iteration main picks up g_enc_out (jpeg of frame k-1) and sends it. */
static pthread_mutex_t g_enc_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_enc_cv = PTHREAD_COND_INITIALIZER;
static pthread_t g_enc_th;
static int g_enc_req = 0, g_enc_state = 0, g_enc_thread = 0, g_use_enc_thread = 0;
static int g_enc_q = 50;
static uint8_t *g_enc_in = NULL;
static uint8_t *g_enc_out = NULL;
static size_t g_enc_out_len = 0;
static uint64_t g_enc_sum_us = 0;

static void *enc_worker(void *arg) {
    (void)arg;
    for (;;) {
        pthread_mutex_lock(&g_enc_mu);
        while (!g_enc_req) pthread_cond_wait(&g_enc_cv, &g_enc_mu);
        g_enc_req = 0; g_enc_state = 1;
        pthread_mutex_unlock(&g_enc_mu);

        uint64_t te0 = now_us();
        uint8_t *jp = NULL; size_t jl = 0;
        int r = encode_jpeg_buf(g_enc_q, OUT_W, OUT_H, g_enc_in, &jp, &jl);
        uint64_t te1 = now_us();
        /* v16 fix: encode_jpeg_buf returns the shared g_mb scratch buffer; the main thread sends
         * the previous frame while this thread already starts the next encode, so sending from
         * g_mb directly lets the next encode overwrite bytes mid-send (corrupt JPEG ->
         * instrument ERR_DECODE_FAIL -> one-frame flash). Hand off an independent heap copy. */
        uint8_t *own = NULL; size_t own_len = 0;
        if (r >= 0 && jl > 0) {
            own = (uint8_t *)malloc(jl);
            if (own) { memcpy(own, jp, jl); own_len = jl; }
        }

        pthread_mutex_lock(&g_enc_mu);
        free(g_enc_out);
        g_enc_out = own;
        g_enc_out_len = own_len;
        g_enc_sum_us += te1 - te0;
        g_enc_state = own ? 2 : 3;
        pthread_cond_broadcast(&g_enc_cv);
        pthread_mutex_unlock(&g_enc_mu);
    }
    return NULL;
}

/* ---------------- SR PiP mode ---------------- */

static uint8_t g_sr_small[SR_SW * SR_SH * 3];
static uint8_t g_sr_base[HOLE_W * HOLE_H * 3];
static uint8_t g_sr_mask[HOLE_W * HOLE_H];
static uint8_t g_hole_rgb[HOLE_W * HOLE_H * 3];
static int g_gain256[3] = { 364, 348, 499 };   /* 1.42 / 1.36 / 1.95 = purple tint */

static int load_exact(const char *path, uint8_t *dst, size_t n) {
    FILE *f = fopen(path, "rb");
    if (!f) { perror(path); return -1; }
    size_t got = fread(dst, 1, n, f);
    fclose(f);
    if (got != n) { fprintf(stderr, "%s: short read %zu/%zu\n", path, got, n); return -1; }
    return 0;
}

/* crop SR area (SR_SX0..SR_SX1, SR_SY0..SR_SY1) from RGBA screencap, bilinear scale to SR_SW x SR_SH RGB */
static void sr_scale_from_screen(const uint8_t *raw, int W, int H) {
    const int CW = SR_SX1 - SR_SX0, CH = SR_SY1 - SR_SY0;
    for (int y = 0; y < SR_SH; y++) {
        double fy = ((double)y + 0.5) * (double)CH / (double)SR_SH - 0.5;
        int y0 = (int)floor(fy);
        double ty = fy - (double)y0;
        if (y0 < 0) { y0 = 0; ty = 0.0; }
        int y1 = y0 + 1; if (y1 >= CH) y1 = CH - 1;
        for (int x = 0; x < SR_SW; x++) {
            double fx = ((double)x + 0.5) * (double)CW / (double)SR_SW - 0.5;
            int x0 = (int)floor(fx);
            double tx = fx - (double)x0;
            if (x0 < 0) { x0 = 0; tx = 0.0; }
            int x1 = x0 + 1; if (x1 >= CW) x1 = CW - 1;
            const uint8_t *p00 = raw + ((size_t)(SR_SY0 + y0) * (size_t)W + (size_t)(SR_SX0 + x0)) * 4;
            const uint8_t *p10 = raw + ((size_t)(SR_SY0 + y0) * (size_t)W + (size_t)(SR_SX0 + x1)) * 4;
            const uint8_t *p01 = raw + ((size_t)(SR_SY0 + y1) * (size_t)W + (size_t)(SR_SX0 + x0)) * 4;
            const uint8_t *p11 = raw + ((size_t)(SR_SY0 + y1) * (size_t)W + (size_t)(SR_SX0 + x1)) * 4;
            uint8_t *d = g_sr_small + ((size_t)y * SR_SW + (size_t)x) * 3;
            for (int c = 0; c < 3; c++) {
                double top = (double)p00[c] * (1.0 - tx) + (double)p10[c] * tx;
                double bot = (double)p01[c] * (1.0 - tx) + (double)p11[c] * tx;
                double v = top * (1.0 - ty) + bot * ty;
                int iv = (int)(v + 0.5);
                d[c] = (uint8_t)(iv < 0 ? 0 : (iv > 255 ? 255 : iv));
            }
        }
    }
}

/* composite: hole = base*(1-m) + clamp(sr*gain)*m */
static void sr_compose_hole(void) {
    for (int y = 0; y < HOLE_H; y++) {
        int sy = y - SR_OY;
        for (int x = 0; x < HOLE_W; x++) {
            size_t i = (size_t)y * HOLE_W + (size_t)x;
            int m = g_sr_mask[i];
            int sx = x - SR_OX;
            if (m == 0) {
                g_hole_rgb[i * 3 + 0] = g_sr_base[i * 3 + 0];
                g_hole_rgb[i * 3 + 1] = g_sr_base[i * 3 + 1];
                g_hole_rgb[i * 3 + 2] = g_sr_base[i * 3 + 2];
                continue;
            }
            int sv[3] = { 0, 0, 0 };
            if (sx >= 0 && sx < SR_SW && sy >= 0 && sy < SR_SH) {
                const uint8_t *p = g_sr_small + ((size_t)sy * SR_SW + (size_t)sx) * 3;
                for (int c = 0; c < 3; c++) {
                    int v = (p[c] * g_gain256[c]) >> 8;
                    sv[c] = v > 255 ? 255 : v;
                }
            }
            for (int c = 0; c < 3; c++) {
                int v = (g_sr_base[i * 3 + c] * (255 - m) + sv[c] * m + 127) / 255;
                g_hole_rgb[i * 3 + c] = (uint8_t)v;
            }
        }
    }
}

/* ---------------- SR full-screen background mode (keep_layer1=2 luma-key) ---------------- */
/* Two layouts:
 *  fit (default): SR 502x882 crop scaled by ~0.6923 -> 348x611, centered at x=466, oy=-103
 *                  (self car ~72px wide = stock car size), sides filled with a smooth
 *                  gray fade derived from the SR edge column (no zoom, scene readable).
 *  cover (--sf-cover, old): scale SR to cover 1280 wide then cut a 480-row band. */
static int g_sf_sx0 = 102, g_sf_sy0 = 96, g_sf_sx1 = 604, g_sf_sy1 = 978;  /* SR crop on source screen (remote/projection coords) */
#define SF_CH    (g_sf_sy1 - g_sf_sy0)
#define SF_CW    (g_sf_sx1 - g_sf_sx0)
#define SF_COVER_W 1280
#define SF_COVER_H 2249              /* round(882 * 1280 / 502) */
#define SF_FIT_SW  348               /* round(502 * 72/104) */
#define SF_FIT_SH  611
#define SF_FIT_X0  466               /* (1280 - 348)/2 */
static int g_sf_fit = 1;             /* 1 = fit centered + gray sides, 0 = old cover */
static int g_sf_native = 0;          /* 1 = SR source is already a full 1280x480 frame: only gain/dim, no crop/scale */
static int g_sf_portrait = 0;        /* v17 (2026-12-29): SR virtual display is portrait 468x480, 1:1 centred + feathered blur edges */
static int g_sf_fit_oy = -103;       /* scaled SR top relative to canvas top */
static int g_sf_side_w = 170;        /* width(px) where SR edge color fades to gray */
static int g_sf_side_dark = 70;      /* percent darkening at far screen edge */
static int g_sf_top = 1281;          /* cover mode: top row of the 480 band in cover coords */
static int g_sf_th = 110;            /* luma-key threshold passed as l0_alpha (1..255) */
static int g_sf_dim = 46;            /* background brightness percent (cover) */
static int g_sf_dim_set = 0;         /* --sf-dim explicitly given */
static int g_sf_vig = 55;            /* cover mode: extra darkening percent at far left/right */
static uint16_t g_sf_xmul[3][OUT_W];
static int g_sf_x0[OUT_W], g_sf_x1[OUT_W], g_sf_tx[OUT_W];
static int g_sf_y0[OUT_H], g_sf_y1[OUT_H], g_sf_ty[OUT_H];
static int g_ff_x0[OUT_W], g_ff_x1[OUT_W], g_ff_tx[OUT_W];
static int g_ff_y0[OUT_H], g_ff_y1[OUT_H], g_ff_ty[OUT_H];
static float g_ff_el[OUT_H][3], g_ff_er[OUT_H][3];

static void sf_fit_build(void) {
    double sx = (double)SF_CW / (double)SF_FIT_SW;
    double sy = (double)SF_CH / (double)SF_FIT_SH;
    for (int x = SF_FIT_X0; x < SF_FIT_X0 + SF_FIT_SW; x++) {
        double fx = (double)g_sf_sx0 + ((double)(x - SF_FIT_X0) + 0.5) * sx - 0.5;
        int x0 = (int)floor(fx);
        double tx = fx - (double)x0;
        if (x0 < g_sf_sx0) { x0 = g_sf_sx0; tx = 0.0; }
        int x1 = x0 + 1; if (x1 > g_sf_sx1 - 1) x1 = g_sf_sx1 - 1;
        g_ff_x0[x] = x0; g_ff_x1[x] = x1;
        g_ff_tx[x] = (int)(tx * 256.0 + 0.5);
    }
    for (int y = 0; y < OUT_H; y++) {
        double fy = (double)g_sf_sy0 + ((double)y - (double)g_sf_fit_oy + 0.5) * sy - 0.5;
        int y0 = (int)floor(fy);
        double ty = fy - (double)y0;
        if (y0 < g_sf_sy0) { y0 = g_sf_sy0; ty = 0.0; }
        int y1 = y0 + 1; if (y1 > g_sf_sy1 - 1) y1 = g_sf_sy1 - 1;
        g_ff_y0[y] = y0; g_ff_y1[y] = y1;
        g_ff_ty[y] = (int)(ty * 256.0 + 0.5);
    }
}

/* fit layout: SR centered + edge-derived gray gradient on both sides */
static void sf_compose_fit(const uint8_t *raw, int W) {
    const int X0 = SF_FIT_X0, X1 = SF_FIT_X0 + SF_FIT_SW;
    /* 1) center block: bilinear from screen with gain*dim */
    for (int y = 0; y < OUT_H; y++) {
        const uint8_t *r0 = raw + (size_t)g_ff_y0[y] * (size_t)W * 4;
        const uint8_t *r1 = raw + (size_t)g_ff_y1[y] * (size_t)W * 4;
        int ty = g_ff_ty[y], ity = 256 - ty;
        uint8_t *dst = g_rgb + (size_t)y * OUT_W * 3;
        for (int x = X0; x < X1; x++) {
            const uint8_t *p00 = r0 + (size_t)g_ff_x0[x] * 4;
            const uint8_t *p10 = r0 + (size_t)g_ff_x1[x] * 4;
            const uint8_t *p01 = r1 + (size_t)g_ff_x0[x] * 4;
            const uint8_t *p11 = r1 + (size_t)g_ff_x1[x] * 4;
            int tx = g_ff_tx[x], itx = 256 - tx;
            for (int c = 0; c < 3; c++) {
                int a = p00[c] * itx + p10[c] * tx;
                int b = p01[c] * itx + p11[c] * tx;
                int v = (a * ity + b * ty) >> 16;
                int m = (g_gain256[c] * g_sf_dim) >> 8;
                int o = (v * m) >> 8;
                dst[x * 3 + c] = (uint8_t)(o > 255 ? 255 : o);
            }
        }
    }
    /* 2) edge profiles: average of 4 outermost columns each side, then box blur along y */
    for (int y = 0; y < OUT_H; y++) {
        const uint8_t *dst = g_rgb + (size_t)y * OUT_W * 3;
        for (int c = 0; c < 3; c++) {
            int sl = 0, sr = 0;
            for (int k = 0; k < 4; k++) {
                sl += dst[(X0 + k) * 3 + c];
                sr += dst[(X1 - 1 - k) * 3 + c];
            }
            g_ff_el[y][c] = (float)sl * 0.25f;
            g_ff_er[y][c] = (float)sr * 0.25f;
        }
    }
    for (int pass = 0; pass < 2; pass++) {
        static float tl[OUT_H][3], tr[OUT_H][3];
        const int R = 36;
        for (int c = 0; c < 3; c++) {
            double acc = 0.0;
            for (int y = -R; y <= R; y++) {
                int yy = y < 0 ? 0 : (y >= OUT_H ? OUT_H - 1 : y);
                acc += g_ff_el[yy][c];
            }
            for (int y = 0; y < OUT_H; y++) {
                tl[y][c] = (float)(acc / (2 * R + 1));
                int yo = y - R; if (yo < 0) yo = 0;
                int yn = y + R + 1; if (yn >= OUT_H) yn = OUT_H - 1;
                acc += g_ff_el[yn][c] - g_ff_el[yo][c];
            }
            acc = 0.0;
            for (int y = -R; y <= R; y++) {
                int yy = y < 0 ? 0 : (y >= OUT_H ? OUT_H - 1 : y);
                acc += g_ff_er[yy][c];
            }
            for (int y = 0; y < OUT_H; y++) {
                tr[y][c] = (float)(acc / (2 * R + 1));
                int yo = y - R; if (yo < 0) yo = 0;
                int yn = y + R + 1; if (yn >= OUT_H) yn = OUT_H - 1;
                acc += g_ff_er[yn][c] - g_ff_er[yo][c];
            }
        }
        memcpy(g_ff_el, tl, sizeof(tl));
        memcpy(g_ff_er, tr, sizeof(tr));
    }
    /* 3) side fill: near edge keep edge color, fade to neutral gray, then darken to screen edge */
    const int W1 = g_sf_side_w > 8 ? g_sf_side_w : 8;
    const float dark = (float)g_sf_side_dark / 100.0f;
    for (int y = 0; y < OUT_H; y++) {
        uint8_t *dst = g_rgb + (size_t)y * OUT_W * 3;
        for (int side = 0; side < 2; side++) {
            for (int d = 1; d < X0; d++) {
                int x = side == 0 ? (X0 - d) : (X1 - 1 + d);
                const float *e = side == 0 ? g_ff_el[y] : g_ff_er[y];
                float v = (float)d / (float)W1; if (v > 1.0f) v = 1.0f;
                float k = v * v * (3.0f - 2.0f * v);         /* edge color -> gray */
                float fv = (float)(d - 40) / (float)(X0 - 40);
                if (fv < 0.0f) fv = 0.0f; if (fv > 1.0f) fv = 1.0f;
                float fs = fv * fv * (3.0f - 2.0f * fv);
                float fade = 1.0f - dark * fs;               /* darken toward screen edge */
                float lum = 0.30f * e[0] + 0.59f * e[1] + 0.11f * e[2];
                for (int c = 0; c < 3; c++) {
                    float g = lum * (c == 2 ? 1.04f : 1.0f);
                    float o = ((1.0f - k) * e[c] + k * g) * fade;
                    dst[x * 3 + c] = (uint8_t)(o < 0.0f ? 0 : (o > 255.0f ? 255 : (int)(o + 0.5f)));
                }
            }
        }
    }
}

static void sf_build_tables(void) {
    if (g_sf_fit) { sf_fit_build(); return; }
    double sx_scale = (double)SF_CW / (double)SF_COVER_W;
    double sy_scale = (double)SF_CH / (double)SF_COVER_H;
    for (int x = 0; x < OUT_W; x++) {
        double fx = (double)g_sf_sx0 + ((double)x + 0.5) * sx_scale - 0.5;
        int x0 = (int)floor(fx);
        double tx = fx - (double)x0;
        if (x0 < g_sf_sx0) { x0 = g_sf_sx0; tx = 0.0; }
        int x1 = x0 + 1; if (x1 > g_sf_sx1 - 1) x1 = g_sf_sx1 - 1;
        g_sf_x0[x] = x0; g_sf_x1[x] = x1;
        g_sf_tx[x] = (int)(tx * 256.0 + 0.5);
        double d = fabs((double)x - 639.5);
        double v = (d - 220.0) / 420.0;
        if (v < 0.0) v = 0.0; if (v > 1.0) v = 1.0;
        double s = v * v * (3.0 - 2.0 * v);
        double vig = 1.0 - (g_sf_vig / 100.0) * s;
        for (int c = 0; c < 3; c++) {
            double m = (double)g_gain256[c] * (g_sf_dim / 100.0) * vig;
            if (m > 65535.0) m = 65535.0;
            g_sf_xmul[c][x] = (uint16_t)(m + 0.5);
        }
    }
    for (int y = 0; y < OUT_H; y++) {
        double fy = (double)g_sf_sy0 + ((double)y + 0.5 + (double)g_sf_top) * sy_scale - 0.5;
        int y0 = (int)floor(fy);
        double ty = fy - (double)y0;
        if (y0 < g_sf_sy0) { y0 = g_sf_sy0; ty = 0.0; }
        int y1 = y0 + 1; if (y1 > g_sf_sy1 - 1) y1 = g_sf_sy1 - 1;
        g_sf_y0[y] = y0; g_sf_y1[y] = y1;
        g_sf_ty[y] = (int)(ty * 256.0 + 0.5);
    }
}

/* v13 (2026-12-29): bilinear upscale tables for native SR source (sw x sh -> OUT_W x OUT_H).
 * Used when the SR virtual display is smaller than 1280x480 (e.g. 1024x384 to cut autoivi cost). */
static int g_ns_sw = -1, g_ns_sh = -1;
static int g_ns_x0[OUT_W], g_ns_x1[OUT_W], g_ns_tx[OUT_W];
static int g_ns_y0[OUT_H], g_ns_y1[OUT_H], g_ns_ty[OUT_H];
static void ns_build_tables(int sw, int sh) {
    for (int x = 0; x < OUT_W; x++) {
        long long fx = ((long long)(2 * x + 1) * sw * 32768) / OUT_W - 32768;
        int i0, i1, t;
        if (fx <= 0) { i0 = 0; i1 = (sw > 1) ? 1 : 0; t = 0; }
        else {
            i0 = (int)(fx >> 16); t = (int)(fx & 0xFFFF);
            if (i0 >= sw - 1) { i0 = sw - 1; i1 = i0; t = 0; }
            else i1 = i0 + 1;
        }
        g_ns_x0[x] = i0; g_ns_x1[x] = i1; g_ns_tx[x] = t;
    }
    for (int y = 0; y < OUT_H; y++) {
        long long fy = ((long long)(2 * y + 1) * sh * 32768) / OUT_H - 32768;
        int i0, i1, t;
        if (fy <= 0) { i0 = 0; i1 = (sh > 1) ? 1 : 0; t = 0; }
        else {
            i0 = (int)(fy >> 16); t = (int)(fy & 0xFFFF);
            if (i0 >= sh - 1) { i0 = sh - 1; i1 = i0; t = 0; }
            else i1 = i0 + 1;
        }
        g_ns_y0[y] = i0; g_ns_y1[y] = i1; g_ns_ty[y] = t;
    }
    g_ns_sw = sw; g_ns_sh = sh;
}

/* ---------------- v17 (2026-12-29): portrait centred SR + feathered blur edges ----------------
 * SrVd virtual display is now portrait 468x480 (matches the user-drawn red box x=405..880).
 * We place the SR frame 1:1 (no scaling -> same car size) at x=406..874 of the 1280x480 canvas,
 * fill the rest with the OEM theme background (night dark navy / day light blue), and fade the
 * SR strip into the background over SF_PORT_PAD px each side using progressive blur + opacity. */
#define SF_PORT_W  468
#define SF_PORT_H  480
#define SF_PORT_X  406
#define SF_PORT_PAD 48   /* v17e: user feedback 96px was too wide -> 48px feather each side */
static int g_sf_port_inited = 0;
static uint8_t g_sf_port_s[SF_PORT_W];      /* per-column opacity 0..255 (smoothstep) */
static uint8_t g_sf_port_r[SF_PORT_W];      /* per-column blur radius px (34 at edge -> 0 inside) */
static uint32_t g_sf_port_hinv[SF_PORT_W];  /* 65536 / horizontal window count */
static int g_sf_port_hx0[SF_PORT_W], g_sf_port_hx1[SF_PORT_W];
static int g_sf_port_theme = -1;            /* 0 night, 1 day (bg canvas cache) */
static uint8_t g_bg_canvas[OUT_W * OUT_H * 3];
static uint8_t g_sf_p0[SF_PORT_W * SF_PORT_H * 3];
static uint8_t g_sf_p1[SF_PORT_W * SF_PORT_H * 3];
/* v17e: precomputed source-coordinate tables for the strip resample (the fx/fy 64-bit
 * division used to run inside the per-pixel loop = 225k divisions per frame, ~10ms of comp) */
static int g_sf_map_w = -1, g_sf_map_h = -1;
static int g_sf_mx0[SF_PORT_W], g_sf_mx1[SF_PORT_W], g_sf_mtx[SF_PORT_W];
static int g_sf_my0[SF_PORT_H], g_sf_my1[SF_PORT_H], g_sf_mty[SF_PORT_H];
static void sf_portrait_map_init(int W, int H) {
    for (int x = 0; x < SF_PORT_W; x++) {
        long long fx = ((long long)(2 * (SF_PORT_X + x) + 1) * W * 32768) / OUT_W - 32768;
        int i0, i1, t;
        if (fx <= 0) { i0 = 0; i1 = (W > 1) ? 1 : 0; t = 0; }
        else {
            i0 = (int)(fx >> 16); t = (int)(fx & 0xFFFF);
            if (i0 >= W - 1) { i0 = W - 1; i1 = i0; t = 0; }
            else i1 = i0 + 1;
        }
        g_sf_mx0[x] = i0; g_sf_mx1[x] = i1; g_sf_mtx[x] = t;
    }
    for (int y = 0; y < SF_PORT_H; y++) {
        long long fy = ((long long)(2 * y + 1) * H * 32768) / OUT_H - 32768;
        int i0, i1, t;
        if (fy <= 0) { i0 = 0; i1 = (H > 1) ? 1 : 0; t = 0; }
        else {
            i0 = (int)(fy >> 16); t = (int)(fy & 0xFFFF);
            if (i0 >= H - 1) { i0 = H - 1; i1 = i0; t = 0; }
            else i1 = i0 + 1;
        }
        g_sf_my0[y] = i0; g_sf_my1[y] = i1; g_sf_mty[y] = t;
    }
    g_sf_map_w = W; g_sf_map_h = H;
}

static void sf_portrait_init(void) {
    for (int x = 0; x < SF_PORT_W; x++) {
        int d = x < (SF_PORT_W - 1 - x) ? x : (SF_PORT_W - 1 - x);
        double t = (double)d / (double)SF_PORT_PAD; if (t > 1.0) t = 1.0;
        double s = t * t * (3.0 - 2.0 * t);
        g_sf_port_s[x] = (uint8_t)(s * 255.0 + 0.5);
        int ri = (int)(pow(1.0 - t, 1.55) * 30.0 + 0.5);
        if (ri < 0) ri = 0; if (ri > 30) ri = 30;
        g_sf_port_r[x] = (uint8_t)ri;
        int x0 = x - ri; if (x0 < 0) x0 = 0;
        int x1 = x + ri; if (x1 > SF_PORT_W - 1) x1 = SF_PORT_W - 1;
        g_sf_port_hx0[x] = x0; g_sf_port_hx1[x] = x1;
        g_sf_port_hinv[x] = (uint32_t)(65536 / (x1 - x0 + 1));
    }
    g_sf_port_theme = -1;
}

static void sf_portrait_build_bg(int day) {
    /* v17c (2026-12-29): the sides now show the OEM layer1 again (instrument patch v13 keeps
     * layer1 opaque outside the window), so this canvas is only visible inside the SR strip's
     * feather zone.  Build it to match the OEM background at the strip's left/right seams so the
     * fade-out merges seamlessly: per-row colours sampled from the OEM layer1 captures at
     * x 395..404 (left seam) and x 876..885 (right seam), 9 anchors each, horizontally
     * interpolated between the two seams. */
    static const int ay[9] = { 0, 60, 120, 180, 240, 300, 360, 420, 479 };
    static const int nl[9][3] = { {34,36,64},{35,39,70},{34,40,73},{32,37,70},{34,38,70},{35,39,69},{33,34,61},{31,30,54},{27,26,48} };
    static const int nr[9][3] = { {28,30,54},{31,33,59},{33,35,60},{33,34,61},{35,36,63},{41,42,66},{41,41,65},{40,40,64},{37,37,59} };
    static const int dl[9][3] = { {215,237,252},{225,240,251},{228,241,252},{228,241,253},{214,234,253},{201,230,253},{185,224,252},{172,218,252},{164,217,253} };
    static const int dr[9][3] = { {210,232,251},{221,238,251},{227,241,252},{229,242,253},{212,234,253},{198,231,254},{183,228,254},{172,225,255},{165,225,255} };
    const int (*l)[3] = day ? dl : nl;
    const int (*r)[3] = day ? dr : nr;
    for (int y = 0; y < OUT_H; y++) {
        int s = 0;
        while (s < 7 && y > ay[s + 1]) s++;
        int f = ((y - ay[s]) << 8) / (ay[s + 1] - ay[s]);
        int L[3], R[3];
        for (int c = 0; c < 3; c++) {
            L[c] = (l[s][c] * (256 - f) + l[s + 1][c] * f) >> 8;
            R[c] = (r[s][c] * (256 - f) + r[s + 1][c] * f) >> 8;
        }
        uint8_t *dst = g_bg_canvas + (size_t)y * OUT_W * 3;
        for (int x = 0; x < OUT_W; x++) {
            int g = ((x - SF_PORT_X) << 8) / (SF_PORT_W - 1);
            if (g < 0) g = 0; if (g > 256) g = 256;
            for (int c = 0; c < 3; c++) dst[x * 3 + c] = (uint8_t)((L[c] * (256 - g) + R[c] * g) >> 8);
        }
    }
    g_sf_port_theme = day;
}

static void sf_compose_portrait(const uint8_t *raw, int W, int H) {
    if (!g_sf_port_inited) { sf_portrait_init(); g_sf_port_inited = 1; }
    if (W < 2 || H < 2 || !raw) {
        if (g_sf_port_theme < 0) sf_portrait_build_bg(0);
        memcpy(g_rgb, g_bg_canvas, sizeof(g_bg_canvas));
        return;
    }
    /* theme detection: same heuristic as the native path (day mean green ~232, night ~38) */
    long sum = 0, n = 0;
    for (int yy = 0; yy < H; yy += 8)
        for (int xx = 0; xx < W; xx += 8) { sum += raw[((size_t)yy * W + xx) * 4 + 1]; n++; }
    int day = (n > 0 && (sum / n) >= 120);
    if (day != g_sf_port_theme) sf_portrait_build_bg(day);
    int m[3];
    if (day) { m[0] = m[1] = m[2] = 256; }
    else { for (int c = 0; c < 3; c++) m[c] = (g_gain256[c] * g_sf_dim) >> 8; }
    memcpy(g_rgb, g_bg_canvas, sizeof(g_bg_canvas));

    uint8_t *p0 = g_sf_p0, *p1 = g_sf_p1;
    /* 1) source (W x H, the full 1280x480 virtual screen contents) -> centre 468x480 strip.
     *    v17b: the SR Unity view only renders correctly at the landscape virtual-display size
     *    (any non-2.67 aspect leaves the centre black), so we resample only the strip region
     *    [SF_PORT_X .. SF_PORT_X+468) x [0..480) of the 1280x480 logical frame directly from
     *    the source with bilinear filtering + exposure. */
    if (W != g_sf_map_w || H != g_sf_map_h) sf_portrait_map_init(W, H);
    for (int y = 0; y < SF_PORT_H; y++) {
        int iy0 = g_sf_my0[y], iy1 = g_sf_my1[y], ty = g_sf_mty[y];
        const uint8_t *r0 = raw + (size_t)iy0 * W * 4;
        const uint8_t *r1 = raw + (size_t)iy1 * W * 4;
        uint8_t *d = p0 + (size_t)y * SF_PORT_W * 3;
        int ity = 65536 - ty;
        for (int x = 0; x < SF_PORT_W; x++) {
            int ix0 = g_sf_mx0[x], ix1 = g_sf_mx1[x], tx = g_sf_mtx[x];
            const uint8_t *p00 = r0 + (size_t)ix0 * 4, *p10 = r0 + (size_t)ix1 * 4;
            const uint8_t *p01 = r1 + (size_t)ix0 * 4, *p11 = r1 + (size_t)ix1 * 4;
            int itx = 65536 - tx;
            for (int c = 0; c < 3; c++) {
                long long a = (long long)p00[c] * itx + (long long)p10[c] * tx;
                long long b = (long long)p01[c] * itx + (long long)p11[c] * tx;
                long long v = (a * ity + b * ty) >> 16;
                int o = (int)((v * (long long)m[c]) >> 24);
                d[x * 3 + c] = (uint8_t)(o > 255 ? 255 : o);
            }
        }
    }
    /* 2) horizontal box blur, radius grows towards the strip edge: p0 -> p1 */
    for (int y = 0; y < SF_PORT_H; y++) {
        const uint8_t *s = p0 + (size_t)y * SF_PORT_W * 3;
        uint8_t *d = p1 + (size_t)y * SF_PORT_W * 3;
        int pref[3][SF_PORT_W + 1];
        for (int c = 0; c < 3; c++) {
            pref[c][0] = 0;
            for (int x = 0; x < SF_PORT_W; x++) pref[c][x + 1] = pref[c][x] + s[x * 3 + c];
        }
        for (int x = 0; x < SF_PORT_W; x++) {
            int x0 = g_sf_port_hx0[x], x1 = g_sf_port_hx1[x];
            uint32_t inv = g_sf_port_hinv[x];
            for (int c = 0; c < 3; c++) {
                uint32_t sv = (uint32_t)(pref[c][x1 + 1] - pref[c][x0]);
                d[x * 3 + c] = (uint8_t)((sv * inv) >> 16);
            }
        }
    }
    /* 3) vertical box blur (same radius per column): p1 -> p0 */
    for (int x = 0; x < SF_PORT_W; x++) {
        int r = g_sf_port_r[x];
        uint32_t invc = r > 0 ? (uint32_t)(65536 / (2 * r + 1)) : 65536u;
        for (int c = 0; c < 3; c++) {
            int cp[SF_PORT_H + 1];
            cp[0] = 0;
            for (int y = 0; y < SF_PORT_H; y++) cp[y + 1] = cp[y] + p1[((size_t)y * SF_PORT_W + x) * 3 + c];
            for (int y = 0; y < SF_PORT_H; y++) {
                int y0 = y - r; if (y0 < 0) y0 = 0;
                int y1 = y + r; if (y1 > SF_PORT_H - 1) y1 = SF_PORT_H - 1;
                int cnt = y1 - y0 + 1;
                uint32_t sv = (uint32_t)(cp[y1 + 1] - cp[y0]);
                uint32_t v = (cnt == 2 * r + 1) ? ((sv * invc) >> 16) : (sv / (uint32_t)cnt);
                p0[((size_t)y * SF_PORT_W + x) * 3 + c] = (uint8_t)v;
            }
        }
    }
    /* 4) composite the feathered strip onto the canvas: blurred*s + bg*(1-s) */
    for (int y = 0; y < SF_PORT_H; y++) {
        const uint8_t *s = p0 + (size_t)y * SF_PORT_W * 3;
        uint8_t *d = g_rgb + ((size_t)y * OUT_W + SF_PORT_X) * 3;
        const uint8_t *bg = g_bg_canvas + ((size_t)y * OUT_W + SF_PORT_X) * 3;
        for (int x = 0; x < SF_PORT_W; x++) {
            int a = g_sf_port_s[x];
            if (a >= 255) { d[x*3] = s[x*3]; d[x*3+1] = s[x*3+1]; d[x*3+2] = s[x*3+2]; continue; }
            if (a == 0)   { d[x*3] = bg[x*3]; d[x*3+1] = bg[x*3+1]; d[x*3+2] = bg[x*3+2]; continue; }
            for (int c = 0; c < 3; c++) {
                int v = (s[x*3+c] * a + bg[x*3+c] * (255 - a) + 127) / 255;
                d[x*3+c] = (uint8_t)(v > 255 ? 255 : v);
            }
        }
    }
}

static void sf_compose_from_screen(const uint8_t *raw, int W, int H) {
    if (g_sf_portrait) { sf_compose_portrait(raw, W, H); return; }
    if (g_sf_native) {
        /* SR source is natively rendered at the virtual-display resolution.
         * v13 (2026-12-29): the virtual display was lowered to 1024x384 to cut autoivi render
         * cost -> scale the full frame back up to OUT_W x OUT_H (1280x480) with bilinear
         * filtering so the instrument (fixed 1280x480 FB) keeps the same picture size.
         *   - source exactly 1280x480: straight gain/dim copy (old behaviour)
         *   - --sf-crop 1280x480 rect (old 1818x882 virtual display): straight copy of that rect
         *   - anything else (1024x384 full frame): bilinear upscale to 1280x480 */
        int x0 = 0, y0 = 0, sw = W, sh = H;
        int need_scale = 0;
        if (W == OUT_W && H == OUT_H) { x0 = 0; y0 = 0; sw = W; sh = H; }
        else if (g_sf_sx1 - g_sf_sx0 == OUT_W && g_sf_sy1 - g_sf_sy0 == OUT_H &&
                 g_sf_sx0 >= 0 && g_sf_sy0 >= 0 && g_sf_sx1 <= W && g_sf_sy1 <= H) {
            x0 = g_sf_sx0; y0 = g_sf_sy0; sw = OUT_W; sh = OUT_H;
        } else if (W > 0 && H > 0) {
            x0 = 0; y0 = 0; sw = W; sh = H; need_scale = 1;
        } else { memset(g_rgb, 0, (size_t)OUT_W * OUT_H * 3); return; }
        int m[3];
        /* v11: auto day/night exposure. The SR (autoivi Unity) has its own day theme
         * (EQ100Theme_Day_Driving, mean green ~232) vs night (mean ~38).  The night purple
         * tint + 180% dim would blow the day scene out to pure white, so in day theme send
         * the frame untouched (m=256 -> x1.0).  The instrument patch keys its white-theme
         * AWTK layer symmetrically so this frame becomes the full-screen background. */
        {
            long sum = 0, n = 0;
            for (int yy = 0; yy < OUT_H; yy += 8) {
                int sy = y0 + (yy * sh) / OUT_H; if (sy >= y0 + sh) sy = y0 + sh - 1;
                const uint8_t *r0 = raw + ((size_t)sy * (size_t)W + (size_t)x0) * 4;
                for (int xx = 0; xx < OUT_W; xx += 8) {
                    int sx = (xx * sw) / OUT_W; if (sx >= sw) sx = sw - 1;
                    sum += r0[sx * 4 + 1]; n++;
                }
            }
            if (n > 0 && (sum / n) >= 120) {
                m[0] = 256; m[1] = 256; m[2] = 256;
            } else {
                for (int c = 0; c < 3; c++) m[c] = (g_gain256[c] * g_sf_dim) >> 8;
            }
        }
        if (need_scale) {
            if (g_ns_sw != sw || g_ns_sh != sh) ns_build_tables(sw, sh);
            for (int y = 0; y < OUT_H; y++) {
                int iy0 = g_ns_y0[y], iy1 = g_ns_y1[y], ty = g_ns_ty[y], ity = 65536 - ty;
                const uint8_t *r0 = raw + ((size_t)(y0 + iy0) * (size_t)W + (size_t)x0) * 4;
                const uint8_t *r1 = raw + ((size_t)(y0 + iy1) * (size_t)W + (size_t)x0) * 4;
                uint8_t *dst = g_rgb + (size_t)y * OUT_W * 3;
                for (int x = 0; x < OUT_W; x++) {
                    int ix0 = g_ns_x0[x], ix1 = g_ns_x1[x], tx = g_ns_tx[x], itx = 65536 - tx;
                    const uint8_t *p00 = r0 + (size_t)ix0 * 4, *p10 = r0 + (size_t)ix1 * 4;
                    const uint8_t *p01 = r1 + (size_t)ix0 * 4, *p11 = r1 + (size_t)ix1 * 4;
                    for (int c = 0; c < 3; c++) {
                        int a = p00[c] * itx + p10[c] * tx;
                        int b = p01[c] * itx + p11[c] * tx;
                        long long v = ((long long)a * ity + (long long)b * ty) >> 16;
                        int o = (int)((v * (long long)m[c]) >> 24);
                        dst[x * 3 + c] = (uint8_t)(o > 255 ? 255 : o);
                    }
                }
            }
            return;
        }
        for (int y = 0; y < OUT_H; y++) {
            const uint8_t *r0 = raw + ((size_t)(y0 + y) * (size_t)W + (size_t)x0) * 4;
            uint8_t *dst = g_rgb + (size_t)y * OUT_W * 3;
            for (int x = 0; x < OUT_W; x++) {
                for (int c = 0; c < 3; c++) {
                    int o = (r0[x * 4 + c] * m[c]) >> 8;
                    dst[x * 3 + c] = (uint8_t)(o > 255 ? 255 : o);
                }
            }
        }
        return;
    }
    if (g_sf_fit) { sf_compose_fit(raw, W); return; }
    for (int y = 0; y < OUT_H; y++) {
        const uint8_t *r0 = raw + (size_t)g_sf_y0[y] * (size_t)W * 4;
        const uint8_t *r1 = raw + (size_t)g_sf_y1[y] * (size_t)W * 4;
        int ty = g_sf_ty[y], ity = 256 - ty;
        uint8_t *dst = g_rgb + (size_t)y * OUT_W * 3;
        for (int x = 0; x < OUT_W; x++) {
            const uint8_t *p00 = r0 + (size_t)g_sf_x0[x] * 4;
            const uint8_t *p10 = r0 + (size_t)g_sf_x1[x] * 4;
            const uint8_t *p01 = r1 + (size_t)g_sf_x0[x] * 4;
            const uint8_t *p11 = r1 + (size_t)g_sf_x1[x] * 4;
            int tx = g_sf_tx[x], itx = 256 - tx;
            for (int c = 0; c < 3; c++) {
                int a = p00[c] * itx + p10[c] * tx;
                int b = p01[c] * itx + p11[c] * tx;
                int v = (a * ity + b * ty) >> 16;
                int o = (v * (int)g_sf_xmul[c][x]) >> 8;
                dst[x * 3 + c] = (uint8_t)(o > 255 ? 255 : o);
            }
        }
    }
}

/* ---------------- dir mode ---------------- */
typedef struct { uint8_t *data; uint32_t len; char name[64]; } frame_t;
static int cmp_frame(const void *a, const void *b) { return strcmp(((const frame_t *)a)->name, ((const frame_t *)b)->name); }
static int load_frames(const char *dir, frame_t **out_arr) {
    char cmd[600];
    snprintf(cmd, sizeof(cmd), "ls %s/*.jpg 2>/dev/null", dir);
    FILE *pp = popen(cmd, "r");
    if (!pp) return -1;
    int cap = 16, n = 0;
    frame_t *arr = (frame_t *)calloc((size_t)cap, sizeof(frame_t));
    char path[512];
    while (fgets(path, sizeof(path), pp)) {
        size_t l = strlen(path);
        while (l > 0 && (path[l-1] == '\n' || path[l-1] == '\r')) path[--l] = 0;
        FILE *fp = fopen(path, "rb");
        if (!fp) continue;
        fseek(fp, 0, SEEK_END); long sz = ftell(fp); fseek(fp, 0, SEEK_SET);
        if (sz <= 16 || sz > (long)MAX_JPEG_SIZE) { fclose(fp); continue; }
        if (n >= cap) { cap *= 2; arr = (frame_t *)realloc(arr, (size_t)cap * sizeof(frame_t)); }
        arr[n].data = (uint8_t *)malloc((size_t)sz);
        if (arr[n].data && fread(arr[n].data, 1, (size_t)sz, fp) == (size_t)sz) {
            arr[n].len = (uint32_t)sz;
            const char *b = strrchr(path, '/'); b = b ? b + 1 : path;
            strncpy(arr[n].name, b, sizeof(arr[n].name) - 1);
            n++;
        } else free(arr[n].data);
        fclose(fp);
    }
    pclose(pp);
    qsort(arr, (size_t)n, sizeof(frame_t), cmp_frame);
    *out_arr = arr;
    return n;
}

static int save_file(const char *path, const uint8_t *d, size_t n) {
    FILE *f = fopen(path, "wb"); if (!f) return -1;
    fwrite(d, 1, n, f); fclose(f); return 0;
}

int main(int argc, char **argv) {
    g_run_t0_us = now_us();
    /* v21: root process; modest boost so encoder/main loop are not preempted by car media apps. */
    if (geteuid() == 0) { (void)setpriority(PRIO_PROCESS, 0, -5); }
    { FILE *uf = fopen("/proc/uptime", "r"); double up = -1;
      if (uf) { if (fscanf(uf, "%lf", &up) != 1) up = -1; fclose(uf); }
      printf("[BOOT] up0=%.2f v19\n", up); fflush(stdout); }
    const char *dir = NULL, *savepath = NULL, *tracepath = NULL;
    const char *sr_base_path = NULL, *sr_mask_path = NULL;
    int screen_mode = 0, sr_mode = 0, srfull_mode = 0;
    int port = 10010, fps = 0, seconds = 20, quality = 80, gate_off = 1;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--screen")) screen_mode = 1;
        else if (!strcmp(argv[i], "--sr")) sr_mode = 1;
        else if (!strcmp(argv[i], "--srfull")) srfull_mode = 1;
        else if (!strcmp(argv[i], "--sf-th") && i + 1 < argc) g_sf_th = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--sf-dim") && i + 1 < argc) { g_sf_dim = atoi(argv[++i]); g_sf_dim_set = 1; }
        else if (!strcmp(argv[i], "--sf-vig") && i + 1 < argc) g_sf_vig = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--sf-top") && i + 1 < argc) g_sf_top = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--sf-cover")) g_sf_fit = 0;
        else if (!strcmp(argv[i], "--sf-fit")) g_sf_fit = 1;
        else if (!strcmp(argv[i], "--sf-native")) { g_sf_native = 1; g_sf_fit = 0; }
        else if (!strcmp(argv[i], "--sf-portrait")) { g_sf_portrait = 1; g_sf_native = 1; g_sf_fit = 0; }
        else if (!strcmp(argv[i], "--enc-thread")) { g_use_enc_thread = 1; }
        else if (!strcmp(argv[i], "--sf-oy") && i + 1 < argc) g_sf_fit_oy = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--sf-side") && i + 1 < argc) g_sf_side_w = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--sf-dark") && i + 1 < argc) g_sf_side_dark = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--srvd") && i + 1 < argc) g_srvd_addr = argv[++i];
        else if (!strcmp(argv[i], "--sf-crop") && i + 4 < argc) {
            g_sf_sx0 = atoi(argv[++i]); g_sf_sy0 = atoi(argv[++i]); g_sf_sx1 = atoi(argv[++i]); g_sf_sy1 = atoi(argv[++i]);
        }
        else if (!strcmp(argv[i], "--sr-base") && i + 1 < argc) sr_base_path = argv[++i];
        else if (!strcmp(argv[i], "--sr-mask") && i + 1 < argc) sr_mask_path = argv[++i];
        else if (!strcmp(argv[i], "--sr-gain") && i + 3 < argc) {
            g_gain256[0] = atoi(argv[++i]); g_gain256[1] = atoi(argv[++i]); g_gain256[2] = atoi(argv[++i]);
        }
        else if (!strcmp(argv[i], "--dir") && i + 1 < argc) dir = argv[++i];
        else if (!strcmp(argv[i], "--port") && i + 1 < argc) port = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--fps") && i + 1 < argc) fps = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--seconds") && i + 1 < argc) seconds = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--quality") && i + 1 < argc) quality = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--save") && i + 1 < argc) savepath = argv[++i];
        else if (!strcmp(argv[i], "--trace") && i + 1 < argc) tracepath = argv[++i];
        else if (!strcmp(argv[i], "--no-gate-off")) gate_off = 0;
    }
    if (!screen_mode && !sr_mode && !srfull_mode && !dir) {
        fprintf(stderr, "Usage: %s --screen | --sr | --srfull | --dir <jpgdir> [--fps N] [--seconds N] [--quality N] [--port N] [--save f]\n", argv[0]);
        return 2;
    }
    if (sr_mode && (!sr_base_path || !sr_mask_path)) {
        fprintf(stderr, "--sr needs --sr-base <file> and --sr-mask <file>\n");
        return 2;
    }
    if (fps <= 0) fps = (screen_mode || sr_mode || srfull_mode) ? 3 : 20;
    signal(SIGINT, on_sig); signal(SIGTERM, on_sig);
    if (tracepath) {
        g_trace = fopen(tracepath, "a");
        if (!g_trace) fprintf(stderr, "trace open fail %s\n", tracepath);
        else setvbuf(g_trace, NULL, _IOLBF, 0);
    }

    if (srfull_mode && g_srvd_addr) {
        g_srvd_fd = srvd_open(g_srvd_addr);
        if (g_srvd_fd < 0) { fprintf(stderr, "srvd connect fail %s\n", g_srvd_addr); return 1; }
        printf("[INIT] srvd connected %s\n", g_srvd_addr);
    }
    if (srfull_mode) {
        if (!g_sf_native && (g_sf_sx1 <= g_sf_sx0 + 8 || g_sf_sy1 <= g_sf_sy0 + 8)) { fprintf(stderr, "bad --sf-crop\n"); return 1; }
        if (g_sf_native) { if (!g_sf_dim_set) g_sf_dim = 180; } /* 2026-12-28 v5: 100 was judged too dark ("画面有的暗"); 180 -> mult 1.00/0.96/1.37, SR bg mean ~56 (OEM bg ~49) */
        else if (g_sf_fit && !g_sf_dim_set) g_sf_dim = 105;   /* fit: SR crop itself is dark, keep it readable */
        if (g_sf_th < 1) g_sf_th = 1;
        if (g_sf_th > 255) g_sf_th = 255;
        if (g_sf_side_dark < 0) g_sf_side_dark = 0;
        if (g_sf_side_dark > 95) g_sf_side_dark = 95;
        if (g_sf_portrait) {
            printf("[INIT] srfull: PORTRAIT %dx%d at x=%d pad=%d blur, bg night/day auto, th=%d, dim=%d%%, gain=%d/%d/%d\n",
                   SF_PORT_W, SF_PORT_H, SF_PORT_X, SF_PORT_PAD, g_sf_th, g_sf_dim, g_gain256[0], g_gain256[1], g_gain256[2]);
        } else if (g_sf_native) {
            sf_build_tables();
            printf("[INIT] srfull: FIT %dx%d at x=%d oy=%d, side_w=%d dark=%d%%, th=%d, dim=%d%%, gain=%d/%d/%d\n",
                   SF_FIT_SW, SF_FIT_SH, SF_FIT_X0, g_sf_fit_oy, g_sf_side_w, g_sf_side_dark,
                   g_sf_th, g_sf_dim, g_gain256[0], g_gain256[1], g_gain256[2]);
        } else {
            if (g_sf_top < 0) g_sf_top = 0;
            if (g_sf_top > SF_COVER_H - OUT_H) g_sf_top = SF_COVER_H - OUT_H;
            sf_build_tables();
            printf("[INIT] srfull: cover 1280x%d band top=%d, th=%d, dim=%d%%, vig=%d%%, gain=%d/%d/%d\n",
                   SF_COVER_H, g_sf_top, g_sf_th, g_sf_dim, g_sf_vig, g_gain256[0], g_gain256[1], g_gain256[2]);
        }
    }

    if (sr_mode) {
        if (load_exact(sr_base_path, g_sr_base, sizeof(g_sr_base)) < 0) return 1;
        if (load_exact(sr_mask_path, g_sr_mask, sizeof(g_sr_mask)) < 0) return 1;
        printf("[INIT] sr base/mask loaded, hole=(%d,%d) %dx%d, gain=%d/%d/%d\n",
               HOLE_X, HOLE_Y, HOLE_W, HOLE_H, g_gain256[0], g_gain256[1], g_gain256[2]);
    }

    frame_t *frames = NULL; int nframes = 0;
    if (dir) {
        nframes = load_frames(dir, &frames);
        if (nframes <= 0) { fprintf(stderr, "no jpg in %s\n", dir); return 1; }
        printf("[INIT] %d frames loaded from %s\n", nframes, dir);
    }

    /* warm up screencap once to measure */
    if (screen_mode) {
        int w, h; uint64_t t0 = now_us();
        if (capture_frame(&w, &h) < 0) return 1;
        printf("[INIT] screencap %dx%d in %.0f ms\n", w, h, (now_us() - t0) / 1000.0);
        convert_to_rgb(g_raw, w, h);
        t0 = now_us();
        uint8_t *jp; size_t jl;
        if (encode_jpeg(quality, &jp, &jl) < 0) return 1;
        printf("[INIT] jpeg q=%d %zu bytes in %.0f ms\n", quality, jl, (now_us() - t0) / 1000.0);
        if (savepath) save_file(savepath, jp, jl);
    }
    if (sr_mode) {
        int w, h; uint64_t t0 = now_us();
        if (capture_frame(&w, &h) < 0) return 1;
        printf("[INIT] screencap %dx%d in %.0f ms\n", w, h, (now_us() - t0) / 1000.0);
        t0 = now_us();
        sr_scale_from_screen(g_raw, w, h);
        sr_compose_hole();
        printf("[INIT] sr scale+compose in %.0f ms\n", (now_us() - t0) / 1000.0);
        t0 = now_us();
        uint8_t *jp; size_t jl;
        if (encode_jpeg_buf(quality, HOLE_W, HOLE_H, g_hole_rgb, &jp, &jl) < 0) return 1;
        printf("[INIT] jpeg q=%d %zu bytes in %.0f ms\n", quality, jl, (now_us() - t0) / 1000.0);
        if (savepath) save_file(savepath, jp, jl);
    }
    if (srfull_mode) {
        int w, h; uint64_t t0 = now_us();
        if (capture_frame(&w, &h) < 0) return 1;
        printf("[INIT] screencap %dx%d in %.0f ms\n", w, h, (now_us() - t0) / 1000.0);
        t0 = now_us();
        sf_compose_from_screen(g_raw, w, h);
        printf("[INIT] srfull compose in %.0f ms\n", (now_us() - t0) / 1000.0);
        t0 = now_us();
        uint8_t *jp; size_t jl;
        if (encode_jpeg_buf(quality, OUT_W, OUT_H, g_rgb, &jp, &jl) < 0) return 1;
        printf("[INIT] jpeg q=%d %zu bytes in %.0f ms\n", quality, jl, (now_us() - t0) / 1000.0);
        if (savepath) save_file(savepath, jp, jl);
    }

    int srv = socket(AF_INET, SOCK_STREAM, 0);
    int one = 1;
    setsockopt(srv, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in sa; memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET; sa.sin_port = htons((uint16_t)port); sa.sin_addr.s_addr = INADDR_ANY;
    if (bind(srv, (struct sockaddr *)&sa, sizeof(sa)) < 0 || listen(srv, 2) < 0) { perror("bind/listen"); return 1; }
    printf("[WAIT] listening on 0.0.0.0:%d\n", port); fflush(stdout);

    struct sockaddr_in peer; socklen_t plen = sizeof(peer);
    int cli = accept(srv, (struct sockaddr *)&peer, &plen);
    if (cli < 0) { perror("accept"); return 1; }
    setsockopt(cli, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    int sndbuf = 524288; setsockopt(cli, SOL_SOCKET, SO_SNDBUF, &sndbuf, sizeof(sndbuf));
    printf("[CONN] %s:%u\n", inet_ntoa(peer.sin_addr), ntohs(peer.sin_port)); fflush(stdout);

    if (drain_rx(cli, 500, -1, NULL) < 0) { fprintf(stderr, "hello read fail\n"); return 1; }

    uint32_t seq = 1;
    uint8_t err = 0xFF;
    /* gate on */
    xg10_set_gate_t sg; memset(&sg, 0, sizeof(sg)); sg.magic = SET_GATE_MAGIC; sg.enable = 1; sg.play_splash = 0;
    if (send_pkt(cli, MSG_SET_GATE, 0, seq++, &sg, sizeof(sg)) < 0) { fprintf(stderr, "send gate fail\n"); return 1; }
    if (drain_rx(cli, 3000, MSG_SET_GATE, &err) != 1 || err != 0) { fprintf(stderr, "SET_GATE fail err=%u\n", err); return 1; }
    /* start session (full screen cfg, or SR PiP hole cfg) */
    xg10_start_cfg_t cfg; memset(&cfg, 0, sizeof(cfg));
    if (sr_mode) {
        cfg.x = HOLE_X; cfg.y = HOLE_Y;
        cfg.keep_layer1 = 1;   /* rect cutout: AWTK alpha=0 inside hole, layer0 visible below */
        cfg.l1_alpha = 0; cfg.l0_alpha = 0; cfg.flags = 0; cfg.blend_reg = 0;
        printf("[INIT] SR cfg: hole=(%u,%u) keep_layer1=%u\n", cfg.x, cfg.y, cfg.keep_layer1);
    }
    if (srfull_mode) {
        cfg.x = 0; cfg.y = 0;
        cfg.keep_layer1 = 2;   /* full-screen luma-key: AWTK dark px -> alpha 0, bright UI stays on top */
        cfg.l1_alpha = 0; cfg.l0_alpha = (uint8_t)g_sf_th; cfg.flags = 0; cfg.blend_reg = 0;
        printf("[INIT] SRFULL cfg: full 1280x480 keep_layer1=%u thresh=%u\n", cfg.keep_layer1, cfg.l0_alpha);
    }
    if (send_pkt(cli, MSG_START_SESSION, 0, seq++, &cfg, sizeof(cfg)) < 0) { fprintf(stderr, "send start fail\n"); return 1; }
    if (drain_rx(cli, 3000, MSG_START_SESSION, &err) != 1 || err != 0) { fprintf(stderr, "START fail err=%u\n", err); return 1; }
    printf("[OK] gate on + session started\n"); fflush(stdout);

    uint64_t t0 = now_us();
    uint64_t t_end = t0 + (uint64_t)seconds * 1000000ULL;
    uint64_t interval = 1000000ULL / (uint64_t)fps;
    uint64_t t_next = t0, t_stat = t0;
    uint32_t sent = 0, sec_frames = 0; uint64_t sec_bytes = 0;
    uint64_t d_cap = 0, d_comp = 0, d_enc = 0, d_snd = 0;
    int alive = 1, first = 1;
    if (srfull_mode && g_use_enc_thread) {
        g_enc_q = quality;
        if (pthread_create(&g_enc_th, NULL, enc_worker, NULL) == 0) g_enc_thread = 1;
        printf("[INIT] enc-thread pipeline %s (q=%d)\n", g_enc_thread ? "ON" : "FAILED", quality);
        fflush(stdout);
    }

    while (!g_stop && alive && now_us() < t_end) {
        uint64_t now = now_us();
        if (now < t_next) { usleep((useconds_t)(t_next - now)); }
        uint8_t *jp = NULL; size_t jl = 0;
        int jp_owned = 0;
        if (sr_mode) {
            int w, h;
            if (capture_frame(&w, &h) < 0) { usleep(100000); continue; }
            sr_scale_from_screen(g_raw, w, h);
            sr_compose_hole();
            if (encode_jpeg_buf(quality, HOLE_W, HOLE_H, g_hole_rgb, &jp, &jl) < 0) continue;
            if (jl > MAX_JPEG_SIZE) { fprintf(stderr, "jpeg too big %zu\n", jl); continue; }
            if (savepath && (sent == 0)) save_file(savepath, jp, jl);
        } else if (srfull_mode && g_enc_thread) {
            int w, h;
            uint64_t tc0 = now_us();
            if (capture_frame(&w, &h) < 0) {
                /* v20: srvd no-frame diagnostics (see g_cap_stall comment) */
                uint64_t sn = now_us();
                if (!g_cap_stall) { g_cap_stall = 1; g_cap_stall_t0 = sn; g_cap_fail = 0; g_cap_stall_last_sec = 0; }
                g_cap_fail++;
                uint64_t st = sn - g_cap_stall_t0;
                if (g_cap_fail == 1 || (st / 1000000ULL) != g_cap_stall_last_sec) {
                    g_cap_stall_last_sec = st / 1000000ULL;
                    printf("[STALL] t=%.2f srvd no new frame for %.1fs (fails=%u last_sq=%u)\n",
                           (double)(sn - g_run_t0_us) / 1e6, (double)st / 1e6, g_cap_fail, g_srvd_sq);
                    fflush(stdout);
                }
                usleep(100000);
                continue;
            }
            if (g_cap_stall) {
                uint64_t sn = now_us();
                printf("[STALL] t=%.2f srvd frames resumed after %.1fs (fails=%u)\n",
                       (double)(sn - g_run_t0_us) / 1e6, (double)(sn - g_cap_stall_t0) / 1e6, g_cap_fail);
                fflush(stdout);
                g_cap_stall = 0; g_cap_fail = 0; g_cap_stall_last_sec = 0;
            }
            uint64_t tc1 = now_us();
            sf_compose_from_screen(g_raw, w, h);
            uint64_t tc2 = now_us();
            d_cap += tc1 - tc0; d_comp += tc2 - tc1;
            g_tr_cap = (tc1 - tc0) / 1000.0; g_tr_comp = (tc2 - tc1) / 1000.0;
            /* take previous frame's jpeg (async encode ran in parallel with compose above) */
            pthread_mutex_lock(&g_enc_mu);
            /* wait until the worker is fully idle (done, and no pending un-started job):
             * g_enc_in must not be rewritten while the worker may still read it */
            while (g_enc_state == 1 || g_enc_req) pthread_cond_wait(&g_enc_cv, &g_enc_mu);
            if (g_enc_state == 2) { jp = g_enc_out; jl = g_enc_out_len; g_enc_out = NULL; g_enc_out_len = 0; jp_owned = 1; }
            g_enc_state = 0;
            pthread_mutex_unlock(&g_enc_mu);
            /* hand current frame to the encoder thread (ping-pong: swap compose buffer) */
            pthread_mutex_lock(&g_enc_mu);
            g_enc_in = g_rgb;
            g_rgb = (g_rgb == g_rgb_buf[0]) ? g_rgb_buf[1] : g_rgb_buf[0];
            g_enc_req = 1;
            pthread_cond_signal(&g_enc_cv);
            pthread_mutex_unlock(&g_enc_mu);
            if (jp == NULL) continue;               /* priming iteration or encode failure: nothing to send */
            if (jl > MAX_JPEG_SIZE) { free(jp); jp_owned = 0; continue; }
            if (savepath && (sent == 0)) save_file(savepath, jp, jl);
        } else if (srfull_mode) {
            int w, h;
            uint64_t tc0 = now_us();
            if (capture_frame(&w, &h) < 0) { usleep(100000); continue; }
            uint64_t tc1 = now_us();
            sf_compose_from_screen(g_raw, w, h);
            uint64_t tc2 = now_us();
            if (encode_jpeg_buf(quality, OUT_W, OUT_H, g_rgb, &jp, &jl) < 0) continue;
            uint64_t tc3 = now_us();
            d_cap += tc1 - tc0; d_comp += tc2 - tc1; d_enc += tc3 - tc2;
            if (jl > MAX_JPEG_SIZE) { fprintf(stderr, "jpeg too big %zu\n", jl); continue; }
            if (savepath && (sent == 0)) save_file(savepath, jp, jl);
        } else if (screen_mode) {
            int w, h;
            if (capture_frame(&w, &h) < 0) { usleep(100000); continue; }
            convert_to_rgb(g_raw, w, h);
            if (encode_jpeg(quality, &jp, &jl) < 0) continue;
            if (jl > MAX_JPEG_SIZE) { fprintf(stderr, "jpeg too big %zu\n", jl); continue; }
            if (savepath && (sent == 0)) save_file(savepath, jp, jl);
        } else {
            frame_t *fr = &frames[sent % (uint32_t)nframes];
            jp = fr->data; jl = fr->len;
        }
        uint16_t fl = first ? FLAG_WANT_ACK : 0;
        uint64_t ts0 = now_us();
        if (send_pkt(cli, MSG_VIDEO_MJPEG, fl, seq++, jp, (uint32_t)jl) < 0) { alive = 0; break; }
        uint64_t ts1 = now_us();
        d_snd += ts1 - ts0;
        g_tr_snd = (double)(ts1 - ts0) / 1000.0;
        if (first) {
            uint8_t ferr = 0xFF;
            int r = drain_rx(cli, 2000, MSG_VIDEO_MJPEG, &ferr);
            if (r != 1 || ferr != 0) { fprintf(stderr, "first frame ack fail r=%d err=%u\n", r, ferr); return 1; }
            printf("[OK] first frame decoded & displayed (%zu B)\n", jl); fflush(stdout);
            first = 0;
        } else if (drain_rx(cli, 0, -1, NULL) < 0) { alive = 0; break; }
        sent++; sec_frames++; sec_bytes += jl + sizeof(xg10_hdr_t);
        if (g_trace) {
            uint64_t nw = now_us();
            if (!g_trace_t0) { g_trace_t0 = nw; g_trace_last = nw; }
            fprintf(g_trace, "%.1f %.1f %.1f %.1f %.1f\n", (nw - g_trace_t0) / 1000.0, (nw - g_trace_last) / 1000.0, g_tr_cap, g_tr_comp, g_tr_snd);
            g_trace_last = nw;
        }
        t_next += interval;
        uint64_t after = now_us();
        if (t_next + interval < after) t_next = after;
        if (after - t_stat >= 1000000ULL) {
            double dt = (double)(after - t_stat) / 1e6;
            double nf = sec_frames > 0 ? (double)sec_frames : 1.0;
            if (g_enc_thread) {
                pthread_mutex_lock(&g_enc_mu);
                d_enc = g_enc_sum_us; g_enc_sum_us = 0;
                pthread_mutex_unlock(&g_enc_mu);
            }
            printf("[STAT] t=%.2f %.1f fps | %.2f MB/s | sent=%u | cap %.1f comp %.1f enc %.1f snd %.1f ms | sq=%u\n",
                   (double)(after - g_run_t0_us) / 1e6,
                   sec_frames / dt, sec_bytes / 1048576.0 / dt, sent,
                   d_cap / 1000.0 / nf, d_comp / 1000.0 / nf, d_enc / 1000.0 / nf, d_snd / 1000.0 / nf,
                   g_srvd_sq);
            fflush(stdout);
            sec_frames = 0; sec_bytes = 0; t_stat = after;
            d_cap = d_comp = d_enc = d_snd = 0;
        }
        if (jp_owned) { free(jp); jp_owned = 0; }   /* v16: release the per-frame heap copy after send */
    }

    printf("[DONE] sent %u frames in %.1fs\n", sent, (now_us() - t0) / 1e6); fflush(stdout);
    if (alive) {
        uint8_t serr = 0xFF;
        if (send_pkt(cli, MSG_STOP_SESSION, 0, seq++, NULL, 0) == 0) drain_rx(cli, 3000, MSG_STOP_SESSION, &serr);
        printf("[STOP] STOP_SESSION err=%u\n", serr); fflush(stdout);
        if (gate_off) {
            sg.enable = 0; err = 0xFF;
            if (send_pkt(cli, MSG_SET_GATE, 0, seq++, &sg, sizeof(sg)) == 0) drain_rx(cli, 2000, MSG_SET_GATE, &err);
            printf("[STOP] SET_GATE(0) err=%u\n", err); fflush(stdout);
        }
        drain_rx(cli, 1200, -1, NULL);
    }
    close(cli); close(srv);
    return 0;
}