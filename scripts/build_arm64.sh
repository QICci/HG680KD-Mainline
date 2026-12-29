#!/usr/bin/env bash
set -euo pipefail

root=${1:-"$HOME/hg680kd-mainline"}
inputs=${2:-"$root/inputs"}
variant=${3:-core}
if [[ $variant == 7.3.6-jpgd ]]; then
    exec bash "$(dirname "$0")/build_jpgd_736.sh" "$root" "$inputs"
fi
if [[ $variant == 7.3.6-venc ]]; then
    exec bash "$(dirname "$0")/build_venc_736.sh" "$root" "$inputs"
fi
jobs=${JOBS:-$(nproc)}
linux_ver=${LINUX_VERSION:-6.18.64}
base_variant=$variant
if [[ $variant == 7.2.5-* ]]; then
    linux_ver=7.2.5
    base_variant=${variant#7.2.5-}
elif [[ $variant == 7.3.5-* ]]; then
    linux_ver=7.3.5
    base_variant=${variant#7.3.5-}
elif [[ $variant == 7.3.6-vdp || $variant == 7.3.6-aiao || $variant == tbx2-2g-media ]]; then
    linux_ver=7.3.6
fi
vpu_probe=
vdec=
vdp=
aiao=
tbx2_media=
board_override=
kernel_config_seed=
btprobe=
recovery=
auto_recovery=
case "$variant" in
    tbx2-512m) base_variant=all-2g; board_override=hi3798mv320-tbx2-2-arm64-512m ;;
    tbx2-2g) base_variant=all-2g; board_override=hi3798mv320-tbx2-2-arm64-2g ;;
    tbx2-2g-hdmi) base_variant=all-2g-hdmi; board_override=hi3798mv320-tbx2-2-arm64-2g ;;
    tbx2-2g-hdmi-btprobe) base_variant=all-2g-hdmi; board_override=hi3798mv320-tbx2-2-arm64-2g; btprobe=y ;;
    tbx2-2g-hdmi-recovery) base_variant=all-2g-hdmi; board_override=hi3798mv320-tbx2-2-arm64-2g; recovery=y ;;
    tbx2-2g-hdmi-auto) base_variant=all-2g-hdmi; board_override=hi3798mv320-tbx2-2-arm64-2g; recovery=y; auto_recovery=y ;;
    tbx2-2g-media) base_variant=all-2g-hdmi-media; board_override=hi3798mv320-tbx2-2-arm64-2g; vdec=y; vdp=y; aiao=y; tbx2_media=y; recovery=y; auto_recovery=y ;;
    7.3.5-vpu-probe) base_variant=all-2g-hdmi-bt-dvfs; vpu_probe=y ;;
    7.3.5-vdec) base_variant=all-2g-hdmi-bt-dvfs; vdec=y ;;
    7.3.5-vdp|7.3.6-vdp) base_variant=all-2g-hdmi-bt-dvfs; vdec=y; vdp=y ;;
    7.3.6-aiao) base_variant=all-2g-hdmi-bt-dvfs; vdec=y; vdp=y; aiao=y ;;
esac
if [[ $variant == 7.3.6-vdp ]]; then
    kernel_config_seed="$root/out/release-arm64-7.3.5-vdp/kernel.config"
    if [[ ! -s $kernel_config_seed ]]; then
        echo "Missing the accepted 7.3.5 VDP configuration: $kernel_config_seed" >&2
        exit 1
    fi
fi
if [[ $aiao && -z $tbx2_media ]]; then
    kernel_config_seed="$root/out/release-arm64-7.3.6-vdp/kernel.config"
    test -s "$kernel_config_seed"
fi
linux="$root/source/linux-$linux_ver"
busybox="$root/source/busybox-1.37.0"
musl="$root/source/musl-1.2.5"
sysroot="$root/out/musl-arm64"
out="$root/out/arm64-$variant"
bbout="$root/out/busybox-arm64"
cross="$root/source/gcc-14.2.0-nolibc/aarch64-linux/bin/aarch64-linux-"
board=hi3798mv320-fiberhome-hg680kd-arm64
release="$root/out/release-arm64-$variant"
variant_key=
hdmi=
wifi_probe=
bt=
emmc_hs400=
dvfs=
usb_root=
case "$base_variant" in
    core) ;;
    all-2g|all-2g-hdmi|all-2g-hdmi-media|all-2g-hdmi-wifi-probe|all-2g-hdmi-bt|all-2g-hdmi-bt-emmc-hs400|all-2g-hdmi-bt-dvfs|armbian-usb)
        variant_key="ARCH_HISI USB_XHCI_HI3798MV320 MMC_SDHCI_HI3798MV320 HIX5HD2_GMAC DRM_LIMA COMMON_CLK_HI3798MV320_RESET"
        bbout="$root/out/busybox-arm64-all-2g"
        board=hi3798mv320-fiberhome-hg680kd-arm64-all-2g
        if [[ -n $board_override ]]; then board=$board_override; fi
        if [[ $base_variant == all-2g-hdmi* || $base_variant == armbian-usb ]]; then
            hdmi=y
            bbout="$root/out/busybox-arm64-all-2g-hdmi"
            variant_key+=" DRM_SIMPLEDRM DRM_FBDEV_EMULATION DRM_CLIENT_DEFAULT_FBDEV FB_DEVICE VT VT_CONSOLE FRAMEBUFFER_CONSOLE"
        fi
        if [[ $base_variant == all-2g-hdmi-wifi-probe ]]; then
            wifi_probe=y
            variant_key+=" GPIOLIB GPIO_PL061 PWRSEQ_SIMPLE CMDLINE_PARTITION MSDOS_PARTITION EXT4_FS"
        fi
        if [[ $base_variant == all-2g-hdmi-bt* || $base_variant == armbian-usb ]]; then
            bt=y
            variant_key+=" GPIOLIB GPIO_PL061 CMDLINE_PARTITION EXT4_FS FW_LOADER BT BT_BREDR BT_LE"
            variant_key+=" SERIAL_DEV_BUS SERIAL_DEV_CTRL_TTYPORT BT_HCIUART_SERDEV BT_HCIUART_3WIRE BT_HCIUART_RTL"
            if [[ $base_variant != armbian-usb ]]; then
                variant_key+=" BT_HCIUART"
            fi
        fi
        if [[ $base_variant == all-2g-hdmi-bt-emmc-hs400 || $base_variant == all-2g-hdmi-bt-dvfs || $base_variant == armbian-usb ]]; then
            emmc_hs400=y
        fi
        if [[ $base_variant == all-2g-hdmi-bt-dvfs || $base_variant == armbian-usb ]]; then
            dvfs=y
            variant_key+=" HI3798MV320_THERMAL REGULATOR_HI3798MV320_CPU CPUFREQ_DT CPU_FREQ_THERMAL DEVFREQ_THERMAL"
            variant_key+=" CPU_FREQ_GOV_SCHEDUTIL CPU_FREQ_GOV_PERFORMANCE CPU_FREQ_GOV_POWERSAVE DEVFREQ_GOV_USERSPACE"
        fi
        if [[ $base_variant == armbian-usb ]]; then
            usb_root=y
        fi
        if [[ $linux_ver == 7.3.* ]]; then
            variant_key+=" USB_STORAGE BLK_DEV_SD VFAT_FS DEVTMPFS DEVTMPFS_MOUNT EFI_PARTITION"
            variant_key+=" F2FS_FS F2FS_FS_XATTR F2FS_FS_POSIX_ACL F2FS_FS_SECURITY F2FS_FS_COMPRESSION F2FS_FS_ZSTD"
            variant_key+=" ZSTD_COMPRESS ZSTD_DECOMPRESS SWAP ZRAM ZRAM_BACKEND_ZSTD ZRAM_DEF_COMP_ZSTD CRYPTO_ZSTD"
        fi
        ;;
    *) echo "Unknown arm64 variant: $variant" >&2; exit 2 ;;
esac
if [[ $linux_ver != 6.18.64 && $variant != "$linux_ver-"* ]]; then
    out="$root/out/arm64-$linux_ver-$base_variant"
    release="$root/out/release-arm64-$linux_ver-$base_variant"
fi

export PATH="${cross%/*}:$root/host-tools/bin:$PATH"
export LC_ALL=C SOURCE_DATE_EPOCH=1764547200
export KBUILD_BUILD_TIMESTAMP="2025-12-01 00:00:00 UTC"
export KBUILD_BUILD_USER=hg680kd KBUILD_BUILD_HOST=build KBUILD_BUILD_VERSION=1

mkdir -p "$out" "$bbout" "$release"
exec 9>"$root/.build-lock"
flock 9
command -v bc >/dev/null

apply_board_patch() {
    local patchfile=$1
    if ! patch -d "$linux" -p1 --reverse --dry-run --silent <"$patchfile" >/dev/null 2>&1; then
        patch -d "$linux" -p1 --forward <"$patchfile"
    fi
}

patch_0005="$inputs/0005-CLK-hisi-register-Hi3798MV320-reset-controller.patch"
patch_0009="$inputs/0009-CLK-hisi-initialize-reset-controller.patch"
if [[ $linux_ver == 7.3.* ]]; then
    patch_0005="$inputs/0005-CLK-hisi-register-Hi3798MV320-reset-controller-7.3.patch"
    patch_0009="$inputs/0009-CLK-hisi-initialize-reset-controller-7.3.patch"
fi

if [[ $base_variant == core ]]; then
    shopt -s nullglob
    for patchfile in "$inputs"/000[2-5]-*.patch; do
        if patch -d "$linux" -p1 --reverse --dry-run --silent <"$patchfile" >/dev/null 2>&1; then
            patch -d "$linux" -p1 --reverse --batch <"$patchfile"
        fi
    done
    shopt -u nullglob
else
    apply_board_patch "$inputs/0002-USB-xhci-Hi3798MV320-diagnostic.patch"
    install -m644 "$inputs/xhci-hi3798mv320.c" "$linux/drivers/usb/host/"
    apply_board_patch "$inputs/0003-MMC-Hi3798MV320-read-only-diagnostic.patch"
    install -m644 "$inputs/sdhci-hi3798mv320.c" "$linux/drivers/mmc/host/"
    apply_board_patch "$inputs/0004-NET-hix5hd2-try-Hi3798MV320-GMAC.patch"
    apply_board_patch "$patch_0005"
    install -m644 "$inputs/crg-hi3798mv320-reset.c" "$linux/drivers/clk/hisilicon/"
    install -m644 "$inputs/hisilicon,hi3798mv320-jpgd.h" "$linux/include/dt-bindings/clock/"
    install -m644 "$inputs/hi3798mv320-fiberhome-hg680kd-arm64.dts" "$linux/arch/arm64/boot/dts/hisilicon/"
fi

# Keep arm32 source tree untouched: install only the arm64 DTS into arch/arm64/boot/dts/hisilicon
install -m644 "$inputs/$board.dts" "$linux/arch/arm64/boot/dts/hisilicon/$board.dts"
if [[ $hdmi ]]; then
    board+=-hdmi
    install -m644 "$inputs/$board.dts" "$linux/arch/arm64/boot/dts/hisilicon/$board.dts"
fi
if [[ $wifi_probe ]]; then
    board+=-wifi-probe
    install -m644 "$inputs/$board.dts" "$linux/arch/arm64/boot/dts/hisilicon/$board.dts"
fi
if [[ $bt ]]; then
    apply_board_patch "$inputs/0006-Bluetooth-Realtek-RTL8761BTV-serdev.patch"
    apply_board_patch "$inputs/0007-Bluetooth-btrtl-support-RTL8761BTV-VAT-ROM.patch"
    board+=-bt
    install -m644 "$inputs/$board.dts" "$linux/arch/arm64/boot/dts/hisilicon/$board.dts"
fi
if [[ $btprobe ]]; then
    apply_board_patch "$inputs/0006-Bluetooth-Realtek-RTL8761BTV-serdev.patch"
    board+=-btprobe
    install -m644 "$inputs/$board.dts" "$linux/arch/arm64/boot/dts/hisilicon/$board.dts"
fi
if [[ $emmc_hs400 ]]; then
    board+=-emmc-hs400
    install -m644 "$inputs/$board.dts" "$linux/arch/arm64/boot/dts/hisilicon/$board.dts"
fi
if [[ $dvfs ]]; then
    apply_board_patch "$inputs/0008-PM-Hi3798MV320-TSENSOR-and-CPU-PWM.patch"
    apply_board_patch "$patch_0009"
    install -m644 "$inputs/hi3798mv320-thermal.c" "$linux/drivers/thermal/"
    install -m644 "$inputs/hi3798mv320-cpu-regulator.c" "$linux/drivers/regulator/"
    board=hi3798mv320-fiberhome-hg680kd-arm64-all-2g-hdmi-bt-dvfs
    install -m644 "$inputs/$board.dts" "$linux/arch/arm64/boot/dts/hisilicon/"
    if [[ $usb_root ]]; then
        board+=-usb
        install -m644 "$inputs/$board.dts" "$linux/arch/arm64/boot/dts/hisilicon/"
    fi
fi
if [[ $vpu_probe || $vdec ]]; then
    apply_board_patch "$inputs/0010-SOC-hisilicon-add-Hi3798MV320-VPU-probe.patch"
    install -m644 "$inputs/hi3798mv320-vpu-probe.c" "$inputs/hi3798mv320-vdh.h" \
        "$linux/drivers/soc/hisilicon/"
    if [[ -z $tbx2_media ]]; then
        board=hi3798mv320-fiberhome-hg680kd-arm64-vpu-probe
        install -m644 "$inputs/$board.dts" "$linux/arch/arm64/boot/dts/hisilicon/"
    fi
fi
if [[ $vpu_probe ]]; then
    variant_key+=" HI3798MV320_VPU_PROBE"
fi
if [[ $vdec ]]; then
    variant_key+=" VIDEO_HI3798MV320_VDEC V4L2_MEM2MEM_DEV MEDIA_CONTROLLER VIDEOBUF2_VMALLOC VIDEOBUF2_DMA_CONTIG CMA DMA_CMA"
    apply_board_patch "$inputs/0012-media-add-Hi3798MV320-vdec.patch"
    apply_board_patch "$inputs/0013-media-add-Hi3798MV320-vdec-NEON.patch"
    install -m644 "$inputs/hi3798mv320-vdec.c" "$linux/drivers/media/platform/hi3798mv320-vdec-core.c"
    install -m644 "$inputs/hi3798mv320-vdec-neon.S" "$inputs/hi3798mv320-vdec-cabac.h" \
        "$inputs/hi3798mv320-vdh.h" "$inputs/hi3798mv320-tiled.h" "$linux/drivers/media/platform/"
    if [[ -z $tbx2_media ]]; then
        board=hi3798mv320-fiberhome-hg680kd-arm64-vdec
        install -m644 "$inputs/$board.dts" "$linux/arch/arm64/boot/dts/hisilicon/"
    fi
fi
if [[ $vdp ]]; then
    variant_key+=" DRM_HI3798MV320_VDP DRM_GEM_DMA_HELPER"
    if ! grep -q '^config DRM_HI3798MV320_VDP$' "$linux/drivers/gpu/drm/Kconfig"; then
        apply_board_patch "$inputs/0014-drm-add-Hi3798MV320-vdp.patch"
    fi
    apply_board_patch "$inputs/0021-drm-hi3798mv320-native-hdmi.patch"
    install -m644 "$inputs"/hi3798mv320-{vdp.c,hdmi.c,hdmi.h,tiled.h} "$linux/drivers/gpu/drm/"
    if [[ -z $tbx2_media ]]; then
        board=hi3798mv320-fiberhome-hg680kd-arm64-vdp
        install -m644 "$inputs/$board.dts" "$linux/arch/arm64/boot/dts/hisilicon/"
    fi
fi
if [[ $aiao ]]; then
    variant_key+=" SOUND SND SND_PCM SND_HI3798MV320_AIAO"
    apply_board_patch "$inputs/0015-ALSA-add-Hi3798MV320-AIAO.patch"
    install -m644 "$inputs/hi3798mv320-aiao.c" "$linux/sound/drivers/"
    if [[ -z $tbx2_media ]]; then
        board=hi3798mv320-fiberhome-hg680kd-arm64-aiao
        install -m644 "$inputs/$board.dts" "$linux/arch/arm64/boot/dts/hisilicon/"
    fi
fi
if [[ $tbx2_media ]]; then
    board=hi3798mv320-tbx2-2-arm64-2g-media
    install -m644 "$inputs/$board.dts" "$linux/arch/arm64/boot/dts/hisilicon/"
    apply_board_patch "$inputs/0008-PM-Hi3798MV320-TSENSOR-and-CPU-PWM.patch"
    install -m644 "$inputs/hi3798mv320-thermal.c" "$linux/drivers/thermal/"
fi
if ! grep -Fq " $board.dtb" "$linux/arch/arm64/boot/dts/hisilicon/Makefile"; then
    printf 'dtb-y += %s.dtb\n' "$board" >> "$linux/arch/arm64/boot/dts/hisilicon/Makefile"
fi

if [[ -z $usb_root ]]; then
# Build AArch64 musl sysroot
if [[ ! -x $sysroot/bin/musl-gcc ]]; then
    mkdir -p "$root/out/musl-arm64-build"
    (
        cd "$root/out/musl-arm64-build"
        CC="${cross}gcc" AR="${cross}ar" RANLIB="${cross}ranlib" "$musl/configure" --target=aarch64-linux \
            --prefix="$sysroot" --disable-shared --enable-wrapper=gcc
        make -j"$jobs"
        make install
    ) >"$root/out/musl-arm64.log" 2>&1
fi
if [[ ! -f $sysroot/include/linux/types.h ]]; then
    make -s -C "$linux" O="$root/out/headers-arm64" ARCH=arm64 CROSS_COMPILE="$cross" headers
    (
        cd "$root/out/headers-arm64/usr/include"
        find . -name '*.h' -print0 | cpio --quiet --null -pdm "$sysroot/include"
    )
fi

# Build AArch64 BusyBox
bb=(make -C "$busybox" O="$bbout" ARCH=arm64 CROSS_COMPILE="$cross" CC="$sysroot/bin/musl-gcc")
busybox_config="$bbout/fragment"
cat "$inputs/busybox.config" "$inputs/busybox-fastfetch.config" "$inputs/busybox-2g.config" >"$busybox_config"
if [[ $base_variant != core ]]; then
    cat "$inputs/busybox-net.config" >>"$busybox_config"
fi
if [[ $hdmi ]]; then
    printf 'CONFIG_CHMOD=y\n' >>"$busybox_config"
fi
if [[ $variant == tbx2-2g* ]]; then
    printf 'CONFIG_LOSETUP=y\nCONFIG_SWITCH_ROOT=y\nCONFIG_MKDIR=y\nCONFIG_MKNOD=y\nCONFIG_TEST=y\n' >>"$busybox_config"
fi
if [[ $recovery ]]; then
    printf 'CONFIG_DEVMEM=y\nCONFIG_TELNETD=y\nCONFIG_FEATURE_TELNETD_STANDALONE=y\nCONFIG_TFTP=y\nCONFIG_FEATURE_TFTP_GET=y\nCONFIG_FEATURE_TFTP_PUT=y\nCONFIG_SYNC=y\n' >>"$busybox_config"
fi
if [[ $vdec && ${VDEC_TEST:-0} == 1 ]]; then
    printf 'CONFIG_BASE64=y\n' >>"$busybox_config"
fi
"${bb[@]}" allnoconfig >"$root/out/busybox-arm64-config.log"
while IFS='=' read -r key value; do
    [[ $key == CONFIG_* && $value == y ]] || continue
    "$linux/scripts/config" --file "$bbout/.config" --enable "${key#CONFIG_}"
done <"$busybox_config"
"${bb[@]}" oldconfig < <(yes '') >>"$root/out/busybox-arm64-config.log"
if ! "${bb[@]}" -j"$jobs" >"$root/out/busybox-arm64.log" 2>&1; then
    tail -50 "$root/out/busybox-arm64.log"
    exit 1
fi
"${cross}readelf" -hW "$bbout/busybox"

# Cross-compile static AArch64 fastfetch 2.71.0
fastfetch_src="$root/source/fastfetch-2.71.0"
fastfetch_build="$root/out/fastfetch-arm64"
cmake -S "$fastfetch_src" -B "$fastfetch_build" \
    -DCMAKE_SYSTEM_NAME=Linux \
    -DCMAKE_SYSTEM_PROCESSOR=aarch64 \
    -DCMAKE_C_COMPILER="$sysroot/bin/musl-gcc" \
    -DCMAKE_C_FLAGS="-O2 -static" \
    -DCMAKE_EXE_LINKER_FLAGS="-static" \
    -DCMAKE_BUILD_TYPE=Release \
    -DIS_MUSL=ON \
    -DBUILD_FLASHFETCH=OFF \
    -DENABLE_LTO=OFF \
    -DENABLE_VULKAN=OFF \
    -DENABLE_WAYLAND=OFF \
    -DENABLE_XCB_RANDR=OFF \
    -DENABLE_XRANDR=OFF \
    -DENABLE_DRM=OFF \
    -DENABLE_VADRM=OFF \
    -DENABLE_VAX11=OFF \
    -DENABLE_VDPAU=OFF \
    -DENABLE_GIO=OFF \
    -DENABLE_DCONF=OFF \
    -DENABLE_EET=OFF \
    -DENABLE_DBUS=OFF \
    -DENABLE_SQLITE3=OFF \
    -DENABLE_RPM=OFF \
    -DENABLE_EGL=OFF \
    -DENABLE_GLX=OFF \
    -DENABLE_OPENCL=OFF \
    -DENABLE_FREETYPE=OFF \
    -DENABLE_ELF=OFF \
    -DENABLE_IMAGE_LOGO=OFF \
    -DENABLE_IMAGEMAGICK7=OFF \
    -DENABLE_IMAGEMAGICK6=OFF \
    -DENABLE_CHAFA=OFF \
    -DENABLE_ZLIB=OFF \
    -DENABLE_LUA=OFF \
    -DENABLE_LIBZFS=OFF \
    -DSET_TWEAK=OFF >"$root/out/fastfetch-arm64-cmake.log" 2>&1
cmake --build "$fastfetch_build" -j"$jobs" --target fastfetch >"$root/out/fastfetch-arm64-build.log" 2>&1
"${cross}strip" --strip-all "$fastfetch_build/fastfetch" -o "$out/fastfetch"
"${cross}readelf" -hW "$out/fastfetch"

# Create initramfs
os_release="$out/os-release-arm64"
sed "s/6\\.18\\.64/$linux_ver/g" "$inputs/os-release-arm64" >"$os_release"
cc -O2 -o "$out/gen_init_cpio" "$linux/usr/gen_init_cpio.c"
list="$out/initramfs.list"
init_src="$inputs/init-arm64"
if [[ $recovery ]]; then
    if [[ $auto_recovery ]]; then
        init_src="$inputs/init-auto"
    else
        init_src="$inputs/init-recovery"
    fi
fi
cat >"$list" <<EOF
dir /bin 0755 0 0
dir /dev 0755 0 0
dir /etc 0755 0 0
dir /etc/fastfetch 0755 0 0
dir /proc 0755 0 0
dir /sys 0755 0 0
dir /tmp 01777 0 0
nod /dev/console 0600 0 0 c 5 1
file /init $init_src 0755 0 0
file /bin/busybox $bbout/busybox 0755 0 0
file /bin/fastfetch $out/fastfetch 0755 0 0
file /etc/os-release $os_release 0644 0 0
file /etc/hostname $inputs/hostname 0644 0 0
file /etc/passwd $inputs/passwd 0644 0 0
file /etc/fastfetch/config.jsonc $inputs/fastfetch-config.jsonc 0644 0 0
EOF
if [[ $variant == tbx2-2g-hdmi* || $variant == tbx2-2g-media ]]; then
    # Keep this variant below the 0x6c00-sector kernel slot used by TBX2-2.
    # The public firmware also has to fit the 20 MiB recovery partition
    # (0x9000 sectors read by U-Boot) and needs none of the test tools.
    sed -i '/fastfetch/d' "$list"
fi
applets=(cat cttyhack cut dd dmesg echo find free grep hexdump hostname ls mount printf
         readlink reboot setsid sha256sum sh sleep stat umount uname)
if [[ $base_variant != core ]]; then
    applets+=(ifconfig ping wget udhcpc route)
    if [[ $variant != tbx2-2g-hdmi* && $variant != tbx2-2g-media ]]; then
        "$sysroot/bin/musl-gcc" -O2 -static -Wall -Wextra \
            -o "$out/lima-test" "$inputs/lima-test.c"
        "$sysroot/bin/musl-gcc" -O2 -static -Wall -Wextra \
            -o "$out/memtest-2g" "$inputs/memtest-2g.c"
        printf 'file /bin/lima-test %s/lima-test 0755 0 0\n' "$out" >>"$list"
        printf 'file /bin/memtest-2g %s/memtest-2g 0755 0 0\n' "$out" >>"$list"
    fi
fi
if [[ $variant == tbx2-2g* ]]; then
    # CONFIG_TEST=y provides the test applet used by init-auto's boot-mode
    # and fallback branches; keep it reachable in the initramfs.
    applets+=(losetup switch_root mkdir mknod test)
fi
if [[ $hdmi ]]; then
    applets+=(chmod)
    "$sysroot/bin/musl-gcc" -O2 -static -Wall -Wextra \
        -o "$out/fb-test" "$inputs/fb-test.c"
    printf 'file /bin/fb-test %s/fb-test 0755 0 0\n' "$out" >>"$list"
fi
if [[ $recovery ]]; then
    applets+=(telnetd devmem tftp sync)
    printf 'file /etc/udhcpc-tbx2.sh %s/udhcpc-tbx2.sh 0755 0 0\n' "$inputs" >>"$list"
    "$sysroot/bin/musl-gcc" -O2 -static -Wall -Wextra \
        -o "$out/recovery-shell" "$inputs/recovery-tcp-shell.c"
    printf 'file /bin/recovery-shell %s/recovery-shell 0755 0 0\n' "$out" >>"$list"
    web_defs=()
    if [[ $tbx2_media ]]; then
        # Public firmware uploads only replace the system rootfs; the kernel
        # and recovery layer live in the protected recovery partition.
        web_defs=(-DTBX2_ROOTFS_ONLY)
    fi
    "$sysroot/bin/musl-gcc" -O2 -static -Wall -Wextra "${web_defs[@]}" \
        -o "$out/recovery-web" "$inputs/recovery-web.c"
    printf 'file /bin/recovery-web %s/recovery-web 0755 0 0\n' "$out" >>"$list"
    # Static HDMI framebuffer MJPEG web server.  Only normal/auto images include
    # it: it mirrors the console for headless debugging and is never part of the
    # headless independent recovery image.
fi
if [[ $auto_recovery ]]; then
    "$sysroot/bin/musl-gcc" -O2 -static -Wall -Wextra -pthread -I "$inputs" \
        -o "$out/tbx2-screen-web" "$inputs/tbx2-screen-web.c"
    printf 'file /bin/tbx2-screen-web %s/tbx2-screen-web 0755 0 0\n' "$out" >>"$list"
    # Expand any freshly flashed rootfs to the end of loop0 before handing off.
    # This uses ext4's online resize ioctl through the mounted root, not a
    # writable open of /dev/loop0 (which this kernel rejects while mounted).
    "$sysroot/bin/musl-gcc" -Os -static -Wall -Wextra \
        -o "$out/resize_ext4" "$inputs/resize_ext4.c"
    printf 'file /bin/resize_ext4 %s/resize_ext4 0755 0 0\n' "$out" >>"$list"
fi
if [[ $bt ]]; then
    "$sysroot/bin/musl-gcc" -O2 -static -Wall -Wextra \
        -o "$out/bt-test" "$inputs/bt-test.c"
    (cd "$inputs" && sha256sum -c BT-FIRMWARE-SHA256SUMS)
    cat >>"$list" <<EOF
file /bin/bt-test $out/bt-test 0755 0 0
dir /lib 0755 0 0
dir /lib/firmware 0755 0 0
dir /lib/firmware/rtl_bt 0755 0 0
file /lib/firmware/rtl_bt/rtl8761btv_vat_fw.bin $inputs/rtl8761btv_vat_fw 0644 0 0
file /lib/firmware/rtl_bt/rtl8761btv_vat_config.bin $inputs/rtl8761btv_vat_config 0644 0 0
EOF
fi
if [[ $vdec && ${VDEC_TEST:-0} == 1 ]]; then
    make -C "$linux" O="$out" ARCH=arm64 CROSS_COMPILE="$cross" -j"$jobs" headers
    "$sysroot/bin/musl-gcc" -O2 -static -Wall -Wextra -Werror \
        -I "$out/usr/include/drm" -o "$out/vdec-request" \
        "$inputs/vdec-request-test.c" "$inputs/vdp-scanout-test.c"
    applets+=(base64)
    printf 'file /bin/vdec-request %s/vdec-request 0755 0 0\n' "$out" >>"$list"
    printf 'dir /etc/vdec-test 0755 0 0\n' >>"$list"
    read -r -a fixtures <<< "${VDEC_FIXTURES:-ip32 ip128}"
    for fixture in "${fixtures[@]}"; do
        read -r codec _ <"$inputs/$fixture.txt"
        stream_ext=264
        if [[ $codec == HEVC || $codec == HEVC10 ]]; then
            stream_ext=265
        fi
        for ext in txt "$stream_ext"; do
            file="$fixture.$ext"
            printf 'file /etc/vdec-test/%s %s/%s 0644 0 0\n' "$file" "$inputs" "$file" >>"$list"
        done
    done
fi
for applet in "${applets[@]}"; do
    printf 'slink /bin/%s busybox 0777 0 0\n' "$applet" >>"$list"
done
"$out/gen_init_cpio" -t "$SOURCE_DATE_EPOCH" "$list" >"$out/initramfs.cpio"
fi

# Build AArch64 Linux
config="$inputs/arm64.config"
if [[ $base_variant != core ]]; then
    config="$out/arm64.config"
    if [[ $hdmi ]]; then
        sed '/^CONFIG_LOCALVERSION=/d; /^CONFIG_CMDLINE=/d' "$inputs/arm64.config" >"$config"
        if [[ $usb_root ]]; then
            sed '/^CONFIG_LOCALVERSION=/d; /^CONFIG_PANIC_ON_OOPS=/d; /^CONFIG_PANIC_TIMEOUT=/d' "$inputs/arm64-all-2g.config" >>"$config"
        else
            sed '/^CONFIG_LOCALVERSION=/d' "$inputs/arm64-all-2g.config" >>"$config"
        fi
        if [[ $wifi_probe || $bt ]]; then
            sed '/^CONFIG_LOCALVERSION=/d; /^CONFIG_CMDLINE=/d' "$inputs/arm64-all-2g-hdmi.config" >>"$config"
            if [[ $dvfs ]]; then
                if [[ $usb_root ]]; then
                    sed '/^CONFIG_LOCALVERSION=/d; /^CONFIG_CMDLINE=/d' "$inputs/arm64-all-2g-hdmi-bt-emmc-hs400.config" >>"$config"
                else
                    sed '/^CONFIG_LOCALVERSION=/d' "$inputs/arm64-all-2g-hdmi-bt-emmc-hs400.config" >>"$config"
                fi
            fi
            if [[ $usb_root ]]; then
                sed '/^CONFIG_LOCALVERSION=/d' "$inputs/arm64-all-2g-hdmi-bt-dvfs.config" >>"$config"
                cat "$inputs/arm64-7.3.5-f2fs-zram.config" "$inputs/arm64-7.3.5-armbian-usb.config" >>"$config"
            else
                cat "$inputs/arm64-${base_variant}.config" >>"$config"
            fi
        else
            cat "$inputs/arm64-all-2g-hdmi.config" >>"$config"
        fi
        if [[ $linux_ver == 7.3.* && -z $usb_root ]]; then
            cat "$inputs/arm64-7.3.5-f2fs-zram.config" >>"$config"
        fi
        if [[ $variant == tbx2-2g* ]]; then
            cat "$inputs/arm64-tbx2-2g.config" >>"$config"
            if [[ $btprobe ]]; then
                cat "$inputs/arm64-tbx2-2g-btprobe.config" >>"$config"
            fi
            if [[ $recovery ]]; then
                cat "$inputs/arm64-tbx2-2g-recovery.config" >>"$config"
            fi
            if [[ $tbx2_media ]]; then
                cat "$inputs/arm64-tbx2-2g-media.config" >>"$config"
            fi
        fi
    else
        {
            sed '/^CONFIG_LOCALVERSION=/d' "$inputs/arm64.config"
            cat "$inputs/arm64-all-2g.config"
        } >"$config"
        if [[ $variant == tbx2-2g ]]; then
            cat "$inputs/arm64-tbx2-2g.config" >>"$config"
        fi
    fi
fi
kernel=(make -C "$linux" O="$out" ARCH=arm64 CROSS_COMPILE="$cross")
if [[ $kernel_config_seed ]]; then
    install -m644 "$kernel_config_seed" "$out/.config"
else
    "${kernel[@]}" KCONFIG_ALLCONFIG="$config" allnoconfig
fi
if [[ $vpu_probe ]]; then
    "$linux/scripts/config" --file "$out/.config" --enable HI3798MV320_VPU_PROBE \
        --set-str LOCALVERSION "-hg680kd-arm64-${variant#7.3.5-}"
fi
if [[ $vdec && -z $kernel_config_seed ]]; then
    "$linux/scripts/config" --file "$out/.config" --enable MEDIA_SUPPORT \
        --enable MEDIA_PLATFORM_SUPPORT --enable MEDIA_PLATFORM_DRIVERS --enable VIDEO_DEV \
        --enable V4L_MEM2MEM_DRIVERS --enable VIDEO_HI3798MV320_VDEC --enable CMA --enable DMA_CMA \
        --set-str LOCALVERSION "-hg680kd-arm64-${variant#"$linux_ver"-}"
    cmdline=$(sed -n 's/^CONFIG_CMDLINE="\(.*\)"$/\1/p' "$out/.config")
    "$linux/scripts/config" --file "$out/.config" --set-str CMDLINE "$cmdline cma=384M"
    if [[ ${VDEC_TEST:-0} == 1 ]]; then
        "$linux/scripts/config" --file "$out/.config" --enable DYNAMIC_DEBUG
    fi
fi
if [[ $vdp ]]; then
    "$linux/scripts/config" --file "$out/.config" --enable DRM_HI3798MV320_VDP
fi
if [[ $aiao ]]; then
    "$linux/scripts/config" --file "$out/.config" --enable SOUND --enable SND \
        --enable SND_DRIVERS --enable SND_HI3798MV320_AIAO \
        --set-str LOCALVERSION "-hg680kd-arm64-aiao"
fi
if [[ -z $usb_root ]]; then
    "$linux/scripts/config" --file "$out/.config" --set-str INITRAMFS_SOURCE "$out/initramfs.cpio"
else
    "$linux/scripts/config" --file "$out/.config" --set-str INITRAMFS_SOURCE ""
fi
"${kernel[@]}" olddefconfig
grep -qx "CONFIG_CC_IS_GCC=y" "$out/.config" || { echo "Expected GCC build (CONFIG_CC_IS_GCC=y)" >&2; exit 1; }
for key in ARM64 ARM_GIC_V3 ARM_PSCI_FW ARM_ARCH_TIMER SMP OF \
    SERIAL_AMBA_PL011_CONSOLE SERIAL_EARLYCON CMDLINE_FORCE $variant_key; do
    grep -qx "CONFIG_$key=y" "$out/.config" || { echo "Missing CONFIG_$key" >&2; exit 1; }
done
if [[ $tbx2_media ]]; then
    for key in THERMAL THERMAL_OF HI3798MV320_THERMAL; do
        grep -qx "CONFIG_$key=y" "$out/.config" || { echo "Missing CONFIG_$key for media TSENSOR" >&2; exit 1; }
    done
fi
if [[ -z $usb_root ]]; then
    grep -qx "CONFIG_BLK_DEV_INITRD=y" "$out/.config" || { echo "Missing CONFIG_BLK_DEV_INITRD" >&2; exit 1; }
    "${kernel[@]}" -j"$jobs" Image "hisilicon/$board.dtb"
    install -m644 "$bbout/.config" "$release/busybox.config"
    install -m644 "$out/initramfs.cpio" "$release/"
    if [[ $kernel_config_seed ]]; then
        install -m644 "$out/modules.builtin" "$out/modules.builtin.modinfo" "$release/"
    fi
else
    grep -qx "CONFIG_BT_HCIUART=m" "$out/.config" || { echo "Expected CONFIG_BT_HCIUART=m for usb_root" >&2; exit 1; }
    "${kernel[@]}" -j"$jobs" Image "hisilicon/$board.dtb" modules
    rm -rf "$release/rootfs-mods"
    "${kernel[@]}" INSTALL_MOD_PATH="$release/rootfs-mods" modules_install
    rm -f "$release/rootfs-mods/lib/modules/"*/build "$release/rootfs-mods/lib/modules/"*/source
fi

install -m644 "$out/arch/arm64/boot/Image" "$release/Image"
install -m644 "$out/arch/arm64/boot/dts/hisilicon/$board.dtb" "$release/$board.dtb"
install -m644 "$out/.config" "$release/kernel.config"
install -m644 "$out/System.map" "$out/vmlinux" "$release"
(cd "$release" && sha256sum Image ./*.dtb ./*.config System.map vmlinux $([[ -z $usb_root ]] && echo initramfs.cpio) > SHA256SUMS)
if [[ $vdec ]]; then
    python3 "$(dirname "$0")/pack_arm64.py" --image "$release/Image" \
        --dtb "$release/$board.dtb" --out "$release" --name boot.img
fi
if [[ $kernel_config_seed ]]; then
    (cd "$release" && sha256sum boot.img modules.builtin modules.builtin.modinfo >> SHA256SUMS)
fi
tar -C "$release" -czf "$release.tar.gz" .
ls -lh "$release/Image" "$release/$board.dtb" "$release.tar.gz"
