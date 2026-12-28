#!/usr/bin/env sh

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
IMAGE_DIR="${UNDOS_IMAGE_DIR:-${SCRIPT_DIR}/build/image}"
QEMU_CPU="${UNDOS_QEMU_CPU:-486}"
QEMU_BOOT="${UNDOS_QEMU_BOOT:-d}"
QEMU_MEMORY="${UNDOS_QEMU_MEMORY:-32}"
# pc: PCI Cirrus (gfx_cirrus through the CDDB) and PIIX3 IDE in PIO mode.
# isapc: ISA-only 486 layout; Cirrus falls back to gfx_vga 640x480x4.
QEMU_MACHINE="${UNDOS_QEMU_MACHINE:-pc}"

case "${QEMU_MACHINE}" in
  pc|isapc) ;;
  *)
    printf 'Unsupported UNDOS_QEMU_MACHINE: %s\n' "${QEMU_MACHINE}" >&2
    exit 2
    ;;
esac

case "${QEMU_CPU}" in
  486|pentium) ;;
  *)
    printf 'Unsupported UNDOS_QEMU_CPU: %s\n' "${QEMU_CPU}" >&2
    exit 2
    ;;
esac

case "${QEMU_BOOT}" in
  c|d) ;;
  *)
    printf 'Unsupported UNDOS_QEMU_BOOT: %s\n' "${QEMU_BOOT}" >&2
    exit 2
    ;;
esac

case "${QEMU_MEMORY}" in
  8|16|32) ;;
  *)
    printf 'Unsupported UNDOS_QEMU_MEMORY: %s\n' "${QEMU_MEMORY}" >&2
    exit 2
    ;;
esac

set -- -display "${UNDOS_DISPLAY:-none}" -boot "${QEMU_BOOT}"
if [ -n "${UNDOS_QMP_SOCKET:-}" ]; then
  set -- "$@" -qmp "unix:${UNDOS_QMP_SOCKET},server=on,wait=off"
fi
if [ -n "${UNDOS_QEMU_DEBUG_LOG:-}" ]; then
  set -- "$@" -d guest_errors,cpu_reset -D "${UNDOS_QEMU_DEBUG_LOG}"
fi
# Sound Blaster 16 (0x220, IRQ 5, DMA 1/5). UNDOS_SB16=0 removes the card;
# UNDOS_AUDIODEV picks the host backend (none keeps the run silent).
if [ "${UNDOS_SB16:-1}" != "0" ]; then
  set -- "$@" -audiodev "${UNDOS_AUDIODEV:-none},id=snd0" -device sb16,audiodev=snd0
fi
if [ -f "${IMAGE_DIR}/os.iso" ]; then
  set -- "$@" -drive "file=${IMAGE_DIR}/os.iso,media=cdrom,readonly=on"
fi

start_qemu() {
  exec qemu-system-i386 -machine "${QEMU_MACHINE}" -cpu "${QEMU_CPU}" -m "${QEMU_MEMORY}" \
    -device isa-serial,chardev=ser0 \
    -drive "file=${IMAGE_DIR}/fat32.img,format=raw,if=ide,index=0" \
    -chardev stdio,id=ser0,signal=off \
    -monitor none \
    -nodefaults \
    -vga "${UNDOS_VGA:-cirrus}" \
    "$@"
}

# A background command in a non-interactive shell reads /dev/null.
# UNDOS_SERIAL_STDIN=1 passes this script's stdin to the guest serial port.
if [ "${UNDOS_SERIAL_STDIN:-0}" = "1" ]; then
  start_qemu "$@" <&0 &
else
  start_qemu "$@" &
fi

QEMU_PID=$!
(sleep 15 && kill "$QEMU_PID" 2>/dev/null) &
TIMER_PID=$!

trap 'kill "$QEMU_PID" "$TIMER_PID" 2>/dev/null' INT TERM
wait "$QEMU_PID"
RESULT=$?
kill "$TIMER_PID" 2>/dev/null
exit "$RESULT"
