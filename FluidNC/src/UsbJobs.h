// Copyright (c) 2026 Bantam Tools
// Use of this source code is governed by a GPLv3 license (see LICENSE).
//
// The $Job/* commands (spec 4): job starts and reads over USB. Firmware only: the rules are
// UsbJobRules (host-tested); this is the handler on the protocol task. Registered local-only in
// make_user_commands, so a network channel or a macro is refused (PR 7 ruling 15).
#pragma once

#include "Error.h"
#include "WebUI/Authentication.h"

class Channel;

namespace UsbJobs {

// $Job/Start=<boot_id>-<seq>,<client_job_id>,<path> (spec 4.1): UsbJobRules::jobStart with
// StartFw::start as step 2 on the SD card. A start that is safe to re-send: a re-send of the stored
// line is answered ok (row 1d) whatever its job's state, and touches no file. Not gated by the API
// switch (ruling 14). Records stay off the protocol task's stack: step 2 uses StartFw::scratch(),
// which the prep claim entitles it to.
Error start(const char* value, WebUI::AuthenticationLevel, Channel& out);

// $Job/Status[=<client_job_id>|<token>] (spec 4.2): one [JOB:<http> <body>] line, then ok. The body
// is byte for byte GET /api/v2/job's for the same query (ApiV2Rules::encodeJobRead); no argument is
// the current read, a UUID the client_job_id read, anything else the token read (ruling 2). Not
// gated by the API switch (ruling 14). Always ok: a line that cannot be allocated is not sent.
Error status(const char* value, WebUI::AuthenticationLevel, Channel& out);

}  // namespace UsbJobs
