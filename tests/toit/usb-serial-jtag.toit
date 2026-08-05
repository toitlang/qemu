// Copyright (C) 2026 Toit contributors.
// Use of this source code is governed by an MIT-style license that can be
// found in the LICENSE file.

import io

main:
  io.stdout.write "TOIT-QEMU-USB-SERIAL-JTAG: READY\n"
  data := io.stdin.read
  io.stdout.write "TOIT-QEMU-USB-SERIAL-JTAG-STDOUT:"
  if data: io.stdout.write data
  io.stderr.write "TOIT-QEMU-USB-SERIAL-JTAG-STDERR:"
  if data: io.stderr.write data
