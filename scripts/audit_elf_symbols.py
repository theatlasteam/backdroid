#!/usr/bin/env python3
"""Audit BackDroid ARMv7 guest shim ELF binaries against AOSP API 19 / API 16 syslibs.

Checks for every .so in build/shims/api{19,16}/{egl,hw}/:
  1. ELF32, little-endian, EM_ARM (40), ET_DYN, EABI5 flags
  2. Every DT_NEEDED exists in syslibs-api{api}/ (or companion shim dir)
  3. Zero unresolved GLOBAL/non-weak UND dynamic symbols
  4. Zero QEMU/goldfish/ranchu/emulation runtime dependencies or strings
  5. Records exported EGL/GLES/HMI symbol counts and weak undefined symbols
"""

from pathlib import Path
import os
import re
import subprocess
import sys

ROOT = str(Path(__file__).resolve().parent.parent)
OUT_PATH = os.path.join(ROOT, "artifacts/verification/shims-symbol-audit.txt")
FORBIDDEN_NEEDED = ("goldfish", "ranchu", "qemud", "qemu-props", "emulation", "qemu", "libnativewindow", "libstlport", "libc++_shared")
FORBIDDEN_STRINGS = ("qemud", "qemu-props", "ro.kernel.qemu", "libEGL_emulation", "goldfish", "ranchu")


def run(cmd):
    return subprocess.run(cmd, capture_output=True, text=True, check=True).stdout


def parse_elf_header(path):
    # Use LC_ALL=C for locale-independent readelf output
    env = dict(os.environ, LC_ALL="C")
    out = subprocess.run(["readelf", "-h", path], capture_output=True, text=True, check=True, env=env).stdout
    info = {}
    for key, pat in [
        ("class", r"Class:\s+(\S+)"),
        ("data", r"Data:\s+(.+)"),
        ("type", r"Type:\s+(\S+)"),
        ("machine", r"Machine:\s+(.+)"),
        ("flags", r"Flags:\s+(.+)"),
    ]:
        m = re.search(pat, out)
        info[key] = m.group(1).strip() if m else "UNKNOWN"
    return info


def parse_dynamic(path):
    env = dict(os.environ, LC_ALL="C")
    out = subprocess.run(["readelf", "-d", path], capture_output=True, text=True, check=True, env=env).stdout
    needed = re.findall(r"\(NEEDED\)\s+Shared library:\s+\[([^\]]+)\]", out)
    soname_m = re.search(r"\(SONAME\)\s+Library soname:\s+\[([^\]]+)\]", out)
    soname = soname_m.group(1) if soname_m else ""
    has_sysv_hash = "(HASH)" in out
    has_gnu_hash = "(GNU_HASH)" in out
    return needed, soname, has_sysv_hash, has_gnu_hash


def parse_dynsyms(path):
    env = dict(os.environ, LC_ALL="C")
    out = subprocess.run(["readelf", "--wide", "--dyn-syms", path], capture_output=True, text=True, check=True, env=env).stdout
    defined = set()
    undef_strong = set()
    undef_weak = set()
    for line in out.splitlines():
        m = re.match(r"\s*\d+:\s+[0-9a-fA-F]+\s+\d+\s+(\S+)\s+(\S+)\s+\S+\s+(\S+)\s+(\S+)", line)
        if not m:
            continue
        _stype, bind, ndx, name = m.group(1), m.group(2), m.group(3), m.group(4)
        # Strip symbol version suffixes like @LIBC
        base_name = name.split("@")[0]
        if ndx == "UND":
            if bind == "WEAK":
                undef_weak.add(base_name)
            else:
                undef_strong.add(base_name)
        else:
            if bind in ("GLOBAL", "WEAK", "UNIQUE"):
                defined.add(base_name)
    return defined, undef_strong, undef_weak


def check_forbidden_strings(path):
    data = open(path, "rb").read().lower()
    hits = []
    for s in FORBIDDEN_STRINGS:
        if s.lower().encode("ascii") in data:
            hits.append(s)
    return hits


def audit_api(api, report_lines):
    syslibs_dir = os.path.join(ROOT, f"build/shims/syslibs-api{api}")
    shim_base = os.path.join(ROOT, f"build/shims/api{api}")
    shim_dirs = [os.path.join(shim_base, "egl"), os.path.join(shim_base, "hw")]

    report_lines.append("=" * 72)
    report_lines.append(f"API {api} SHIM AUDIT")
    report_lines.append("=" * 72)

    # Index all available syslibs (.so)
    syslib_files = {}
    for sub in ("", "egl", "hw"):
        d = os.path.join(syslibs_dir, sub) if sub else syslibs_dir
        if not os.path.isdir(d):
            continue
        for f in os.listdir(d):
            if f.endswith(".so"):
                syslib_files.setdefault(f, os.path.join(d, f))

    shim_files = []
    for d in shim_dirs:
        if os.path.isdir(d):
            for f in sorted(os.listdir(d)):
                if f.endswith(".so"):
                    shim_files.append(os.path.join(d, f))

    if not shim_files:
        report_lines.append(f"ERROR: no shim .so files found for API {api}")
        return False

    # Build export index across all syslibs + all shims for this API
    # Cache per-lib exports so we check strictly against DT_NEEDED closure too
    exports_cache = {}

    def get_exports(p):
        if p not in exports_cache:
            d, _, _ = parse_dynsyms(p)
            exports_cache[p] = d
        return exports_cache[p]

    shim_by_name = {os.path.basename(p): p for p in shim_files}
    all_ok = True

    for path in shim_files:
        name = os.path.basename(path)
        size = os.path.getsize(path)
        hdr = parse_elf_header(path)
        needed, soname, has_sysv, has_gnu = parse_dynamic(path)
        defined, undef_strong, undef_weak = parse_dynsyms(path)

        errors = []
        if hdr["class"] != "ELF32":
            errors.append(f"bad class {hdr['class']}")
        if "little endian" not in hdr["data"]:
            errors.append(f"bad endianness {hdr['data']}")
        if hdr["type"] != "DYN":
            errors.append(f"bad type {hdr['type']}")
        if hdr["machine"] != "ARM":
            errors.append(f"bad machine {hdr['machine']}")
        if "Version5 EABI" not in hdr["flags"]:
            errors.append(f"missing EABI5 in flags {hdr['flags']}")
        if not has_sysv:
            errors.append("missing SysV DT_HASH (required by API 16/19 Bionic linker)")

        # Check DT_NEEDED existence and forbidden deps
        dep_exports = set()
        missing_needed = []
        for dep in needed:
            for tok in FORBIDDEN_NEEDED:
                if tok in dep.lower():
                    errors.append(f"forbidden DT_NEEDED: {dep}")
            if dep in syslib_files:
                dep_exports |= get_exports(syslib_files[dep])
            elif dep in shim_by_name:
                dep_exports |= get_exports(shim_by_name[dep])
            else:
                missing_needed.append(dep)
        if missing_needed:
            errors.append(f"missing DT_NEEDED in syslibs-api{api}: {missing_needed}")

        # Transitive closure of DT_NEEDED for symbols like libc -> libdl / libm / etc.
        visited = set(needed)
        queue = list(needed)
        while queue:
            dep = queue.pop()
            p = syslib_files.get(dep) or shim_by_name.get(dep)
            if not p:
                continue
            dep_exports |= get_exports(p)
            sub_needed, _, _, _ = parse_dynamic(p)
            for sn in sub_needed:
                if sn not in visited:
                    visited.add(sn)
                    queue.append(sn)

        unresolved = sorted(sym for sym in undef_strong if sym not in dep_exports)
        if unresolved:
            errors.append(f"unresolved strong UND symbols ({len(unresolved)}): {unresolved}")

        qemu_hits = check_forbidden_strings(path)
        if qemu_hits:
            errors.append(f"forbidden QEMU/emulation strings found: {qemu_hits}")

        status = "PASS" if not errors else "FAIL"
        if errors:
            all_ok = False

        report_lines.append(f"\n[{status}] {os.path.relpath(path, ROOT)} ({size:,} bytes)")
        report_lines.append(f"  ELF: {hdr['class']}, {hdr['machine']}, {hdr['flags']}")
        report_lines.append(f"  SONAME: {soname or '(none)'} | HASH: sysv={has_sysv} gnu={has_gnu}")
        report_lines.append(f"  DT_NEEDED: {', '.join(needed) if needed else '(none)'}")
        report_lines.append(f"  Exported symbols: {len(defined)} | Strong UND unresolved: {len(unresolved)} | Weak UND: {len(undef_weak)}")
        unresolved_weak = sorted(sym for sym in undef_weak if sym not in dep_exports)
        if unresolved_weak:
            report_lines.append(f"    weak UND unresolved ({len(unresolved_weak)}): {', '.join(unresolved_weak[:20])}")
        elif undef_weak:
            report_lines.append(f"    weak UND (all {len(undef_weak)} resolved in DT_NEEDED closure): {', '.join(sorted(undef_weak)[:20])}{' ...' if len(undef_weak) > 20 else ''}")
        if "libEGL_" in name:
            egl_syms = sorted(s for s in defined if s.startswith("egl") or s == "libEGL_swiftshader")
            report_lines.append(f"  EGL exports ({len(egl_syms)}): {', '.join(egl_syms[:12])} ...")
        elif "libGLESv2_" in name:
            gl_syms = sorted(s for s in defined if s.startswith("gl") or s == "libGLESv2_swiftshader")
            report_lines.append(f"  GLESv2/v3 exports ({len(gl_syms)}) (includes libGLESv2_swiftshader={'libGLESv2_swiftshader' in defined})")
        elif "libGLESv1_CM_" in name:
            gl_syms = sorted(s for s in defined if s.startswith("gl") or s == "libGLES_CM_swiftshader")
            report_lines.append(f"  GLESv1_CM exports ({len(gl_syms)}) (includes libGLES_CM_swiftshader={'libGLES_CM_swiftshader' in defined})")
        elif "/hw/" in path:
            report_lines.append(f"  HAL HMI exported: {'HMI' in defined}")
        for e in errors:
            report_lines.append(f"  ERROR: {e}")

    return all_ok


def main():
    os.makedirs(os.path.dirname(OUT_PATH), exist_ok=True)
    lines = ["BackDroid ARMv7 Shim ELF & Symbol Audit Report"]
    ok19 = audit_api(19, lines)
    ok16 = audit_api(16, lines)
    overall = ok19 and ok16
    lines.append("\n" + "=" * 72)
    lines.append(f"OVERALL: {'PASS' if overall else 'FAIL'} (API 19: {'PASS' if ok19 else 'FAIL'}, API 16: {'PASS' if ok16 else 'FAIL'})")
    lines.append("=" * 72)
    text = "\n".join(lines) + "\n"
    with open(OUT_PATH, "w") as fp:
        fp.write(text)
    print(text)
    return 0 if overall else 1


if __name__ == "__main__":
    sys.exit(main())
