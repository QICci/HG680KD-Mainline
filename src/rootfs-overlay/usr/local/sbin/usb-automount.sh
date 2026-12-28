#!/bin/sh
# TBX2-2 USB-A automount helper: FAT32/ext4, mounted at /mnt/usb.
log=/var/log/usb-automount.log
action="$1"
kname="$2"
dev="/dev/$kname"
mnt=/mnt/usb
mkdir -p "$mnt"
case "$action" in
  add)
    echo "$(date) add $dev" >> "$log"
    i=0
    while [ ! -b "$dev" ] && [ "$i" -lt 15 ]; do sleep 0.2; i=$((i + 1)); done
    if grep -q " $mnt " /proc/mounts; then umount "$mnt" 2>/dev/null; fi
    if mount -t vfat -o rw,umask=000,utf8=1 "$dev" "$mnt" >>"$log" 2>&1; then
      echo "$(date) mounted vfat $dev -> $mnt" >> "$log"
    elif mount -t ext4 -o rw "$dev" "$mnt" >>"$log" 2>&1; then
      echo "$(date) mounted ext4 $dev -> $mnt" >> "$log"
    else
      echo "$(date) mount failed $dev" >> "$log"
    fi
    ;;
  remove)
    echo "$(date) remove $dev" >> "$log"
    if grep -q " $mnt " /proc/mounts; then umount "$mnt" 2>/dev/null; fi
    ;;
esac