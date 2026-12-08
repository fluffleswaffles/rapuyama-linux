#!/bin/busybox sh
# bring-up /init (busybox).
#
# with e6.usbsh on the kernel cmdline (e6-usb.dtb): a shell on the usb gadget
# serial port (ttyGS0 on the phone -> /dev/ttyACM0 on the pc). it never
# reboots by itself: without a cable it just keeps running and logs why
# there is no shell. reboot / poweroff work from that shell.
#
# without it: the sign of life, sleep 30 s then a warm reboot (soc reset):
# unlike a power off it keeps the ram, so ramread.sis can pull the whole log

# E5 3G boot (3GLinuxE5 -> e5-3g.dtb, e5.mobile=1 on the cmdline): the IMEI
# and APN the user wrote to E:\linux\ (nothing reads them from symbian) go to
# /run/e5-mobile for the boot step and `mobile`; the IMEI file stays mode 600.
# called by e5_wlan_files with the card's p1 mounted; a LinuxE5 boot copies
# nothing. RUN, CMDLINE: test overrides (tests/test-e5-mobile.sh)
e5_mobile_files() {
	grep -q 'e5\.mobile=1' "${CMDLINE:-/proc/cmdline}" || return 0
	r=${RUN:-/run/e5-mobile}
	mkdir -p "$r"
	if [ -f "$1/linux/e5-imei" ]; then
		# digits only: a file from Notepad has CRLF, *#06# may show a slash
		(umask 077; tr -cd 0-9 < "$1/linux/e5-imei" > "$r/e5-imei") && chmod 600 "$r/e5-imei"
	fi
	[ -f "$1/linux/e5-apn" ] && cp "$1/linux/e5-apn" "$r/e5-apn"
	return 0
}
# the 3G boot step (sd rootfs only: tools/sdroot.sh e5), in the background:
# the modem runtime must start within 90 s of boot. MOBILE_BOOT, KMSG: tests
e5_mobile_start() {
	grep -q 'e5\.mobile=1' "${CMDLINE:-/proc/cmdline}" || return 0
	b=${MOBILE_BOOT:-/usr/libexec/e5/mobile-boot}
	if [ -x "$b" ]; then
		"$b" &
	else
		echo "e5: 3GLinuxE5: mobile data needs the advanced setup (sd rootfs)" > "${KMSG:-/dev/kmsg}"
	fi
}
# the tests source this file for the functions above, nothing below runs
[ -n "$E5_INIT_TEST" ] && return

/bin/busybox --install -s /bin
/bin/busybox --install -s /sbin
mkdir -p /proc /sys /dev /tmp /root /run
# on the sd rootfs these came over from the initramfs already
if [ -z "$E6_ROOT" ]; then
	mount -t proc proc /proc
	mount -t sysfs sys /sys
	mount -t devtmpfs dev /dev 2>/dev/null
	mkdir -p /dev/pts
	mount -t devpts devpts /dev/pts
	# posix shm (shm_open): wlroots/sway put the keymap there and crash
	# without it; moves to the sd rootfs with /dev
	mkdir -p /dev/shm
	mount -t tmpfs -o mode=1777,nosuid,nodev shm /dev/shm
	mount -t tmpfs tmp /tmp
fi
# /run lives on the card there, a stale seatd.sock would keep seatd from starting
mount -t tmpfs run /run

# device name from the dtb (e5.dts: "nokia,e5"); prompt, hostname and log
# prefix follow it. the e6.* cmdline options keep their names on both phones
dev=e6
grep -q 'nokia,e5' /proc/device-tree/compatible 2>/dev/null && dev=e5
export PATH=/bin:/sbin:/usr/bin:/usr/sbin HOME=/root TERM=vt100 PS1="$dev:\\w# "
# busybox line editing only does utf-8 (cyrillic in weston-terminal) with this
export LANG=C.UTF-8
hostname $dev
# E5 sd rootfs: /usr first, so alpine's less, setfont ... win over the busybox
# links /bin gets below
[ "$dev" = e5 ] && [ -n "$E6_ROOT" ] && export PATH=/usr/sbin:/usr/bin:/sbin:/bin

log() { echo "$dev: $*" > /dev/kmsg; }

# the "alive" heartbeat is written by the kernel straight into ramcon now
# (mach-rapuyama, every 10 s), so it no longer floods the console

# SD helpers (mntsd, umntsd, sdrun) as functions, also for the interactive shells
[ -r /etc/sdtools.sh ] && { . /etc/sdtools.sh; export ENV=/etc/sdtools.sh; }
log "init.sh v9 (usb shell + weston, ui session or tty1 shell)${E6_ROOT:+, on the sd rootfs}"

# keep the diagnostic command across switch_root without modifying the card
if [ -r /etc/e6-check.sh ] && [ -z "$E6_ROOT" ]; then
	cp /etc/e6-check.sh /tmp/e6-check
fi

# e6.root=<dev> = btrfs or ext4 rootfs on the sd card (tools/sdroot.sh).
# anything wrong with it = stay in the initramfs. explicit -t btrfs / ext4:
# symbian's E: (vfat) is neither, so a swapped mmcblk number can't mount it
root=$(sed -n 's/.*e6\.root=\([^ ]*\).*/\1/p' /proc/cmdline)
wait_blk() {
	n=0
	while [ ! -b "$1" ] && [ "$n" -lt "$2" ]; do
		n=$((n + 1))
		sleep 1
	done
}
if [ -n "$root" ] && [ -z "$E6_ROOT" ]; then
	# simple install = a card without p2: wait for the card itself, then
	# only briefly for its partitions, not 10 s for a p2 that never comes
	wait_blk "${root%p[0-9]*}" 10
	wait_blk "$root" 2
	mkdir -p /newroot
	if [ -b "$root" ] && { mount -t btrfs -o noatime "$root" /newroot ||
	    mount -t ext4 -o noatime "$root" /newroot; } 2>/dev/kmsg; then
		if [ -x /newroot/init ]; then
			log "switching to the rootfs on $root"
			for d in dev proc sys tmp; do
				mkdir -p "/newroot/$d"
				mount -o move "/$d" "/newroot/$d"
			done
			umount /run
			export E6_ROOT=1
			exec switch_root /newroot /init
		fi
		log "no /init on $root"
		umount /newroot
	fi
	log "no rootfs on $root, staying in the initramfs"
fi

# swap: compressed zram first (the card is slow), then /swapfile on the card.
# E5 with a swapfile: zram 192M (new-card test 2026-11-06/08: beat zswap,
# zram 128M/256M and writeback; lzo-rle beat lz4/zstd). E5 without one
# (simple mode): zram the size of the ram, no mem_limit (out of memory = oom
# kill, not a livelock). E6: 128M as before
if [ -e /sys/block/zram0 ]; then
	zsize=128M
	if [ "$dev" = e5 ]; then
		zsize=192M
		[ -f /swapfile ] || zsize=$(awk '/^MemTotal/ {print $2}' /proc/meminfo)K
	fi
	echo $zsize > /sys/block/zram0/disksize
	mkswap /dev/zram0 > /dev/null && swapon -p 100 /dev/zram0
fi
[ -f /swapfile ] && swapon -p 10 /swapfile 2>/dev/kmsg
log "swap: $(grep -v ^Filename /proc/swaps | awk '{printf "%s %s kB, ", $1, $3}')"

# reboot / poweroff / halt typed in the shell: busybox signals pid 1 (TERM =
# reboot, USR2 = poweroff, USR1 = halt), and pid 1 is this script. stop
# everything, sync, then do it for real. reboot = warm reset back to symbian
# the card is unmounted first (FAT has no journal; the ui session keeps it
# mounted read-write). with every process dead nothing holds it busy; a mount
# that still refuses is remounted read-only (flushes it, clears the dirty bit)
unmount_cards() {
	sync
	grep '^/dev/mmcblk' /proc/mounts | while read -r src mp rest; do
		if [ "$mp" = / ]; then
			mount -o remount,ro / 2>/dev/null
			continue
		fi
		ok=
		for try in 1 2 3; do
			umount "$mp" 2>/dev/null && { ok=1; break; }
			sleep 1
		done
		if [ -n "$ok" ]; then
			log "unmounted $mp"
		elif mount -o remount,ro "$mp" 2>/dev/null; then
			log "$mp was busy, left read-only"
		else
			log "can't unmount $mp"
		fi
	done
}
shutdown_to() {
	log "$1 requested"
	kill -TERM -1 2>/dev/null
	sleep 1
	kill -KILL -1 2>/dev/null
	sleep 1
	unmount_cards
	sync
	"$1" -f
}
trap 'shutdown_to reboot' TERM
trap 'shutdown_to poweroff' USR2
trap 'shutdown_to poweroff' USR1

# what the usb side looks like, into the kernel log
usb_state() {
	log "usb: $*"
	for u in /sys/class/udc/*; do
		[ -e "$u" ] && log "udc $(basename "$u") state=$(cat "$u/state" 2>/dev/null)"
	done
}

# shell on the usb gadget serial port. never reboots: without a cable the
# phone keeps running (display console) and the shell appears once a pc
# enumerates us
usb_shell() {
	# g_serial (E5: g_cdc) is built in, it binds as soon as the musb udc shows up
	n=0
	while [ ! -c /dev/ttyGS0 ]; do
		n=$((n + 1))
		if [ $n -eq 20 ]; then
			usb_state "no /dev/ttyGS0 after 20 s (musb or g_serial didn't come up)"
			return
		fi
		sleep 1
	done
	log "ttyGS0 is there, waiting for the pc to enumerate us"

	# the pc has to configure the gadget, else nobody will ever see the shell
	n=0
	until grep -q configured /sys/class/udc/*/state 2>/dev/null; do
		n=$((n + 1))
		[ $n -eq 90 ] && usb_state "not configured by a pc after 90 s, still waiting"
		sleep 1
	done
	log "usb configured, shell on ttyGS0"

	# getty makes ttyGS0 the controlling tty, so ctrl-c and job control work.
	# respawn: closing the terminal on the pc just gives a fresh shell.
	# e6sh waits for a plain Enter first, so pc side junk never hits sh
	while true; do
		if command -v getty >/dev/null; then
			getty -n -l /bin/e6sh -L 115200 ttyGS0 vt100
		else
			setsid sh -c 'exec /bin/e6sh </dev/ttyGS0 >/dev/ttyGS0 2>&1'
		fi
		sleep 1
	done
}

# E5: usb ethernet (g_cdc ecm = usb0), dhcp from the pc (NetworkManager
# "shared" = dhcp + dns + nat). udhcpc keeps retrying in the background
usb_net() {
	n=0
	while [ ! -e /sys/class/net/usb0 ] && [ "$n" -lt 20 ]; do
		n=$((n + 1))
		sleep 1
	done
	if [ ! -e /sys/class/net/usb0 ]; then
		log "no usb0 after 20 s, no usb network"
		return
	fi
	ifconfig lo 127.0.0.1 up
	ifconfig usb0 up
	log "usb0 up ($(cat /sys/class/net/usb0/address)), dhcp in the background"
	udhcpc -i usb0 -b -S -t 5 -T 3 -A 10 -s /bin/e5-dhcp > /dev/null 2>&1
}

# E5 wlan files from the card: the public Image has no Nokia blobs built in,
# so the wl1251 probe at boot failed (no nvs). LinuxE5 (the symbian loader)
# copies the fw + default nvs out of this phone's rom and its wlan MAC to
# E:\linux\ (= p1 of the card) on its first run. copy them into this root,
# then bind wl1251 again. a dev Image with the blobs built in has wlan0 already
e5_wlan_files() {
	card=${root%p[0-9]*}p1
	[ -n "$root" ] || card=/dev/mmcblk0p1
	fwd=/lib/firmware/ti-connectivity
	mkdir -p /tmp/card
	mount -t vfat -o ro "$card" /tmp/card 2>/dev/null || { log "wlan: can't mount $card"; return; }
	c=/tmp/card/linux
	if [ ! -e /sys/class/net/wlan0 ] && [ -f "$c/wl1251-nvs.bin" ] && [ -f "$c/wl1251-fw.bin" ]; then
		mkdir -p "$fwd"
		for f in wl1251-fw.bin wl1251-nvs.bin; do
			cmp -s "$c/$f" "$fwd/$f" || cp "$c/$f" "$fwd/$f" || log "wlan: copy $f failed"
		done
	fi
	# the user's own /etc/e5-wlan-mac wins
	[ -f "$c/e5-wlan-mac" ] && [ ! -f /etc/e5-wlan-mac ] && cp "$c/e5-wlan-mac" /etc/e5-wlan-mac
	e5_mobile_files /tmp/card
	umount /tmp/card
	[ -e /sys/class/net/wlan0 ] && return
	[ -f "$fwd/wl1251-nvs.bin" ] || { log "wlan: no firmware (run LinuxE5 once with E:\\linux\\ on the card)"; return; }
	for d in /sys/bus/spi/devices/*; do
		grep -q ti,wl1251 "$d/of_node/compatible" 2>/dev/null && echo "${d##*/}" > /sys/bus/spi/drivers/wl1251/bind
	done
	n=0
	while [ ! -e /sys/class/net/wlan0 ] && [ "$n" -lt 5 ]; do
		n=$((n + 1))
		sleep 1
	done
	[ -e /sys/class/net/wlan0 ] && log "wlan: wl1251 bound with the card's firmware" || log "wlan: wl1251 bind failed"
}

# saved wlan (sd rootfs only: wpa_supplicant + iw come from alpine).
# wlan0 exists from the wl1251 probe, the firmware boots on ifup
wlan_net() {
	conf=/etc/wpa_supplicant/wpa_supplicant.conf
	[ -f "$conf" ] && [ -x /sbin/wpa_supplicant ] && [ -e /sys/class/net/wlan0 ] || return
	# the rom's default nvs has TI's placeholder mac (08:00:28:33:18:97, the
	# same on every E5); /etc/e5-wlan-mac = this phone's own (symbian:
	# *#62209526#), set while wlan0 is still down
	if [ -r /etc/e5-wlan-mac ]; then
		ip link set wlan0 address "$(cat /etc/e5-wlan-mac)" || log "wlan0: mac from /etc/e5-wlan-mac refused"
	fi
	ifconfig wlan0 up || { log "wlan0 up failed"; return; }
	# E5 wl1251: power save misses ~11 beacons/min (0 with it off) and
	# dropped the link once; off for v0.01 until the ps timing is fixed
	if [ "$dev" = e5 ] && command -v iw >/dev/null; then
		iw dev wlan0 set power_save off || log "wlan0: power_save off failed"
	fi
	# its "Successfully initialized" / rfkill lines would land on tty1
	out=$(wpa_supplicant -B -i wlan0 -c "$conf" 2>&1) || { log "wpa_supplicant failed: $out"; return; }
	log "wlan0 up ($(cat /sys/class/net/wlan0/address)), wpa_supplicant + dhcp in the background"
	udhcpc -i wlan0 -b -S -t 5 -T 3 -A 10 -s /usr/share/udhcpc/default.script > /dev/null 2>&1
	# no rtc: the clock starts at 1970 and tls (apk) rejects every cert
	n=0
	until ntpd -n -q -p pool.ntp.org > /dev/null 2>&1; do
		n=$((n + 1))
		[ "$n" -ge 60 ] && { log "ntp: no time after 5 min"; return; }
		sleep 5
	done
	log "ntp: clock set, $(date)"
}

fb_test() {
	n=0
	while [ ! -c /dev/fb0 ] && [ "$n" -lt 10 ]; do
		n=$((n + 1))
		sleep 1
	done
	if [ ! -c /dev/fb0 ]; then
		log "framebuffer test requested but /dev/fb0 is missing"
	elif /usr/bin/fbtest > /dev/kmsg 2>&1; then
		log "framebuffer test pattern written"
	else
		log "framebuffer test pattern failed"
	fi
}

# screen + keypad setup shared by the tty1 shell and the ui session
screen_prep() {
	n=0
	while [ ! -c /dev/tty1 ] && [ "$n" -lt 10 ]; do
		n=$((n + 1))
		sleep 1
	done
	# e5 keypad layers (sym, fn-arrow, sticky ctrl/alt): tools/e5-kmap.py
	if [ -r /etc/$dev.kmap ]; then
		loadkmap < /etc/$dev.kmap && log "keymap /etc/$dev.kmap loaded"
	fi
	# e5: fn key picture + power key screen toggle (linux/initramfs/e5-keyd),
	# once per boot; it logs to the kernel log itself
	if [ "$dev" = e5 ] && command -v e5-keyd > /dev/null; then
		e5-keyd < /dev/null > /dev/null 2>&1 &
	fi
	# E5 sd rootfs: console font saved by `font set` (/etc/e5-font)
	if [ "$dev" = e5 ] && [ -x /usr/bin/font ] && [ -r /etc/e5-font ]; then
		font apply 2>&1 | to_kmsg font
	fi
	# E5: screen brightness saved by `brightness <n>` (/etc/e5-brightness)
	if [ "$dev" = e5 ] && [ -x /bin/brightness ] && [ -r /etc/e5-brightness ]; then
		brightness apply 2>&1 | to_kmsg brightness
	fi
	# E5: screen-off delay saved by `blank <minutes>|off` (/etc/e5-blank)
	if [ "$dev" = e5 ] && [ -x /bin/blank ] && [ -r /etc/e5-blank ]; then
		blank apply 2>&1 | to_kmsg blank
	fi
	# E5: one unblank so the backlight core ties the panel and the key
	# light (gazoo-pwm0) to fb0: the console blank (consoleblank=) turns
	# both off, any key turns them on
	[ "$dev" = e5 ] && echo 0 > /sys/class/graphics/fb0/blank 2>/dev/null
}

# shell on the phone's own screen (fbcon = tty1) + keypad. respawns on exit
screen_shell() {
	[ -n "$SCREEN_PREPPED" ] || screen_prep
	# E5 sd rootfs: through busybox login, which resets the SIGINT that
	# this background job leaves ignored (else ^C does nothing)
	e5sh=sh
	[ "$dev" = e5 ] && grep -q '^root:' /etc/passwd 2>/dev/null && e5sh="login -f root"
	log "shell on tty1 (screen + keypad)"
	while true; do
		clear > /dev/tty1
		# E5 simple install (still in the initramfs): what it is + helpers
		[ "$dev" = e5 ] && [ -z "$E6_ROOT" ] && [ -r /etc/e5-welcome ] &&
			cat /etc/e5-welcome > /dev/tty1
		# E5: fbcon is a linux console (colours in htop/nano), not a vt100
		if [ "$dev" = e5 ]; then
			TERM=linux setsid cttyhack $e5sh < /dev/tty1 > /dev/tty1 2>&1
		else
			setsid cttyhack sh < /dev/tty1 > /dev/tty1 2>&1
		fi
		sleep 1
	done
}

# every line of a program's output into the kernel log (klog.bin), tagged
to_kmsg() {
	while IFS= read -r l; do
		echo "$1: $l" > /dev/kmsg
	done
}

# JigokuMaster's e5-launcher userland as the phone's UI (cmdline
# e5.dir=<folder on the card>, e.g. e5linux-userland; github.com/JigokuMaster/
# e5-rapuyama-linux-userland). The folder is bind mounted on /sd, the whole
# card stays reachable on /card. Its system/session/start-session.sh starts
# e5-taskd and the launcher.
#   e6.rescuekey=<evdev code>  hold it: the task list (default 56 = the Menu
#   key, 0.5 s; the hold time is set in the list's last row)
# No folder on the card, Power > Exit in the menu or 5 quick crashes in a row:
# the tty1 shell, as before.
mount_e5dir() {
	# already bound (the session was started before)
	[ -f /sd/system/session/start-session.sh ] && return 0
	[ -d "/sd/$1" ] || mntsd > /dev/null 2>&1
	[ -f "/sd/$1/system/session/start-session.sh" ] || return 1
	mkdir -p /card
	mount -o bind /sd /card && mount -o bind "/sd/$1" /sd
}

ui_session() {
	# e5_wlan_files mounts the same card read-only in the background; a second
	# mount of that device with the other ro/rw state fails ("Can't mount, would
	# change RO state"). wait for it to finish (it unmounts again) before mntsd
	n=0
	while [ "$dev" = e5 ] && [ ! -e /tmp/.wlan_files_done ] && [ "$n" -lt 30 ]; do
		n=$((n + 1))
		sleep 1
	done
	if ! mount_e5dir "$1"; then
		log "ui: can't start from $1 on the card, tty1 shell instead"
		screen_shell
		return
	fi
	screen_prep
	SCREEN_PREPPED=1
	rk=$(sed -n 's/.*e6\.rescuekey=\([^ ]*\).*/\1/p' /proc/cmdline)
	log "ui session on tty1 ($1)"
	MENU_KEY=${rk:-56} sh /sd/system/session/start-session.sh 2>&1 | to_kmsg session
	log "ui session ended, shell on tty1"
	screen_shell
}

# weston with seatd, if it dies right away again with libseat noop
gui() {
	local n=0 t
	while ! ls /dev/dri/card* > /dev/null 2>&1 && [ "$n" -lt 20 ]; do
		n=$((n + 1))
		sleep 1
	done
	if ! ls /dev/dri/card* > /dev/null 2>&1; then
		log "no /dev/dri/card* after 20 s, no weston"
		return 1
	fi
	if grep -q 'e6.gui=yamashell' /proc/cmdline && [ -x /usr/bin/yamashell-session ]; then
		log "starting yamashell (VC composition)"
		t=$(cut -d. -f1 /proc/uptime)
		/usr/bin/yamashell-session 2>&1 | to_kmsg yamashell
		t=$(($(cut -d. -f1 /proc/uptime) - t))
		log "yamashell exited after $t s"
		log "yamashell stopped, starting weston"
	fi
	export XDG_RUNTIME_DIR=/run/user/0 SHELL=/bin/sh
	mkdir -p /run/user/0 /var/cache/fontconfig
	chmod 700 /run/user/0

	[ -S /run/seatd.sock ] || { seatd 2>&1 | to_kmsg seatd & }
	n=0
	while [ ! -S /run/seatd.sock ] && [ "$n" -lt 10 ]; do
		n=$((n + 1))
		sleep 1
	done
	for b in seatd noop; do
		log "starting weston (libseat $b)"
		t=$(cut -d. -f1 /proc/uptime)
		LIBSEAT_BACKEND=$b weston 2>&1 | to_kmsg weston
		t=$(($(cut -d. -f1 /proc/uptime) - t))
		log "weston (libseat $b) exited after $t s"
		# it ran for a while = it worked, a plain restart is fine
		[ "$t" -gt 30 ] && return 0
	done
	return 1
}

if grep -q e6.usbsh /proc/cmdline; then
	usb_shell &
	[ "$dev" = e5 ] && [ -x /bin/e5-dhcp ] && usb_net &
	[ "$dev" = e5 ] && { e5_wlan_files; : > /tmp/.wlan_files_done; e5_mobile_start; wlan_net; } &
	# after the test pattern, else the pattern lands on top of the shell.
	# e6.nogui on the cmdline = straight to the screen shell
	{
		grep -q e6.fbtest /proc/cmdline && fb_test
		if ! grep -q e6.nogui /proc/cmdline; then
			while gui; do
				sleep 1
			done
		fi
		e5dir=$(sed -n 's/.*e5\.dir=\([^ ]*\).*/\1/p' /proc/cmdline)
		if [ -n "$e5dir" ]; then
			ui_session "$e5dir"
		else
			screen_shell
		fi
	} &
	# stay pid 1. wait returns on a signal, so the traps above run right away
	while true; do
		sleep 3600 &
		wait $!
	done
fi

log "userspace up, reboot in 30 s"
sleep 30
log "rebooting"
reboot -f