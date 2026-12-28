#!/usr/bin/env bash
# everything for the E6 in one go: userspace, the alpine rootfs, kernel + modules, dtbs, and the CFW
# flash set when work/e6cfw is there. out/<date>-build_<n>/ gets only what goes on the phone,
# intermediates stay in work/megabuild
set -euo pipefail
TOP="$(cd "$(dirname "$0")" && pwd)"
cd "$TOP"
C="$TOP/work/megabuild"
BLOBS="${BLOBS:-$TOP/work/blobs}"
KERN_BIN="${KERN_BIN:-$TOP/work/ghidra/kern/kern.bin}"
VCFS="${VCFS:-$TOP/work/vcfs/vc/fs}"
BUSYBOX="${BUSYBOX:-$TOP/work/dl/busybox-armv5l}"
KSRC="$TOP/linux/kernel/linux"
die(){ echo "megabuild: $*" >&2; exit 1; }

# sim_bridge is baack babyyy
[ "$(arm-linux-gnu-gcc -dumpversion | cut -d. -f1)" = 16 ] || die "arm-linux-gnu-gcc 16 is needed (sim_bridge.ko, work/blobs/README)"
for f in "$BLOBS"/{sim_bridge.ko,audio_clock.ko,phonet-client} "$BLOBS"/22.11/{vmlinux,Image,BUILD.json} "$KERN_BIN" "$BUSYBOX"; do
	[ -f "$f" ] || die "missing $f"
done
[ -d "$VCFS" ] || die "missing $VCFS"

n=1
for d in out/*-build_*; do
	v=${d##*-build_}
	case "$v" in ''|*[!0-9]*) continue;; esac
	[ "$v" -lt "$n" ] || n=$((v + 1))
done
VERSION="$(date +%Y%m%d)-build_$n"
OUT="$TOP/out/$VERSION"
mkdir -p "$OUT"
echo "== $VERSION"

echo "== userspace"
U="$C/userspace"
rm -rf "$U"
mkdir -p "$U"
linux/isi-runtime/build.sh "$U/modem"
linux/vc-khrn/build.sh "$U/vc-khrn"
linux/yamashell/build.sh "$U/yamashell"
linux/charging/build.sh "$U/charging"
linux/wlan/build.sh "$U/wlan"
CC=(clang --target=armv6-alpine-linux-musleabihf -march=armv6kz -mfloat-abi=hard -mfpu=vfp
	--sysroot="$TOP/work/sysroot-alpine" --ld-path=/usr/bin/arm-linux-gnu-ld -static-libgcc -O2 -Wall -Wextra -Werror)
"${CC[@]}" linux/isi-runtime/audio.c linux/yamashell/level.c linux/yamashell/config.c linux/yamashell/config-dir.c -o "$U/modem/modem-pcm" -lasound -lm
"${CC[@]}" linux/bluetooth/audio.c -I"$TOP/work/sysroot-alpine/usr/include/elogind" -o "$U/modem/bt-audio" -lsbc -lelogind
"${CC[@]}" linux/isi-runtime/play.c -o "$U/modem/modem-play" -lasound -lvorbisfile -lvorbis -logg -lm
arm-linux-gnu-gcc -march=armv6k -marm -static -nostdlib -o "$U/init" linux/initramfs/init.S
find "$U" -type f | while read -r f; do
	[ "$(head -c4 "$f" | od -An -tx1 | tr -d ' ')" != 7f454c46 ] || arm-linux-gnu-strip --strip-unneeded "$f"
done
python3 tools/vc_extract.py "$KERN_BIN" "$C/vcfw"

echo "== rootfs"
linux/initramfs/alpine.sh "$C/rootfs-alpine"
M="$C/modules"
rm -rf "$M"
mkdir -p "$M"
for m in vc-camera snd-aloop sim_bridge sim_bridge-blob; do : > "$M/$m.ko"; done
cp "$BLOBS/audio_clock.ko" "$M/"
printf 'rapuyama-linux %s (%s)\n' "$VERSION" "$(git describe --always --dirty 2>/dev/null || echo unknown)" > "$C/rapuyama-release"
WLAN=(crc7:lib wlcore:drivers/net/wireless/ti/wlcore wlcore_spi:drivers/net/wireless/ti/wlcore wl12xx:drivers/net/wireless/ti/wl12xx)
BT=(btbcm:drivers/bluetooth hci_uart:drivers/bluetooth hci_nokia:drivers/bluetooth rapuyama_uart:drivers/tty/serial
	rfcomm:net/bluetooth/rfcomm bnep:net/bluetooth/bnep hidp:net/bluetooth/hidp uhid:drivers/hid uinput:drivers/input/misc
	af_alg:crypto algif_hash:crypto algif_skcipher:crypto)
for m in "${WLAN[@]}" "${BT[@]}"; do : > "$M/${m%%:*}.ko"; done
L="$C/initramfs.list"
declare -A seen
dir(){
	local p=$1
	[ "$p" != / ] && [ -z "${seen[$p]:-}" ] || return 0
	dir "$(dirname "$p")"
	seen[$p]=1
	echo "dir $p ${2:-755} 0 0"
}
file(){ dir "$(dirname "$1")"; echo "file $1 $2 ${3:-755} 0 0"; }
link(){ dir "$(dirname "$1")"; echo "slink $1 $2 777 0 0"; }
{
	dir /dev
	echo "nod /dev/console 600 0 0 c 5 1"
	dir /proc; dir /sys; dir /tmp 1777
	file /bin/busybox "$BUSYBOX"
	link /bin/sh busybox
	file /init linux/initramfs/init.sh
	file /sbin/init "$U/init"
	file /bin/e6sh linux/initramfs/e6sh.sh
	file /etc/passwd linux/initramfs/passwd 644
	file /etc/group linux/initramfs/group 644
	file /etc/fonts/local.conf linux/initramfs/fonts-local.conf 644
	file /etc/alacritty/alacritty.toml linux/initramfs/alacritty.toml 644
	file /etc/e6-check.sh linux/initramfs/e6-check.sh
	file /etc/asound.conf linux/isi-runtime/asound.conf 644
	file /etc/rapuyama-release "$C/rapuyama-release" 644
	[ ! -f "$BLOBS/rapuyama-charge.cal" ] || file /etc/rapuyama-charge.cal "$BLOBS/rapuyama-charge.cal" 600
	file /usr/share/X11/xkb/symbols/e6 linux/initramfs/xkb-e6 644
	for f in vc-loader-a vc-loader-b vc-main; do
		file "/lib/firmware/vc/$f.bin" "$C/vcfw/$f.bin" 644
		file "/lib/firmware/vc/$f.trl" "$C/vcfw/$f.trl" 644
	done
	(cd "$VCFS" && find . -type f | sort) | while read -r f; do file "/lib/firmware/vc/fs/${f#./}" "$VCFS/${f#./}" 644; done
	file /usr/lib/libvcgl.so "$U/vc-khrn/libvcgl.so"
	link /usr/lib/libEGL.so.1 libvcgl.so
	link /usr/lib/libGLESv2.so.2 libvcgl.so
	file /usr/bin/rapuyama-charge "$U/charging/rapuyama-charge"
	file /usr/bin/rapuyama-charge-calibrate linux/charging/calibrate.sh
	file /usr/lib/libryui.so.1 "$U/yamashell/lib/libryui.so.1"
	for f in "$U"/yamashell/yamashell*; do file "/usr/bin/$(basename "$f")" "$f"; done
	file /usr/bin/yamashell-session linux/yamashell/session.sh
	(cd linux/yamashell/assets && find . -type f ! -name README.md ! -name .gitkeep ! -name '*.py' | sort) | while read -r f; do
		file "/usr/share/yamashell/${f#./}" "linux/yamashell/assets/${f#./}" 644
	done
	for f in linux/yamashell/sounds/*; do file "/usr/share/yamashell/sounds/$(basename "$f")" "$f" 644; done
	for f in "$U"/yamashell/locale/*/LC_MESSAGES/yamashell.mo; do [ ! -e "$f" ] || file "/usr/share/locale/${f#"$U"/yamashell/locale/}" "$f" 644; done
	for f in linux/isi-runtime/phone/*; do file "/usr/bin/$(basename "$f")" "$f"; done
	for f in modem-ussd modem-callctl modem-sim rapuyama-haptics modem-play; do file "/usr/bin/$f" "$U/modem/$f"; done
	file /usr/bin/wlan linux/wlan/wlan
	file /usr/bin/bt linux/bluetooth/bt
	file /usr/libexec/bt-audio "$U/modem/bt-audio"
	file /etc/bluetooth/bus.conf linux/bluetooth/bus.conf 644
	file /usr/share/dbus-1/services/org.bluez.obex.service linux/bluetooth/org.bluez.obex.service 644
	file /usr/libexec/rapuyama-wlan/wlan-event linux/wlan/wlan-event
	for f in wpa_supplicant wpa_cli wpa_passphrase; do file "/usr/libexec/rapuyama-wlan/$f" "$U/wlan/$f"; done
	R=/usr/libexec/rapuyama-modem
	file $R/runtime "$U/modem/rapuyama-isi-runtime"
	for f in modem-gprs modem-pcm modem-watch doorbells sms-submit phonet-client-repo; do file "$R/$f" "$U/modem/$f"; done
	file $R/modem-probe linux/isi-runtime/modem-probe
	file $R/phonet-client "$BLOBS/phonet-client"
	file $R/phonet-test "$BLOBS/phonet-client"
	for m in sim_bridge sim_bridge-blob audio_clock snd-aloop; do file "$R/$m.ko" "$M/$m.ko" 644; done
	file /usr/lib/modules/vc-camera.ko "$M/vc-camera.ko" 644
	for m in "${WLAN[@]}" "${BT[@]}"; do file "/usr/lib/modules/${m%%:*}.ko" "$M/${m%%:*}.ko" 644; done
	file /usr/share/rapuyama-modem/apns.tsv linux/isi-runtime/apns.tsv 644
} | sed "s# linux/# $TOP/linux/#" > "$L"

echo "== kernel"
K="$C/kernel-build"
mkdir -p "$K"
cp linux/kernel/e6.config "$K/.config"
"$KSRC/scripts/config" --file "$K/.config" --set-str INITRAMFS_SOURCE "$C/rootfs-alpine $L" \
	--set-val INITRAMFS_ROOT_UID "$(id -u)" --set-val INITRAMFS_ROOT_GID "$(id -g)"
kmake(){ make -C "$KSRC" O="$K" ARCH=arm CROSS_COMPILE=arm-linux-gnu- XZ=xz -j"$(nproc)" "$@"; }
kmake olddefconfig
kmake Image modules scripts_dtc
arm-linux-gnu-strip --strip-debug -o "$M/vc-camera.ko" "$K/drivers/soc/rapuyama/vc-camera.ko"
arm-linux-gnu-strip --strip-debug -o "$M/snd-aloop.ko" "$K/sound/drivers/snd-aloop.ko"
arm-linux-gnu-strip --strip-debug -o "$M/sim_bridge.ko" "$K/drivers/soc/rapuyama/sim_bridge.ko"
for m in "${WLAN[@]}" "${BT[@]}"; do arm-linux-gnu-strip --strip-debug -o "$M/${m%%:*}.ko" "$K/${m#*:}/${m%%:*}.ko"; done
python3 - "$BLOBS" "$K" "$M" <<'PY'
# sim_bridge.ko calls __rapuyama_cbus_read by address: point it at this kernel's copy, which must be
# the 22.11 code apart from call targets. audio_clock.ko only needs the release and its imports
import json, struct, subprocess, sys
from pathlib import Path
blobs, build, mods = map(Path, sys.argv[1:])
def symbols(elf):
	t = {}
	for l in subprocess.check_output(["arm-linux-gnu-nm", "-S", str(elf)], text=True).splitlines():
		p = l.split()
		if len(p) >= 3:
			t[p[-1]] = (int(p[0], 16), int(p[1], 16) if len(p) == 4 else 0)
	return t
def target(word, at):
	d = word & 0xffffff
	return at + 8 + (d - 0x1000000 if d & 0x800000 else d) * 4
old, new = symbols(blobs / "22.11/vmlinux"), symbols(build / "vmlinux")
oa, size = old["__rapuyama_cbus_read"]
na, nsize = new["__rapuyama_cbus_read"]
assert int(json.loads((blobs / "22.11/BUILD.json").read_text())["sim_bridge"]["new_address"], 16) == oa
assert size == nsize, ("__rapuyama_cbus_read size changed", size, nsize)
oc = (blobs / "22.11/Image").read_bytes()[oa - old["_text"][0]:][:size]
nc = (build / "arch/arm/boot/Image").read_bytes()[na - new["_text"][0]:][:size]
names = {v[0]: k for k, v in old.items()}
for off in range(0, size, 4):
	a, b = struct.unpack_from("<I", oc, off)[0], struct.unpack_from("<I", nc, off)[0]
	if a != b:
		assert a >> 24 == b >> 24 == 0xeb, ("CBUS code differs, not only calls", off)
		assert new[names[target(a, oa + off)]][0] == target(b, na + off), ("CBUS callee changed", off)
m = (blobs / "sim_bridge.ko").read_bytes()
assert m.count(struct.pack("<I", oa)) == 3 and m.count(oc[:32]) == 1, "sim_bridge.ko is not the 22.11 module"
p = m.replace(oc[:32], nc[:32]).replace(struct.pack("<I", oa), struct.pack("<I", na))
assert len(p) == len(m)
(mods / "sim_bridge-blob.ko").write_bytes(p)
release = (build / "include/config/kernel.release").read_text().strip()
exports = {l.split("\t")[1] for l in (build / "Module.symvers").read_text().splitlines() if "\t" in l}
for ko in ("audio_clock.ko", "snd-aloop.ko", "vc-camera.ko", "sim_bridge.ko", "crc7.ko", "wlcore.ko", "wlcore_spi.ko", "wl12xx.ko"):
	magic = subprocess.check_output(["modinfo", "-F", "vermagic", str(mods / ko)], text=True).split()[0]
	assert magic == release, (ko, magic, release)
missing = [l.split()[-1] for l in subprocess.check_output(["arm-linux-gnu-nm", "-u", str(mods / "audio_clock.ko")], text=True).splitlines()
	if l.split()[-1] not in exports]
assert not missing, ("audio_clock.ko imports what this kernel does not export", missing)
print("sim_bridge-blob.ko moved to %#x, modules match %s" % (na, release))
PY
cbus(){ arm-linux-gnu-nm "$K/vmlinux" | awk '$3 == "__rapuyama_cbus_read" {print $1}'; }
first=$(cbus)
kmake Image
[ "$(cbus)" = "$first" ] || die "the rootfs moved __rapuyama_cbus_read; sim_bridge-blob.ko would call the wrong code"
python3 - "$K" <<'PY'
import subprocess, sys
from pathlib import Path
k = Path(sys.argv[1])
s = {l.split()[2]: int(l.split()[0], 16) for l in subprocess.check_output(["arm-linux-gnu-nm", str(k / "vmlinux")], text=True).splitlines() if len(l.split()) == 3}
size = (k / "arch/arm/boot/Image").stat().st_size
assert size + 0x8000 <= 0x1ff0000, "Image overlaps the e6bfix DTB"
assert s["_end"] - s["_text"] + 0x8000 <= 0x1ff0000, "kernel BSS overlaps the e6bfix DTB"
# the initramfs grows into padding, the kernel behind it moves in steps of 1 MB
steps = (0x1ff0000 - 0x8000 - s["_end"] + s["_text"]) >> 20 << 20
print("room left in the Image: %d KB" % ((s["__init_end"] - s["__initramfs_size"] - 4 + steps) // 1024))
PY
cp "$K/arch/arm/boot/Image" "$OUT/Image"

echo "== dtbs"
# e6.dtb: shallow idle (the daily one); e6-mdi.dtb: without it. both with the charger's em-control
for v in e6:e6-vc-565-gpu-dma-mdi-idle e6-mdi:e6-vc-565-gpu-dma-mdi; do
	dtb="$OUT/${v%%:*}.dtb"
	"$K/scripts/dtc/dtc" -I dts -O dtb -i linux/boot -o "$dtb" "linux/boot/${v#*:}.dts"
	node=/soc/i2c@20032500/charger@6b
	fdtput "$dtb" "$node" nokia,em-control
	fdtput -t i "$dtb" "$node" nokia,em-stat-gpios "$(fdtget -t u "$dtb" /soc/gpio@20031900 phandle)" 4 0
	fdtput -t s "$dtb" /chosen bootargs "$(fdtget -t s "$dtb" /chosen bootargs) videocore.camera_probe=1 e6.time=0000000000 e6.tz=+00000 e6.wlanmac=000000000000"
done

if [ -d work/e6cfw ]; then
	echo "== cfw"
	rm -rf "work/e6cfw/out/$VERSION"
	bash work/e6cfw/build.sh "$VERSION"
	cp -a "work/e6cfw/out/$VERSION" "$OUT/cfw"
	cp work/e6cfw/build/e6bfix-root/out/e6bfix.sis "$OUT/"
	rm -rf "$C/e6cfw-module-$VERSION" "$C/e6cfw-module-$VERSION.zip"
	python3 work/e6cfw/tools/mkmodule.py "$VERSION" "$C/e6cfw-module-$VERSION"
	cp "$C/e6cfw-module-$VERSION.zip" "$OUT/"
fi

cat > "$OUT/BUILD.json" <<JSON
{
  "version": "$VERSION",
  "project": "$(git rev-parse HEAD)$(git diff --quiet || echo -dirty)",
  "kernel": "$(git -C "$KSRC" rev-parse HEAD)$(git -C "$KSRC" diff --quiet || echo -dirty)",
  "yamashell": "$(git -C linux/yamashell rev-parse HEAD)$(git -C linux/yamashell diff --quiet || echo -dirty)",
  "compiler": "$(arm-linux-gnu-gcc --version | head -1)",
  "binaries without source": "work/blobs: audio_clock.ko, phonet-client; sim_bridge-blob.ko (moved, fallback)"
}
JSON
(cd "$OUT" && find . -type f ! -name SHA256SUMS | sort | xargs sha256sum > SHA256SUMS)
echo "== done: $OUT"
ls -l "$OUT"
