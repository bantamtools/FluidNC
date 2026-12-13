// Copyright (c) 2020 Mitch Bradley
// Copyright (c) 2014 Luc Lebosse. All rights reserved.
// Use of this source code is governed by a GPLv3 license that can be found in the LICENSE file.

#pragma once

#include "../Config.h"  // ENABLE_*
#include "../Settings.h"
#include "../Menu.h"
#include "RSSReader.h"
#include "../JobRecord.h"  // JobRec::SlotClaim

namespace WebUI {
    bool  split_params(char* parameter);
    char* get_param(const char* key, bool allowSpaces);
    // Admits (Origin::Legacy) under `claim`, the dispatch's prep claim (spec 2.7), which the
    // admission converts to the job. A claim not held (refused, or a job file's line) is Busy.
    // Ok once the job is installed: the protocol loop homes or opens it (spec 2.7 step 4).
    Error runFile(const char* fs, char* parameter, AuthenticationLevel, Channel&, const JobRec::SlotClaim& claim);

#ifdef ENABLE_AUTHENTICATION
    extern StringSetting* user_password;
    extern StringSetting* admin_password;
#endif

}
