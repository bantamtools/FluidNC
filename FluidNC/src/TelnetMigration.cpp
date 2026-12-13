// Copyright (c) 2026 Bantam Tools
// Use of this source code is governed by a GPLv3 license (see LICENSE).
#include "TelnetMigration.h"

TelnetMigration telnetAfterMigration(bool enabled, bool migrated) {
    if (migrated) {
        return { enabled, true };
    }
    return { false, true };
}

TelnetMigrationResult runTelnetMigration(TelnetMigrationStore& store, bool& hold) {
    hold = false;
    switch (store.readFlag()) {
        case FlagRead::Set:
            return TelnetMigrationResult::AlreadyDone;
        case FlagRead::Error:
            hold = true;
            return TelnetMigrationResult::ReadError;
        case FlagRead::Missing:
            break;
    }
    bool            wasOn = store.enabled();
    TelnetMigration m     = telnetAfterMigration(wasOn, false);
    // The flag follows a confirmed turn-off, never precedes it.
    if (wasOn && !m.enabled && !store.turnOff()) {
        hold = true;
        return TelnetMigrationResult::PersistFailed;
    }
    if (m.migrated && !store.writeFlag()) {
        return TelnetMigrationResult::PersistFailed;
    }
    return TelnetMigrationResult::Migrated;
}
