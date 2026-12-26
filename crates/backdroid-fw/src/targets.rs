//! Target hardware profiles for BackDroid (`cactus` MT6761 & `qemu-virt`).
//!
//! `cactus` offsets verified against `.sources/device_certus64/BoardConfig.mk`.

use std::fmt;
use std::str::FromStr;

use serde::{Deserialize, Serialize};

/// Supported BackDroid target devices.
#[derive(Debug, Clone, Copy, PartialEq, Eq, Serialize, Deserialize)]
#[serde(rename_all = "kebab-case")]
pub enum TargetKind {
    Cactus,
    QemuVirt,
}

impl TargetKind {
    pub fn as_str(self) -> &'static str {
        match self {
            Self::Cactus => "cactus",
            Self::QemuVirt => "qemu-virt",
        }
    }

    pub fn ramdisk_filename(self) -> &'static str {
        match self {
            Self::Cactus => "ramdisk-cactus.img",
            Self::QemuVirt => "ramdisk-qemu.img",
        }
    }
}

impl fmt::Display for TargetKind {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        f.write_str(self.as_str())
    }
}

impl FromStr for TargetKind {
    type Err = String;

    fn from_str(s: &str) -> Result<Self, Self::Err> {
        match s.to_ascii_lowercase().as_str() {
            "cactus" | "mt6761" | "redmi6a" => Ok(Self::Cactus),
            "qemu-virt" | "qemu" | "virt" => Ok(Self::QemuVirt),
            other => Err(format!(
                "unknown target '{other}' (expected 'qemu-virt' or 'cactus')"
            )),
        }
    }
}

/// Hardware, boot-image, and init-glue profile for a BackDroid target.
#[derive(Debug, Clone, PartialEq, Eq, Serialize, Deserialize)]
pub struct TargetProfile {
    pub kind: TargetKind,
    pub name: &'static str,
    pub hardware: &'static str,
    pub lcd_width: u32,
    pub lcd_height: u32,
    pub lcd_density: u32,
    pub boot_base: u32,
    pub page_size: u32,
    pub kernel_offset: u32,
    pub ramdisk_offset: u32,
    pub second_offset: u32,
    pub tags_offset: u32,
    pub dtb_offset: u32,
    pub header_version: u32,
    pub cmdline: &'static str,
    pub fstab_name: &'static str,
    pub fstab_contents: &'static str,
    pub init_rc_name: &'static str,
    pub init_rc_contents: &'static str,
    pub ueventd_rc_name: &'static str,
    pub ueventd_rc_contents: &'static str,
    /// Optional helper script placed strictly inside the target ramdisk (never inside `system.img`).
    pub ramdisk_helper_script: Option<(&'static str, &'static str)>,
    pub needs_vbmeta_disabled: bool,
}

impl TargetProfile {
    pub fn for_kind(kind: TargetKind) -> Self {
        match kind {
            TargetKind::Cactus => Self::cactus(),
            TargetKind::QemuVirt => Self::qemu_virt(),
        }
    }

    /// Xiaomi Redmi 6A (`cactus`, MediaTek MT6761/MT6765).
    /// Load addresses and Android Boot Image v2 layout verified against live
    /// OrangeFox hardware probe (`stock-boot.img`: `header_version=2`,
    /// `page_size=2048`, kernel `0x40080000`, ramdisk `0x51b00000`,
    /// second `0x40f00000`, tags/dtb `0x47880000`, `dt_table`-wrapped FDT).
    pub fn cactus() -> Self {
        Self {
            kind: TargetKind::Cactus,
            name: "cactus",
            hardware: "mt6765",
            lcd_width: 720,
            lcd_height: 1440,
            lcd_density: 320,
            boot_base: 0x4007_8000,
            page_size: 2048,
            kernel_offset: 0x0000_8000,
            ramdisk_offset: 0x11a8_8000,
            second_offset: 0x00e8_8000,
            tags_offset: 0x0780_8000,
            dtb_offset: 0x0780_8000,
            header_version: 2,
            cmdline: "bootopt=64S3,32N2,64N2 console=tty0 enforcing=0 androidboot.hardware=mt6765 androidboot.selinux=permissive kpti=off printk.devkmsg=on loglevel=7 firmware_class.path=/vendor_fw/firmware",
            fstab_name: "fstab.mt6761",
            fstab_contents: CACTUS_FSTAB,
            init_rc_name: "init.mt6761.rc",
            init_rc_contents: CACTUS_INIT_RC,
            ueventd_rc_name: "ueventd.mt6761.rc",
            ueventd_rc_contents: CACTUS_UEVENTD_RC,
            ramdisk_helper_script: Some(("backdroid-usb.sh", CACTUS_USB_SH)),
            needs_vbmeta_disabled: true,
        }
    }

    /// Bare-metal-style QEMU `virt` ARM64 verification target (zero QEMU userspace in `system.img`).
    pub fn qemu_virt() -> Self {
        Self {
            kind: TargetKind::QemuVirt,
            name: "qemu-virt",
            hardware: "backdroid",
            lcd_width: 720,
            lcd_height: 1440,
            lcd_density: 320,
            boot_base: 0x4000_0000,
            page_size: 2048,
            kernel_offset: 0x0000_8000,
            ramdisk_offset: 0x0100_0000,
            second_offset: 0x00f0_0000,
            tags_offset: 0x0000_0100,
            dtb_offset: 0x0000_0100,
            header_version: 0,
            cmdline: "console=ttyAMA0,115200 androidboot.hardware=backdroid androidboot.selinux=permissive",
            fstab_name: "fstab.backdroid",
            fstab_contents: QEMU_VIRT_FSTAB,
            init_rc_name: "init.backdroid.rc",
            init_rc_contents: QEMU_VIRT_INIT_RC,
            ueventd_rc_name: "ueventd.backdroid.rc",
            ueventd_rc_contents: QEMU_VIRT_UEVENTD_RC,
            ramdisk_helper_script: Some(("backdroid-net.sh", QEMU_VIRT_NET_SH)),
            needs_vbmeta_disabled: false,
        }
    }
}

const CACTUS_FSTAB: &str = "\
# BackDroid fstab for Xiaomi Redmi 6A (cactus / MT6761/MT6765)
/dev/block/platform/bootdevice/by-name/system    /system   ext4   ro                           wait
/dev/block/platform/bootdevice/by-name/vendor    /vendor_fw           ext4   ro                           wait
/dev/block/platform/bootdevice/by-name/nvdata    /mnt/vendor/nvdata   ext4   ro                           wait
/dev/block/platform/bootdevice/by-name/nvcfg     /mnt/vendor/nvcfg    ext4   ro                           wait
/dev/block/platform/bootdevice/by-name/protect1  /mnt/vendor/protect_f ext4  ro                           wait
/dev/block/platform/bootdevice/by-name/protect2  /mnt/vendor/protect_s ext4  ro                           wait
/dev/block/platform/bootdevice/by-name/cache     /cache    ext4   noatime,nosuid,nodev         wait
/dev/block/platform/bootdevice/by-name/userdata  /data     ext4   noatime,nosuid,nodev         wait
";

const CACTUS_USB_SH: &str = "\
#!/system/bin/sh
# Strictly inside ramdisk-cactus.img (never in system.img).
# Wait for adbd to write FunctionFS descriptors and for musb-hdrc UDC.
i=0
while [ \"$i\" -lt 15 ]; do
    udc=\"\"
    for u in /sys/class/udc/*; do
        if [ -e \"$u\" ]; then
            udc=\"${u##*/}\"
            break
        fi
    done
    if [ -n \"$udc\" ] && [ -e /dev/usb-ffs/adb/ep1 ]; then
        echo \"$udc\" > /config/usb_gadget/g1/UDC
        exit 0
    fi
    i=$((i + 1))
    sleep 1
done
# Fallback attempt even if ep1 naming differs
for u in /sys/class/udc/*; do
    if [ -e \"$u\" ]; then
        echo \"${u##*/}\" > /config/usb_gadget/g1/UDC
        exit 0
    fi
done
exit 1
";

const CACTUS_INIT_RC: &str = "\
# BackDroid bare-metal init for Xiaomi Redmi 6A (cactus / MT6761/MT6765)

on early-init
    mount debugfs debugfs /sys/kernel/debug
    setprop qemu.hw.mainkeys 0

on init
    mkdir /vendor_fw 0755 root root
    mkdir /mnt/vendor 0755 root root
    mkdir /mnt/vendor/nvdata 0755 root root
    mkdir /mnt/vendor/nvcfg 0755 root root
    mkdir /mnt/vendor/protect_f 0755 root root
    mkdir /mnt/vendor/protect_s 0755 root root
    mkdir /mnt/media_rw/sdcard 0700 media_rw media_rw
    mkdir /storage/sdcard 0555 root root
    export EXTERNAL_STORAGE /storage/sdcard
    symlink /storage/sdcard /sdcard
    symlink /storage/sdcard /mnt/sdcard

    mount configfs none /config
    mkdir /config/usb_gadget/g1 0770 shell shell
    write /config/usb_gadget/g1/idVendor 0x18d1
    write /config/usb_gadget/g1/idProduct 0xd001
    write /config/usb_gadget/g1/bcdDevice 0x0223
    write /config/usb_gadget/g1/bcdUSB 0x0200
    mkdir /config/usb_gadget/g1/strings/0x409 0770 shell shell
    write /config/usb_gadget/g1/strings/0x409/serialnumber ${ro.serialno}
    write /config/usb_gadget/g1/strings/0x409/manufacturer Xiaomi
    write /config/usb_gadget/g1/strings/0x409/product BackDroid-cactus
    mkdir /config/usb_gadget/g1/configs/b.1 0770 shell shell
    mkdir /config/usb_gadget/g1/configs/b.1/strings/0x409 0770 shell shell
    write /config/usb_gadget/g1/configs/b.1/MaxPower 500
    write /config/usb_gadget/g1/configs/b.1/strings/0x409/configuration adb
    mkdir /config/usb_gadget/g1/functions/ffs.adb
    symlink /config/usb_gadget/g1/functions/ffs.adb /config/usb_gadget/g1/configs/b.1/f1

    mkdir /dev/usb-ffs 0770 shell shell
    mkdir /dev/usb-ffs/adb 0770 shell shell
    mount functionfs adb /dev/usb-ffs/adb uid=2000,gid=2000

on fs
    mount_all /fstab.mt6761

on post-fs-data
    mkdir /data/misc/wifi 0770 wifi wifi
    mkdir /data/misc/wifi/sockets 0770 wifi wifi
    mkdir /data/misc/wifi/wpa_supplicant 0770 wifi wifi
    mkdir /data/misc/dhcp 0770 dhcp dhcp
    chown dhcp dhcp /data/misc/dhcp
    mkdir /data/system 0775 system system
    rm /data/system/wpa_supplicant/wlan0
    rmdir /data/system/wpa_supplicant
    mkdir /data/nvram_overlay 0770 radio radio
    mkdir /data/nvram_overlay/nvdata 0770 radio radio
    mkdir /data/nvram_overlay/nvdata/md 0770 radio radio
    mkdir /data/nvram_overlay/protect_f 0770 radio radio
    mkdir /data/nvram_overlay/protect_f/md 0770 radio radio
    mkdir /data/nvram_overlay/protect_s 0770 radio radio
    mkdir /data/nvram_overlay/protect_s/md 0770 radio radio

on boot
    mkdir /dev/radio 0755 radio radio
    setprop rild.libpath /system/lib/libreference-ril.so
    setprop rild.libargs \"-d /dev/radio/at0\"
    setprop ro.setupwizard.mode DISABLED
    setprop persist.sys.usb.config adb
    setprop ro.adb.secure 0
    setprop wifi.interface wlan0
    write /sys/module/firmware_class/parameters/path /vendor_fw/firmware
    chown system system /sys/class/leds/lcd-backlight/brightness
    chmod 0664 /sys/class/leds/lcd-backlight/brightness
    chown system system /sys/class/leds/red/brightness
    chmod 0664 /sys/class/leds/red/brightness
    chown system system /sys/class/leds/green/brightness
    chmod 0664 /sys/class/leds/green/brightness
    chown system system /sys/class/leds/blue/brightness
    chmod 0664 /sys/class/leds/blue/brightness
    chown system system /sys/class/timed_output/vibrator/enable
    chmod 0664 /sys/class/timed_output/vibrator/enable
    chown wifi wifi /dev/wmtWifi
    chmod 0660 /dev/wmtWifi
    write /sys/devices/system/cpu/cpufreq/interactive/go_hispeed_load 55
    write /sys/devices/system/cpu/cpufreq/interactive/target_loads 65
    write /sys/devices/system/cpu/cpufreq/interactive/io_is_busy 1
    write /sys/devices/system/cpu/cpufreq/interactive/above_hispeed_delay 10000
    start adbd
    start backdroid-usb
    start backdroid-wmt
    start ccci_mdinit

on property:vendor.mtk.md1.status=ready
    start ril-daemon

on property:vendor.connsys.driver.ready=yes
    write /dev/wmtWifi 1

on property:wlan.driver.status=ok
    write /dev/wmtWifi 1

service backdroid-usb /system/bin/sh /backdroid-usb.sh
    class main
    user root
    group root
    oneshot

service backdroid-wmt /system/bin/backdroid-wmt-init
    class main
    user root
    group system wifi

service ccci_mdinit /system/bin/ccci_mdinit
    class main
    user root
    group radio system

service wpa_supplicant /system/bin/wpa_supplicant \
    -iwlan0 -Dnl80211 -c/data/misc/wifi/wpa_supplicant.conf \
    -I/system/etc/wifi/wpa_supplicant.conf \
    -O/data/misc/wifi/wpa_supplicant -e/data/misc/wifi/entropy.bin \
    -g@android:wpa_wlan0
    class main
    socket wpa_wlan0 dgram 660 wifi wifi
    disabled
    oneshot

service dhcpcd_wlan0 /system/bin/dhcpcd -aABDKL
    class late_start
    disabled
    oneshot

service iprenew_wlan0 /system/bin/dhcpcd -n
    class late_start
    disabled
    oneshot
";

const CACTUS_UEVENTD_RC: &str = "\
# BackDroid ueventd permissions for cactus (MT6761)
/dev/graphics/fb0         0666   root       graphics
/dev/graphics/*           0660   root       graphics
/dev/binder               0666   root       root
/dev/ashmem               0666   root       root
/dev/alarm                0664   system     radio
/dev/log/*                0666   root       log
/dev/input/*              0660   root       input
/dev/snd/*                0660   system     audio
/dev/wmtdetect            0660   system     system
/dev/stpwmt               0660   system     system
/dev/wmtWifi              0660   wifi       wifi
/dev/ccci_*               0660   radio      radio
/dev/ttyC*                0660   radio      radio
/dev/block/platform/bootdevice/by-name/* 0660 root system
";

const QEMU_VIRT_FSTAB: &str = "\
# BackDroid fstab for qemu-virt (strictly inside ramdisk-qemu.img)
/dev/block/vda    /system   ext4   ro                                                    wait
/dev/block/vdb    /data     ext4   noatime,nosuid,nodev,nomblk_io_submit,errors=panic    wait
/dev/block/vdc    /cache    ext4   noatime,nosuid,nodev,nomblk_io_submit,errors=panic    wait
";

const QEMU_VIRT_NET_SH: &str = "\
#!/system/bin/sh
/system/bin/ifconfig eth0 10.0.2.15 netmask 255.255.255.0 up
/system/bin/route add default gw 10.0.2.2 dev eth0
/system/bin/setprop net.dns1 10.0.2.3
/system/bin/setprop net.eth0.gw 10.0.2.2
/system/bin/setprop net.eth0.dns1 10.0.2.3
";

const QEMU_VIRT_INIT_RC: &str = "\
# BackDroid init for qemu-virt (strictly inside ramdisk-qemu.img; zero QEMU deps in system.img)

on early-init
    mount debugfs debugfs /sys/kernel/debug

on init
    mkdir /vendor_fw 0755 root root
    mkdir /mnt/vendor 0755 root root
    mkdir /mnt/vendor/nvdata 0755 root root
    mkdir /mnt/vendor/nvcfg 0755 root root
    mkdir /mnt/vendor/protect_f 0755 root root
    mkdir /mnt/vendor/protect_s 0755 root root
    mkdir /mnt/media_rw/sdcard 0700 media_rw media_rw
    mkdir /storage/sdcard 0555 root root
    export EXTERNAL_STORAGE /storage/sdcard
    symlink /storage/sdcard /sdcard
    symlink /storage/sdcard /mnt/sdcard

on fs
    mount_all /fstab.backdroid

on boot
    setprop net.eth0.gw 10.0.2.2
    setprop net.eth0.dns1 10.0.2.3
    setprop net.dns1 10.0.2.3
    setprop ro.radio.noril yes
    setprop ro.setupwizard.mode DISABLED
    setprop persist.sys.usb.config adb
    setprop ro.adb.secure 0
    setprop service.adb.tcp.port 5555
    start backdroid-net
    start adbd

service backdroid-net /system/bin/sh /backdroid-net.sh
    class main
    user root
    group root
    oneshot
";

const QEMU_VIRT_UEVENTD_RC: &str = "\
# BackDroid ueventd permissions for qemu-virt (strictly inside ramdisk-qemu.img)
/dev/graphics/fb0         0666   root       graphics
/dev/graphics/*           0660   root       graphics
/dev/dri/*                0666   root       graphics
/dev/binder               0666   root       root
/dev/ashmem               0666   root       root
/dev/alarm                0664   system     radio
/dev/log/*                0666   root       log
/dev/input/*              0666   root       input
/dev/ttyAMA*              0666   system     system
/dev/block/vd*            0660   root       system
";

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn cactus_profile_matches_boardconfig() {
        let p = TargetProfile::cactus();
        assert_eq!(p.boot_base, 0x4007_8000);
        assert_eq!(p.page_size, 2048);
        assert_eq!(p.kernel_offset, 0x0000_8000);
        assert_eq!(p.ramdisk_offset, 0x11a8_8000);
        assert_eq!(p.second_offset, 0x00e8_8000);
        assert_eq!(p.tags_offset, 0x0780_8000);
        assert_eq!(p.header_version, 2);
        assert!(p.cmdline.contains("bootopt=64S3,32N2,64N2"));
        assert!(p.cmdline.contains("enforcing=0"));
        assert!(p.cmdline.contains("androidboot.hardware=mt6765"));
        assert!(p.cmdline.contains("kpti=off"));
        assert!(p.cmdline.contains("printk.devkmsg=on"));
        assert!(p.cmdline.contains("loglevel=7"));
        assert!(p.cmdline.contains("firmware_class.path=/vendor_fw/firmware"));
        assert!(p.fstab_contents.contains("/vendor_fw"));
        assert!(p.fstab_contents.contains("/mnt/vendor/nvdata"));
        assert!(p.init_rc_contents.contains("backdroid-wmt"));
        assert!(p.init_rc_contents.contains("ccci_mdinit"));
        assert!(p.init_rc_contents.contains("wpa_supplicant"));
        assert!(p.init_rc_contents.contains("-O/data/misc/wifi/wpa_supplicant"));
        assert!(p.init_rc_contents.contains("-g@android:wpa_wlan0"));
        assert!(p.init_rc_contents.contains("rmdir /data/system/wpa_supplicant"));
        assert!(!p.init_rc_contents.contains("mkdir /data/system/wpa_supplicant"));
        assert!(p.ueventd_rc_contents.contains("/dev/snd/*"));
        assert!(p.ueventd_rc_contents.contains("/dev/ttyC*"));
        assert!(!p.fstab_contents.contains("nomblk_io_submit"));
        assert!(!p.fstab_contents.contains("errors=panic"));
        assert!(!p.init_rc_contents.contains("service.adb.tcp.port"));
        assert!(p.init_rc_contents.contains("mount configfs none /config"));
        assert!(p.init_rc_contents.contains("mount functionfs adb /dev/usb-ffs/adb uid=2000,gid=2000"));
        assert!(p.init_rc_contents.contains("start backdroid-usb"));
        assert_eq!(
            p.ramdisk_helper_script.map(|(n, _)| n),
            Some("backdroid-usb.sh")
        );
        assert!(p.needs_vbmeta_disabled);
    }

    #[test]
    fn qemu_virt_profile_isolates_glue_to_ramdisk() {
        let p = TargetProfile::qemu_virt();
        assert_eq!(p.hardware, "backdroid");
        assert!(p.fstab_contents.contains("/dev/block/vda"));
        assert!(p.fstab_contents.contains("/dev/block/vdb"));
        assert!(p.fstab_contents.contains("/dev/block/vdc"));
        assert!(p.init_rc_contents.contains("service.adb.tcp.port 5555"));
        assert!(p.init_rc_contents.contains("start adbd"));
        assert!(p.ramdisk_helper_script.is_some());
        assert!(!p.needs_vbmeta_disabled);
    }
}
