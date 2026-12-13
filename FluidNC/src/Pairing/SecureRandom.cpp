// Copyright (c) 2026 Bantam Tools
// Use of this source code is governed by a GPLv3 license (see LICENSE).
#if defined(ESP32) && ESP32

#    include "SecureRandom.h"

#    include "../Config.h"

#    include <bootloader_random.h>
#    include <esp_random.h>
#    ifdef ENABLE_WIFI
#        include <WiFi.h>
#    endif
#    ifdef ENABLE_BLUETOOTH
#        include <esp_bt.h>
#    endif

namespace Pairing {

static bool radioActive() {
#    ifdef ENABLE_WIFI
    if (WiFi.getMode() != WIFI_OFF) {
        return true;
    }
#    endif
#    ifdef ENABLE_BLUETOOTH
    if (esp_bt_controller_get_status() != ESP_BT_CONTROLLER_STATUS_IDLE) {
        return true;
    }
#    endif
    return false;
}

void fillSecureRandom(uint8_t* p, size_t n) {
    if (radioActive()) {
        esp_fill_random(p, n);  // RF noise already feeds the HWRNG
        return;
    }
    bootloader_random_enable();
    esp_fill_random(p, n);
    bootloader_random_disable();
}

}  // namespace Pairing

#endif
