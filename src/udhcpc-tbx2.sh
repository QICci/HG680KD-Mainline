#!/bin/sh
# BusyBox udhcpc event hook for TBX2-2 public firmware and Alpine rootfs.
# Keep the fixed direct-link alias on eth0:0; the primary address follows DHCP.
iface="${interface:-eth0}"
case "$1" in
    bound|renew)
        if test -n "$ip"; then
            ifconfig "$iface" "$ip" netmask "${subnet:-255.255.255.0}" up 2>/dev/null
        fi
        ifconfig "$iface:0" 169.254.102.83 netmask 255.255.0.0 up 2>/dev/null
        if test -n "$router"; then
            route del default 2>/dev/null
            for r in $router; do
                route add default gw "$r" 2>/dev/null
                break
            done
        fi
        if test -n "$dns"; then
            : > /etc/resolv.conf
            for d in $dns; do
                echo "nameserver $d" >> /etc/resolv.conf
            done
        fi
        ;;
    deconfig|leasefail|nak)
        # No lease: keep the maintenance fallback + fixed direct-link alias.
        ifconfig "$iface" 192.168.1.222 netmask 255.255.255.0 up 2>/dev/null
        ifconfig "$iface:0" 169.254.102.83 netmask 255.255.0.0 up 2>/dev/null
        route del default 2>/dev/null
        route add default gw 192.168.1.1 2>/dev/null
        ;;
esac
exit 0
