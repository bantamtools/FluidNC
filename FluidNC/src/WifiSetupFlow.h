// Copyright (c) 2026 Bantam Tools
// Use of this source code is governed by a GPLv3 license that can be found in the
// LICENSE file.
//
// The wifi_setup.txt flow (spec 2.9). Host-testable: no firmware headers. The card's
// settings are applied under one operation-slot claim; a busy machine refuses and
// leaves the file for the next card insert.
#pragma once

#include <cstdint>

#include "JobRecord.h"

namespace WifiSetupFlow {

struct Ports {
    void* ctx;                                     // the parsed file (WifiSetupFile.cpp's locals, gathered in a struct)
    void (*writeSettings)(void* ctx);              // the NVS writes
    void (*deleteFile)(void* ctx);                 // remove wifi_setup.txt
    bool (*restartNeeded)(void* ctx);              // false only for "already disabled by config"
    void (*message)(void* ctx, const char* text);  // OLED line
    void (*rebootOnClick)(void* ctx);              // never returns on the device
    State (*machineState)(void* ctx);              // sys.state, read with the claim held
};

enum class Outcome : uint8_t { RefusedBusy, AppliedNoRestart, Restarting };

extern const char* const kBusyText;

// Claims Card/WifiSetup first, then checks the machine state (UploadRefusalRules::
// backgroundWriteAllowed). Refused (claim not held, or the state refused): message(kBusyText),
// nothing written, file kept, and a claim taken is set done.
// Restarting: the claim is still held when rebootOnClick is called.
Outcome apply(JobRec::Machine& m, const Ports& p);

}  // namespace WifiSetupFlow
