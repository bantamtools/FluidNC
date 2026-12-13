// Copyright (c) 2014 Luc Lebosse. All rights reserved.
// Use of this source code is governed by a GPLv3 license that can be found in the LICENSE file.

#pragma once
#include "../Config.h"

#include <atomic>

namespace WebUI {
    class COMMANDS {
    public:
        static void handle();
        // F4: latches JobRec reboot-pending first (no new claim succeeds from then on), then
        // raises the flag the poller restarts on. Callable from any task.
        static void restart_MCU();
        static bool isLocalPasswordValid(char* password);

    private:
        static std::atomic<bool> _restart_MCU;  // set on wifi_task or the protocol task, read by the poller
    };
}
