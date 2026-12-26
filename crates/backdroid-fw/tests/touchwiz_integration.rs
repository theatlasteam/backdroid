//! Integration tests for BackDroid pure-Rust firmware & transplant engine.

use std::collections::HashMap;
use std::fs::{self, File};
use std::io::Write;
use std::path::Path;
use std::process::Command;

use backdroid_fw::pure_fs::pack_host_dir_to_ext4;
use backdroid_fw::{
    BackdroidBuildConfig, BootImgBuildParams, Md5Status, PIT_MAGIC, RFS_SYMLINK_MAGIC,
    RamdiskArchive, SWIFTSHADER_EGL_CFG, TargetKind, TransplantSource, audit_system_image,
    build_backdroid_images, build_boot_img, encode_sparse_image, inspect_firmware,
    parse_boot_img_header, parse_pit_header, read_ext4_file, unsparse_image,
};
use md5::{Digest, Md5};

fn create_dummy_shims(dir: &Path) {
    fs::create_dir_all(dir.join("egl")).unwrap();
    fs::create_dir_all(dir.join("hw")).unwrap();
    fs::write(dir.join("egl/egl.cfg"), SWIFTSHADER_EGL_CFG).unwrap();
    for f in [
        "egl/libEGL_swiftshader.so",
        "egl/libGLESv1_CM_swiftshader.so",
        "egl/libGLESv2_swiftshader.so",
        "hw/gralloc.default.so",
        "hw/audio.primary.default.so",
        "hw/audio_policy.default.so",
        "hw/lights.default.so",
        "hw/power.default.so",
    ] {
        fs::write(dir.join(f), format!("SHIM:{f}")).unwrap();
    }
}

fn write_tar_md5(entries: &[(&str, &[u8])], out_path: &Path) {
    let mut tar_bytes = Vec::new();
    {
        let mut builder = tar::Builder::new(&mut tar_bytes);
        for &(name, data) in entries {
            let mut hdr = tar::Header::new_gnu();
            hdr.set_size(data.len() as u64);
            hdr.set_mode(0o644);
            hdr.set_cksum();
            builder.append_data(&mut hdr, name, data).unwrap();
        }
        builder.finish().unwrap();
    }
    let digest = Md5::digest(&tar_bytes);
    let mut hex = String::with_capacity(32);
    for b in digest {
        use std::fmt::Write as _;
        let _ = write!(hex, "{b:02x}");
    }
    let fname = out_path.file_name().unwrap().to_string_lossy();
    let mut f = File::create(out_path).unwrap();
    f.write_all(&tar_bytes).unwrap();
    writeln!(f, "{hex}  {fname}").unwrap();
    f.flush().unwrap();
}

fn make_rfs_symlink_stub(target: &str) -> Vec<u8> {
    let mut stub = Vec::new();
    stub.extend_from_slice(&RFS_SYMLINK_MAGIC);
    stub.extend_from_slice(&[0x64, 0x00]);
    stub.extend_from_slice(&(target.len() as u16).to_le_bytes());
    for u in target.encode_utf16() {
        stub.extend_from_slice(&u.to_le_bytes());
    }
    stub.extend_from_slice(&[0x00, 0x00]);
    stub
}

/// Builds a genuine FAT16 filesystem image in pure Rust using `fatfs` (supports
/// LFNs like `build.prop`, `twframework.jar`, `libEGL_mali.so`, etc.).
fn build_minimal_fat16_image(files: &[(&str, &[u8])]) -> Vec<u8> {
    use std::io::{Cursor, Write as _};
    let mut img = vec![0u8; 4 * 1024 * 1024]; // 4 MiB FAT16
    {
        let mut cur = Cursor::new(&mut img[..]);
        fatfs::format_volume(
            &mut cur,
            fatfs::FormatVolumeOptions::new().volume_label(*b"BACKDROID  "),
        )
        .unwrap();
        cur.set_position(0);
        let fs = fatfs::FileSystem::new(cur, fatfs::FsOptions::new()).unwrap();
        let root = fs.root_dir();
        for &(rel_path, data) in files {
            let parts: Vec<&str> = rel_path.split('/').collect();
            let mut dir = root.clone();
            for part in &parts[..parts.len() - 1] {
                dir = dir.create_dir(part).unwrap();
            }
            let mut f = dir.create_file(parts[parts.len() - 1]).unwrap();
            f.write_all(data).unwrap();
        }
        drop(root);
        fs.unmount().unwrap();
    }
    img
}

#[test]
fn pit_header_parse_roundtrip() {
    let mut pit = vec![0u8; 28];
    pit[0..4].copy_from_slice(&PIT_MAGIC.to_le_bytes());
    pit[4..8].copy_from_slice(&14u32.to_le_bytes());
    pit[8..13].copy_from_slice(b"GANG\0");
    pit[16..23].copy_from_slice(b"KOT49H\0");

    let parsed = parse_pit_header(&pit).unwrap();
    assert_eq!(parsed.magic, PIT_MAGIC);
    assert_eq!(parsed.entry_count, 14);
    assert_eq!(parsed.gang_name, "GANG");
    assert_eq!(parsed.project_name, "KOT49H");
}

#[test]
fn synthetic_touchwiz_kk_ext4_odin_transplant_cactus() {
    // Needs the git-ignored local AOSP base in `.sources/`; skip on CI.
    if std::env::var_os("CI").is_some() {
        return;
    }
    let tmp = std::env::temp_dir().join(format!("backdroid-it-tw-kk-{}", std::process::id()));
    let _ = fs::remove_dir_all(&tmp);
    fs::create_dir_all(&tmp).unwrap();

    // Build synthetic TouchWiz KitKat ext4 system tree
    let sys_src = tmp.join("sys-src");
    fs::create_dir_all(sys_src.join("bin")).unwrap();
    fs::create_dir_all(sys_src.join("framework")).unwrap();
    fs::create_dir_all(sys_src.join("lib/egl")).unwrap();
    fs::create_dir_all(sys_src.join("lib/hw")).unwrap();

    fs::write(
        sys_src.join("build.prop"),
        "\
ro.build.version.sdk=19
ro.build.version.release=4.4.2
ro.product.model=SM-G355H
ro.product.manufacturer=samsung
ro.config.knox=1
ro.config.tima=1
ro.kernel.qemu=1
rild.libpath=/system/lib/libsec-ril.so
",
    )
    .unwrap();
    fs::write(sys_src.join("bin/qemud"), b"QEMU").unwrap();
    fs::write(sys_src.join("lib/libsec-ril.so"), b"RIL").unwrap();
    fs::write(sys_src.join("lib/egl/libEGL_mali.so"), b"MALI").unwrap();
    fs::write(sys_src.join("lib/hw/gralloc.exynos4.so"), b"EXYNOS").unwrap();
    fs::write(sys_src.join("lib/hw/gralloc.goldfish.so"), b"GF").unwrap();
    fs::write(sys_src.join("framework/twframework.jar"), b"TWJAR").unwrap();
    fs::write(sys_src.join("framework/services.jar"), b"MY_PID_GUARD_SM_G355H_BODY").unwrap();
    fs::write(sys_src.join("bin/toolbox"), b"TB").unwrap();
    let mut symlinks = HashMap::new();
    symlinks.insert("bin/ls".into(), "toolbox".to_string());

    let raw_sys = tmp.join("system.raw.img");
    pack_host_dir_to_ext4(&sys_src, &raw_sys, 16, &symlinks).unwrap();
    let sparse_sys = tmp.join("system.img");
    encode_sparse_image(&raw_sys, &sparse_sys, 4096).unwrap();

    // Build synthetic TouchWiz boot.img containing 22-jar BOOTCLASSPATH in init.environ.rc
    let tw_bcp = (1..=22)
        .map(|i| format!("/system/framework/tw_{i}.jar"))
        .collect::<Vec<_>>()
        .join(":");
    let mut tw_rd = RamdiskArchive::new();
    tw_rd.set_file(
        "init.environ.rc",
        format!("on init\n    export BOOTCLASSPATH {tw_bcp}\n").into_bytes(),
        0o750,
        0,
        0,
    );
    let tw_rd_gz = tw_rd.to_gzip_bytes().unwrap();
    let tw_boot = build_boot_img(&BootImgBuildParams {
        base: 0x1000_0000,
        kernel_offset: 0x8000,
        ramdisk_offset: 0x0100_0000,
        second_offset: 0x00f0_0000,
        tags_offset: 0x0000_0100,
        dtb_offset: 0x0000_0100,
        page_size: 2048,
        header_version: 0,
        os_version: 0,
        board_name: "SM-G355H".to_string(),
        cmdline: "console=null".to_string(),
        kernel: vec![0x11; 4096],
        ramdisk: tw_rd_gz,
        second: None,
        dtb: None,
    })
    .unwrap();

    // Write Odin .tar.md5
    let sparse_bytes = fs::read(&sparse_sys).unwrap();
    let odin_path = tmp.join("AP_G355HXXU0ANI1_HOME.tar.md5");
    write_tar_md5(&[("boot.img", &tw_boot), ("system.img", &sparse_bytes)], &odin_path);

    let pkg = inspect_firmware(&odin_path).unwrap();
    assert!(matches!(pkg.md5_status, Md5Status::Valid { .. }));
    assert!(pkg.has_bootable_system_partition());

    let shims_dir = tmp.join("shims-api19");
    create_dummy_shims(&shims_dir);
    let dummy_kernel = tmp.join("Image");
    fs::write(&dummy_kernel, vec![0x55; 8192]).unwrap();

    let out_dir = tmp.join("out-cactus");
    let cfg = BackdroidBuildConfig {
        source: TransplantSource::OdinFirmware(odin_path),
        target: TargetKind::Cactus,
        out_dir: out_dir.clone(),
        kernel_path: Some(dummy_kernel),
        shims_dir: Some(shims_dir),
        emit_sparse: true,
        create_data_images: false,
        system_size_mb: Some(24),
        allow_download_base: false,
    };

    let manifest = build_backdroid_images(&cfg, &mut |_| {}).unwrap();
    assert!(manifest.audit.passed);
    assert_eq!(manifest.api_level, 19);
    assert!(manifest.is_touchwiz);
    assert!(manifest.services_jar_patched);
    assert_eq!(manifest.shims_overlaid, 9);
    assert_eq!(manifest.bootclasspath_patched.as_deref(), Some("init.environ.rc"));

    let out_sys = out_dir.join("backdroid-system.img");
    let prop = String::from_utf8(read_ext4_file(&out_sys, "/build.prop").unwrap()).unwrap();
    assert!(prop.contains("ro.product.model=SM-G355H"));
    assert!(prop.contains("ro.config.knox=0"));
    assert!(prop.contains("ro.config.tima=0"));
    assert!(prop.contains("ro.setupwizard.mode=DISABLED"));
    assert!(!prop.contains("ro.kernel.qemu"));
    assert!(!prop.contains("ro.radio.noril=yes"));
    assert!(!prop.contains("libsec-ril.so"));
    assert!(prop.contains("rild.libpath=/system/lib/libreference-ril.so"));
    assert!(prop.contains("rild.libargs=-d /dev/radio/at0"));
    assert!(read_ext4_file(&out_sys, "/lib/egl/libEGL_mali.so").is_err());
    assert!(read_ext4_file(&out_sys, "/lib/hw/gralloc.exynos4.so").is_err());
    assert!(read_ext4_file(&out_sys, "/lib/libsec-ril.so").is_err());
    assert!(read_ext4_file(&out_sys, "/bin/qemud").is_err());
    assert!(read_ext4_file(&out_sys, "/lib/hw/audio_policy.default.so").is_ok());

    let svc = read_ext4_file(&out_sys, "/framework/services.jar").unwrap();
    assert!(svc.windows(b"MY_PID_GUARD_DISABLED".len()).any(|w| w == b"MY_PID_GUARD_DISABLED"));

    // Verify BOOTCLASSPATH preserved in ramdisk-cactus.img
    let out_rd = RamdiskArchive::read_from_file(&out_dir.join("ramdisk-cactus.img")).unwrap();
    assert_eq!(out_rd.extract_bootclasspath().as_deref(), Some(tw_bcp.as_str()));
    assert!(out_rd.contains("config"));
    assert!(out_rd.contains("fstab.mt6761"));
    assert!(out_rd.contains("init.mt6761.rc"));
    assert!(out_rd.contains("ueventd.mt6761.rc"));
    assert!(out_rd.contains("fstab.mt6765"));
    assert!(out_rd.contains("init.mt6765.rc"));
    assert!(out_rd.contains("ueventd.mt6765.rc"));
    assert!(out_rd.contains("backdroid-usb.sh"));
    assert_eq!(
        out_rd.get_entry("backdroid-usb.sh").unwrap().mode & 0o7777,
        0o755
    );
    let init_65 = String::from_utf8(out_rd.get_file("init.mt6765.rc").unwrap().to_vec()).unwrap();
    assert!(init_65.contains("mount_all /fstab.mt6765"));
    assert!(!init_65.contains("service.adb.tcp.port"));
    assert!(read_ext4_file(&out_sys, "/backdroid-usb.sh").is_err());
    assert!(!out_rd.contains("init.ranchu.rc"));
    assert!(!out_rd.contains("init.goldfish.rc"));

    // Verify cactus boot.img v2 offsets & vbmeta-disabled.img AVB0 flags=3
    let boot_bytes = fs::read(out_dir.join("backdroid-boot.img")).unwrap();
    let bhdr = parse_boot_img_header(&boot_bytes).unwrap();
    assert_eq!(bhdr.header_version, 2);
    assert_eq!(bhdr.kernel_addr, 0x4007_8000 + 0x0000_8000);
    assert_eq!(bhdr.ramdisk_addr, 0x4007_8000 + 0x11a8_8000);
    assert_eq!(bhdr.tags_addr, 0x4007_8000 + 0x0780_8000);

    let vbmeta = fs::read(out_dir.join("vbmeta-disabled.img")).unwrap();
    assert_eq!(vbmeta.len(), 4096);
    assert_eq!(&vbmeta[0..4], b"AVB0");
    assert_eq!(u32::from_be_bytes(vbmeta[120..124].try_into().unwrap()), 3);

    // Verify sparse image round-trip matches raw image identically
    let decoded_raw = tmp.join("decoded.img");
    unsparse_image(&out_dir.join("backdroid-system.sparse.img"), &decoded_raw).unwrap();
    assert_eq!(fs::read(&decoded_raw).unwrap(), fs::read(&out_sys).unwrap());

    // Verify e2fsck -fn clean!
    if Path::new("/sbin/e2fsck").is_file() {
        let status = Command::new("/sbin/e2fsck")
            .args(["-fn"])
            .arg(&out_sys)
            .status()
            .unwrap();
        assert!(status.success(), "e2fsck -fn failed on cactus backdroid-system.img");
    }

    let _ = fs::remove_dir_all(&tmp);
}

#[test]
fn synthetic_touchwiz_jb_rfs_odin_transplant_qemu_virt() {
    // Needs the git-ignored local AOSP base in `.sources/`; skip on CI.
    if std::env::var_os("CI").is_some() {
        return;
    }
    let tmp = std::env::temp_dir().join(format!("backdroid-it-tw-rfs-{}", std::process::id()));
    let _ = fs::remove_dir_all(&tmp);
    fs::create_dir_all(&tmp).unwrap();

    let rfs_prop = b"\
ro.build.version.sdk=16
ro.build.version.release=4.1.2
ro.product.model=GT-S5360-TEST
ro.product.manufacturer=samsung
ro.kernel.qemu=1
";
    let stub = make_rfs_symlink_stub("toolbox");
    let fat_img = build_minimal_fat16_image(&[
        ("build.prop", rfs_prop),
        ("bin/toolbox", b"TB"),
        ("bin/sh", &stub),
        ("lib/egl/libEGL_mali.so", b"MALI"),
        ("lib/libsec-ril.so", b"RIL"),
        ("bin/qemud", b"QEMU"),
        ("framework/core.jar", b"CORE"),
        ("framework/twframework.jar", b"TW"),
    ]);

    // Write Odin .tar.md5 (no boot.img -> synthesize BOOTCLASSPATH from /framework)
    let odin_path = tmp.join("AP_JB_RFS.tar.md5");
    write_tar_md5(&[("system.img", &fat_img)], &odin_path);

    let shims_dir = tmp.join("shims-api16");
    create_dummy_shims(&shims_dir);

    let out_dir = tmp.join("out-qemu-rfs");
    let cfg = BackdroidBuildConfig {
        source: TransplantSource::OdinFirmware(odin_path),
        target: TargetKind::QemuVirt,
        out_dir: out_dir.clone(),
        kernel_path: None,
        shims_dir: Some(shims_dir),
        emit_sparse: false,
        create_data_images: true,
        system_size_mb: Some(32),
        allow_download_base: false,
    };

    let manifest = build_backdroid_images(&cfg, &mut |_| {}).unwrap();
    assert!(manifest.audit.passed);
    assert!(manifest.symlinks_decoded >= 1);
    assert_eq!(manifest.api_level, 16);
    assert!(manifest.is_touchwiz);
    assert!(manifest.bootclasspath_patched.is_some());

    let out_sys = out_dir.join("backdroid-system.img");
    let audit = audit_system_image(&out_sys).unwrap();
    assert!(audit.passed);

    // Check RFS symlink survived in ext4
    let fs_view = ext4_view::Ext4::load_from_path(&out_sys).unwrap();
    let link_target = fs_view.read_link("/bin/sh").unwrap();
    assert_eq!(link_target.as_ref(), b"toolbox");

    // Verify qemu-virt ramdisk has network glue strictly inside ramdisk (not system.img)
    assert!(!fs_view.exists("/backdroid-net.sh").unwrap());
    let rd = RamdiskArchive::read_from_file(&out_dir.join("ramdisk-qemu.img")).unwrap();
    assert!(rd.contains("fstab.backdroid"));
    assert!(rd.contains("init.backdroid.rc"));
    assert!(rd.contains("ueventd.backdroid.rc"));
    assert!(rd.contains("backdroid-net.sh"));
    assert!(!rd.contains("init.ranchu.rc"));
    assert!(!rd.contains("init.goldfish.rc"));

    if Path::new("/sbin/e2fsck").is_file() {
        for img_name in ["backdroid-system.img", "userdata.img", "cache.img"] {
            let status = Command::new("/sbin/e2fsck")
                .args(["-fn"])
                .arg(out_dir.join(img_name))
                .status()
                .unwrap();
            assert!(status.success(), "e2fsck -fn failed on {img_name}");
        }
    }

    let _ = fs::remove_dir_all(&tmp);
}
