#!/usr/bin/env bash

# Copyright (C) 2026 Toit contributors.
# Use of this source code is governed by an MIT-style license that can be
# found in the LICENSE file.

set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
QEMU_SYSTEM_XTENSA="${QEMU_SYSTEM_XTENSA:-${ROOT_DIR}/build/qemu-system-xtensa}"
TOIT_S3_USB_ENVELOPE="${TOIT_S3_USB_ENVELOPE:-}"
TOIT="${TOIT:-toit}"
QEMU_TIMEOUT_TICKS="${QEMU_TIMEOUT_TICKS:-300}"

if [[ ! -x "${QEMU_SYSTEM_XTENSA}" ]]; then
  echo "QEMU_SYSTEM_XTENSA is not executable: ${QEMU_SYSTEM_XTENSA}" >&2
  exit 2
fi

if [[ -z "${TOIT_S3_USB_ENVELOPE}" || ! -f "${TOIT_S3_USB_ENVELOPE}" ]]; then
  echo "Set TOIT_S3_USB_ENVELOPE to an ESP32-S3 USB-console envelope." >&2
  exit 2
fi

TEMP_DIR="$(mktemp -d)"
QEMU_PID=""

cleanup() {
  exec 3>&- 2>/dev/null || true
  if [[ -n "${QEMU_PID}" ]]; then
    kill "${QEMU_PID}" 2>/dev/null || true
    wait "${QEMU_PID}" 2>/dev/null || true
  fi
  rm -rf "${TEMP_DIR}"
}
trap cleanup EXIT

"${TOIT}" compile -Werror -s \
  -o "${TEMP_DIR}/stdio.snapshot" \
  "${ROOT_DIR}/tests/toit/usb-serial-jtag.toit"
"${TOIT}" tool snapshot-to-image -m32 --format=binary \
  -o "${TEMP_DIR}/stdio.image" \
  "${TEMP_DIR}/stdio.snapshot"
"${TOIT}" tool firmware --envelope="${TOIT_S3_USB_ENVELOPE}" container install \
  --output="${TEMP_DIR}/stdio.envelope" \
  stdio-test "${TEMP_DIR}/stdio.image"
"${TOIT}" tool firmware --envelope="${TEMP_DIR}/stdio.envelope" extract \
  --format=image \
  --output="${TEMP_DIR}/stdio.bin"

mkfifo "${TEMP_DIR}/qemu.in"
exec 3<>"${TEMP_DIR}/qemu.in"

"${QEMU_SYSTEM_XTENSA}" \
  -M esp32s3 \
  -accel tcg,thread=single \
  -display none \
  -monitor none \
  -serial null \
  -no-reboot \
  -drive "file=${TEMP_DIR}/stdio.bin,if=mtd,format=raw" \
  -chardev stdio,id=usb \
  -global driver=misc.esp32c3.usb_serial_jtag,property=chardev,value=usb \
  <"${TEMP_DIR}/qemu.in" >"${TEMP_DIR}/qemu.log" 2>&1 &
QEMU_PID="$!"

READY=false
for ((tick = 0; tick < QEMU_TIMEOUT_TICKS; tick++)); do
  if grep -q '^TOIT-QEMU-USB-SERIAL-JTAG: READY' "${TEMP_DIR}/qemu.log"; then
    READY=true
    break
  fi
  if ! kill -0 "${QEMU_PID}" 2>/dev/null; then
    break
  fi
  sleep 0.1
done

if [[ "${READY}" == true ]]; then
  printf 'usb-test\n' >&3
fi

PASSED=false
for ((tick = 0; tick < QEMU_TIMEOUT_TICKS; tick++)); do
  if grep -q '^TOIT-QEMU-USB-SERIAL-JTAG-STDOUT:usb-test' "${TEMP_DIR}/qemu.log" &&
      grep -q '^TOIT-QEMU-USB-SERIAL-JTAG-STDERR:usb-test' "${TEMP_DIR}/qemu.log"; then
    PASSED=true
    break
  fi
  if ! kill -0 "${QEMU_PID}" 2>/dev/null; then
    break
  fi
  sleep 0.1
done

cat "${TEMP_DIR}/qemu.log"

if [[ "${PASSED}" != true ]]; then
  echo "ESP32-S3 USB Serial/JTAG smoke test failed." >&2
  exit 1
fi
