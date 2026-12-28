/* TBX2-2 recovery dashboard + firmware uploader: tiny static aarch64 MUSL server.
 * GET /, GET /api/status, POST /api/reboot, POST /api/upload?target=kernel|rootfs
 * The legacy standalone recovery image accepts kernel and rootfs uploads.
 * With -DTBX2_ROOTFS_ONLY (the public-firmware build) the server only accepts
 * rootfs uploads.  It NEVER writes LBA 0..4095 (bootloader + saved env at LBA
 * 2048) or LBA 4096..45055 (public/recovery firmware partition).
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <sys/utsname.h>
#include <unistd.h>

#ifndef SYS_reboot
#define SYS_reboot 142
#endif
#ifndef LINUX_REBOOT_MAGIC1
#define LINUX_REBOOT_MAGIC1 0xfee1dead
#define LINUX_REBOOT_MAGIC2 672274793
#define LINUX_REBOOT_CMD_RESTART 0x01234567
#endif

#define LBA_KERNEL 29360128ULL
#define BLOCK_SZ 512ULL
#define KERNEL_MAX_BYTES (36864ULL * BLOCK_SZ)
#define LBA_ROOTFS 7909376ULL
#define ROOTFS_MAX_BYTES (9ULL * 1024ULL * 1024ULL * 1024ULL)
#define EMMC_DEV "/dev/mmcblk0"

#ifdef TBX2_ROOTFS_ONLY
#define UPLOAD_TARGET_OPTIONS \
    "<option value='rootfs'>可替换系统 rootfs ext4 → LBA 0x78B000（最大 9 GiB）</option>"
#define UPLOAD_WARN \
    "公共固件模式只允许上传可替换系统的 rootfs ext4 镜像到 LBA 0x78B000。不会写 bootloader、U-Boot env、公共固件分区或内核槽；上传前会校验 ext4 魔数。"
#define KERNEL_NOTE \
    "<li>公共固件模式下网页只写可替换系统 rootfs 槽；公共内核与恢复层保留在独立 recovery 分区不动。</li>"
#else
#define UPLOAD_TARGET_OPTIONS \
    "<option value='kernel'>内核 uImage → LBA 0x1C00000（最大 18 MiB）</option>" \
    "<option value='rootfs'>Debian rootfs ext4 → LBA 0x78B000（最大 9 GiB）</option>"
#define UPLOAD_WARN \
    "上传前请确认镜像类型：内核必须是本仓库生成的 legacy uImage（会校验 uImage 头与 CRC），rootfs 必须是 ext4 镜像（仅校验 ext4 魔数）。只写正常启动的内核槽 / rootfs 槽，不修改恢复层所在分区；中断 rootfs 上传后可直接重新上传。"
#define KERNEL_NOTE \
    "<li>正在运行的正常系统来自内核槽 LBA 0x1C00000；上传新内核后会先校验 CRC，再写入该槽并同步，重启后生效。</li>"
#endif

static int g_port = 80;

static const char PAGE[] =
"<!doctype html><html lang='zh-CN'><head><meta charset='utf-8'>"
"<meta name='viewport' content='width=device-width,initial-scale=1'>"
"<title>TBX2-2 恢复模式</title><style>"
"*{box-sizing:border-box}body{margin:0;font-family:system-ui,'Segoe UI','Microsoft YaHei',sans-serif;background:radial-gradient(circle at 20% 0%,#11324a 0,#070b16 55%);color:#e6edf7;min-height:100vh}"
"header{max-width:1020px;margin:auto;padding:30px 22px 10px;display:flex;align-items:center;justify-content:space-between;gap:12px}"
"h1{font-size:23px;margin:0;letter-spacing:.5px}.badge{background:#3b0d18;color:#ff7b93;border:1px solid #ff476c;border-radius:999px;padding:7px 13px;font-weight:700;font-size:12px;letter-spacing:1px;box-shadow:0 0 28px #ff476633}"
"main{max-width:1020px;margin:auto;padding:10px 22px 34px}.sub{color:#9bb0c9;margin:0 0 20px;font-size:14px}"
".grid{display:grid;grid-template-columns:repeat(auto-fit,minmax(200px,1fr));gap:12px}"
".card{background:#0f1b31cc;border:1px solid #243a5b;border-radius:14px;padding:16px 17px;box-shadow:0 10px 30px #0008}"
".label{color:#8da5c4;font-size:12px;margin-bottom:8px}.value{font-size:19px;font-weight:650;word-break:break-word}.mono{font-family:ui-monospace,Consolas,monospace;font-size:13px;color:#8fe9ff}"
".good{color:#4ee6a8}.panel{background:#0f1b31cc;border:1px solid #243a5b;border-radius:14px;padding:18px;margin-top:16px}"
".actions{display:flex;flex-wrap:wrap;gap:10px;margin-top:14px}button{font:inherit;cursor:pointer;border-radius:10px;padding:10px 16px;border:1px solid #2e557d;background:#12243e;color:#dcecff;font-weight:600}button:hover{border-color:#55d9ff;color:#fff}button.primary{background:#0d5f79;border-color:#22d3ee;color:#fff}"
"button:disabled{opacity:.5;cursor:wait}.msg{margin-top:12px;color:#ffd27a;min-height:22px;font-size:14px}.okmsg{color:#4ee6a8}.errmsg{color:#ff7b93}"
"select,input[type=file]{font:inherit;color:#dcecff;background:#071323;border:1px solid #2e557d;border-radius:9px;padding:9px 10px;max-width:100%}"
".uprow{display:flex;flex-wrap:wrap;gap:10px;align-items:center}.uprow select{flex:1 1 320px}.uprow input{flex:1 1 240px}"
"progress{width:100%;height:12px;margin-top:14px;accent-color:#22d3ee}progress::-webkit-progress-bar{background:#071323;border-radius:99px}progress::-webkit-progress-value{background:linear-gradient(90deg,#0d7fa0,#22d3ee);border-radius:99px}"
"ul{margin:10px 0 0;padding-left:20px;color:#b4c6dc;line-height:1.75;font-size:14px}code{background:#071323;padding:2px 6px;border-radius:5px;color:#8fe9ff}footer{color:#637896;font-size:12px;margin-top:18px;text-align:center}.dot{display:inline-block;width:8px;height:8px;border-radius:50%;background:#4ee6a8;margin-right:6px;box-shadow:0 0 10px #4ee6a8}"
".warn{background:#2a1a0f;border:1px solid #7b4c1f;color:#ffd0a0;border-radius:10px;padding:10px 12px;font-size:13px;line-height:1.6;margin-top:10px}"
"</style></head><body><header><h1>TBX2-2 恢复模式</h1><span class='badge'>RECOVERY MODE</span></header><main>"
"<p class='sub'><span class='dot'></span>本页由设备 initramfs 中的独立恢复内核直接提供；不依赖 Debian 根文件系统。</p>"
"<div class='grid'>"
"<div class='card'><div class='label'>主机状态</div><div class='value good' id='mode'>恢复环境在线</div><div class='mono' id='kernel'>加载中...</div></div>"
"<div class='card'><div class='label'>网络地址</div><div class='value mono' id='ip'>192.168.1.222</div><div class='mono' id='webport'>HTTP :<span id='webportnum'>80</span> · SHELL :23</div></div>"
"<div class='card'><div class='label'>运行时间</div><div class='value' id='uptime'>--</div><div class='mono' id='host'>--</div></div>"
"<div class='card'><div class='label'>内存可用 / 总量</div><div class='value' id='mem'>--</div><div class='mono' id='memfree'>--</div></div>"
"<div class='card'><div class='label'>eMMC</div><div class='value' id='emmc'>--</div><div class='mono' id='emmcro'>--</div></div>"
"<div class='card'><div class='label'>恢复入口</div><div class='value good'>黑按钮 / misc 标记</div><div class='mono'>GPIO6_2 低电平触发</div></div>"
"</div>"
"<div class='panel'><div class='label'>固件上传与恢复</div>"
"<div class='uprow'><select id='target'>" UPLOAD_TARGET_OPTIONS "</select>"
"<input type='file' id='file' onchange='pick()'></div>"
"<progress id='upbar' max='100' value='0'></progress><div class='mono' id='upinfo'>未选择文件</div>"
"<div class='actions'><button class='primary' id='btnup' onclick='upload()'>上传并写入 eMMC</button><button onclick='reboot()'>重启验证</button></div>"
"<div class='msg' id='upmsg'></div>"
"<div class='warn'>" UPLOAD_WARN "</div></div>"
"<div class='panel'><div class='label'>可用操作</div><div class='actions'>"
"<button onclick='load()'>刷新状态</button>"
"<button onclick='openShell()'>打开命令行说明</button>"
"<button class='primary' onclick='reboot()'>重启返回 Debian</button>"
"</div><div class='msg' id='msg'></div>"
"<ul><li>网页提供固件上传、状态展示和重启；完整 root shell 仍在 <code>192.168.1.222:23</code>（Telnet/原始 TCP）。</li>"
KERNEL_NOTE
"<li>恢复启动后会自动清除 <code>misc</code> 的 <code>boot-recovery</code> 标记；点击“重启返回 Debian”或执行 <code>reboot -f</code> 都会回到正常系统。</li>"
"<li>原厂 bootloader 位于 LBA 0，任何恢复操作都不要覆盖它；恢复网页只写允许的槽位。</li></ul></div>"
"<footer>TBX2-2 · Hi3798MV320 · 7.3.6 主线内核 · 无显示器恢复仪表盘</footer></main><script>"
"function secs(s){s=Math.floor(s);var m=Math.floor(s/60),h=Math.floor(m/60);m%=60;if(h)return h+' 小时 '+m+' 分钟';return m+' 分 '+(s%60)+' 秒'}"
"function load(){document.getElementById('webportnum').textContent=location.port||'80';fetch('/api/status',{cache:'no-store'}).then(function(r){return r.json()}).then(function(d){"
"document.getElementById('kernel').textContent=d.kernel;document.getElementById('uptime').textContent=secs(d.uptime);document.getElementById('host').textContent='hostname: '+d.hostname;"
"document.getElementById('mem').textContent=Math.round(d.mem_avail_kb/1024)+' MiB';document.getElementById('memfree').textContent='可用 / 全部 '+Math.round(d.mem_total_kb/1024)+' MiB';"
"document.getElementById('emmc').textContent=(d.emmc_size_bytes/1073741824).toFixed(2)+' GiB';document.getElementById('emmcro').textContent='ro='+d.emmc_ro+' · rootfs=initramfs(recovery)';"
"}).catch(function(e){document.getElementById('msg').textContent='状态接口暂时不可达: '+e})}"
"function openShell(){document.getElementById('msg').textContent='命令行: 同一局域网运行 telnet 192.168.1.222 23（或 nc 192.168.1.222 23），root 无需密码。';}"
"function pick(){var f=document.getElementById('file').files[0];document.getElementById('upinfo').textContent=f?f.name+' · '+(f.size/1048576).toFixed(2)+' MiB':'未选择文件';document.getElementById('upbar').value=0;document.getElementById('upmsg').textContent='';document.getElementById('upmsg').className='msg';}"
"function upload(){var f=document.getElementById('file').files[0];if(!f){document.getElementById('upmsg').textContent='请先选择文件';return;}var target=document.getElementById('target').value;if(!confirm('确认把 '+f.name+' 写入 eMMC 的 '+target+' 区域？'))return;document.getElementById('btnup').disabled=true;document.getElementById('upmsg').className='msg';document.getElementById('upmsg').textContent='开始上传...';var xhr=new XMLHttpRequest();xhr.open('POST','/api/upload?target='+target);xhr.setRequestHeader('Content-Type','application/octet-stream');xhr.upload.onprogress=function(e){if(e.lengthComputable){document.getElementById('upbar').value=Math.floor(e.loaded/e.total*100);document.getElementById('upinfo').textContent='上传中 '+(e.loaded/1048576).toFixed(1)+' / '+(e.total/1048576).toFixed(1)+' MiB';}};xhr.onload=function(){document.getElementById('btnup').disabled=false;var msg='';try{msg=JSON.parse(xhr.responseText).message||xhr.responseText;}catch(e){msg=xhr.responseText;}document.getElementById('upmsg').textContent=msg;document.getElementById('upmsg').className=xhr.status===200?'msg okmsg':'msg errmsg';if(xhr.status===200){document.getElementById('upbar').value=100;document.getElementById('upinfo').textContent=f.name+' 已写入 '+target;}};xhr.onerror=function(){document.getElementById('btnup').disabled=false;document.getElementById('upmsg').className='msg errmsg';document.getElementById('upmsg').textContent='上传中断，请重新上传（恢复层仍可访问）';};xhr.send(f);}"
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
    const char *s = status == 200 ? "OK" : status == 400 ? "Bad Request" : status == 404 ? "Not Found" : status == 405 ? "Method Not Allowed" : "Internal Server Error";
    int n = snprintf(hdr, sizeof(hdr),
        "HTTP/1.1 %d %s\r\nContent-Type: %s\r\nContent-Length: %zu\r\n"
        "Cache-Control: no-store\r\nConnection: close\r\n\r\n",
        status, s, ctype, len);
    send_all(fd, hdr, (size_t)n);
    if (body && len) send_all(fd, body, len);
}

static void send_json(int fd, int status, const char *json) {
    send_resp(fd, status, "application/json", json, strlen(json));
}

static long read_long(const char *path, long def) {
    FILE *f = fopen(path, "r");
    long v = def;
    if (!f) return def;
    if (fscanf(f, "%ld", &v) != 1) v = def;
    fclose(f);
    return v;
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
        if (strncmp(line, key, strlen(key)) == 0) {
            sscanf(line + strlen(key), ": %ld", &v);
            break;
        }
    }
    fclose(f);
    return v;
}

static int read_headers(int c, char *buf, size_t cap) {
    size_t n = 0;
    while (n < cap - 1) {
        char ch;
        ssize_t r = read(c, &ch, 1);
        if (r <= 0) { if (r < 0 && errno == EINTR) continue; return -1; }
        buf[n++] = ch;
        if (n >= 4 && memcmp(buf + n - 4, "\r\n\r\n", 4) == 0) { buf[n] = 0; return (int)n; }
    }
    return -1;
}

static int header_value(const char *req, const char *name, char *out, size_t outsz) {
    const char *p = req;
    size_t nl = strlen(name);
    while (*p) {
        const char *e = strstr(p, "\r\n");
        if (!e) break;
        if (strncasecmp(p, name, nl) == 0 && p[nl] == ':') {
            const char *v = p + nl + 1;
            while (v < e && (*v == ' ' || *v == '\t')) v++;
            size_t len = (size_t)(e - v);
            if (len >= outsz) len = outsz - 1;
            memcpy(out, v, len);
            out[len] = 0;
            return 1;
        }
        p = e + 2;
    }
    return 0;
}

static int read_exact(int fd, unsigned char *buf, size_t len) {
    size_t got = 0;
    while (got < len) {
        ssize_t n = read(fd, buf + got, len - got);
        if (n <= 0) { if (n < 0 && errno == EINTR) continue; return -1; }
        got += (size_t)n;
    }
    return 0;
}

static uint32_t crc32_calc(const unsigned char *data, size_t len) {
    static uint32_t tab[256];
    static int init = 0;
    if (!init) {
        for (uint32_t i = 0; i < 256; i++) {
            uint32_t c = i;
            for (int k = 0; k < 8; k++) c = (c & 1) ? 0xEDB88320U ^ (c >> 1) : (c >> 1);
            tab[i] = c;
        }
        init = 1;
    }
    uint32_t c = 0xFFFFFFFFU;
    for (size_t i = 0; i < len; i++) c = tab[(c ^ data[i]) & 0xFF] ^ (c >> 8);
    return c ^ 0xFFFFFFFFU;
}

static uint32_t be32(const unsigned char *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

static int validate_uimage(const unsigned char *buf, size_t total) {
    if (total < 64) return 0;
    if (be32(buf) != 0x27051956U) return 0;
    uint32_t hcrc = be32(buf + 4);
    uint32_t dcrc = be32(buf + 24);
    uint32_t isize = be32(buf + 12);
    if ((uint64_t)isize + 64ULL != (uint64_t)total) return 0;
    unsigned char hdr[64];
    memcpy(hdr, buf, 64);
    memset(hdr + 4, 0, 4);
    if (crc32_calc(hdr, 64) != hcrc) return 0;
    if (crc32_calc(buf + 64, isize) != dcrc) return 0;
    return 1;
}

static int write_at(unsigned long long off, const unsigned char *buf, size_t len) {
    int fd = open(EMMC_DEV, O_WRONLY);
    if (fd < 0) return -1;
    if (lseek(fd, (off_t)off, SEEK_SET) != (off_t)off) { close(fd); return -1; }
    size_t done = 0;
    while (done < len) {
        ssize_t n = write(fd, buf + done, len - done);
        if (n <= 0) { if (errno == EINTR) continue; close(fd); return -1; }
        done += (size_t)n;
    }
    fsync(fd);
    close(fd);
    sync();
    return 0;
}

static void handle_upload(int c, const char *req, const char *path) {
    char val[64];
    if (!header_value(req, "Content-Length", val, sizeof(val))) {
        send_json(c, 400, "{\"ok\":false,\"message\":\"缺少 Content-Length\"}");
        return;
    }
    unsigned long long clen = strtoull(val, NULL, 10);
    int target_kernel = strstr(path, "target=kernel") != NULL;
    int target_rootfs = strstr(path, "target=rootfs") != NULL;
    if (!target_kernel && !target_rootfs) {
        send_json(c, 400,
#ifdef TBX2_ROOTFS_ONLY
            "{\"ok\":false,\"message\":\"未知固件目标，公共固件模式仅支持 rootfs\"}");
#else
            "{\"ok\":false,\"message\":\"未知固件目标，仅支持 kernel 或 rootfs\"}");
#endif
        return;
    }
    if (clen == 0) {
        send_json(c, 400, "{\"ok\":false,\"message\":\"文件为空\"}");
        return;
    }
    if (header_value(req, "Expect", val, sizeof(val)) && strncasecmp(val, "100-continue", 12) == 0) {
        const char *cont = "HTTP/1.1 100 Continue\r\n\r\n";
        send_all(c, cont, strlen(cont));
    }
#ifdef TBX2_ROOTFS_ONLY
    if (target_kernel) {
        send_json(c, 400, "{\"ok\":false,\"message\":\"公共固件模式只允许写 rootfs 槽，已拒绝 kernel 目标\"}");
        return;
    }
#else
    if (target_kernel) {
        if (clen > KERNEL_MAX_BYTES) {
			send_json(c, 400, "{\"ok\":false,\"message\":\"内核镜像超过槽位大小 18,874,368 字节，未写入\"}");
            return;
        }
        unsigned char *buf = malloc((size_t)clen);
        if (!buf) { send_json(c, 500, "{\"ok\":false,\"message\":\"内存不足\"}"); return; }
        if (read_exact(c, buf, (size_t)clen) != 0) { free(buf); send_json(c, 400, "{\"ok\":false,\"message\":\"上传中断，未写入\"}"); return; }
        if (!validate_uimage(buf, (size_t)clen)) { free(buf); send_json(c, 400, "{\"ok\":false,\"message\":\"uImage 校验失败（magic/头CRC/数据CRC），未写入\"}"); return; }
        if (write_at(LBA_KERNEL * BLOCK_SZ, buf, (size_t)clen) != 0) { free(buf); send_json(c, 500, "{\"ok\":false,\"message\":\"写入 eMMC 失败\"}"); return; }
        free(buf);
        char json[256];
        snprintf(json, sizeof(json), "{\"ok\":true,\"target\":\"kernel\",\"bytes\":%llu,\"message\":\"内核 uImage 校验通过并写入内核槽 LBA 0x1C00000，重启后生效\"}", clen);
        send_json(c, 200, json);
        return;
    }
#endif
    if (clen > ROOTFS_MAX_BYTES) {
        send_json(c, 400, "{\"ok\":false,\"message\":\"rootfs 超过允许的最大 9 GiB，未写入\"}");
        return;
    }
    if (clen < 64ULL * 1024ULL * 1024ULL) {
        send_json(c, 400, "{\"ok\":false,\"message\":\"rootfs 镜像过小（至少 64 MiB），未写入\"}");
        return;
    }
    unsigned char head[4096];
    if (read_exact(c, head, sizeof(head)) != 0) { send_json(c, 400, "{\"ok\":false,\"message\":\"上传中断，未写入\"}"); return; }
    if (head[1080] != 0x53 || head[1081] != 0xEF) {
        send_json(c, 400, "{\"ok\":false,\"message\":\"ext4 魔数校验失败（偏移 1080），未写入\"}");
        return;
    }
    int fd = open(EMMC_DEV, O_WRONLY);
    if (fd < 0) { send_json(c, 500, "{\"ok\":false,\"message\":\"无法打开 eMMC\"}"); return; }
    unsigned long long off = LBA_ROOTFS * BLOCK_SZ;
    if (lseek(fd, (off_t)off, SEEK_SET) != (off_t)off) { close(fd); send_json(c, 500, "{\"ok\":false,\"message\":\"定位 rootfs 偏移失败\"}"); return; }
    size_t done = 0;
    int ok = 1;
    unsigned char *chunk = malloc(65536);
    if (!chunk) { close(fd); send_json(c, 500, "{\"ok\":false,\"message\":\"内存不足\"}"); return; }
    while (done < 4096) {
        ssize_t n = write(fd, head + done, 4096 - done);
        if (n <= 0) { if (errno == EINTR) continue; ok = 0; break; }
        done += (size_t)n;
    }
    unsigned long long left = clen - 4096;
    while (ok && left > 0) {
        size_t want = left > 65536 ? 65536 : (size_t)left;
        if (read_exact(c, chunk, want) != 0) { ok = 0; break; }
        size_t w = 0;
        while (w < want) {
            ssize_t n = write(fd, chunk + w, want - w);
            if (n <= 0) { if (errno == EINTR) continue; ok = 0; break; }
            w += (size_t)n;
        }
        done += want;
        left -= want;
    }
    free(chunk);
    if (ok) fsync(fd);
    close(fd);
    if (!ok) { send_json(c, 400, "{\"ok\":false,\"message\":\"上传中断，rootfs 可能不完整，请重新上传（恢复层不受影响）\"}"); return; }
    sync();
    char json[256];
    snprintf(json, sizeof(json), "{\"ok\":true,\"target\":\"rootfs\",\"bytes\":%llu,\"message\":\"ext4 rootfs 已写入 LBA 0x78B000，重启后生效\"}", clen);
    send_json(c, 200, json);
}

static void handle_client(int c) {
    char req[8192];
    if (read_headers(c, req, sizeof(req)) < 0) return;
    char method[8] = "", path[256] = "";
    sscanf(req, "%7s %255s", method, path);

    if (strcmp(path, "/") == 0 || strcmp(path, "/index.html") == 0) {
        send_resp(c, 200, "text/html; charset=utf-8", PAGE, sizeof(PAGE) - 1);
        return;
    }
    if (strcmp(method, "GET") == 0 && strcmp(path, "/api/status") == 0) {
        struct utsname u; memset(&u, 0, sizeof(u));
        uname(&u);
        char host[128] = ""; gethostname(host, sizeof(host) - 1);
        char kern[512];
        snprintf(kern, sizeof(kern), "%s %s", u.release, u.machine);
        long sectors = read_long("/sys/block/mmcblk0/size", 0);
        long ro = read_long("/sys/block/mmcblk0/ro", -1);
        long mt = meminfo_kb("MemTotal");
        long ma = meminfo_kb("MemAvailable");
        char json[1536];
        int j = snprintf(json, sizeof(json),
            "{\"mode\":\"recovery\",\"hostname\":\"%s\",\"kernel\":\"%s\",\"ip\":\"192.168.1.222\","
            "\"uptime\":%ld,\"mem_total_kb\":%ld,\"mem_avail_kb\":%ld,"
            "\"emmc_size_bytes\":%lld,\"emmc_ro\":%ld,\"shell_port\":23,"
            "\"rootfs_only\":%d,\"web_port\":%d}",
            host, kern, uptime_seconds(), mt, ma, (long long)sectors * 512LL, ro,
#ifdef TBX2_ROOTFS_ONLY
            1,
#else
            0,
#endif
            g_port);
        send_resp(c, 200, "application/json", json, (size_t)j);
        return;
    }
    if (strcmp(method, "POST") == 0 && strncmp(path, "/api/reboot", 11) == 0) {
        const char *ok = "{\"ok\":true,\"action\":\"reboot\"}";
        send_resp(c, 200, "application/json", ok, strlen(ok));
        sleep(1);
        sync();
        syscall(SYS_reboot, LINUX_REBOOT_MAGIC1, LINUX_REBOOT_MAGIC2, LINUX_REBOOT_CMD_RESTART, 0);
        _exit(0);
    }
    if (strcmp(method, "POST") == 0 && strncmp(path, "/api/upload", 11) == 0) {
        handle_upload(c, req, path);
        return;
    }
    if (strcmp(path, "/api/upload") == 0 || strncmp(path, "/api/upload", 11) == 0) {
        send_json(c, 405, "{\"ok\":false,\"message\":\"请使用 POST 上传固件\"}");
        return;
    }
    const char *nf = "not found\n";
    send_resp(c, 404, "text/plain; charset=utf-8", nf, strlen(nf));
}

int main(int argc, char **argv) {
    int port = 80;
    for (int i = 1; i < argc; i++) {
        if ((!strcmp(argv[i], "-p") || !strcmp(argv[i], "--port")) && i + 1 < argc) {
            port = atoi(argv[++i]);
        } else if (!strcmp(argv[i], "-h") || !strcmp(argv[i], "--help")) {
            puts("usage: recovery-web [-p PORT]");
            return 0;
        }
    }
    if (port < 1 || port > 65535) {
        fprintf(stderr, "invalid port\n");
        return 2;
    }
    g_port = port;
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
    a.sin_port = htons((uint16_t)port);
    if (bind(s, (struct sockaddr *)&a, sizeof(a)) < 0) { perror("bind"); return 1; }
    if (listen(s, 16) < 0) { perror("listen"); return 1; }
    for (;;) {
        int c = accept(s, NULL, NULL);
        if (c < 0) { if (errno == EINTR) continue; usleep(20000); continue; }
        pid_t p = fork();
        if (p == 0) {
            close(s);
            alarm(600);
            handle_client(c);
            close(c);
            _exit(0);
        }
        close(c);
    }
}
