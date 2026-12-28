#!/usr/bin/env bash
set -euo pipefail

usage() {
  printf 'Usage: %s [--help | --prepare-toolchain]\n' "${0##*/}"
  printf 'Build a Release refresh and publish it as HDD_IMG.IMG (no QEMU boot test).\n'
  printf 'If the module is missing, prepare its toolchain with --prepare-toolchain.\n'
}

if (($# > 0)); then
  if (($# == 1)) && [[ "$1" == "-h" || "$1" == "--help" ]]; then
    usage
    exit 0
  fi
  if (($# == 1)) && [[ "$1" == "--prepare-toolchain" ]]; then
    exec python3 "$(dirname -- "${BASH_SOURCE[0]}")/Tools/build-grub-direct.py" --prepare-toolchain
  fi
  usage >&2
  printf 'error: unknown or unsupported argument\n' >&2
  exit 2
fi

repo_root="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd -P)"
cd "$repo_root"

for tool in python3 docker mdir mtype mcopy mmd lsof; do
  if ! command -v "$tool" >/dev/null 2>&1; then
    printf 'error: required tool not found: %s\n' "$tool" >&2
    exit 1
  fi
done

if ! docker info >/dev/null 2>&1; then
  printf 'error: Docker daemon is unavailable\n' >&2
  exit 1
fi
if ! docker image inspect gcc-standalone:i686-elf >/dev/null 2>&1; then
  printf 'error: local gcc-standalone:i686-elf toolchain image is missing\n' >&2
  exit 1
fi
if [[ ! -f HDD_IMG.IMG || -L HDD_IMG.IMG ]]; then
  printf 'error: HDD_IMG.IMG must be an existing regular, non-symlink file\n' >&2
  exit 1
fi

build_root="build/build-hddimg"
mkdir -p "$build_root"
lock_path="build/build-hdd.lock"
exec 9>>"$lock_path"
if ! python3 -c 'import fcntl; fcntl.flock(9, fcntl.LOCK_EX | fcntl.LOCK_NB)' 2>/dev/null; then
  printf 'error: another HDD build is already running\n' >&2
  exit 1
fi


for stale_dir in "$build_root"/hdd-refresh-* "$build_root"/hdd-refresh; do
  if [[ -d "$stale_dir" && ! -L "$stale_dir" ]]; then
    rm -rf -- "$stale_dir"
  elif [[ -L "$stale_dir" || -e "$stale_dir" ]]; then
    printf 'error: refusing to replace unsafe refresh path: %s\n' "$stale_dir" >&2
    exit 1
  fi
done

python3 Tools/build.py grub-direct --docker --build-root "$build_root" --config Release
python3 Tools/build.py apps --docker --build-root "$build_root" --config Release

refresh_args=(
  --kernel-manifest "$build_root/kernel-components/Release/workspace-artifacts-Release.json"
  --apps-manifest "$build_root/apps/artifacts-Release.json"
  --loader-manifest "$build_root/kernel-components/Release/loader-artifacts-Release.json"
  --direct-module build/grub-direct-loader/target/grub-core/undos_direct.mod
  --staging build/Staging
)
python3 Tools/prepare-kernel-console-hdd.py "${refresh_args[@]}"

printf 'HDD refresh complete.\n'
