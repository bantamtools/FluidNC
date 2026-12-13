// Copyright (c) 2026 Bantam Tools
// Use of this source code is governed by a GPLv3 license (see LICENSE).

#include "UsbInfo.h"

#ifdef ENABLE_WIFI

#    include <cstring>
#    include <string>

#    include "ApiV2Rules.h"
#    include "Channel.h"
#    include "JobRecord.h"
#    include "Logging.h"
#    include "MediaLock.h"
#    include "Protocol.h"  // send_line, reply_hold_owner
#    include "System.h"
#    include "UsbJobRules.h"
#    include "WebUI/ApiV2.h"

// $Api/Info (spec 7.2): GET /api/v2/info's full form with the machine's identity, sent as one
// [INFO:<json>] line before the ok. The scratch, the memo and the buffers are static, off the
// protocol task's stack; only the protocol task runs a USB line, so one read at a time uses them.
// The line goes out as one heap string under the reply hold, as $Job/Status's (PR 7 ruling 16):
// nothing partial is ever sent, and a client that sees ok without the line reads again.
Error UsbInfo::info(const char* value, WebUI::AuthenticationLevel, Channel& out) {
    OutputQueue::ReplyHold::Scope hold(out.replyHold(), reply_hold_owner());
    if (value != nullptr) {
        return Error::InvalidValue;  // ruling 5: $Api/Info takes no value
    }
    static WebUI::ApiV2::InfoScratch s_scratch;
    static UsbJobRules::SdFreeMemo   s_sdFree;
    static char                      s_body[ApiV2Rules::kInfoCap];
    static char                      s_line[ApiV2Rules::kInfoCap + 8];
    // Out of memory must not escape the protocol task (it would reboot the machine, mid-plot too):
    // fillInfo's strings, the hash copy and the line's heap string all allocate. Any failure sends no
    // line, and the ok below tells the client to read again (ruling 9).
    try {
        ApiV2Rules::InfoFields f {};
        WebUI::ApiV2::fillInfo(f, s_scratch);
        f.show_identity = true;
        // Ruling 7: the card is read only with no live job and a quiet state; otherwise the last read.
        // The read holds the media lock (fix wave C2c), so a card-detect unmount or a Wi-Fi start's
        // step 2 cannot overlap it. Legal here (MediaLock.h): the protocol task, outside any poller
        // suspension, no arena lock, and nothing waits on wifi_task.
        const State st = sys.state;
        UsbJobRules::sdFreeForInfo(s_sdFree, JobRec::instance().hasNonTerminal(), st == State::Idle || st == State::Alarm || st == State::ConfigAlarm,
                                   f, [] {
                                       MediaLock::Guard g(MediaLock::mutex());
                                       return WebUI::ApiV2::cardFreeBytes();
                                   });
        const ApiV2Rules::History h = ApiV2Rules::historyFor(JobRec::instance());
        f.history                   = &h;
        ApiV2Rules::Out o { s_body, sizeof(s_body), 0, false };
        ApiV2Rules::encodeInfo(o, f);
        if (o.overflow) {
            log_error("$Api/Info reply overflow");
        } else if (UsbJobRules::formatInfoLine(s_line, sizeof(s_line), o.buf, o.len)) {
            const size_t n = std::strlen(s_line);
            send_line(out, new std::string(s_line, n));
        }
    } catch (...) {
        // Out of memory: no line.
    }
    return Error::Ok;
}

#endif  // ENABLE_WIFI
