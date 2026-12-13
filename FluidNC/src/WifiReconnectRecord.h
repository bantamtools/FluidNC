// Copyright (c) 2026 Bantam Tools
// Use of this source code is governed by a GPLv3 license (see LICENSE).
#pragma once

// Remembers whether motion turned WiFi auto-reconnect off , so a reset
// can turn back on only what motion turned off ( HC-28). A reset from a
// settled unsynchronised hold raises no alarm, so without this nothing restores
// the flag. Restoring it unconditionally is wrong: when it was already off (a
// failed STA join at boot, which leaves the radio off), the library's
// event-driven reconnect does not check the WiFi mode and would restart STA.
//
// Written and read only on the protocol task (cycle start, homing, the
// re-enable paths and check_startup_state all run there), so a plain bool.
class WifiReconnectRecord {
    bool _motion_disabled = false;

public:
    // Call where motion turns auto-reconnect off. `was_enabled` is the flag
    // just before. An already-false flag records nothing and keeps any earlier
    // record (a resume after an unsynchronised hold starts motion again).
    void motion_disabled(bool was_enabled) {
        if (was_enabled) {
            _motion_disabled = true;
        }
    }
    // Call wherever auto-reconnect is turned back on.
    void reenabled() { _motion_disabled = false; }
    // At reset: true if the flag should be turned back on. Clears the record.
    bool take_restore() {
        bool restore     = _motion_disabled;
        _motion_disabled = false;
        return restore;
    }
};

extern WifiReconnectRecord wifi_reconnect_record;  // defined in HoldController.cpp
