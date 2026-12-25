# Nokia E5-00 kernel + dtb + initramfs (busybox + Alpine userspace).
# this Makefile is based on build-e5.sh by Kapina
#
#   make help            what can be built and which variables exist
#   make                 kernel Image + e5.dtb in $(KOUT)
#   make rootfs          only the Alpine userspace tree
#   make initramfs-list  only $(KOUT)/initramfs.list
#   make vars            what this Makefile decided (compiler, paths, ...)
#
# Nothing is hard-wired: every setting below is `?=`, so it can come from the
# command line (make CROSS_COMPILE=arm-none-eabi-), the environment, or an
# untracked local.mk next to this file. local.mk is read first, so plain
# `VAR = value` in it wins. Lists have a *_EXTRA twin so you add instead of
# copying the default.
#
# Variants (each one changes the kernel, so give it its own KOUT):
#   SLIM=1   (default) the slim kernel, see below
#   KMS=1    DRM/KMS display instead of the E5 fbdev
#   CELL=1   the cellular kernel of build-e5.sh: modem, Phonet, ISI, the SIM bridge
#            module, e5-cell.dts and e5-3g.dtb. Default 0 = the wifi-only kernel
#   AUDIO=1  (with CELL=1) also the ACodec clock module (rapuyama-acodec-clock.ko)
#
# Cellular runtime (userspace of the modem, built with the same cross gcc, static):
#   make runtime        e5rt pnping e5gprs regpeek simprobe + e5mem.ko  -> $(KOUT)/runtime
#   make audio          e5pcm (test tone)     needs AUDIO_DIR=<dir with the audio sources, see below>
#   make audiod         e5-audiod (ALSA loopback -> DSP ring, with the audio tap) + e5-tapdump (records the tap)
#   make runtime-pack   $(KOUT)/e5-runtime.tar: all of the above + the modules + e5-runtime.sh

SHELL       := /bin/bash
.SHELLFLAGS := -eu -o pipefail -c
.DELETE_ON_ERROR:
.DEFAULT_GOAL := all
# no implicit rules: make must never "rebuild" a source file or a ready made
# binary (the committed init, your busybox) from something next to it
MAKEFLAGS += -r
.SUFFIXES:

HERE := $(patsubst %/,%,$(dir $(abspath $(lastword $(MAKEFILE_LIST)))))
TOP  ?= $(abspath $(HERE)/../..)

-include $(HERE)/local.mk

CELL ?= 0

# ---------------------------------------------------------------- locations
KSRC   ?= $(HERE)/linux
KOUT   ?= $(HERE)/build-e5
BOOT   ?= $(TOP)/linux/boot
INITD  ?= $(TOP)/linux/initramfs
TOOLS  ?= $(TOP)/tools
WORK   ?= $(TOP)/work
DL     ?= $(WORK)/dl
DTS    ?= $(BOOT)/$(if $(filter 1,$(CELL)),e5-cell,e5).dts
UI_DTS ?= $(BOOT)/e5-ui.dts
KCONFIG_BASE ?= $(HERE)/e6.config
OUT    := $(abspath $(KOUT))

# ---------------------------------------------------------------- toolchain
# Any ARM Linux/EABI gcc builds this kernel (the kernel needs no libc). Taken
# from the command line if given, else the first prefix found in PATH.
ifeq ($(origin CROSS_COMPILE),undefined)
CROSS_COMPILE := $(firstword $(foreach p,arm-linux-gnu- arm-linux-gnueabi- arm-none-eabi- arm-linux-gnueabihf-,$(if $(shell command -v $(p)gcc 2>/dev/null),$(p))))
endif
DTC     ?= dtc
PYTHON  ?= python3
CURL    ?= curl -sS -m 120 -fL
JOBS    ?= $(shell nproc 2>/dev/null || echo 1)
KMAKE_FLAGS ?=

KMAKE = $(MAKE) -C $(KSRC) O=$(OUT) ARCH=arm CROSS_COMPILE=$(CROSS_COMPILE) \
        $(if $(findstring -j,$(MAKEFLAGS)),,-j$(JOBS)) $(KMAKE_FLAGS)

# ------------------------------------------------------------------- kernel
# Applied on top of KCONFIG_BASE with scripts/config (names are used exactly
# as written, so mixed-case ones like FONT_8x8 work). Add yours to *_EXTRA, or
# raw scripts/config arguments (--set-val HZ 250, -m FOO ...) to KCFG_RAW.
KCFG_DISABLE ?= DRM SOUND RAPUYAMA_MODEM FB_RAPUYAMA FB_SIMPLE \
                USB_G_SERIAL USB_ETH BRCMUTIL BRCMFMAC ZD1211RW
KCFG_ENABLE  ?= FB FB_DEVICE FB_RAPUYAMA_E5 FRAMEBUFFER_CONSOLE FONTS \
                FONT_8x8 FONT_8x16 FONT_MINI_4x6 FONT_6x8 FONT_6x10 FONT_6x11 \
                FONT_7x14 FONT_10x18 \
                INPUT_KEYBOARD KEYBOARD_RAPUYAMA_E5 \
                USB_CDC_COMPOSITE \
                WLAN WLAN_VENDOR_TI WL1251 WL1251_SPI SPI_RAPUYAMA_E5 \
                BACKLIGHT_CLASS_DEVICE BACKLIGHT_RAPUYAMA_E5 \
                DMADEVICES RAPUYAMA_GDMA
KCFG_DISABLE_EXTRA ?=
KCFG_ENABLE_EXTRA  ?=
KCFG_RAW ?=

# ---- slim kernel (build-e5.sh slim(): e6.config is a raspberry pi based, multi-platform
# config; drop what the E5 can't use, keep/add what the goals need). SLIM=0 = the full
# e6.config (what the images before the slim one were built from). The disable list is
# applied before the enable lists, so anything in KCFG_ENABLE_EXTRA wins over it
SLIM ?= 1
SLIM_DISABLE ?= \
	ARCH_MULTI_V7 ARCH_BCM ARCH_BCM2835 RASPBERRYPI_FIRMWARE BCM2835_MBOX MAILBOX \
	BCM_VIDEOCORE BCM2835_VCHIQ VCHIQ_CDEV CMA DMA_CMA \
	INPUT_TOUCHSCREEN KEYBOARD_RAPUYAMA KEYBOARD_GPIO_POLLED LEDS_E6_KEYBOARD NEW_LEDS \
	I2C_BCM2835 I2C_BRCMSTB SPI_BCM2835 SPI_BCM2835AUX MMC_BCM2835 MMC_SDHCI MMC_SDHCI_IPROC \
	PWM_BCM2835 PINCTRL_BCM2835 GPIO_RASPBERRYPI_EXP BCM2711_THERMAL BCM2835_THERMAL THERMAL HWMON \
	SERIAL_8250 SERIAL_AMBA_PL011 PWRSEQ_EMMC \
	USB HID SCSI ETHERNET PHYLIB SERIO INPUT_MOUSE KEYBOARD_ATKBD BT MEDIA_SUPPORT \
	WLAN_VENDOR_ATMEL WLAN_VENDOR_MEDIATEK \
	NFS_FS NFSD IP_PNP EXT2_FS RD_BZIP2 RD_LZMA RD_XZ RD_LZO RD_LZ4 RD_ZSTD \
	KGDB KPROBES PROFILING PERF_EVENTS CPU_FREQ \
	KALLSYMS_ALL DYNAMIC_DEBUG SLUB_DEBUG SCHED_DEBUG IO_URING KEXEC IPV6_SIT GPIO_SYSFS \
	CGROUP_FREEZER CGROUP_DEVICE CGROUP_CPUACCT CGROUP_PERF \
	ZSWAP MEMCG ZRAM_WRITEBACK ZRAM_TRACK_ENTRY_ACTIME ZRAM_BACKEND_LZ4 ZRAM_BACKEND_ZSTD \
	CRYPTO_LZ4 CRYPTO_ZSTD BTRFS_FS ZRAM_DEF_COMP_LZ4
# tailscale (tun + policy routing), a firewall (nftables, ct mark for tailscale's
# connmark rules), ext4 root, zram (lzo-rle) swap, loop, mglru, psi
SLIM_ENABLE ?= \
	TUN IP_ADVANCED_ROUTER IP_MULTIPLE_TABLES IPV6_MULTIPLE_TABLES \
	NETFILTER NF_CONNTRACK NF_NAT NF_TABLES NF_TABLES_INET NF_TABLES_IPV4 NF_TABLES_IPV6 \
	NFT_CT NFT_NAT NFT_MASQ NFT_REJECT NFT_LIMIT NFT_LOG NF_CONNTRACK_MARK \
	EXT4_FS BLK_DEV_LOOP LRU_GEN PSI ZRAM_BACKEND_LZO ZRAM_DEF_COMP_LZORLE
# smaller log buffer (128 KB; the ramcon RAM log stays)
SLIM_RAW ?= --set-val LOG_BUF_SHIFT 17
SLIM_D := $(if $(filter 1,$(SLIM)),$(SLIM_DISABLE))
SLIM_E := $(if $(filter 1,$(SLIM)),$(SLIM_ENABLE))
SLIM_R := $(if $(filter 1,$(SLIM)),$(SLIM_RAW))

# ---- KMS / DRM display. KMS=1 keeps DRM (the default config switches it off) and builds
# the DRM/KMS driver instead of the E5 fbdev (both drive the same RFBI panel, so only one).
# KMS_DRIVER = the Kconfig name(s) of his KMS driver, without CONFIG_ (find them with
#   grep -rn -i -B1 -A6 'rapuyama\|e5' linux/drivers/gpu/drm/Kconfig linux/drivers/gpu/drm/*/Kconfig
# ). It has no default because I don't know the name; the build warns if it is empty and
# warns for every requested option that is not set after olddefconfig. A driver that needs
# cma: make KMS=1 KMS_DRIVER=... KCFG_ENABLE_EXTRA="CMA DMA_CMA". Use the dtb that goes
# with the driver: make KMS=1 DTS=$(BOOT)/<his kms dts>
KMS ?= 0
KMS_ENABLE ?= DRM RAPUYAMA_E5_DISPLAY DRM_KMS_HELPER DRM_FBDEV_EMULATION
KMS_DRIVER ?= DRM
KMS_DISABLE ?= FB_RAPUYAMA_E5
ifeq ($(KMS),1)
_KD := $(filter-out $(KMS_ENABLE),$(KCFG_DISABLE)) $(KMS_DISABLE)
_KE := $(filter-out $(KMS_DISABLE),$(KCFG_ENABLE)) $(KMS_ENABLE) $(KMS_DRIVER)
ifeq ($(strip $(KMS_DRIVER)),)
$(warning KMS=1 but KMS_DRIVER is empty: DRM is on, but no KMS driver is selected)
endif
else
_KD := $(KCFG_DISABLE)
_KE := $(KCFG_ENABLE)
endif
# ---- cellular kernel (build-e5.sh without E5_NOCELL). CELL=1: the firmware VAs
# 0xc6000000..0xcbffffff must be user addresses (VMSPLIT_3G25), Phonet + the
# rapuyama_isi packet endpoint + the MDI ring driver, and the sim bridge as a module
# (reload it while developing). The modem stays idle unless e5rt opens it. Also builds
# the modules (rapuyama_sim.ko) and e5-3g.dtb (= e5.dtb + e5.mobile=1 on the bootargs,
# for the 3GLinuxE5 loader). DTS defaults to e5-cell.dts with CELL=1
CELL_DISABLE ?= VMSPLIT_3G
CELL_ENABLE  ?= VMSPLIT_3G25 PHONET RAPUYAMA_ISI SOC_RAPUYAMA_MDI
CELL_MODULE  ?= RAPUYAMA_SIM_BRIDGE
AUDIO ?= 0
# AUDIO=1: the sound core + the loopback card (snd-aloop, the ALSA side apps play to) as modules.
# ACODEC_SRC = path of acodec-clock.c (from the e72 tree): the clock module is then built out of
# tree (like e5mem.ko, no kernel source edit) and packed by runtime-pack. Without ACODEC_SRC the
# kernel's own RAPUYAMA_ACODEC_CLOCK symbol is asked for (only exists if the tree has the driver)
ACODEC_SRC ?= $(HERE)/audio/acodec-clock.c 
AUDIO_MODULE ?= $(if $(filter 1,$(AUDIO_BUILTIN)),,SOUND SND SND_ALOOP) $(if $(strip $(ACODEC_SRC)),,RAPUYAMA_ACODEC_CLOCK)
# AUDIO_BUILTIN=1: sound core + snd-aloop built into the kernel (=y): the loopback card exists from
# boot, no insmod chain. Costs a little kernel size that can never be freed
AUDIO_BUILTIN ?= 1
AUDIO_BUILTIN_E ?= SOUND SND SND_ALOOP
CELL_D := $(if $(filter 1,$(CELL)),$(CELL_DISABLE))
CELL_E := $(if $(filter 1,$(CELL)),$(CELL_ENABLE) $(if $(and $(filter 1,$(AUDIO)),$(filter 1,$(AUDIO_BUILTIN))),$(AUDIO_BUILTIN_E)))
CELL_M := $(if $(filter 1,$(CELL)),$(CELL_MODULE) $(if $(filter 1,$(AUDIO)),$(AUDIO_MODULE)))
FDTPUT ?= fdtput
FDTGET ?= fdtget

# dir with ti-connectivity/wl1251-{fw,nvs}.bin, built into the Image when both
# exist (not in the repo). Without: the kernel boots, wlan is bound later by
# init.sh with the files the loader copied out of the phone's rom
E5_WLAN_FW ?= $(HOME)/e5/wlan/fw
WLAN_FW_FILES = ti-connectivity/wl1251-fw.bin ti-connectivity/wl1251-nvs.bin
ifneq ($(wildcard $(E5_WLAN_FW)/ti-connectivity/wl1251-nvs.bin),)
KCFG_FW = --set-str EXTRA_FIRMWARE "$(WLAN_FW_FILES)" --set-str EXTRA_FIRMWARE_DIR "$(E5_WLAN_FW)"
endif

KCFG_ARGS = --keep-case \
	$(addprefix -d ,$(_KD) $(SLIM_D) $(CELL_D) $(KCFG_DISABLE_EXTRA)) \
	$(addprefix -e ,$(_KE) $(SLIM_E) $(CELL_E) $(KCFG_ENABLE_EXTRA)) \
	$(addprefix -m ,$(CELL_M)) \
	$(KCFG_FW) $(SLIM_R) --set-str INITRAMFS_SOURCE "$(INITRAMFS_LIST)" $(KCFG_RAW)

# ------------------------------------------------------- cellular runtime (e5-cell)
# plain static binaries with the cross gcc (the upstream script uses clang + an alpine
# sysroot; the sources need nothing clang specific). Needs a libc for the target:
#   $(CROSS_COMPILE)gcc -print-file-name=libc.a   must print a path, not just "libc.a"
E5CELL     ?= $(TOP)/linux/e5-cell
RT_OUT     ?= $(OUT)/runtime
RT_CC      ?= $(CROSS_COMPILE)gcc
RT_CFLAGS  ?= -static -marm -march=armv6kz -O2 -Wall -Wextra -pthread
# fw 071.003 (your phone): FW071DIR = the directory with e5_fw071003.h and e5_fw071003_check.h made by
# e5-fw-gen071.py; the sim/ sources must be the 071-mode copies. Unset = the E5 fw 101.003 build.
FW071DIR   ?= $(E5CELL)/gen071
ifneq ($(FW071DIR),)
RT_CFLAGS  += -DE5_FW071003 -I $(FW071DIR)
endif
RT_PROGS   ?= pnping e5gprs regpeek simprobe
RT_SIM_SRC ?= $(addprefix $(E5CELL)/sim/,e5rt-sim.c sim_runtime.c os_timer_runtime.c \
              identity_runtime.c kasumi_runtime.c e72rr.c)
RT_SCRIPT  ?= $(E5CELL)/e5-runtime.sh
# the audio test programs live outside the repo for now (e72-linux/audio): point AUDIO_DIR at it
AUDIO_DIR  ?= $(HERE)/audio
RT_PACK    := $(RT_OUT)/pack

# ---------------------------------------------------------------- userspace
BUSYBOX     ?= $(DL)/busybox-armv5l
# official static build, runs on the arm1176 (check the URL if it moved)
BUSYBOX_URL ?= https://busybox.net/downloads/binaries/1.31.0-defconfig-multiarch-musl/busybox-armv5l

ALPINE_MIRROR ?= https://dl-cdn.alpinelinux.org/alpine
ALPINE_REL    ?= v3.24
ALPINE_ARCH   ?= armhf
# arch of the apk-tools-static that runs on THIS pc (x86_64, aarch64, ...)
HOST_ARCH     ?= $(patsubst armv7l,armv7,$(patsubst i%86,x86,$(shell uname -m)))
# set APK=/path/to/apk to use your own instead of downloading apk.static
APK_STATIC    := $(DL)/alpine/apkt/sbin/apk.static
APK           ?= $(APK_STATIC)
# --usermode lets apk run unprivileged by unsharing a user namespace; a
# container (podman, docker) often forbids that, and as root it is not needed.
#   APK_USERMODE=auto  (default) --usermode only when not running as root
#   APK_USERMODE=yes   always      APK_USERMODE=no   never
# APK_FLAGS replaces the base flags, APK_FLAGS_EXTRA adds to them
APK_USERMODE  ?= auto
ifeq ($(APK_USERMODE),auto)
override APK_USERMODE := $(if $(filter 0,$(shell id -u)),no,yes)
endif
APK_FLAGS     ?= $(if $(filter yes,$(APK_USERMODE)),--usermode) --no-scripts --allow-untrusted --timeout 60
APK_FLAGS_EXTRA ?=
APK_ALL_FLAGS = $(APK_FLAGS) $(APK_FLAGS_EXTRA)
# OFFLINE=1: no network for apk: it works from its cache in $(DL)/cache (filled by an
# earlier online run) and does not refresh the index. Not part of the rootfs stamp, so
# switching it never forces a rebuild. (apk.static itself is only fetched if missing.)
OFFLINE       ?= 0
APK_NET       = $(if $(filter 1,$(OFFLINE)),--no-network)
APK_UPDATE    = $(if $(filter 1,$(OFFLINE)),,-U)

ROOTFS        ?= $(WORK)/rootfs-e5-simple
# alpine's busybox is in the apk db but its files stay out of the initramfs
# (see ROOTFS_DIRS): `apk add` must never replace our static /bin/busybox
ALPINE_PKGS   ?= musl wpa_supplicant iw apk-tools alpine-keys \
                 ca-certificates-bundle busybox busybox-binsh
# prune the tree to what these programs load (tools/prune_rootfs.py), or `no`
PRUNE         ?= yes
PRUNE_PY      ?= $(TOOLS)/prune_rootfs.py
PRUNE_ROOTS   ?= sbin/wpa_supplicant sbin/wpa_passphrase usr/sbin/iw sbin/apk \
                 lib/ld-musl-$(ALPINE_ARCH).so.1
# what of the tree goes into the initramfs (relative to ROOTFS) and what is
# skipped inside it (not /bin, /etc/busybox*, usr/share/udhcpc: busybox's)
ROOTFS_DIRS   ?= lib usr sbin etc/apk etc/ssl
ROOTFS_SKIP   ?= usr/share/udhcpc

# e5-keyd (fn key picture, power key screen toggle): a static armv6 musl
# binary built with clang against a small Alpine sysroot. auto = only if clang
# is installed; 0 = leave it out (init.sh starts it only if it exists)
KEYD       ?= auto
ifeq ($(KEYD),auto)
override KEYD := $(if $(shell command -v clang 2>/dev/null),1,0)
endif
KEYD_DIR   ?= $(INITD)/e5-keyd
KEYD_BIN   ?= $(OUT)/e5-keyd/e5-keyd
KEYD_TEST  ?= 1
HOST_CC    ?= clang
KEYD_CC    ?= clang
KEYD_LD    ?= $(or $(shell command -v $(CROSS_COMPILE)ld 2>/dev/null),$(shell command -v ld.lld 2>/dev/null))
SYSROOT    ?= $(WORK)/sysroot-alpine
SYSROOT_PKGS ?= musl-dev linux-headers libgcc gcc

# the initramfs: dirs, then files as  dest|source|mode  (no spaces in paths).
# Add yours with the *_EXTRA twins, or append a ready made list fragment
# (gen_init_cpio syntax) with INITRAMFS_APPEND=/path/to/list
KMAP ?= $(INITD)/e5.kmap
XKB  ?= $(INITD)/e5.xkb
INIT_SH ?= $(INITD)/init.sh
INIT_BIN ?= $(INITD)/init
INITRAMFS_DIRS ?= /dev|755 /bin|755 /sbin|755 /proc|755 /sys|755 /tmp|1777 /etc|755
INITRAMFS_DIRS_EXTRA ?=
INITRAMFS_FILES ?= \
	/bin/busybox|$(BUSYBOX)|755 \
	/init|$(INIT_SH)|755 \
	/sbin/init|$(INIT_BIN)|755 \
	/bin/e6sh|$(INITD)/e6sh.sh|755 \
	/etc/e5.kmap|$(KMAP)|644 \
	/etc/e5.xkb|$(XKB)|644 \
	/bin/keyscan|$(INITD)/keyscan.sh|755 \
	/bin/e5-dhcp|$(INITD)/e5-dhcp.sh|755 \
	/bin/brightness|$(INITD)/e5-brightness.sh|755 \
	/bin/blank|$(INITD)/e5-blank.sh|755 \
	/etc/sdtools.sh|$(INITD)/sdtools.sh|644 \
	/etc/e5-welcome|$(INITD)/e5-welcome|644

# after the rootfs part (these live in directories that come with it)
INITRAMFS_FILES_ROOTFS ?= \
	/usr/bin/wifi|$(INITD)/e5-wifi.sh|755 \
	/usr/share/udhcpc/default.script|$(INITD)/e5-dhcp.sh|755
INITRAMFS_FILES_EXTRA ?=
INITRAMFS_APPEND ?=

# ------------------------------------------------------------------ derived
INITRAMFS_LIST := $(OUT)/initramfs.list
ifeq ($(PRUNE),yes)
ROOTFS_READY := $(ROOTFS).pruned
else
ROOTFS_READY := $(ROOTFS).done
endif
ifeq ($(KEYD),1)
KEYD_FILES := /bin/e5-keyd|$(KEYD_BIN)|755
endif

# initramfs list lines as quoted shell words (for printf '%s\n'), from dest|src|mode
split     = $(subst |, ,$(1))
dir_word  = 'dir $(word 1,$(call split,$(1))) $(word 2,$(call split,$(1))) 0 0'
file_word = 'file $(word 1,$(call split,$(1))) $(word 2,$(call split,$(1))) $(word 3,$(call split,$(1))) 0 0'
srcs_of   = $(foreach f,$(1),$(word 2,$(call split,$(f))))

ALL_FILES    := $(INITRAMFS_FILES) $(KEYD_FILES) $(INITRAMFS_FILES_EXTRA)
LIST_INPUTS  := $(call srcs_of,$(ALL_FILES) $(INITRAMFS_FILES_ROOTFS)) $(INITRAMFS_APPEND)

# --------------------------------------------------------------- small tools
# `$(call retry,cmd)`: the cdn drops connections now and then
retry = ok=; for i in 1 2 3 4 5 6; do if $(1); then ok=1; break; fi; sleep 3; done; [ -n "$$ok" ]
fetch = $(CURL) -o "$(2)" "$(1)"
# rewrite $@ only when its content changed, so it can be a prerequisite
q = $(subst ','\'',$(1))
vstamp = mkdir -p $(@D); printf '%s\n' '$(call q,$(1))' | cmp -s - $@ || printf '%s\n' '$(call q,$(1))' > $@
need_cross = @[ -n "$(CROSS_COMPILE)" ] && command -v $(CROSS_COMPILE)gcc >/dev/null || { \
	echo "no ARM cross compiler: install one or run  make CROSS_COMPILE=<prefix>-" >&2; exit 1; }

.PHONY: all kernel dtb dtb-3g modules rootfs keyd initramfs-list busybox config menuconfig \
        runtime tapdump audio audiod runtime-pack \
        clean clean-rootfs clean-sysroot distclean help vars FORCE
FORCE:

all: kernel dtb dtb-ui $(if $(filter 1,$(CELL)),modules dtb-3g)
	@ls -la $(OUT)/arch/arm/boot/Image $(OUT)/e5.dtb $(OUT)/e5-ui.dtb $(if $(filter 1,$(CELL)),$(OUT)/e5-3g.dtb)

# ------------------------------------------------------------------- kernel
$(OUT)/.kcfg.args: FORCE
	@$(call vstamp,$(KCFG_ARGS))

$(OUT)/.config: $(KCONFIG_BASE) $(OUT)/.kcfg.args
	$(need_cross)
	mkdir -p $(OUT)
	cp $(KCONFIG_BASE) $@
	$(KSRC)/scripts/config --file $@ $(KCFG_ARGS)
	$(KMAKE) olddefconfig
	@for o in $(_KE) $(SLIM_E) $(CELL_E) $(KCFG_ENABLE_EXTRA); do \
		grep -q "^CONFIG_$$o=[ym]" $@ || echo "warning: CONFIG_$$o is not set after olddefconfig (unknown name or a missing dependency)"; \
	done

	@for o in $(CELL_M); do \
		grep -q "^CONFIG_$$o=m" $@ || echo "warning: CONFIG_$$o is not =m after olddefconfig (unknown name or a missing dependency)"; \
	done

config:
	@rm -f $(OUT)/.config
	@$(MAKE) --no-print-directory $(OUT)/.config

menuconfig: $(OUT)/.config
	$(KMAKE) menuconfig

kernel: $(OUT)/.config $(INITRAMFS_LIST)
	$(need_cross)
	$(KMAKE) Image

dtb: $(OUT)/e5.dtb
$(OUT)/e5.dtb: $(DTS)
	mkdir -p $(@D)
	$(DTC) -I dts -O dtb -o $@ $<

dtb-ui: $(OUT)/e5-ui.dtb
$(OUT)/e5-ui.dtb: $(UI_DTS)
	mkdir -p $(@D)
	$(DTC) -I dts -O dtb -o $@ $<

# only the modules of the cellular kernel (rapuyama_sim.ko)
modules: kernel
	$(KMAKE) modules
	@ls -la $(OUT)/drivers/misc/rapuyama_sim.ko 2>/dev/null || true

# e5-3g.dtb = e5.dtb + e5.mobile=1 on the bootargs (3GLinuxE5 boots only); needs fdtput/fdtget
dtb-3g: $(OUT)/e5-3g.dtb
$(OUT)/e5-3g.dtb: $(OUT)/e5.dtb
	@[ "$(CELL)" = 1 ] || echo "warning: dtb-3g without CELL=1: $(DTS) has no cellular nodes" >&2
	cp $< $@
	$(FDTPUT) -t s $@ /chosen bootargs "$$($(FDTGET) -t s $< /chosen bootargs) e5.mobile=1"
	@ls -la $@

# ----------------------------------------------------------------- initramfs
# the asm /sbin/init fallback, built with the same cross compiler (only when
# INIT_BIN is the default; point it at a ready made binary to skip this)
ifeq ($(INIT_BIN),$(OUT)/init)
$(INIT_BIN): $(INITD)/init.S
	$(need_cross)
	mkdir -p $(@D)
	$(CROSS_COMPILE)gcc -march=armv6k -marm -static -nostdlib -o $@ $<
endif

# fetched only when BUSYBOX does not exist yet
busybox: $(BUSYBOX)
$(BUSYBOX):
	mkdir -p $(@D)
	$(call retry,$(call fetch,$(BUSYBOX_URL),$@))
	chmod +x $@

initramfs-list: $(INITRAMFS_LIST)
$(INITRAMFS_LIST): $(ROOTFS_READY) $(LIST_INPUTS) $(MAKEFILE_LIST) \
                   $(if $(filter 1,$(KEYD)),$(KEYD_BIN)) \
                   $(OUT)/.initramfs.args
	mkdir -p $(@D)
	printf '%s\n' $(foreach d,$(INITRAMFS_DIRS) $(INITRAMFS_DIRS_EXTRA),$(call dir_word,$(d))) \
		'nod /dev/console 600 0 0 c 5 1' 'slink /bin/sh busybox 777 0 0' \
		$(foreach f,$(ALL_FILES),$(call file_word,$(f))) > $@
	cd $(ROOTFS) && find $(ROOTFS_DIRS) $(foreach s,$(ROOTFS_SKIP),-path $(s) -prune -o) \
		-printf '%p\t%y\t%m\t%l\n' | LC_ALL=C sort | awk -F'\t' -v W='$(ROOTFS)' ' \
		$$1 == "sbin" { next } \
		$$2 == "l" { print "slink /" $$1 " " $$4 " 777 0 0"; next } \
		$$2 == "d" { print "dir /" $$1 " " $$3 " 0 0"; next } \
		{ print "file /" $$1 " " W "/" $$1 " " $$3 " 0 0" }' >> $@
	printf '%s\n' $(foreach s,$(ROOTFS_SKIP),'dir /$(s) 755 0 0') \
		$(foreach f,$(INITRAMFS_FILES_ROOTFS),$(call file_word,$(f))) >> $@
	if [ -n '$(INITRAMFS_APPEND)' ]; then cat '$(INITRAMFS_APPEND)' >> $@; fi
	sed -i '/^$$/d' $@
	@echo "$@: $$(wc -l < $@) entries"

$(OUT)/.initramfs.args: FORCE
	@$(call vstamp,$(INITRAMFS_DIRS) $(INITRAMFS_DIRS_EXTRA) $(ALL_FILES) $(INITRAMFS_FILES_ROOTFS) $(ROOTFS_DIRS) $(ROOTFS_SKIP) $(INITRAMFS_APPEND))

# ---------------------------------------------------------- alpine userspace
rootfs: $(ROOTFS_READY)

ifeq ($(APK),$(APK_STATIC))
APK_DEP := $(APK_STATIC)
endif
$(APK_STATIC):
	mkdir -p $(DL)/alpine/apkt
	ad=$(DL)/alpine; \
	$(call retry,$(call fetch,$(ALPINE_MIRROR)/$(ALPINE_REL)/main/$(HOST_ARCH)/APKINDEX.tar.gz,$$ad/idx.tar.gz)); \
	v=$$(tar -xzOf $$ad/idx.tar.gz APKINDEX | awk -v RS= '/\nP:apk-tools-static\n/' | sed -n 's/^V://p'); \
	[ -n "$$v" ] || { echo "apk-tools-static not in the index" >&2; exit 1; }; \
	$(call retry,$(call fetch,$(ALPINE_MIRROR)/$(ALPINE_REL)/main/$(HOST_ARCH)/apk-tools-static-$$v.apk,$$ad/apk-tools-static.apk)); \
	tar -xzf $$ad/apk-tools-static.apk -C $$ad/apkt 2>/dev/null || true; \
	[ -x $@ ] || { echo "no $@ in the apk-tools-static package" >&2; exit 1; }

$(ROOTFS).args: FORCE
	@$(call vstamp,$(ALPINE_MIRROR) $(ALPINE_REL) $(ALPINE_ARCH) $(ALPINE_PKGS) $(APK_ALL_FLAGS))

# stamps live next to the dir, not in it (all of the dir goes into the initramfs)
$(ROOTFS).done: $(APK_DEP) $(ROOTFS).args
	rm -rf $(ROOTFS) $@ $(ROOTFS).pruned
	mkdir -p $(ROOTFS)/etc/apk $(DL)/cache
	printf '%s/%s/main\n%s/%s/community\n' '$(ALPINE_MIRROR)' '$(ALPINE_REL)' \
		'$(ALPINE_MIRROR)' '$(ALPINE_REL)' > $(ROOTFS)/etc/apk/repositories
	$(call retry,$(APK) --root $(ROOTFS) --arch $(ALPINE_ARCH) --initdb $(APK_ALL_FLAGS) $(APK_NET) \
		--cache-dir $(DL)/cache $(APK_UPDATE) add $(ALPINE_PKGS) > $(DL)/apk.log 2>&1) \
		|| { tail $(DL)/apk.log; exit 1; }
	touch $@

$(ROOTFS).pruned: $(ROOTFS).done $(PRUNE_PY)
	$(PYTHON) $(PRUNE_PY) $(ROOTFS) $(PRUNE_ROOTS)
	touch $@

# ------------------------------------------------------------------- e5-keyd
$(SYSROOT).done: $(APK_DEP)
	rm -rf $(SYSROOT) $@
	mkdir -p $(SYSROOT)/etc/apk $(DL)/cache
	printf '%s/%s/main\n%s/%s/community\n' '$(ALPINE_MIRROR)' '$(ALPINE_REL)' \
		'$(ALPINE_MIRROR)' '$(ALPINE_REL)' > $(SYSROOT)/etc/apk/repositories
	$(call retry,$(APK) --root $(SYSROOT) --arch $(ALPINE_ARCH) --initdb $(APK_ALL_FLAGS) $(APK_NET) \
		--cache-dir $(DL)/cache $(APK_UPDATE) add $(SYSROOT_PKGS) > $(DL)/apk-sysroot.log 2>&1) \
		|| { tail $(DL)/apk-sysroot.log; exit 1; }
	touch $@

keyd: $(KEYD_BIN)
$(KEYD_BIN): $(wildcard $(KEYD_DIR)/*.c $(KEYD_DIR)/*.h) $(SYSROOT).done
	@[ -n "$(KEYD_LD)" ] || { echo "e5-keyd: no ARM linker: $(CROSS_COMPILE)ld and ld.lld not found, set KEYD_LD=/path/to/ld" >&2; exit 1; }
	mkdir -p $(@D)
ifeq ($(KEYD_TEST),1)
	$(HOST_CC) -std=gnu11 -O1 -Wall -Wextra -Werror -fsanitize=address,undefined \
		-o $(@D)/test_core $(KEYD_DIR)/core.c $(KEYD_DIR)/test_core.c
	$(@D)/test_core
endif
	$(KEYD_CC) -o $@ $(KEYD_DIR)/main.c $(KEYD_DIR)/core.c

# ------------------------------------------------------------ cellular runtime
runtime: $(RT_OUT)/e5rt $(addprefix $(RT_OUT)/,$(RT_PROGS)) $(RT_OUT)/e5mem.ko $(if $(strip $(ACODEC_SRC)),$(RT_OUT)/rapuyama-acodec-clock.ko)
	@ls -la $(RT_OUT)

# e5rt = the sim runtime (what registers and carries data on the phone)
$(RT_OUT)/e5rt: $(RT_SIM_SRC) $(wildcard $(E5CELL)/sim/*.h) $(if $(FW071DIR),$(wildcard $(FW071DIR)/*.h))
	$(need_cross)
	mkdir -p $(@D)
	$(RT_CC) $(RT_CFLAGS) -I $(E5CELL)/sim -o $@ $(RT_SIM_SRC)

$(addprefix $(RT_OUT)/,$(RT_PROGS)): $(RT_OUT)/%: $(E5CELL)/%.c
	$(need_cross)
	mkdir -p $(@D)
	$(RT_CC) $(RT_CFLAGS) -o $@ $<

# e5mem.ko: read-only debugfs view of the preserved ISASW/DSP memory. Built against
# this kernel's tree ($(OUT)), so it needs the kernel configured (kernel is order-only:
# built first if missing, never forces a rebuild of the module)
$(RT_OUT)/e5mem.ko: $(E5CELL)/e5mem/e5mem.c $(E5CELL)/e5mem/Kbuild | kernel
	$(need_cross)
	mkdir -p $(RT_OUT)/e5mem-build
	cp $(E5CELL)/e5mem/e5mem.c $(E5CELL)/e5mem/Kbuild $(RT_OUT)/e5mem-build/
	$(KMAKE) modules_prepare
	$(KMAKE) M=$(RT_OUT)/e5mem-build KBUILD_MODPOST_WARN=1 modules
	cp $(RT_OUT)/e5mem-build/e5mem.ko $@

# rapuyama-acodec-clock.ko, out of tree from ACODEC_SRC (the e72 acodec-clock.c, unchanged). Needs
# the kernel built with the cgc clock provider; the dts node is optional (see the file header)
$(RT_OUT)/rapuyama-acodec-clock.ko: $(ACODEC_SRC) | kernel
	$(need_cross)
	mkdir -p $(RT_OUT)/acodec-build
	cp $(ACODEC_SRC) $(RT_OUT)/acodec-build/rapuyama-acodec-clock.c
	echo 'obj-m += rapuyama-acodec-clock.o' > $(RT_OUT)/acodec-build/Kbuild
	$(KMAKE) modules_prepare
	$(KMAKE) M=$(RT_OUT)/acodec-build KBUILD_MODPOST_WARN=1 modules
	cp $(RT_OUT)/acodec-build/rapuyama-acodec-clock.ko $@

# audio programs. AUDIO_DIR holds: e72pcm.c e72-audiod.c e72-tapdump.c dsppcm.c dsppcm.h audiotap.c
# audiotap.h (the file names are the e72 tree's, the programs built from them are called e5-*)
PCM_BIN     := $(RT_OUT)/e5pcm
AUDIOD_BIN  := $(RT_OUT)/e5-audiod
TAPDUMP_BIN := $(RT_OUT)/e5-tapdump
AUDIO_BINS  := $(PCM_BIN) $(AUDIOD_BIN) $(TAPDUMP_BIN)
ifneq ($(strip $(AUDIO_DIR)),)

# e5pcm: test tone through the DSP ring (-lm for the sine)
audio: $(PCM_BIN)
$(PCM_BIN): $(AUDIO_DIR)/e72pcm.c $(AUDIO_DIR)/dsppcm.c $(AUDIO_DIR)/dsppcm.h
	$(need_cross)
	mkdir -p $(@D)
	$(RT_CC) $(RT_CFLAGS) -I $(AUDIO_DIR) -o $@ $(AUDIO_DIR)/e72pcm.c $(AUDIO_DIR)/dsppcm.c -lm

# e5-tapdump: records what e5-audiod's tap carries into a WAV file (no kernel headers needed)
tapdump: $(TAPDUMP_BIN)
$(TAPDUMP_BIN): $(AUDIO_DIR)/e72-tapdump.c $(AUDIO_DIR)/audiotap.h
	$(need_cross)
	mkdir -p $(@D)
	$(RT_CC) $(RT_CFLAGS) -I $(AUDIO_DIR) -o $@ $(AUDIO_DIR)/e72-tapdump.c

# e5-audiod: the ALSA bridge daemon (the loopback card -> the DSP ring, plus the tap). It uses
# <sound/asound.h>, which a cross toolchain usually lacks: the kernel's own headers are installed once
# (-idirafter, so the libc's headers keep priority). `make audiod` builds it together with e5-tapdump
audiod: $(AUDIOD_BIN) $(TAPDUMP_BIN)
$(AUDIOD_BIN): $(AUDIO_DIR)/e72-audiod.c $(AUDIO_DIR)/audiotap.c $(AUDIO_DIR)/audiotap.h \
               $(AUDIO_DIR)/dsppcm.c $(AUDIO_DIR)/dsppcm.h | kernel
	$(need_cross)
	mkdir -p $(@D)
	$(KMAKE) headers_install INSTALL_HDR_PATH=$(RT_OUT)/khdr >/dev/null
	$(RT_CC) $(RT_CFLAGS) -idirafter $(RT_OUT)/khdr/include -I $(AUDIO_DIR) -o $@ \
		$(AUDIO_DIR)/e72-audiod.c $(AUDIO_DIR)/audiotap.c $(AUDIO_DIR)/dsppcm.c
else
audio audiod tapdump:
	@echo "set AUDIO_DIR=<dir with e72pcm.c e72-audiod.c e72-tapdump.c dsppcm.c/.h audiotap.c/.h>" >&2; exit 1
endif

# one tar for the phone: tar xf e5-runtime.tar -C /usr/libexec/e5   (or anywhere, the script uses its own dir)
runtime-pack: runtime $(if $(filter 1,$(CELL)),modules) $(if $(strip $(AUDIO_DIR)),audio $(if $(filter 1,$(AUDIO)),audiod))
	rm -rf $(RT_PACK); mkdir -p $(RT_PACK)
	cp $(RT_OUT)/e5rt $(RT_OUT)/e5mem.ko $(addprefix $(RT_OUT)/,$(RT_PROGS)) $(RT_PACK)/
	@for f in $(OUT)/drivers/misc/rapuyama_sim.ko $(OUT)/drivers/soc/rapuyama/rapuyama-acodec-clock.ko \
	          $(RT_OUT)/rapuyama-acodec-clock.ko \
	          $(if $(filter 1,$(AUDIO_BUILTIN)),,$(OUT)/sound/soundcore.ko $(OUT)/sound/core/snd.ko $(OUT)/sound/core/snd-timer.ko $(OUT)/sound/core/snd-pcm.ko $(OUT)/sound/drivers/snd-aloop.ko) \
	          $(AUDIO_BINS) $(RT_SCRIPT); do \
		if [ -f $$f ]; then cp $$f $(RT_PACK)/; else echo "note: $$f not found, not packed"; fi; \
	done
	chmod +x $(RT_PACK)/* 2>/dev/null || true
	tar -C $(RT_PACK) -cf $(OUT)/e5-runtime.tar .
	@ls -la $(OUT)/e5-runtime.tar; tar -tf $(OUT)/e5-runtime.tar

# ------------------------------------------------------------------- housekeeping
clean:
	rm -rf $(OUT)
clean-rootfs:
	rm -rf $(ROOTFS) $(ROOTFS).done $(ROOTFS).pruned $(ROOTFS).args
# the sysroot is only for e5-keyd; kept apart so clean-rootfs does not force its download
clean-sysroot:
	rm -rf $(SYSROOT) $(SYSROOT).done
distclean: clean clean-rootfs clean-sysroot
	rm -rf $(DL)/alpine $(DL)/cache $(DL)/apk*.log

vars:
	@echo "CROSS_COMPILE = $(CROSS_COMPILE)   (gcc: $$(command -v $(CROSS_COMPILE)gcc || echo NOT FOUND))"
	@echo "KSRC          = $(KSRC)"
	@echo "KOUT          = $(OUT)"
	@echo "DTS           = $(DTS)"
	@echo "DTC           = $(DTC)   ($$(command -v $(DTC) || echo NOT FOUND))"
	@echo "BUSYBOX       = $(BUSYBOX)   ($$([ -f $(BUSYBOX) ] && echo present || echo missing))"
	@echo "ROOTFS        = $(ROOTFS)   prune=$(PRUNE)"
	@echo "ALPINE        = $(ALPINE_MIRROR) $(ALPINE_REL) $(ALPINE_ARCH), apk-tools for $(HOST_ARCH)"
	@echo "APK           = $(APK)"
	@echo "APK_FLAGS     = $(APK_ALL_FLAGS)   (usermode=$(APK_USERMODE))"
	@echo "KEYD          = $(KEYD)   (HOST_CC=$(HOST_CC) KEYD_CC=$(KEYD_CC): $$(command -v $(KEYD_CC) || echo NOT FOUND))"
	@echo "KEYD_LD       = $(KEYD_LD)   KEYD_BIN = $(KEYD_BIN)"
	@echo "OFFLINE       = $(OFFLINE)"
	@echo "SLIM          = $(SLIM)   KMS = $(KMS)   KMS_DRIVER = $(KMS_DRIVER)   CELL = $(CELL)   AUDIO = $(AUDIO)"
	@echo "RUNTIME       = $(E5CELL) -> $(RT_OUT)   cc: $(RT_CC) $(RT_CFLAGS)"
	@echo "AUDIO_DIR     = $(AUDIO_DIR)   ACODEC_SRC = $(ACODEC_SRC)"

help:
	@echo 'targets: all kernel dtb dtb-3g modules rootfs keyd initramfs-list busybox config menuconfig'
	@echo '         runtime audio audiod tapdump runtime-pack   (cellular runtime, see the top of this file)'
	@echo '         clean clean-rootfs clean-sysroot distclean vars help'
	@echo 'toolchain : CROSS_COMPILE DTC PYTHON HOST_CC KEYD_CC APK'
	@echo 'paths     : KSRC KOUT DTS KCONFIG_BASE WORK DL ROOTFS BUSYBOX'
	@echo 'kernel    : KCFG_ENABLE_EXTRA KCFG_DISABLE_EXTRA KCFG_RAW E5_WLAN_FW'
	@echo '            SLIM=1|0 (slim config, default 1)  KMS=1 KMS_DRIVER=<kconfig names> (DRM/KMS instead of fbdev)'
	@echo '            CELL=1|0 (cellular kernel: e5-cell.dts, e5-3g.dtb, rapuyama_sim.ko, default 0)'
	@echo '            AUDIO=1 (with CELL=1: + rapuyama-acodec-clock.ko)'
	@echo 'runtime   : E5CELL RT_OUT RT_CC RT_CFLAGS RT_PROGS RT_SCRIPT AUDIO_DIR FW071DIR'
	@echo 'userspace : ALPINE_PKGS ALPINE_REL ALPINE_MIRROR PRUNE PRUNE_ROOTS KEYD'
	@echo 'apk       : APK APK_USERMODE=auto|yes|no APK_FLAGS APK_FLAGS_EXTRA OFFLINE=1'
	@echo 'initramfs : INITRAMFS_FILES_EXTRA INITRAMFS_DIRS_EXTRA INITRAMFS_APPEND INIT_SH KMAP XKB'
	@echo 'examples  : make CROSS_COMPILE=arm-linux-gnueabi- -j8'
	@echo '            make ALPINE_PKGS="musl busybox nano" PRUNE=no rootfs'
	@echo '            make KOUT=$(HERE)/build-e5-kms KMS=1 KMS_DRIVER=DRM_<his driver>'
	@echo '            make KOUT=$(HERE)/build-e5-cell CELL=1'
	@echo '            make KOUT=$(HERE)/build-e5-cell CELL=1 AUDIO=1 AUDIO_DIR=~/e72-linux/audio runtime-pack'
	@echo '            put permanent settings in $(HERE)/local.mk'
