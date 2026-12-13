// Copyright (c) 2026 Bantam Tools
// Use of this source code is governed by a GPLv3 license (see LICENSE).
#include "LocalFsMountPolicy.h"

LfsAction decide_localfs_mount(const LfsInputs& in) {
    if (in.spiffs_partition) {
        if (in.spiffs_ok) {
            return LfsAction::UseSpiffs;
        }
        // Migration case: LittleFS in the spiffs partition.
        if (in.littlefs_ok) {
            return LfsAction::UseLittlefs;
        }
        return in.blank ? LfsAction::FormatSpiffs : LfsAction::RefuseDamaged;
    }
    if (in.littlefs_partition) {
        if (in.littlefs_ok) {
            return LfsAction::UseLittlefs;
        }
        return in.blank ? LfsAction::FormatLittlefs : LfsAction::RefuseDamaged;
    }
    return LfsAction::NoPartition;
}
