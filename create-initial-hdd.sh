#!/usr/bin/env bash
set -euo pipefail

usage() {
  printf 'Usage: %s [--size MB] [--fat 16|32] [--help]\n' "${0##*/}"
  printf 'Create HDD_IMG.IMG as an MBR-partitioned FAT disk with GRUB and its full i386-pc module runtime.\n'
  printf 'Defaults: --size 256 --fat 16\n'
}

size_mb=256
fat=16
while (($#)); do
  case "$1" in
    --size)
      if (($# < 2)); then
        usage >&2
        printf 'error: --size requires a value in MiB\n' >&2
        exit 2
      fi
      size_mb="$2"
      shift 2
      ;;
    --fat)
      if (($# < 2)); then
        usage >&2
        printf 'error: --fat requires 16 or 32\n' >&2
        exit 2
      fi
      fat="$2"
      shift 2
      ;;
    --help|-h)
      usage
      exit 0
      ;;
    *)
      usage >&2
      printf 'error: unknown argument: %s\n' "$1" >&2
      exit 2
      ;;
  esac
done

if [[ ! "$size_mb" =~ ^[0-9]+$ || ${#size_mb} -gt 7 ]]; then
  printf 'error: --size must be a positive whole number of MiB\n' >&2
  exit 2
fi
size_mb=$((10#$size_mb))
if ((size_mb < 1 || size_mb > 2097152)); then
  printf 'error: --size must be between 1 and 2097152 MiB\n' >&2
  exit 2
fi
if [[ "$fat" != 16 && "$fat" != 32 ]]; then
  printf 'error: --fat must be 16 or 32\n' >&2
  exit 2
fi

repo_root="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd -P)"
output="$repo_root/HDD_IMG.IMG"
toolchain_image="gcc-standalone:i686-elf"
grub_builder_image="undos-grub-i386-pc:2.14"
if [[ -L "$output" ]]; then
  printf 'error: refusing to replace symlink: %s\n' "$output" >&2
  exit 1
fi

required_tools=(python3 docker mformat mmd mcopy)
for tool in "${required_tools[@]}"; do
  if ! command -v "$tool" >/dev/null 2>&1; then
    printf 'error: required tool not found: %s\n' "$tool" >&2
    exit 1
  fi
done

if ! docker info >/dev/null 2>&1; then
  printf 'error: Docker daemon is unavailable\n' >&2
  exit 1
fi
if ! docker image inspect "$toolchain_image" >/dev/null 2>&1; then
  printf 'error: Alpine GRUB toolchain image is missing; run python3 Tools/build.py docker-toolchain\n' >&2
  exit 1
fi
toolchain_platform="$(docker image inspect --format '{{.Os}}/{{.Architecture}}' "$toolchain_image")"

build_dir="$repo_root/build"
if [[ -L "$build_dir" || ( -e "$build_dir" && ! -d "$build_dir" ) ]]; then
  printf 'error: refusing to use unsafe build path: %s\n' "$build_dir" >&2
  exit 1
fi
mkdir -p "$build_dir"
work_dir="$(mktemp -d "$build_dir/create-initial-hdd.XXXXXXXX")"
image="$work_dir/HDD_IMG.IMG"
runtime_dir="$work_dir/i386-pc"
mkdir -p "$runtime_dir"
cp "$repo_root/boot/grub-early.cfg" "$work_dir/grub-early.cfg"

cleanup() {
  rm -rf "$work_dir"
}
trap cleanup EXIT

partition_start=2048
partition_sectors="$(python3 - "$image" "$size_mb" "$fat" "$partition_start" "$repo_root/Tools" <<'PY'
import sys

image_path, size_text, fat_text, start_text, tools_path = sys.argv[1:]
sys.path.insert(0, tools_path)
from initial_hdd_layout import create_disk_image

size_bytes = int(size_text) * 1024 * 1024
print(create_disk_image(image_path, size_bytes, fat_text, int(start_text)))
PY
)"

format_args=(-i "$image@@$((partition_start * 512))" -v UNDOS)
if [[ "$fat" == 32 ]]; then
  format_args+=(-F)
fi
mformat "${format_args[@]}"

python3 - "$image" "$fat" "$partition_start" "$partition_sectors" "$repo_root/Tools" <<'PY'
import sys

image_path, fat_text, start_text, sectors_text, tools_path = sys.argv[1:]
sys.path.insert(0, tools_path)
from initial_hdd_layout import configure_fat_volume

configure_fat_volume(image_path, fat_text, int(start_text), int(sectors_text))
PY

printf 'Preparing the GRUB BIOS runtime...\n'
if docker run --platform="$toolchain_platform" --rm --pull=never --network=none \
  "$toolchain_image" sh -ec \
  'test -s /usr/lib/grub/i386-pc/boot.img && test -s /usr/lib/grub/i386-pc/multiboot2.mod'; then
  docker run --platform="$toolchain_platform" --rm --pull=never --network=none \
    --user "$(id -u):$(id -g)" \
    -v "$runtime_dir:/out" \
    "$toolchain_image" sh -ec 'cp -R /usr/lib/grub/i386-pc/. /out/'
else
  printf 'Packaged i386-pc modules are unavailable; cross-building the pinned GRUB BIOS runtime...\n'
  docker build --platform="$toolchain_platform" --pull=false \
    -f "$repo_root/Tools/grub-i386-pc/Dockerfile" \
    -t "$grub_builder_image" "$repo_root/Tools/grub-i386-pc"
  docker run --platform="$toolchain_platform" --rm --network=none \
    --user "$(id -u):$(id -g)" \
    -v "$runtime_dir:/out" \
    "$grub_builder_image"
fi

printf 'Generating the GRUB BIOS core with grub-mkimage...\n'
docker run --platform="$toolchain_platform" --rm --pull=never --network=none \
  --user "$(id -u):$(id -g)" \
  -v "$work_dir:/work" \
  "$toolchain_image" \
  grub-mkimage -O i386-pc -d /work/i386-pc -p /boot/grub \
  -c /work/grub-early.cfg -o /work/core.img \
  biosdisk part_msdos fat normal search search_fs_uuid configfile

python3 "$repo_root/Tools/install-grub-mbr.py" \
  --image "$image" \
  --boot-image "$runtime_dir/boot.img" \
  --core-image "$work_dir/core.img" \
  --runtime-directory "$runtime_dir" \
  --grub-config "$repo_root/Image/grub.cfg.in"

mv -f "$image" "$output"
printf 'Created %s (%s MiB, FAT%s, MBR, GRUB BIOS with the complete i386-pc runtime).\n' \
  "$output" "$size_mb" "$fat"