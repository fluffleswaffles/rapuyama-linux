#!/usr/bin/env bash
# wpa_supplicant without openssl
set -euo pipefail

HERE="$(cd "$(dirname "$0")" && pwd)"
TOP="$HERE/../.."
OUT="${1:?usage: build.sh <out dir>}"
SYSROOT="$(cd "$TOP/work/sysroot-alpine" && pwd)"
VER=2.11
SHA=912ea06f74e30a8e36fbb68064d6cdff218d8d591db0fc5d75dee6c81ac7fc0a
TAR="$TOP/work/dl/wpa_supplicant-$VER.tar.gz"

if ! echo "$SHA  $TAR" | sha256sum -c --quiet 2>/dev/null; then
	curl -sS -m 120 --retry 5 -fL -o "$TAR" "https://w1.fi/releases/wpa_supplicant-$VER.tar.gz"
	echo "$SHA  $TAR" | sha256sum -c --quiet
fi
mkdir -p "$OUT"
OUT="$(cd "$OUT" && pwd)"
B="$(mktemp -d)"
trap 'rm -rf "$B"' EXIT
tar -xzf "$TAR" -C "$B" --strip-components=1
cp "$HERE/wpa_supplicant.config" "$B/wpa_supplicant/.config"
F="--target=armv6-alpine-linux-musleabihf -march=armv6kz -mfloat-abi=hard -mfpu=vfp --sysroot=$SYSROOT"
make -s -C "$B/wpa_supplicant" -j"$(nproc)" CC="clang $F" PKG_CONFIG=true \
	EXTRA_CFLAGS="-O2 -ffunction-sections -fdata-sections -I$SYSROOT/usr/include/libnl3" \
	LDFLAGS="$F --ld-path=/usr/bin/arm-linux-gnu-ld -static-libgcc -Wl,--gc-sections" \
	wpa_supplicant wpa_cli wpa_passphrase
for f in wpa_supplicant wpa_cli wpa_passphrase; do install -m 755 "$B/wpa_supplicant/$f" "$OUT/$f"; done
