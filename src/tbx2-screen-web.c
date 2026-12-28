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
struct client { int fd; long long last_ms; };

static int listen_fd = -1;
static int frame_fd = -1;
static int fb_fd = -1;
static struct fb_var_screeninfo vin;
static struct fb_fix_screeninfo fin;
static size_t fb_size;
static unsigned char *raw_buf, *rgb_buf, *prev_rgb;
static int out_w, out_h, scale_f = 1, quality = 60, fps = 10;
static int have_prev = 0;
static struct ring_frame ring[MAX_RING];
static int ring_count = 0, ring_head = 0;
static size_t ring_bytes = 0;
static unsigned long frame_seq = 0;
static struct client clients[MAX_CLIENTS];
static struct timespec started_at;

static void die(const char *msg) { perror(msg); exit(1); }
static long long mono_ms(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (long long)t.tv_sec * 1000 + t.tv_nsec / 1000000; }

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
    return send_all(fd, hdr, (size_t)n, 1200) &&
           send_all(fd, jpg, len, 1200) &&
           send_all(fd, "\r\n", 2, 1200);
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

static int client_send(int slot, const unsigned char *jpg, size_t len)
{
    if (clients[slot].fd < 0) return 0;
    if (!send_stream_frame(clients[slot].fd, jpg, len)) {
        close(clients[slot].fd);
        clients[slot].fd = -1;
        return 0;
    }
    clients[slot].last_ms = mono_ms();
    return 1;
}

static int broadcast(const unsigned char *jpg, size_t len)
{
    for (int i = 0; i < MAX_CLIENTS; i++) {
        if (clients[i].fd >= 0) client_send(i, jpg, len);
    }
    return 1;
}

/* A static console produces no changed frames.  Keep every live MJPEG
   connection fed with the newest frame so browsers finish loading it (and
   detect dead links) instead of waiting forever for the next boundary. */
static void heartbeat_clients(const unsigned char *jpg, size_t len)
{
    long long now = mono_ms();
    for (int i = 0; i < MAX_CLIENTS; i++) {
        if (clients[i].fd >= 0 && now - clients[i].last_ms >= 700)
            client_send(i, jpg, len);
    }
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
"*{box-sizing:border-box}body{margin:0;background:#0a0e13;color:#d6e2ec;font-family:system-ui,'Segoe UI',sans-serif;overflow:hidden}"
"header{display:flex;align-items:center;flex-wrap:wrap;gap:8px 14px;padding:9px 16px;border-bottom:1px solid #1d2a35;background:#0f151c}"
"header b{font-size:16px}header .host{color:#7f95a8;font-size:12px}"
".pill{display:flex;align-items:center;gap:7px;font-size:13px;background:#0b1620;border:1px solid #1f3444;border-radius:99px;padding:4px 10px}"
".dot{width:8px;height:8px;border-radius:50%;background:#f0a020;box-shadow:0 0 8px #f0a020}"
".dot.ok{background:#4ee6a8;box-shadow:0 0 8px #4ee6a8}.dot.bad{background:#ff5a70;box-shadow:0 0 8px #ff5a70}"
"#rtt{color:#8fb4cc;font-size:12px;font-variant-numeric:tabular-nums}"
"button{font:inherit;font-size:12px;cursor:pointer;border-radius:8px;padding:5px 10px;border:1px solid #2e557d;background:#12243e;color:#dcecff}"
"button:hover{border-color:#55d9ff;color:#fff}"
"#wrap{padding:10px 14px 8px;display:flex;justify-content:center;align-items:flex-start;height:calc(100vh - 88px)}"
"#screen{display:block;max-width:100%;max-height:100%;width:auto;height:auto;background:#000;border:1px solid #22303c;border-radius:4px;box-shadow:0 0 24px #000}"
"footer{padding:5px 16px;color:#6d8192;font-size:12px;display:flex;gap:14px;align-items:center}"
"footer a{color:#69b7ff;text-decoration:none}"
"#modal{position:fixed;inset:0;z-index:999;display:none;align-items:center;justify-content:center;background:rgba(4,8,12,.78);backdrop-filter:blur(3px)}"
"#modal.show{display:flex}"
".mbox{width:min(88vw,460px);background:#111a23;border:1px solid #b33a4d;border-radius:14px;padding:26px 24px;text-align:center;box-shadow:0 20px 60px #000}"
".mbox h2{margin:0 0 10px;font-size:22px;color:#ff6b7f}.mbox p{margin:0;color:#b9c9d8;font-size:14px;line-height:1.7}"
".mbox .sub{margin-top:10px;color:#6f8496;font-size:12px}"
"</style></head><body><header><b>TBX2-2 实时 HDMI 画面</b><span class='host' id='host'></span>"
"<div class='pill'><i class='dot' id='dot'></i><span id='linktext'>正在握手…</span></div>"
"<span id='rtt'>--</span><button onclick='startReplay()'>回放启动过程</button></header>"
"<div id='wrap'><img id='screen' src='/stream.mjpeg?replay=0' alt='HDMI 实时画面'></div>"
"<footer><a href='/snapshot.jpg' target='_blank'>当前截屏</a><a href='/status' target='_blank'>状态</a>"
"<span>实时流；启动后点击“回放启动过程”可重看启动日志</span></footer>"
"<div id='modal'><div class='mbox'><h2 id='mtitle'>失去链接</h2><p id='mtext'>与设备的连接已断开，正在自动重连…</p>"
"<p class='sub' id='msub'>请检查网线 / 设备是否在重启</p></div></div><script>"
"var host=location.hostname||'192.168.1.222';document.getElementById('host').textContent='http://'+host+'/';"
"var im=document.getElementById('screen'),dot=document.getElementById('dot'),lt=document.getElementById('linktext'),rt=document.getElementById('rtt'),modal=document.getElementById('modal'),mtitle=document.getElementById('mtitle'),mtext=document.getElementById('mtext');"
"var fail=0,online=false,hadOffline=false,retry=null,replaying=false,replayAt=0,replayTimer=null;"
"function showModal(title,text){mtitle.textContent=title;mtext.textContent=text;modal.className='show';}"
"function hideModal(){modal.className='';}"
"function setState(ok,msg){online=ok;dot.className='dot '+(ok?'ok':'bad');lt.textContent=ok?'链路正常':(msg||'失去链接');if(ok)hideModal();else showModal('失去链接',msg||'与设备的连接已断开，正在自动重连…');}"
"function startStream(replay){if(!replay)replaying=false;im.src='/stream.mjpeg?replay='+(replay?1:0)+'&t='+Date.now();}"
"function startReplay(){replaying=true;replayAt=Date.now();clearTimeout(replayTimer);replayTimer=setTimeout(function(){replayTimer=null;if(replaying){replaying=false;startStream(false);}},3800);startStream(true);}"
"im.onerror=function(){if(replaying){if(Date.now()-replayAt<600)return;replaying=false;clearTimeout(replayTimer);clearTimeout(retry);retry=setTimeout(function(){retry=null;startStream(false);},120);return;}setState(false,'实时画面流已断开，正在自动重连…');clearTimeout(retry);retry=setTimeout(function(){retry=null;startStream(false);},1500);};"
"im.onload=function(){if(replaying){replaying=false;clearTimeout(replayTimer);replayTimer=null;startStream(false);return;}setState(true,'链路正常');};"
"function pingLoop(){"
"var t0=Date.now(),ctrl=new AbortController(),timer=setTimeout(function(){ctrl.abort();},1200);"
"function done(){clearTimeout(timer);}"
"fetch('/ping?t='+t0,{cache:'no-store',signal:ctrl.signal}).then(function(r){if(!r.ok)throw new Error('http '+r.status);return r.json();}).then(function(j){"
"done();var t1=Date.now(),rtt=t1-t0,off=Math.round(j.s-(t0+t1)/2);"
"rt.textContent='握手 RTT '+rtt+' ms · 时钟偏移 '+(off>=0?'+':'')+off+' ms';fail=0;setState(true,'链路正常');"
"if(hadOffline){hadOffline=false;startStream(false);}"
"}).catch(function(e){done();fail++;hadOffline=true;if(fail>=2){setState(false,'与设备的连接已断开，正在自动重连…');}});"
"}"
"setInterval(pingLoop,700);pingLoop();"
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
                /* Send the replay from a short-lived child process.  The ring
                   is copy-on-write at fork, so the parent keeps capturing,
                   serving /ping, and broadcasting live frames without stalls. */
                int start = (ring_head + ring_count - MAX_RING) % MAX_RING;
                if (ring_count < MAX_RING) start = ring_head;
                pid_t pid = fork();
                if (pid == 0) {
                    for (int i = 0; i < ring_count; i++) {
                        int idx = (start + i) % MAX_RING;
                        if (!ring[idx].p) continue;
                        if (!send_stream_frame(fd, ring[idx].p, ring[idx].len)) break;
                        usleep(15000);
                    }
                    close(fd);
                    _exit(0);
                }
                close(fd);
                continue;
            } else if (ring_count > 0) {
                /* live mode: push the newest frame immediately so a static
                   console still appears at once instead of waiting for a change */
                int idx = (ring_head + ring_count - 1) % MAX_RING;
                if (ring[idx].p && !send_stream_frame(fd, ring[idx].p, ring[idx].len)) {
                    close(fd); continue;
                }
            }
            fcntl(fd, F_SETFL, fcntl(fd, F_GETFL, 0) | O_NONBLOCK);
            clients[slot].fd = fd;
            clients[slot].last_ms = mono_ms();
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
        } else if (strcmp(path, "/ping") == 0 || strcmp(path, "/api/ping") == 0) {
            struct timespec ts;
            clock_gettime(CLOCK_REALTIME, &ts);
            long long now_ms = (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
            long long t = 0;
            if (query) {
                char *tp = strstr(query, "t=");
                if (tp) t = strtoll(tp + 2, NULL, 10);
            }
            char body[256];
            int n = snprintf(body, sizeof(body),
                "{\"ok\":true,\"t\":%lld,\"s\":%lld,\"seq\":%lu}\n",
                t, now_ms, frame_seq);
            char h[256];
            int hn = snprintf(h, sizeof(h),
                "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: %d\r\nCache-Control: no-store\r\nAccess-Control-Allow-Origin: *\r\nConnection: close\r\n\r\n", n);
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
    signal(SIGCHLD, SIG_IGN);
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
    fcntl(listen_fd, F_SETFL, fcntl(listen_fd, F_GETFL, 0) | O_NONBLOCK);
    for (int i = 0; i < MAX_CLIENTS; i++) clients[i].fd = -1;
    struct timespec last = {0, 0};
    long long last_heartbeat = 0;
    for (;;) {
        struct timespec now; clock_gettime(CLOCK_MONOTONIC, &now);
        long ms = (now.tv_sec - last.tv_sec) * 1000L + (now.tv_nsec - last.tv_nsec) / 1000000L;
        if (ms < 0) ms = 0;
        if (ms >= 1000 / fps) {
            tick_frame();
            last = now;
        }
        if (ring_count > 0) {
            long long hm = mono_ms();
            if (hm - last_heartbeat >= 700) {
                int idx = (ring_head + ring_count - 1) % MAX_RING;
                if (ring[idx].p) heartbeat_clients(ring[idx].p, ring[idx].len);
                last_heartbeat = hm;
            }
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
