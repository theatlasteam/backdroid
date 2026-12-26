//! BackDroid CLI — inspect, build, verify, and patch-info subcommands.

use std::env;
use std::fs::{self, File};
use std::io::{BufRead, BufReader, Read, Write};
use std::os::unix::net::UnixStream;
use std::path::{Path, PathBuf};
use std::process::{Child, Command, ExitCode, Stdio};
use std::thread;
use std::time::{Duration, Instant};

use backdroid_fw::{
    BackdroidBuildConfig, RamdiskArchive, TargetKind, TransplantSource, audit_system_image,
    build_backdroid_images, inspect_firmware, is_boot_img, is_sparse_image, list_ext4_entries,
    parse_boot_img_header, parse_sparse_header,
};
use serde::{Deserialize, Serialize};

fn main() -> ExitCode {
    let args: Vec<String> = env::args().skip(1).collect();
    if args.is_empty() || matches!(args[0].as_str(), "-h" | "--help" | "help") {
        print_usage();
        return ExitCode::SUCCESS;
    }

    let result = match args[0].as_str() {
        "inspect" => cmd_inspect(&args[1..]),
        "build" => cmd_build(&args[1..]),
        "verify" => cmd_verify(&args[1..]),
        "patch-info" => cmd_patch_info(),
        other => Err(format!("unknown subcommand '{other}' (run with --help)")),
    };

    match result {
        Ok(()) => ExitCode::SUCCESS,
        Err(msg) => {
            eprintln!("error: {msg}");
            ExitCode::FAILURE
        }
    }
}

fn print_usage() {
    println!(
        "\
BackDroid CLI v{}

USAGE:
    backdroid inspect <file>
    backdroid build --source <aosp-kitkat|aosp-jellybean|PATH> --target <qemu-virt|cactus> --out-dir <DIR> [OPTIONS]
    backdroid verify --kernel <Image> --ramdisk <ramdisk-qemu.img> --system <backdroid-system.img> --userdata <userdata.img> --cache <cache.img> --out-dir <DIR> [OPTIONS]
    backdroid patch-info

BUILD OPTIONS:
    --kernel <PATH>          Pack kernel + generated ramdisk into backdroid-boot.img
    --shims-dir <DIR>        Override bare-metal shims directory (build/shims/api{{19,16}})
    --sparse                 Also emit backdroid-system.sparse.img
    --create-data-images     Also emit clean ext4 userdata.img and cache.img
    --system-size-mb <N>     Minimum/target size for backdroid-system.img in MiB
    --allow-download         Allow downloading AOSP base if absent locally

VERIFY OPTIONS:
    --timeout-secs <N>       Boot completion timeout in seconds (default: 180)
    --adb-port <N>           Host TCP port forwarded to guest adbd :5555 (default: 5555)
",
        backdroid_fw::version()
    );
}

fn cmd_inspect(args: &[String]) -> Result<(), String> {
    let path = args
        .first()
        .map(PathBuf::from)
        .ok_or_else(|| "usage: backdroid inspect <file>".to_string())?;
    if !path.is_file() {
        return Err(format!("file not found: '{}'", path.display()));
    }

    let name_lower = path
        .file_name()
        .map(|s| s.to_string_lossy().to_ascii_lowercase())
        .unwrap_or_default();

    // 1. Odin archives (.tar / .tar.md5 / .zip)
    if name_lower.ends_with(".tar")
        || name_lower.ends_with(".tar.md5")
        || name_lower.ends_with(".zip")
    {
        let pkg = inspect_firmware(&path).map_err(|e| e.to_string())?;
        println!("Format:         {}", pkg.format);
        println!("File:           {} ({} bytes)", pkg.file_name, pkg.file_size);
        if let Some(ref m) = pkg.model_code {
            println!("Model:          {m}");
        }
        if let Some(ref a) = pkg.architecture {
            println!("Architecture:   {a}");
        }
        println!("MD5 status:     {:?}", pkg.md5_status);
        println!("Partitions ({}):", pkg.partitions.len());
        for p in &pkg.partitions {
            let extra = if p.boot_img.is_some() {
                " [ANDROID! boot.img]"
            } else if p.sparse.is_some() {
                " [Android sparse]"
            } else if p.pit.is_some() {
                " [Samsung PIT]"
            } else {
                ""
            };
            println!(
                "  - {:<24} {:>12} bytes  ({}){}",
                p.name, p.size, p.kind, extra
            );
        }
        return Ok(());
    }

    let mut f = File::open(&path).map_err(|e| e.to_string())?;
    let mut head = vec![0u8; 4096];
    let n = f.read(&mut head).map_err(|e| e.to_string())?;
    head.truncate(n);

    // 2. Android boot.img
    if is_boot_img(&head) {
        let hdr = parse_boot_img_header(&head).map_err(|e| e.to_string())?;
        println!("Format:         Android boot.img (v{})", hdr.header_version);
        println!("Page size:      {} bytes", hdr.page_size);
        println!(
            "Kernel:         {} bytes @ {:#010x}",
            hdr.kernel_size, hdr.kernel_addr
        );
        println!(
            "Ramdisk:        {} bytes @ {:#010x}",
            hdr.ramdisk_size, hdr.ramdisk_addr
        );
        if hdr.second_size > 0 {
            println!(
                "Second:         {} bytes @ {:#010x}",
                hdr.second_size, hdr.second_addr
            );
        }
        println!("Tags addr:      {:#010x}", hdr.tags_addr);
        if let (Some(sz), Some(addr)) = (hdr.dtb_size, hdr.dtb_addr) {
            println!("DTB:            {sz} bytes @ {addr:#010x}");
        }
        if !hdr.board_name.is_empty() {
            println!("Board name:     {}", hdr.board_name);
        }
        println!("Cmdline:        {}", hdr.cmdline);
        return Ok(());
    }

    // 3. Android sparse image
    if is_sparse_image(&head) {
        let hdr = parse_sparse_header(&head).map_err(|e| e.to_string())?;
        println!(
            "Format:         Android Sparse Image v{}.{}",
            hdr.major_version, hdr.minor_version
        );
        println!("Block size:     {} bytes", hdr.blk_sz);
        println!("Total blocks:   {}", hdr.total_blks);
        println!("Total chunks:   {}", hdr.total_chunks);
        println!("Uncompressed:   {} bytes", hdr.uncompressed_bytes);
        return Ok(());
    }

    // 4. Raw ext4 image
    if head.len() >= 0x43a && head[0x438] == 0x53 && head[0x439] == 0xEF {
        let entries = list_ext4_entries(&path).map_err(|e| e.to_string())?;
        println!("Format:         Raw ext4 image ({} entries)", entries.len());
        match audit_system_image(&path) {
            Ok(audit) => {
                println!(
                    "Zero-QEMU audit: {}",
                    if audit.passed { "PASS" } else { "FAIL" }
                );
                if !audit.forbidden_entries.is_empty() {
                    println!("  Forbidden files ({}):", audit.forbidden_entries.len());
                    for e in &audit.forbidden_entries {
                        println!("    - {e}");
                    }
                }
                if !audit.forbidden_props.is_empty() {
                    println!("  Forbidden props: {:?}", audit.forbidden_props);
                }
                if !audit.missing_required_shims.is_empty() {
                    println!("  Missing shims:   {:?}", audit.missing_required_shims);
                }
            }
            Err(e) => println!("Audit skipped:   {e}"),
        }
        return Ok(());
    }

    // 5. Ramdisk (gzip cpio or raw newc cpio)
    if head.starts_with(&[0x1f, 0x8b]) || head.starts_with(b"070701") || head.starts_with(b"070702")
    {
        let rd = RamdiskArchive::read_from_file(&path).map_err(|e| e.to_string())?;
        println!("Format:         Android ramdisk ({} entries)", rd.len());
        for e in rd.entries() {
            let kind = if e.is_dir() {
                "d"
            } else if e.is_symlink() {
                "l"
            } else {
                "-"
            };
            let target = e
                .symlink_target()
                .map(|t| format!(" -> {t}"))
                .unwrap_or_default();
            println!(
                "  {kind} {:04o} {:>4}:{:<4} {:>8}  {}{}",
                e.mode & 0o7777,
                e.uid,
                e.gid,
                e.data.len(),
                e.name,
                target
            );
        }
        return Ok(());
    }

    Err(format!("unrecognized image format: '{}'", path.display()))
}

fn cmd_build(args: &[String]) -> Result<(), String> {
    let mut source: Option<TransplantSource> = None;
    let mut target: Option<TargetKind> = None;
    let mut out_dir: Option<PathBuf> = None;
    let mut kernel_path: Option<PathBuf> = None;
    let mut shims_dir: Option<PathBuf> = None;
    let mut emit_sparse = false;
    let mut create_data_images = false;
    let mut system_size_mb: Option<u32> = None;
    let mut allow_download_base = false;

    let mut i = 0;
    while i < args.len() {
        match args[i].as_str() {
            "--source" => {
                let v = next_val(args, &mut i, "--source")?;
                source = Some(TransplantSource::parse(&v)?);
            }
            "--target" => {
                let v = next_val(args, &mut i, "--target")?;
                target = Some(v.parse::<TargetKind>()?);
            }
            "--out-dir" => {
                out_dir = Some(PathBuf::from(next_val(args, &mut i, "--out-dir")?));
            }
            "--kernel" => {
                kernel_path = Some(PathBuf::from(next_val(args, &mut i, "--kernel")?));
            }
            "--shims-dir" => {
                shims_dir = Some(PathBuf::from(next_val(args, &mut i, "--shims-dir")?));
            }
            "--sparse" => emit_sparse = true,
            "--create-data-images" => create_data_images = true,
            "--allow-download" => allow_download_base = true,
            "--system-size-mb" => {
                let v = next_val(args, &mut i, "--system-size-mb")?;
                system_size_mb = Some(
                    v.parse::<u32>()
                        .map_err(|_| format!("invalid --system-size-mb '{v}'"))?,
                );
            }
            other => return Err(format!("unknown flag '{other}' for build")),
        }
        i += 1;
    }

    let cfg = BackdroidBuildConfig {
        source: source.ok_or("--source is required")?,
        target: target.ok_or("--target is required")?,
        out_dir: out_dir.ok_or("--out-dir is required")?,
        kernel_path,
        shims_dir,
        emit_sparse,
        create_data_images,
        system_size_mb,
        allow_download_base,
    };

    let manifest = build_backdroid_images(&cfg, &mut |msg| println!("[build] {msg}"))
        .map_err(|e| e.to_string())?;

    println!(
        "\nBuild succeeded: target={} api={} layout={} shims={} audit={} ramdisk_qemu_removed={}",
        manifest.target,
        manifest.api_level,
        manifest.system_layout,
        manifest.shims_overlaid,
        if manifest.audit.passed { "PASS" } else { "FAIL" },
        manifest.ramdisk_qemu_removed
    );
    let mut keys: Vec<_> = manifest.artifacts.keys().collect();
    keys.sort();
    for k in keys {
        let a = &manifest.artifacts[k];
        println!("  {:<16} {:>12} bytes  {}", k, a.size_bytes, a.path);
    }
    Ok(())
}

fn cmd_patch_info() -> Result<(), String> {
    let root = find_repo_root().unwrap_or_else(|| {
        std::env::current_dir().unwrap_or_else(|_| PathBuf::from("."))
    });
    println!("BackDroid repo root: {}", root.display());

    let patch_dir = root.join("kernel/patches-4.9");
    println!("\nLinux 4.9 patches ({}):", patch_dir.display());
    list_patch_dir(&patch_dir, "")?;

    println!("\nBare-metal ARMv7 shims:");
    for api in [19u32, 16u32] {
        let dir = root.join(format!("build/shims/api{api}"));
        let egl_ok = dir.join("egl/libEGL_swiftshader.so").is_file();
        let gralloc_ok = dir.join("hw/gralloc.default.so").is_file();
        let status = if egl_ok && gralloc_ok {
            "READY"
        } else {
            "MISSING"
        };
        println!("  api{api}: {status} ({})", dir.display());
        if dir.is_dir() {
            for sub in ["egl", "hw"] {
                let sdir = dir.join(sub);
                if let Ok(entries) = fs::read_dir(&sdir) {
                    let mut names: Vec<String> = entries
                        .flatten()
                        .map(|e| e.file_name().to_string_lossy().into_owned())
                        .collect();
                    names.sort();
                    println!("    {sub}/: {}", names.join(", "));
                }
            }
        }
    }
    Ok(())
}

fn list_patch_dir(dir: &Path, prefix: &str) -> Result<(), String> {
    if !dir.is_dir() {
        println!("  (directory not found)");
        return Ok(());
    }
    let mut entries: Vec<_> = fs::read_dir(dir)
        .map_err(|e| e.to_string())?
        .flatten()
        .collect();
    entries.sort_by_key(|e| e.file_name());
    for entry in entries {
        let path = entry.path();
        let name = entry.file_name().to_string_lossy().into_owned();
        if path.is_dir() {
            list_patch_dir(&path, &format!("{prefix}{name}/"))?;
        } else if name.ends_with(".patch") {
            let sz = fs::metadata(&path).map(|m| m.len()).unwrap_or(0);
            println!("  - {prefix}{name} ({sz} bytes)");
        }
    }
    Ok(())
}

#[derive(Debug, Serialize, Deserialize)]
struct ScreenshotStats {
    path: String,
    width: u32,
    height: u32,
    non_black_ratio: f64,
    stddev: f64,
}

#[derive(Debug, Serialize, Deserialize)]
struct VerificationSummary {
    boot_completed: bool,
    boot_time_secs: f64,
    adb_connected: bool,
    focused_window: Option<String>,
    home_screen_screenshot: Option<ScreenshotStats>,
    settings_screenshot: Option<ScreenshotStats>,
    dmesg_log: String,
    logcat_log: Option<String>,
}

struct QemuGuard(Option<Child>);

impl Drop for QemuGuard {
    fn drop(&mut self) {
        if let Some(ref mut child) = self.0 {
            let _ = child.kill();
            let _ = child.wait();
        }
    }
}

fn cmd_verify(args: &[String]) -> Result<(), String> {
    let mut kernel: Option<PathBuf> = None;
    let mut ramdisk: Option<PathBuf> = None;
    let mut system: Option<PathBuf> = None;
    let mut userdata: Option<PathBuf> = None;
    let mut cache: Option<PathBuf> = None;
    let mut out_dir: Option<PathBuf> = None;
    let mut timeout_secs: u64 = 180;
    let mut adb_port: u16 = 5555;

    let mut i = 0;
    while i < args.len() {
        match args[i].as_str() {
            "--kernel" => kernel = Some(PathBuf::from(next_val(args, &mut i, "--kernel")?)),
            "--ramdisk" => ramdisk = Some(PathBuf::from(next_val(args, &mut i, "--ramdisk")?)),
            "--system" => system = Some(PathBuf::from(next_val(args, &mut i, "--system")?)),
            "--userdata" => userdata = Some(PathBuf::from(next_val(args, &mut i, "--userdata")?)),
            "--cache" => cache = Some(PathBuf::from(next_val(args, &mut i, "--cache")?)),
            "--out-dir" => out_dir = Some(PathBuf::from(next_val(args, &mut i, "--out-dir")?)),
            "--timeout-secs" => {
                let v = next_val(args, &mut i, "--timeout-secs")?;
                timeout_secs = v.parse().map_err(|_| format!("invalid --timeout-secs '{v}'"))?;
            }
            "--adb-port" => {
                let v = next_val(args, &mut i, "--adb-port")?;
                adb_port = v.parse().map_err(|_| format!("invalid --adb-port '{v}'"))?;
            }
            other => return Err(format!("unknown flag '{other}' for verify")),
        }
        i += 1;
    }

    let kernel = kernel.ok_or("--kernel is required")?;
    let ramdisk = ramdisk.ok_or("--ramdisk is required")?;
    let system = system.ok_or("--system is required")?;
    let userdata = userdata.ok_or("--userdata is required")?;
    let cache = cache.ok_or("--cache is required")?;
    let out_dir = out_dir.ok_or("--out-dir is required")?;

    fs::create_dir_all(&out_dir).map_err(|e| e.to_string())?;
    let dmesg_log = out_dir.join("dmesg.log");
    let qmp_sock = out_dir.join("qmp.sock");
    let _ = fs::remove_file(&qmp_sock);

    let mut cmd = Command::new("qemu-system-aarch64");
    cmd.args(["-M", "virt", "-cpu", "cortex-a53", "-m", "768M", "-smp", "2"])
        .arg("-kernel")
        .arg(&kernel)
        .arg("-initrd")
        .arg(&ramdisk)
        .args([
            "-append",
            "console=ttyAMA0,115200 androidboot.hardware=backdroid androidboot.selinux=permissive",
        ])
        .arg("-drive")
        .arg(format!("if=none,format=raw,readonly=on,id=sys,file={}", system.display()))
        .args(["-device", "virtio-blk-pci,drive=sys"])
        .arg("-drive")
        .arg(format!("if=none,format=raw,id=data,file={}", userdata.display()))
        .args(["-device", "virtio-blk-pci,drive=data"])
        .arg("-drive")
        .arg(format!("if=none,format=raw,id=cache,file={}", cache.display()))
        .args(["-device", "virtio-blk-pci,drive=cache"])
        .args(["-device", "virtio-gpu-pci,xres=720,yres=1440"])
        .args(["-device", "virtio-keyboard-pci"])
        .args(["-device", "virtio-tablet-pci"])
        .args([
            "-netdev",
            &format!("user,id=net0,hostfwd=tcp::{adb_port}-:5555"),
            "-device",
            "virtio-net-pci,netdev=net0",
            "-qmp",
            &format!("unix:{},server,nowait", qmp_sock.display()),
            "-display",
            "none",
            "-serial",
            &format!("file:{}", dmesg_log.display()),
            "-monitor",
            "none",
        ])
        .stdin(Stdio::null())
        .stdout(Stdio::null())
        .stderr(Stdio::inherit());

    let child = cmd
        .spawn()
        .map_err(|e| format!("failed to spawn qemu-system-aarch64: {e}"))?;
    let mut _guard = QemuGuard(Some(child));

    let adb_addr = format!("127.0.0.1:{adb_port}");
    let start = Instant::now();
    let deadline = start + Duration::from_secs(timeout_secs);
    let mut adb_connected = false;
    let mut boot_completed = false;

    while Instant::now() < deadline {
        if !adb_connected {
            let out = Command::new("adb")
                .args(["connect", &adb_addr])
                .output();
            if let Ok(o) = out {
                let s = String::from_utf8_lossy(&o.stdout);
                if s.contains("connected") {
                    adb_connected = true;
                }
            }
        }
        if adb_connected {
            let out = Command::new("adb")
                .args(["-s", &adb_addr, "shell", "getprop", "sys.boot_completed"])
                .output();
            if let Ok(o) = out
                && String::from_utf8_lossy(&o.stdout).trim() == "1"
            {
                boot_completed = true;
                break;
            }
        }
        thread::sleep(Duration::from_secs(2));
    }

    let boot_time_secs = start.elapsed().as_secs_f64();
    let mut focused_window = None;
    let mut logcat_log = None;
    let mut home_screen_screenshot = None;
    let mut settings_screenshot = None;

    if adb_connected {
        if let Ok(out) = Command::new("adb")
            .args(["-s", &adb_addr, "shell", "dumpsys", "window"])
            .output()
        {
            let text = String::from_utf8_lossy(&out.stdout);
            for line in text.lines() {
                if line.contains("mCurrentFocus=") || line.contains("mFocusedApp=") {
                    focused_window = Some(line.trim().to_string());
                    break;
                }
            }
        }

        if let Ok(out) = Command::new("adb")
            .args(["-s", &adb_addr, "logcat", "-d"])
            .output()
        {
            let lc_path = out_dir.join("logcat.log");
            let _ = fs::write(&lc_path, &out.stdout);
            logcat_log = Some(lc_path.display().to_string());
        }
    }

    if qmp_sock.exists() {
        let ppm = out_dir.join("home.ppm");
        let png = out_dir.join("home.png");
        if qmp_screendump(&qmp_sock, &ppm).is_ok() {
            home_screen_screenshot = convert_and_analyze_screenshot(&ppm, &png).ok();
        }
    }

    if boot_completed && adb_connected {
        let _ = Command::new("adb")
            .args([
                "-s",
                &adb_addr,
                "shell",
                "am",
                "start",
                "-n",
                "com.android.settings/.DeviceInfoSettings",
            ])
            .status();
        thread::sleep(Duration::from_secs(3));
        if qmp_sock.exists() {
            let ppm = out_dir.join("settings.ppm");
            let png = out_dir.join("settings.png");
            if qmp_screendump(&qmp_sock, &ppm).is_ok() {
                settings_screenshot = convert_and_analyze_screenshot(&ppm, &png).ok();
            }
        }
    }

    let summary = VerificationSummary {
        boot_completed,
        boot_time_secs,
        adb_connected,
        focused_window,
        home_screen_screenshot,
        settings_screenshot,
        dmesg_log: dmesg_log.display().to_string(),
        logcat_log,
    };

    let summary_path = out_dir.join("verification-summary.json");
    let json = serde_json::to_string_pretty(&summary).map_err(|e| e.to_string())?;
    fs::write(&summary_path, &json).map_err(|e| e.to_string())?;
    println!("{json}");

    // QemuGuard kills QEMU on return.
    if boot_completed {
        Ok(())
    } else {
        Err(format!(
            "boot did not complete within {timeout_secs}s (see {})",
            summary_path.display()
        ))
    }
}

fn qmp_screendump(qmp_sock: &Path, ppm_path: &Path) -> Result<(), String> {
    let stream = UnixStream::connect(qmp_sock).map_err(|e| e.to_string())?;
    stream
        .set_read_timeout(Some(Duration::from_secs(5)))
        .map_err(|e| e.to_string())?;
    let mut reader = BufReader::new(stream.try_clone().map_err(|e| e.to_string())?);
    let mut writer = stream;

    let mut line = String::new();
    let _ = reader.read_line(&mut line); // QMP greeting

    writer
        .write_all(b"{\"execute\":\"qmp_capabilities\"}\n")
        .map_err(|e| e.to_string())?;
    line.clear();
    let _ = reader.read_line(&mut line);

    let cmd = format!(
        "{{\"execute\":\"screendump\",\"arguments\":{{\"filename\":\"{}\"}}}}\n",
        ppm_path.display()
    );
    writer.write_all(cmd.as_bytes()).map_err(|e| e.to_string())?;
    line.clear();
    let _ = reader.read_line(&mut line);
    Ok(())
}

fn convert_and_analyze_screenshot(ppm_path: &Path, png_path: &Path) -> Result<ScreenshotStats, String> {
    let py = "\
import json, sys, statistics
from PIL import Image
ppm, png = sys.argv[1], sys.argv[2]
im = Image.open(ppm).convert('RGB')
im.save(png)
w, h = im.size
px = list(im.getdata())
non_black = sum(1 for r, g, b in px if (r + g + b) > 12)
luma = [0.299*r + 0.587*g + 0.114*b for r, g, b in px[::16]]
print(json.dumps({
    'path': png,
    'width': w,
    'height': h,
    'non_black_ratio': non_black / max(len(px), 1),
    'stddev': statistics.pstdev(luma) if len(luma) > 1 else 0.0
}))
";
    let out = Command::new("python3")
        .args(["-c", py])
        .arg(ppm_path)
        .arg(png_path)
        .output()
        .map_err(|e| e.to_string())?;
    if !out.status.success() {
        return Err(String::from_utf8_lossy(&out.stderr).trim().to_string());
    }
    serde_json::from_slice(&out.stdout).map_err(|e| e.to_string())
}

fn next_val(args: &[String], idx: &mut usize, flag: &str) -> Result<String, String> {
    *idx += 1;
    args.get(*idx)
        .cloned()
        .ok_or_else(|| format!("missing value for {flag}"))
}

fn find_repo_root() -> Option<PathBuf> {
    if let Ok(cwd) = env::current_dir()
        && cwd.join("Cargo.toml").is_file()
    {
        return Some(cwd);
    }
    if let Ok(exe) = env::current_exe() {
        for anc in exe.ancestors() {
            if anc.join("kernel/patches-4.9").is_dir() {
                return Some(anc.to_path_buf());
            }
        }
    }
    None
}
