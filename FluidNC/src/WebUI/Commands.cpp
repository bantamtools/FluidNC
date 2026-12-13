// Copyright (c) 2014 Luc Lebosse. All rights reserved.
// Use of this source code is governed by a GPLv3 license that can be found in the LICENSE file.

#include "Commands.h"
#include <esp32-hal.h>  // millis()
#include <Esp.h>        // ESP.restart()

#include "Authentication.h"  // MAX_LOCAL_PASSWORD_LENGTH
#include "../JobRecord.h"    // JobRec::instance().latchRebootPending

#include <esp_err.h>
#include <cstring>

namespace WebUI {
    std::atomic<bool> COMMANDS::_restart_MCU { false };

    bool COMMANDS::isLocalPasswordValid(char* password) {
        if (!password) {
            return true;
        }
        char c;
        //limited size
        if ((strlen(password) > MAX_LOCAL_PASSWORD_LENGTH) || (strlen(password) < MIN_LOCAL_PASSWORD_LENGTH)) {
            return false;
        }

        //no space allowed
        for (size_t i = 0; i < strlen(password); i++) {
            c = password[i];
            if (c == ' ') {
                return false;
            }
        }
        return true;
    }

    /**
     * Restart ESP
     */
    void COMMANDS::restart_MCU() {
        // F4: the line or request that schedules the restart ends before the poller restarts, so
        // its claim frees first; the latch keeps a job or an upload from claiming in that gap.
        JobRec::instance().latchRebootPending();
        _restart_MCU.store(true);
    }

    /**
     * Handle not critical actions that must be done in sync environement
     */
    void COMMANDS::handle() {
        if (_restart_MCU.load()) {
            ESP.restart();
            while (1) {}
        }
    }
}
