//! BackDroid bare-metal Android transplant pipeline.
//!
//! Converts AOSP KitKat/Jelly Bean bases or Samsung TouchWiz Odin firmware
//! archives (both ext4 and FAT32/RFS) into 100% QEMU-free bare-metal Android
//! images using SwiftShader software GLES/EGL + `fb0` gralloc + minimal HAL
//! shims.
//!
//! RFS symlink decoder adapted from `theatlasteam/wizard` (MIT License).

use std::collections::{HashMap, HashSet};
use std::fs::{self, File};
use std::io::Read;
use std::path::{Path, PathBuf};

use serde::{Deserialize, Serialize};
use sha2::{Digest, Sha256};

use crate::aosp_base::ensure_aosp_base;
use crate::bootimg::{
    BootImgBuildParams, build_boot_img, extract_appended_fdt, wrap_dtb_in_dt_table,
    write_disabled_vbmeta,
};
use crate::extract::{extract_firmware, unpack_boot_img, unsparse_image};
use crate::odin::inspect_firmware;
use crate::pure_fs::{
    Ext4EntryKind, create_empty_ext4_image, is_conflicting_vendor_hal, list_ext4_entries,
    pack_host_dir_to_ext4, read_ext4_file, rebuild_transplanted_ext4_system_filtered,
    unpack_fat_rfs_image,
};
use crate::ramdisk::RamdiskArchive;
use crate::sparse::{DEFAULT_SPARSE_BLOCK_SIZE, encode_sparse_image, is_sparse_image};
use crate::targets::{TargetKind, TargetProfile};
use crate::{FirmwareError, PartitionKind};

/// 4-byte magic header marking a Samsung RFS symlink stub inside FAT32/RFS images.
pub const RFS_SYMLINK_MAGIC: [u8; 4] = [0x99, 0x86, 0xa7, 0xdf];

/// Maximum stub file size inspected when decoding Samsung RFS symlinks.
pub(crate) const RFS_SYMLINK_MAX_BYTES: usize = 1024;

/// Default bare-metal `egl.cfg` content selecting SwiftShader with Android fallback.
pub const SWIFTSHADER_EGL_CFG: &str = "0 1 swiftshader\n0 0 android\n";

/// Required bare-metal graphics files verified by [`audit_system_image`].
pub const REQUIRED_SHIM_FILES: &[&str] = &[
    "lib/egl/egl.cfg",
    "lib/egl/libEGL_swiftshader.so",
    "lib/egl/libGLESv1_CM_swiftshader.so",
    "lib/egl/libGLESv2_swiftshader.so",
    "lib/hw/gralloc.default.so",
];

/// Full list of bare-metal shim files expected under `build/shims/api{19,16}/{egl,hw}/`.
const SHIM_LAYOUT: &[(&str, &str)] = &[
    ("egl/egl.cfg", "lib/egl/egl.cfg"),
    ("egl/libEGL_swiftshader.so", "lib/egl/libEGL_swiftshader.so"),
    (
        "egl/libGLESv1_CM_swiftshader.so",
        "lib/egl/libGLESv1_CM_swiftshader.so",
    ),
    (
        "egl/libGLESv2_swiftshader.so",
        "lib/egl/libGLESv2_swiftshader.so",
    ),
    ("hw/gralloc.default.so", "lib/hw/gralloc.default.so"),
    (
        "hw/audio.primary.default.so",
        "lib/hw/audio.primary.default.so",
    ),
    (
        "hw/audio_policy.default.so",
        "lib/hw/audio_policy.default.so",
    ),
    ("hw/lights.default.so", "lib/hw/lights.default.so"),
    ("hw/power.default.so", "lib/hw/power.default.so"),
];

/// Ext4 superblock magic (`0xEF53`) little-endian byte offset.
const EXT4_MAGIC_OFFSET: usize = 0x438;

/// Default size of generated `userdata.img` in MiB (`qemu-virt`).
const DEFAULT_USERDATA_SIZE_MB: u32 = 256;

/// Default size of generated `cache.img` in MiB (`qemu-virt`).
const DEFAULT_CACHE_SIZE_MB: u32 = 64;

/// Default size of generated `userdata.img` in MiB for `cactus` (fits inside ~24.4 GiB partition).
const CACTUS_USERDATA_SIZE_MB: u32 = 1024;

/// Default size of generated `cache.img` in MiB for `cactus` (`partition-size:cache: 0x10000000`).
const CACTUS_CACHE_SIZE_MB: u32 = 256;

/// Signature bytes associated with Samsung SM-G355H / KitKat
/// `ActivityManagerService` `MY_PID` guard check in `services.jar`.
const AMS_MY_PID_GUARD_NEEDLE: &[u8] = b"MY_PID_GUARD_SM_G355H";

/// Input source for [`build_backdroid_images`].
#[derive(Debug, Clone, PartialEq, Eq, Serialize, Deserialize)]
pub enum TransplantSource {
    AospKitkat,
    AospJellyBean,
    OdinFirmware(PathBuf),
}

impl TransplantSource {
    pub fn parse(s: &str) -> Result<Self, String> {
        match s {
            "aosp-kitkat" | "kitkat" | "api19" => Ok(Self::AospKitkat),
            "aosp-jellybean" | "jellybean" | "jb" | "api16" => Ok(Self::AospJellyBean),
            path => Ok(Self::OdinFirmware(PathBuf::from(path))),
        }
    }

    pub fn label(&self) -> String {
        match self {
            Self::AospKitkat => "aosp-kitkat".to_string(),
            Self::AospJellyBean => "aosp-jellybean".to_string(),
            Self::OdinFirmware(p) => p.display().to_string(),
        }
    }
}

/// Configuration for [`build_backdroid_images`].
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct BackdroidBuildConfig {
    pub source: TransplantSource,
    pub target: TargetKind,
    pub out_dir: PathBuf,
    pub kernel_path: Option<PathBuf>,
    pub shims_dir: Option<PathBuf>,
    pub emit_sparse: bool,
    pub create_data_images: bool,
    pub system_size_mb: Option<u32>,
    pub allow_download_base: bool,
}

/// Record for a single emitted build artifact in `build_manifest.json`.
#[derive(Debug, Clone, PartialEq, Eq, Serialize, Deserialize)]
pub struct ArtifactRecord {
    pub path: String,
    pub size_bytes: u64,
    pub sha256: String,
}

/// Result returned by [`audit_system_image`].
#[derive(Debug, Clone, PartialEq, Eq, Serialize, Deserialize)]
pub struct AuditReport {
    pub passed: bool,
    pub sys_prefix: String,
    pub total_entries: usize,
    pub forbidden_entries: Vec<String>,
    pub forbidden_props: Vec<String>,
    pub missing_required_shims: Vec<String>,
}

/// Summary written to `<out_dir>/build_manifest.json`.
#[derive(Debug, Clone, PartialEq, Eq, Serialize, Deserialize)]
pub struct BackdroidBuildManifest {
    pub backdroid_version: String,
    pub source: String,
    pub target: String,
    pub api_level: u32,
    pub is_touchwiz: bool,
    pub system_layout: String,
    pub symlinks_decoded: usize,
    pub shims_overlaid: usize,
    pub ramdisk_qemu_removed: usize,
    pub bootclasspath_patched: Option<String>,
    pub services_jar_patched: bool,
    pub audit: AuditReport,
    pub artifacts: HashMap<String, ArtifactRecord>,
}

/// RAII guard that removes a temporary working directory on drop.
struct TempWorkDir(PathBuf);

impl TempWorkDir {
    fn create(path: PathBuf) -> Result<Self, FirmwareError> {
        if path.exists() {
            fs::remove_dir_all(&path)?;
        }
        fs::create_dir_all(&path)?;
        Ok(Self(path))
    }

    fn path(&self) -> &Path {
        &self.0
    }
}

impl Drop for TempWorkDir {
    fn drop(&mut self) {
        let _ = fs::remove_dir_all(&self.0);
    }
}

/// Decodes a Samsung RFS symlink stub file (`99 86 a7 df` magic, UTF-16LE target).
pub fn decode_rfs_symlink(bytes: &[u8]) -> Option<String> {
    if bytes.len() < 10 || bytes.len() > RFS_SYMLINK_MAX_BYTES {
        return None;
    }
    if bytes[..4] != RFS_SYMLINK_MAGIC {
        return None;
    }
    let char_len = u16::from_le_bytes([bytes[6], bytes[7]]) as usize;
    if char_len == 0 {
        return None;
    }
    let end = 8usize.checked_add(char_len.checked_mul(2)?)?;
    if end > bytes.len() {
        return None;
    }
    let units: Vec<u16> = bytes[8..end]
        .as_chunks::<2>()
        .0
        .iter()
        .map(|&pair| u16::from_le_bytes(pair))
        .collect();

    let mut target = String::with_capacity(char_len);
    for decoded in char::decode_utf16(units) {
        let ch = decoded.ok()?;
        if ch == '\0' {
            return None;
        }
        target.push(ch);
    }
    (!target.is_empty()).then_some(target)
}

/// Returns `true` if `rel_under_sys` (relative to system root, no leading `/`)
/// is a forbidden QEMU, Ranchu, Goldfish, or GL emulation artifact.
pub fn is_forbidden_qemu_path(rel_under_sys: &str) -> bool {
    let norm = rel_under_sys.replace('\\', "/");
    let norm = norm.trim_matches('/');
    let lower = norm.to_ascii_lowercase();
    let base = lower.rsplit('/').next().unwrap_or(&lower);

    if matches!(
        lower.as_str(),
        "bin/qemud"
            | "bin/qemu-props"
            | "bin/qemu-props.bin"
            | "etc/init.goldfish.sh"
            | "etc/init.ranchu.sh"
            | "lib/libopenglsystemcommon.so"
            | "lib/libglesv1_enc.so"
            | "lib/libglesv2_enc.so"
            | "lib/libglesv2_dec.so"
            | "lib/lib_rendercontrol_enc.so"
            | "lib/libc_malloc_debug_qemu.so"
    ) {
        return true;
    }

    if lower.starts_with("lib/egl/") && base.ends_with("_emulation.so") {
        return true;
    }

    if lower.starts_with("lib/hw/")
        && (base.contains(".goldfish.") || base.contains(".ranchu.") || base.contains("goldfish") || base.contains("ranchu"))
    {
        return true;
    }

    if lower.starts_with("bin/") && (base == "qemud" || base.starts_with("qemu-")) {
        return true;
    }

    base.contains("goldfish")
        || base.contains("ranchu")
        || base.contains("debug_qemu")
        || base.ends_with("_emulation.so")
}

/// Returns `true` if `rel_under_sys` should be stripped from a bare-metal
/// BackDroid `system.img`: all QEMU/Goldfish/Ranchu files plus conflicting
/// vendor GPU/display HALs (and vendor RIL blobs when TouchWiz).
pub fn is_conflicting_vendor_path(rel_under_sys: &str, is_touchwiz: bool) -> bool {
    if is_forbidden_qemu_path(rel_under_sys) {
        return true;
    }
    let norm = rel_under_sys.replace('\\', "/");
    let norm = norm.trim_matches('/');
    if is_conflicting_vendor_hal(norm) {
        return true;
    }
    if is_touchwiz {
        let lower = norm.to_ascii_lowercase();
        let base = lower.rsplit('/').next().unwrap_or(&lower);
        if lower.starts_with("lib/")
            && (base.starts_with("libsec-ril")
                || base.starts_with("libsecril")
                || base.starts_with("libmali")
                || base.starts_with("libump")
                || base.starts_with("libgsl")
                || base.starts_with("libsrv_um")
                || base.starts_with("libpvrsrv"))
        {
            return true;
        }
        if lower.starts_with("lib/hw/")
            && base.ends_with(".so")
            && (base.starts_with("lights.") || base.starts_with("power."))
            && !base.ends_with(".default.so")
        {
            return true;
        }
    }
    false
}

/// Patches `build.prop` for bare-metal BackDroid execution:
/// - Preserves authentic `ro.product.*` and `ro.build.*` identity.
/// - Strips ALL `ro.kernel.qemu*`, `qemu.*`, `ro.hardware=ranchu/goldfish`,
///   `rild.libpath`, and `rild.libargs`.
/// - Applies bare-metal display, SwiftShader GLES, no-RIL, setup-bypass, and
///   TouchWiz (`knox=0`, `tima=0`) properties.
pub fn patch_build_prop_bare_metal(
    original: &str,
    _api_level: u32,
    is_touchwiz: bool,
    target: &TargetProfile,
) -> String {
    let density = target.lcd_density.to_string();
    let mut overrides: Vec<(&str, String)> = vec![
        ("ro.sf.lcd_density", density),
        ("ro.opengles.version", "131072".to_string()),
        ("debug.sf.hw", "1".to_string()),
        ("dalvik.vm.heapsize", "128m".to_string()),
        ("dalvik.vm.heapgrowthlimit", "96m".to_string()),
        ("ro.setupwizard.mode", "DISABLED".to_string()),
        ("DEVICE_PROVISIONED", "1".to_string()),
        ("keyguard.no_require_sim", "true".to_string()),
        ("ro.kernel.android.checkjni", "0".to_string()),
        ("persist.sys.usb.config", "adb".to_string()),
        ("ro.adb.secure", "0".to_string()),
        ("debug.sf.nobootanimation", "0".to_string()),
        ("ro.backdroid.version", crate::version().to_string()),
        ("ro.backdroid.target", target.name.to_string()),
    ];
    if target.name == "cactus" {
        overrides.push(("rild.libpath", "/system/lib/libreference-ril.so".to_string()));
        overrides.push(("rild.libargs", "-d /dev/radio/at0".to_string()));
        overrides.push(("ro.product.vendor.name", "cactus".to_string()));
        overrides.push(("ro.product.vendor.device", "certus".to_string()));
        overrides.push(("ro.product.vendor.model", "Redmi 6A".to_string()));
        overrides.push(("ro.product.vendor.brand", "xiaomi".to_string()));
        overrides.push(("ro.product.vendor.manufacturer", "xiaomi".to_string()));
    } else {
        overrides.push(("ro.radio.noril", "yes".to_string()));
    }
    if is_touchwiz {
        overrides.push(("ro.config.knox", "0".to_string()));
        overrides.push(("ro.config.tima", "0".to_string()));
    }

    let mut out = String::with_capacity(original.len() + 512);
    let mut seen: HashSet<&str> = HashSet::new();

    for line in original.lines() {
        let trimmed = line.trim();
        if trimmed.starts_with("+=wifi.interface") {
            continue;
        }
        if !trimmed.is_empty()
            && !trimmed.starts_with('#')
            && let Some((raw_key, raw_val)) = trimmed.split_once('=')
        {
            let key = raw_key.trim();
            let val = raw_val.trim();

            // Strip all QEMU / emulator / RIL properties.
            if key.starts_with("ro.kernel.qemu")
                || key.starts_with("qemu.")
                || key == "rild.libpath"
                || key == "rild.libargs"
                || key == "debug.composition.type"
            {
                continue;
            }
            if key == "ro.hardware"
                && (val.eq_ignore_ascii_case("ranchu") || val.eq_ignore_ascii_case("goldfish"))
            {
                continue;
            }

            if let Some((ok, ov)) = overrides.iter().find(|(k, _)| *k == key) {
                if seen.insert(ok) {
                    out.push_str(ok);
                    out.push('=');
                    out.push_str(ov);
                    out.push('\n');
                }
                continue;
            }
        }
        out.push_str(line);
        out.push('\n');
    }

    out.push_str("\n# BackDroid bare-metal properties\n");
    for (key, val) in &overrides {
        if seen.insert(key) {
            out.push_str(key);
            out.push('=');
            out.push_str(val);
            out.push('\n');
        }
    }

    out
}

/// Pure-Rust matcher/hook for Samsung `SM-G355H`/KK `services.jar`
/// `ActivityManagerService` `MY_PID` guard.
///
/// Performs a clean no-op when the signature is not present.
pub fn patch_services_jar_my_pid_guard(jar_bytes: &[u8]) -> (Vec<u8>, bool) {
    if jar_bytes
        .windows(AMS_MY_PID_GUARD_NEEDLE.len())
        .any(|w| w == AMS_MY_PID_GUARD_NEEDLE)
    {
        let mut patched = jar_bytes.to_vec();
        let replacement = b"MY_PID_GUARD_DISABLED";
        if let Some(pos) = patched
            .windows(AMS_MY_PID_GUARD_NEEDLE.len())
            .position(|w| w == AMS_MY_PID_GUARD_NEEDLE)
        {
            patched[pos..pos + replacement.len()].copy_from_slice(replacement);
            return (patched, true);
        }
    }
    (jar_bytes.to_vec(), false)
}

/// Zero-QEMU auditor that enumerates every entry in a generated ext4
/// `backdroid-system.img` and verifies:
/// 1. ZERO forbidden QEMU/goldfish/ranchu/emulation files exist.
/// 2. `build.prop` contains NO `ro.kernel.qemu` or `ro.hardware=ranchu|goldfish`.
/// 3. All required bare-metal SwiftShader + `gralloc.default.so` shims exist.
pub fn audit_system_image(img_path: &Path) -> Result<AuditReport, FirmwareError> {
    let entries = list_ext4_entries(img_path)?;
    let has_root_prop = entries.iter().any(|e| e.path == "build.prop");
    let has_sys_prop = entries.iter().any(|e| e.path == "system/build.prop");
    let sys_prefix = if has_root_prop {
        ""
    } else if has_sys_prop {
        "system/"
    } else {
        ""
    };

    let mut forbidden_entries = Vec::new();
    let mut present_paths: HashSet<String> = HashSet::with_capacity(entries.len());

    for entry in &entries {
        let rel = if !sys_prefix.is_empty() {
            entry
                .path
                .strip_prefix(sys_prefix)
                .unwrap_or(entry.path.as_str())
        } else {
            entry.path.as_str()
        };
        if is_forbidden_qemu_path(rel) {
            forbidden_entries.push(entry.path.clone());
        }
        present_paths.insert(rel.to_string());
    }

    let mut forbidden_props = Vec::new();
    let prop_guest = format!("/{sys_prefix}build.prop");
    if let Ok(prop_bytes) = read_ext4_file(img_path, &prop_guest) {
        let prop_text = String::from_utf8_lossy(&prop_bytes);
        for line in prop_text.lines() {
            let trimmed = line.trim();
            if trimmed.is_empty() || trimmed.starts_with('#') {
                continue;
            }
            if let Some((raw_k, raw_v)) = trimmed.split_once('=') {
                let k = raw_k.trim();
                let v = raw_v.trim();
                if k.starts_with("ro.kernel.qemu")
                    || (k == "ro.hardware"
                        && (v.eq_ignore_ascii_case("ranchu")
                            || v.eq_ignore_ascii_case("goldfish")))
                {
                    forbidden_props.push(trimmed.to_string());
                }
            }
        }
    } else {
        forbidden_props.push(format!("MISSING:{prop_guest}"));
    }

    let mut missing_required_shims = Vec::new();
    for &req in REQUIRED_SHIM_FILES {
        if !present_paths.contains(req) {
            missing_required_shims.push(req.to_string());
        }
    }

    let passed = forbidden_entries.is_empty()
        && forbidden_props.is_empty()
        && missing_required_shims.is_empty();

    Ok(AuditReport {
        passed,
        sys_prefix: sys_prefix.to_string(),
        total_entries: entries.len(),
        forbidden_entries,
        forbidden_props,
        missing_required_shims,
    })
}

/// Auto-discovers `build/shims/api{api_level}` relative to cwd, executable,
/// or crate workspace root.
pub fn find_shims_dir(api_level: u32) -> Option<PathBuf> {
    let rel = Path::new("build")
        .join("shims")
        .join(format!("api{api_level}"));
    let mut candidates = Vec::new();
    if let Ok(cwd) = std::env::current_dir() {
        candidates.push(cwd.join(&rel));
    }
    if let Ok(exe) = std::env::current_exe()
        && let Some(dir) = exe.parent()
    {
        for ancestor in dir.ancestors().take(5) {
            candidates.push(ancestor.join(&rel));
        }
    }
    if let Some(ws_root) = Path::new(env!("CARGO_MANIFEST_DIR"))
        .parent()
        .and_then(|p| p.parent())
    {
        candidates.push(ws_root.join(&rel));
    }

    candidates
        .into_iter()
        .find(|p| p.join("egl/libEGL_swiftshader.so").is_file() && p.join("hw/gralloc.default.so").is_file())
}

/// Resolves shim overlay `(guest_rel_path, host_path)` pairs from `shims_root`.
pub fn collect_shim_overlays(shims_root: &Path) -> Result<Vec<(String, PathBuf)>, FirmwareError> {
    let mut overlays = Vec::with_capacity(SHIM_LAYOUT.len() + 1);
    for &(src_rel, dst_rel) in SHIM_LAYOUT {
        let host = shims_root.join(src_rel);
        if !host.is_file() {
            return Err(FirmwareError::Transplant(format!(
                "missing required BackDroid shim '{}'",
                host.display()
            )));
        }
        overlays.push((dst_rel.to_string(), host));
    }
    let hwc = shims_root.join("hw/hwcomposer.default.so");
    if hwc.is_file() {
        overlays.push(("lib/hw/hwcomposer.default.so".to_string(), hwc));
    }
    Ok(overlays)
}

/// Patches `android.view.GLES20Canvas.nIsAvailable()` in an ARM32 ELF32
/// `libandroid_runtime.so` to return `false` (`0`), disabling synchronous 2D
/// View `hwui` shader compilation on software GLES stacks (SwiftShader) so apps
/// render 2D UI instantaneously via ARM NEON Skia while preserving GLES 2.0 for
/// 3D `GLSurfaceView` apps and SurfaceFlinger.
pub fn patch_disable_hwui_android_runtime(elf: &mut [u8]) -> Result<bool, FirmwareError> {
    if elf.len() < 52 || &elf[0..4] != b"\x7fELF" || elf[4] != 1 || elf[5] != 1 {
        return Err(FirmwareError::Transplant(
            "libandroid_runtime.so is not a little-endian ELF32 binary".to_string(),
        ));
    }

    let e_phoff = u32::from_le_bytes(elf[28..32].try_into().unwrap()) as usize;
    let e_phentsize = u16::from_le_bytes(elf[42..44].try_into().unwrap()) as usize;
    let e_phnum = u16::from_le_bytes(elf[44..46].try_into().unwrap()) as usize;

    #[derive(Clone, Copy)]
    struct LoadSeg {
        off: usize,
        vaddr: u32,
        filesz: usize,
        flags: u32,
    }
    let mut segs: Vec<LoadSeg> = Vec::new();
    for i in 0..e_phnum {
        let base = e_phoff.saturating_add(i.saturating_mul(e_phentsize));
        if base + 32 > elf.len() {
            break;
        }
        let p_type = u32::from_le_bytes(elf[base..base + 4].try_into().unwrap());
        if p_type == 1 {
            let p_off = u32::from_le_bytes(elf[base + 4..base + 8].try_into().unwrap()) as usize;
            let p_vaddr = u32::from_le_bytes(elf[base + 8..base + 12].try_into().unwrap());
            let p_filesz = u32::from_le_bytes(elf[base + 16..base + 20].try_into().unwrap()) as usize;
            let p_flags = u32::from_le_bytes(elf[base + 24..base + 28].try_into().unwrap());
            segs.push(LoadSeg {
                off: p_off,
                vaddr: p_vaddr,
                filesz: p_filesz,
                flags: p_flags,
            });
        }
    }

    let file_to_vaddr = |foff: usize| -> Option<u32> {
        for s in &segs {
            if foff >= s.off && foff < s.off.saturating_add(s.filesz) {
                return Some(s.vaddr.wrapping_add((foff - s.off) as u32));
            }
        }
        None
    };
    let vaddr_to_exec_file = |va: u32, need: usize| -> Option<usize> {
        for s in &segs {
            if (s.flags & 1) != 0 && va >= s.vaddr {
                let delta = (va - s.vaddr) as usize;
                if delta.saturating_add(need) <= s.filesz {
                    let foff = s.off + delta;
                    if foff.saturating_add(need) <= elf.len() {
                        return Some(foff);
                    }
                }
            }
        }
        None
    };

    let name_needle = b"nIsAvailable\0";
    let sig_needle = b"()Z\0";

    let mut name_vaddrs: Vec<u32> = Vec::new();
    let mut pos = 0;
    while let Some(rel) = elf[pos..].windows(name_needle.len()).position(|w| w == name_needle) {
        let abs = pos + rel;
        if let Some(va) = file_to_vaddr(abs) {
            name_vaddrs.push(va);
        }
        pos = abs + 1;
    }
    if name_vaddrs.is_empty() {
        return Ok(false);
    }

    let mut sig_vaddrs: HashSet<u32> = HashSet::new();
    pos = 0;
    while let Some(rel) = elf[pos..].windows(sig_needle.len()).position(|w| w == sig_needle) {
        let abs = pos + rel;
        if let Some(va) = file_to_vaddr(abs) {
            sig_vaddrs.insert(va);
        }
        pos = abs + 1;
    }

    // Locate JNINativeMethod { const char* name; const char* sig; void* fnPtr; }.
    for &nva in &name_vaddrs {
        let nbytes = nva.to_le_bytes();
        let mut scan = 0;
        while scan + 12 <= elf.len() {
            if let Some(rel) = elf[scan..elf.len() - 8].windows(4).position(|w| w == nbytes) {
                let entry_off = scan + rel;
                let sig_va = u32::from_le_bytes(elf[entry_off + 4..entry_off + 8].try_into().unwrap());
                let fn_va = u32::from_le_bytes(elf[entry_off + 8..entry_off + 12].try_into().unwrap());
                if sig_vaddrs.contains(&sig_va) {
                    let is_thumb = (fn_va & 1) != 0;
                    let fn_aligned = fn_va & !1u32;
                    let patch: &[u8] = if is_thumb {
                        &[0x00, 0x20, 0x70, 0x47] // movs r0, #0; bx lr
                    } else {
                        &[0x00, 0x00, 0xa0, 0xe3, 0x1e, 0xff, 0x2f, 0xe1] // mov r0, #0; bx lr
                    };
                    if let Some(foff) = vaddr_to_exec_file(fn_aligned, patch.len()) {
                        elf[foff..foff + patch.len()].copy_from_slice(patch);
                        return Ok(true);
                    }
                }
                scan = entry_off + 4;
            } else {
                break;
            }
        }
    }

    Ok(false)
}

/// Executes the full BackDroid bare-metal image build and zero-QEMU audit.
pub fn build_backdroid_images(
    cfg: &BackdroidBuildConfig,
    on_progress: &mut dyn FnMut(&str),
) -> Result<BackdroidBuildManifest, FirmwareError> {
    let target = TargetProfile::for_kind(cfg.target);
    fs::create_dir_all(&cfg.out_dir)?;
    let work = TempWorkDir::create(cfg.out_dir.join(".backdroid-work"))?;

    let mut is_touchwiz = false;
    let mut detected_api: u32;
    let mut extracted_bootclasspath: Option<String> = None;
    let source_sys_raw: PathBuf;
    let mut base_ramdisk_path: PathBuf;
    let mut base_dir_opt: Option<PathBuf> = None;

    match &cfg.source {
        TransplantSource::AospKitkat => {
            detected_api = 19;
            let base = ensure_aosp_base(19, cfg.allow_download_base, on_progress)?;
            source_sys_raw = base.join("system.img");
            base_ramdisk_path = base.join("ramdisk.img");
            base_dir_opt = Some(base);
        }
        TransplantSource::AospJellyBean => {
            detected_api = 16;
            let base = ensure_aosp_base(16, cfg.allow_download_base, on_progress)?;
            source_sys_raw = base.join("system.img");
            base_ramdisk_path = base.join("ramdisk.img");
            base_dir_opt = Some(base);
        }
        TransplantSource::OdinFirmware(fw_path) => {
            is_touchwiz = true;
            on_progress(&format!(
                "Inspecting Odin TouchWiz archive '{}'...",
                fw_path.display()
            ));
            let pkg = inspect_firmware(fw_path)?;
            let sys_name = pkg
                .partitions
                .iter()
                .find(|p| p.kind == PartitionKind::System)
                .map(|p| p.name.clone())
                .ok_or_else(|| {
                    FirmwareError::Transplant(format!(
                        "Odin archive '{}' contains no system partition",
                        fw_path.display()
                    ))
                })?;

            let boot_name = pkg
                .partitions
                .iter()
                .find(|p| p.kind == PartitionKind::Kernel)
                .map(|p| p.name.clone());

            let mut filter_names: Vec<&str> = vec![sys_name.as_str()];
            if let Some(ref bn) = boot_name {
                filter_names.push(bn.as_str());
            }

            let ext_dir = work.path().join("odin-extracted");
            let extracted = extract_firmware(fw_path, &ext_dir, Some(&filter_names))?;

            let sys_file = extracted
                .extracted_files
                .iter()
                .find(|p| p.name == sys_name || p.kind == PartitionKind::System)
                .map(|p| p.path.clone())
                .ok_or_else(|| {
                    FirmwareError::Transplant(format!("failed to extract '{sys_name}'"))
                })?;

            // If firmware includes boot.img, extract its ramdisk BOOTCLASSPATH.
            if let Some(boot_part) = extracted
                .extracted_files
                .iter()
                .find(|p| p.kind == PartitionKind::Kernel)
            {
                let boot_out = work.path().join("boot-unpacked");
                if let Ok(unpacked) = unpack_boot_img(&boot_part.path, &boot_out)
                    && let Ok(rd) = RamdiskArchive::read_from_file(&unpacked.ramdisk_path)
                {
                    extracted_bootclasspath = rd.extract_bootclasspath();
                    if let Some(ref bcp) = extracted_bootclasspath {
                        on_progress(&format!(
                            "Preserved TouchWiz BOOTCLASSPATH from boot.img ramdisk ({} jars)",
                            bcp.split(':').count()
                        ));
                    }
                }
            }

            let head = read_head_bytes(&sys_file, 2048)?;
            let raw_path = work.path().join("system.raw.img");
            if is_sparse_image(&head) {
                on_progress("Unsparsing Android sparse system image...");
                unsparse_image(&sys_file, &raw_path)?;
            } else {
                fs::copy(&sys_file, &raw_path)?;
            }

            source_sys_raw = raw_path;
            // Default API until build.prop is read.
            detected_api = 19;
            base_ramdisk_path = PathBuf::new();
        }
    }

    let raw_head = read_head_bytes(&source_sys_raw, 2048)?;
    let is_ext4 = is_ext4_magic(&raw_head);
    let out_system_img = cfg.out_dir.join("backdroid-system.img");

    let mut symlinks_decoded = 0usize;
    let mut services_jar_patched = false;
    let mut sys_layout = String::new();
    let shims_overlaid: usize;

    if is_ext4 {
        let (raw_prop, src_prefix) = read_build_prop_ext4(&source_sys_raw)?;
        if is_touchwiz {
            detected_api = parse_sdk_level(&raw_prop).unwrap_or(19);
        }

        // Map API level to shims dir (api19 or api16).
        let shim_api = if detected_api <= 17 { 16 } else { 19 };
        let shims_root = cfg
            .shims_dir
            .clone()
            .or_else(|| find_shims_dir(shim_api))
            .ok_or_else(|| {
                FirmwareError::Transplant(format!(
                    "BackDroid shims not found for API {shim_api}; pass --shims-dir"
                ))
            })?;
        let overlays = collect_shim_overlays(&shims_root)?;
        shims_overlaid = overlays.len();

        // Read egl.cfg from shim dir if present, else use canonical SwiftShader cfg.
        let egl_cfg = fs::read_to_string(shims_root.join("egl/egl.cfg"))
            .unwrap_or_else(|_| SWIFTSHADER_EGL_CFG.to_string());

        let patched_prop = patch_build_prop_bare_metal(&raw_prop, detected_api, is_touchwiz, &target);

        let mut byte_overrides: Vec<(String, Vec<u8>, u16)> = Vec::new();
        if cfg.target == TargetKind::Cactus {
            let rt_path = format!("/{src_prefix}lib/libandroid_runtime.so");
            if let Ok(mut rt_bytes) = read_ext4_file(&source_sys_raw, &rt_path) {
                match patch_disable_hwui_android_runtime(&mut rt_bytes) {
                    Ok(true) => {
                        on_progress(
                            "Patched libandroid_runtime.so: GLES20Canvas.nIsAvailable() -> false (instant NEON Skia 2D UI)",
                        );
                        byte_overrides.push((
                            "lib/libandroid_runtime.so".to_string(),
                            rt_bytes,
                            0o644,
                        ));
                    }
                    Ok(false) => {
                        on_progress(
                            "libandroid_runtime.so: nIsAvailable signature not found (clean no-op)",
                        );
                    }
                    Err(e) => {
                        on_progress(&format!(
                            "libandroid_runtime.so: skipping hwui patch ({e})"
                        ));
                    }
                }
            }

            // Optional cactus hardware bring-up binaries built alongside shims.
            for bin_name in ["wpa_supplicant", "backdroid-wmt-init", "ccci_mdinit"] {
                let host_bin = shims_root.join("bin").join(bin_name);
                if host_bin.is_file() {
                    let bytes = fs::read(&host_bin)?;
                    byte_overrides.push((format!("bin/{bin_name}"), bytes, 0o755));
                }
            }

            let wpa_conf = "\
ctrl_interface=wlan0
update_config=1
eapol_version=1
ap_scan=1
fast_reauth=1
";
            byte_overrides.push((
                "etc/wifi/wpa_supplicant.conf".to_string(),
                wpa_conf.as_bytes().to_vec(),
                0o644,
            ));

            let wifi_feature_xml = "\
<?xml version=\"1.0\" encoding=\"utf-8\"?>
<permissions>
    <feature name=\"android.hardware.wifi\" />
</permissions>
";
            byte_overrides.push((
                "etc/permissions/android.hardware.wifi.xml".to_string(),
                wifi_feature_xml.as_bytes().to_vec(),
                0o644,
            ));

            let dhcpcd_conf = "\
# BackDroid dhcpcd configuration for wlan0
interface wlan0
option subnet_mask, routers, domain_name_servers
";
            byte_overrides.push((
                "etc/dhcpcd/dhcpcd.conf".to_string(),
                dhcpcd_conf.as_bytes().to_vec(),
                0o644,
            ));

            let audio_policy_conf = "\
# BackDroid audio policy configuration for Xiaomi Redmi 6A (cactus / MT6765/MT6357)

global_configuration {
  attached_output_devices AUDIO_DEVICE_OUT_EARPIECE|AUDIO_DEVICE_OUT_SPEAKER
  default_output_device AUDIO_DEVICE_OUT_SPEAKER
  attached_input_devices AUDIO_DEVICE_IN_BUILTIN_MIC
}

audio_hw_modules {
  primary {
    outputs {
      primary {
        sampling_rates 44100|48000
        channel_masks AUDIO_CHANNEL_OUT_STEREO
        formats AUDIO_FORMAT_PCM_16_BIT
        devices AUDIO_DEVICE_OUT_SPEAKER|AUDIO_DEVICE_OUT_WIRED_HEADSET|AUDIO_DEVICE_OUT_WIRED_HEADPHONE|AUDIO_DEVICE_OUT_EARPIECE
        flags AUDIO_OUTPUT_FLAG_PRIMARY
      }
    }
    inputs {
      primary {
        sampling_rates 8000|16000|44100|48000
        channel_masks AUDIO_CHANNEL_IN_MONO|AUDIO_CHANNEL_IN_STEREO
        formats AUDIO_FORMAT_PCM_16_BIT
        devices AUDIO_DEVICE_IN_BUILTIN_MIC|AUDIO_DEVICE_IN_WIRED_HEADSET
      }
    }
  }
}
";
            byte_overrides.push((
                "etc/audio_policy.conf".to_string(),
                audio_policy_conf.as_bytes().to_vec(),
                0o644,
            ));

            // Inject authentic AOSP KitKat audio assets (UI, ringtones, notifications).
            let media_audio_dir = shims_root
                .ancestors()
                .map(|a| a.join("shims/media/audio"))
                .find(|p| p.is_dir())
                .unwrap_or_else(|| {
                    Path::new(env!("CARGO_MANIFEST_DIR"))
                        .parent()
                        .and_then(|p| p.parent())
                        .map(|r| r.join("shims/media/audio"))
                        .unwrap_or_else(|| PathBuf::from("shims/media/audio"))
                });
            if media_audio_dir.is_dir() {
                let mut oggs = Vec::new();
                collect_ogg_files(&media_audio_dir, &media_audio_dir, &mut oggs)?;
                oggs.sort_by(|a, b| a.0.cmp(&b.0));
                let count = oggs.len();
                for (rel, path) in oggs {
                    let bytes = fs::read(&path)?;
                    byte_overrides.push((format!("media/audio/{rel}"), bytes, 0o644));
                }
                if count > 0 {
                    on_progress(&format!(
                        "Injected {count} audio assets from '{}'",
                        media_audio_dir.display()
                    ));
                }
            }
        }
        if is_touchwiz {
            // Optional pure-Rust services.jar MY_PID guard hook.
            let svc_path = format!("/{src_prefix}framework/services.jar");
            if let Ok(svc_bytes) = read_ext4_file(&source_sys_raw, &svc_path) {
                let (new_bytes, patched) = patch_services_jar_my_pid_guard(&svc_bytes);
                if patched {
                    on_progress("Applied pure-Rust services.jar MY_PID guard patch");
                    byte_overrides.push(("framework/services.jar".to_string(), new_bytes, 0o644));
                    services_jar_patched = true;
                } else {
                    on_progress("services.jar MY_PID guard signature not found (clean no-op)");
                }
            }

            // Synthesize BOOTCLASSPATH if boot.img didn't provide one.
            if extracted_bootclasspath.is_none() {
                extracted_bootclasspath =
                    synthesize_bootclasspath_from_ext4(&source_sys_raw, &src_prefix);
                if let Some(ref bcp) = extracted_bootclasspath {
                    on_progress(&format!(
                        "Synthesized TouchWiz BOOTCLASSPATH from /framework ({} jars)",
                        bcp.split(':').count()
                    ));
                }
            }
        }

        let min_size_bytes = cfg
            .system_size_mb
            .map(|mb| u64::from(mb) * 1024 * 1024);

        on_progress(&format!(
            "Building bare-metal ext4 backdroid-system.img (API {detected_api}, target {})...",
            target.name
        ));
        sys_layout = rebuild_transplanted_ext4_system_filtered(
            &source_sys_raw,
            &out_system_img,
            &overlays,
            &byte_overrides,
            &egl_cfg,
            &patched_prop,
            min_size_bytes,
            &|rel| is_conflicting_vendor_path(rel, is_touchwiz),
        )?;
    } else {
        // FAT12/16/32 or Samsung RFS source (Gingerbread / early Jelly Bean).
        on_progress("Unpacking FAT/RFS system image in pure Rust...");
        let rfs_dir = work.path().join("rfs-root");
        let mut symlink_map = unpack_fat_rfs_image(&source_sys_raw, &rfs_dir)?;
        symlinks_decoded = symlink_map.len();
        on_progress(&format!(
            "Decoded {symlinks_decoded} Samsung RFS symlinks inline"
        ));

        let prop_path = rfs_dir.join("build.prop");
        let raw_prop = fs::read_to_string(&prop_path).unwrap_or_default();
        if is_touchwiz {
            detected_api = parse_sdk_level(&raw_prop).unwrap_or(16);
        }

        // Remove all forbidden QEMU / conflicting vendor files from host staging dir.
        remove_conflicting_from_host_dir(&rfs_dir, &rfs_dir, is_touchwiz)?;
        symlink_map.retain(|rel, _| {
            let s = rel.to_string_lossy().replace('\\', "/");
            !is_conflicting_vendor_path(&s, is_touchwiz)
        });

        // Overlay bare-metal SwiftShader + HAL shims.
        let shim_api = if detected_api <= 17 { 16 } else { 19 };
        let shims_root = cfg
            .shims_dir
            .clone()
            .or_else(|| find_shims_dir(shim_api))
            .ok_or_else(|| {
                FirmwareError::Transplant(format!(
                    "BackDroid shims not found for API {shim_api}; pass --shims-dir"
                ))
            })?;
        let overlays = collect_shim_overlays(&shims_root)?;
        for (dst_rel, src_host) in &overlays {
            let dst = rfs_dir.join(dst_rel);
            if let Some(parent) = dst.parent() {
                fs::create_dir_all(parent)?;
            }
            fs::copy(src_host, &dst)?;
        }
        shims_overlaid = overlays.len();

        // Write egl.cfg & patched build.prop.
        let egl_cfg = fs::read_to_string(shims_root.join("egl/egl.cfg"))
            .unwrap_or_else(|_| SWIFTSHADER_EGL_CFG.to_string());
        fs::create_dir_all(rfs_dir.join("lib/egl"))?;
        fs::write(rfs_dir.join("lib/egl/egl.cfg"), egl_cfg)?;

        let patched_prop = patch_build_prop_bare_metal(&raw_prop, detected_api, is_touchwiz, &target);
        fs::write(&prop_path, patched_prop)?;

        // Optional services.jar MY_PID guard patch.
        let svc_path = rfs_dir.join("framework/services.jar");
        if svc_path.is_file() {
            let raw_svc = fs::read(&svc_path)?;
            let (new_svc, patched) = patch_services_jar_my_pid_guard(&raw_svc);
            if patched {
                on_progress("Applied pure-Rust services.jar MY_PID guard patch");
                fs::write(&svc_path, new_svc)?;
                services_jar_patched = true;
            } else {
                on_progress("services.jar MY_PID guard signature not found (clean no-op)");
            }
        }

        // Synthesize BOOTCLASSPATH if boot.img didn't provide one.
        if extracted_bootclasspath.is_none() {
            extracted_bootclasspath = synthesize_bootclasspath_from_dir(&rfs_dir);
        }

        let size_mb = cfg.system_size_mb.unwrap_or(256).max(32);
        on_progress(&format!(
            "Packing RFS tree to bare-metal ext4 backdroid-system.img ({size_mb} MiB)..."
        ));
        pack_host_dir_to_ext4(&rfs_dir, &out_system_img, size_mb, &symlink_map)?;
    }

    // Run built-in Zero-QEMU auditor BEFORE proceeding!
    on_progress("Auditing backdroid-system.img for zero QEMU dependencies and required shims...");
    let audit = audit_system_image(&out_system_img)?;
    if !audit.passed {
        return Err(FirmwareError::Transplant(format!(
            "Zero-QEMU audit FAILED on '{}': forbidden_entries={:?}, forbidden_props={:?}, missing_required_shims={:?}",
            out_system_img.display(),
            audit.forbidden_entries,
            audit.forbidden_props,
            audit.missing_required_shims
        )));
    }
    on_progress(&format!(
        "Zero-QEMU audit PASSED ({} entries, 0 forbidden files, 0 forbidden props, all {} required shims present)",
        audit.total_entries,
        REQUIRED_SHIM_FILES.len()
    ));

    // Resolve base ramdisk for Odin firmware builds if not already set.
    if base_ramdisk_path.as_os_str().is_empty() {
        let base_api = if detected_api <= 17 { 16 } else { 19 };
        let base = base_dir_opt
            .clone()
            .unwrap_or(ensure_aosp_base(base_api, cfg.allow_download_base, on_progress)?);
        base_ramdisk_path = base.join("ramdisk.img");
    }

    // Build target ramdisk (ALL target-specific glue stays strictly inside ramdisk!).
    let mut rd = RamdiskArchive::read_from_file(&base_ramdisk_path)?;
    let ramdisk_qemu_removed = rd.remove_qemu_entries();

    rd.set_file(
        target.fstab_name,
        target.fstab_contents.as_bytes().to_vec(),
        0o640,
        0,
        0,
    );
    rd.set_file(
        target.init_rc_name,
        target.init_rc_contents.as_bytes().to_vec(),
        0o750,
        0,
        0,
    );
    rd.set_file(
        target.ueventd_rc_name,
        target.ueventd_rc_contents.as_bytes().to_vec(),
        0o644,
        0,
        0,
    );
    if let Some((script_name, script_body)) = target.ramdisk_helper_script {
        rd.set_file(script_name, script_body.as_bytes().to_vec(), 0o755, 0, 0);
    }

    if cfg.target == TargetKind::Cactus {
        rd.disable_service_in_init_rc("ril-daemon");
        rd.set_dir("config", 0o755, 0, 0);
        rd.set_dir("vendor_fw", 0o755, 0, 0);
        rd.set_dir("mnt/vendor", 0o755, 0, 0);
        rd.set_dir("mnt/vendor/nvdata", 0o755, 0, 0);
        rd.set_dir("mnt/vendor/nvcfg", 0o755, 0, 0);
        rd.set_dir("mnt/vendor/protect_f", 0o755, 0, 0);
        rd.set_dir("mnt/vendor/protect_s", 0o755, 0, 0);
        rd.set_file(
            "fstab.mt6765",
            target.fstab_contents.as_bytes().to_vec(),
            0o640,
            0,
            0,
        );
        let init_mt6765_rc = target
            .init_rc_contents
            .replace("mount_all /fstab.mt6761", "mount_all /fstab.mt6765");
        rd.set_file("init.mt6765.rc", init_mt6765_rc.into_bytes(), 0o750, 0, 0);
        rd.set_file(
            "ueventd.mt6765.rc",
            target.ueventd_rc_contents.as_bytes().to_vec(),
            0o644,
            0,
            0,
        );
    }

    let mut default_prop = "\
# BackDroid default.prop
ro.secure=0
ro.allow.mock.location=1
ro.debuggable=1
ro.adb.secure=0
persist.sys.usb.config=adb
"
    .to_string();
    if cfg.target == TargetKind::Cactus {
        default_prop.push_str("qemu.hw.mainkeys=0\n");
    }
    rd.set_file("default.prop", default_prop.as_bytes().to_vec(), 0o644, 0, 0);

    let mut bootclasspath_patched = None;
    if let Some(ref bcp) = extracted_bootclasspath {
        bootclasspath_patched = rd.patch_bootclasspath_in_rc(bcp);
    }

    rd.normalize_android_permissions();

    let out_ramdisk = cfg.out_dir.join(cfg.target.ramdisk_filename());
    rd.write_gzip_to_file(&out_ramdisk)?;

    let mut artifacts: HashMap<String, ArtifactRecord> = HashMap::new();
    record_artifact(&mut artifacts, "system", &out_system_img)?;
    record_artifact(&mut artifacts, "ramdisk", &out_ramdisk)?;

    // Optional sparse image.
    if cfg.emit_sparse {
        let out_sparse = cfg.out_dir.join("backdroid-system.sparse.img");
        on_progress("Encoding Android sparse image backdroid-system.sparse.img...");
        encode_sparse_image(&out_system_img, &out_sparse, DEFAULT_SPARSE_BLOCK_SIZE)?;
        record_artifact(&mut artifacts, "system_sparse", &out_sparse)?;
    }

    // Cactus-specific boot.img + vbmeta-disabled.img.
    if target.needs_vbmeta_disabled {
        let out_vbmeta = cfg.out_dir.join("vbmeta-disabled.img");
        write_disabled_vbmeta(&out_vbmeta)?;
        record_artifact(&mut artifacts, "vbmeta_disabled", &out_vbmeta)?;
    }

    if let Some(ref kernel_path) = cfg.kernel_path {
        let kernel_bytes = fs::read(kernel_path)?;
        let ramdisk_bytes = fs::read(&out_ramdisk)?;
        let dtb = if target.header_version == 2 {
            extract_appended_fdt(&kernel_bytes)
                .map(|fdt| wrap_dtb_in_dt_table(fdt, target.page_size))
        } else {
            None
        };
        let params = BootImgBuildParams {
            base: target.boot_base,
            kernel_offset: target.kernel_offset,
            ramdisk_offset: target.ramdisk_offset,
            second_offset: target.second_offset,
            tags_offset: target.tags_offset,
            dtb_offset: target.dtb_offset,
            page_size: target.page_size,
            header_version: target.header_version,
            os_version: 0,
            board_name: target.name.to_string(),
            cmdline: target.cmdline.to_string(),
            kernel: kernel_bytes,
            ramdisk: ramdisk_bytes,
            second: None,
            dtb,
        };
        let boot_img = build_boot_img(&params)?;
        let out_boot = cfg.out_dir.join("backdroid-boot.img");
        fs::write(&out_boot, boot_img)?;
        record_artifact(&mut artifacts, "boot", &out_boot)?;
    }

    // Optional userdata.img & cache.img (default on for qemu-virt).
    if cfg.create_data_images || cfg.target == TargetKind::QemuVirt {
        let (userdata_mb, cache_mb) = match cfg.target {
            TargetKind::Cactus => (CACTUS_USERDATA_SIZE_MB, CACTUS_CACHE_SIZE_MB),
            TargetKind::QemuVirt => (DEFAULT_USERDATA_SIZE_MB, DEFAULT_CACHE_SIZE_MB),
        };
        let out_userdata = cfg.out_dir.join("userdata.img");
        let out_cache = cfg.out_dir.join("cache.img");
        on_progress(&format!(
            "Creating clean ext4 userdata.img ({userdata_mb} MiB) and cache.img ({cache_mb} MiB)..."
        ));
        create_empty_ext4_image(&out_userdata, userdata_mb)?;
        create_empty_ext4_image(&out_cache, cache_mb)?;
        record_artifact(&mut artifacts, "userdata", &out_userdata)?;
        record_artifact(&mut artifacts, "cache", &out_cache)?;

        if cfg.emit_sparse {
            let out_userdata_sparse = cfg.out_dir.join("userdata.sparse.img");
            let out_cache_sparse = cfg.out_dir.join("cache.sparse.img");
            on_progress("Encoding Android sparse images userdata.sparse.img and cache.sparse.img...");
            encode_sparse_image(&out_userdata, &out_userdata_sparse, DEFAULT_SPARSE_BLOCK_SIZE)?;
            encode_sparse_image(&out_cache, &out_cache_sparse, DEFAULT_SPARSE_BLOCK_SIZE)?;
            record_artifact(&mut artifacts, "userdata_sparse", &out_userdata_sparse)?;
            record_artifact(&mut artifacts, "cache_sparse", &out_cache_sparse)?;
        }
    }

    let manifest = BackdroidBuildManifest {
        backdroid_version: crate::version().to_string(),
        source: cfg.source.label(),
        target: target.name.to_string(),
        api_level: detected_api,
        is_touchwiz,
        system_layout: if sys_layout.is_empty() {
            "/".to_string()
        } else {
            format!("/{sys_layout}")
        },
        symlinks_decoded,
        shims_overlaid,
        ramdisk_qemu_removed,
        bootclasspath_patched,
        services_jar_patched,
        audit,
        artifacts,
    };

    let manifest_path = cfg.out_dir.join("build_manifest.json");
    let json = serde_json::to_string_pretty(&manifest)?;
    fs::write(&manifest_path, json)?;

    Ok(manifest)
}

fn record_artifact(
    map: &mut HashMap<String, ArtifactRecord>,
    key: &str,
    path: &Path,
) -> Result<(), FirmwareError> {
    let size_bytes = fs::metadata(path)?.len();
    let sha256 = sha256_file_hex(path)?;
    map.insert(
        key.to_string(),
        ArtifactRecord {
            path: path.display().to_string(),
            size_bytes,
            sha256,
        },
    );
    Ok(())
}

fn sha256_file_hex(path: &Path) -> Result<String, FirmwareError> {
    let mut file = File::open(path)?;
    let mut hasher = Sha256::new();
    let mut buf = vec![0u8; 64 * 1024];
    loop {
        let n = file.read(&mut buf)?;
        if n == 0 {
            break;
        }
        hasher.update(&buf[..n]);
    }
    let digest = hasher.finalize();
    let mut hex = String::with_capacity(digest.len() * 2);
    for b in digest {
        use std::fmt::Write;
        let _ = write!(hex, "{b:02x}");
    }
    Ok(hex)
}

fn read_head_bytes(path: &Path, count: usize) -> Result<Vec<u8>, FirmwareError> {
    let mut f = File::open(path)?;
    let mut buf = vec![0u8; count];
    let n = f.read(&mut buf)?;
    buf.truncate(n);
    Ok(buf)
}

fn is_ext4_magic(head: &[u8]) -> bool {
    head.len() >= EXT4_MAGIC_OFFSET + 2
        && head[EXT4_MAGIC_OFFSET] == 0x53
        && head[EXT4_MAGIC_OFFSET + 1] == 0xEF
}

fn read_build_prop_ext4(img_path: &Path) -> Result<(String, String), FirmwareError> {
    if let Ok(bytes) = read_ext4_file(img_path, "/build.prop") {
        return Ok((String::from_utf8_lossy(&bytes).into_owned(), String::new()));
    }
    if let Ok(bytes) = read_ext4_file(img_path, "/system/build.prop") {
        return Ok((
            String::from_utf8_lossy(&bytes).into_owned(),
            "system/".to_string(),
        ));
    }
    Err(FirmwareError::Transplant(format!(
        "could not locate build.prop in ext4 image '{}'",
        img_path.display()
    )))
}

fn parse_sdk_level(build_prop: &str) -> Option<u32> {
    for line in build_prop.lines() {
        let trimmed = line.trim();
        if let Some(val) = trimmed.strip_prefix("ro.build.version.sdk=") {
            return val.trim().parse().ok();
        }
    }
    None
}

fn synthesize_bootclasspath_from_ext4(img_path: &Path, sys_prefix: &str) -> Option<String> {
    let entries = list_ext4_entries(img_path).ok()?;
    let fw_prefix = format!("{sys_prefix}framework/");
    let mut jars: Vec<String> = entries
        .into_iter()
        .filter(|e| e.kind == Ext4EntryKind::File && e.path.starts_with(&fw_prefix))
        .filter_map(|e| {
            let name = e.path.strip_prefix(&fw_prefix)?;
            if !name.contains('/') && name.ends_with(".jar") {
                Some(name.to_string())
            } else {
                None
            }
        })
        .collect();
    format_bootclasspath(jars.drain(..).collect())
}

fn synthesize_bootclasspath_from_dir(root: &Path) -> Option<String> {
    let fw_dir = root.join("framework");
    let entries = fs::read_dir(&fw_dir).ok()?;
    let mut jars = Vec::new();
    for entry in entries.flatten() {
        let name = entry.file_name().to_string_lossy().into_owned();
        if name.ends_with(".jar") && entry.path().is_file() {
            jars.push(name);
        }
    }
    format_bootclasspath(jars)
}

fn format_bootclasspath(mut jars: Vec<String>) -> Option<String> {
    if jars.is_empty() {
        return None;
    }
    const PRIORITY: &[&str] = &[
        "core.jar",
        "conscrypt.jar",
        "core-junit.jar",
        "bouncycastle.jar",
        "ext.jar",
        "framework.jar",
        "framework2.jar",
        "android.policy.jar",
        "services.jar",
        "apache-xml.jar",
        "webviewchromium.jar",
        "twframework.jar",
        "sec_edm.jar",
    ];
    jars.sort();
    jars.dedup();
    let mut ordered = Vec::with_capacity(jars.len());
    for &p in PRIORITY {
        if let Some(pos) = jars.iter().position(|j| j == p) {
            ordered.push(jars.remove(pos));
        }
    }
    ordered.extend(jars);
    let bcp = ordered
        .into_iter()
        .map(|j| format!("/system/framework/{j}"))
        .collect::<Vec<_>>()
        .join(":");
    Some(bcp)
}

fn collect_ogg_files(
    root: &Path,
    dir: &Path,
    out: &mut Vec<(String, PathBuf)>,
) -> Result<(), FirmwareError> {
    for entry in fs::read_dir(dir)? {
        let entry = entry?;
        let path = entry.path();
        let meta = fs::symlink_metadata(&path)?;
        if meta.file_type().is_dir() {
            collect_ogg_files(root, &path, out)?;
        } else if meta.file_type().is_file()
            && path
                .extension()
                .and_then(|e| e.to_str())
                .is_some_and(|e| e.eq_ignore_ascii_case("ogg"))
        {
            let rel = path
                .strip_prefix(root)
                .unwrap_or(&path)
                .to_string_lossy()
                .replace('\\', "/");
            out.push((rel, path));
        }
    }
    Ok(())
}

fn remove_conflicting_from_host_dir(
    root: &Path,
    dir: &Path,
    is_touchwiz: bool,
) -> Result<(), FirmwareError> {
    for entry in fs::read_dir(dir)? {
        let entry = entry?;
        let path = entry.path();
        let meta = fs::symlink_metadata(&path)?;
        if meta.file_type().is_dir() {
            remove_conflicting_from_host_dir(root, &path, is_touchwiz)?;
        } else {
            let rel = path
                .strip_prefix(root)
                .unwrap_or(&path)
                .to_string_lossy()
                .replace('\\', "/");
            if is_conflicting_vendor_path(&rel, is_touchwiz) {
                let _ = fs::remove_file(&path);
            }
        }
    }
    Ok(())
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::pure_fs::pack_host_dir_to_ext4;

    #[test]
    fn rfs_symlink_decoder_roundtrip() {
        let target = "/system/lib/libfoo.so";
        let mut stub = Vec::new();
        stub.extend_from_slice(&RFS_SYMLINK_MAGIC);
        stub.extend_from_slice(&[0x64, 0x00]);
        stub.extend_from_slice(&(target.len() as u16).to_le_bytes());
        for u in target.encode_utf16() {
            stub.extend_from_slice(&u.to_le_bytes());
        }
        stub.extend_from_slice(&[0x00, 0x00]);
        assert_eq!(decode_rfs_symlink(&stub).as_deref(), Some(target));
        assert_eq!(decode_rfs_symlink(b"not a symlink"), None);
    }

    #[test]
    fn audit_catches_injected_forbidden_qemu_file_and_prop() {
        let dir = std::env::temp_dir().join(format!("backdroid-audit-test-{}", std::process::id()));
        let _ = fs::remove_dir_all(&dir);
        let src = dir.join("sys");
        fs::create_dir_all(src.join("bin")).unwrap();
        fs::create_dir_all(src.join("lib/egl")).unwrap();
        fs::create_dir_all(src.join("lib/hw")).unwrap();

        fs::write(src.join("lib/egl/egl.cfg"), SWIFTSHADER_EGL_CFG).unwrap();
        fs::write(src.join("lib/egl/libEGL_swiftshader.so"), b"EGL").unwrap();
        fs::write(src.join("lib/egl/libGLESv1_CM_swiftshader.so"), b"GLES1").unwrap();
        fs::write(src.join("lib/egl/libGLESv2_swiftshader.so"), b"GLES2").unwrap();
        fs::write(src.join("lib/hw/gralloc.default.so"), b"GRALLOC").unwrap();
        fs::write(src.join("bin/qemud"), b"BAD").unwrap();
        fs::write(src.join("lib/egl/libEGL_emulation.so"), b"BAD").unwrap();
        fs::write(
            src.join("build.prop"),
            b"ro.product.model=Test\nro.kernel.qemu=1\nro.hardware=ranchu\n",
        )
        .unwrap();

        let img = dir.join("bad-sys.img");
        pack_host_dir_to_ext4(&src, &img, 16, &HashMap::new()).unwrap();

        let report = audit_system_image(&img).unwrap();
        assert!(!report.passed);
        assert!(report.forbidden_entries.iter().any(|p| p == "bin/qemud"));
        assert!(
            report
                .forbidden_entries
                .iter()
                .any(|p| p == "lib/egl/libEGL_emulation.so")
        );
        assert!(report.forbidden_props.iter().any(|p| p.contains("ro.kernel.qemu")));
        assert!(report.forbidden_props.iter().any(|p| p.contains("ro.hardware=ranchu")));
        assert!(report.missing_required_shims.is_empty());

        let _ = fs::remove_dir_all(&dir);
    }

    #[test]
    fn build_prop_bare_metal_strips_qemu_and_disables_knox() {
        let orig = "\
ro.product.model=SM-G355H
ro.build.version.sdk=19
ro.kernel.qemu=1
ro.kernel.qemu.gles=1
qemu.hw.mainkeys=0
ro.hardware=ranchu
rild.libpath=/system/lib/libsec-ril.so
rild.libargs=-d /dev/ttyS0
ro.config.knox=1
ro.config.tima=1
";
        let patched = patch_build_prop_bare_metal(orig, 19, true, &TargetProfile::cactus());
        assert!(patched.contains("ro.product.model=SM-G355H"));
        assert!(patched.contains("ro.sf.lcd_density=320"));
        assert!(patched.contains("ro.opengles.version=131072"));
        assert!(!patched.contains("ro.radio.noril=yes"));
        assert!(patched.contains("rild.libpath=/system/lib/libreference-ril.so"));
        assert!(patched.contains("rild.libargs=-d /dev/radio/at0"));
        assert!(!patched.contains("libsec-ril.so"));
        assert!(patched.contains("ro.config.knox=0"));
        assert!(patched.contains("ro.config.tima=0"));
        assert!(patched.contains("ro.setupwizard.mode=DISABLED"));
        assert!(patched.contains("DEVICE_PROVISIONED=1"));
        assert!(patched.contains("keyguard.no_require_sim=true"));
        assert!(!patched.contains("ro.kernel.qemu"));
        assert!(!patched.contains("qemu.hw.mainkeys"));
        assert!(!patched.contains("ro.hardware=ranchu"));

        let qemu_patched = patch_build_prop_bare_metal(orig, 19, true, &TargetProfile::qemu_virt());
        assert!(qemu_patched.contains("ro.radio.noril=yes"));
        assert!(!qemu_patched.contains("rild.libpath"));
    }

    #[test]
    fn patch_disable_hwui_android_runtime_patches_thumb_method() {
        // Synthetic little-endian ELF32 with one RX PT_LOAD (vaddr 0x0, off 0x0, filesz 0x200).
        let mut elf = vec![0u8; 0x200];
        elf[0..4].copy_from_slice(b"\x7fELF");
        elf[4] = 1; // ELFCLASS32
        elf[5] = 1; // ELFDATA2LSB
        elf[28..32].copy_from_slice(&52u32.to_le_bytes()); // e_phoff
        elf[42..44].copy_from_slice(&32u16.to_le_bytes()); // e_phentsize
        elf[44..46].copy_from_slice(&1u16.to_le_bytes()); // e_phnum
        // PT_LOAD: type=1, off=0, vaddr=0, paddr=0, filesz=0x200, memsz=0x200, flags=PF_R|PF_X (5)
        elf[52..56].copy_from_slice(&1u32.to_le_bytes());
        elf[68..72].copy_from_slice(&0x200u32.to_le_bytes());
        elf[72..76].copy_from_slice(&0x200u32.to_le_bytes());
        elf[76..80].copy_from_slice(&5u32.to_le_bytes());
        // Function body at 0x100 (Thumb addr 0x101)
        elf[0x100..0x104].copy_from_slice(&[0x10, 0xb5, 0x98, 0xb0]);
        // Strings at 0x120 and 0x130
        elf[0x120..0x12d].copy_from_slice(b"nIsAvailable\0");
        elf[0x130..0x134].copy_from_slice(b"()Z\0");
        // JNINativeMethod at 0x140
        elf[0x140..0x144].copy_from_slice(&0x120u32.to_le_bytes());
        elf[0x144..0x148].copy_from_slice(&0x130u32.to_le_bytes());
        elf[0x148..0x14c].copy_from_slice(&0x101u32.to_le_bytes());

        assert!(patch_disable_hwui_android_runtime(&mut elf).unwrap());
        assert_eq!(&elf[0x100..0x104], &[0x00, 0x20, 0x70, 0x47]);
    }
}
