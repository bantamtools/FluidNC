// Copyright (c) 2026 Bantam Tools
// Use of this source code is governed by a GPLv3 license (see LICENSE).
//
// $Api/Info (spec 7.2): the machine's full info over USB, without a network connection. Firmware
// only: the line's bytes and the free-space rule are UsbJobRules (host-tested); the fields are
// WebUI::ApiV2::fillInfo's, GET /api/v2/info's. Registered local-only in make_user_commands, so a
// network channel or a macro is refused, and only in builds with ENABLE_WIFI (PR 8 ruling 8).
#pragma once

#include "Error.h"
#include "WebUI/Authentication.h"

class Channel;

namespace UsbInfo {

// $Api/Info (spec 7.2): one [INFO:<json>] line, then ok. The body is GET /api/v2/info's full form
// for the current mode with the machine's identity (kid in both modes, "verbose_errors"), and
// limits.sd_free_bytes null when the card has not been read since boot (ruling 7: never read during
// a job). Not gated by the API switch: it reports it. Always ok, unless a value is given
// ($Api/Info=<anything>: error:81, no line). A line that cannot be allocated is not sent.
Error info(const char* value, WebUI::AuthenticationLevel, Channel& out);

}  // namespace UsbInfo
