#!/usr/bin/env bash
# Build an OrangeFox/TWRP flashable zip from a built cactus KitKat output dir.
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
SRC="${1:-$ROOT/artifacts/cactus-kitkat-4.4.2}"
OUT="${2:-$ROOT/BackDroid-cactus-kitkat-4.4.2.zip}"
python3 - "$ROOT" "$SRC" "$OUT" <<'PY'
import sys, zipfile, os
root, src, out = sys.argv[1:4]
if os.path.exists(out): os.remove(out)
with zipfile.ZipFile(out, "w", zipfile.ZIP_DEFLATED, compresslevel=6, allowZip64=True) as z:
    z.write(f"{root}/recovery-zip/update-binary", "META-INF/com/google/android/update-binary")
    z.write(f"{root}/recovery-zip/updater-script", "META-INF/com/google/android/updater-script")
    z.write(f"{src}/backdroid-boot.img", "backdroid-boot.img")
    z.write(f"{src}/backdroid-system.img", "backdroid-system.img")
print("wrote", out)
PY
