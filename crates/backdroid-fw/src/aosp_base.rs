//! Local discovery and on-demand download fallback for AOSP ARMv7 base images.
//!
//! Adapted from `theatlasteam/wizard` (MIT License).

use std::fs::{self, File};
use std::io;
use std::path::{Path, PathBuf};
use std::process::Command;

use zip::ZipArchive;

use crate::FirmwareError;

/// Metadata for an official Google AOSP ARMv7 system image archive.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct AospBaseSpec {
    pub api_level: u32,
    pub android_label: &'static str,
    pub archive_name: &'static str,
    pub url: &'static str,
}

const AOSP_BASE_SPECS: &[AospBaseSpec] = &[
    AospBaseSpec {
        api_level: 10,
        android_label: "Android 2.3.7 Gingerbread",
        archive_name: "armeabi-v7a-10_r05.zip",
        url: "https://dl.google.com/android/repository/sys-img/android/armeabi-v7a-10_r05.zip",
    },
    AospBaseSpec {
        api_level: 14,
        android_label: "Android 4.0.2 Ice Cream Sandwich",
        archive_name: "sysimg_armv7a-14_r02.zip",
        url: "https://dl.google.com/android/repository/sys-img/android/sysimg_armv7a-14_r02.zip",
    },
    AospBaseSpec {
        api_level: 15,
        android_label: "Android 4.0.4 Ice Cream Sandwich",
        archive_name: "armeabi-v7a-15_r05.zip",
        url: "https://dl.google.com/android/repository/sys-img/android/armeabi-v7a-15_r05.zip",
    },
    AospBaseSpec {
        api_level: 16,
        android_label: "Android 4.1.2 Jelly Bean",
        archive_name: "armeabi-v7a-16_r06.zip",
        url: "https://dl.google.com/android/repository/sys-img/android/armeabi-v7a-16_r06.zip",
    },
    AospBaseSpec {
        api_level: 17,
        android_label: "Android 4.2.2 Jelly Bean",
        archive_name: "armeabi-v7a-17_r06.zip",
        url: "https://dl.google.com/android/repository/sys-img/android/armeabi-v7a-17_r06.zip",
    },
    AospBaseSpec {
        api_level: 18,
        android_label: "Android 4.3 Jelly Bean",
        archive_name: "armeabi-v7a-18_r05.zip",
        url: "https://dl.google.com/android/repository/sys-img/android/armeabi-v7a-18_r05.zip",
    },
    AospBaseSpec {
        api_level: 19,
        android_label: "Android 4.4.2 KitKat",
        archive_name: "armeabi-v7a-19_r05.zip",
        url: "https://dl.google.com/android/repository/sys-img/android/armeabi-v7a-19_r05.zip",
    },
    AospBaseSpec {
        api_level: 21,
        android_label: "Android 5.0 Lollipop",
        archive_name: "armeabi-v7a-21_r04.zip",
        url: "https://dl.google.com/android/repository/sys-img/android/armeabi-v7a-21_r04.zip",
    },
];

/// Resolves an Android API level to the matching official AOSP ARMv7 base image.
pub fn aosp_base_for_api(api_level: u32) -> Option<AospBaseSpec> {
    let mapped = match api_level {
        10..=13 => 10,
        20 => 19,
        other => other,
    };
    AOSP_BASE_SPECS
        .iter()
        .copied()
        .find(|spec| spec.api_level == mapped)
}

/// Returns the default BackDroid workspace cache directory for downloaded AOSP bases.
pub fn default_backdroid_cache_root() -> PathBuf {
    if let Ok(home) = std::env::var("BACKDROID_CACHE_DIR")
        && !home.is_empty()
    {
        return PathBuf::from(home);
    }
    if let Some(ws_root) = Path::new(env!("CARGO_MANIFEST_DIR"))
        .parent()
        .and_then(|p| p.parent())
    {
        return ws_root.join(".sources");
    }
    PathBuf::from(".sources")
}

/// Returns the default local directory for an AOSP base image.
pub fn default_api_base_dir(api_level: u32) -> PathBuf {
    default_backdroid_cache_root()
        .join(format!("aosp-api{api_level}"))
        .join("armeabi-v7a")
}

/// Searches known BackDroid local directories for a complete AOSP base image
/// containing `ramdisk.img` and `system.img` (no QEMU kernel required!).
pub fn find_cached_api_base_dir(api_level: u32) -> Option<PathBuf> {
    let mut candidates = Vec::new();
    let rel_sub = Path::new(".sources")
        .join(format!("aosp-api{api_level}"))
        .join("armeabi-v7a");

    if let Ok(cwd) = std::env::current_dir() {
        candidates.push(cwd.join(&rel_sub));
    }
    if let Ok(exe) = std::env::current_exe()
        && let Some(dir) = exe.parent()
    {
        for ancestor in dir.ancestors().take(4) {
            candidates.push(ancestor.join(&rel_sub));
        }
    }
    candidates.push(default_api_base_dir(api_level));

    candidates.into_iter().find(|dir| is_complete_base_dir(dir))
}

/// Returns `true` if `dir` contains `ramdisk.img` and `system.img`.
pub fn is_complete_base_dir(dir: &Path) -> bool {
    dir.join("ramdisk.img").is_file() && dir.join("system.img").is_file()
}

/// Ensures the AOSP ARMv7 base image for `api_level` is available locally,
/// checking local `.sources/aosp-api{N}/armeabi-v7a` first and optionally
/// downloading on demand.
pub fn ensure_aosp_base(
    api_level: u32,
    allow_download: bool,
    on_progress: &mut dyn FnMut(&str),
) -> Result<PathBuf, FirmwareError> {
    let spec = aosp_base_for_api(api_level).ok_or_else(|| {
        FirmwareError::UnsupportedFormat(format!(
            "unsupported Android API level {api_level} (supported: 10-21)"
        ))
    })?;

    if let Some(dir) = find_cached_api_base_dir(spec.api_level) {
        on_progress(&format!(
            "Using local AOSP API {} base ({})",
            spec.api_level,
            dir.display()
        ));
        return Ok(dir);
    }

    if !allow_download {
        return Err(FirmwareError::Transplant(format!(
            "local AOSP API {} base not found under .sources/aosp-api{}/armeabi-v7a",
            spec.api_level, spec.api_level
        )));
    }

    let target_dir = default_api_base_dir(spec.api_level);
    fs::create_dir_all(&target_dir)?;

    let tmp_zip = target_dir.join(format!(".download-{}.zip", spec.api_level));
    let _cleanup = TempFileGuard(tmp_zip.clone());

    on_progress(&format!(
        "Downloading AOSP {} base ({})...",
        spec.android_label, spec.archive_name
    ));
    download_with_curl(spec.url, &tmp_zip)?;

    on_progress(&format!(
        "Extracting AOSP API {} base images...",
        spec.api_level
    ));
    extract_base_zip(&tmp_zip, &target_dir)?;

    if !is_complete_base_dir(&target_dir) {
        return Err(FirmwareError::Transplant(format!(
            "downloaded archive {} missing ramdisk.img or system.img",
            spec.archive_name
        )));
    }

    Ok(target_dir)
}

struct TempFileGuard(PathBuf);

impl Drop for TempFileGuard {
    fn drop(&mut self) {
        let _ = fs::remove_file(&self.0);
    }
}

fn download_with_curl(url: &str, dest_path: &Path) -> Result<(), FirmwareError> {
    let out = Command::new("curl")
        .args(["-fSL", "--retry", "2", "--connect-timeout", "20", "-o"])
        .arg(dest_path)
        .arg(url)
        .output()
        .map_err(|e| FirmwareError::Transplant(format!("failed to execute curl: {e}")))?;
    if !out.status.success() {
        return Err(FirmwareError::Transplant(format!(
            "curl failed downloading {url}: {}",
            String::from_utf8_lossy(&out.stderr).trim()
        )));
    }
    Ok(())
}

fn extract_base_zip(zip_path: &Path, target_dir: &Path) -> Result<(), FirmwareError> {
    let file = File::open(zip_path)?;
    let mut archive = ZipArchive::new(file)?;
    for i in 0..archive.len() {
        let mut entry = archive.by_index(i)?;
        if entry.is_dir() {
            continue;
        }
        let name = entry.name().to_string();
        let base = name.rsplit('/').next().unwrap_or(&name);
        let dest_name = match base {
            "ramdisk.img" | "build.prop" | "system.img" | "userdata.img" => base,
            _ => continue,
        };
        let dest_path = target_dir.join(dest_name);
        let tmp_path = target_dir.join(format!(".tmp-{dest_name}"));
        let mut out = File::create(&tmp_path)?;
        io::copy(&mut entry, &mut out)?;
        drop(out);
        fs::rename(&tmp_path, &dest_path)?;
    }
    Ok(())
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn maps_api_levels_and_finds_local_bases() {
        assert_eq!(aosp_base_for_api(19).unwrap().api_level, 19);
        assert_eq!(aosp_base_for_api(16).unwrap().api_level, 16);
        assert_eq!(aosp_base_for_api(20).unwrap().api_level, 19);
        assert!(aosp_base_for_api(9).is_none());

        // The cached bases live in the git-ignored `.sources/`; skip on CI.
        if std::env::var_os("CI").is_some() {
            return;
        }
        let api19 = find_cached_api_base_dir(19);
        let api16 = find_cached_api_base_dir(16);
        assert!(api19.is_some(), "expected local AOSP API 19 base");
        assert!(api16.is_some(), "expected local AOSP API 16 base");
    }
}
