// Copyright (c) 2020 Mitch Bradley
// Copyright (c) 2014 Luc Lebosse. All rights reserved.
// Use of this source code is governed by a GPLv3 license that can be found in the LICENSE file.

#pragma once

#include "../Config.h"  // ENABLE_*
#include "../Settings.h"
#include "../Menu.h"
#include "RSSReader.h"
#include "../JobRecord.h"  // JobRec::Admission

namespace WebUI {
    bool  split_params(char* parameter);
    char* get_param(const char* key, bool allowSpaces);
    Error runFile(const char* fs, char* parameter, AuthenticationLevel, Channel&);  // admits (Origin::Legacy)
    // The API start: executes the handle apiAccept admitted (spec 5.1); never re-admits.
    Error runFile(const char* fs, char* parameter, AuthenticationLevel, Channel&, const JobRec::Admission& admitted);

#ifdef ENABLE_AUTHENTICATION
    extern StringSetting* user_password;
    extern StringSetting* admin_password;
#endif

}
