// SPDX-License-Identifier: MIT
// TBX2-2 HDMI framebuffer web mirror: reads /dev/fb0 (VDP fbdev)
// and serves a PVE-like live MJPEG page with replay of recent boot frames.
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/fb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#define STB_IMAGE_WRITE_IMPLEMENTATION
#include "stb_image_write.h"

#define MAX_CLIENTS 24
#define MAX_RING 192
#define MAX_RING_BYTES (48u * 1024u * 1024u)

struct jpeg_buf { unsigned char *p; size_t len, cap; };
struct ring_frame { unsigned char *p; size_t len; unsigned long seq; };
struct client { int fd; };

static int listen_fd = -1;
static int frame_fd = -1;
static int fb_fd = -1;
static struct fb_var_screeninfo vin;
static struct fb_fix_screeninfo fin;
static size_t fb_size;
static unsigned char *raw_buf, *rgb_buf, *prev_rgb;
static int out_w, out_h, scale_f = 1, quality = 60, fps = 6;
static int have_prev = 0;
static struct ring_frame ring[MAX_RING];
static int ring_count = 0, ring_head = 0;
static size_t ring_bytes = 0;
static unsigned long frame_seq = 0;
static struct client clients[MAX_CLIENTS];
static struct timespec started_at;

static void die(const char *msg) { perror(msg); exit(1); }

static int send_all(int fd, const void *buf, size_t len, int timeout_ms)
{
    const unsigned char *p = buf;
    size_t off = 0;
    while (off < len) {
        ssize_t n = send(fd, p + off, len - off, MSG_NOSIGNAL);
        if (n > 0) { off += (size_t)n; continue; }
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            struct pollfd pfd = { fd, POLLOUT, 0 };
            int pr = poll(&pfd, 1, timeout_ms);
            if (pr <= 0) return 0;
            continue;
        }
        return 0;
    }
    return 1;
}

static int send_stream_frame(int fd, const unsigned char *jpg, size_t len)
{
    char hdr[128];
    int n = snprintf(hdr, sizeof(hdr),
        "--frame\r\nContent-Type: image/jpeg\r\nContent-Length: %zu\r\n\r\n", len);
    if (n <= 0) return 0;
    return send_all(fd, hdr, (size_t)n, 2500) &&
           send_all(fd, jpg, len, 2500) &&
           send_all(fd, "\r\n", 2, 2500);
}

static void jpeg_cb(void *ctx, void *data, int size)
{
    struct jpeg_buf *b = ctx;
    if (size <= 0) return;
    if (b->len + (size_t)size > b->cap) {
        size_t cap = b->cap ? b->cap : 65536;
        while (cap < b->len + (size_t)size) cap *= 2;
        unsigned char *np = realloc(b->p, cap);
        if (!np) return;
        b->p = np; b->cap = cap;
    }
    memcpy(b->p + b->len, data, (size_t)size);
    b->len += (size_t)size;
}

static inline unsigned char field8(uint32_t v, struct fb_bitfield b)
{
    if (!b.length) return 0;
    uint32_t m = (1u << b.length) - 1;
    uint32_t x = (v >> b.offset) & m;
    if (b.length >= 8) return (unsigned char)(x >> (b.length - 8));
    return (unsigned char)((x * 255u) / m);
}

static int capture_to_rgb(void)
{
    ssize_t got = pread(fb_fd, raw_buf, fb_size, 0);
    if (got <= 0) return 0;
    int bytes_pp = vin.bits_per_pixel / 8;
    if (bytes_pp != 2 && bytes_pp != 4) return 0;
    for (int sy = 0; sy < out_h; sy++) {
        int y = sy * scale_f;
        const unsigned char *line = raw_buf + (size_t)(vin.yoffset + y) * fin.line_length +
                                    (size_t)vin.xoffset * (size_t)bytes_pp;
        unsigned char *dst = rgb_buf + (size_t)sy * (size_t)out_w * 3;
        for (int sx = 0; sx < out_w; sx++) {
            int x = sx * scale_f;
            uint32_t px = 0;
            memcpy(&px, line + (size_t)x * (size_t)bytes_pp, (size_t)bytes_pp);
            unsigned char r = field8(px, vin.red);
            unsigned char g = field8(px, vin.green);
            unsigned char b = field8(px, vin.blue);
            if (bytes_pp == 2) { /* RGB565: accept bitfield values already scaled */ }
            dst[sx * 3 + 0] = r; dst[sx * 3 + 1] = g; dst[sx * 3 + 2] = b;
        }
    }
    return 1;
}

static void ring_push(const unsigned char *jpg, size_t len)
{
    unsigned char *copy = malloc(len);
    if (!copy) return;
    memcpy(copy, jpg, len);
    if (ring_count == MAX_RING || ring_bytes + len > MAX_RING_BYTES) {
        struct ring_frame *old = &ring[ring_head];
        ring_bytes -= old->len;
        free(old->p);
        old->p = NULL; old->len = 0;
        ring_head = (ring_head + 1) % MAX_RING;
        if (ring_count == MAX_RING) ring_count--;
    }
    int idx = (ring_head + ring_count) % MAX_RING;
    ring[idx].p = copy; ring[idx].len = len; ring[idx].seq = ++frame_seq;
    ring_count++;
    ring_bytes += len;
}

static void reap_clients(void)
{
    for (int i = 0; i < MAX_CLIENTS; i++) {
        if (clients[i].fd < 0) continue;
        struct pollfd p = { clients[i].fd, POLLIN | POLLRDHUP, 0 };
        int r = poll(&p, 1, 0);
        if (r <= 0) continue;
        if (p.revents & (POLLIN | POLLHUP | POLLERR | POLLRDHUP)) {
            char tmp;
            ssize_t rr = recv(clients[i].fd, &tmp, 1, MSG_PEEK | MSG_DONTWAIT);
            if (rr <= 0) {
                close(clients[i].fd);
                clients[i].fd = -1;
            }
        }
    }
}

static int broadcast(const unsigned char *jpg, size_t len)
{
    for (int i = 0; i < MAX_CLIENTS; i++) {
        if (clients[i].fd < 0) continue;
        if (!send_stream_frame(clients[i].fd, jpg, len)) {
            close(clients[i].fd);
            clients[i].fd = -1;
        }
    }
    return 1;
}

static void tick_frame(void)
{
    if (!capture_to_rgb()) return;
    if (have_prev && memcmp(rgb_buf, prev_rgb, (size_t)out_w * out_h * 3) == 0) return;
    struct jpeg_buf jb = {0};
    if (!stbi_write_jpg_to_func(jpeg_cb, &jb, out_w, out_h, 3, rgb_buf, quality)) {
        free(jb.p); return;
    }
    memcpy(prev_rgb, rgb_buf, (size_t)out_w * out_h * 3);
    have_prev = 1;
    ring_push(jb.p, jb.len);
    broadcast(jb.p, jb.len);
    free(jb.p);
}

static const char *page_html =
"<!doctype html><html lang='zh-CN'><head><meta charset='utf-8'>"
"<meta name='viewport' content='width=device-width,initial-scale=1'>"
"<title>TBX2-2 HDMI 实时画面</title><style>"
"*{box-sizing:border-box}body{margin:0;background:#0a0e13;color:#d6e2ec;font-family:system-ui,'Segoe UI',sans-serif}"
"header{display:flex;align-items:center;gap:14px;padding:12px 18px;border-bottom:1px solid #1d2a35;background:#0f151c}"
"header b{font-size:17px}header span{color:#7f95a8;font-size:13px}"
"#wrap{padding:14px;display:flex;justify-content:center}"
"#screen{display:block;max-width:100%;max-height:calc(100vh - 112px);width:auto;height:auto;"
"background:#000;border:1px solid #22303c;border-radius:4px;box-shadow:0 0 24px #000}"
"footer{padding:8px 18px;color:#6d8192;font-size:13px}footer a{color:#69b7ff;text-decoration:none;margin-right:14px}"
"</style></head><body><header><b>TBX2-2 实时 HDMI 画面</b>"
"<span>http://192.168.1.222 · 直接读取 VDP 帧缓冲</span></header>"
"<div id='wrap'><img id='screen' src='/stream.mjpeg?replay=1' alt='HDMI 实时画面'></div>"
"<footer><a href='/snapshot.jpg' target='_blank'>截屏</a><a href='/status' target='_blank'>状态</a>"
"启动控制台与恢复模式均可查看</footer><script>"
"const im=document.getElementById('screen');let t;im.onerror=()=>{clearTimeout(t);t=setTimeout(()=>{im.src='/stream.mjpeg?replay=1&t='+Date.now();},1500);};"
"</script></body></html>";

static void handle_root(void)
{
    for (;;) {
        struct sockaddr_in ca; socklen_t cl = sizeof(ca);
        int fd = accept(listen_fd, (struct sockaddr *)&ca, &cl);
        if (fd < 0) { if (errno == EINTR) continue; break; }
        int one = 1; setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
        struct timeval tv = { 3, 0 };
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
        char req[4096] = {0};
        ssize_t nr = recv(fd, req, sizeof(req) - 1, 0);
        if (nr <= 0) { close(fd); continue; }
        char path[512] = {0}, method[16] = {0};
        sscanf(req, "%15s %511s", method, path);
        char *q = strchr(path, '?');
        char *query = NULL;
        int replay = 0;
        if (q) { query = q + 1; if (strstr(q, "replay=1")) replay = 1; *q = 0; }
        if (strcmp(path, "/") == 0 || strcmp(path, "/index.html") == 0) {
            char h[256];
            int n = snprintf(h, sizeof(h), "HTTP/1.1 200 OK\r\nContent-Type: text/html; charset=utf-8\r\nContent-Length: %zu\r\nCache-Control: no-store\r\nConnection: close\r\n\r\n", strlen(page_html));
            send_all(fd, h, (size_t)n, 3000); send_all(fd, page_html, strlen(page_html), 3000);
            close(fd);
        } else if (strcmp(path, "/stream.mjpeg") == 0) {
            const char *h = "HTTP/1.1 200 OK\r\nContent-Type: multipart/x-mixed-replace; boundary=frame\r\nCache-Control: no-store\r\nConnection: close\r\n\r\n";
            if (!send_all(fd, h, strlen(h), 3000)) { close(fd); continue; }
            int slot = -1;
            for (int i = 0; i < MAX_CLIENTS; i++) if (clients[i].fd < 0) { slot = i; break; }
            if (slot < 0) { close(fd); continue; }
            if (replay && ring_count > 0) {
                int start = (ring_head + ring_count - MAX_RING) % MAX_RING;
                if (ring_count < MAX_RING) start = ring_head;
                for (int i = 0; i < ring_count; i++) {
                    int idx = (start + i) % MAX_RING;
                    if (!ring[idx].p) continue;
                    if (!send_stream_frame(fd, ring[idx].p, ring[idx].len)) { slot = -1; break; }
                    usleep(60000);
                }
                if (slot < 0) { close(fd); continue; }
            }
            fcntl(fd, F_SETFL, fcntl(fd, F_GETFL, 0) | O_NONBLOCK);
            clients[slot].fd = fd;
        } else if (strcmp(path, "/snapshot.jpg") == 0) {
            unsigned char *jpg = NULL; size_t len = 0;
            if (ring_count > 0) {
                int frame = ring_count - 1;
                if (query) {
                    char *fp = strstr(query, "frame=");
                    if (fp) { frame = atoi(fp + 6); }
                }
                if (frame < 0) frame = 0;
                if (frame >= ring_count) frame = ring_count - 1;
                int idx = (ring_head + frame) % MAX_RING;
                if (ring[idx].p) { jpg = ring[idx].p; len = ring[idx].len; }
            }
            char h[256];
            if (jpg) {
                int n = snprintf(h, sizeof(h), "HTTP/1.1 200 OK\r\nContent-Type: image/jpeg\r\nContent-Length: %zu\r\nCache-Control: no-store\r\nConnection: close\r\n\r\n", len);
                send_all(fd, h, (size_t)n, 3000); send_all(fd, jpg, len, 3000);
            } else {
                const char *e = "HTTP/1.1 503 Service Unavailable\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
                send_all(fd, e, strlen(e), 3000);
            }
            close(fd);
        } else if (strcmp(path, "/status") == 0) {
            char body[512];
            double up = 0;
            FILE *f = fopen("/proc/uptime", "r");
            if (f) { fscanf(f, "%lf", &up); fclose(f); }
            int nc = 0; for (int i = 0; i < MAX_CLIENTS; i++) if (clients[i].fd >= 0) nc++;
            int n = snprintf(body, sizeof(body),
                "{\"mode\":\"console-console\",\"width\":%d,\"height\":%d,\"fps\":%d,\"frames\":%lu,\"seq\":%lu,\"clients\":%d,\"ring\":%d,\"uptime\":%.1f}\n",
                out_w, out_h, fps, frame_seq, frame_seq, nc, ring_count, up);
            char h[256];
            int hn = snprintf(h, sizeof(h), "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: %d\r\nCache-Control: no-store\r\nConnection: close\r\n\r\n", n);
            send_all(fd, h, (size_t)hn, 3000); send_all(fd, body, (size_t)n, 3000);
            close(fd);
        } else {
            const char *h = "HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
            send_all(fd, h, strlen(h), 3000);
            close(fd);
        }
    }
}

static void set_scale(int s) { if (s < 1) s = 1; if (s > 4) s = 4; scale_f = s; }

int main(int argc, char **argv)
{
    int port = 80;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-p") || !strcmp(argv[i], "--port")) { if (++i < argc) port = atoi(argv[i]); }
        else if (!strcmp(argv[i], "-f") || !strcmp(argv[i], "--fps")) { if (++i < argc) fps = atoi(argv[i]); }
        else if (!strcmp(argv[i], "-q") || !strcmp(argv[i], "--quality")) { if (++i < argc) quality = atoi(argv[i]); }
        else if (!strcmp(argv[i], "-s") || !strcmp(argv[i], "--scale")) { if (++i < argc) set_scale(atoi(argv[i])); }
    }
    if (fps < 1) fps = 1; if (fps > 15) fps = 15;
    if (quality < 20) quality = 20; if (quality > 95) quality = 95;
    signal(SIGPIPE, SIG_IGN);
    clock_gettime(CLOCK_MONOTONIC, &started_at);
    for (int i = 0; i < 200; i++) {
        fb_fd = open("/dev/fb0", O_RDONLY);
        if (fb_fd >= 0) break;
        usleep(100000);
    }
    if (fb_fd < 0) die("open /dev/fb0");
    if (ioctl(fb_fd, FBIOGET_VSCREENINFO, &vin) < 0) die("FBIOGET_VSCREENINFO");
    if (ioctl(fb_fd, FBIOGET_FSCREENINFO, &fin) < 0) die("FBIOGET_FSCREENINFO");
    out_w = vin.xres / scale_f; out_h = vin.yres / scale_f;
    fb_size = (size_t)fin.line_length * (size_t)(vin.yoffset + vin.yres);
    if (fb_size < (size_t)vin.xres * (size_t)vin.yres * (size_t)(vin.bits_per_pixel / 8)) fb_size = (size_t)vin.xres * (size_t)vin.yres * (size_t)(vin.bits_per_pixel / 8);
    raw_buf = malloc(fb_size);
    rgb_buf = malloc((size_t)out_w * out_h * 3);
    prev_rgb = malloc((size_t)out_w * out_h * 3);
    if (!raw_buf || !rgb_buf || !prev_rgb) die("malloc");
    fprintf(stderr, "fb %dx%d bpp=%d stride=%d -> stream %dx%d port=%d fps=%d q=%d\n",
        vin.xres, vin.yres, vin.bits_per_pixel, fin.line_length, out_w, out_h, port, fps, quality);
    listen_fd = socket(AF_INET, SOCK_STREAM, 0);
    if (listen_fd < 0) die("socket");
    int one = 1; setsockopt(listen_fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in sa = {0};
    sa.sin_family = AF_INET; sa.sin_addr.s_addr = htonl(INADDR_ANY); sa.sin_port = htons((uint16_t)port);
    if (bind(listen_fd, (struct sockaddr *)&sa, sizeof(sa)) < 0) die("bind");
    if (listen(listen_fd, 16) < 0) die("listen");
    for (int i = 0; i < MAX_CLIENTS; i++) clients[i].fd = -1;
    struct timespec last = {0, 0};
    for (;;) {
        struct timespec now; clock_gettime(CLOCK_MONOTONIC, &now);
        long ms = (now.tv_sec - last.tv_sec) * 1000L + (now.tv_nsec - last.tv_nsec) / 1000000L;
        if (ms < 0) ms = 0;
        if (ms >= 1000 / fps) {
            tick_frame();
            last = now;
        }
        int timeout = 1000 / fps - (int)ms;
        if (timeout < 5) timeout = 5; if (timeout > 200) timeout = 200;
        struct pollfd pfd = { listen_fd, POLLIN, 0 };
        int pr = poll(&pfd, 1, timeout);
        if (pr > 0 && (pfd.revents & POLLIN)) handle_root();
        reap_clients();
    }
    return 0;
}
