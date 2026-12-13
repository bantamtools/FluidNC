// Copyright (c) 2026 Bantam Tools
// Use of this source code is governed by a GPLv3 license (see LICENSE).
//
// The config string lock (PR 8 fix wave C3). A runtime write to a config tree string ($/name=...,
// RuntimeSetting::item) can run on wifi_task (HTTP /command) while the protocol task reads the same
// std::string for $Api/Info, or the reverse for GET /api/v2/info. The write swaps the new value in
// under this lock, and ApiV2::fillInfo copies the strings it reports under it.
//
// A leaf: held only for a swap or a bounded copy. No allocation, logging, I/O or other lock inside it.
#pragma once

#include <mutex>

namespace Configuration {
    inline std::mutex& stringLock() {
        static std::mutex m;
        return m;
    }
}
