# BackDroid Flashing & Troubleshooting Guide — Xiaomi Redmi 6A (`cactus`)

Step-by-step morning flashing, debugging, verification, rebuild, and recovery guide for running **Android 4.4.2 KitKat** or **Android 4.1.2 Jelly Bean** on the **Xiaomi Redmi 6A (`cactus`, MediaTek MT6761)**.

---

## 1. Safety Warnings & Prerequisites

> **IMPORTANT:** Keep your **stock Pie `vbmeta` and `odmdtbo`** partitions on `cactus` units whose stock `vbmeta` already carries `AVB0 flags=3` (verified on our test unit). Only flash `boot` + `system` (plus clean `cache`/`userdata` when switching OS). Overwriting Pie `vbmeta` with a 4 KB empty image or flashing an Oreo `4.9.77` kernel onto Pie LK/`odmdtbo` can trigger a vibration/BROM loop! **NEVER** erase, format, or write to `nvdata`, `nvram`, `nvcfg`, `protect1`, or `protect2` — BackDroid mounts them strictly read-only. See [`LICENSE`](LICENSE) for licensing.

Prerequisites:
- **Unlocked bootloader** on your Xiaomi Redmi 6A (`cactus`).
- **Full backup** of your important data and stock MIUI partitions (`boot`, `system`, `vbmeta`, `nvram`, `nvdata`, `persist`, `odmdtbo`).
- **Battery charged to ≥ 60%**.
- Host tools: `fastboot` and `adb` (Android Platform Tools) and a reliable USB data cable.
- Verified checksums:

```bash
cd artifacts
sha256sum -c SHA256SUMS.txt
```

Every line must report `OK` (or localized equivalent such as `ЦЕЛ`).

Keep **`odmdtbo` on stock** — BackDroid's `Image.gz-dtb` appends `mediatek/mt6765.dtb` directly and does not replace `odmdtbo`.

---

## 2. Fastboot Flashing

Power off the Redmi 6A completely, then hold **Volume Down + Power** to enter Fastboot mode and connect via USB. Confirm detection:

```bash
fastboot devices
```

### Option A: Android 4.4.2 KitKat (`artifacts/cactus-kitkat-4.4.2/`) — **Hardware-Verified**

```bash
cd artifacts/cactus-kitkat-4.4.2

# Leave stock Pie vbmeta and odmdtbo untouched!
fastboot flash boot backdroid-boot.img
fastboot flash system backdroid-system.sparse.img
# Format cache & userdata cleanly via OrangeFox/TWRP mke2fs (or flash clean sparse images below):
# fastboot flash cache cache.sparse.img
# fastboot flash userdata userdata.sparse.img
fastboot reboot
```

> **MediaTek LK sparse note:** BackDroid's `sparse.rs` emits explicit `FILL(0x00000000)` chunks (capped at 4096 blocks) instead of `DONT_CARE`, because MediaTek LK skips writing `DONT_CARE` and leaves stale bytes in unused ext4 inode tables. Prefer formatting `cache`/`userdata` inside OrangeFox/TWRP or using `cache.sparse.img` / `userdata.sparse.img`. Only flash `vbmeta-disabled.img` (`fastboot --disable-verity --disable-verification flash vbmeta vbmeta-disabled.img`) if your stock `vbmeta` does **not** already have `flags=3`.

### Option A2: OrangeFox / TWRP flashable ZIP (KitKat)

Download `BackDroid-cactus-kitkat-4.4.2.zip` from the GitHub release (or build it with `./scripts/make_recovery_zip.sh`), then in recovery: **Install** -> select the zip. It flashes **only** `boot` and `system` and refuses to run on non-`cactus` devices. Format Data afterwards if coming from another ROM.

### Option B: Android 4.1.2 Jelly Bean (`artifacts/cactus-jellybean-4.1.2/`)

```bash
cd artifacts/cactus-jellybean-4.1.2

fastboot --disable-verity --disable-verification flash vbmeta vbmeta-disabled.img
fastboot flash boot backdroid-boot.img
fastboot flash system backdroid-system.sparse.img
fastboot erase userdata
fastboot erase cache
fastboot reboot
```

> **Note:** On `cactus`, `fastboot flash system` expects the Android sparse image (`backdroid-system.sparse.img`). Leave `odmdtbo` untouched (stock).

---

## 3. Alternative TWRP Flashing

If you have TWRP installed on `cactus`:

1. Copy the following files from either `artifacts/cactus-kitkat-4.4.2/` or `artifacts/cactus-jellybean-4.1.2/` to an SD card or push via `adb push`:
   - `backdroid-boot.img`
   - `backdroid-system.img` (**raw** 614.00 MiB ext4 image, not `.sparse.img`)
   - `vbmeta-disabled.img` (if not already flashed via fastboot)
2. In TWRP → **Wipe → Format Data** (type `yes`), then **Advanced Wipe → Cache & Dalvik/ART Cache**.
3. **Install → Install Image**:
   - Select `backdroid-system.img` → partition **System Image**.
   - Select `backdroid-boot.img` → partition **Boot**.
4. If AVB verification is still enabled on your device, reboot to fastboot and run:
   ```bash
   fastboot --disable-verity --disable-verification flash vbmeta vbmeta-disabled.img
   ```
5. Reboot System.

---

## 4. First-Boot Expectations & ADB Debugging

- First boot runs Dalvik `dexopt` for every preinstalled APK and will take several minutes (in QEMU `-smp 2`, cold first boot took **270 s** on KitKat 4.4.2 and **164 s** on Jelly Bean 4.1.2; warm boots take much less).
- `init.mt6761.rc` / `init.mt6765.rc` sets:
  - `ro.setupwizard.mode=DISABLED`
  - `persist.sys.usb.config=adb`
  - `ro.adb.secure=0`
  - `wifi.interface=wlan0`
  - `rild.libpath=/system/lib/libreference-ril.so` and `rild.libargs=-d /dev/radio/at0` (`qemu-virt` remains `ro.radio.noril=yes`)
  - `firmware_class.path=/vendor_fw/firmware` (stock vendor is mounted strictly read-only at `/vendor_fw`, never `/vendor`, to avoid Pie `libEGL` / `PATH` conflicts)
  - strictly read-only mounts for `/mnt/vendor/nvdata`, `/mnt/vendor/nvcfg`, `/mnt/vendor/protect_f`, and `/mnt/vendor/protect_s` (copy-on-write overlay strictly under `/data/nvram_overlay/`)
  - and starts `adbd`, `backdroid-usb`, `backdroid-wmt` (loads 2048 B factory Wi-Fi NVRAM via `WR-BUF:NVRAM`), `ccci_mdinit` (open-source MT6761 modem daemon; starts `ril-daemon` only after `vendor.mtk.md1.status=ready`), and on-demand `wpa_supplicant` (`-g@android:wpa_wlan0`, `-O/data/misc/wifi/wpa_supplicant`).

> **Upgrading an older `/data` partition:** `init.mt6765.rc` automatically removes any legacy `/data/system/wpa_supplicant` directory on boot so KitKat's `libhardware_legacy.so` connects to the global `@android:wpa_wlan0` socket. If upgrading from an older BackDroid build, also remove any stale `/data/misc/wifi/wpa_supplicant.conf` once via `adb shell rm -f /data/misc/wifi/wpa_supplicant.conf` so the template (`ctrl_interface=wlan0`) is copied cleanly.

Connect via USB and inspect:

```bash
adb devices
adb shell cat /proc/version
adb shell getprop ro.build.version.release
adb shell getprop sys.boot_completed
adb logcat -d > cactus-logcat.txt
adb shell dmesg > cactus-dmesg.txt
```

### Checking Hardware Subsystems (Wi-Fi, Battery, Audio, Vibrator/LEDs/`h2w`, HWC 1.2 `MODE_DIM`)

> **Tip:** Pipe `grep`/`head`/`tail`/`wc` on the **host**, not inside `adb shell` (KitKat `toolbox` lacks them and closes pipes early).

```bash
# Native Wi-Fi status, AP scan results & NVRAM check (expect 0 NVRAM WARNING matches)
adb shell "dumpsys wifi" | grep -E "Wi-Fi is |Supplicant status"
adb shell "dumpsys wifi" | grep -ic "NVRAM"
adb shell "dumpsys wifi" | grep -A 20 "Latest scan results:"
adb shell "logcat -d" | grep -iE "wpa_supplicant|WifiHW|WifiStateMachine" | tail -n 30

# Open-source MT6761 cellular modem (ccci_mdinit) & KitKat RIL
adb shell "cat /sys/kernel/ccci/boot"
adb shell "getprop" | grep -E "vendor.mtk.md1.status|init.svc.ril-daemon|gsm\."
adb shell "dumpsys telephony.registry" | grep -E "mServiceState=|mSignalStrength="
adb shell "dumpsys iphonesubinfo"

# Battery telemetry (GM3.0 kernel fuel gauge)
adb shell "dumpsys battery"

# TinyALSA audio (mt-snd-card pcmC0D0p)
adb shell "logcat -d" | grep -iE "audio_hw_backdroid|SoundPool"

# Vibrator, RGB LEDs, and 3.5mm headset switch (h2w)
adb shell "ls -la /sys/class/timed_output/vibrator/enable /sys/class/leds/red/brightness /sys/class/leds/green/brightness /sys/class/leds/blue/brightness"
adb shell "cat /sys/class/switch/h2w/state"

# 4-thread ARM NEON HWC 1.2 + native MODE_DIM telemetry
adb shell "dumpsys SurfaceFlinger" | grep -A 2 "BackDroid NEON HWC"
```

### Checking `gralloc_backdroid` & Framebuffer Geometry

Filter logcat for `gralloc_backdroid` and `SurfaceFlinger` / `libEGL`:

```bash
adb logcat -d | grep -E 'gralloc_backdroid|SwiftShader|libEGL|SurfaceFlinger'
```

On real MediaTek `mtkfb` (`720x1440`), expect `gralloc_backdroid` to report approximately:
- `line_length=2944`, `stride=736` (32-byte/pixel-aligned hardware pitch, slightly wider than `720`)
- `r=0:8 g=8:8 b=16:8` (RGBA channel order; SwiftShader patch `0004-fbdev-hw-channel-order.patch` detects this dynamically from `/dev/graphics/fb0` so colors are not red/blue swapped).

---

## 5. Verification Scope & Hardware Status

| Component / Feature | Status | Details |
| :--- | :--- | :--- |
| Linux 4.9.337 ARM64 kernel + patches `0001`–`0004`, `qemu-virt/0005` | **Verified** | Built and smoke-tested on QEMU `virt` (`kernel-4.9-fb-bars.png`). |
| `cactus` Pie/Q Linux `4.9.337-LotusKernel-OSS` + patches `0001`–`0011` | **Verified (Hardware)** | Booted live on Redmi 6A (`cactus`) with Pie LK, `dt_table` v2 `boot.img`, legacy `ram_console`/pstore/minirdump (`0006`), `skip_initramfs` bypass (`0005`), 16 KiB `f_fs` MUSB QMU cap (`0007`), GM3.0 fuel gauge (`0008`), vibrator `timed_output` (`0009`), `h2w` switch (`0010`), and built-in `CONSYS_6765` Wi-Fi (`0011`). |
| Android 4.4.2 KitKat (API 19) on real `cactus` | **Verified (Hardware)** | Booted to Home Screen in **`21s`** cold (`8s` post-ADB); **4-thread `BackDroid NEON HWC 1.2` + native `MODE_DIM`** (`overlay_frames=267`, `dim_frames=47`, `gles_frames=0`, `avg_comp_us=5174 us`), instant Skia 2D UI (`Settings` **`793 ms`**, down from `6,623 ms`), Back/Home/Recents navbar (`qemu.hw.mainkeys=0` in ramdisk), `QMU_ERR=0`, `adb pull` at **`11.1–12.8 MB/s`**, zero crashes (`artifacts/verification/cactus-hardware/`). |
| Android 4.1.2 Jelly Bean (API 16) end-to-end boot | **Verified (QEMU)** | Live-booted on ARM64 Linux 4.9.337, SwiftShader 4.0.0.4 (no PixelFlinger fallback), zero crashes. Not yet flashed with the `4.9.337` kernel on physical `cactus`. |
| ARMv7 shims, NEON HWC 1.2, `wpa_supplicant`, `ccci_mdinit` & SwiftShader ELF symbol audit | **Verified** | `audit_elf_symbols.py`: `OVERALL: PASS (API 19: PASS, API 16: PASS)`, 0 unresolved strong symbols. |
| `cactus` display panel (`mtkfb`) + backlight | **Verified (Hardware)** | `720x1440` (`virt 736x4320`, `line_length=2944`, `bpp=32`, RGBA, 3 buffers, `60.00 Hz`, `lcd-backlight` `102/255`). |
| `cactus` touchscreen / keypad / headset (`h2w`) | **Verified (Hardware)** | `mtk-tpd` (`720x1440`), `mtk-kpd`, and `ACCDET` registered in `InputReader`; `/sys/class/switch/h2w/state` active (patch `0010`). |
| `cactus` USB FunctionFS ADB | **Verified (Hardware)** | `musb-hdrc` + `f_fs` capped at 16 KiB (`0007`); `11.1–12.8 MB/s`, `QMU_ERR=0`. |
| `cactus` Wi-Fi (`Settings → Wi-Fi` + WPA2 + Factory NVRAM) | **Verified (Hardware)** | Built-in `CONSYS_6765` (`0011`), `/vendor_fw` `ro`, `backdroid-wmt-init` (`load_wifi_nvram()` writes `WR-BUF:NVRAM` + first `2048` B from `ro` `nvdata` -> `g_fgNvramAvailable=1`, factory MAC, **0 `NVRAM WARNING: Err = 0x01`**), KitKat `wpa_supplicant` (`nl80211` + `libnl-tiny`, `-g@android:wpa_wlan0`, `ctrl_interface=wlan0`, `-O/data/misc/wifi/wpa_supplicant`), `android.hardware.wifi.xml`, `dhcpcd.conf`. Live-verified scanning, WPA2 connection, NTP sync, browser loading, and clean `svc wifi disable`/`enable`. |
| `cactus` Cellular Modem (`ccci_mdinit` + KitKat RIL) | **Verified / Partial (Hardware)** | 100% open-source `shims/hal/ccci_init.c` (strictly `ro` NV mounts + `/data/nvram_overlay/`) + detached AT PTY bridge (`/dev/radio/at0` <-> `/dev/ttyC0`) + `libreference-ril.so`. Live-verified: `md1:4`, `vendor.mtk.md1.status=ready`, `gsm.current.phone-type=1` (GSM), `gsm.sim.state=READY`, baseband `MOLY.LR12A.R2.MP.V66.P18, 2019/10/11 16:56`, valid 15-digit IMEI populated deterministically on boot, `mServiceState=0 0 home ... LTE` (`In service`), signal `-91 dBm (11 asu)`. End-to-end voice audio routing, SMS, and mobile data PDP remain partial/unvalidated. |
| `cactus` Battery (GM3.0 Fuel Gauge) | **Verified (Hardware)** | Kernel patch `0008` (`CONFIG_MTK_BATTERY_KERNEL_FG=y`); live `dumpsys battery` telemetry (`level: 79`, `4245 mV`, `31.9°C`, USB charging, `Li-poly`). |
| `cactus` Audio (TinyALSA MT6765/MT6357) | **Verified (Hardware)** | `audio.primary.default.so` opens `mt-snd-card` `pcmC0D0p` (`44100 Hz`, stereo, `period=1024x4`) with 10 injected AOSP KitKat OGG assets; zero errors. |
| `cactus` Vibrator & RGB LEDs | **Verified (Hardware)** | `/sys/class/timed_output/vibrator/enable` (patch `0009`) and `/sys/class/leds/{red,green,blue}/brightness` (`system:system 0664`). |
| Bluetooth / Camera / GPS / Sensors / MTP | **Not implemented** | Hardware HALs are not yet wired up for `cactus`. |

---

## 6. Bring-Your-Own Samsung TouchWiz Firmware (Odin `.tar.md5` / `.zip`)

BackDroid supports transplanting a Samsung TouchWiz ARMv7 Odin firmware archive (`.tar`, `.tar.md5`, or `.zip`) without `sudo` or loop mounts:

```bash
./target/release/backdroid build \
  --source /path/to/samsung-firmware.tar.md5 \
  --target cactus \
  --kernel build/cactus-kernel/Image.gz-dtb \
  --sparse \
  --out-dir out/cactus-touchwiz
```

`backdroid-fw` verifies Odin MD5 trailers, unpacks ext4 or RFS/FAT images (including decoding Samsung `99 86 a7 df` RFS symlinks), strips conflicting vendor HALs/Knox/QEMU properties, overlays the BackDroid bare-metal ARMv7 shims + SwiftShader, runs the Zero-QEMU audit, and emits flashable images.

---

## 7. Rebuilding From Source & Running QEMU Verification

Always cap parallelism at `-j2` on low-core/low-RAM hosts:

```bash
# 1. Build Linux 4.9.337 (QEMU virt) and Pie/Q Linux 4.9.337 (cactus) ARM64 kernels
./scripts/build_qemu_kernel.sh
./scripts/build_cactus_pie_kernel.sh

# 2. Build bare-metal ARMv7 HAL shims & SwiftShader 4.0.0.4 (API 19 & 16)
./scripts/build_shims_armv7.sh "19 16"
./scripts/build_swiftshader_armv7.sh "19 16"
python3 ./scripts/audit_elf_symbols.py

# 3. Build BackDroid Rust CLI & run test suite
cargo build --release -j 2
cargo test --workspace -j 2

# 4. Build QEMU verification images (example: KitKat 4.4.2)
./target/release/backdroid build \
  --source aosp-kitkat \
  --target qemu-virt \
  --create-data-images \
  --system-size-mb 614 \
  --out-dir out/qemu-kk

# 5. Live-boot & capture screenshots in QEMU (-m 768M -smp 2)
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

---

## 8. Troubleshooting

| Symptom | Likely Cause | What to Check / Fix |
| :--- | :--- | :--- |
| Stuck on Redmi / Mi logo or immediate reboot to Fastboot | AVB still enforcing or mismatched `odmdtbo` | Reflash `vbmeta-disabled.img` with `--disable-verity --disable-verification`. Confirm stock `odmdtbo` was not overwritten. |
| Black screen after kernel logo, but ADB works | `mtkfb` stride/format or SurfaceFlinger crash | Run `adb logcat -d \| grep -E 'gralloc_backdroid|SurfaceFlinger|SwiftShader|FATAL|SIGBUS'`. Verify `line_length=2944`, `stride=736`. |
| Red and blue channels swapped | Framebuffer reports unexpected `var.red.offset`/`blue.offset` | Capture `adb shell cat /sys/class/graphics/fb0/bits_per_pixel` and `gralloc_backdroid` log line to verify `isHardwareFbBgra()` detection. |
| Bootloop during Zygote / `system_server` | Corrupted flash, dirty `/data`, or incompatible API shim | Run `fastboot erase userdata && fastboot erase cache`, verify `SHA256SUMS.txt`, and pull `adb logcat -d`. |
| Stuck at "Android" boot animation for > 5 min | First-boot `dexopt` or crash loop | Check `adb logcat -d` for `PackageManager` dexopt progress vs repeated `died` / `SIGSEGV` messages. |
| Jelly Bean falls back to PixelFlinger | Wrong `egl.cfg` line order | Ensure `egl.cfg` in `system/lib/egl/` has `0 0 android` **before** `0 1 swiftshader` on API 16. |
| `fastboot flash system` fails on size | Flashed raw `backdroid-system.img` instead of sparse | Use `backdroid-system.sparse.img` for `fastboot`, or use TWRP for raw `backdroid-system.img`. |
| `adb devices` shows nothing over USB | USB gadget config not bound on MT6761 | Try checking `dmesg` via UART/TWRP recovery log (`/sys/fs/pstore/console-ramoops*`) after rebooting to recovery. |

---

## 9. Restoring Stock MIUI

To revert the Redmi 6A (`cactus`) to stock MIUI:

1. **Fastboot ROM (recommended):**
   - Download the official Xiaomi Fastboot ROM for `cactus` (Global/China matching your device).
   - Boot the phone into Fastboot mode (**Volume Down + Power**).
   - Flash with **Mi Flash Tool** (select **clean all**, **not** "clean all and lock" until stock boots cleanly) or run the ROM's `flash_all.sh` / `flash_all.bat` script.
2. **Manual partition restore (if you backed up stock images):**
   ```bash
   fastboot flash vbmeta stock_vbmeta.img
   fastboot flash boot stock_boot.img
   fastboot flash system stock_system.img
   fastboot erase userdata
   fastboot erase cache
   fastboot reboot
   ```
3. **Hard brick / Fastboot unreachable (MT6761 BROM):**
   - Use **SP Flash Tool** (or an authorized MTK BROM tool) with the official `cactus` scatter file and stock Fastboot ROM images. Do **not** format `nvram`, `nvdata`, `persist`, or `proinfo` unless you have full backups of your device's IMEI/calibration partitions.
