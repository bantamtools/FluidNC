// Copyright (c) 2026 Bantam Tools
// Use of this source code is governed by a GPLv3 license (see LICENSE).

// Device platform for the pure JobRecord state machine: a portMUX critical
// section and the millis() clock, and JobRec::boot() for ESP32 builds.
// RAM only (simplification design 3): no task, no store, no wait; boot() only
// picks a fresh boot id.
//
// The whole body is guarded so that it compiles to nothing in the host envs
// (pausesim builds with -DESP32=0); there JobRecord.cpp supplies boot().

#if defined(ESP32) && ESP32

#    include "JobRecord.h"
#    include "Logging.h"
#    include "Protocol.h"  // ExecAlarm
#    include "Pairing/SecureRandom.h"  // fillSecureRandom: boot_id is part of every BTS1 signature

#    include <Arduino.h>      // millis
#    include <freertos/FreeRTOS.h>
#    include <freertos/portmacro.h>

#    include <cstdint>
#    include <cstdio>

// JobRecord carries alarm codes as int32_t (plan decision 1); these are the
// values its rows compare against.
static_assert(static_cast<int32_t>(ExecAlarm::None) == JobRec::kAlarmNone, "ExecAlarm::None must be 0");
static_assert(static_cast<int32_t>(ExecAlarm::AbortCycle) == JobRec::kAlarmAbortCycle, "ExecAlarm::AbortCycle must be 3");
static_assert(static_cast<int32_t>(ExecAlarm::HomingFailReset) == JobRec::kAlarmHomingFailReset,
              "ExecAlarm::HomingFailReset must be 6");

namespace JobRec {
namespace {

portMUX_TYPE g_mux = portMUX_INITIALIZER_UNLOCKED;

void enterCritical() {
    portENTER_CRITICAL(&g_mux);
}

void exitCritical() {
    portEXIT_CRITICAL(&g_mux);
}

uint32_t nowMs() {
    return millis();
}

// Drawn with Pairing::fillSecureRandom, not bare esp_random(): Wi-Fi may not
// be up yet at boot, and without the radio (or the SAR ADC source the helper
// switches on) esp_random() is only pseudo-random.
uint64_t random64() {
    uint8_t b[8];
    Pairing::fillSecureRandom(b, sizeof(b));
    uint64_t v = 0;
    for (uint8_t x : b) {
        v = (v << 8) | x;
    }
    return v;
}

const Platform kPlatform = { enterCritical, exitCritical, nowMs };

}  // namespace

// Called once, first thing in protocol_main_loop(), before start_polling().
// Never blocks: the ring and the seen-ID set start empty with a new boot id.
void boot() {
    uint64_t id = 0;
    while (id == 0) {
        id = random64();
    }
    instance().init(&kPlatform, id);

    char idHex[17];
    snprintf(idHex, sizeof(idHex), "%08lx%08lx", static_cast<unsigned long>(id >> 32), static_cast<unsigned long>(id & 0xffffffffUL));
    log_info("JobRecord boot_id " << idHex);
}

}  // namespace JobRec

#endif  // defined(ESP32) && ESP32
