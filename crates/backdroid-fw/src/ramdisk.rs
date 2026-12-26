//! Pure-Rust SVR4 `newc` cpio + gzip Android ramdisk unpacker and repacker.
//!
//! Zero `sudo`, zero external `cpio`/`gzip` tools. Preserves symlinks,
//! directories, regular files, hardlinks, and explicit POSIX uid/gid/mode
//! permissions for Android rootfs entries.

use std::collections::HashMap;
use std::fs::{self, File};
use std::io::{Read, Write};
use std::path::Path;

use flate2::Compression;
use flate2::read::GzDecoder;
use flate2::write::GzEncoder;

use crate::FirmwareError;

const CPIO_NEWC_MAGIC: &[u8; 6] = b"070701";
const CPIO_CRC_MAGIC: &[u8; 6] = b"070702";
const CPIO_HEADER_LEN: usize = 110;
const CPIO_TRAILER: &str = "TRAILER!!!";

pub const S_IFMT: u32 = 0o170_000;
pub const S_IFDIR: u32 = 0o040_000;
pub const S_IFREG: u32 = 0o100_000;
pub const S_IFLNK: u32 = 0o120_000;

/// A single entry inside an SVR4 `newc` cpio ramdisk archive.
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct CpioEntry {
    pub name: String,
    pub ino: u32,
    pub mode: u32,
    pub uid: u32,
    pub gid: u32,
    pub nlink: u32,
    pub mtime: u32,
    pub devmajor: u32,
    pub devminor: u32,
    pub rdevmajor: u32,
    pub rdevminor: u32,
    /// File bytes for regular files, UTF-8 target bytes for symlinks, empty for dirs.
    pub data: Vec<u8>,
}

impl CpioEntry {
    pub fn is_dir(&self) -> bool {
        (self.mode & S_IFMT) == S_IFDIR
    }

    pub fn is_file(&self) -> bool {
        (self.mode & S_IFMT) == S_IFREG
    }

    pub fn is_symlink(&self) -> bool {
        (self.mode & S_IFMT) == S_IFLNK
    }

    pub fn symlink_target(&self) -> Option<String> {
        self.is_symlink()
            .then(|| String::from_utf8_lossy(&self.data).into_owned())
    }
}

/// In-memory representation of an Android `ramdisk.img` (`cpio.gz` or raw `cpio`).
#[derive(Debug, Clone, Default)]
pub struct RamdiskArchive {
    entries: Vec<CpioEntry>,
}

impl RamdiskArchive {
    pub fn new() -> Self {
        Self {
            entries: Vec::new(),
        }
    }

    /// Reads a gzip-compressed or raw `newc` cpio ramdisk from `path`.
    pub fn read_from_file(path: &Path) -> Result<Self, FirmwareError> {
        let bytes = fs::read(path)?;
        if bytes.starts_with(&[0x1f, 0x8b]) {
            Self::from_gzip_bytes(&bytes)
        } else {
            Self::from_cpio_bytes(&bytes)
        }
    }

    /// Decodes a gzip-compressed `newc` cpio archive from bytes.
    pub fn from_gzip_bytes(gz_bytes: &[u8]) -> Result<Self, FirmwareError> {
        let mut decoder = GzDecoder::new(gz_bytes);
        let mut cpio = Vec::new();
        decoder
            .read_to_end(&mut cpio)
            .map_err(|e| FirmwareError::Transplant(format!("failed to gunzip ramdisk: {e}")))?;
        Self::from_cpio_bytes(&cpio)
    }

    /// Parses an uncompressed SVR4 `newc` (`070701` / `070702`) cpio stream.
    pub fn from_cpio_bytes(data: &[u8]) -> Result<Self, FirmwareError> {
        let mut entries = Vec::new();
        // Remember payload bytes for hardlink groups keyed by (devmajor, devminor, ino).
        let mut hardlink_data: HashMap<(u32, u32, u32), Vec<u8>> = HashMap::new();
        let mut pos = 0usize;

        while pos + CPIO_HEADER_LEN <= data.len() {
            let magic = &data[pos..pos + 6];
            if magic != CPIO_NEWC_MAGIC && magic != CPIO_CRC_MAGIC {
                return Err(FirmwareError::Transplant(format!(
                    "invalid cpio magic at offset {pos}: {:?}",
                    String::from_utf8_lossy(magic)
                )));
            }

            let ino = parse_hex_u32(&data[pos + 6..pos + 14])?;
            let mode = parse_hex_u32(&data[pos + 14..pos + 22])?;
            let uid = parse_hex_u32(&data[pos + 22..pos + 30])?;
            let gid = parse_hex_u32(&data[pos + 30..pos + 38])?;
            let nlink = parse_hex_u32(&data[pos + 38..pos + 46])?;
            let mtime = parse_hex_u32(&data[pos + 46..pos + 54])?;
            let filesize = parse_hex_u32(&data[pos + 54..pos + 62])? as usize;
            let devmajor = parse_hex_u32(&data[pos + 62..pos + 70])?;
            let devminor = parse_hex_u32(&data[pos + 70..pos + 78])?;
            let rdevmajor = parse_hex_u32(&data[pos + 78..pos + 86])?;
            let rdevminor = parse_hex_u32(&data[pos + 86..pos + 94])?;
            let namesize = parse_hex_u32(&data[pos + 94..pos + 102])? as usize;

            pos += CPIO_HEADER_LEN;
            if namesize == 0 || pos + namesize > data.len() {
                return Err(FirmwareError::Transplant(
                    "truncated cpio entry filename".to_string(),
                ));
            }
            let raw_name = &data[pos..pos + namesize - 1];
            let name = String::from_utf8_lossy(raw_name)
                .trim_start_matches("./")
                .to_string();
            pos = align4(pos + namesize);

            if pos + filesize > data.len() {
                return Err(FirmwareError::Transplant(format!(
                    "truncated cpio payload for '{name}'"
                )));
            }
            let payload = data[pos..pos + filesize].to_vec();
            pos = align4(pos + filesize);

            if name == CPIO_TRAILER {
                break;
            }
            if name.is_empty() || name == "." {
                continue;
            }

            let entry_data = if (mode & S_IFMT) == S_IFREG && nlink > 1 {
                let key = (devmajor, devminor, ino);
                if !payload.is_empty() {
                    hardlink_data.insert(key, payload.clone());
                    payload
                } else if let Some(prev) = hardlink_data.get(&key) {
                    prev.clone()
                } else {
                    payload
                }
            } else {
                payload
            };

            entries.push(CpioEntry {
                name,
                ino,
                mode,
                uid,
                gid,
                nlink,
                mtime,
                devmajor,
                devminor,
                rdevmajor,
                rdevminor,
                data: entry_data,
            });
        }

        // Retroactively populate earlier zero-length hardlink siblings (in SVR4
        // newc format, the payload is stored on the *last* link sharing an inode).
        for entry in &mut entries {
            if entry.is_file() && entry.nlink > 1 && entry.data.is_empty() {
                let key = (entry.devmajor, entry.devminor, entry.ino);
                if let Some(bytes) = hardlink_data.get(&key) {
                    entry.data = bytes.clone();
                }
            }
        }

        Ok(Self { entries })
    }

    /// Serializes entries back into an SVR4 `newc` (`070701`) cpio stream.
    ///
    /// Preserves hardlink groups (entries with identical original `nlink > 1`,
    /// `ino > 0`, and identical `data`) by emitting the payload on the last link.
    pub fn to_cpio_bytes(&self) -> Vec<u8> {
        let mut sorted: Vec<&CpioEntry> = self.entries.iter().collect();
        sorted.sort_by(|a, b| a.name.cmp(&b.name));

        // Identify hardlink groups that still have >= 2 members.
        let mut group_counts: HashMap<(u32, u32, u32), usize> = HashMap::new();
        for e in &sorted {
            if e.is_file() && e.nlink > 1 && e.ino != 0 {
                *group_counts
                    .entry((e.devmajor, e.devminor, e.ino))
                    .or_insert(0) += 1;
            }
        }
        let mut group_emitted: HashMap<(u32, u32, u32), usize> = HashMap::new();

        let mut out = Vec::new();
        let mut next_ino = 300_000u32;
        let mut mapped_ino: HashMap<(u32, u32, u32), u32> = HashMap::new();

        for e in sorted {
            let key = (e.devmajor, e.devminor, e.ino);
            let is_hardlink_group =
                e.is_file() && e.nlink > 1 && e.ino != 0 && group_counts.get(&key).copied().unwrap_or(0) > 1;

            let (ino, nlink, payload_slice): (u32, u32, &[u8]) = if is_hardlink_group {
                let total = group_counts[&key];
                let seen = group_emitted.entry(key).or_insert(0);
                *seen += 1;
                let assigned_ino = *mapped_ino.entry(key).or_insert_with(|| {
                    let v = next_ino;
                    next_ino += 1;
                    v
                });
                let data_slice = if *seen == total { e.data.as_slice() } else { &[] };
                (assigned_ino, total as u32, data_slice)
            } else {
                let v = next_ino;
                next_ino += 1;
                let nl = if e.is_dir() { 2 } else { 1 };
                (v, nl, e.data.as_slice())
            };

            write_cpio_entry(
                &mut out,
                &e.name,
                ino,
                e.mode,
                e.uid,
                e.gid,
                nlink,
                e.mtime,
                e.devmajor,
                e.devminor,
                e.rdevmajor,
                e.rdevminor,
                payload_slice,
            );
        }

        // Emit standard trailer aligned to 512 bytes (matches mkbootfs/cpio).
        write_cpio_entry(&mut out, CPIO_TRAILER, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0, &[]);
        let rem = out.len() % 512;
        if rem != 0 {
            out.resize(out.len() + (512 - rem), 0);
        }
        out
    }

    /// Compresses the serialized cpio stream with gzip.
    pub fn to_gzip_bytes(&self) -> Result<Vec<u8>, FirmwareError> {
        let cpio = self.to_cpio_bytes();
        let mut encoder = GzEncoder::new(Vec::new(), Compression::default());
        encoder.write_all(&cpio)?;
        encoder
            .finish()
            .map_err(|e| FirmwareError::Transplant(format!("failed to gzip ramdisk: {e}")))
    }

    /// Writes the gzip-compressed ramdisk image to `out_path`.
    pub fn write_gzip_to_file(&self, out_path: &Path) -> Result<(), FirmwareError> {
        if let Some(parent) = out_path.parent()
            && !parent.as_os_str().is_empty()
        {
            fs::create_dir_all(parent)?;
        }
        let gz = self.to_gzip_bytes()?;
        let mut f = File::create(out_path)?;
        f.write_all(&gz)?;
        f.flush()?;
        Ok(())
    }

    pub fn entries(&self) -> &[CpioEntry] {
        &self.entries
    }

    pub fn len(&self) -> usize {
        self.entries.len()
    }

    pub fn is_empty(&self) -> bool {
        self.entries.is_empty()
    }

    pub fn contains(&self, name: &str) -> bool {
        let norm = norm_name(name);
        self.entries.iter().any(|e| e.name == norm)
    }

    pub fn get_entry(&self, name: &str) -> Option<&CpioEntry> {
        let norm = norm_name(name);
        self.entries.iter().find(|e| e.name == norm)
    }

    pub fn get_file(&self, name: &str) -> Option<&[u8]> {
        let entry = self.get_entry(name)?;
        entry.is_file().then_some(entry.data.as_slice())
    }

    pub fn remove(&mut self, name: &str) -> bool {
        let norm = norm_name(name);
        let before = self.entries.len();
        self.entries.retain(|e| e.name != norm);
        self.entries.len() != before
    }

    /// Removes all entries matching `predicate` and returns how many were removed.
    pub fn remove_matching(&mut self, mut predicate: impl FnMut(&str) -> bool) -> usize {
        let before = self.entries.len();
        self.entries.retain(|e| !predicate(&e.name));
        before - self.entries.len()
    }

    /// Removes all `*.goldfish*` and `*.ranchu*` entries from the ramdisk.
    pub fn remove_qemu_entries(&mut self) -> usize {
        self.remove_matching(|name| {
            let lower = name.to_ascii_lowercase();
            lower.contains("goldfish") || lower.contains("ranchu") || lower.contains("qemu")
        })
    }

    /// Inserts or replaces a regular file entry.
    pub fn set_file(&mut self, name: &str, data: Vec<u8>, mode_bits: u32, uid: u32, gid: u32) {
        let norm = norm_name(name);
        let entry = CpioEntry {
            name: norm.clone(),
            ino: 0,
            mode: S_IFREG | (mode_bits & 0o7777),
            uid,
            gid,
            nlink: 1,
            mtime: 0,
            devmajor: 0,
            devminor: 0,
            rdevmajor: 0,
            rdevminor: 0,
            data,
        };
        if let Some(existing) = self.entries.iter_mut().find(|e| e.name == norm) {
            *existing = entry;
        } else {
            self.entries.push(entry);
        }
    }

    /// Inserts or replaces a directory entry.
    pub fn set_dir(&mut self, name: &str, mode_bits: u32, uid: u32, gid: u32) {
        let norm = norm_name(name);
        let entry = CpioEntry {
            name: norm.clone(),
            ino: 0,
            mode: S_IFDIR | (mode_bits & 0o7777),
            uid,
            gid,
            nlink: 2,
            mtime: 0,
            devmajor: 0,
            devminor: 0,
            rdevmajor: 0,
            rdevminor: 0,
            data: Vec::new(),
        };
        if let Some(existing) = self.entries.iter_mut().find(|e| e.name == norm) {
            *existing = entry;
        } else {
            self.entries.push(entry);
        }
    }

    /// Inserts or replaces a symlink entry.
    pub fn set_symlink(&mut self, name: &str, target: &str, mode_bits: u32, uid: u32, gid: u32) {
        let norm = norm_name(name);
        let entry = CpioEntry {
            name: norm.clone(),
            ino: 0,
            mode: S_IFLNK | (mode_bits & 0o7777),
            uid,
            gid,
            nlink: 1,
            mtime: 0,
            devmajor: 0,
            devminor: 0,
            rdevmajor: 0,
            rdevminor: 0,
            data: target.as_bytes().to_vec(),
        };
        if let Some(existing) = self.entries.iter_mut().find(|e| e.name == norm) {
            *existing = entry;
        } else {
            self.entries.push(entry);
        }
    }

    /// Enforces explicit Android rootfs POSIX uid/gid/mode rules across all entries.
    pub fn normalize_android_permissions(&mut self) {
        for entry in &mut self.entries {
            let (mode, uid, gid) = android_rootfs_perms(entry);
            entry.mode = mode;
            entry.uid = uid;
            entry.gid = gid;
        }
    }

    /// Patches `export BOOTCLASSPATH ...` in `init.environ.rc` (API 19+) or
    /// `init.rc` (API 16-18) so TouchWiz framework jars are loaded in order.
    ///
    /// Returns the name of the rc file patched, or `None` if no target rc file exists.
    pub fn patch_bootclasspath_in_rc(&mut self, bootclasspath: &str) -> Option<String> {
        let target_rc = if self.contains("init.environ.rc") {
            "init.environ.rc"
        } else if self.contains("init.rc") {
            "init.rc"
        } else {
            return None;
        };

        let raw = self.get_file(target_rc)?.to_vec();
        let text = String::from_utf8_lossy(&raw);
        let mut out = String::with_capacity(text.len() + bootclasspath.len() + 32);
        let mut replaced = false;

        for line in text.lines() {
            let trimmed = line.trim_start();
            if trimmed.starts_with("export BOOTCLASSPATH ") {
                if !replaced {
                    let indent_len = line.len() - trimmed.len();
                    out.push_str(&line[..indent_len]);
                    out.push_str("export BOOTCLASSPATH ");
                    out.push_str(bootclasspath);
                    out.push('\n');
                    replaced = true;
                }
                continue;
            }
            out.push_str(line);
            out.push('\n');
        }

        if !replaced {
            if target_rc == "init.environ.rc" {
                out.push_str("    export BOOTCLASSPATH ");
                out.push_str(bootclasspath);
                out.push('\n');
            } else {
                // Insert under `on init` in init.rc if present.
                let mut inserted = String::with_capacity(out.len() + bootclasspath.len() + 32);
                let mut done = false;
                for line in out.lines() {
                    inserted.push_str(line);
                    inserted.push('\n');
                    if !done && line.trim() == "on init" {
                        inserted.push_str("    export BOOTCLASSPATH ");
                        inserted.push_str(bootclasspath);
                        inserted.push('\n');
                        done = true;
                    }
                }
                if !done {
                    inserted.push_str("\non init\n    export BOOTCLASSPATH ");
                    inserted.push_str(bootclasspath);
                    inserted.push('\n');
                }
                out = inserted;
            }
        }

        let (mode, uid, gid) = (0o750, 0, 0);
        self.set_file(target_rc, out.into_bytes(), mode, uid, gid);
        Some(target_rc.to_string())
    }

    /// Marks `service <service_name> ...` in `init.rc` as `disabled` so it does
    /// not auto-start with `class main` before target-specific dependencies are ready.
    ///
    /// Returns `true` if the service block was found (whether newly disabled or already disabled).
    pub fn disable_service_in_init_rc(&mut self, service_name: &str) -> bool {
        let Some(raw) = self.get_file("init.rc").map(|b| b.to_vec()) else {
            return false;
        };
        let text = String::from_utf8_lossy(&raw);
        let prefix_space = format!("service {service_name} ");
        let prefix_exact = format!("service {service_name}");

        let lines: Vec<&str> = text.lines().collect();
        let mut out = String::with_capacity(text.len() + 32);
        let mut found = false;
        let mut modified = false;
        let mut i = 0;

        while i < lines.len() {
            let line = lines[i];
            let trimmed = line.trim_start();
            if trimmed.starts_with(&prefix_space) || trimmed == prefix_exact {
                found = true;
                let mut end = i + 1;
                let mut already_disabled = false;
                while end < lines.len() {
                    let next = lines[end];
                    let next_trim = next.trim();
                    if next_trim.is_empty()
                        || (!next.starts_with(' ') && !next.starts_with('\t'))
                    {
                        break;
                    }
                    if next_trim == "disabled" {
                        already_disabled = true;
                    }
                    end += 1;
                }
                out.push_str(line);
                out.push('\n');
                if !already_disabled {
                    out.push_str("    disabled\n");
                    modified = true;
                }
                for body_line in &lines[i + 1..end] {
                    out.push_str(body_line);
                    out.push('\n');
                }
                i = end;
                continue;
            }
            out.push_str(line);
            out.push('\n');
            i += 1;
        }

        if modified {
            self.set_file("init.rc", out.into_bytes(), 0o750, 0, 0);
        }
        found
    }

    /// Extracts `export BOOTCLASSPATH ...` from `init.environ.rc` or `init.rc`.
    pub fn extract_bootclasspath(&self) -> Option<String> {
        for candidate in ["init.environ.rc", "init.rc"] {
            if let Some(bytes) = self.get_file(candidate) {
                let text = String::from_utf8_lossy(bytes);
                for line in text.lines() {
                    if let Some(rest) = line.trim().strip_prefix("export BOOTCLASSPATH ") {
                        let val = rest.trim();
                        if !val.is_empty() {
                            return Some(val.to_string());
                        }
                    }
                }
            }
        }
        None
    }
}

/// Returns the explicit POSIX `(mode_with_type, uid, gid)` table entry for an
/// Android rootfs path, preserving unknown entries' original values when valid.
pub fn android_rootfs_perms(entry: &CpioEntry) -> (u32, u32, u32) {
    let name = entry.name.as_str();
    if entry.is_symlink() {
        return match name {
            "sbin/ueventd" | "sbin/watchdogd" => (S_IFLNK | 0o750, 0, 0),
            _ => (S_IFLNK | (entry.mode & 0o7777).max(0o750), entry.uid, entry.gid),
        };
    }
    if entry.is_dir() {
        return match name {
            "data" => (S_IFDIR | 0o771, 0, 0),
            "sbin" => (S_IFDIR | 0o750, 0, 0),
            "dev" | "proc" | "sys" | "system" | "cache" | "mnt" | "storage" | "vendor" => {
                (S_IFDIR | 0o755, 0, 0)
            }
            _ => (S_IFDIR | (entry.mode & 0o7777).max(0o755), entry.uid, entry.gid),
        };
    }
    match name {
        "init" => (S_IFREG | 0o750, 0, 0),
        "default.prop" | "sepolicy" | "file_contexts" | "property_contexts" | "seapp_contexts" => {
            (S_IFREG | 0o644, 0, 0)
        }
        "backdroid-net.sh" | "backdroid-usb.sh" => (S_IFREG | 0o755, 0, 0),
        n if n.starts_with("sbin/") => (S_IFREG | 0o750, 0, 0),
        n if n.starts_with("fstab.") => (S_IFREG | 0o640, 0, 0),
        n if n.starts_with("ueventd") && n.ends_with(".rc") => (S_IFREG | 0o644, 0, 0),
        n if n.ends_with(".rc") => (S_IFREG | 0o750, 0, 0),
        _ => (entry.mode, entry.uid, entry.gid),
    }
}

fn norm_name(name: &str) -> String {
    name.trim_start_matches("./")
        .trim_start_matches('/')
        .to_string()
}

fn align4(n: usize) -> usize {
    (n + 3) & !3
}

fn parse_hex_u32(slice: &[u8]) -> Result<u32, FirmwareError> {
    let s = std::str::from_utf8(slice)
        .map_err(|_| FirmwareError::Transplant("invalid UTF-8 in cpio header field".to_string()))?;
    u32::from_str_radix(s, 16)
        .map_err(|e| FirmwareError::Transplant(format!("invalid hex '{s}' in cpio header: {e}")))
}

#[allow(clippy::too_many_arguments)]
fn write_cpio_entry(
    out: &mut Vec<u8>,
    name: &str,
    ino: u32,
    mode: u32,
    uid: u32,
    gid: u32,
    nlink: u32,
    mtime: u32,
    devmajor: u32,
    devminor: u32,
    rdevmajor: u32,
    rdevminor: u32,
    data: &[u8],
) {
    let name_bytes = name.as_bytes();
    let namesize = name_bytes.len() + 1;
    let header = format!(
        "070701{ino:08X}{mode:08X}{uid:08X}{gid:08X}{nlink:08X}{mtime:08X}{:08X}{devmajor:08X}{devminor:08X}{rdevmajor:08X}{rdevminor:08X}{namesize:08X}{:08X}",
        data.len(),
        0u32
    );
    out.extend_from_slice(header.as_bytes());
    out.extend_from_slice(name_bytes);
    out.push(0);
    while !out.len().is_multiple_of(4) {
        out.push(0);
    }
    out.extend_from_slice(data);
    while !out.len().is_multiple_of(4) {
        out.push(0);
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn ramdisk_cpio_gz_roundtrip_preserves_modes_symlinks_uids() {
        let mut rd = RamdiskArchive::new();
        rd.set_dir("sbin", 0o750, 0, 0);
        rd.set_dir("data", 0o771, 1000, 1000);
        rd.set_file("init", b"FAKE_INIT".to_vec(), 0o750, 0, 0);
        rd.set_file("sbin/adbd", b"FAKE_ADBD".to_vec(), 0o750, 0, 0);
        rd.set_symlink("sbin/ueventd", "../init", 0o750, 0, 0);
        rd.set_file("init.goldfish.rc", b"goldfish".to_vec(), 0o750, 0, 0);
        rd.set_file("fstab.ranchu", b"ranchu".to_vec(), 0o640, 0, 0);
        rd.set_file("ueventd.goldfish.rc", b"goldfish".to_vec(), 0o644, 0, 0);
        rd.set_file(
            "init.environ.rc",
            b"on init\n    export BOOTCLASSPATH /system/framework/core.jar\n".to_vec(),
            0o750,
            0,
            0,
        );

        let removed = rd.remove_qemu_entries();
        assert_eq!(removed, 3);
        assert!(!rd.contains("init.goldfish.rc"));
        assert!(!rd.contains("fstab.ranchu"));
        assert!(!rd.contains("ueventd.goldfish.rc"));

        let patched = rd
            .patch_bootclasspath_in_rc("/system/framework/core.jar:/system/framework/twframework.jar");
        assert_eq!(patched.as_deref(), Some("init.environ.rc"));

        rd.set_file("fstab.backdroid", b"/dev/block/vda /system ext4 ro wait\n".to_vec(), 0o640, 0, 0);
        rd.normalize_android_permissions();

        let gz = rd.to_gzip_bytes().unwrap();
        let decoded = RamdiskArchive::from_gzip_bytes(&gz).unwrap();

        assert_eq!(decoded.get_file("init"), Some(b"FAKE_INIT".as_slice()));
        let ueventd = decoded.get_entry("sbin/ueventd").unwrap();
        assert!(ueventd.is_symlink());
        assert_eq!(ueventd.symlink_target().as_deref(), Some("../init"));
        assert_eq!(ueventd.mode & 0o7777, 0o750);
        assert_eq!(ueventd.uid, 0);
        assert_eq!(ueventd.gid, 0);
        assert_eq!(decoded.get_entry("data").unwrap().mode & 0o7777, 0o771);
        assert_eq!(
            decoded.extract_bootclasspath().as_deref(),
            Some("/system/framework/core.jar:/system/framework/twframework.jar")
        );
    }

    #[test]
    fn real_aosp_api19_ramdisk_roundtrip() {
        let Some(ws_root) = Path::new(env!("CARGO_MANIFEST_DIR"))
            .parent()
            .and_then(|p| p.parent())
        else {
            return;
        };
        let path = ws_root.join(".sources/aosp-api19/armeabi-v7a/ramdisk.img");
        if !path.is_file() {
            return;
        }
        let rd = RamdiskArchive::read_from_file(&path).unwrap();
        assert!(rd.contains("init"));
        assert!(rd.contains("sbin/adbd"));
        assert!(rd.get_entry("sbin/ueventd").unwrap().is_symlink());
        assert!(rd.contains("init.ranchu.rc"));

        let gz = rd.to_gzip_bytes().unwrap();
        let rd2 = RamdiskArchive::from_gzip_bytes(&gz).unwrap();
        assert_eq!(rd.len(), rd2.len());
        assert_eq!(rd.get_file("init"), rd2.get_file("init"));
    }

    #[test]
    fn disable_service_in_init_rc_marks_only_target_service() {
        let mut rd = RamdiskArchive::default();
        let init_rc = "\
service ril-daemon /system/bin/rild
    class main
    socket rild stream 660 root radio

service surfaceflinger /system/bin/surfaceflinger
    class main
";
        rd.set_file("init.rc", init_rc.as_bytes().to_vec(), 0o750, 0, 0);
        assert!(rd.disable_service_in_init_rc("ril-daemon"));
        let patched = String::from_utf8(rd.get_file("init.rc").unwrap().to_vec()).unwrap();
        assert!(patched.contains("service ril-daemon /system/bin/rild\n    disabled\n    class main\n"));
        assert!(patched.contains("service surfaceflinger /system/bin/surfaceflinger\n    class main\n"));
        assert_eq!(patched.matches("    disabled").count(), 1);
        // Idempotent on second call.
        assert!(rd.disable_service_in_init_rc("ril-daemon"));
        let patched2 = String::from_utf8(rd.get_file("init.rc").unwrap().to_vec()).unwrap();
        assert_eq!(patched2.matches("    disabled").count(), 1);
    }
}
