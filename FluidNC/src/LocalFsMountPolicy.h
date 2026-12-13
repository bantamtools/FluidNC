// Copyright (c) 2026 Bantam Tools
// Use of this source code is governed by a GPLv3 license (see LICENSE).
#pragma once

#include <cstdint>

// Boot-time decision for the local filesystem . A filesystem is only
// ever created on a blank (all 0xFF) partition, that is, a factory first boot.
// A non-blank partition that fails to mount is left intact for recovery and
// the caller raises ConfigAlarm; an explicit $LocalFS/Format is the only way
// to erase it.
enum class LfsAction : int8_t { UseSpiffs, UseLittlefs, FormatSpiffs, FormatLittlefs, RefuseDamaged, NoPartition };

struct LfsInputs {
    bool spiffs_partition;    // the partition map has a "spiffs" partition
    bool littlefs_partition;  // the partition map has a "littlefs" partition
    bool spiffs_ok;           // SPIFFS mounted without formatting
    bool littlefs_ok;         // LittleFS mounted without formatting
    bool blank;               // the partition reads as all 0xFF
};

LfsAction decide_localfs_mount(const LfsInputs& in);
