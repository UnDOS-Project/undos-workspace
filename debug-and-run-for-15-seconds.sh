#!/usr/bin/env sh

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
BUILD_ROOT="${SCRIPT_DIR}/build/ipc-foundation"

python3 "${SCRIPT_DIR}/Tools/build.py" grub-direct --docker --build-root "${BUILD_ROOT}" --config Debug || exit $?
python3 "${SCRIPT_DIR}/Tools/build.py" image --docker --build-root "${BUILD_ROOT}" --config Debug \
  --direct-loader-manifest "${BUILD_ROOT}/grub-direct-loader/manifest-Debug.json" || exit $?

UNDOS_IMAGE_DIR="${BUILD_ROOT}/image" exec "${SCRIPT_DIR}/run-qemu.sh"
