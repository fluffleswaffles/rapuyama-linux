#!/usr/bin/env bash
# isolated armv6 userspace firmware runtime
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
TOP="$HERE/../.."
OUT="${1:?usage: build.sh <out directory>}"
SYSROOT="$TOP/work/sysroot-alpine"
"$TOP/linux/initramfs/sysroot.sh" "$SYSROOT"
mkdir -p "$OUT"
clang --target=armv6-alpine-linux-musleabihf -march=armv6kz -mfloat-abi=hard \
	-mfpu=vfp --sysroot="$SYSROOT" --ld-path=/usr/bin/arm-linux-gnu-ld \
	-static -O2 -Wall -Wextra -Werror -o "$OUT/rapuyama-isi-runtime" "$HERE/runtime.c" "$HERE/sim_runtime.c" "$HERE/kasumi_runtime.c" "$HERE/trace_runtime.c" "$HERE/os_timer_runtime.c" "$HERE/identity_runtime.c" "$HERE/swd_runtime.c" "$HERE/devlock_runtime.c" "$HERE/simlock_runtime.c" "$HERE/gprs_diag.c"
clang --target=armv6-alpine-linux-musleabihf -march=armv6kz -mfloat-abi=hard \
	-mfpu=vfp --sysroot="$SYSROOT" --ld-path=/usr/bin/arm-linux-gnu-ld \
	-static -O2 -Wall -Wextra -Werror -o "$OUT/modem-gprs" "$HERE/gprs.c"
clang --target=armv6-alpine-linux-musleabihf -march=armv6kz -mfloat-abi=hard \
	-mfpu=vfp --sysroot="$SYSROOT" --ld-path=/usr/bin/arm-linux-gnu-ld \
	-static -O2 -Wall -Wextra -Werror -o "$OUT/doorbells" "$HERE/doorbells.c"
clang --target=armv6-alpine-linux-musleabihf -march=armv6kz -mfloat-abi=hard \
	-mfpu=vfp --sysroot="$SYSROOT" --ld-path=/usr/bin/arm-linux-gnu-ld \
	-static -O2 -Wall -Wextra -Werror -o "$OUT/rapuyama-haptics" "$HERE/haptics.c"
for tool in ussd_client:modem-ussd call_client:modem-callctl uicc_client:modem-sim sms_client:sms-submit; do
	clang --target=armv6-alpine-linux-musleabihf -march=armv6kz -mfloat-abi=hard \
		-mfpu=vfp --sysroot="$SYSROOT" --ld-path=/usr/bin/arm-linux-gnu-ld \
		-static -O2 -Wall -Wextra -Werror -o "$OUT/${tool#*:}" "$HERE/${tool%:*}.c" "$HERE/isi_client.c" "$HERE/isi_text.c"
done

clang --target=armv6-alpine-linux-musleabihf -march=armv6kz -mfloat-abi=hard \
	-mfpu=vfp --sysroot="$SYSROOT" --ld-path=/usr/bin/arm-linux-gnu-ld \
	-static -O2 -Wall -Wextra -Werror -DSMS_LIBRARY -o "$OUT/phonet-client-repo" "$HERE/phonet_client.c" \
	"$HERE/sms_client.c" "$HERE/isi_client.c" "$HERE/isi_text.c"
clang --target=armv6-alpine-linux-musleabihf -march=armv6kz -mfloat-abi=hard \
	-mfpu=vfp --sysroot="$SYSROOT" --ld-path=/usr/bin/arm-linux-gnu-ld \
	-static -O2 -Wall -Wextra -Werror -o "$OUT/modem-watch" "$HERE/modem_watch.c" \
	"$HERE/isi_client.c" "$TOP/linux/yamashell/apps/common/calls.c"
