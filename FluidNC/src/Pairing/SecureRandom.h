// Copyright (c) 2026 Bantam Tools
// Use of this source code is governed by a GPLv3 license (see LICENSE).
#pragma once

#include <cstddef>
#include <cstdint>

namespace Pairing {
// Fills `p` with `n` bytes that are true random even when the radio is off.
// The SAR ADC entropy source is switched on around the draw when neither
// Wi-Fi nor Bluetooth is running (bootloader_random.h: not safe while any
// other subsystem is using the RF or the ADC). Device only.
void fillSecureRandom(uint8_t* p, size_t n);
}
