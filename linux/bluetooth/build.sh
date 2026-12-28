#!/usr/bin/env bash
set -euo pipefail

HERE="$(cd "$(dirname "$0")" && pwd)"
TOP="$HERE/../.."
OUT="${1:?usage: build.sh <usr/lib of the rootfs>}"
SYSROOT="$(cd "$TOP/work/sysroot-alpine" && pwd)"
VER=3.0.20
SHA=e73de92f5a6ce84c1b00306446b290a2b08cdf0a80988eca0a2c9d5c3510b4c2
TAR="$TOP/work/dl/libical-$VER.tar.gz"

if ! echo "$SHA  $TAR" | sha256sum -c --quiet 2>/dev/null; then
	curl -sS -m 120 --retry 5 -fL -o "$TAR" "https://github.com/libical/libical/releases/download/v$VER/libical-$VER.tar.gz"
	echo "$SHA  $TAR" | sha256sum -c --quiet
fi
B="$(mktemp -d)"
trap 'rm -rf "$B"' EXIT
tar -xzf "$TAR" -C "$B" --strip-components=1
printf '#include <stdlib.h>\n#include <string.h>\n' > "$B/config.h"
cd "$B/src/libicalvcal"
clang --target=armv6-alpine-linux-musleabihf -march=armv6kz -mfloat-abi=hard -mfpu=vfp --sysroot="$SYSROOT" \
	--ld-path=/usr/bin/arm-linux-gnu-ld -static-libgcc -O2 -DHAVE_CONFIG_H -Werror=implicit-function-declaration -s -fPIC -shared -Wl,-soname,libicalvcal.so.3 -Wl,-z,defs \
	-I"$B" -I. vobject.c vcc.c vcaltmp.c -o "$B/lib.so"
rm -f "$OUT"/libicalvcal.so.3*
install -m 755 "$B/lib.so" "$OUT/libicalvcal.so.3"
