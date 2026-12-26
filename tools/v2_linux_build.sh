#!/usr/bin/env bash
# Build Switch V2 (Iowa, sku=1) Stage 1 boot artifacts (bl33.bin + bootargs.txt) natively on Linux
# from prebuilt @switch_release inputs (iPadOS 17.7.11 / 21H461) without Xcode or an Apple Silicon Mac.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/.." && pwd)"

RELEASE_INPUTS=""
IPSW_DIR=""
IOWA_DTB=""
LAUNCHD_DIR=""
INSTALLD_BIN=""
OUT_DIR="$REPO_ROOT/out/v2-linux"
WORK_DIR=""

CLANG_BIN="${CLANG:-clang}"
LD_LLD_BIN="${LD_LLD:-ld.lld}"
LLVM_OBJCOPY_BIN="${LLVM_OBJCOPY:-llvm-objcopy}"
LLVM_READELF_BIN="${LLVM_READELF:-llvm-readelf}"
LZ4_BIN="${LZ4:-lz4}"
PYTHON_BIN="${PYTHON:-python3}"

# Pinned 21H461 constants from ipsw/pins.bzl and boot/BUILD.bazel.
KIND="21H461"
VIRT_BASE="0xfffffff00427c000"
ROOT_VOLUME_UUID="04769D26-2CA0-4825-B443-E2E5F88300F2"
DMA_KERNEL_JSON_SHA256="012162a73b3cb2c8306e7e0a98bae2bdfb4f6cf91d7698feac787939d0c5ffd0"
ADT_SEED_HEX="41d4ed8aee6621528a6a355e703603425eef27f7a8df3c8f3cf4460c943df40e4c8b6d7631620a39969418a79e0cb0817cd0d525a13134285ee356ac8871a940bf7c5ca763a3b3b59a6396a4a5a1a65eb6be4e7192b809aa9472e695a17d5e6492afe92ba9f0d4c9d9831c3c7e4de329dc1d45cc8860982c20d89f67a6bc9863f4d1e123b269c92f815d8dc4c3cd4465fd94347865f56697cabaace0f626ee9eff9073be0c618df269f828ab451859f0812764250cb8cfcf352750e55b3b673a72be976026a8d60fb7182acd76062b23e21bd37f0bbe69e432da1b811cb23fc49a56466fb359c24c2d1cc5bcd9c0fc9c93d1f8f00bac4d25095a25181dde4696"

usage() {
    cat <<'EOF'
Usage: tools/v2_linux_build.sh [options]

Required inputs:
  --release-inputs DIR   Extracted ios-on-switch-lmao-<ver>-image-inputs.tar directory
                         (must contain kernel/kernel.macho, kernel/prelink.json, gpu/, overlay/)
  --ipsw-dir DIR         Directory with extracted 21H461 (iPadOS 17.7.11) IPSW members:
                           kernelcache.decompressed, device_tree.adt,
                           static_trust.trustcache, system_cryptex_trust.trustcache,
                           app_cryptex_trust.trustcache
  --iowa-dtb PATH        Switchroot Iowa (sku=1, e.g. tegra210b01-odin.dtb) FDT binary (< 224 KiB)
  --launchd-dir DIR      Directory with pre-generated 21H461 launchd.plist,
                         launchd.plist.sig, and launchd.trustcache

Optional inputs / overrides:
  --installd PATH        Patched build/switch-apps/installd Mach-O (defaults to LAUNCHD_DIR/installd)
  --out DIR              Output root (default: out/v2-linux)
  --work DIR             Scratch build directory (default: OUT/work)
  --clang BIN            AArch64-capable clang (default: clang)
  --ld-lld BIN           LLD ELF linker (default: ld.lld)
  --llvm-objcopy BIN     llvm-objcopy binary (default: llvm-objcopy)
  --llvm-readelf BIN     llvm-readelf binary (default: llvm-readelf)
  --lz4 BIN              lz4 CLI binary (default: lz4)
  --python BIN           python3 binary (default: python3)
  -h, --help             Show this help message
EOF
}

die() {
    echo "error: $*" >&2
    exit 1
}

need_cmd() {
    command -v "$1" >/dev/null 2>&1 || die "missing required tool in PATH: $1"
}

need_file() {
    [ -f "$1" ] || die "missing required file: $1"
}

while [ "$#" -gt 0 ]; do
    case "$1" in
        --release-inputs) RELEASE_INPUTS="${2:-}"; shift 2 ;;
        --ipsw-dir) IPSW_DIR="${2:-}"; shift 2 ;;
        --iowa-dtb) IOWA_DTB="${2:-}"; shift 2 ;;
        --launchd-dir) LAUNCHD_DIR="${2:-}"; shift 2 ;;
        --installd) INSTALLD_BIN="${2:-}"; shift 2 ;;
        --out) OUT_DIR="${2:-}"; shift 2 ;;
        --work) WORK_DIR="${2:-}"; shift 2 ;;
        --clang) CLANG_BIN="${2:-}"; shift 2 ;;
        --ld-lld) LD_LLD_BIN="${2:-}"; shift 2 ;;
        --llvm-objcopy) LLVM_OBJCOPY_BIN="${2:-}"; shift 2 ;;
        --llvm-readelf) LLVM_READELF_BIN="${2:-}"; shift 2 ;;
        --lz4) LZ4_BIN="${2:-}"; shift 2 ;;
        --python) PYTHON_BIN="${2:-}"; shift 2 ;;
        -h|--help) usage; exit 0 ;;
        *) die "unknown argument: $1" ;;
    esac
done

[ -n "$RELEASE_INPUTS" ] || { usage >&2; die "--release-inputs is required"; }
[ -n "$IPSW_DIR" ] || { usage >&2; die "--ipsw-dir is required"; }
[ -n "$IOWA_DTB" ] || { usage >&2; die "--iowa-dtb is required"; }
[ -n "$LAUNCHD_DIR" ] || { usage >&2; die "--launchd-dir is required"; }

if [ -z "$INSTALLD_BIN" ]; then
    INSTALLD_BIN="$LAUNCHD_DIR/installd"
fi
if [ -z "$WORK_DIR" ]; then
    WORK_DIR="$OUT_DIR/work"
fi

# Resolve @switch_release inputs whether --release-inputs points at the tarball root or its inputs/ subdir.
if [ -d "$RELEASE_INPUTS/inputs/kernel" ]; then
    RELEASE_INPUTS="$RELEASE_INPUTS/inputs"
fi

for cmd in git tar "$PYTHON_BIN" "$LZ4_BIN" "$CLANG_BIN" "$LD_LLD_BIN" "$LLVM_OBJCOPY_BIN" "$LLVM_READELF_BIN"; do
    need_cmd "$cmd"
done

need_file "$RELEASE_INPUTS/kernel/kernel.macho"
need_file "$RELEASE_INPUTS/kernel/prelink.json"
need_file "$RELEASE_INPUTS/gpu/TegraGM20BMetal.trustcache"
need_file "$IPSW_DIR/kernelcache.decompressed"
need_file "$IPSW_DIR/device_tree.adt"
need_file "$IPSW_DIR/static_trust.trustcache"
need_file "$IPSW_DIR/system_cryptex_trust.trustcache"
need_file "$IPSW_DIR/app_cryptex_trust.trustcache"
need_file "$IOWA_DTB"
need_file "$LAUNCHD_DIR/launchd.plist"
need_file "$LAUNCHD_DIR/launchd.plist.sig"
need_file "$LAUNCHD_DIR/launchd.trustcache"
need_file "$INSTALLD_BIN"

mkdir -p "$WORK_DIR/gen" "$WORK_DIR/loader_obj" "$OUT_DIR/switchroot/ios"

# The loader, its layout ABI and the overlay manifest must be those of the prebuilt kernel, not of the current tree.
RELEASE_BASE="$(cat "$REPO_ROOT/tools/v2_release_base.txt")"
BASE_ROOT="$WORK_DIR/release-base"
git -C "$REPO_ROOT" cat-file -e "$RELEASE_BASE^{commit}" 2>/dev/null ||
    die "commit $RELEASE_BASE is not in this clone; run: git fetch origin $RELEASE_BASE"
rm -rf "$BASE_ROOT"
mkdir -p "$BASE_ROOT"
git -C "$REPO_ROOT" archive "$RELEASE_BASE" \
    boot bazel/pinned drivers/NativeMobileDisplay/SwitchPortrait.h kits/SwitchABI overlay tools | tar -x -C "$BASE_ROOT"
export PYTHONPATH="$BASE_ROOT:$BASE_ROOT/tools/package:$BASE_ROOT/tools/prelink"

# Validate Iowa DTB magic (0xd00dfeed) and fit inside U-Boot's 224 KiB fdt_open_into / 256 KiB DTB_SLOT budget.
"$PYTHON_BIN" - "$IOWA_DTB" <<'PY'
import sys
from pathlib import Path

dtb = Path(sys.argv[1]).read_bytes()
if len(dtb) < 40 or dtb[:4] != b'\xd0\x0d\xfe\xed':
    raise SystemExit(f'{sys.argv[1]}: invalid FDT magic (expected d00dfeed)')
if len(dtb) >= 0x38000:
    raise SystemExit(f'{sys.argv[1]}: DTB is {len(dtb)} bytes, must be < 0x38000 (224 KiB)')
PY

echo "[1/8] Patching working copy of u-boot-script.txt (allow sku=1 Iowa and 224 KiB FDT buffer)..."
"$PYTHON_BIN" - "$BASE_ROOT/boot/u-boot-script.txt" "$WORK_DIR/u-boot-script.txt" <<'PY'
import sys
from pathlib import Path

src = Path(sys.argv[1]).read_text()
replacements = [
    (
        'if test "${t210b01}" != "1" -o "${sku}" != "3"; then\n    setenv handoff_status WRONG_BOARD\nfi',
        'if test "${t210b01}" != "1"; then\n'
        '    setenv handoff_status WRONG_BOARD\n'
        'elif test "${sku}" != "1" -a "${sku}" != "3"; then\n'
        '    setenv handoff_status WRONG_BOARD\n'
        'fi',
    ),
    (
        'if fdt addr 0x8D000000 0x30000; then',
        'if fdt addr 0x8D000000 0x38000; then',
    ),
    (
        'if itest.l *0x8D000000 == 0xedfe0dd0 && itest.l *0x8D000004 == 0x00000300; then',
        # Big-endian 0x00038000 (00 03 80 00) read as little-endian u32 is 0x00800300.
        'if itest.l *0x8D000000 == 0xedfe0dd0 && itest.l *0x8D000004 == 0x00800300; then',
    ),
]
for old, new in replacements:
    if src.count(old) != 1:
        raise SystemExit(f'expected snippet not found exactly once in boot/u-boot-script.txt: {old!r}')
    src = src.replace(old, new, 1)
Path(sys.argv[2]).write_text(src)
PY

echo "[2/8] Binary-patching kernel.macho (TegraPanel DCS + SwitchThermal shared PWM reset)..."
"$PYTHON_BIN" "$REPO_ROOT/tools/patch_kernel_v2.py" \
    --input "$RELEASE_INPUTS/kernel/kernel.macho" \
    --output "$WORK_DIR/kernel-v2.macho"

echo "[3/8] Prelinking 21H461 Apple kexts into patched kernel.macho..."
"$PYTHON_BIN" - "$BASE_ROOT/bazel/pinned/prelink/dma-kernel.json.xz" "$WORK_DIR/dma-kernel.json" "$DMA_KERNEL_JSON_SHA256" <<'PY'
import hashlib, lzma, sys
from pathlib import Path

data = lzma.decompress(Path(sys.argv[1]).read_bytes())
got = hashlib.sha256(data).hexdigest()
if got != sys.argv[3]:
    raise SystemExit(f'dma-kernel.json sha256 mismatch: {got} != {sys.argv[3]}')
Path(sys.argv[2]).write_bytes(data)
PY

SITES_ARGS=()
for site_json in "$BASE_ROOT/kits/SwitchABI/kinds/$KIND/sites/"*.json; do
    SITES_ARGS+=(--sites "$site_json")
done

"$PYTHON_BIN" "$BASE_ROOT/tools/prelink/emit_prelink.py" plan \
    --prelinked "$IPSW_DIR/kernelcache.decompressed" \
    --inherit-original-report "$WORK_DIR/dma-kernel.json" \
    --previous "$BASE_ROOT/bazel/pinned/prelink/dma-prelink.json" \
    --options "$RELEASE_INPUTS/kernel/prelink.json" \
    --kind "$KIND" \
    "${SITES_ARGS[@]}" \
    --plan-output "$WORK_DIR/kernel.prelink-plan"

# emit_prelink.py apply refuses to overwrite an existing file.
rm -f "$WORK_DIR/prelinked-kernel.macho"
"$PYTHON_BIN" "$BASE_ROOT/tools/prelink/emit_prelink.py" apply \
    --plan "$WORK_DIR/kernel.prelink-plan" \
    --kernel "$WORK_DIR/kernel-v2.macho" \
    --output "$WORK_DIR/prelinked-kernel.macho"

echo "[4/8] Planning overlay, computing overlay trustcache, and generating ADT + trustcache bundle..."
"$PYTHON_BIN" "$BASE_ROOT/tools/package/boot_args.py" "$WORK_DIR/boot-args.txt" --smp --release

GIVEN_SOURCES=()
while IFS= read -r src; do
    GIVEN_SOURCES+=(--given "$src")
done < <("$PYTHON_BIN" - "$BASE_ROOT/overlay/manifest.json" "$KIND" <<'PY'
import json, sys
from pathlib import Path

manifest = json.loads(Path(sys.argv[1]).read_text())
kind = sys.argv[2]
sources = sorted({
    e['source']
    for e in manifest['files']
    if not e.get('debug') and not e.get('hwtest') and e.get('kind', kind) == kind
})
for s in sources:
    print(s)
PY
)

"$PYTHON_BIN" "$BASE_ROOT/tools/package/overlay.py" plan \
    --manifest "$BASE_ROOT/overlay/manifest.json" \
    --portrait-header "$BASE_ROOT/drivers/NativeMobileDisplay/SwitchPortrait.h" \
    --kind "$KIND" \
    "${GIVEN_SOURCES[@]}" \
    --release \
    --no-hwtest \
    --out "$WORK_DIR/overlay-plan.json"

OVERLAY_FILES_ARGS=(--file "build/switch-apps/installd=$INSTALLD_BIN")
for bin_path in \
    "build/switch-apps/SwitchInstaller.ipa" \
    "build/switch-bluetooth/BlueTool" \
    "build/switch-audio/SwitchAudio.driver/SwitchAudio" \
    "build/switch-joycon/joyconpaird" \
    "build/switch-gpu/SwitchShaderCompiler" \
    "build/switch-apps/switch-appregd" \
    "build/switch-apps/libSwitchInstallPolicy.dylib" \
    "build/switch-bootstrap/switch-bootstrap" \
    "build/switch-block/switch-sdwake" \
    "build/switch-video/HEVCH8.videodecoder" \
    "build/switch-video/AVD.videodecoder" \
    "build/switch-video/H264H7.videoencoder"
do
    need_file "$RELEASE_INPUTS/overlay/$bin_path"
    OVERLAY_FILES_ARGS+=(--file "$bin_path=$RELEASE_INPUTS/overlay/$bin_path")
done

"$PYTHON_BIN" "$BASE_ROOT/tools/package/overlay.py" trust \
    --plan "$WORK_DIR/overlay-plan.json" \
    "${OVERLAY_FILES_ARGS[@]}" \
    --out "$WORK_DIR/overlay.trustcache"

"$PYTHON_BIN" - "$LAUNCHD_DIR/launchd.plist" "$LAUNCHD_DIR/launchd.plist.sig" "$WORK_DIR/launchd.sha256" <<'PY'
import hashlib, sys
from pathlib import Path

digest = hashlib.sha256(Path(sys.argv[1]).read_bytes()).digest() + hashlib.sha256(Path(sys.argv[2]).read_bytes()).digest()
Path(sys.argv[3]).write_bytes(digest)
PY

# Keep "nintendo,aula" in the root compatible string so switch_idle_board() in the prebuilt XNU stays active.
"$PYTHON_BIN" "$BASE_ROOT/tools/package/adt.py" "$ADT_SEED_HEX" "$WORK_DIR/full-ram.adt"

"$PYTHON_BIN" "$BASE_ROOT/tools/package/adt_edit.py" \
    --adt "$WORK_DIR/full-ram.adt" \
    --apple-adt "$IPSW_DIR/device_tree.adt" \
    --overlay-plan "$WORK_DIR/overlay-plan.json" \
    --bt-patch "$BASE_ROOT/bazel/pinned/firmware/BCM4356A3.hcd" \
    --portrait-header "$BASE_ROOT/drivers/NativeMobileDisplay/SwitchPortrait.h" \
    --root-volume-uuid "$ROOT_VOLUME_UUID" \
    --smp \
    --launchd-catalog-sha256 "$WORK_DIR/launchd.sha256" \
    --cdhashes "os-cryptex=$IPSW_DIR/system_cryptex_trust.trustcache" \
    --cdhashes "app-cryptex=$IPSW_DIR/app_cryptex_trust.trustcache" \
    --out "$WORK_DIR/ios.adt"

"$PYTHON_BIN" "$BASE_ROOT/tools/package/trust.py" \
    --static "$IPSW_DIR/static_trust.trustcache" \
    --module "$IPSW_DIR/system_cryptex_trust.trustcache" \
    --module "$IPSW_DIR/app_cryptex_trust.trustcache" \
    --module "$WORK_DIR/overlay.trustcache" \
    --module "$LAUNCHD_DIR/launchd.trustcache" \
    --module "$RELEASE_INPUTS/gpu/TegraGM20BMetal.trustcache" \
    --out "$WORK_DIR/trustcache.bundle"

echo "[5/8] Laying out and LZ4-compressing the kernel window..."
rm -rf "$WORK_DIR/window"
mkdir -p "$WORK_DIR/window/blocks" "$WORK_DIR/window/lz4"
for i in $(seq 0 127); do
    shard=$(printf '%02d' "$i")
    mkdir -p "$WORK_DIR/window/blocks/$shard" "$WORK_DIR/window/lz4/$shard"
done

"$PYTHON_BIN" "$BASE_ROOT/tools/package/build_native_loader.py" layout \
    --kernel "$WORK_DIR/prelinked-kernel.macho" \
    --adt "$WORK_DIR/ios.adt" \
    --trustcache "$WORK_DIR/trustcache.bundle" \
    --data-seed "$BASE_ROOT/bazel/pinned/data-seed/data-v10.dbr" \
    --boot-args "$WORK_DIR/boot-args.txt" \
    --plan "$WORK_DIR/window/plan.json" \
    --blocks "$WORK_DIR/window/blocks" \
    --kind "$KIND" \
    --virt-base "$VIRT_BASE" \
    --root-volume-uuid "$ROOT_VOLUME_UUID"

for block in "$WORK_DIR"/window/blocks/*/*; do
    [ -f "$block" ] || continue
    shard="$(basename "$(dirname "$block")")"
    name="$(basename "$block")"
    out_lz4="$WORK_DIR/window/lz4/$shard/$name.lz4"
    "$LZ4_BIN" -12 -B6 --no-frame-crc -c -q "$block" > "$out_lz4"
    "$LZ4_BIN" -d -c -q "$out_lz4" | cmp -s - "$block" || die "lz4 verify failed on $shard/$name"
done

"$PYTHON_BIN" "$BASE_ROOT/tools/package/build_native_loader.py" join \
    --plan "$WORK_DIR/window/plan.json" \
    --compressed "$WORK_DIR/window/lz4" \
    --layout-h "$WORK_DIR/gen/layout.h" \
    --runs-h "$WORK_DIR/gen/runs.h" \
    --window "$WORK_DIR/kernel-window.bin" \
    --constants "$WORK_DIR/gen/constants.json"

echo "[6/8] Compiling and linking freestanding AArch64 loader.uboot.bin on Linux..."
LOADER_COPTS=(
    --target=aarch64-none-elf
    -march=armv8-a
    -mstrict-align
    -mgeneral-regs-only
    -ffreestanding
    -fno-builtin
    -fno-stack-protector
    -fno-pic
    -O2
    -Wall
    -Wextra
    -Werror
    -DPROBE_QUIET=1
    -DSWITCH_VERBOSE_CONSOLE=0
    -I "$WORK_DIR/gen"
    -I "$BASE_ROOT/boot/loader"
    -I "$BASE_ROOT/boot/handoff"
    -I "$BASE_ROOT/boot/storage"
)

LOADER_SRCS=(
    "$BASE_ROOT/boot/loader/entry.S"
    "$BASE_ROOT/boot/loader/loader.c"
    "$BASE_ROOT/boot/loader/memory.c"
    "$BASE_ROOT/boot/handoff/probe.c"
    "$BASE_ROOT/boot/loader/copy.c"
    "$BASE_ROOT/boot/loader/copy.S"
    "$BASE_ROOT/boot/loader/emc.c"
    "$BASE_ROOT/boot/loader/seed.c"
    "$BASE_ROOT/boot/loader/boot_args.c"
    "$BASE_ROOT/boot/storage/sd_reference.c"
)

rm -f "$WORK_DIR/loader_obj/"part-*.o
LOADER_OBJS=()
for i in "${!LOADER_SRCS[@]}"; do
    obj="$WORK_DIR/loader_obj/part-$i.o"
    "$CLANG_BIN" "${LOADER_COPTS[@]}" -c "${LOADER_SRCS[$i]}" -o "$obj"
    LOADER_OBJS+=("$obj")
done

"$PYTHON_BIN" "$BASE_ROOT/tools/package/loader_link.py" \
    --ld-lld "$LD_LLD_BIN" \
    --objcopy "$LLVM_OBJCOPY_BIN" \
    --readelf "$LLVM_READELF_BIN" \
    --linker-script "$BASE_ROOT/boot/loader/link.ld" \
    --constants "$WORK_DIR/gen/constants.json" \
    --out "$WORK_DIR/loader.uboot.bin" \
    "${LOADER_OBJS[@]}"

echo "[7/8] Generating boot-script.img and staging final bl33.bin..."
"$PYTHON_BIN" "$BASE_ROOT/tools/package/boot_script.py" \
    --template "$WORK_DIR/u-boot-script.txt" \
    --constants "$WORK_DIR/gen/constants.json" \
    --dtb "$IOWA_DTB" \
    --text "$WORK_DIR/boot-script.txt" \
    --image "$WORK_DIR/boot-script.img"

"$PYTHON_BIN" "$BASE_ROOT/tools/package/bl33.py" patch \
    "$BASE_ROOT/bazel/pinned/firmware/bl33.bin" \
    "$WORK_DIR/u-boot-patched.bin"

"$PYTHON_BIN" "$BASE_ROOT/tools/package/bl33.py" stage \
    --u-boot "$WORK_DIR/u-boot-patched.bin" \
    --window "$WORK_DIR/kernel-window.bin" \
    --constants "$WORK_DIR/gen/constants.json" \
    --script "$WORK_DIR/boot-script.img" \
    --loader "$WORK_DIR/loader.uboot.bin" \
    --exporter "$BASE_ROOT/bazel/pinned/firmware/exporter.uimg" \
    --dtb "$IOWA_DTB" \
    --out "$OUT_DIR/switchroot/ios/bl33.bin"

echo "[8/8] Writing Stage 1 bootargs.txt..."
printf 'switch-no-sleep=1\n' > "$OUT_DIR/switchroot/ios/bootargs.txt"

echo ""
echo "Switch V2 Stage 1 artifacts ready:"
echo "  $OUT_DIR/switchroot/ios/bl33.bin"
echo "  $OUT_DIR/switchroot/ios/bootargs.txt"
echo ""
echo "Copy both files to /switchroot/ios/ on your SD card FAT32 partition alongside"
echo "a pre-composed iPadOS 17.7.11 (21H461) APFS partition and Hekate L4T Mariko blobs."
