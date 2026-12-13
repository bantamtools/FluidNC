// Copyright (c) 2026 Bantam Tools
// Use of this source code is governed by a GPLv3 license that can be found in the
// LICENSE file.

#include "SlotClassRules.h"

#include <strings.h>

namespace SlotClass {

namespace {

    // Table A of the PR 2 plan (spec 2.5): one row per full name.
    const Entry kTable[] = {
        {"GPIO/Dump", Class::Read, Class::Read, JobRec::SlotLabel::None},
        {"Channel/Info", Class::Read, Class::Read, JobRec::SlotLabel::None},
        {"Xmodem/Receive", Class::Change, Class::Change, JobRec::SlotLabel::File},
        {"Xmodem/Send", Class::Change, Class::Change, JobRec::SlotLabel::File},
        {"Config/Dump", Class::Read, Class::Change, JobRec::SlotLabel::File},
        {"Help", Class::Read, Class::Read, JobRec::SlotLabel::None},
        {"State", Class::Read, Class::Read, JobRec::SlotLabel::None},
        {"Jog", Class::Change, Class::Change, JobRec::SlotLabel::Gcode},
        {"GrblSettings/List", Class::Read, Class::Read, JobRec::SlotLabel::None},
        {"GrblNames/List", Class::Read, Class::Read, JobRec::SlotLabel::None},
        {"Limits/Show", Class::Change, Class::Change, JobRec::SlotLabel::Setting},
        {"Settings/List", Class::Read, Class::Read, JobRec::SlotLabel::None},
        {"Settings/ListChanged", Class::Read, Class::Read, JobRec::SlotLabel::None},
        {"Commands/List", Class::Read, Class::Read, JobRec::SlotLabel::None},
        {"Alarms/List", Class::Read, Class::Read, JobRec::SlotLabel::None},
        {"Errors/List", Class::Read, Class::Read, JobRec::SlotLabel::None},
        {"GCode/Modes", Class::Read, Class::Read, JobRec::SlotLabel::None},
        {"GCode/Check", Class::Change, Class::Change, JobRec::SlotLabel::Setting},
        {"Alarm/Disable", Class::Change, Class::Change, JobRec::SlotLabel::Setting},
        {"Settings/Erase", Class::Change, Class::Change, JobRec::SlotLabel::Setting},
        {"Settings/Stats", Class::Read, Class::Read, JobRec::SlotLabel::None},
        {"GCode/Offsets", Class::Read, Class::Read, JobRec::SlotLabel::None},
        {"Home", Class::Change, Class::Change, JobRec::SlotLabel::Setting},
        {"Motor/Disable", Class::Change, Class::Change, JobRec::SlotLabel::Setting},
        {"Motor/Enable", Class::Change, Class::Change, JobRec::SlotLabel::Setting},
        {"Motors/Init", Class::Change, Class::Change, JobRec::SlotLabel::Setting},
        {"Macros/Run", Class::Exempt, Class::Exempt, JobRec::SlotLabel::None},
        {"Home/X", Class::Change, Class::Change, JobRec::SlotLabel::Setting},
        {"Home/Y", Class::Change, Class::Change, JobRec::SlotLabel::Setting},
        {"Home/Z", Class::Change, Class::Change, JobRec::SlotLabel::Setting},
        {"Home/A", Class::Change, Class::Change, JobRec::SlotLabel::Setting},
        {"Home/B", Class::Change, Class::Change, JobRec::SlotLabel::Setting},
        {"Home/C", Class::Change, Class::Change, JobRec::SlotLabel::Setting},
        {"System/Sleep", Class::Change, Class::Change, JobRec::SlotLabel::Setting},
        {"Build/Info", Class::Read, Class::Read, JobRec::SlotLabel::None},
        {"GCode/StartupLines", Class::Read, Class::Read, JobRec::SlotLabel::None},
        {"Settings/Restore", Class::Change, Class::Change, JobRec::SlotLabel::Setting},
        {"Heap/Show", Class::Read, Class::Read, JobRec::SlotLabel::None},
        {"Startup/Show", Class::Read, Class::Read, JobRec::SlotLabel::None},
        {"Report/Interval", Class::Exempt, Class::Exempt, JobRec::SlotLabel::None},
        // PR 7 ruling 13: no claim at the dispatch; usbStartRows claims the slot after its rows.
        {"Job/Start", Class::Exempt, Class::Exempt, JobRec::SlotLabel::None},
        // A read that takes no claim: a client polls it during any job, its own included.
        {"Job/Status", Class::Exempt, Class::Exempt, JobRec::SlotLabel::None},
        // PR 8 ruling 5: a read that takes no claim in either form; the handler refuses a value (81).
        {"Api/Info", Class::Exempt, Class::Exempt, JobRec::SlotLabel::None},
        // Design 2: $Sync=<nonce> is a fence that takes no claim in either form, during any job.
        {"Sync", Class::Exempt, Class::Exempt, JobRec::SlotLabel::None},
        {"FakeMaxSpindleSpeed", Class::Read, Class::Change, JobRec::SlotLabel::Setting},
        {"FakeLaserMode", Class::Read, Class::Change, JobRec::SlotLabel::Setting},
        {"OLED/Dump", Class::Change, Class::Change, JobRec::SlotLabel::Setting},
        {"Pair/Add", Class::Change, Class::Change, JobRec::SlotLabel::Pairing},
        {"Pair/List", Class::Read, Class::Read, JobRec::SlotLabel::None},
        {"Pair/Forget", Class::Change, Class::Change, JobRec::SlotLabel::Pairing},
        {"Pair/ForgetAll", Class::Change, Class::Change, JobRec::SlotLabel::Pairing},
        {"Pair/AllowOpen", Class::Change, Class::Change, JobRec::SlotLabel::Pairing},
        {"Pair/Invite", Class::Change, Class::Change, JobRec::SlotLabel::Pairing},
        {"Pair/CancelInvites", Class::Change, Class::Change, JobRec::SlotLabel::Pairing},
        {"Pair/Status", Class::Read, Class::Read, JobRec::SlotLabel::None},
        {"Notification/Setup", Class::Read, Class::Change, JobRec::SlotLabel::Setting},
        {"Notification/Send", Class::Change, Class::Change, JobRec::SlotLabel::Setting},
        {"WebUI/SetUserPassword", Class::Change, Class::Change, JobRec::SlotLabel::Setting},
        {"Firmware/Info", Class::Read, Class::Read, JobRec::SlotLabel::None},
        {"System/Stats", Class::Read, Class::Read, JobRec::SlotLabel::None},
        {"System/Control", Class::Change, Class::Change, JobRec::SlotLabel::Setting},
        {"Bye", Class::Change, Class::Change, JobRec::SlotLabel::Setting},
        {"LocalFS/Size", Class::Read, Class::Read, JobRec::SlotLabel::None},
        {"LocalFS/Format", Class::Change, Class::Change, JobRec::SlotLabel::File},
        {"LocalFS/Show", Class::Change, Class::Change, JobRec::SlotLabel::File},
        {"LocalFS/Run", Class::Start, Class::Start, JobRec::SlotLabel::Prep},
        {"LocalFS/List", Class::Read, Class::Read, JobRec::SlotLabel::None},
        {"LocalFS/ListJSON", Class::Read, Class::Read, JobRec::SlotLabel::None},
        {"LocalFS/Delete", Class::Change, Class::Change, JobRec::SlotLabel::File},
        {"LocalFS/Rename", Class::Change, Class::Change, JobRec::SlotLabel::File},
        {"LocalFS/Backup", Class::Change, Class::Change, JobRec::SlotLabel::File},
        {"LocalFS/Restore", Class::Change, Class::Change, JobRec::SlotLabel::File},
        {"LocalFS/Migrate", Class::Change, Class::Change, JobRec::SlotLabel::File},
        {"LocalFS/Hashes", Class::Read, Class::Read, JobRec::SlotLabel::None},
        {"SD/Show", Class::Change, Class::Change, JobRec::SlotLabel::File},
        {"SD/Checksum", Class::Change, Class::Change, JobRec::SlotLabel::File},
        {"SD/Size", Class::Read, Class::Read, JobRec::SlotLabel::None},
        {"SD/Run", Class::Start, Class::Start, JobRec::SlotLabel::Prep},
        {"SD/Delete", Class::Change, Class::Change, JobRec::SlotLabel::File},
        {"SD/Rename", Class::Change, Class::Change, JobRec::SlotLabel::File},
        {"SD/List", Class::Read, Class::Read, JobRec::SlotLabel::None},
        {"SD/ListMenu", Class::Read, Class::Read, JobRec::SlotLabel::None},
        {"SD/Status", Class::Read, Class::Read, JobRec::SlotLabel::None},
        {"Radio/State", Class::Read, Class::Change, JobRec::SlotLabel::Setting},
        {"WebUI/Set", Class::Change, Class::Change, JobRec::SlotLabel::Setting},
        {"WebUI/List", Class::Read, Class::Read, JobRec::SlotLabel::None},
        {"WebUI/Help", Class::Read, Class::Read, JobRec::SlotLabel::None},
        {"RSS/getLastUpdateTime", Class::Read, Class::Read, JobRec::SlotLabel::None},
        {"RSS/syncRssFeed", Class::Change, Class::Change, JobRec::SlotLabel::File},
        {"RSS/listRssFeed", Class::Read, Class::Read, JobRec::SlotLabel::None},
        {"Homed", Class::Read, Class::Read, JobRec::SlotLabel::None},
        {"WiFi/ListAPs", Class::Change, Class::Change, JobRec::SlotLabel::Setting},
        {"System/IP", Class::Read, Class::Read, JobRec::SlotLabel::None},
        {"Sta/Setup", Class::Read, Class::Change, JobRec::SlotLabel::Setting},    };
    constexpr size_t kCount = sizeof(kTable) / sizeof(kTable[0]);
}

const Entry* find(const char* fullName) {
    if (fullName == nullptr) {
        return nullptr;
    }
    for (size_t i = 0; i < kCount; ++i) {
        if (strcasecmp(kTable[i].fullName, fullName) == 0) {
            return &kTable[i];
        }
    }
    return nullptr;
}

size_t count() {
    return kCount;
}

const Entry& at(size_t i) {
    return kTable[i];
}

Decision ofCommand(const Entry* e, bool hasValue) {
    if (e == nullptr) {
        return { Class::Change, JobRec::SlotLabel::Setting };
    }
    Class c = hasValue ? e->withArg : e->noArg;
    if (c == Class::Read || c == Class::Exempt) {
        return { c, JobRec::SlotLabel::None };
    }
    return { c, e->label };
}

Decision ofKey(bool hasValue) {
    return hasValue ? Decision { Class::Change, JobRec::SlotLabel::Setting } : Decision { Class::Read, JobRec::SlotLabel::None };
}

Decision ofGcodeLine() {
    return { Class::Change, JobRec::SlotLabel::Gcode };
}

Route route(const LineFacts& f) {
    if (f.cls == Class::Read || f.cls == Class::Exempt || f.jobFileLine) {
        return Route::NoClaim;
    }
    return f.heldByCaller ? Route::UseHeld : Route::Claim;
}

bool relabelToPrep(Class cls, JobRec::SlotLabel heldLabel) {
    return cls == Class::Start && heldLabel == JobRec::SlotLabel::Macro;
}

}  // namespace SlotClass
