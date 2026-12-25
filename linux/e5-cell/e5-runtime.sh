#!/bin/sh
# E5 modem runtime + audio tone test, run ON THE PHONE (busybox sh), once per boot.
# Takes the steps of linux/initramfs/e5-mobile-boot.sh without the IMEI/registration/
# mobile-data parts. The files come from `make runtime-pack` (e5-runtime.tar) and are
# looked for next to this script.
#
#   e5-runtime.sh start     modem runtime: e5mem images, sim bridge, phonet0, e5rt, then the audio setup
#   e5-runtime.sh audio     only the audio setup (ACodec clock, loopback card, asound.conf, e5-audiod)
#   e5-runtime.sh volume +N|-N|set N|mute|unmute|show   change the volume (live and saved copy)
#   e5-runtime.sh status    what is loaded / running, last log lines
#   e5-runtime.sh probe     does the DSP audio server answer? (register + unregister an app)
#   e5-runtime.sh tone [e5pcm options]   test tone through the DSP ring (default -f 1000 -t 3 -v 30)
#   e5-runtime.sh stop      stop e5-audiod and e5rt (e5rt can NOT be started a second time: reboot first)
#
# env: DIR (where the files are, default: this script's folder)  RUN (default /run/e5-rt)
#      E5_IMEI_FILE (optional, 15 digits, default /sd/data/e5-imei, never printed; FAT32 has no file modes)  FORCE=1 (start after 90 s)
#      AUDIO_ADDR / AUDIO_SIZE (DSP ring, default 0x176c54 / 0xf000 = fw 071.003, clean boot)
#      AUDIO_SETTLE (seconds after the e5rt start before the ACodec clock is switched on, default 10)
#      AUDIO=0 (no audio setup in start)  ALSA_SHARE (alsa.conf tree + asound-e5.conf,
#      default /sd/system/share/alsa)  VOLUME_FILE (default /sd/data/audio-volume, LEVEL=0..100 MUTE=0|1;
#      the live copy is $RUN/audio-volume, /etc/e5-volume links to it)
#      the apps' own environment (SDL_AUDIODRIVER=alsa, ALSA_CONFIG_PATH=$ALSA_SHARE/alsa.conf) is set in start-session.sh
DIR=${DIR:-$(cd "$(dirname "$0")" && pwd)}
RUN=${RUN:-/run/e5-rt}
DBG=/sys/kernel/debug
IMG=$RUN/img
AUDIO_ADDR=${AUDIO_ADDR:-0x176c54}
AUDIO_SIZE=${AUDIO_SIZE:-0xf000}
IMAGES="10480000 1fd50000 1ffe0000 1fb60000 100ec000"
E5_IMEI_FILE=${E5_IMEI_FILE:-/sd/data/e5-imei}
AUDIO=${AUDIO:-1}
ALSA_SHARE=${ALSA_SHARE:-/sd/system/share/alsa}
VOLUME_FILE=${VOLUME_FILE:-/sd/data/audio-volume}
VOL_LIVE=$RUN/audio-volume

say() { echo "e5-runtime: $*"; }
die() { echo "e5-runtime: $*" >&2; exit 1; }
need() { [ -e "$DIR/$1" ] || die "$DIR/$1 missing (make runtime-pack)"; }
loaded() { [ -d "/sys/module/$1" ]; }
alive() { [ -s "$RUN/e5rt.pid" ] && kill -0 "$(cat "$RUN/e5rt.pid")" 2>/dev/null; }
upsec() { cut -d. -f1 /proc/uptime; }

do_start() {
	[ "$(id -u)" = 0 ] || die "run as root"
	mkdir -p "$RUN"
	[ -e "$RUN/started" ] && die "the runtime already ran in this boot (it cannot be started twice): reboot"
	if [ "$(upsec)" -gt 90 ] && [ -z "$FORCE" ]; then
		die "uptime $(upsec) s: the modem runtime must start within ~90 s of boot (reset 9 otherwise). Reboot, or FORCE=1"
	fi
	for f in e5rt pnping e5mem.ko rapuyama_sim.ko; do need $f; done
	touch "$RUN/started"

	mountpoint -q "$DBG" 2>/dev/null || mount -t debugfs debugfs "$DBG" || die "cannot mount debugfs"
	loaded e5mem || insmod "$DIR/e5mem.ko" || die "insmod e5mem.ko failed"
	mkdir -p "$IMG"
	for f in $IMAGES; do
		cat "$DBG/e5mem/$f" > "$IMG/$f.bin" || die "image $f unreadable"
	done
	say "images taken at uptime $(upsec) s"
	loaded rapuyama_sim || insmod "$DIR/rapuyama_sim.ko" || die "insmod rapuyama_sim.ko failed"
	ip link set phonet0 up || die "no phonet0 (kernel without PHONET/RAPUYAMA_ISI?)"
	[ -e /dev/rapuyama-mdi ] && [ -e /dev/rapuyama-isi ] && [ -e /dev/rapuyama-sim ] ||
		die "missing /dev/rapuyama-{mdi,isi,sim} (devtmpfs? dts nodes mdi/sim?)"

	imei=
	if [ -s "$E5_IMEI_FILE" ]; then
		imei="E5RT_IMEI_FILE=$E5_IMEI_FILE"
	else
		say "no IMEI in $E5_IMEI_FILE: the identity reader has none (only needed for registration, as far as known)"
	fi
	# own session + nice -10: from init's session the DSP waited > 1 s at boot (reset 9)
	# shellcheck disable=SC2086
	setsid nice -n -10 env -i PATH="$PATH" E5RT_QUIET=1 $imei \
		E5RT_SIM_DEVICE=/dev/rapuyama-sim E5RT_OS_CLOCK=1 \
		"$DIR/e5rt" "$IMG" --mdi /dev/rapuyama-mdi --backend /dev/rapuyama-isi --seconds 0 \
		>> "$RUN/e5rt.log" 2>&1 &
	echo $! > "$RUN/e5rt.pid"
	upsec > "$RUN/e5rt.up"
	say "e5rt started (pid $(cat "$RUN/e5rt.pid"), log $RUN/e5rt.log)"
	sleep 5
	alive || { tail -n 8 "$RUN/e5rt.log"; die "e5rt died within 5 s"; }
	# the same ping the boot step uses: any reply = the modem side answers on Phonet
	say "modem ping (resource 0x0a):"
	"$DIR/pnping" --send 0a e000 3
	alive || { tail -n 8 "$RUN/e5rt.log"; die "e5rt died (reset 9?): reboot and try again"; }
	say "runtime up. next: $0 probe"
	[ "$AUDIO" = 0 ] || do_audio
}

# the ACodec clock: the modem audio path needs it held on (rapuyama-acodec-clock.ko, AUDIO=1 kernel build)
load_acodec() {
	loaded rapuyama_acodec_clock && return 0
	if [ -e "$DIR/rapuyama-acodec-clock.ko" ]; then
		insmod "$DIR/rapuyama-acodec-clock.ko" || say "warning: ACodec clock module failed to load"
	else
		say "warning: no rapuyama-acodec-clock.ko in $DIR (kernel built without AUDIO=1?)"
	fi
}

# does the DSP audio server (resource 0x0b) answer? registers an app and unregisters it again
audio_server_answers() {
	out=$("$DIR/pnping" --send 0b 000100 3 2>/dev/null) || return 1
	app=$(echo "$out" | sed -n 's/^res 0b: 42 01 \([0-9a-f][0-9a-f]\) 00.*/\1/p' | head -n 1)
	[ -n "$app" ] && [ "$app" != 00 ] || return 1
	"$DIR/pnping" --send 0b "04${app}00" 3 > /dev/null 2>&1
	return 0
}

# the ACodec clock must not go on while the DSP is still starting (noisy sound): wait until e5rt has run
# AUDIO_SETTLE seconds AND the audio server answers. Counted from the e5rt start (e5rt.up), so a run
# long after the boot does not wait at all. Gives up after 60 s and goes on with a warning.
AUDIO_SETTLE=${AUDIO_SETTLE:-10}
wait_dsp() {
	t0=$(cat "$RUN/e5rt.up" 2>/dev/null); end=$(( $(upsec) + 60 ))
	while :; do
		alive || die "e5rt died while waiting for the DSP (see $RUN/e5rt.log)"
		now=$(upsec)
		if [ -z "$t0" ] || [ $((now - t0)) -ge "$AUDIO_SETTLE" ]; then
			audio_server_answers && return 0
		fi
		[ "$now" -ge "$end" ] && { say "warning: DSP audio server did not answer in 60 s, going on"; return 1; }
		sleep 1
	done
}

has_loopback() { grep -q Loopback /proc/asound/cards 2>/dev/null; }

audiod_alive() { [ -s "$RUN/audiod.pid" ] && kill -0 "$(cat "$RUN/audiod.pid")" 2>/dev/null; }

# audio for the apps: clock, loopback card, /etc/asound.conf, volume file, e5-audiod
do_audio() {
	alive || die "e5rt is not running: $0 start"
	[ -x "$DIR/e5-audiod" ] || { say "no e5-audiod in $DIR: no audio setup (make runtime-pack AUDIO=1 AUDIO_DIR=...)"; return 0; }
	audiod_alive && { say "e5-audiod already running (pid $(cat "$RUN/audiod.pid"))"; return 0; }
	mkdir -p "$RUN"
	wait_dsp
	sleep 5
	load_acodec
	# the kernel has the sound core and snd-aloop built in (AUDIO_BUILTIN=1): the card is there from boot
	has_loopback || die "no Loopback sound card: kernel without CONFIG_SND_ALOOP=y (make AUDIO=1 AUDIO_BUILTIN=1)"
	if [ -e "$ALSA_SHARE/asound-e5.conf" ]; then
		cp "$ALSA_SHARE/asound-e5.conf" /etc/asound.conf
	else
		say "warning: no $ALSA_SHARE/asound-e5.conf: /etc/asound.conf not installed (apps need -D hw:Loopback,0,0 then)"
	fi
	# the live volume file is in RAM (e5-audiod notices a change by its modification time, and FAT32
	# only has 2 s of resolution: quick changes would be missed); the card keeps the saved copy
	mkdir -p "$(dirname "$VOLUME_FILE")"
	[ -e "$VOLUME_FILE" ] || printf 'LEVEL=60\nMUTE=0\n' > "$VOLUME_FILE"
	cp "$VOLUME_FILE" "$VOL_LIVE"
	ln -sf "$VOL_LIVE" /etc/e5-volume
	setsid "$DIR/e5-audiod" -a "$AUDIO_ADDR" -s "$AUDIO_SIZE" >> "$RUN/audiod.log" 2>&1 &
	echo $! > "$RUN/audiod.pid"
	sleep 1
	audiod_alive || { tail -n 8 "$RUN/audiod.log"; die "e5-audiod died (log $RUN/audiod.log)"; }
	say "audio up: e5-audiod pid $(cat "$RUN/audiod.pid"), log $RUN/audiod.log, volume file $VOLUME_FILE"
}

do_status() {
	for m in e5mem rapuyama_sim rapuyama_acodec_clock; do
		loaded $m && echo "module $m: loaded" || echo "module $m: not loaded"
	done
	has_loopback && echo "sound card Loopback: present" || echo "sound card Loopback: missing"
	if audiod_alive; then echo "e5-audiod: running (pid $(cat "$RUN/audiod.pid"))"; else echo "e5-audiod: not running"; fi
	ls /dev/rapuyama-* 2>/dev/null
	ip link show phonet0 2>/dev/null | head -n 2
	if alive; then echo "e5rt: running (pid $(cat "$RUN/e5rt.pid"), uptime $(upsec) s)"; else echo "e5rt: not running"; fi
	[ -f "$RUN/e5rt.log" ] && { echo "--- last lines of $RUN/e5rt.log"; tail -n 8 "$RUN/e5rt.log"; }
}

do_probe() {
	alive || die "e5rt is not running: $0 start"
	out=$("$DIR/pnping" --send 0b 000100 3)
	echo "$out"
	app=$(echo "$out" | sed -n 's/^res 0b: 42 01 \([0-9a-f][0-9a-f]\) 00.*/\1/p' | head -n 1)
	if [ -z "$app" ] || [ "$app" = 00 ]; then
		die "no registration reply from the audio server (resource 0x0b): no answer = this path does not work yet"
	fi
	say "audio server answered, app id $app: unregistering"
	"$DIR/pnping" --send 0b "04${app}00" 3
}

do_tone() {
	alive || die "e5rt is not running: $0 start"
	need e5pcm
	wait_dsp
	load_acodec
	[ $# -gt 0 ] || set -- -f 1000 -t 3 -v 30
	say "e5pcm -a $AUDIO_ADDR -s $AUDIO_SIZE $*"
	"$DIR/e5pcm" -a "$AUDIO_ADDR" -s "$AUDIO_SIZE" "$@"
	rc=$?
	alive || say "WARNING: e5rt is no longer running (see $RUN/e5rt.log): the DSP reset"
	return $rc
}

# e5-runtime.sh volume +N | -N | set N | mute | unmute | show   (what a volume key or a settings slider calls)
do_volume() {
	[ -e "$VOL_LIVE" ] || die "audio is not set up: $0 audio"
	level=$(sed -n 's/^LEVEL=//p' "$VOL_LIVE" | head -n 1); mute=$(sed -n 's/^MUTE=//p' "$VOL_LIVE" | head -n 1)
	level=${level:-60}; mute=${mute:-0}
	case "${1:-show}" in
	+*|-*) level=$((level + $1)) ;;
	set) level=${2:?level 0..100} ;;
	mute) mute=1 ;;
	unmute) mute=0 ;;
	show) echo "LEVEL=$level MUTE=$mute"; return 0 ;;
	*) die "volume: +N | -N | set N | mute | unmute | show" ;;
	esac
	[ "$level" -lt 0 ] && level=0
	[ "$level" -gt 100 ] && level=100
	printf 'LEVEL=%s\nMUTE=%s\n' "$level" "$mute" > "$VOL_LIVE.tmp" && mv "$VOL_LIVE.tmp" "$VOL_LIVE"
	cp "$VOL_LIVE" "$VOLUME_FILE" 2>/dev/null	# the saved copy on the card
	echo "LEVEL=$level MUTE=$mute"
}

do_stop() {
	if audiod_alive; then
		kill "$(cat "$RUN/audiod.pid")" && say "e5-audiod stopped"
	fi
	alive || { say "e5rt is not running"; return 0; }
	kill "$(cat "$RUN/e5rt.pid")" && say "e5rt stopped. It cannot be started again in this boot: reboot."
}

case "${1:-}" in
start) do_start ;;
audio) do_audio ;;
volume) shift; do_volume "$@" ;;
status) do_status ;;
probe) do_probe ;;
tone) shift; do_tone "$@" ;;
stop) do_stop ;;
*) sed -n '2,21p' "$0"; exit 2 ;;
esac
