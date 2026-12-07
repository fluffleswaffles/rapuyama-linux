# Full installation: from live boots to an installed rapuyama-linux

Today every Linux boot is a live boot. The kernel and its initramfs come from `E:\Image` and `E:\e6.dtb`, the whole userspace runs from RAM, and everything a user changes (settings, alarms, messages, Wi-Fi networks) is gone after a reboot. This guide plans the move to an installed system: a persistent root filesystem on the SD card that updates itself, set up by the user on the phone without a PC.

## 1. What exists today

| Piece | State |
|---|---|
| CFW with the Linux/Symbian boot menu | Works. The menu starts e6bfix, which loads `E:\Image` and `E:\e6.dtb` |
| e6ota, the OTA updater for the boot files | Works for `Image`, `e6.dtb` and the e6bfix pair: a signed manifest over HTTP, Symbian app plus a Linux staging tool |
| Live userspace | Alpine plus rapuyama-linux packages, built into the initramfs |
| Root filesystem on the SD card | Works since 22.10.2026, but only for developers. `tools/sdroot.sh` partitions a card on a PC: p1 FAT32 2 GiB for Symbian (`E6CARD`), p2 btrfs `e6root`, 1 GiB swapfile. A DTB with `e6.root=/dev/mmcblk0p2` makes `init.sh` `switch_root` onto it, and the initramfs stays the fallback |
| Users | Everything runs as root |
| Wi-Fi | No driver |
| Package updates | None |

## 2. The user's path

1. **Install the CFW.** The OTA updater downloads `Image` and `e6.dtb` onto `E:`.
2. **Boot Linux live.** Everything works as it does now. The **Install** app offers the installation.
3. **Download.** The Install app downloads everything the installation needs over Wi-Fi into a staging folder on the card. It shows the size first, resumes an interrupted download, and checks every file against the signed index before anything is written.
4. **Set up.** A setup wizard collects the user's choices (section 5).
5. **Install.** The p2 root filesystem is created and filled from the staging folder, the settings are applied, and the boot files are switched to the installed system (section 4.3).
6. **Reboot into the installed system.** From then on, updates arrive as packages (section 3.1) and as boot-file OTAs.


## 3. What has to exist first

### 3.1 Package updates: APK and rapuyama-linux repository

The installed system updates itself package by package, with Alpine's `apk`. Two update channels stay separate:

- **e6ota keeps the boot chain:** `Image`, `e6.dtb`, the e6bfix pair. These live on `E:`, which Linux must never write. Symbian or e6boot applies them, as now.
- **An APK repository carries the userspace:** rapuyama-linux packages on top of Alpine's.

Work:

- **Packaging.** `APKBUILD`s for everything `megabuild.sh` adds to Alpine:
  - Yamashell and its apps
  - The modem runtime and its helpers (`isi-runtime`)
  - `libvcgl` and the VideoCore firmware
  - The charging tools and the init scripts
  - `megabuild.sh` builds the initramfs from those same packages, so live and installed systems can't drift apart
- **Kernel-bound files.** Kernel modules and the VideoCore firmware have to match the running `Image`, which comes through e6ota.
  - Give each one a package version tied to the kernel build
  - Have `init.sh` refuse the card's root when the module tree for the running kernel is missing, and stay live, logging why
  - Today a new kernel already needs a manual `sdroot.sh <dir>` to refresh the card's copies (see the boot guide) - this replaces that step.
- **Architecture.** Alpine's `armhf` is ARMv6 hard-float, which matches Rapuyama. Check that everything Alpine ships for `armhf` actually runs on this core before we depend on it
- **Repository hosting.** It needs a host that stays up (the current servers are weak).
  - Static files are enough: an APK repository is an index plus `.apk` files. GitHub Releases or a mirror network could carry it
  - The repository signing key stays with the user, like the e6ota key. APK signs with RSA, so it's a second key next to e6ota's Ed25519 one
- **The updater app.** It checks, downloads, then installs at a safe point. It also needs a rollback: a btrfs snapshot of the root before every upgrade, plus a way to boot the previous snapshot from the boot menu

### 3.2 Wi-Fi

The download in step 3 of section 2 needs Wi-Fi. Mobile data works, but it's slow and costs money for a download this size.

Work:

- **Driver.** Identify the chip and its bus, then the driver and firmware it needs
- **Firmware.** The firmware won't fit into `Image` (check E5 port). The OTA updater puts it on `E:` or on the card's FAT partition, and Linux loads it from there
- **Kernel.** Bring the driver up in the E6 kernel config
- **User side.** A network manager the shell can drive: scanning, joining, saved networks, captive portals
- **Shade.** The shade's Wi-Fi tile and a Settings page

### 3.3 Wunderland Store

The Wunderland Store is a frontend over the existing Wunderland Store for when mountain-dew (3.4) can run Symbian and J2ME apps, plus the APK repositories. It is planned to collaborate with WunderWungiel on this matter. This section closes the hosting question from 3.1.

### 3.4 Codename mountain-dew

A compatibility layer for Symbian, J2ME and (possibly) Android 2.x apps. It's the hardest part of the project and will be done in collaboration with JigokuMaster.

For the installer it matters in two ways:

- It decides how much space an installation needs
- It decides how apps and their data are laid out on the root filesystem, so plan the layout with it before the installer is final

## 4. Design decisions the installer needs

### 4.1 The card

- **Partitions.** `sdroot.sh` already defines the layout: p1 FAT32 2 GiB for Symbian and the staging folder, p2 btrfs root, a swapfile on p2.
- **The user's files.** Unlike `sdroot.sh`, the installer runs on a card that already holds the user's files. Repartitioning that card is the riskiest step of the whole install. Options:
  - **(a)** Require an empty card or a dedicated one, and say so clearly
  - **(b)** Create p2 only in unpartitioned space, and refuse if there isn't enough
  - **(c)** Shrink the FAT partition. Risky and slow; avoid it

  Recommended: (b), with (a) as the advice in the app.
- **The card must stay readable by Symbian.** p1 stays FAT32 and Symbian must be able to mount it. A card Symbian can't mount gets its power cut, and then Linux can't see it at all.
- **Minimum card size:** to be decided once 3.1, 3.3 and 3.4 have sizes.

### 4.2 Installed versus live

- **The initramfs stays the rescue system.** It needs a way in that doesn't depend on the card: a menu entry, or a key held at boot.
- **Two boot entries.** The boot menu needs "Linux" (installed) and "Linux live". The installed entry is the same `Image` with a DTB whose bootargs carry `e6.root=`
- **Who writes the DTB.** The installer can't write `E:` itself, so the installed DTB is staged and applied the way e6ota applies updates

### 4.3 Switching to the installed system

The last step of the install writes a marker that e6boot (or e6ota's apply step) picks up on the next Symbian boot. That boot:

- installs the installed-system DTB
- adds the boot menu entry
- makes it the default

If the card is missing or broken at a later boot, `init.sh` falls back to the initramfs, as it already does.

### 4.4 Users and permissions

The installed system creates a real user with a password (the wizard collects them). Today everything runs as root, so this is real work:

- **The session as the user:** Yamashell and its apps run as the user
- **Hardware access:** the modem helpers, backlight, keyboard light, vibra, the audio service, `/dev/vc-khrn` and `/dev/vc-camera`, the sensors and the input devices all need group permissions or a small privileged service
- **Root-only work stays root:** modem start, charging, the time from the bootargs
- **Passwords:** the lock screen PIN and the account password are separate. Need to decide whether the lock screen can also accept the account password

### 4.5 Updates after installation

- **Two channels:** userspace through APK (3.1), the boot chain through e6ota
- **Version gating:** an `Image` update must only be applied together with the matching module package. The OTA manifest names the module package version it needs, and the updater installs that first
- **Rollback:** a btrfs snapshot before every upgrade (3.1)

## 5. Setup wizard

Keep the yamashell's design principles.

1. Language and keyboard layout. The language presets already exist
2. Nickname: the name shown in the shell, and the hostname
3. Account and password, optionally the lock screen PIN
4. Timezone, pre-filled from Symbian's offset
5. Wi-Fi, if not already connected for the download
6. Mobile network: the SIM, PIN and APN (the APN can be detected automatically later)
7. Accent colour and display size, both exist in settings
8. Summary, then install with progress, an estimated time, and a check that the battery is high enough or a charger is connected.

## 6. Rules for the installer

- Linux never writes the eMMC (Symbian `E:`). Boot files change only through e6ota's Symbian-side apply
- Nothing destructive happens before the user confirms a summary that names the card and its size
- Every downloaded file is checked against a signed index before it's written
- Interrupted at any point, the next boot is a working live boot
- Battery: refuse below a set level unless a charger is connected

## 7. Order of work

1. APK packaging of userspace, `megabuild.sh` building the initramfs from those packages, and the repository and its signing key
2. Wi-Fi driver and firmware delivery, network manager, shade tile
3. Users and permissions (4.5), tested on a card (`sdroot.sh`)
4. Install app and setup wizard, the card handling of 4.1, the boot switch of 4.3
5. Updater app with snapshots and rollback
6. Wunder store (3.3), mountain-dew (JigokuMaster)
7. Ports to other devices
