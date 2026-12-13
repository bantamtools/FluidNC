// Copyright (c) 2026 Bantam Tools
// Use of this source code is governed by a GPLv3 license that can be found in the LICENSE file.
//
// uart_num validation for the Trinamic UART drivers (TMC2208/TMC2209).
// Pure, so it is natively testable.
#pragma once

class Uart;

namespace MotorDrivers {
    namespace TrinamicUartNum {
        enum class Check {
            Ok,
            OutOfRange,      // not 1..n_uarts-1 (UART0 is the console, it has no uart0 section)
            MissingSection,  // in range, but the config has no uartN section
        };

        // `uarts` has `n_uarts` slots (config->_uarts, MAX_N_UARTS). The range is
        // checked before the slot is read, so an out-of-range uart_num never indexes it.
        inline Check check(int uart_num, Uart* const* uarts, int n_uarts) {
            if (uart_num < 1 || uart_num >= n_uarts) {
                return Check::OutOfRange;
            }
            if (uarts[uart_num] == nullptr) {
                return Check::MissingSection;
            }
            return Check::Ok;
        }
    }
}
