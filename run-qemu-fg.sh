#!/usr/bin/env sh

# Runs the current built system with QEMU in foreground so that
# A user could interact with it

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
IMAGE_DIR="${UNDOS_IMAGE_DIR:-${SCRIPT_DIR}/build/image}"

# Sound Blaster 16 (0x220, IRQ 5, DMA 1/5). UNDOS_SB16=0 removes the card;
# UNDOS_AUDIODEV picks the host backend (coreaudio on macOS, else none).
if [ "$(uname -s)" = "Darwin" ]; then
  DEFAULT_AUDIODEV=coreaudio
else
  DEFAULT_AUDIODEV=none
fi
if [ "${UNDOS_SB16:-1}" != "0" ]; then
  set -- -audiodev "${UNDOS_AUDIODEV:-${DEFAULT_AUDIODEV}},id=snd0" -device sb16,audiodev=snd0 "$@"
fi

qemu-system-i386 -machine isapc -cpu 486 -m 32 \
  -device isa-serial,chardev=ser0 \
  -drive "file=${IMAGE_DIR}/fat32.img,format=raw,if=ide,index=0" \
  -chardev stdio,id=ser0,signal=off \
  -monitor none \
  -nodefaults \
  -vga "${UNDOS_VGA:-cirrus}" \
  -drive file="${IMAGE_DIR}/os.iso",media=cdrom,readonly=on \
  -boot d "$@"

