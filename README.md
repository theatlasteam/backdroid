# BackDroid

**Legacy 32-bit ARMv7 Android (4.4.2 KitKat & 4.1.2 Jelly Bean) running natively on 64-bit ARM64 Linux 4.9+ kernels with in-guest SwiftShader software OpenGL ES — zero `sudo`, zero QEMU guest dependencies.**

BackDroid combines:
- A minimal set of Linux 4.9 ARM64 kernel patches restoring the legacy 32-bit Android ABI (`CONFIG_ANDROID_BINDER_IPC_32BIT` protocol 7, `/dev/log/*`, `/dev/alarm` compat32, and `FBIO_WAITFORVSYNC` compat32), plus `cactus` hardware enablement patches (`0008..0011`: GM3.0 in-kernel fuel gauge, `timed_output` vibrator, `h2w` headset switch, and built-in `CONSYS_6765` Wi-Fi).
- Bare-metal ARMv7 graphics and HAL shims targeting `/dev/graphics/fb0`, including **SwiftShader 4.0.0.4** (`android-9.0.0_r61` + Subzero JIT), a custom `gralloc.default.so`, a **4-thread ARM NEON HWC 1.2 `hwcomposer.default.so`** with native `MODE_DIM` (`LayerDim`) compositing, **TinyALSA MT6765/MT6357 audio**, RGB LEDs/backlight, `backdroid-wmt-init` (with factory Wi-Fi NVRAM loading), AOSP KitKat **`wpa_supplicant`** (`nl80211` + `libnl-tiny`), and a 100% open-source MT6761 modem daemon (`ccci_mdinit`, zero proprietary userspace modem blobs).
- A pure-Rust firmware/image builder and CLI (`backdroid-fw` + `backdroid-cli`) that assembles ext4 `system.img`, Android sparse images (`FILL(0)`-safe for MTK LK), ramdisks, `boot.img` v0/v2 (`dt_table`), and AVB-disabled `vbmeta-disabled.img` without `sudo`, loop mounts, or external filesystem tools.

Target hardware: **Xiaomi Redmi 6A (`cactus`, MediaTek MT6761/MT6765, Pie/Q Linux `4.9.337-LotusKernel-OSS` ARM64)** — **live-verified booting Android 4.4.2 KitKat to the home screen**, plus a bare-metal-style **QEMU `virt` ARM64 (Linux 4.9.337)** verification harness.

---

## Architecture

```mermaid
flowchart TD
    subgraph USERSPACE["32-bit ARMv7 Android Userspace (KitKat 4.4.2 / Jelly Bean 4.1.2)"]
        APPS["Launcher / Settings / Apps"]
        SF["SurfaceFlinger & System Server"]
        EGL["libEGL_swiftshader.so / GLESv1_CM / GLESv2 (SwiftShader 4.0.0.4 + Subzero)"]
        GRALLOC["gralloc.default.so (/dev/graphics/fb0) & Stub HALs (audio / lights / power)"]
        APPS --> SF
        SF --> EGL
        EGL --> GRALLOC
    end

    subgraph KERNEL["64-bit ARM64 Linux 4.9+ Kernel (CONFIG_COMPAT=y)"]
        COMPAT["AArch32 Compat Syscall Layer"]
        BINDER["32-bit Binder IPC (CONFIG_ANDROID_BINDER_IPC_32BIT, proto 7)"]
        LOGGER["Android Logger (/dev/log/*)"]
        ALARM["Android Alarm Dev (/dev/alarm compat32)"]
        FBDEV["fbdev (/dev/graphics/fb0 + FBIO_WAITFORVSYNC compat32)"]
    end

    subgraph TARGETS["Execution Targets"]
        CACTUS["Xiaomi Redmi 6A (cactus / MT6761) - Linux 4.9.77 + mtkfb"]
        QEMU["QEMU virt ARM64 (Verification Only) - Linux 4.9.337 + virtiodrmfb"]
    end

    USERSPACE --> COMPAT
    SF --> BINDER
    APPS --> LOGGER
    SF --> ALARM
    GRALLOC --> FBDEV
    FBDEV --> CACTUS
    FBDEV --> QEMU
```

### Zero-QEMU & Zero-`sudo` Guarantees

- **Zero QEMU runtime dependencies inside `backdroid-system.img`:** No `qemud`, `qemu-props`, goldfish/ranchu HALs, `libEGL_emulation.so`, or `ro.kernel.qemu=1` exist in any generated system image. Every `backdroid build` runs a built-in Zero-QEMU audit, and `qemu-virt` init/networking glue lives strictly inside `ramdisk-qemu.img`.
- **Zero `sudo`:** BackDroid's Rust builder, CLI, scripts, and test suite never invoke `sudo`, loop mounts, or external `mkfs.ext4`/`simg2img`/`mkbootimg` binaries.

---

## Verified Screenshots

### Physical Xiaomi Redmi 6A (`cactus`, MT6761/MT6765, Linux `4.9.337-LotusKernel-OSS`) — Android 4.4.2 KitKat

| Home Screen | App Drawer | About Phone |
| :---: | :---: | :---: |
| ![Cactus KitKat Home](artifacts/verification/cactus-hardware/01-home.png) | ![Cactus KitKat Drawer](artifacts/verification/cactus-hardware/02-drawer.png) | ![Cactus KitKat About](artifacts/verification/cactus-hardware/03-about.png) |

| Native Settings → Wi-Fi (No NVRAM Warning) | Phone Status (Live Signal & Battery) | Live Browser Over Wi-Fi |
| :---: | :---: | :---: |
| ![Cactus KitKat Wi-Fi](artifacts/verification/cactus-hardware/04-wifi.png) | ![Cactus KitKat Cellular Status](artifacts/verification/cactus-hardware/05-cellular-status.png) | ![Cactus KitKat Browser Wi-Fi](artifacts/verification/cactus-hardware/06-browser-wifi.png) |

- **Boot time:** Cold boot to `sys.boot_completed=1` in **`21s`** (`8s` post-ADB, down from `29s` prior to NEON HWC + disabling 2D `hwui`).
- **Display & compositor:** Real `mtkfb` (`720x1440`, `virt 736x4320`, `line_length=2944`, `bpp=32`, RGBA `r=0:8 g=8:8 b=16:8`, triple-buffered, `60.00 Hz`) driven by **4-thread `BackDroid NEON HWC 1.2`** with native **`MODE_DIM` (`LayerDim`)** compositing (`overlay_frames=267`, `alpha_frames=53`, `scaled_frames=36`, `dim_frames=47`, `gles_frames=0`, `avg_comp_us=5174 us` / `5.17 ms` per frame; dimmed popups run with zero SwiftShader GLES fallback).
- **Native Android 4.4 Wi-Fi + Factory NVRAM:** Built-in `CONSYS_6765` (`wmt_drv` + `wmt_chrdev_wifi` + `wlan_drv_gen4m`, kernel patch `0011`), stock vendor partition mounted strictly read-only at **`/vendor_fw`** (never `/vendor`, avoiding Pie `libEGL` / `PATH` conflicts) with `firmware_class.path=/vendor_fw/firmware`, `backdroid-wmt-init` (`load_wifi_nvram()` reads the first **`2048` B** of strictly read-only `/mnt/vendor/nvdata/APCFG/APRDEB/WIFI` and writes `WR-BUF:NVRAM` + 2048 B to `/dev/wmtWifi` -> `g_fgNvramAvailable=1`, real factory MAC, **zero `NVRAM WARNING: Err = 0x01`**), AOSP KitKat `wpa_supplicant` (`nl80211` + `libnl-tiny` + `-DCONFIG_ANDROID_LOG` + `-g@android:wpa_wlan0` with `ctrl_interface=wlan0` and `-O/data/misc/wifi/wpa_supplicant`), `etc/permissions/android.hardware.wifi.xml`, and `etc/dhcpcd/dhcpcd.conf`. Live-verified scanning APs, WPA2 connection, NTP time sync, loading `https://about.google/products` in Browser (`OnlineWatchState`), and clean `svc wifi disable`/`enable` toggles (`Timed out on a supplicant stop` = 0).
- **Open-Source MT6761 Cellular Modem (`ccci_mdinit`) + KitKat RIL:** `shims/hal/ccci_init.c` (100% open-source C, zero proprietary userspace modem blobs) implements CCCI FS/RPC/CCB against strictly read-only `/mnt/vendor/{nvdata,nvcfg,protect_f,protect_s}` (copy-on-write overlay strictly under `/data/nvram_overlay/`) and bridges `/dev/ttyC0` to KitKat `libreference-ril.so` via a detached PTY (`/dev/radio/at0`). `ril-daemon` stays `disabled` in `init.rc` until `vendor.mtk.md1.status=ready`. Live-verified: `/sys/kernel/ccci/boot=md1:4`, `gsm.current.phone-type=1` (GSM), `gsm.sim.state=READY`, baseband `MOLY.LR12A.R2.MP.V66.P18, 2019/10/11 16:56`, valid 15-digit IMEI populated deterministically on boot (after leaving `AT+EFUN=1` to `RIL_REQUEST_RADIO_POWER(1)`), `mServiceState=0 0 home ... LTE` (`In service`), and live signal strength (`-91 dBm`, `11 asu`). Voice audio routing, SMS delivery, and mobile data PDP remain partial/unvalidated.
- **Battery, Audio, Vibrator, LEDs & Headset:** GM3.0 in-kernel fuel gauge (kernel patch `0008`: `level: 79`, `4245 mV`, `31.9°C`, USB charging, `Li-poly`), real TinyALSA MT6765/MT6357 `mt-snd-card` (`pcmC0D0p`, `44100 Hz` stereo, `period=1024x4`) + 10 AOSP KitKat OGG assets, `/sys/class/timed_output/vibrator/enable` (patch `0009`), RGB LEDs (`/sys/class/leds/{red,green,blue}/brightness`), and `/sys/class/switch/h2w/state` (patch `0010`).
- **2D UI performance:** `GLES20Canvas.nIsAvailable()` patched to `false` in `libandroid_runtime.so` (instant ARM NEON Skia 2D rendering, `OpenGLRenderer` count = `0`). Settings launch dropped from **`6,623 ms` → `793 ms`** (**8.3× faster**; main Settings `821 ms`).
- **Software Navigation Bar:** Back / Home / Recents enabled via `qemu.hw.mainkeys=0` strictly inside `ramdisk-cactus.img` (`default.prop` + `init.mt6765.rc`), keeping `backdroid-system.img` 100% Zero-QEMU audit compliant.
- **USB & stability:** `QMU_ERR=0`, `FATAL/SIGSEGV/SIGBUS/SIGABRT=0`, zero new tombstones, `adb pull` sustained at **`11.1–12.8 MB/s`**. Touch (`mtk-tpd`), keypad (`mtk-kpd`), and headset (`ACCDET`) registered in `InputReader`; backlight active (`102/255`).
- Raw verification logs (sanitized): `artifacts/verification/cactus-hardware/{summary,dmesg,logcat,getprop,ps,surfaceflinger,wifi-dumpsys,battery-dumpsys,settings-bench-logcat}.txt`.

### QEMU `virt` ARM64 (Linux 4.9.337 + SwiftShader 4.0.0.4)

Both Android 4.4.2 KitKat (API 19) and Android 4.1.2 Jelly Bean (API 16) live-booted on ARM64 Linux 4.9.337 (`qemu-system-aarch64 -m 768M -smp 2`) rendering strictly through in-guest ARMv7 SwiftShader 4.0.0.4 — no PixelFlinger fallback and no crashes.

### Android 4.4.2 KitKat (API 19)

| Home Screen | App Drawer | About Phone |
| :---: | :---: | :---: |
| ![KitKat Home](artifacts/verification/kitkat-4.4.2/01-home.png) | ![KitKat Drawer](artifacts/verification/kitkat-4.4.2/02-drawer.png) | ![KitKat About](artifacts/verification/kitkat-4.4.2/03-about.png) |

- Boot metrics (`artifacts/verification/kitkat-4.4.2/verification-summary.json`): ADB ready in `23.19s`, warm boot `79.65s`, cold boot (first dexopt) `270.12s`.
- Renderer: `EGL implementation : 1.4 SwiftShader 4.0.0.4`, `GLES: Google Inc., Google SwiftShader, OpenGL ES 2.0 SwiftShader 4.0.0.4`.

### Android 4.1.2 Jelly Bean (API 16)

| Home Screen | About Phone |
| :---: | :---: |
| ![Jelly Bean Home](artifacts/verification/jellybean-4.1.2/01-home.png) | ![Jelly Bean About](artifacts/verification/jellybean-4.1.2/03-about.png) |

- Boot metrics (`artifacts/verification/jellybean-4.1.2/verification-summary.json`): ADB ready in `12.02s`, cold boot (first dexopt) `163.96s`.
- Renderer: `Google SwiftShader 4.0.0.4` (`libEGL_swiftshader.so`, `libGLESv1_CM_swiftshader.so`, `libGLESv2_swiftshader.so`), `EGLSurface: 8-8-8-8`. Full drawer screenshot is also archived at `artifacts/verification/jellybean-4.1.2/02-drawer.png`.

---

## Release Artifact Inventory

All release artifacts are checksummed in [`artifacts/SHA256SUMS.txt`](artifacts/SHA256SUMS.txt) and verified with:

```bash
(cd artifacts && sha256sum -c SHA256SUMS.txt)
```

### Xiaomi Redmi 6A (`cactus`) — Android 4.4.2 KitKat (`artifacts/cactus-kitkat-4.4.2/`) — **Hardware-Verified**

| File | Bytes | Size | SHA-256 | Verification |
| :--- | ---: | ---: | :--- | :--- |
| `backdroid-boot.img` | `12754944` | 12.16 MiB | `10ec2e64c392189cab5466b225a0093fce14b68d200a0fdb4291cc83ccca0f0d` | `boot.img` v2 (`dt_table`, `4.9.337-LotusKernel-OSS` w/ patches `0001..0011` + ramdisk) — **Live-booted** |
| `backdroid-system.img` | `643825664` | 614.00 MiB | `43994b92a51f873b5e87088bca7e595d0742d8bef978b06e0eff2a394d8dbceb` | `e2fsck -fn` PASS (960/40960 files, 71375/157184 blocks), Zero-QEMU PASS, NEON HWC 1.2 + Wi-Fi NVRAM + `ccci_mdinit` + Audio |
| `backdroid-system.sparse.img` | `281957804` | 268.90 MiB | `262054898b1b0f9553cf5dc3ae37d304f2214ebe03092a005e872f235ba850fe` | Android Sparse v1.0 (`FILL(0)`-safe for MTK LK) — **Flashed via fastboot** |
| `ramdisk-cactus.img` | `325329` | 317.70 KiB | `8e19ffbac71f78245fef13d37bef696a5e7c863227c35097e9fb0a5718d855d9` | gzip cpio (`mt6765`/`mt6761` init, `/vendor_fw` & NV `ro`, `backdroid-wmt`, `ccci_mdinit`, `wpa_supplicant`, `qemu.hw.mainkeys=0`) |
| `cache.img` | `268435456` | 256.00 MiB | `d6574b6d9f36ca369b3289d5388cf77a30d3a9b9acadb7ec6752d34364960ceb` | Clean ext4 cache image |
| `cache.sparse.img` | `45392` | 44.33 KiB | `765adeac18dd996421928778f1bbcac17ff66c3b0b72ea70226286b8188f5f12` | Android Sparse v1.0 cache image |
| `userdata.img` | `1073741824` | 1024.00 MiB | `cb8c0eb5b9939b0e4457356b8635e99d579e42e68926b2a433b9b03a79f0655c` | Clean ext4 userdata image |
| `userdata.sparse.img` | `119960` | 117.15 KiB | `264cd47de65c488edb80343fdbb109d1a10e8accba146f5c5afb1a137043f0b6` | Android Sparse v1.0 userdata image |
| `vbmeta-disabled.img` | `4096` | 4.00 KiB | `6ffc40ba1fd5fa230638098893310a8ab4bc079ef2aeb958244cbd7ebcc11a9b` | AVB0 header, flags=`3` (only if stock `vbmeta` does not already have flags=3) |
| `build_manifest.json` | `1523` | 1.49 KiB | `caaab0cc2d817aeff57ea04ee1e29b14eb2b1102ac13ac7038e6f11bae5f6bb6` | Build metadata & audit report |

### Xiaomi Redmi 6A (`cactus`) — Android 4.1.2 Jelly Bean (`artifacts/cactus-jellybean-4.1.2/`)

| File | Bytes | Size | SHA-256 | Verification |
| :--- | ---: | ---: | :--- | :--- |
| `backdroid-boot.img` | `9664512` | 9.22 MiB | `c0287126db988ab55cf25dac05777c14a5f9ec9f1e766960a6aa91267fb467fa` | `boot.img` v0 (`Image.gz-dtb` 4.9.77 + ramdisk) |
| `backdroid-system.img` | `643825664` | 614.00 MiB | `0bd27b4079f57be009d6c847e7698bb23dfbcf5acfb93213fe6f47c8c52af6a8` | `e2fsck -fn` PASS (776/40960 files, 55682/157184 blocks), Zero-QEMU PASS |
| `backdroid-system.sparse.img` | `217584416` | 207.50 MiB | `fb4a533021151ad7d8bfadfce0f3f49b622ce46a072f058b4c5afa6c11e0fa56` | Android Sparse v1.0 (58 chunks, 157184 × 4096 B) |
| `ramdisk-cactus.img` | `166731` | 162.82 KiB | `ce1df9b950c4eed5291b4b08d05181fbedfa4497b249c0ae638651cb44b40620` | gzip cpio (17 entries, `mt6761` init/fstab/ueventd) |
| `vbmeta-disabled.img` | `4096` | 4.00 KiB | `6ffc40ba1fd5fa230638098893310a8ab4bc079ef2aeb958244cbd7ebcc11a9b` | AVB0 header, flags=`3` (verity + verification disabled) |
| `build_manifest.json` | `1644` | 1.61 KiB | `e80ac0919fd9dfc9c3cc5e5692e92320d44c785b0d98d68464f1787470c6ce3d` | Build metadata & audit report |

> **Hardware verification status:** **Android 4.4.2 KitKat** is **verified running on real Redmi 6A (`cactus`) hardware** using the Pie/Q `4.9.337-LotusKernel-OSS` v2 `boot.img` while keeping stock Pie `vbmeta` and `odmdtbo`. Android 4.1.2 Jelly Bean artifacts above are QEMU-verified only and still use the earlier Oreo `4.9.77` v0 `boot.img`. See [`GUIDE.md`](GUIDE.md#5-verification-scope--hardware-status) for the full matrix and flashing instructions.

---

## Key Engineering Fixes & Patch Inventory

### Linux 4.9 Kernel Patches (`kernel/patches-4.9/`, mirrored in `artifacts/patches-4.9/`)

| Patch | Purpose |
| :--- | :--- |
| `0001-android-binder-32bit-ipc-on-arm64.patch` | Allows `CONFIG_ANDROID_BINDER_IPC_32BIT` on `64BIT && COMPAT` kernels (Binder protocol 7 for KitKat/JB). |
| `0002-staging-android-logger-4.9.patch` | Restores `CONFIG_ANDROID_LOGGER` (`/dev/log/{main,events,radio,system}`) on Linux 4.9. |
| `0003-staging-android-alarm-dev-4.9.patch` | Restores `CONFIG_ANDROID_INTF_ALARM_DEV` (`/dev/alarm` with compat32 ioctls) on Linux 4.9. |
| `0004-fbdev-compat-and-backdroid-config.patch` | Adds `compat_ptr` handling for `FBIO_WAITFORVSYNC` in `drivers/video/fbdev/core/fbmem.c`. |
| `qemu-virt/0005-virtio-gpu-fbdev-mmap-and-flush.patch` | Enables `virtio-gpu` fbdev `mmap` and `pan_display` flushing (verification target only; verified via `artifacts/verification/kernel-4.9-fb-bars.png`). |
| `cactus-pie-4.9.337/0001-android-binder-32bit-ipc-on-arm64.patch` | Adds `-DBINDER_IPC_32BIT=1` in `drivers/android/Makefile` for both `binder.c` and `binder_alloc.c` plus Kconfig hunk. |
| `cactus-pie-4.9.337/0002-mtk-cm-mgr-memset-sizeof.patch` | Fixes GCC 7 `memset` size warning/error in MediaTek `cm_mgr`. |
| `cactus-pie-4.9.337/0003-mtk-pinctrl-duplicate-const.patch` | Removes duplicate `const` qualifier in `pinctrl-mtk-common.h`. |
| `cactus-pie-4.9.337/0004-mtk-switch-charging-switch-unreachable.patch` | Fixes GCC 7 unreachable switch case in `mtk_switch_charging.c`. |
| `cactus-pie-4.9.337/0005-ignore-skip-initramfs.patch` | Ignores bootloader-passed `skip_initramfs` in `init/initramfs.c` so `ramdisk-cactus.img` `/init` always boots. |
| `cactus-pie-4.9.337/0006-mtk-ram-console-legacy-bootloader.patch` | Restores `CONFIG_MTK_RAM_CONSOLE_LEGACY_BOOTLOADER` (SRAM `0x10DC00`, pstore `0x47C90000`, minirdump `0x47D70000`) for Pie LK bootloaders that lack Q `ram_console_memory_info`. |
| `cactus-pie-4.9.337/0007-usb-ffs-cap-sync-transfer-for-mtk-qmu.patch` | Caps synchronous FunctionFS I/O in `f_fs.c` to 16 KiB so KitKat `adbd`'s 256 KiB transfers never overflow MediaTek MUSB QMU's 16-bit TGPD `bufLen` (fixes IRQ storm / WDT reset). |
| `cactus-pie-4.9.337/0008-mtk-battery-kernel-fuel-gauge.patch` | Adds `CONFIG_MTK_BATTERY_KERNEL_FG=y` in-kernel GM3.0 fuel gauge reporting live level, voltage, temperature, and charging state to Android `BatteryService`. |
| `cactus-pie-4.9.337/0009-mtk-vibrator-timed-output-compat.patch` | Exposes legacy `/sys/class/timed_output/vibrator/enable` sysfs node for KitKat `libhardware_legacy` vibrator support. |
| `cactus-pie-4.9.337/0010-mtk-accdet-h2w-switch-compat.patch` | Exposes legacy `/sys/class/switch/h2w/{name,state}` headset-jack switch attributes for KitKat `WiredAccessoryManager`. |
| `cactus-pie-4.9.337/0011-mtk-connectivity-4.9.337-fixes.patch` | Builds in `CONSYS_6765` connectivity (`wmt_drv`, `wmt_chrdev_wifi`, `wlan_drv_gen4m`) with Linux 4.9.337 compile/bring-up fixes for hardware Wi-Fi. |
| `cactus/0001-helio-dvfsrc-guard-dtbo-names.patch` | Guards `CONFIG_BUILD_ARM64_DTB_OVERLAY_IMAGE_NAMES` in `helio-dvfsrc-mt6765.c` when building `Image.gz-dtb` (Oreo 4.9.77). |
| `cactus/0002-atmel-mxt-ts-arm64-format.patch` | Fixes ARM64 `size_t` format specifiers (`%zu`) in `atmel_mxt_ts.c`. |
| `cactus/0003-mtk-makefile-gcc7-werror.patch` | Relaxes `-Werror` to `-Wno-error` in `drivers/misc/mediatek/Makefile` for Linaro GCC 7.5 compatibility. |
| `cactus/0004-mmc-debugfs-guard-stop-queue.patch` | Guards `card->host->stop_queue` with `#ifdef CONFIG_MMC_FFU` in `drivers/mmc/core/debugfs.c`. |
| `cactus/0005-mtk-pinctrl-charger-gcc7-fixes.patch` | Removes duplicate `const` qualifier in `pinctrl-mtk-common.h` and fixes GCC 7 issue in `mtk_switch_charging.c`. |
| `cactus/0006-tchbst-guard-init-utch.patch` | Guards `init_utch()` with `#ifdef CONFIG_MTK_FPSGO` in `tchbst_main.c`. |

### SwiftShader ARMv7 Patches (`graphics/swiftshader/patches/`)

| Patch | Purpose |
| :--- | :--- |
| `0001-pre-api21-bionic-compat.patch` | Gates `HAVE_FUTIMENS` (API ≥ 19) and `HAVE_FUTIMES` (API ≥ 26) in LLVM/Subzero Android config headers. |
| `0002-api16-nativewindow-deprecated-hooks.patch` | Switches API ≤ 16 `FrameBufferAndroid.cpp` to `dequeueBuffer_DEPRECATED` / `queueBuffer_DEPRECATED`. |
| `0003-subzero-arm32-cacheline-align.patch` | Avoids 64-byte `ICE_CACHELINE_BOUNDARY` over-alignment on 32-bit Android Bionic (prevents `vst1.64` `SIGBUS`). |
| `0004-fbdev-hw-channel-order.patch` | Probes `/dev/graphics/fb0` channel offsets dynamically so RGBA (`mtkfb`) and BGRA (`virtiodrmfb`) display true colors. |

### Android 4.1.2 Jelly Bean `egl.cfg` Discovery

In AOSP 4.1.2's `libEGL.so`, `Loader::Loader()` compares `String8("android")` by pointer against a stack buffer and ends up retaining the **last** entry of `/system/lib/egl/egl.cfg`. Accordingly, `scripts/build_swiftshader_armv7.sh` emits:
- **API 16–17 (`jellybean`):** `0 0 android` followed by `0 1 swiftshader` (loads SwiftShader, zero PixelFlinger fallback).
- **API 19 (`kitkat`):** `0 1 swiftshader` followed by `0 0 android`.

---

## Quick Start

### 1. Check Patches & Shims

```bash
./target/release/backdroid patch-info
```

### 2. Inspect Existing Images

```bash
./target/release/backdroid inspect artifacts/cactus-kitkat-4.4.2/backdroid-boot.img
./target/release/backdroid inspect artifacts/cactus-kitkat-4.4.2/backdroid-system.img
./target/release/backdroid inspect artifacts/cactus-kitkat-4.4.2/backdroid-system.sparse.img
./target/release/backdroid inspect artifacts/cactus-kitkat-4.4.2/ramdisk-cactus.img
```

### 3. Build Flashable Images (`cactus`)

**AOSP Android 4.4.2 KitKat:**
```bash
./target/release/backdroid build \
  --source aosp-kitkat \
  --target cactus \
  --kernel build/cactus-kernel/Image.gz-dtb \
  --sparse \
  --system-size-mb 614 \
  --out-dir artifacts/cactus-kitkat-4.4.2
```

**AOSP Android 4.1.2 Jelly Bean:**
```bash
./target/release/backdroid build \
  --source aosp-jellybean \
  --target cactus \
  --kernel build/cactus-kernel/Image.gz-dtb \
  --sparse \
  --system-size-mb 614 \
  --out-dir artifacts/cactus-jellybean-4.1.2
```

**Bring-Your-Own Samsung TouchWiz Odin Firmware (`.tar` / `.tar.md5` / `.zip`):**
```bash
./target/release/backdroid build \
  --source /path/to/firmware.tar.md5 \
  --target cactus \
  --kernel build/cactus-kernel/Image.gz-dtb \
  --sparse \
  --out-dir out/cactus-touchwiz
```

> Add `--allow-download` to fetch AOSP base images automatically if not cached locally under `.sources/`.

### 4. Verify in QEMU (`qemu-virt`)

```bash
./target/release/backdroid verify \
  --kernel build/qemu-kernel/Image \
  --ramdisk out/qemu-kk/ramdisk-qemu.img \
  --system out/qemu-kk/backdroid-system.img \
  --userdata out/qemu-kk/userdata.img \
  --cache out/qemu-kk/cache.img \
  --out-dir artifacts/verification/kitkat-4.4.2 \
  --timeout-secs 180 \
  --adb-port 5555
```

### 5. Rebuilding Kernels, Shims & Tests

```bash
# Kernels (ARM64, Linaro GCC 7.5, -j2)
./scripts/build_qemu_kernel.sh
./scripts/build_cactus_kernel.sh

# ARMv7 bare-metal HAL shims & SwiftShader (NDK r19c, -j2)
./scripts/build_shims_armv7.sh "19 16"
./scripts/build_swiftshader_armv7.sh "19 16"

# Symbol audit & Rust workspace tests
python3 ./scripts/audit_elf_symbols.py
cargo test --workspace -j 2
```

---

## Credits & License

BackDroid is licensed under the **MIT License** (see [`LICENSE`](LICENSE) and [`NOTICE`](NOTICE) for full third-party attribution):

- **`theatlasteam/wizard`** (MIT) — Odin/PIT/sparse/bootimg/ext4/RFS-symlink foundations adapted into `crates/backdroid-fw`.
- **Android Open Source Project (AOSP)** (Apache-2.0) — ARMv7 Android 4.4.2 & 4.1.2 userspace bases and headers.
- **SwiftShader** (Apache-2.0) — `android-9.0.0_r61` + Subzero ARM32 software OpenGL ES 1.1/2.0 & EGL renderer.
- **`MiCode/Xiaomi_Kernel_OpenSource`** (GPL-2.0) — Xiaomi Redmi 6A (`cactus` / `certus`, Linux 4.9.77) kernel source.
- **`Mayuri-Chan/android_device_xiaomi_certus64`** (Apache-2.0) — Reference `cactus` boot-image load addresses and partition metadata.
