/* TBX2-2 recovery console + firmware uploader: tiny static aarch64 MUSL server.
 * GET /, GET /api/status, GET /api/ping?t=<ms> (also the /ping alias),
 * POST /api/reboot, POST /api/upload?target=kernel|rootfs.
 * /api/ping echoes the client timestamp t and returns the server clock s so the
 * page can measure RTT, estimate clock offset and detect a dead link.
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

#define LBA_KERNEL 29360128ULL
#define BLOCK_SZ 512ULL
#define KERNEL_MAX_BYTES (36864ULL * BLOCK_SZ)
#define LBA_ROOTFS 7909376ULL
#define ROOTFS_MAX_BYTES (9ULL * 1024ULL * 1024ULL * 1024ULL)
#define EMMC_DEV "/dev/mmcblk0"

#ifdef TBX2_ROOTFS_ONLY
#define UPLOAD_TARGET_OPTIONS \
    "<option value=\"rootfs\">可替换系统 rootfs（ext4，最大 9 GiB）</option>"
#define UPLOAD_WARN \
    "公共固件模式仅允许写入可替换系统 rootfs 槽（LBA 0x78B000，最大 9 GiB）。" \
    "不会写入 bootloader、U-Boot 环境、recovery 分区或内核槽；写入前会校验 ext4 魔数。"
#define KERNEL_NOTE \
    "<li>公共固件模式下网页只写入可替换系统 rootfs 槽；公共内核与恢复层位于独立 recovery 分区，保持不变。</li>"
#else
#define UPLOAD_TARGET_OPTIONS \
    "<option value=\"kernel\">内核 uImage（最大 18 MiB）</option>" \
    "<option value=\"rootfs\">可替换系统 rootfs（ext4，最大 9 GiB）</option>"
#define UPLOAD_WARN \
    "上传前请确认镜像类型：内核必须是本仓库生成的 legacy uImage（校验 uImage 头与数据 CRC），" \
    "rootfs 必须是 ext4 镜像（校验 ext4 魔数）。只写正常启动的内核槽与 rootfs 槽，" \
    "不修改恢复层所在分区；rootfs 上传中断后可直接重新上传。"
#define KERNEL_NOTE \
    "<li>正在运行的正常系统来自内核槽 LBA 0x1C00000；上传新内核后会先校验 CRC，" \
    "再写入该槽并同步，重启后生效。</li>"
#endif

static int g_port = 80;

static const char PAGE[] =
    "<!doctype html>" "\n"
    "<html lang=\"zh-CN\">" "\n"
    "<head>" "\n"
    "<meta charset=\"utf-8\">" "\n"
    "<meta name=\"viewport\" content=\"width=device-width, initial-scale=1\">" "\n"
    "<title>TBX2-2 恢复控制台</title>" "\n"
    "<style>" "\n"
    ":root{" "\n"
    "  color-scheme:dark;" "\n"
    "  --bg:#0f1216;" "\n"
    "  --surface:#171b21;" "\n"
    "  --surface-2:#1d232b;" "\n"
    "  --border:#2a323d;" "\n"
    "  --border-strong:#3a4553;" "\n"
    "  --text:#e6e9ee;" "\n"
    "  --muted:#8e99a8;" "\n"
    "  --accent:#3b82f6;" "\n"
    "  --accent-hover:#2f6fe4;" "\n"
    "  --ok:#43c485;" "\n"
    "  --warn:#d6a24a;" "\n"
    "  --error:#e06c6c;" "\n"
    "  --radius:4px;" "\n"
    "  --mono:ui-monospace,SFMono-Regular,Consolas,\"Liberation Mono\",monospace;" "\n"
    "}" "\n"
    "*{box-sizing:border-box}" "\n"
    "html,body{margin:0;padding:0}" "\n"
    "body{" "\n"
    "  min-height:100vh;" "\n"
    "  background:var(--bg);" "\n"
    "  color:var(--text);" "\n"
    "  font:14px/1.5 system-ui,-apple-system,\"Segoe UI\",\"Microsoft YaHei\",sans-serif;" "\n"
    "}" "\n"
    ".topbar{background:var(--surface);border-bottom:1px solid var(--border)}" "\n"
    ".topbar-inner{" "\n"
    "  max-width:1120px;margin:0 auto;padding:14px 24px;" "\n"
    "  display:flex;align-items:center;justify-content:space-between;gap:16px;flex-wrap:wrap;" "\n"
    "}" "\n"
    ".title{font-size:17px;font-weight:600;letter-spacing:.2px}" "\n"
    ".subtitle{font-size:12px;color:var(--muted);font-family:var(--mono);margin-top:2px}" "\n"
    ".topbar-right{display:flex;align-items:center;gap:10px;flex-wrap:wrap}" "\n"
    ".mode-tag{" "\n"
    "  font:600 11px/1 var(--mono);letter-spacing:.6px;color:var(--muted);" "\n"
    "  border:1px solid var(--border);border-radius:3px;padding:5px 7px;background:var(--surface-2);" "\n"
    "}" "\n"
    ".link-pill{" "\n"
    "  display:inline-flex;align-items:center;gap:7px;height:26px;padding:0 9px;" "\n"
    "  border:1px solid var(--border);border-radius:var(--radius);background:var(--surface-2);" "\n"
    "  font-size:12px;color:var(--muted);white-space:nowrap;" "\n"
    "}" "\n"
    ".link-dot{width:7px;height:7px;border-radius:50%;background:var(--warn);flex:0 0 auto}" "\n"
    ".link-ok{color:var(--ok);border-color:#2f5c48}" "\n"
    ".link-ok .link-dot{background:var(--ok)}" "\n"
    ".link-bad{color:var(--error);border-color:#6a3434}" "\n"
    ".link-bad .link-dot{background:var(--error)}" "\n"
    ".link-wait{color:var(--warn)}" "\n"
    ".link-wait .link-dot{background:var(--warn)}" "\n"
    ".ping-meta{font:11px/1.4 var(--mono);color:var(--muted);white-space:nowrap}" "\n"
    ".container{max-width:1120px;margin:0 auto;padding:20px 24px 16px}" "\n"
    ".panel{" "\n"
    "  background:var(--surface);border:1px solid var(--border);border-radius:var(--radius);" "\n"
    "  margin-bottom:16px;overflow:hidden;" "\n"
    "}" "\n"
    ".panel-head{" "\n"
    "  display:flex;align-items:center;justify-content:space-between;gap:12px;" "\n"
    "  padding:10px 16px;border-bottom:1px solid var(--border);" "\n"
    "}" "\n"
    ".panel-head h2{font-size:13px;font-weight:600;letter-spacing:.3px;margin:0}" "\n"
    ".hint{font-size:12px;color:var(--muted);font-family:var(--mono)}" "\n"
    ".status-grid{" "\n"
    "  display:grid;grid-template-columns:repeat(3,minmax(0,1fr));" "\n"
    "  gap:1px;background:var(--border);" "\n"
    "}" "\n"
    ".stat{background:var(--surface);padding:14px 16px;min-width:0}" "\n"
    ".stat-label{font-size:12px;color:var(--muted);margin-bottom:4px}" "\n"
    ".stat-value{font-size:15px;font-weight:600;line-height:1.4;word-break:break-word}" "\n"
    ".stat-value.mono{font:500 13px/1.4 var(--mono)}" "\n"
    ".stat-sub{font:12px/1.4 var(--mono);color:var(--muted);margin-top:3px;word-break:break-all}" "\n"
    ".status-ok{color:var(--ok)}" "\n"
    ".status-bad{color:var(--error)}" "\n"
    ".status-wait{color:var(--muted)}" "\n"
    ".form-body{padding:16px}" "\n"
    ".form-row{" "\n"
    "  display:grid;grid-template-columns:104px minmax(0,1fr);" "\n"
    "  gap:12px;align-items:center;margin-bottom:12px;" "\n"
    "}" "\n"
    ".form-label{font-size:13px;color:var(--muted)}" "\n"
    ".control{" "\n"
    "  width:100%;height:32px;padding:0 10px;border:1px solid var(--border-strong);" "\n"
    "  border-radius:var(--radius);background:var(--bg);color:var(--text);" "\n"
    "  font:13px/1.4 system-ui,-apple-system,\"Segoe UI\",\"Microsoft YaHei\",sans-serif;" "\n"
    "}" "\n"
    ".control:focus-visible,.btn:focus-visible{outline:2px solid var(--accent);outline-offset:1px}" "\n"
    ".file-row{display:flex;align-items:center;gap:10px;min-width:0;flex-wrap:wrap}" "\n"
    ".file-name{font:12px/1.4 var(--mono);color:var(--muted);overflow-wrap:anywhere}" "\n"
    ".btn{" "\n"
    "  display:inline-flex;align-items:center;justify-content:center;height:32px;padding:0 14px;" "\n"
    "  border:1px solid var(--border-strong);border-radius:var(--radius);" "\n"
    "  background:var(--surface-2);color:var(--text);" "\n"
    "  font:500 13px/1 system-ui,-apple-system,\"Segoe UI\",\"Microsoft YaHei\",sans-serif;" "\n"
    "  cursor:pointer;white-space:nowrap;" "\n"
    "}" "\n"
    ".btn:hover:not(:disabled){background:#262e38;border-color:#4a5666}" "\n"
    ".btn:active:not(:disabled){background:#1a2027}" "\n"
    ".btn-primary{background:#2563eb;border-color:#3b82f6;color:#fff}" "\n"
    ".btn-primary:hover:not(:disabled){background:#2f6fe4;border-color:#60a5fa}" "\n"
    ".btn:disabled{opacity:.55;cursor:not-allowed}" "\n"
    ".btn-row{display:flex;flex-wrap:wrap;gap:8px;margin-bottom:12px}" "\n"
    ".progress-wrap{margin:2px 0 12px}" "\n"
    ".progress-track{" "\n"
    "  height:6px;background:var(--bg);border:1px solid var(--border);" "\n"
    "  border-radius:2px;overflow:hidden;" "\n"
    "}" "\n"
    ".progress-bar{height:100%;width:0;background:var(--accent);transition:width .12s linear}" "\n"
    ".progress-meta{font:12px/1.4 var(--mono);color:var(--muted);margin-top:5px}" "\n"
    ".notice{" "\n"
    "  border:1px solid var(--border);border-left:3px solid var(--border-strong);" "\n"
    "  border-radius:var(--radius);padding:9px 12px;margin:0 0 12px;" "\n"
    "  background:var(--surface-2);color:var(--text);font-size:13px;line-height:1.55;" "\n"
    "}" "\n"
    ".notice:empty{display:none}" "\n"
    ".notice-ok{border-left-color:var(--ok);color:#bfe8d2}" "\n"
    ".notice-error{border-left-color:var(--error);color:#f2c1c1}" "\n"
    ".notice-info{border-left-color:var(--accent);color:#cddcf7}" "\n"
    ".notice-warn{" "\n"
    "  border-left-color:var(--warn);color:#dfc89e;background:transparent;" "\n"
    "  border-top:1px solid var(--border);border-right:1px solid var(--border);" "\n"
    "  border-bottom:1px solid var(--border);margin-bottom:0;" "\n"
    "}" "\n"
    ".notes{margin:0;padding-left:18px;color:#b9c2ce;font-size:13px;line-height:1.75}" "\n"
    ".notes li{margin:0}" "\n"
    "code{" "\n"
    "  font-family:var(--mono);font-size:12px;color:#c9d7ec;background:var(--bg);" "\n"
    "  border:1px solid var(--border);border-radius:3px;padding:1px 5px;" "\n"
    "}" "\n"
    ".footer{" "\n"
    "  max-width:1120px;margin:0 auto;padding:0 24px 24px;" "\n"
    "  color:#6f7a88;font:12px/1.4 var(--mono);" "\n"
    "}" "\n"
    ".offline-modal{" "\n"
    "  position:fixed;inset:0;z-index:999;display:none;align-items:center;justify-content:center;" "\n"
    "  padding:20px;background:rgba(5,8,12,.82);" "\n"
    "}" "\n"
    ".offline-modal.show{display:flex}" "\n"
    ".offline-box{" "\n"
    "  width:min(100%,460px);background:var(--surface);border:1px solid #6a3434;" "\n"
    "  border-left:3px solid var(--error);border-radius:var(--radius);padding:20px 22px;" "\n"
    "}" "\n"
    ".offline-tag{font:600 11px/1 var(--mono);letter-spacing:.6px;color:var(--error);margin-bottom:10px}" "\n"
    ".offline-box h2{font-size:16px;font-weight:600;margin:0 0 8px}" "\n"
    ".offline-box p{margin:0;color:#c5cedb;font-size:13px;line-height:1.65}" "\n"
    ".offline-box .offline-sub{margin-top:8px;color:var(--muted);font-size:12px}" "\n"
    ".offline-meta{" "\n"
    "  margin-top:14px;padding-top:10px;border-top:1px solid var(--border);" "\n"
    "  font:12px/1.5 var(--mono);color:var(--muted);word-break:break-word;" "\n"
    "}" "\n"
    "@media (max-width:820px){" "\n"
    "  .status-grid{grid-template-columns:repeat(2,minmax(0,1fr))}" "\n"
    "}" "\n"
    "@media (max-width:560px){" "\n"
    "  .topbar-inner{padding:12px 16px}" "\n"
    "  .container{padding:16px 16px 12px}" "\n"
    "  .footer{padding:0 16px 20px}" "\n"
    "  .status-grid{grid-template-columns:1fr}" "\n"
    "  .form-row{grid-template-columns:1fr;gap:4px}" "\n"
    "}" "\n"
    "</style>" "\n"
    "</head>" "\n"
    "<body>" "\n"
    "<header class=\"topbar\">" "\n"
    "  <div class=\"topbar-inner\">" "\n"
    "    <div>" "\n"
    "      <div class=\"title\">TBX2-2 恢复控制台</div>" "\n"
    "      <div class=\"subtitle\">Hi3798MV320 · recovery environment</div>" "\n"
    "    </div>" "\n"
    "    <div class=\"topbar-right\">" "\n"
    "      <span class=\"mode-tag\">RECOVERY</span>" "\n"
    "      <span class=\"link-pill link-wait\" id=\"link-pill\" title=\"每 700 ms 双向握手：发送客户端时间 t，校验设备回显 t 与服务端时间 s；连续 2 次失败判定离线\">" "\n"
    "        <span class=\"link-dot\"></span><span id=\"link-text\">正在握手…</span>" "\n"
    "      </span>" "\n"
    "      <span class=\"ping-meta\" id=\"rtt\">RTT -- ms · 时钟偏移 -- ms</span>" "\n"
    "    </div>" "\n"
    "  </div>" "\n"
    "</header>" "\n"
    "<main class=\"container\">" "\n"
    "  <section class=\"panel\">" "\n"
    "    <div class=\"panel-head\">" "\n"
    "      <h2>设备状态</h2>" "\n"
    "      <span class=\"hint\" id=\"last-updated\">等待握手…</span>" "\n"
    "    </div>" "\n"
    "    <div class=\"status-grid\">" "\n"
    "      <div class=\"stat\">" "\n"
    "        <div class=\"stat-label\">主机状态</div>" "\n"
    "        <div class=\"stat-value status-wait\" id=\"mode\">正在握手…</div>" "\n"
    "        <div class=\"stat-sub\" id=\"mode-note\">--</div>" "\n"
    "      </div>" "\n"
    "      <div class=\"stat\">" "\n"
    "        <div class=\"stat-label\">内核版本</div>" "\n"
    "        <div class=\"stat-value mono\" id=\"kernel\">加载中…</div>" "\n"
    "      </div>" "\n"
    "      <div class=\"stat\">" "\n"
    "        <div class=\"stat-label\">网络地址</div>" "\n"
    "        <div class=\"stat-value mono\" id=\"ip\">--</div>" "\n"
    "        <div class=\"stat-sub\">HTTP :<span id=\"webportnum\">80</span> · Shell :23</div>" "\n"
    "      </div>" "\n"
    "      <div class=\"stat\">" "\n"
    "        <div class=\"stat-label\">运行时间</div>" "\n"
    "        <div class=\"stat-value\" id=\"uptime\">--</div>" "\n"
    "        <div class=\"stat-sub\" id=\"host\">--</div>" "\n"
    "      </div>" "\n"
    "      <div class=\"stat\">" "\n"
    "        <div class=\"stat-label\">可用内存</div>" "\n"
    "        <div class=\"stat-value\" id=\"mem\">--</div>" "\n"
    "        <div class=\"stat-sub\" id=\"memfree\">--</div>" "\n"
    "      </div>" "\n"
    "      <div class=\"stat\">" "\n"
    "        <div class=\"stat-label\">eMMC</div>" "\n"
    "        <div class=\"stat-value\" id=\"emmc\">--</div>" "\n"
    "        <div class=\"stat-sub\" id=\"emmcro\">--</div>" "\n"
    "      </div>" "\n"
    "    </div>" "\n"
    "  </section>" "\n"
    "  <section class=\"panel\">" "\n"
    "    <div class=\"panel-head\">" "\n"
    "      <h2>固件写入</h2>" "\n"
    "      <span class=\"hint\">目标：eMMC</span>" "\n"
    "    </div>" "\n"
    "    <div class=\"form-body\">" "\n"
    "      <div class=\"form-row\">" "\n"
    "        <label class=\"form-label\" for=\"target\">写入目标</label>" "\n"
    "        <select id=\"target\" class=\"control\">" UPLOAD_TARGET_OPTIONS "</select>" "\n"
    "      </div>" "\n"
    "      <div class=\"form-row\">" "\n"
    "        <div class=\"form-label\">镜像文件</div>" "\n"
    "        <div class=\"file-row\">" "\n"
    "          <input type=\"file\" id=\"file\" onchange=\"pick()\" hidden>" "\n"
    "          <button type=\"button\" class=\"btn\" id=\"btn-pick\" onclick=\"document.getElementById('file').click()\">选择文件</button>" "\n"
    "          <span class=\"file-name\" id=\"file-name\">未选择文件</span>" "\n"
    "        </div>" "\n"
    "      </div>" "\n"
    "      <div class=\"progress-wrap\">" "\n"
    "        <div class=\"progress-track\" id=\"upbar\" role=\"progressbar\" aria-label=\"上传进度\" aria-valuemin=\"0\" aria-valuemax=\"100\" aria-valuenow=\"0\">" "\n"
    "          <div class=\"progress-bar\" id=\"upbar-fill\"></div>" "\n"
    "        </div>" "\n"
    "        <div class=\"progress-meta\" id=\"upinfo\">等待选择镜像</div>" "\n"
    "      </div>" "\n"
    "      <div class=\"notice\" id=\"upmsg\" role=\"status\"></div>" "\n"
    "      <div class=\"btn-row\">" "\n"
    "        <button type=\"button\" class=\"btn btn-primary\" id=\"btnup\" onclick=\"upload()\">上传并写入 eMMC</button>" "\n"
    "        <button type=\"button\" class=\"btn\" onclick=\"reboot()\">重启设备</button>" "\n"
    "      </div>" "\n"
    "      <div class=\"notice notice-warn\">" UPLOAD_WARN "</div>" "\n"
    "    </div>" "\n"
    "  </section>" "\n"
    "  <section class=\"panel\">" "\n"
    "    <div class=\"panel-head\">" "\n"
    "      <h2>操作与说明</h2>" "\n"
    "    </div>" "\n"
    "    <div class=\"form-body\">" "\n"
    "      <div class=\"btn-row\">" "\n"
    "        <button type=\"button\" class=\"btn\" onclick=\"load(true)\">刷新状态</button>" "\n"
    "        <button type=\"button\" class=\"btn\" onclick=\"openShell()\">命令行接入</button>" "\n"
    "      </div>" "\n"
    "      <div class=\"notice\" id=\"msg\" role=\"status\"></div>" "\n"
    "      <ul class=\"notes\">" "\n"
    "        <li>网页提供固件写入、状态查看与重启；完整 root shell 位于 <code>192.168.1.222:23</code>（Telnet / 原始 TCP），root 无需密码。</li>" "\n"
    "        <li>每 <code>700 ms</code> 发起一次双向心跳握手：请求携带客户端时间 <code>t</code>，设备回显 <code>t</code> 并返回服务端时间 <code>s</code>；单次超时 <code>1200 ms</code>，连续 2 次失败判定离线，恢复后自动重连。</li>" "\n"
    "        " KERNEL_NOTE "\n"
    "        <li>恢复启动后会自动清除 <code>misc</code> 的 <code>boot-recovery</code> 标记；重启后返回正常系统。</li>" "\n"
    "        <li>原厂 bootloader 位于 LBA 0，恢复操作不会覆盖；本页只写入允许的槽位。</li>" "\n"
    "      </ul>" "\n"
    "    </div>" "\n"
    "  </section>" "\n"
    "</main>" "\n"
    "<footer class=\"footer\">TBX2-2 Recovery Console · Hi3798MV320 · Linux 7.3.6</footer>" "\n"
    "<div class=\"offline-modal\" id=\"offline-modal\" role=\"alertdialog\" aria-modal=\"true\" aria-labelledby=\"offline-title\" aria-hidden=\"true\">" "\n"
    "  <div class=\"offline-box\">" "\n"
    "    <div class=\"offline-tag\">LINK LOST</div>" "\n"
    "    <h2 id=\"offline-title\">失去链接</h2>" "\n"
    "    <p id=\"offline-text\">与设备的连接已断开，正在自动重连…</p>" "\n"
    "    <p class=\"offline-sub\">请检查网线 / 设备是否正在重启</p>" "\n"
    "    <div class=\"offline-meta\" id=\"offline-meta\">--</div>" "\n"
    "  </div>" "\n"
    "</div>" "\n"
    "<script>" "\n"
    "var fileInput = document.getElementById('file');" "\n"
    "var uploadButton = document.getElementById('btnup');" "\n"
    "var pickButton = document.getElementById('btn-pick');" "\n"
    "var progressTrack = document.getElementById('upbar');" "\n"
    "var progressFill = document.getElementById('upbar-fill');" "\n"
    "var upInfo = document.getElementById('upinfo');" "\n"
    "var upMsg = document.getElementById('upmsg');" "\n"
    "var pageMsg = document.getElementById('msg');" "\n"
    "\n"
    "function secs(s){" "\n"
    "  s = Math.floor(s);" "\n"
    "  var m = Math.floor(s / 60), h = Math.floor(m / 60);" "\n"
    "  m %= 60;" "\n"
    "  if (h) return h + ' 小时 ' + m + ' 分钟';" "\n"
    "  return m + ' 分 ' + (s % 60) + ' 秒';" "\n"
    "}" "\n"
    "function fmtMiB(bytes){ return (bytes / 1048576).toFixed(1) + ' MiB'; }" "\n"
    "function targetLabel(t){" "\n"
    "  if (t === 'kernel') return '内核槽';" "\n"
    "  if (t === 'rootfs') return 'rootfs 槽';" "\n"
    "  return t;" "\n"
    "}" "\n"
    "function setNotice(el, text, kind){" "\n"
    "  el.textContent = text || '';" "\n"
    "  el.className = 'notice' + (kind ? ' notice-' + kind : '');" "\n"
    "}" "\n"
    "function setProgress(pct){" "\n"
    "  pct = Math.max(0, Math.min(100, Math.round(pct)));" "\n"
    "  progressFill.style.width = pct + '%';" "\n"
    "  progressTrack.setAttribute('aria-valuenow', String(pct));" "\n"
    "}" "\n"
    "var statusData = null;" "\n"
    "var linkOnline = false;" "\n"
    "var hadOffline = false;" "\n"
    "var pingFail = 0;" "\n"
    "var lastResponseAt = 0;" "\n"
    "var modal = document.getElementById('offline-modal');" "\n"
    "var linkPill = document.getElementById('link-pill');" "\n"
    "var linkText = document.getElementById('link-text');" "\n"
    "var rttText = document.getElementById('rtt');" "\n"
    "var modeEl = document.getElementById('mode');" "\n"
    "var modeNote = document.getElementById('mode-note');" "\n"
    "var lastUpdated = document.getElementById('last-updated');" "\n"
    "var offlineMeta = document.getElementById('offline-meta');" "\n"
    "function fmtClock(ts){" "\n"
    "  var d = new Date(ts);" "\n"
    "  return ('0' + d.getHours()).slice(-2) + ':' + ('0' + d.getMinutes()).slice(-2) + ':' + ('0' + d.getSeconds()).slice(-2);" "\n"
    "}" "\n"
    "function clearLiveFields(){" "\n"
    "  ['kernel','ip','uptime','host','mem','memfree','emmc','emmcro'].forEach(function(id){" "\n"
    "    document.getElementById(id).textContent = '--';" "\n"
    "  });" "\n"
    "  lastUpdated.textContent = '设备离线 · 等待握手';" "\n"
    "}" "\n"
    "function updateOfflineMeta(){" "\n"
    "  var meta = '连续握手失败 ' + pingFail + ' 次 · 超时 1200 ms';" "\n"
    "  if (lastResponseAt) meta += ' · 最后响应 ' + fmtClock(lastResponseAt);" "\n"
    "  else meta += ' · 尚无握手响应';" "\n"
    "  offlineMeta.textContent = meta;" "\n"
    "}" "\n"
    "function setLink(ok){" "\n"
    "  var wasOnline = linkOnline;" "\n"
    "  linkOnline = ok;" "\n"
    "  if (ok) {" "\n"
    "    linkPill.className = 'link-pill link-ok';" "\n"
    "    linkText.textContent = '链路正常';" "\n"
    "    modeEl.textContent = '恢复环境在线';" "\n"
    "    modeEl.className = 'stat-value status-ok';" "\n"
    "    modeNote.textContent = statusData" "\n"
    "      ? (statusData.rootfs_only ? '公共固件模式 · 仅写入 rootfs' : '独立恢复模式 · kernel + rootfs')" "\n"
    "      : '等待状态数据…';" "\n"
    "    modal.classList.remove('show');" "\n"
    "    modal.setAttribute('aria-hidden', 'true');" "\n"
    "    if (!wasOnline) {" "\n"
    "      load(false);" "\n"
    "      if (hadOffline) {" "\n"
    "        hadOffline = false;" "\n"
    "        setNotice(pageMsg, '链路已恢复，正在重新获取设备状态。', 'ok');" "\n"
    "      }" "\n"
    "    }" "\n"
    "  } else {" "\n"
    "    hadOffline = true;" "\n"
    "    linkPill.className = 'link-pill link-bad';" "\n"
    "    linkText.textContent = '失去链接';" "\n"
    "    modeEl.textContent = '恢复环境离线';" "\n"
    "    modeEl.className = 'stat-value status-bad';" "\n"
    "    modeNote.textContent = '连续握手失败 · 正在自动重连';" "\n"
    "    clearLiveFields();" "\n"
    "    updateOfflineMeta();" "\n"
    "    modal.classList.add('show');" "\n"
    "    modal.setAttribute('aria-hidden', 'false');" "\n"
    "  }" "\n"
    "}" "\n"
    "function load(manual){" "\n"
    "  document.getElementById('webportnum').textContent = location.port || '80';" "\n"
    "  fetch('/api/status', {cache:'no-store'}).then(function(r){" "\n"
    "    if (!r.ok) throw new Error('HTTP ' + r.status);" "\n"
    "    return r.json();" "\n"
    "  }).then(function(d){" "\n"
    "    if (d.mode !== 'recovery') throw new Error('设备已离开恢复模式');" "\n"
    "    if (modal.classList.contains('show')) return;" "\n"
    "    statusData = d;" "\n"
    "    document.getElementById('ip').textContent = d.ip || '192.168.1.222';" "\n"
    "    document.getElementById('kernel').textContent = d.kernel || '--';" "\n"
    "    document.getElementById('uptime').textContent = secs(d.uptime || 0);" "\n"
    "    document.getElementById('host').textContent = 'hostname: ' + (d.hostname || '--');" "\n"
    "    document.getElementById('mem').textContent = Math.round(d.mem_avail_kb / 1024) + ' MiB';" "\n"
    "    document.getElementById('memfree').textContent = '总量 ' + Math.round(d.mem_total_kb / 1024) + ' MiB';" "\n"
    "    document.getElementById('emmc').textContent = (d.emmc_size_bytes / 1073741824).toFixed(2) + ' GiB';" "\n"
    "    document.getElementById('emmcro').textContent = '只读: ' + (d.emmc_ro ? '是' : '否') + ' · 根文件系统: initramfs (recovery)';" "\n"
    "    if (linkOnline) {" "\n"
    "      modeEl.textContent = '恢复环境在线';" "\n"
    "      modeEl.className = 'stat-value status-ok';" "\n"
    "      modeNote.textContent = d.rootfs_only ? '公共固件模式 · 仅写入 rootfs' : '独立恢复模式 · kernel + rootfs';" "\n"
    "      lastUpdated.textContent = '最后刷新 ' + fmtClock(Date.now());" "\n"
    "    }" "\n"
    "    if (manual) setNotice(pageMsg, '状态已刷新。', 'info');" "\n"
    "  }).catch(function(e){" "\n"
    "    if (manual) setNotice(pageMsg, '状态接口暂时不可达：' + e.message, 'error');" "\n"
    "  });" "\n"
    "}" "\n"
    "function pingLoop(){" "\n"
    "  var t0 = Date.now();" "\n"
    "  var ctrl = new AbortController();" "\n"
    "  var timer = setTimeout(function(){ ctrl.abort(); }, 1200);" "\n"
    "  var done = false;" "\n"
    "  function finish(){" "\n"
    "    if (!done) {" "\n"
    "      done = true;" "\n"
    "      clearTimeout(timer);" "\n"
    "    }" "\n"
    "  }" "\n"
    "  fetch('/api/ping?t=' + t0, {cache:'no-store', signal:ctrl.signal}).then(function(r){" "\n"
    "    if (!r.ok) throw new Error('HTTP ' + r.status);" "\n"
    "    return r.json();" "\n"
    "  }).then(function(j){" "\n"
    "    finish();" "\n"
    "    if (!j || j.ok !== true || j.mode !== 'recovery' || Number(j.t) !== t0 || typeof j.s !== 'number' || !isFinite(j.s)) {" "\n"
    "      throw new Error('握手校验失败');" "\n"
    "    }" "\n"
    "    var t1 = Date.now();" "\n"
    "    var rtt = t1 - t0;" "\n"
    "    var off = Math.round(j.s - (t0 + t1) / 2);" "\n"
    "    lastResponseAt = t1;" "\n"
    "    rttText.textContent = '握手 RTT ' + rtt + ' ms · 时钟偏移 ' + (off >= 0 ? '+' : '') + off + ' ms';" "\n"
    "    pingFail = 0;" "\n"
    "    if (!linkOnline) setLink(true);" "\n"
    "  }).catch(function(){" "\n"
    "    finish();" "\n"
    "    pingFail += 1;" "\n"
    "    if (pingFail >= 2) setLink(false);" "\n"
    "  });" "\n"
    "}" "\n"
    "function openShell(){" "\n"
    "  var host = location.hostname || '192.168.1.222';" "\n"
    "  setNotice(pageMsg, '命令行接入：在同一网络运行 telnet ' + host + ' 23 或 nc ' + host + ' 23，root 无需密码。', 'info');" "\n"
    "}" "\n"
    "function pick(){" "\n"
    "  var f = fileInput.files[0];" "\n"
    "  document.getElementById('file-name').textContent = f ? f.name : '未选择文件';" "\n"
    "  upInfo.textContent = f ? '待写入 · ' + fmtMiB(f.size) : '等待选择镜像';" "\n"
    "  setProgress(0);" "\n"
    "  setNotice(upMsg, '', '');" "\n"
    "}" "\n"
    "function upload(){" "\n"
    "  var f = fileInput.files[0];" "\n"
    "  if (!f) { setNotice(upMsg, '请先选择镜像文件。', 'error'); return; }" "\n"
    "  var target = document.getElementById('target').value;" "\n"
    "  if (!confirm('确认将 ' + f.name + ' 写入 eMMC 的' + targetLabel(target) + '？写入完成后需重启生效。')) return;" "\n"
    "  uploadButton.disabled = true;" "\n"
    "  pickButton.disabled = true;" "\n"
    "  setProgress(0);" "\n"
    "  setNotice(upMsg, '开始上传…', 'info');" "\n"
    "  upInfo.textContent = '准备上传…';" "\n"
    "  var xhr = new XMLHttpRequest();" "\n"
    "  xhr.open('POST', '/api/upload?target=' + encodeURIComponent(target));" "\n"
    "  xhr.setRequestHeader('Content-Type', 'application/octet-stream');" "\n"
    "  xhr.upload.onprogress = function(e){" "\n"
    "    if (e.lengthComputable) {" "\n"
    "      var pct = e.loaded / e.total * 100;" "\n"
    "      setProgress(pct);" "\n"
    "      upInfo.textContent = '上传中 ' + pct.toFixed(0) + '% · ' + fmtMiB(e.loaded) + ' / ' + fmtMiB(e.total);" "\n"
    "    }" "\n"
    "  };" "\n"
    "  function finish(){" "\n"
    "    uploadButton.disabled = false;" "\n"
    "    pickButton.disabled = false;" "\n"
    "  }" "\n"
    "  xhr.onload = function(){" "\n"
    "    finish();" "\n"
    "    var msg = '';" "\n"
    "    try { var j = JSON.parse(xhr.responseText); msg = j.message || xhr.responseText; }" "\n"
    "    catch (e) { msg = xhr.responseText; }" "\n"
    "    if (xhr.status === 200) {" "\n"
    "      setProgress(100);" "\n"
    "      upInfo.textContent = f.name + ' · 已写入' + targetLabel(target);" "\n"
    "      setNotice(upMsg, msg || '镜像已写入。', 'ok');" "\n"
    "    } else {" "\n"
    "      setNotice(upMsg, msg || ('写入失败（HTTP ' + xhr.status + '）'), 'error');" "\n"
    "    }" "\n"
    "  };" "\n"
    "  xhr.onerror = function(){" "\n"
    "    finish();" "\n"
    "    setNotice(upMsg, '上传中断，请重新上传（恢复层仍可访问）。', 'error');" "\n"
    "  };" "\n"
    "  xhr.send(f);" "\n"
    "}" "\n"
    "function reboot(){" "\n"
    "  if (!confirm('确认重启设备？')) return;" "\n"
    "  setNotice(pageMsg, '已发送重启请求，设备将重新启动。', 'info');" "\n"
    "  fetch('/api/reboot', {method:'POST'}).catch(function(){});" "\n"
    "}" "\n"
    "setInterval(pingLoop, 700);" "\n"
    "pingLoop();" "\n"
    "load(false);" "\n"
    "setInterval(function(){ load(false); }, 2000);" "\n"
    "</script>" "\n"
    "</body>" "\n"
    "</html>" "\n";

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

#ifndef TBX2_ROOTFS_ONLY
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
#endif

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

static int parse_ping_t(const char *path, unsigned long long *out) {
    const char *q = strchr(path, '?');
    if (!q) return 0;
    q++;
    while (*q) {
        const char *end = strchr(q, '&');
        size_t len = end ? (size_t)(end - q) : strlen(q);
        if (len > 2 && strncmp(q, "t=", 2) == 0) {
            const char *v = q + 2;
            size_t vlen = len - 2;
            if (vlen == 0 || vlen > 18) return 0;
            for (size_t i = 0; i < vlen; i++) {
                if (!isdigit((unsigned char)v[i])) return 0;
            }
            errno = 0;
            unsigned long long val = strtoull(v, NULL, 10);
            if (errno == ERANGE) return 0;
            *out = val;
            return 1;
        }
        if (!end) break;
        q = end + 1;
    }
    return 0;
}

static void handle_ping(int c, const char *path) {
    unsigned long long t = 0;
    if (!parse_ping_t(path, &t)) {
        send_json(c, 400, "{\"ok\":false,\"message\":\"invalid t\"}");
        return;
    }
    struct timespec ts;
    if (clock_gettime(CLOCK_REALTIME, &ts) != 0) {
        send_json(c, 500, "{\"ok\":false,\"message\":\"clock unavailable\"}");
        return;
    }
    long long now_ms = (long long)ts.tv_sec * 1000LL + ts.tv_nsec / 1000000LL;
    char json[160];
    int n = snprintf(json, sizeof(json),
                     "{\"ok\":true,\"mode\":\"recovery\",\"t\":%llu,\"s\":%lld}\n",
                     t, now_ms);
    if (n < 0 || (size_t)n >= sizeof(json)) {
        send_json(c, 500, "{\"ok\":false,\"message\":\"ping encoding failed\"}");
        return;
    }
    send_resp(c, 200, "application/json", json, (size_t)n);
}

static void handle_client(int c) {
    char req[8192];
    if (read_headers(c, req, sizeof(req)) < 0) return;
    char method[8] = "", path[256] = "";
    sscanf(req, "%7s %255s", method, path);

    if (strcmp(method, "GET") == 0 &&
        ((strncmp(path, "/api/ping", 9) == 0 && (path[9] == '\0' || path[9] == '?')) ||
         (strncmp(path, "/ping", 5) == 0 && (path[5] == '\0' || path[5] == '?')))) {
        handle_ping(c, path);
        return;
    }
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
