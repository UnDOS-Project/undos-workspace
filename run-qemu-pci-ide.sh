#!/usr/bin/env bash
set -euo pipefail

repo_root="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd -P)"
image="${1:-$repo_root/HDD_IMG.IMG}"
qemu="${QEMU:-/opt/homebrew/bin/qemu-system-i386}"
qemu_seconds="${QEMU_PCI_IDE_SECONDS:-35}"
partition_offset="${HDD_PARTITION_OFFSET:-516096}"
output_root="${QEMU_PCI_IDE_OUTPUT_DIR:-$repo_root/build/qemu-pci-ide}"
scratch_magic="${QEMU_PCI_IDE_SCRATCH_MAGIC-UNDOSDMA}"
selftest="${QEMU_PCI_IDE_SELFTEST:-1}"
variant_selection="${QEMU_PCI_IDE_VARIANT:-both}"

if [[ "$selftest" != 0 && "$selftest" != 1 ]]; then
  printf 'error: QEMU_PCI_IDE_SELFTEST must be 0 or 1\n' >&2
  exit 1
fi
if [[ "$variant_selection" != both && "$variant_selection" != piix3 &&
      "$variant_selection" != piix4 ]]; then
  printf 'error: QEMU_PCI_IDE_VARIANT must be both, piix3, or piix4\n' >&2
  exit 1
fi

if [[ ! -f "$image" || -L "$image" ]]; then
  printf 'error: image must be an existing regular, non-symlink file: %s\n' "$image" >&2
  exit 1
fi
if [[ ! -x "$qemu" ]]; then
  printf 'error: QEMU is not executable: %s\n' "$qemu" >&2
  exit 1
fi
for tool in python3 mcopy; do
  if ! command -v "$tool" >/dev/null 2>&1; then
    printf 'error: required tool not found: %s\n' "$tool" >&2
    exit 1
  fi
done

run_id="$(date +%Y%m%d-%H%M%S)"
run_dir="$output_root/$run_id"
mkdir -p "$run_dir"
scratch_disk="$run_dir/scratch.img"

make_scratch_disk() {
  local magic="$scratch_magic"
  if [[ "$magic" != "UNDOSDMA" ]]; then
    magic=""
  fi
  python3 - "$scratch_disk" "$magic" <<'PY'
from pathlib import Path
import sys

path = Path(sys.argv[1])
magic = sys.argv[2].encode("ascii")
with path.open("wb") as stream:
    stream.truncate(16 * 1024 * 1024)
    stream.write(magic if magic else bytes(8))
PY
}

run_qemu() {
  local machine="$1"
  local disk_image="$2"
  local serial_log="$3"
  local scratch="${4:-}"
  local pid timer status timer_marker="$serial_log.timeout"
  local -a args=(
    -machine "$machine"
    -cpu 486
    -m 32
    -drive "file=$disk_image,format=raw,if=ide,index=0"
    -display none
    -vga cirrus
    -monitor none
    -serial "file:$serial_log"
    -nodefaults
    -no-reboot
  )
  if [[ -n "$scratch" ]]; then
    args+=(-drive "file=$scratch,format=raw,if=ide,index=2")
  fi

  rm -f -- "$timer_marker"
  "$qemu" "${args[@]}" >/dev/null 2>&1 &
  pid=$!
  (
    sleep "$qemu_seconds"
    if kill -0 "$pid" 2>/dev/null; then
      : > "$timer_marker"
      kill -TERM "$pid" 2>/dev/null || true
    fi
  ) &
  timer=$!
  set +e
  wait "$pid"
  status=$?
  set -e
  kill "$timer" 2>/dev/null || true
  wait "$timer" 2>/dev/null || true
  if ((status != 0)) && [[ ! -f "$timer_marker" ]]; then
    printf 'error: QEMU exited before the self-test started (status %s): %s\n' \
      "$status" "$serial_log" >&2
    return 1
  fi
  rm -f -- "$timer_marker"
}

discover_controller() {
  local serial_log="$1"
  python3 - "$serial_log" <<'PY'
import re
import sys
from pathlib import Path

device_pattern = re.compile(
    r"PCI:\s+([0-9a-fA-F]+):([0-9a-fA-F]+)\.([0-9a-fA-F]+)\s+"
    r"8086:(7010|7111)\b"
)
bar_pattern = re.compile(r"BAR4\s+io\s+0x([0-9a-fA-F]+)\s+size\s+0x([0-9a-fA-F]+)")
current = None
found = None
for line in Path(sys.argv[1]).read_text(errors="replace").splitlines():
    match = device_pattern.search(line)
    if match:
        current = match.groups()
        continue
    if current and "PCI:" in line:
        bar = bar_pattern.search(line)
        if bar:
            bus, dev, fn, device = current
            base, size = (int(value, 16) for value in bar.groups())
            if base and size >= 16 and (base & 0x0F) == 0:
                instance = (
                    f"PCI/VEN_8086#DEV_{device.upper()}/"
                    f"{int(bus, 16):02X}_{int(dev, 16):02X}_{int(fn, 16):X}"
                )
                found = (instance, base, size, device)
        current = None

if not found:
    raise SystemExit("no supported Intel PCI IDE function with an aligned BAR4 was logged")
print(*found)
PY
}

set_hive_value() {
  local hive="$1"
  shift
  python3 "$repo_root/hive-editor/config.py" "$hive" create "$@"
}

configure_hive() {
  local copy="$1"
  local instance="$2"
  local bar_base="$3"
  local bar_size="$4"
  local hive="$run_dir/MACHI"
  local instance_key="/ControlSet001/Enum/$instance"
  local bar_end=$((bar_base + bar_size - 1))
  local io_ports
  io_ports="$(printf '0x%x-0x%x,0x1f0-0x1f7,0x3f6-0x3f6,0x170-0x177,0x376-0x376' \
    "$bar_base" "$bar_end")"

  mcopy -o -i "$copy@@$partition_offset" ::/SYSTEM/CONFIG/MACHI "$hive"
  python3 "$repo_root/hive-editor/config.py" "$hive" ensure "$instance_key"
  python3 "$repo_root/hive-editor/config.py" "$hive" ensure "$instance_key/LogConf"
  python3 "$repo_root/hive-editor/config.py" "$hive" ensure "$instance_key/Device Parameters"
  set_hive_value "$hive" "$instance_key/Service" disk_ata string
  set_hive_value "$hive" "$instance_key/LogConf/IoPorts" "$io_ports" string
  set_hive_value "$hive" "$instance_key/LogConf/Irq" 14,15 string
  set_hive_value "$hive" "$instance_key/LogConf/IrqShare" Shared string
  set_hive_value "$hive" "$instance_key/Device Parameters/CompatibilityChannels" Both string
  set_hive_value "$hive" "$instance_key/Device Parameters/BusMasterDma" Enabled string
  set_hive_value "$hive" "$instance_key/Device Parameters/DmaSelfTest" "$selftest" uint32
  set_hive_value "$hive" "$instance_key/Device Parameters/DmaSelfTestScratch" 1:0 string
  set_hive_value "$hive" /ControlSet001/Enum/Root/ATA1F0/Disabled true bool
  set_hive_value "$hive" /ControlSet001/Enum/Root/ATA170/Disabled true bool
  mcopy -o -i "$copy@@$partition_offset" "$hive" ::/SYSTEM/CONFIG/MACHI
}

run_variant() {
  local variant="$1"
  local machine="$2"
  local discovery_copy="$run_dir/$variant-discovery.img"
  local configured_copy="$run_dir/$variant-pci-ide.img"
  local discovery_log="$run_dir/$variant-discovery.log"
  local selftest_log="$run_dir/$variant-selftest.log"
  local instance bar_base bar_size device

  cp "$image" "$discovery_copy"
  run_qemu "$machine" "$discovery_copy" "$discovery_log"
  read -r instance bar_base bar_size device < <(discover_controller "$discovery_log")
  printf '%s: %s BAR4 0x%x size 0x%x; instance %s\n' \
    "$variant" "$device" "$bar_base" "$bar_size" "$instance"

  cp "$image" "$configured_copy"
  configure_hive "$configured_copy" "$instance" "$bar_base" "$bar_size"
  make_scratch_disk
  run_qemu "$machine" "$configured_copy" "$selftest_log" "$scratch_disk"
  if [[ "$selftest" == 0 ]]; then
    if [[ "$device" == 7111 ]]; then
      if ! grep -Eq 'selected UDMA[0-2]' "$selftest_log"; then
        printf 'error: PIIX4 did not select a production UDMA mode; see %s\n' \
          "$selftest_log" >&2
        return 1
      fi
    elif ! grep -Eq 'selected MWDMA[0-2]' "$selftest_log"; then
      printf 'error: PIIX3 did not select a production MWDMA mode; see %s\n' \
        "$selftest_log" >&2
      return 1
    fi
    if ! grep -q 'VolMgr: Volume .* uses disk' "$selftest_log"; then
      printf 'error: configured disk was not mounted; see %s\n' "$selftest_log" >&2
      return 1
    fi
    printf '%s production mode log: %s\n' "$variant" "$selftest_log"
    grep -E 'selected (MWDMA[0-2]|UDMA[0-2]|PIO)|VolMgr: Volume .* uses disk' \
      "$selftest_log"
    rm -f -- "$discovery_copy" "$configured_copy" "$scratch_disk"
    return
  fi
  if ! grep -q 'ATA DMA selftest' "$selftest_log"; then
    printf 'error: no ATA DMA self-test output; see %s\n' "$selftest_log" >&2
    return 1
  fi
  if grep 'ATA DMA selftest' "$selftest_log" | grep -q ' FAIL '; then
    grep 'ATA DMA selftest' "$selftest_log" >&2
    printf 'error: an ATA DMA self-test case failed; see %s\n' "$selftest_log" >&2
    return 1
  fi
  for case_name in read-1-sector-lba1 read-8-sectors-lba8 read-128-sectors-lba32 \
                   prd-128 fault-short-prd release; do
    if ! grep -q " ch0 $case_name PASS " "$selftest_log"; then
      printf 'error: missing channel 0 PASS for %s; see %s\n' \
        "$case_name" "$selftest_log" >&2
      return 1
    fi
    if ! grep -q " ch1 $case_name PASS " "$selftest_log"; then
      printf 'error: missing channel 1 PASS for %s; see %s\n' \
        "$case_name" "$selftest_log" >&2
      return 1
    fi
  done
  if [[ "$scratch_magic" == "UNDOSDMA" ]]; then
    if ! grep -q ' ch1 scratch-write PASS ' "$selftest_log"; then
      printf 'error: scratch WRITE DMA did not pass; see %s\n' "$selftest_log" >&2
      return 1
    fi
  elif ! grep -q ' ch1 scratch-write SKIP ' "$selftest_log"; then
    printf 'error: scratch WRITE DMA did not skip without its magic guard; see %s\n' \
      "$selftest_log" >&2
    return 1
  fi
  printf '%s self-test log: %s\n' "$variant" "$selftest_log"
  grep 'ATA DMA selftest' "$selftest_log"
  rm -f -- "$discovery_copy" "$configured_copy" "$scratch_disk"
}

case "$variant_selection" in
  piix3) run_variant piix3 pc-i440fx-9.2 ;;
  piix4) run_variant piix4 pc-i440fx-9.2,x-south-bridge=piix4-isa ;;
  both)
    run_variant piix3 pc-i440fx-9.2
    run_variant piix4 pc-i440fx-9.2,x-south-bridge=piix4-isa
    ;;
esac
rm -f -- "$run_dir/MACHI"
printf 'Serial logs saved under %s\n' "$run_dir"
