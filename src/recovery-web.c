/* TBX2-2 recovery dashboard: tiny static HTTP server for the recovery initramfs.
 * Single static MUSL/aarch64 binary; no external libraries, no CGI files.
 * Port 80: GET / (UI), GET /api/status (JSON), POST /api/reboot (restart).
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <sys/utsname.h>
#include <time.h>
#include <unistd.h>

#ifndef SYS_reboot
#define SYS_reboot 142
#endif
#ifndef LINUX_REBOOT_MAGIC1
#define LINUX_REBOOT_MAGIC1 0xfee1dead
#define LINUX_REBOOT_MAGIC2 672274793
#define LINUX_REBOOT_CMD_RESTART 0x01234567
#endif

static const char PAGE[] =
"<!doctype html><html lang='zh-CN'><head><meta charset='utf-8'>"
"<meta name='viewport' content='width=device-width,initial-scale=1'>"
"<title>TBX2-2 恢复模式</title><style>"
"*{box-sizing:border-box}body{margin:0;font-family:system-ui,'Segoe UI','Microsoft YaHei',sans-serif;background:radial-gradient(circle at 20% 0%,#11324a 0,#070b16 55%);color:#e6edf7;min-height:100vh}"
"header{max-width:980px;margin:auto;padding:30px 22px 10px;display:flex;align-items:center;justify-content:space-between;gap:12px}"
"h1{font-size:23px;margin:0;letter-spacing:.5px}.badge{background:#3b0d18;color:#ff7b93;border:1px solid #ff476c;border-radius:999px;padding:7px 13px;font-weight:700;font-size:12px;letter-spacing:1px;box-shadow:0 0 28px #ff476633}"
"main{max-width:980px;margin:auto;padding:10px 22px 34px}.sub{color:#9bb0c9;margin:0 0 20px;font-size:14px}"
".grid{display:grid;grid-template-columns:repeat(auto-fit,minmax(200px,1fr));gap:12px}"
".card{background:#0f1b31cc;border:1px solid #243a5b;border-radius:14px;padding:16px 17px;box-shadow:0 10px 30px #0008}"
".label{color:#8da5c4;font-size:12px;margin-bottom:8px}.value{font-size:19px;font-weight:650;word-break:break-word}.mono{font-family:ui-monospace,Consolas,monospace;font-size:13px;color:#8fe9ff}"
".good{color:#4ee6a8}.panel{background:#0f1b31cc;border:1px solid #243a5b;border-radius:14px;padding:18px;margin-top:16px}"
".actions{display:flex;flex-wrap:wrap;gap:10px;margin-top:14px}button{font:inherit;cursor:pointer;border-radius:10px;padding:10px 16px;border:1px solid #2e557d;background:#12243e;color:#dcecff;font-weight:600}button:hover{border-color:#55d9ff;color:#fff}button.primary{background:#0d5f79;border-color:#22d3ee;color:#fff}button.danger{background:#4a1020;border-color:#ff5d7d;color:#ffd5de}"
"button:disabled{opacity:.5;cursor:wait}.msg{margin-top:12px;color:#ffd27a;min-height:22px;font-size:14px}ul{margin:10px 0 0;padding-left:20px;color:#b4c6dc;line-height:1.75;font-size:14px}code{background:#071323;padding:2px 6px;border-radius:5px;color:#8fe9ff}footer{color:#637896;font-size:12px;margin-top:18px;text-align:center}.dot{display:inline-block;width:8px;height:8px;border-radius:50%;background:#4ee6a8;margin-right:6px;box-shadow:0 0 10px #4ee6a8}"
"</style></head><body><header><h1>TBX2-2 恢复模式</h1><span class='badge'>RECOVERY MODE</span></header><main>"
"<p class='sub'><span class='dot'></span>本页由设备 initramfs 中的独立恢复内核直接提供；不依赖 Debian 根文件系统。</p>"
"<div class='grid'>"
"<div class='card'><div class='label'>主机状态</div><div class='value good' id='mode'>恢复环境在线</div><div class='mono' id='kernel'>加载中...</div></div>"
"<div class='card'><div class='label'>网络地址</div><div class='value mono' id='ip'>192.168.1.222</div><div class='mono' id='webport'>HTTP :80 · SHELL :23</div></div>"
"<div class='card'><div class='label'>运行时间</div><div class='value' id='uptime'>--</div><div class='mono' id='host'>--</div></div>"
"<div class='card'><div class='label'>内存可用 / 总量</div><div class='value' id='mem'>--</div><div class='mono' id='memfree'>--</div></div>"
"<div class='card'><div class='label'>eMMC</div><div class='value' id='emmc'>--</div><div class='mono' id='emmcro'>--</div></div>"
"<div class='card'><div class='label'>恢复入口</div><div class='value good'>黑按钮 / misc 标记</div><div class='mono'>GPIO6_2 低电平触发</div></div>"
"</div>"
"<div class='panel'><div class='label'>可用操作</div><div class='actions'>"
"<button onclick='load()'>刷新状态</button>"
"<button onclick='openShell()'>打开命令行说明</button>"
"<button class='primary' onclick='reboot()'>重启返回 Debian</button>"
"</div><div class='msg' id='msg'></div>"
"<ul><li>网页只读展示状态并提供重启；完整 root shell 仍在 <code>192.168.1.222:23</code>（Telnet/原始 TCP）。</li>"
"<li>恢复内核来自 eMMC 内核槽 <code>LBA 0x900000</code> 的 auto 镜像，恢复模式不挂载 Debian 根文件系统。</li>"
"<li>恢复启动后会自动清除 <code>misc</code> 的 <code>boot-recovery</code> 标记；点击“重启返回 Debian”或执行 <code>reboot -f</code> 都会回到正常系统。</li>"
"<li>原厂 bootloader 位于 LBA 0，任何恢复操作都不要覆盖它；内核槽备份在主机 <code>tbx2_inspect/recovery-auto4/kernel-slot-auto3-backup.bin</code>。</li></ul></div>"
"<footer>TBX2-2 · Hi3798MV320 · 6.18.64 主线内核 · 本地恢复仪表盘</footer></main><script>"
"function secs(s){s=Math.floor(s);var m=Math.floor(s/60),h=Math.floor(m/60);m%=60;if(h)return h+' 小时 '+m+' 分钟';return m+' 分 '+(s%60)+' 秒'}"
"function load(){fetch('/api/status',{cache:'no-store'}).then(function(r){return r.json()}).then(function(d){"
"document.getElementById('kernel').textContent=d.kernel;document.getElementById('uptime').textContent=secs(d.uptime);document.getElementById('host').textContent='hostname: '+d.hostname;"
"document.getElementById('mem').textContent=Math.round(d.mem_avail_kb/1024)+' MiB';document.getElementById('memfree').textContent='可用 / 全部 '+Math.round(d.mem_total_kb/1024)+' MiB';"
"document.getElementById('emmc').textContent=(d.emmc_size_bytes/1073741824).toFixed(2)+' GiB';document.getElementById('emmcro').textContent='ro='+d.emmc_ro+' · rootfs=initramfs(recovery)';"
"}).catch(function(e){document.getElementById('msg').textContent='状态接口暂时不可达: '+e})}"
"function openShell(){document.getElementById('msg').textContent='命令行: 同一局域网运行 telnet 192.168.1.222 23（或 nc 192.168.1.222 23），root 无需密码。';}"
"function reboot(){if(!confirm('确认重启回到 Debian？'))return;document.getElementById('msg').textContent='已发送重启请求，约 12–25 秒后正常系统恢复...';fetch('/api/reboot',{method:'POST'}).catch(function(){});}"
"load();setInterval(load,2000);</script></body></html>";

static void send_all(int fd, const void *buf, size_t len) {
    const char *p = buf;
    while (len) {
        ssize_t n = write(fd, p, len);
        if (n <= 0) { if (errno == EINTR) continue; break; }
        p += n; len -= (size_t)n;
    }
}

static void send_resp(int fd, int status, const char *ctype, const char *body, size_t len) {
    char hdr[512];
    const char *s = status == 200 ? "OK" : status == 404 ? "Not Found" : "Internal Server Error";
    int n = snprintf(hdr, sizeof(hdr),
        "HTTP/1.1 %d %s\r\nContent-Type: %s\r\nContent-Length: %zu\r\n"
        "Cache-Control: no-store\r\nConnection: close\r\n\r\n",
        status, s, ctype, len);
    send_all(fd, hdr, (size_t)n);
    if (body && len) send_all(fd, body, len);
}

static long read_long(const char *path, long def) {
    FILE *f = fopen(path, "r");
    long v = def;
    if (!f) return def;
    if (fscanf(f, "%ld", &v) != 1) v = def;
    fclose(f);
    return v;
}

static void html_escape(const char *in, char *out, size_t outsz) {
    size_t o = 0;
    for (; *in && o + 6 < outsz; in++) {
        unsigned char c = (unsigned char)*in;
        if (c == '<' || c == '>' || c == '&') {
            int n = snprintf(out + o, outsz - o, "&#%d;", c);
            if (n > 0) o += (size_t)n;
        } else if (c >= 32) out[o++] = (char)c;
    }
    out[o] = 0;
}

static long uptime_seconds(void) {
    FILE *f = fopen("/proc/uptime", "r");
    double u = 0;
    if (f) { if (fscanf(f, "%lf", &u) != 1) u = 0; fclose(f); }
    return (long)u;
}

static long meminfo_kb(const char *key) {
    FILE *f = fopen("/proc/meminfo", "r");
    char line[256];
    long v = 0;
    if (!f) return 0;
    while (fgets(line, sizeof(line), f)) {
        if (strncmp(line, key, strlen(key)) == 0) { sscanf(line + strlen(key), ": %ld", &v); break; }
    }
    fclose(f);
    return v;
}

static void handle_client(int c) {
    char req[2048];
    ssize_t n = read(c, req, sizeof(req) - 1);
    if (n <= 0) return;
    req[n] = 0;
    char method[8] = "", path[256] = "";
    sscanf(req, "%7s %255s", method, path);

    if (strcmp(path, "/") == 0 || strcmp(path, "/index.html") == 0) {
        send_resp(c, 200, "text/html; charset=utf-8", PAGE, sizeof(PAGE) - 1);
        return;
    }
    if (strcmp(path, "/api/status") == 0) {
        struct utsname u; memset(&u, 0, sizeof(u));
        uname(&u);
        char host[128] = ""; gethostname(host, sizeof(host) - 1);
        char host_e[256], kern_e[512];
        html_escape(host, host_e, sizeof(host_e));
        snprintf(kern_e, sizeof(kern_e), "%s %s", u.release, u.machine);
        long sectors = read_long("/sys/block/mmcblk0/size", 0);
        long ro = read_long("/sys/block/mmcblk0/ro", -1);
        long mt = meminfo_kb("MemTotal:");
        long ma = meminfo_kb("MemAvailable:");
        char json[1536];
        int j = snprintf(json, sizeof(json),
            "{\"mode\":\"recovery\",\"hostname\":\"%s\",\"kernel\":\"%s\",\"ip\":\"192.168.1.222\","
            "\"uptime\":%ld,\"mem_total_kb\":%ld,\"mem_avail_kb\":%ld,"
            "\"emmc_size_bytes\":%lld,\"emmc_ro\":%ld,\"shell_port\":23}",
            host_e, kern_e, uptime_seconds(), mt, ma, (long long)sectors * 512LL, ro);
        send_resp(c, 200, "application/json", json, (size_t)j);
        return;
    }
    if (strcmp(path, "/api/reboot") == 0) {
        const char *ok = "{\"ok\":true,\"action\":\"reboot\"}";
        send_resp(c, 200, "application/json", ok, strlen(ok));
        sleep(1);
        sync();
        syscall(SYS_reboot, LINUX_REBOOT_MAGIC1, LINUX_REBOOT_MAGIC2, LINUX_REBOOT_CMD_RESTART, 0);
        _exit(0);
    }
    const char *nf = "not found\n";
    send_resp(c, 404, "text/plain; charset=utf-8", nf, strlen(nf));
}

int main(void) {
    signal(SIGPIPE, SIG_IGN);
    signal(SIGCHLD, SIG_IGN);
    int s = socket(AF_INET, SOCK_STREAM, 0);
    if (s < 0) { perror("socket"); return 1; }
    int one = 1;
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in a;
    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_ANY);
    a.sin_port = htons(80);
    if (bind(s, (struct sockaddr *)&a, sizeof(a)) < 0) { perror("bind"); return 1; }
    if (listen(s, 16) < 0) { perror("listen"); return 1; }
    for (;;) {
        int c = accept(s, NULL, NULL);
        if (c < 0) { if (errno == EINTR) continue; usleep(20000); continue; }
        pid_t p = fork();
        if (p == 0) {
            close(s);
            alarm(10);
            handle_client(c);
            close(c);
            _exit(0);
        }
        close(c);
    }
}
