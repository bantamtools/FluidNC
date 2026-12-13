// Copyright (c) 2026 Bantam Tools
// Use of this source code is governed by a GPLv3 license (see LICENSE).
#pragma once

// One-time upgrade step: a machine that stored Telnet/Enable=On under older
// firmware has Telnet turned off once. `migrated` is an NVS flag
// (kTelnetMigratedKey) written the first time this runs; after that the
// owner's own choice, including a later re-enable over USB, is left alone.
struct TelnetMigration {
    bool enabled;
    bool migrated;
};

// NVS key in the settings namespace; 14 characters, under the 15-character limit.
constexpr const char* kTelnetMigratedKey = "TelnetMigrated";

TelnetMigration telnetAfterMigration(bool enabled, bool migrated);

// The boot step over two small interfaces, so the production path is host-tested
// against fakes. TelnetServer.cpp implements them on NVS and the Telnet/Enable
// setting.
enum class FlagRead { Missing, Set, Error };

class TelnetMigrationStore {
public:
    virtual ~TelnetMigrationStore() = default;
    virtual FlagRead readFlag()      = 0;  // Missing only for "key not found"
    virtual bool     enabled()       = 0;  // Telnet/Enable now
    virtual bool     turnOff()       = 0;  // set Off; true only once persistence is confirmed
    virtual bool     writeFlag()     = 0;  // set the flag and commit; true only if both succeed
};

enum class TelnetMigrationResult {
    AlreadyDone,   // flag set: nothing read or written beyond the flag read
    Migrated,      // flag was missing; Telnet is off and the flag is now written
    ReadError,     // flag read failed: nothing written, hold Telnet off this boot
    PersistFailed  // turn-off or flag write failed: flag not written, retried next boot
};

// Runs once at boot after settings load. hold is true when Telnet must stay
// off for this boot whatever the stored value says.
TelnetMigrationResult runTelnetMigration(TelnetMigrationStore& store, bool& hold);
