// Copyright (c) 2026 Bantam Tools
// Use of this source code is governed by a GPLv3 license (see LICENSE).
#pragma once

// True if a runtime setting key ($/key or [ESP401]P=key) names a config item
// that sizes a ring buffer allocated once at boot: planner_blocks (the planner
// block ring) and stepping/segments (the stepper segment and st_block rings).
// Changing one at runtime without reallocating its ring makes the next motion
// index past the heap array, so do_command_or_setting rejects value writes to
// these keys. Reads stay allowed.
//
// Matching mirrors Configuration::RuntimeSetting: one leading '/' is stripped,
// names compare case-insensitively, and each name ends at '\0' or '/'.
bool is_boot_only_config_key(const char* key);
