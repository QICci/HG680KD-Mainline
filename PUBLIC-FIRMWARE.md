# TBX2 公共固件与可替换 rootfs

本页记录 `tbx2-2g-media` 变体如何成为“底层公共固件 + 可替换系统”：公共固件独占 20 MiB `recovery` 分区，负责内核、驱动、屏幕镜像网页与启动流程；Debian/其他系统只作为 `userdata` 起始处的可替换 ext4 rootfs，不需要重新打包进 initramfs。

## 1. 分区与启动流程

| 区域 | 位置 | 内容 |
| --- | --- | --- |
| U-Boot 环境 | eMMC | `bootcmd`、`legacy_bootcmd` |
| `recovery` 分区 | LBA 4096，40960 扇区（20 MiB） | `uImage`（shim + DTB + Image + initramfs），尾部 0 填充 |
| `userdata` 起始处 | eMMC 字节偏移 `4049600512` | 可替换 ext4 rootfs，由公共 initramfs 通过 loop0 挂载，并在启动/刷机后自动扩容到 loop0 末尾（当前约 10.2 GiB 可用） |

启动顺序：

1. U-Boot 读取 DTB 与 `uImage`，打印 `Autobooting in 2 seconds` 后执行 `bootm 0x1fdffc0`。
2. 公共 initramfs 的 `/init`（`src/init-auto`）启动 `/bin/tbx2-screen-web -p 80 -f 10 -q 60`，因此实时监控、终端与会话服务不依赖 rootfs，`switch_root` 后继续监听 80 端口。
3. 检测恢复按键/`misc` 的 `boot-recovery` 标志：命中则启动无界面恢复路径。
4. 正常路径：`losetup -o 4049600512 /dev/loop0 /dev/mmcblk0` → `mount -t ext4 -o rw /dev/loop0 /newroot` → `/bin/resize_ext4 /newroot` 把 ext4 扩到 `/dev/loop0` 末尾 → 挂载 proc/sys/dev → `switch_root /newroot /sbin/init`。
5. rootfs 不存在或挂载失败：`start_recovery fallback`，保持 HDMI 镜像在线，等待上传/修复 rootfs。

`src/init-auto` 只使用 BusyBox 中确实存在的小程序（包括 `test`，不再依赖 `[`），避免旧版构建中 `[: applet not found` 的报错。

`/bin/resize_ext4` 由 `src/resize_ext4.c` 构建并随 `auto_recovery` initramfs 一起打包。它通过已挂载 rootfs 的 fd 发 `EXT4_IOC_RESIZE_FS` ioctl，目标块数取 `/dev/loop0` 的 `BLKGETSIZE64 / 4096`，因此每次刷入新的 256 MiB rootfs 后首次启动会自动扩展到整段 eMMC 可用空间；该操作幂等，若失败只打印警告并继续启动。

### 1.1 原厂遗留区域清理（2026-12-29）

- 已清零 4 段原厂遗留/无主区域（共 3818 MiB，格式为 MiB 偏移+长度）：22+10、34+138、192+3526、3718+144。脚本 `tbx2_inspect/tools/cleanup_stock_run.py` 每段写零后逐段读回，SHA-256 与全零预期一致；记录见 `tbx2_inspect/checks/emmc-cleanup-20261229-203906.json`。
- 保留：LBA 0 起 4096 扇区（U-Boot，SHA-256 `37b35fbf...`）、LBA 4096 起 40960 扇区（清理时的公共固件 recovery，SHA-256 `b72f8685...`；随后升级为自动扩容固件，当前为 `ad63b252...`，见第 7 节）、LBA 65536 起 4096 扇区（ATF，`72b2f15f...`）、LBA 352256 起 40960 扇区（misc，`cd52d81e...`）、LBA 7909376 至末尾（可替换 ext4 rootfs）。清理后保留区哈希与 rootfs superblock 均未改变。

## 2. 公共固件中的 recovery-web

- `src/recovery-web.c` 在公共固件构建时带 `-DTBX2_ROOTFS_ONLY`：仅提供上传/烧录 rootfs 相关接口，不暴露会覆盖 `recovery` 分区内核的口子；启动参数支持 `-p <port>`。
- `src/init-recovery` 在恢复路径中启动 `/bin/recovery-web`（默认 80 端口）。
- 恢复页面为工具风格控制台：每 700 ms 做一次双向握手心跳，显示 RTT 与时钟偏移；连续 2 次失败才显示离线提示，恢复后自动重连。设备时钟从 1970 起算（无 RTC/NTP）时显示“设备时钟未校准”，不再给出无意义的偏移值。
- 正常路径启动的 `/bin/tbx2-screen-web` 提供实时画面、`/snapshot.jpg`、`/stream.mjpeg` 回放、`/api/info`（动态 IP、SSH 登录与密码修改）、`/api/hardware`（硬件状态，约每 2 秒随 `/api/info` 刷新一次）、`/api/terminal/*`（独立 PTY 会话）和 `POST /api/power`；监控页面采用工具风格 xterm.js 控制台，支持键盘直通开关（关闭时仅读可选中复制）、无底部输入栏、无“回放启动过程”按钮。回放接口保留供自动化使用。实时画面下方显示硬件状态卡：CPU 型号/四核占用/负载/进程、内存、Alpine rootfs 与 eMMC 容量、以及片上 TSENSOR 温度（来源与“未校准”标识）。温度来自实际内核热区 `/sys/class/thermal/thermal_zone0/temp`，不显示静态占位值；读取失败时显示“读取失败”。顶栏右侧提供关机、重启、重启到恢复模式三个操作按钮，均需在弹窗中确认；`POST /api/power` 仅接受 `action=poweroff`、`reboot`、`recovery`，其中 `recovery` 先写并回读校验 `misc`（LBA 352256）首扇区的 `boot-recovery` 标记，再重启进入恢复模式。

## 3. 构建

```bash
bash scripts/build_arm64.sh tbx2-2g-media
```

GitHub Actions 的 `build-minimal.yml` 同样支持 `TARGET_VARIANT=tbx2-2g-media`，产物中打包 `release-arm64-7.3.6-all-2g-hdmi-media/` 与 `initramfs-i...` 等文件；脚本会打包 `uImage` 并检查 `uImage` 不超过 18 MiB 读取窗口和 20 MiB 分区容量。输出目录内 `uImage` 需由 `pack_recovery.py` 零填充扩展为 20 MiB 的 `recovery-public.img` 后才能写入分区。

## 4. 刷写 `recovery` 分区

在设备已启动 Linux（任意 rootfs）、以太网连通且 SSH 可用时，把公共固件写入正在被加载的 `recovery` 分区是安全的（当前内核和 initramfs 已在内存中）。**只写 LBA 4096 起的 40960 扇区（20 MiB）**，不要写 U-Boot 或 `userdata`：

```bash
python tools/flash_public.py --host root@<device-ip> --image recovery-public.img \
  --key tbx2_inspect/ssh/tbx2_ed25519
```

（`flash_public.py` 会先读回校验；刷写完成后串口 `reboot -f` 即可从新 `recovery` 启动。）

## 5. U-Boot 启动项第一次切换与回退

切换前先通过串口在 U-Boot `fastboot#` 用 `saveenv` 持久化。原厂/旧环境保存在环境里的是（历史值，当时旧内核位于 LBA `0x1C00000`）：

```
bootcmd=run fephy_init; mmc read 0 0x8020000 0x10000 0x1000; mmc read 0 0x1fdffc0 0x1C00000 0x9000; bootm 0x1fdffc0
```

旧内核 uImage 大于 18 MiB，需要从 `0x1C00000` 个块读取；公共固件小于 18 MiB（本次约 15.1 MB），只需要 `0x9000` 块，因此 bootcmd 切到公共固件：

```
bootcmd=run fephy_init; mmc read 0 0x8020000 0x10000 0x1000; mmc read 0 0x1fdffc0 0x1000 0x9000; bootm 0x1fdffc0
```

同时保留旧启动项作为回退（迁移前的历史值）：

```
legacy_bootcmd=run fephy_init; mmc read 0 0x8020000 0x10000 0x1000; mmc read 0 0x1fdffc0 0x1C00000 0x9000; bootm 0x1fdffc0
```

> 2026-12-29 更新：rootfs 首次启动自动扩容到整个 loop0 后会占用原 `LBA 0x1C00000` 旧内核槽。旧内核镜像（18 MiB，SHA-256 `cb965f3d1d1a28f6a9deb1f7492cd63e151cf5524450b199a2b2aaf8b5c8f37b`）已备份并迁移到 misc 之后的空闲区 `LBA 0x60000`（字节偏移 `201326592`），A/B 两份 U-Boot 环境同步更新为：
> ```
> legacy_bootcmd=run fephy_init; mmc read 0 0x8020000 0x10000 0x1000; mmc read 0 0x1fdffc0 0x60000 0x9000; bootm 0x1fdffc0
> ```
> `bootcmd` 保持公共固件命令不变；原 `0x1C00000` 槽已被扩容后的 rootfs 使用，不再作为回退来源。写入后对内核目标和 A/B 环境均做了回读校验，冷启动可正常从公共固件进入 Alpine。

回退步骤：串口在 U-Boot 自动启动前按 `Ctrl+C` 进入 `fastboot#`，执行 `run legacy_bootcmd` 启动旧内核 `uImage`（当前位于 LBA `0x60000`）；或在 Linux 中 `fw_setenv`（环境中 `saveenv` 已验证可用）。切换后冷启动日志应出现 `Net: gmac0`、`Autobooting in 2 seconds`、`Data Size: 15081480 Bytes`、`HG680KD AARCH64 PUBLIC FIRMWARE`、`Replaceable rootfs mounted; expanding to loop device end`、`resize ioctl OK`、`Replaceable rootfs ready; switching root`。

## 6. 网络与地址

- 公共固件内核使用主线 GMAC 驱动 `f9840000.ethernet`。正常启动与恢复模式都会在 initramfs 中通过 BusyBox `udhcpc` 请求 DHCP：正常模式尝试 3 次，失败则回退；恢复模式每 5 秒重试，DHCP 成功后由租约钩子设置默认路由和 DNS。
- 设备在 `eth0:0` 固定保留直连地址 `169.254.102.83/16`，网线直连任意电脑（电脑为 `169.254.x.x/16` 自动私有地址或同网段地址）即可访问 HTTP `:80` / SSH `:22`；无需在设备上手工加 IP。恢复模式的命令行接入为 `:23`。
- `/api/info`（正常模式）与 `/api/status`（恢复模式）反映实际主 IP：DHCP 获取到地址时 `ip` 为租约地址、`ips` 同时包含固定直连地址；没有 DHCP 对端时主地址回退为 `192.168.1.222/24`，固定直连 `169.254.102.83/16` 仍保持。监控页与恢复页按请求/状态显示实际访问地址，不硬编码单一 IP。
- 恢复模式 initramfs 下 `eth0` 使用本次启动的随机本地 MAC（曾观测到 `ce:7d:7a:29:04:5b`），正常 Alpine 模式使用固定 MAC `52:94:1b:60:46:53`；局域网 DHCP 按实际 MAC 分配即可。
- 默认 rootfs 是位于 `userdata` 起始处的 ext4 镜像，替换 rootfs 时无需改动 `recovery` 分区公共固件。

## 7. 验收记录

- 旧 `recovery` 镜像（`Data Size: 15081480`）实机验证过：公共内核/initramfs 启动、`switch_root`、局域网 192.168.1.222 与直连 169.254.102.83 的 SSH/HTTP、`/ping` `/status` `/snapshot.jpg` 实时画面、`/stream.mjpeg?replay=0` 与 `?replay=1` 启动过程回放（118 帧）均正常；`legacy_bootcmd` 回退旧内核（`Data Size: 17506312`）启动正常，之后自动回到公共固件。
- 修复 BusyBox `[` 缺失后的公共固件由 CI run `52343401227`（提交 `2ced93d`）构建成功：`uImage` 15081544 字节，SHA-256 `064f3307df8b6d64f01ecc2a49138dd45506037f4ba1ff0da73283fbd6de7ea6`；`pack_recovery.py` 生成的 20 MiB `recovery-public.img` SHA-256 `e059cfe22d137385fa1cf698199bbd397baca8f9f33c1ca18e8ffbd5246037dd`，写入 LBA 4096 起 40960 扇区并经设备回读哈希一致。
- 刷写后冷启动串口日志（`tbx2_inspect/checks/coldboot-fixed-20261229.bin`）：`Net: gmac0` → `Autobooting in 2 seconds` → `Legacy Image at 01fdffc0` → `Data Size: 15081480` → `HG680KD AARCH64 PUBLIC FIRMWARE` → `Replaceable rootfs mounted; switching root` → Debian 12 login；**`applet not found` 计数为 0**，`eth0 Link is Up - 100Mbps/Full`（约 10.98 s）。
- 最终验收（`tbx2_inspect/checks/verify-fixed-public.json`）：SSH（`root@169.254.102.83`）正常，root 挂载为 `/dev/loop0 ext4 rw,noatime`（offset 4049600512，backing `/dev/mmcblk0`），PID 1 为 `/sbin/init`，systemd `running`；`/bin/tbx2-screen-web -p 80 -f 10 -q 60`（PID 105）监听 80 端口且经 `switch_root` 存活。HTTP `/ping`、`/status`（1920x1080，10 fps，seq 95→114）正常；`/snapshot.jpg` 35756B，实时流 `/stream.mjpeg?replay=0` 6.2 s 收到 13 JPEG 帧（465732B），回放 `/stream.mjpeg?replay=1` 1.89 s 收到 110 JPEG 帧（6624551B）；回放首帧（`verify-fixed-public-replay-first.jpg`，207776B）确认为内核启动日志/启动过程画面，末帧（`verify-fixed-public-replay.jpg`）为 Debian login 控制台。启动过程回放与实时画面在新公共固件上均通过。
- 说明：`tbx2-screen-web` 从 initramfs 启动后 `/proc/105/exe` 显示 `(deleted)` 是因为 `switch_root` 后原 initramfs 根被替换，属于正常现象，不影响采集、HTTP 服务与回放。设备当前运行该修复后的公共固件与可替换 Debian rootfs；U-Boot 环境保留 `legacy_bootcmd` 作为旧内核回退路径。
- 2026-12-29 监控页增强与 xterm 终端实机验收（提交 `fd322e3`）：CI run `52373335069` 以 `variant=tbx2-2g-media` 构建成功（内核 `7.3.6-hg680kd-arm64-aiao`），`uImage` 15,409,224 字节 SHA-256 `e02c01cebd14ebc002c014d9286a901d24b655a19461b4007d5a84b9012f89ce`，打包后的 `recovery-public.img` 20,971,520 字节 SHA-256 `de45bddc89ef2344ec9a76dbf8fdd4b4517c76e53307142f438f0bc35c3ab736`，写入 recovery 分区并经回读一致。重启后串口与 SSH 确认 `uname -r = 7.3.6-hg680kd-arm64-aiao`、Alpine `3.25.1`，直连别名 `169.254.102.83` 恢复后运行 `tbx2_inspect/preview/live_check.py --port 80` 17/17 通过（记录见 `tbx2_inspect/checks/live-check-port80-media.json`）：新版 xterm 页面 317,804 字节、无底部输入栏/无回放按钮；`/api/info` 实报动态 IPv4 与 SSH 凭据；终端打开/命令输入输出/尺寸调整/关闭/双会话并发/断开后重连正常；SSH 密码修改为新值可登录、旧密码被拒并可恢复；实时流与回放流期间 `/api/ping` 中位响应分别为 20.4 ms、21.0 ms；快照 JPEG 204,209 字节；recovery 哈希与刚写入镜像一致。监控与恢复隔离：监控模式下运行的仅有 `/bin/tbx2-screen-web -p 80 -f 10 -q 60`，无 `recovery-web` 进程，监控端口对 `/api/status` `/api/upload` `/api/recovery` 返回 404，恢复接口仅存在于独立 `recovery-web` 二进制。
- 2026-12-29 实时监控页硬件状态与 TSENSOR 实机验收（提交 `90b9468`）：`tbx2-2g-media` 内核增加 `CONFIG_THERMAL`/`CONFIG_THERMAL_OF`/`CONFIG_HI3798MV320_THERMAL`，media 分支应用 `0008-PM-Hi3798MV320-TSENSOR-and-CPU-PWM.patch`、安装 `hi3798mv320-thermal.c`，DTS 增加 `tsensor@f8a23028` 与仅监测的 `soc-thermal` 热区（无 trips/冷却策略，不改变 media 的 CPU/GPU 调频策略）；构建脚本在 media 配置校验中强制要求三个 thermal 配置为 `y`。CI run `52382539097` 成功：`uImage` 15,411,272 字节 SHA-256 `abf2dfee42ce3f9adf2077697f92e655563f361332b9711f0665829938511580`，`recovery-public.img` 20,971,520 字节 SHA-256 `2771970dcc7ff26a5730ece41ade6cf75111ddc0279079d3eb38268dc69d75aa`，写入 recovery 分区后回读哈希一致（刷前恢复分区备份见 `tbx2_inspect/backups/20261229-before-hardware/recovery-before-terminal.img`，SHA-256 `de45bddc89ef2344ec9a76dbf8fdd4b4517c76e53307142f438f0bc35c3ab736`）。重启后 `uname -r` 为 `7.3.6-hg680kd-arm64-aiao`、Alpine `3.25.1`；`tbx2_inspect/preview/verify_hardware.py --port 80` 16/16 通过（`tbx2_inspect/checks/hardware-port80-media.json`）：`/api/hardware` 返回 `temp_c=50.0`、`temp_source=soc-thermal`，SSH 读取 `/sys/class/thermal/thermal_zone0/type=soc-thermal`、`temp=50000` mC 与 API 一致；CPU 型号 `HiSilicon Hi3798MV320 · 4× ARM Cortex-A55`、四核占用、内存/rootfs/eMMC 数据均来自实际 proc/sysfs/statfs；`live_check.py --port 80` 16/16 通过（`tbx2_inspect/checks/live-check-port80-hardware.json`），实时流/回放、终端、SSH 密码修改与恢复均无回归。浏览器实机页面确认硬件状态卡显示 CPU/内存/存储/温度四卡，温度显示 `50.0 °C` 与“来源 soc-thermal · 未校准”。
- 2026-12-29 监控页顶栏电源操作实机验收（提交 `288010c`）：`tbx2-2g-media` CI run `52507937159` 成功，`uImage` 15,476,808 字节 SHA-256 `635b34eafa6cca5dbee757acc44ecb671c96c49f7c2ba7cb14abdaabe36b8439`；`pack_recovery.py` 生成 20,971,520 字节 `recovery-public.img` SHA-256 `fd7f6e98decb4c372baa956abd97e6461e7189f4a48d93f560a2359cc74c101d`，刷写前备份及原 recovery 哈希见 `tbx2_inspect/backups/power-ui-20261229-191129/`（原哈希 `2771970d...`），写入回读一致。重启后 `verify_power_ui.py --port 80` 20/20 通过（`tbx2_inspect/checks/power-ui-port80-media.json`）：页面 331,327 字节包含 `#poweroffBtn` `#rebootBtn` `#recoveryBtn` 与确认逻辑，`GET /api/power` 为 405，空/非法/转义 action 为 400 且无副作用，`/api/info` 返回真实双 IPv4，`/api/hardware` 200。Chrome 渲染检查（`tbx2_inspect/checks/power-ui-desktop.png`、`power-ui-mobile.png`）显示三按钮位于顶栏右侧且窄屏换行不溢出；三个确认弹窗的标题、说明、按钮样式及取消/Esc 均正常。链路实测：点击“重启”→弹窗“确认重启”→toast“设备正在重启”，约 6 s 后恢复，SSH uptime 从 6 分钟重置（`power-ui-after-reboot.json` 再次 20/20）；点击“重启到恢复模式”→弹窗“确认重启到恢复模式”→toast“已写入恢复标记，设备正在重启进入恢复模式”，随后 recovery `/api/status` 返回 `mode=recovery, rootfs_only=1, web_port=80`（`tbx2_inspect/checks/recovery-ui-after-power-button.png`），恢复界面正常；在恢复页点击“重启设备”并确认后回到正常 Alpine，`misc` 首扇区已清空、recovery 分区哈希仍为 `fd7f6e98...`，`verify_power_ui.py --port 80` 最终 20/20（`power-ui-final.json`）。“关机”完成确认弹窗及接口校验，实际关机未执行以避免失去远程入口。
- 2026-12-29 DHCP 主地址与固定直连地址实机验收（提交 `4d32fd1`）：`tbx2-2g-media` CI run `52514339206` 构建成功，`uImage` 15,476,808 字节 SHA-256 `8332c3924dd2948e35faa651a65850df60397a90290b237407d283ce0f96e32f`，`recovery-public-dhcp.img` 20,971,520 字节 SHA-256 `b72f86859967309dea47f0f7df209fd4253c93dfdd015fe8a1bbf15499b36c22`，刷写前备份见 `tbx2_inspect/backups/dhcp-20261229-1950/`，写入回读一致。恢复模式验证：initramfs 的 `udhcpc` 经 Host `dhcp_test_server.py` 取得 `169.254.102.84/16` 后，`/api/status` 返回 `ip=169.254.102.84, ip_direct=169.254.102.83`，`.84` 与 `.83` 均可打开恢复页，页面显示当前地址 `.84` 及固定直连 `.83`（`tbx2_inspect/checks/recovery-dhcp-ui.png`）。经恢复页上传新构建的 Alpine rootfs `alpine-tbx2-rootfs.img` 268,435,456 字节 SHA-256 `d5d3912e326ba65606e3c2e13a8d4e3d2457f353dd63e1bb309234c5726ecede`（CI run `52514344629`）并重启；正常系统租约测试中 `/api/info` 的 `ip/ips` 切换为 `.84`（`tbx2_inspect/checks/net-dhcp.json`、`net-dhcp-ui.png`，`verify_power_ui.py --host 169.254.102.84` 20/20）。DHCP server 停止后设备自动回退：`/api/info` 返回 `ips=[169.254.102.83,192.168.1.222]`、`ssh_password=likka8888`、`ssh_ready=true`；`verify_power_ui.py --host 169.254.102.83 --out checks/power-ui-final-fallback.json` 20/20。再次进入恢复模式由 `.84` 打开恢复页后重启，正常 Alpine 回到固定直连/回退地址。
- 2026-12-29 自动扩容到 eMMC 剩余空间实机验收（提交 `254a610`）：`tbx2-2g-media` CI run `52523457466` 构建成功，`uImage` 15,607,880 字节 SHA-256 `80843b8a5eaf6fe5fe753a4d511033596e11ac06f2854b554f50e4c7a3a7223b`，`recovery-public-expand.img` 20,971,520 字节 SHA-256 `ad63b25201acd95e7c293dd67a68e749777b053a8e6bda40d195aaad183efa7f`，刷写前备份见 `tbx2_inspect/backups/expand-20261229-2045/`（旧 recovery SHA-256 `b72f8685...`），写入回读一致。新 initramfs 含 `/bin/resize_ext4`；在旧 rootfs 上重启后 dmesg 报 `resizing filesystem from 2861568 to 2861568 blocks`（幂等）并正常进入系统。通过监控页“重启到恢复模式”进入恢复模式后，恢复页由固定直连地址 `169.254.102.83:80` 直接可访问（`/api/status` 返回 `mode=recovery, rootfs_only=1`），上传干净 256 MiB Alpine rootfs（SHA-256 `d5d3912e...`）并重启；首次启动 dmesg 报 `resizing filesystem from 65536 to 2861568 blocks` → `resized filesystem to 2861568 blocks`，`df -B1 /` 为 10,963,935,232 字节（10.2 GiB），`/api/info` 的 `rootfs_total_bytes` 同步为 10,963,935,232，`rootfs_used_bytes` 约 9.1 MB。随后 `tbx2_inspect/preview/live_check.py --port 80 --expected-recovery-sha256 ad63b252...` 17/17 通过（`tbx2_inspect/checks/live-check-autoexpand.json`）：监控页面（xterm 终端）、`/api/info` 硬件/SSH 信息、实时/回放 MJPEG 流、快照、终端并发/重连、SSH 密码修改与恢复、恢复分区哈希均正常。每次刷入新 rootfs 后，首次启动会把 ext4 自动扩展到整个 loop0 可用空间。
- 2026-12-29 旧内核回退槽迁移（提交 `da5036d`）：rootfs 首次启动自动扩容后原 `0x1C00000` 槽被 loop0 覆盖；确认该段读回仍与 2026-12-28 备份 `kernel-slot-current.bin` 一致（18,874,368 字节 SHA-256 `cb965f3d1d1a28f6a9deb1f7492cd63e151cf5524450b199a2b2aaf8b5c8f37b`），随后将其迁移写入 misc 后的空闲区 LBA `0x60000`（偏移 201,326,592），写入前后备份与回读哈希一致。U-Boot 环境 A（LBA 2048）和 B（LBA 3072）同步改为 `legacy_bootcmd=run fephy_init; mmc read 0 0x8020000 0x10000 0x1000; mmc read 0 0x1fdffc0 0x60000 0x9000; bootm 0x1fdffc0`，且 `bootcmd` 保持公共固件 LBA `0x1000`；两份 64 KiB env CRC 解析与回读一致（env SHA-256 `a068e126802786f06127d208dbd277cf505ff9d3c2b057911d88342d5e290efa`；bootargs 1 MiB 回读 SHA-256 `889f64476b34aa024c4b9f33c73d31e6eebf25544db4e7e6c1d6667750f9277e`），备份保存在 `tbx2_inspect/backups/legacy-relocate-20261229-222604/`，结果见 `tbx2_inspect/checks/legacy-relocate-verify.json`。冷启动后经 SSH 与 `/api/info` 确认 Alpine 3.25.1 / kernel `7.3.6-hg680kd-arm64-aiao`、rootfs 10,963,935,232 B、SSH ready。`src/recovery-web.c` 非 rootfs-only 模式的内核槽常量与 `src/init-recovery` 提示同步改为 LBA `0x60000`；`zig cc` 对 `-DTBX2_ROOTFS_ONLY` 与全功能两种模式均编译通过。限制：迁移后 U-Boot 实际执行 `run legacy_bootcmd` 的回退启动测试待 TTL 串口重新连接到新电脑后验证（当前无 COM 端口在线）；由于无串口时若旧内核不能联网将无法退回 U-Boot，未在无串口条件下切换 `bootcmd` 做测试。
