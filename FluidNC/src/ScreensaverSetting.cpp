// Copyright (c) 2026 Bantam Tools
// Use of this source code is governed by a GPLv3 license (see LICENSE).
//
// Firmware-only accessor for the persisted screensaver timeout.

#include "Screensaver.h"

#include "SettingsDefinitions.h"

namespace Screensaver {

    Timeout configured_timeout() {
        // Null guard: the setting does not exist until make_settings() has run.
        if (screensaver_timeout == nullptr) {
            return kDefaultTimeout;
        }
        return clamp_to_timeout(screensaver_timeout->get());
    }

}  // namespace Screensaver
