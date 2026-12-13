// Copyright (c) 2026 Bantam Tools
// Use of this source code is governed by a GPLv3 license (see LICENSE).
//
// $Job/Start (spec 4.1), a start that is safe to re-send, as a pure unit: the line's parse (row 1a),
// the path digest, the rows' replies, and the whole start as a template over step 2 (`prep`), so
// host tests run it with a fake step 2 (tests/UsbJobRulesTest.cpp). The firmware handler is
// UsbJobs::start, which passes StartFw::start as `prep`. $Job/Status (spec 4.2): the query its
// argument names (statusQuery) and the [JOB:...] line's bytes (formatJobLine); the body is
// ApiV2Rules::encodeJobRead's, GET /api/v2/job's. $Api/Info (spec 7.2): the [INFO:...] line's bytes
// (formatInfoLine) and when its free-space value reads the card (sdFreeForInfo, PR 8 ruling 7); the
// body is ApiV2Rules::encodeInfo's identity form.
//
// Line: $Job/Start=<boot_id 16 lowercase hex>-<seq>,<client_job_id>,<path>
//   the baseline is the client's newest job token (or "<boot_id>-0"); the path is everything after
//   the second comma, as the dispatch delivers it (PR 7 ruling 4), and may contain commas.
#pragma once

#include <cstddef>
#include <cstdint>

#include "ApiV2Rules.h"
#include "Error.h"
#include "JobRecord.h"
#include "SHA256Hex.h"
#include "StartPrep.h"

namespace UsbJobRules {

struct JobStartArgs {
    uint64_t    boot_id;
    uint32_t    seq;                // 0: "-0"
    char        client_job_id[37];  // as sent: lowercase canonical
    const char* path;               // into `value`: everything after the second comma
    size_t      path_len;
};

// Row 1a (ruling 5): false for a null value, a baseline that is not "<16 lowercase hex>-<canonical
// decimal>" (0, or no leading zero, <= UINT32_MAX), an id that is not 36 bytes of lowercase canonical
// hex or is the nil UUID, or an empty path. `len` is the value's length (ruling 3). Reads only
// [value, value + len); on success `path + path_len == value + len`.
bool parseJobStart(const char* value, size_t len, JobStartArgs& out);

// SHA-256(path bytes)[0:8]: the seen-ID digest of a USB start, of the path as sent (ruling 4), so a
// re-send of the same stored line gives the same digest.
void pathDigest(const char* path, size_t len, uint8_t out[8]);

// Ruling 5's table: Malformed and BaselineAhead InvalidValue (81), BootChanged (171), Replay Ok,
// IdConflict JobIdConflict (170), HistoryUnavailable (172), Busy IdleError (8); Claimed -> Ok (go on).
Error rowError(JobRec::UsbRow r);

// Row 1g's text, $SD/Run's (prepareRun): "Alarm" in Alarm or ConfigAlarm, "Busy" in any other state
// but Idle, and none in Idle (a held slot, an effect gate, an exhausted seq, a pending startup or
// reboot).
const char* busyText(::State state);

// $Job/Status's query (ruling 2): value null -> Current; parseUuid(value) (8-4-4-4-12 hex, either
// case, all `len` bytes) -> ById; anything else, the empty value included -> ByToken, whose own 400
// answers a value that is not a token. `len` is the value's length (ruling 3).
ApiV2Rules::JobQuery statusQuery(const char* value, size_t len);

// "[JOB:<http> <body>]" into out, NUL-terminated (ruling 16); false, with out[0] = '\0', when it does
// not fit `cap`. `body` is `len` bytes.
bool formatJobLine(char* out, size_t cap, int http, const char* body, size_t len);

// "[INFO:<body>]" into out, NUL-terminated (PR 8 ruling 9); false, with out[0] = '\0', when it does
// not fit `cap` (6 + len + 1 + 1 bytes). `body` is `len` bytes. cap 0 writes nothing.
bool formatInfoLine(char* out, size_t cap, const char* body, size_t len);

// Design 1: "[JOBSTART:<token>]" into out, NUL-terminated; false, with out[0] = '\0', when the token
// is empty or the line does not fit `cap`. cap 0 writes nothing.
bool formatStartLine(char* out, size_t cap, const char* token);
// "[JOBSTART:" + the longest token + "]" + NUL: 39 bytes.
constexpr size_t kStartLineCap = 10 + JobRec::kTokenMaxLen + 1 + 1;

// PR 8 ruling 7: $Api/Info's free-space memo. known: a value was read since boot.
struct SdFreeMemo {
    bool     known = false;
    uint64_t bytes = 0;
};

// Calls read() (uint64_t(), 0 when the card cannot be read) and stores its value in memo only when
// !jobLive and quietState (Idle, Alarm or ConfigAlarm); otherwise reads nothing, so the card is never
// read during a job. Either way, then sets f.sd_free_known = memo.known and f.sd_free_bytes =
// memo.bytes: the value of the last read, or null before the first.
template <class Read>
void sdFreeForInfo(SdFreeMemo& memo, bool jobLive, bool quietState, ApiV2Rules::InfoFields& f, Read&& read) {
    if (!jobLive && quietState) {
        memo.bytes = read();
        memo.known = true;
    }
    f.sd_free_known = memo.known;
    f.sd_free_bytes = memo.bytes;
}

struct JobStartResult {
    Error               err;
    const char*         text;   // the line sent before the reply, or nullptr (ruling 5; StartPrep::lineText)
    JobRec::UsbRow      row;    // Malformed when the parse failed
    StartPrep::Outcome  prep;   // Installed only when admitted; Busy when step 2 never ran
    JobRec::AdmitResult admit;  // the install's answer; NoSlot when it never ran
    // Design 1: the job's token, "" unless (row Claimed and prep Installed: the new admission's) or
    // row Replay (the admission that stored the re-sent line's).
    char token[JobRec::kTokenMaxLen + 1];
};

// The whole $Job/Start: parse (1a), digest, rows and claim (1b-1g, one section: usbStartRows, with
// the machine idle when `state` is Idle), then prep(claim, path, install) for steps 2-3, whose
// install runs m.admitUsb(claim, {id, digest, size}, recordPath, idleNow(), a, spec). The claim is
// SlotClaim::adopt(m, claimId); its destructor sets it done on every exit but an install (which
// converts it to the job's). Nothing of the record is read before the rows (K10): the digest is
// hashed before the section, which only compares bytes. The token (design 1) is formatted from
// m.bootId(), read after the rows, and the seq the rows (Replay) or the install (Admitted) reported.
template <class Prep, class IdleNow>
JobStartResult jobStart(JobRec::Machine& m, const char* value, size_t len, const JobRec::SlotWho& who, ::State state,
                        Prep&& prep, IdleNow&& idleNow) {
    JobStartResult res {};  // token "" on every return that does not set it
    JobStartArgs   args;
    if (!parseJobStart(value, len, args)) {
        res.err   = Error::InvalidValue;
        res.text  = nullptr;
        res.row   = JobRec::UsbRow::Malformed;
        res.prep  = StartPrep::Outcome::Busy;
        res.admit = JobRec::AdmitResult::NoSlot;
        return res;
    }
    uint8_t digest[8];
    pathDigest(args.path, args.path_len, digest);
    uint32_t             claimId   = 0;
    uint32_t             replaySeq = 0;
    const JobRec::UsbRow row       = m.usbStartRows(JobRec::UsbStartQuery { args.boot_id, args.seq, args.client_job_id, digest }, who,
                                                    state == ::State::Idle, claimId, &replaySeq);
    res.row = row;
    if (row != JobRec::UsbRow::Claimed) {
        res.err   = rowError(row);
        res.text  = row == JobRec::UsbRow::Busy ? busyText(state) : nullptr;
        res.prep  = StartPrep::Outcome::Busy;
        res.admit = JobRec::AdmitResult::NoSlot;
        if (row == JobRec::UsbRow::Replay) {
            JobRec::formatToken(res.token, m.bootId(), replaySeq);  // 1d: the stored line's own token
        }
        return res;
    }
    const JobRec::SlotClaim claim    = JobRec::SlotClaim::adopt(m, claimId);
    JobRec::AdmitResult     admit    = JobRec::AdmitResult::NoSlot;
    JobRec::Admission       admitted {};
    auto install = [&](const JobRec::LaunchSpec& spec, const char* recordPath, uint32_t size) -> bool {
        admit = m.admitUsb(claim, JobRec::UsbStart { args.client_job_id, digest, size }, recordPath, idleNow(), admitted, spec);
        return admit == JobRec::AdmitResult::Admitted;
    };
    const StartPrep::Outcome o = prep(claim, args.path, install);
    res.err                    = StartPrep::lineError(o);
    res.text                   = StartPrep::lineText(o);
    res.prep                   = o;
    res.admit                  = admit;
    if (o == StartPrep::Outcome::Installed && admit == JobRec::AdmitResult::Admitted) {
        JobRec::formatToken(res.token, m.bootId(), admitted.seq);  // the new admission's token
    }
    return res;
}

}  // namespace UsbJobRules
