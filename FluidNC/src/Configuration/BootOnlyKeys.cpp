// Copyright (c) 2026 Bantam Tools
// Use of this source code is governed by a GPLv3 license (see LICENSE).
#include "BootOnlyKeys.h"

#include <strings.h>  // strncasecmp
#include <cstring>    // strlen

namespace {
    // Same rule as RuntimeSetting::is(): case-insensitive, and the name ends
    // at '\0' or '/'. On a match, *rest points just past the name.
    bool name_is(const char* s, const char* name, const char** rest) {
        size_t len = strlen(name);
        if (strncasecmp(s, name, len) != 0 || (s[len] != '\0' && s[len] != '/')) {
            return false;
        }
        *rest = s + len;
        return true;
    }
}

bool is_boot_only_config_key(const char* key) {
    if (key == nullptr) {
        return false;
    }
    if (*key == '/') {
        ++key;
    }
    const char* rest;
    if (name_is(key, "planner_blocks", &rest)) {
        return true;
    }
    // RuntimeSetting only descends into a section if a non-empty name follows the '/'.
    if (name_is(key, "stepping", &rest) && *rest == '/' && name_is(rest + 1, "segments", &rest)) {
        return true;
    }
    return false;
}
