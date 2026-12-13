// Copyright (c) 2026 Bantam Tools
// Use of this source code is governed by a GPLv3 license (see LICENSE).

#include "UsbJobs.h"

#include <cstring>
#include <string>

#include "ApiV2Rules.h"
#include "Channel.h"
#include "JobRecord.h"
#include "Logging.h"
#include "Protocol.h"  // send_line, reply_hold_owner
#include "Report.h"    // state_name
#include "StartFw.h"
#include "StartPrep.h"
#include "System.h"
#include "UsbJobRules.h"

// The length of the value is the dispatch's C string's (PR 7 ruling 3), computed once here. The
// rows and the claim are one critical section (K10); step 2 and the install run under the claim.
Error UsbJobs::start(const char* value, WebUI::AuthenticationLevel, Channel& out) {
    const size_t len  = value ? std::strlen(value) : 0;
    auto         prep = [](const JobRec::SlotClaim& c, const char* path, auto&& install) {
        return StartFw::start(c, "sd", path, JobRec::kNoMediaGen, install);
    };
    const UsbJobRules::JobStartResult r = UsbJobRules::jobStart(JobRec::instance(), value, len, JobRec::SlotWho::ofChannel(&out, out.slotGen()), sys.state,
                                                                prep, [] { return sys.state == State::Idle; });
    if (r.prep == StartPrep::Outcome::InstallRefused && r.admit == JobRec::AdmitResult::MutationReserved) {
        // The record's path (the request without its mark), from StartFw's scratch. The claim is
        // already done when jobStart returns; reading the scratch is still safe, because a done slot is
        // freed only by the protocol loop, which is this task, so no other start can claim it yet.
        log_info("Cannot run " << StartFw::scratch().record << ": the file is being changed");
    }
    if (r.text != nullptr) {
        log_to(out, r.text);
    }
    // Design 1: the job's token, as one line before the ok. It reaches the client first because
    // this handler queues it on this task, and Channel::ack queues the ok on the same task after
    // the handler returns, into the same FIFO output queue. One heap string (the output task reads
    // it after this returns) and non-droppable, so it waits for room like the ok rather than being
    // dropped ahead of it. A failed allocation sends no line; the ok still goes.
    if (r.token[0] != '\0') {
        char line[UsbJobRules::kStartLineCap];
        if (UsbJobRules::formatStartLine(line, sizeof(line), r.token)) {
            try {
                send_line(out, new std::string(line), /*droppable=*/false);
            } catch (...) {
                // Out of memory: no line.
            }
        }
    }
    return r.err;
}

// $Job/Status (spec 4.2): GET /api/v2/job's bytes for the query the value names (ruling 2), sent as
// one [JOB:<http> <body>] line before the ok. The records and buffers are static, off the protocol
// task's stack; only the protocol task runs a USB line, so one read at a time uses them. The line
// goes out as one heap string (the output task reads it after this returns, and the next read
// overwrites the statics), under the reply hold so it cannot be dropped ahead of the ok. A failed
// allocation drops the line whole: the client accepts only the line followed by ok (spec 4.6), so it
// reads again; nothing partial is ever sent.
Error UsbJobs::status(const char* value, WebUI::AuthenticationLevel, Channel& out) {
    OutputQueue::ReplyHold::Scope hold(out.replyHold(), reply_hold_owner());
    static JobRec::Record s_a, s_b;
    static char           s_body[ApiV2Rules::kReplyCap];
    static char           s_line[ApiV2Rules::kReplyCap + 16];
    const size_t          len = value ? std::strlen(value) : 0;
    ApiV2Rules::Out       o { s_body, sizeof(s_body), 0, false };
    const int             st = ApiV2Rules::encodeJobRead(o, JobRec::instance(), UsbJobRules::statusQuery(value, len), value, len, state_name(),
                                                         ApiV2Rules::historyFor(JobRec::instance()), s_a, s_b);
    if (UsbJobRules::formatJobLine(s_line, sizeof(s_line), st, o.buf, o.len)) {
        try {
            const size_t n = std::strlen(s_line);
            send_line(out, new std::string(s_line, n));
        } catch (...) {
            // Out of memory: no line; the ok below tells the client to read again.
        }
    }
    return Error::Ok;
}
