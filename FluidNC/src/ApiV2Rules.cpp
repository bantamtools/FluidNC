// Copyright (c) 2026 Bantam Tools
// Use of this source code is governed by a GPLv3 license (see LICENSE).

#include "ApiV2Rules.h"

#include "SHA256Hex.h"
#include "FileStreamRules.h"    // isReservedScratchName: ".part" names are firmware scratch
#include "UploadMemoryRules.h"  //  R3.6

#include <algorithm>
#include <cstdio>
#include <cstring>

namespace ApiV2Rules {

namespace {

int hexLower(char c) {
    if (c >= '0' && c <= '9') {
        return c - '0';
    }
    if (c >= 'a' && c <= 'f') {
        return c - 'a' + 10;
    }
    return -1;
}

int hexAny(char c) {
    int v = hexLower(c);
    if (v >= 0) {
        return v;
    }
    if (c >= 'A' && c <= 'F') {
        return c - 'A' + 10;
    }
    return -1;
}

bool isDigit(char c) {
    return c >= '0' && c <= '9';
}

char lowerAscii(char c) {
    return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
}

bool isMutation(Route r) {
    return r == Route::Files || r == Route::Jobs || r == Route::JobCancel || r == Route::JobPause || r == Route::JobResume;
}

}  // namespace

// ---------------------------------------------------------------- error table

ErrorInfo errorInfo(Code c, Route r) {
    switch (c) {
        case Code::Ok:
            return { nullptr, 200, 0 };
        case Code::BadRequest:
            return { "bad_request", 400, 422 };
        case Code::MethodNotAllowed:
            return { "method_not_allowed", 405, 422 };
        case Code::ApiDisabled:
            return { "api_disabled", 403, 421 };
        case Code::Busy:
            return { "busy", 409, r == Route::Files ? 434 : 444 };
        case Code::Alarm:
            return { "alarm", 409, 445 };
        case Code::IdConflict:
            return { "id_conflict", 409, 447 };
        case Code::UploadMismatch:
            return { "upload_mismatch", 422, 431 };
        case Code::NoSpace:
            return { "no_space", 413, 436 };
        case Code::NotCurrent:
            return { "not_current", 409, 461 };
        case Code::NotOwner:
            return { "not_owner", 409, 462 };
        case Code::OperatorActionRequired:
            return { "operator_action_required", 409, 463 };
        case Code::UnknownJob:
            return { "unknown_job", 404, 443 };
        case Code::StartFailed:
            return { "start_failed", 500, 423 };
        case Code::HistoryUnavailable:
            if (r == Route::Job || r == Route::Jobs || r == Route::JobCancel || r == Route::JobPause || r == Route::JobResume) {
                return { "history_unavailable", 409, 450 };
            }
            break;  // a route that never answers it: the out-of-enum row
        case Code::LowMemory:
            if (r == Route::Files) {
                return { "low_memory", 503, 438 };
            }
            break;  // only an upload is refused for memory
        case Code::Unavailable:
            if (r == Route::Files || r == Route::Jobs || r == Route::JobCancel || r == Route::JobPause ||
                r == Route::JobResume) {
                return { "unavailable", 503, 423 };
            }
            break;  // PD3: only the mutating routes answer it
    }
    return { nullptr, 500, 423 };
}

uint32_t retryAfterSeconds(Code c) {
    if (c == Code::Unavailable) {
        return 1;  // PD3
    }
    return c == Code::LowMemory ? UploadMemoryRules::kRetryAfterS : 0;
}

// ---------------------------------------------------------------- routes and methods

Route routeFor(const char* uri) {
    if (uri == nullptr) {
        return Route::Unknown;
    }
    struct Entry {
        const char* uri;
        Route       route;
    };
    static const Entry table[] = {
        { "/api/v2/info", Route::Info },
        { "/api/v2/files", Route::Files },
        { "/api/v2/jobs", Route::Jobs },
        { "/api/v2/job", Route::Job },
        { "/api/v2/job/cancel", Route::JobCancel },
        { "/api/v2/job/pause", Route::JobPause },
        { "/api/v2/job/resume", Route::JobResume },
    };
    for (const Entry& e : table) {
        if (strcmp(uri, e.uri) == 0) {
            return e.route;
        }
    }
    return Route::Unknown;
}

Method methodFromName(const char* name) {
    if (name == nullptr) {
        return Method::Other;
    }
    if (strcmp(name, "GET") == 0) {
        return Method::Get;
    }
    if (strcmp(name, "HEAD") == 0) {
        return Method::Head;
    }
    if (strcmp(name, "POST") == 0) {
        return Method::Post;
    }
    return Method::Other;
}

MethodDecision decideMethod(Route r, Method m) {
    if (r == Route::Info || r == Route::Job) {
        return { m == Method::Get || m == Method::Head, "GET, HEAD" };
    }
    if (isMutation(r)) {
        return { m == Method::Post, "POST" };
    }
    return { false, nullptr };
}

// ---------------------------------------------------------------- header gate

namespace {

// Content-Type is application/json: optional leading whitespace, the media
// type case-insensitively, then end, whitespace or ';' (parameters).
bool isJsonContentType(const char* ct) {
    if (ct == nullptr) {
        return false;
    }
    while (*ct == ' ' || *ct == '\t') {
        ++ct;
    }
    static const char want[] = "application/json";
    for (size_t i = 0; i < sizeof(want) - 1; ++i) {
        if (lowerAscii(ct[i]) != want[i]) {
            return false;
        }
    }
    ct += sizeof(want) - 1;
    while (*ct == ' ' || *ct == '\t') {
        ++ct;
    }
    return *ct == '\0' || *ct == ';';
}

}  // namespace

bool apiHeaderOk(const char* x_bantam_api) {
    return x_bantam_api != nullptr && strcmp(x_bantam_api, "2") == 0;
}

bool mutationHeadersOk(Route r, const char* x_bantam_api, const char* content_type) {
    if (r == Route::Info || r == Route::Job) {
        return true;
    }
    if (!isMutation(r)) {
        return false;
    }
    if (!apiHeaderOk(x_bantam_api)) {
        return false;
    }
    if (r == Route::Files) {
        return true;
    }
    return isJsonContentType(content_type);
}

// ---------------------------------------------------------------- grammars

bool validBareName(const char* s) {
    if (s == nullptr) {
        return false;
    }
    size_t n = 0;
    for (; s[n] != '\0'; ++n) {
        if (n >= 64) {
            return false;
        }
        char c = s[n];
        bool ok = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || isDigit(c) || c == '.' || c == '_' || c == '-';
        if (!ok) {
            return false;
        }
    }
    return n >= 1;
}

bool parseSha256Lower(const char* s, uint8_t out[32]) {
    if (s == nullptr) {
        return false;
    }
    uint8_t tmp[32];
    for (int i = 0; i < 32; ++i) {
        int hi = hexLower(s[2 * i]);
        if (hi < 0) {
            return false;
        }
        int lo = hexLower(s[2 * i + 1]);
        if (lo < 0) {
            return false;
        }
        tmp[i] = static_cast<uint8_t>(hi << 4 | lo);
    }
    if (s[64] != '\0') {
        return false;
    }
    memcpy(out, tmp, 32);
    return true;
}

bool parseUuid(const char* s, uint8_t out[16]) {
    if (s == nullptr) {
        return false;
    }
    uint8_t tmp[16];
    size_t  pos = 0;
    int     b   = 0;
    for (; pos < 36; ++pos) {
        if (pos == 8 || pos == 13 || pos == 18 || pos == 23) {
            if (s[pos] != '-') {
                return false;
            }
            continue;
        }
        int hi = hexAny(s[pos]);
        if (hi < 0) {
            return false;
        }
        ++pos;
        int lo = hexAny(s[pos]);
        if (lo < 0) {
            return false;
        }
        tmp[b++] = static_cast<uint8_t>(hi << 4 | lo);
    }
    if (s[36] != '\0' || b != 16) {
        return false;
    }
    memcpy(out, tmp, 16);
    return true;
}

bool parseToken(const char* s, uint64_t& boot_id, uint32_t& seq) {
    if (s == nullptr) {
        return false;
    }
    uint64_t boot = 0;
    for (int i = 0; i < 16; ++i) {
        int h = hexLower(s[i]);
        if (h < 0) {
            return false;
        }
        boot = boot << 4 | static_cast<uint64_t>(h);
    }
    if (s[16] != '-') {
        return false;
    }
    const char* d = s + 17;
    if (!isDigit(d[0]) || d[0] == '0') {
        return false;
    }
    // Final review, M: the whole uint32 seq, as formatToken writes it (JobRec::kTokenMaxLen).
    uint64_t v = 0;
    size_t   n = 0;
    for (; isDigit(d[n]); ++n) {
        if (17 + n >= JobRec::kTokenMaxLen) {
            return false;  // an eleventh digit
        }
        v = v * 10 + static_cast<uint64_t>(d[n] - '0');
    }
    if (d[n] != '\0' || v > UINT32_MAX) {
        return false;
    }
    boot_id = boot;
    seq     = static_cast<uint32_t>(v);
    return true;
}

bool parseSizeDecimal(const char* s, uint32_t& out) {
    if (s == nullptr || !isDigit(s[0])) {
        return false;
    }
    if (s[0] == '0') {
        if (s[1] != '\0') {
            return false;
        }
        out = 0;
        return true;
    }
    uint64_t v = 0;
    size_t   n = 0;
    for (; isDigit(s[n]); ++n) {
        if (n >= 10) {
            return false;
        }
        v = v * 10 + static_cast<uint64_t>(s[n] - '0');
    }
    if (s[n] != '\0' || v > UINT32_MAX) {
        return false;
    }
    out = static_cast<uint32_t>(v);
    return true;
}

// ---------------------------------------------------------------- flat JSON

namespace {

constexpr size_t   kMaxBody    = 512;
constexpr int      kMaxMembers = 8;
constexpr uint64_t kMaxNumber  = (1ULL << 53) - 1;

struct Scanner {
    const char* p;
    const char* end;

    bool atEnd() const { return p >= end; }
    char peek() const { return atEnd() ? '\0' : *p; }
    void skipWs() {
        while (!atEnd() && (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')) {
            ++p;
        }
    }
    bool consume(char c) {
        if (!atEnd() && *p == c) {
            ++p;
            return true;
        }
        return false;
    }

    // A string at *p (the opening quote), decoded into out[0..cap-1] with a
    // NUL; fails when the decoded length reaches cap.
    bool string(char* out, size_t cap) {
        if (!consume('"')) {
            return false;
        }
        size_t n = 0;
        while (true) {
            if (atEnd()) {
                return false;
            }
            char c = *p++;
            if (c == '"') {
                break;
            }
            if (c == '\\') {
                if (atEnd()) {
                    return false;
                }
                char e = *p++;
                switch (e) {
                    case '"':
                    case '\\':
                    case '/':
                        c = e;
                        break;
                    case 'b':
                        c = '\b';
                        break;
                    case 'f':
                        c = '\f';
                        break;
                    case 'n':
                        c = '\n';
                        break;
                    case 'r':
                        c = '\r';
                        break;
                    case 't':
                        c = '\t';
                        break;
                    case 'u': {
                        if (end - p < 4) {
                            return false;
                        }
                        uint32_t cp = 0;
                        for (int i = 0; i < 4; ++i) {
                            int h = hexAny(p[i]);
                            if (h < 0) {
                                return false;
                            }
                            cp = cp << 4 | static_cast<uint32_t>(h);
                        }
                        p += 4;
                        if (cp < 0x20 || cp > 0x7E) {
                            return false;
                        }
                        c = static_cast<char>(cp);
                        break;
                    }
                    default:
                        return false;
                }
            } else {
                unsigned char u = static_cast<unsigned char>(c);
                if (u < 0x20 || u > 0x7E) {
                    return false;  // raw control, DEL or non-ASCII byte
                }
            }
            if (n + 1 >= cap) {
                return false;
            }
            out[n++] = c;
        }
        out[n] = '\0';
        return true;
    }

    // 0|[1-9][0-9]* below 2^53, and the next byte may not continue a number.
    bool number(uint64_t& out) {
        if (atEnd() || !isDigit(*p)) {
            return false;
        }
        uint64_t v = 0;
        if (*p == '0') {
            ++p;
        } else {
            while (!atEnd() && isDigit(*p)) {
                v = v * 10 + static_cast<uint64_t>(*p - '0');
                if (v > kMaxNumber) {
                    return false;
                }
                ++p;
            }
        }
        char next = peek();
        if (isDigit(next) || next == '.' || next == 'e' || next == 'E' || next == 'x' || next == 'X') {
            return false;
        }
        out = v;
        return true;
    }
};

}  // namespace

bool parseFlatJson(const char* body, size_t len, FlatJson& out) {
    if (body == nullptr || len == 0 || len > kMaxBody) {
        return false;
    }
    out.n = 0;
    Scanner s { body, body + len };
    s.skipWs();
    if (!s.consume('{')) {
        return false;
    }
    s.skipWs();
    if (!s.consume('}')) {
        while (true) {
            if (out.n >= kMaxMembers) {
                return false;
            }
            JsonField& f = out.f[out.n];
            s.skipWs();
            if (!s.string(f.key, sizeof(f.key)) || f.key[0] == '\0') {
                return false;
            }
            for (int i = 0; i < out.n; ++i) {
                if (strcmp(out.f[i].key, f.key) == 0) {
                    return false;  // duplicate key
                }
            }
            s.skipWs();
            if (!s.consume(':')) {
                return false;
            }
            s.skipWs();
            if (s.peek() == '"') {
                if (!s.string(f.str, sizeof(f.str))) {
                    return false;
                }
                f.num    = 0;
                f.is_num = false;
            } else {
                if (!s.number(f.num)) {
                    return false;  // nested value, literal, sign or bad number
                }
                f.str[0] = '\0';
                f.is_num = true;
            }
            ++out.n;
            s.skipWs();
            if (s.consume(',')) {
                continue;
            }
            if (s.consume('}')) {
                break;
            }
            return false;
        }
    }
    s.skipWs();
    return s.atEnd();
}

const JsonField* field(const FlatJson& j, const char* key) {
    if (key == nullptr) {
        return nullptr;
    }
    for (int i = 0; i < j.n && i < kMaxMembers; ++i) {
        if (strcmp(j.f[i].key, key) == 0) {
            return &j.f[i];
        }
    }
    return nullptr;
}

const char* fieldStr(const FlatJson& j, const char* key) {
    const JsonField* f = field(j, key);
    return (f != nullptr && !f->is_num) ? f->str : nullptr;
}

bool fieldU32(const FlatJson& j, const char* key, uint32_t& out) {
    const JsonField* f = field(j, key);
    if (f == nullptr || !f->is_num || f->num > UINT32_MAX) {
        return false;
    }
    out = static_cast<uint32_t>(f->num);
    return true;
}

// ============================================================ decisions (T7)

namespace {

char* copyBounded(char* dst, size_t cap, const char* src) {
    size_t n = strlen(src);
    if (n >= cap) {
        n = cap - 1;
    }
    memcpy(dst, src, n);
    dst[n] = '\0';
    return dst;
}

bool equalsIgnoreCase(const char* a, const char* b) {
    for (; *a != '\0' && *b != '\0'; ++a, ++b) {
        if (lowerAscii(*a) != lowerAscii(*b)) {
            return false;
        }
    }
    return *a == *b;
}

void formatUuidLower(const uint8_t u[16], char out[37]) {
    static const char kHex[] = "0123456789abcdef";
    size_t            o      = 0;
    for (int i = 0; i < 16; ++i) {
        if (i == 4 || i == 6 || i == 8 || i == 10) {
            out[o++] = '-';
        }
        out[o++] = kHex[u[i] >> 4];
        out[o++] = kHex[u[i] & 0xf];
    }
    out[o] = '\0';
}

StartDecision reply(Code c, JobRef j = JobRef::Omit) {
    return { StartAction::Reply, c, j };
}

ControlDecision controlReply(Code c, Route r, JobRef j = JobRef::Omit) {
    return { ControlAction::Reply, c, errorInfo(c, r).http, j };
}

Route controlRoute(Control c) {
    switch (c) {
        case Control::Cancel:
            return Route::JobCancel;
        case Control::Pause:
            return Route::JobPause;
        default:
            return Route::JobResume;
    }
}

}  // namespace

bool validTargetName(const char* s) {
    if (!validBareName(s)) {
        return false;
    }
    // FatFs drops trailing dots and spaces, so such a name is an alias of
    // another file ("x.nc." is "x.nc"; "." and ".." name nothing), and the
    // cache, which keys on the name as sent, would miss its invalidation
    // (fsmut::sdForm normalises the alias away). Task 30 review A.
    const char last = s[strlen(s) - 1];
    if (last == '.' || last == ' ') {
        return false;
    }
    // ".part" names are firmware scratch (Task 6 fix round 1).
    return !FileStreamRules::isReservedScratchName(s);
}

// ---------------------------------------------------------------- start

bool startBodyValid(const FlatJson& j, StartBody& out) {
    const char* id   = fieldStr(j, "client_job_id");
    const char* path = fieldStr(j, "path");
    const char* sha  = fieldStr(j, "sha256");
    uint8_t     uuid[16];
    if (id == nullptr || !parseUuid(id, uuid)) {
        return false;
    }
    // The nil UUID is never recorded in the seen-ID set, so a replay of it could not be
    // deduplicated: it is an invalid client_job_id for a start.
    bool nil = true;
    for (uint8_t b : uuid) {
        nil = nil && b == 0;
    }
    if (nil) {
        return false;
    }
    if (path == nullptr || !validTargetName(path)) {
        return false;
    }
    if (!fieldU32(j, "size", out.size)) {
        return false;
    }
    if (sha == nullptr || !parseSha256Lower(sha, out.sha256)) {
        return false;
    }
    formatUuidLower(uuid, out.client_job_id);
    copyBounded(out.path, sizeof(out.path), path);
    return true;
}

StartDecision decideStart(const StartSnapshot& s) {
    // The api_disabled gate.
    if (!s.api_enabled) {
        return reply(Code::ApiDisabled);
    }
    // The bad-request gate, ahead of every id row.
    if (!s.headers_ok || !s.body_ok) {
        return reply(Code::BadRequest);
    }
    // Row 1 (spec 4.3): a client_job_id with a full ring record is answered
    // before any machine check, so a retry after a lost ack, another client's
    // job or a reboot never starts a second plot (M55).
    if (s.id_known) {
        if (s.id_same_sha) {
            return { StartAction::Replay, Code::Ok, JobRef::Named };
        }
        return reply(Code::IdConflict);
    }
    // Row 2: the record was evicted but the seen-ID set remembers the id.
    if (s.seen == JobRec::Seen::SameDigest) {
        return reply(Code::HistoryUnavailable);
    }
    // Another digest, or the ID a USB job used (ruling 7: an API digest and a USB one are never
    // compared): another job's ID.
    if (s.seen == JobRec::Seen::OtherDigest || s.seen == JobRec::Seen::OtherOrigin) {
        return reply(Code::IdConflict);
    }
    // Row 4: an unknown id with a saturated set may be an evicted one, unless
    // an exact cache entry no admitted start has used proves the start new
    // (Amendment D12). Inside a blind period the proof is not used, and the id
    // cannot be called never-seen, so this stays ahead of the 503.
    // The D12 addendum adds upload age: the entry must have been inserted after
    // every forgotten ID was admitted (cache_fresh).
    if (s.ids_saturated && (s.detect_blind || !s.cache_hit || !s.file_size_matches || !s.cache_unused || !s.cache_fresh)) {
        return reply(Code::HistoryUnavailable);
    }
    // Spec 6.2: no cache proof inside a blind period; the id has never been seen.
    if (s.detect_blind) {
        return reply(Code::Unavailable);
    }
    // Row 4: a missing or differing cache entry does not prove the id never ran
    // (R2-N2), so it is history_unavailable.
    if (!s.cache_hit || !s.file_size_matches) {
        return reply(Code::HistoryUnavailable);
    }
    // Row 3 proceeds to the machine checks.
    if (s.slot_busy) {
        return reply(Code::Busy, JobRef::Current);
    }
    // Unlock rule (ledger M50; lead decision H1, follow-up 15; kept by owner
    // decision, audit 2026-12-13 finding ): an API-cancel Alarm is cleared
    // by the next API start, which then homes. The unlock is deferred to the
    // returned action, which runs it on the protocol task (ApiV2::handleJobs).
    bool unlock = false;
    if (s.machine == MachineState::Alarm && s.last_is_api_cancel_with_unlock_alarm) {
        unlock = true;
    }
    if (s.machine == MachineState::Alarm && !unlock) {
        return reply(Code::Alarm);
    }
    // Jog, bare $H, a hold, with no record.
    if (s.machine == MachineState::Other) {
        return reply(Code::Busy, JobRef::Null);
    }
    return { unlock ? StartAction::UnlockThenAccept : StartAction::ProceedToAccept, Code::Ok, JobRef::Omit };
}

bool startProofBlind(bool blind_before, uint32_t gen_at_lookup, bool blind_after, uint32_t gen_after) {
    return blind_before || blind_after || gen_after != gen_at_lookup;
}

LookupAction decideJobLookup(bool found, JobRec::Seen seen, bool ids_saturated) {
    if (found) {
        return LookupAction::Found;
    }
    return (seen != JobRec::Seen::Unknown || ids_saturated) ? LookupAction::HistoryUnavailable : LookupAction::UnknownJob;
}

JobQuery decideJobQuery(int tokenCount, int idCount) {
    if (tokenCount > 0 && idCount > 0) {
        return JobQuery::Both;
    }
    if (tokenCount > 0) {
        return tokenCount > 1 ? JobQuery::TokenRepeated : JobQuery::ByToken;
    }
    if (idCount > 0) {
        return idCount > 1 ? JobQuery::IdRepeated : JobQuery::ById;
    }
    return JobQuery::Current;
}

TokenLookup decideTokenLookup(bool parsed, JobRec::SeqFind f) {
    if (!parsed) {
        return { Code::BadRequest, kDetailNotAToken };
    }
    switch (f) {
        case JobRec::SeqFind::Found:
            return { Code::Ok, nullptr };
        case JobRec::SeqFind::OtherBoot:
            return { Code::UnknownJob, kDetailEarlierBoot };
        case JobRec::SeqFind::NotIssued:
            return { Code::UnknownJob, kDetailUnknownToken };
        case JobRec::SeqFind::Evicted:
            break;
    }
    return { Code::HistoryUnavailable, kDetailHistoryUnavailable };
}

bool wholeQueryArg(const char* s, size_t len) {
    return s != nullptr && strnlen(s, len + 1) == len;
}

TokenLookup lookupJobByToken(const JobRec::Machine& m, const char* token, size_t len, JobRec::Record& out) {
    uint64_t   boot   = 0;
    uint32_t   seq    = 0;
    const bool parsed = wholeQueryArg(token, len) && parseToken(token, boot, seq);
    return decideTokenLookup(parsed, parsed ? m.findBySeq(boot, seq, out) : JobRec::SeqFind::NotIssued);
}

bool snapshotStartRecord(const JobRec::Machine& m, JobRec::Record& out, bool& unlock_eligible) {
    bool       armed = false;
    const bool have  = m.current(out, armed);  // the record and the arming in one critical section
    unlock_eligible  = have && armed && unlockEligible(out);
    return have;
}

bool unlockEligible(const JobRec::Record& r) {
    return static_cast<JobRec::Origin>(r.origin) == JobRec::Origin::Api &&
           static_cast<JobRec::State>(r.state) == JobRec::State::Cancelled &&
           static_cast<JobRec::CancelOrigin>(r.cancel_origin) == JobRec::CancelOrigin::Api &&
           (r.alarm == JobRec::kAlarmAbortCycle || r.alarm == JobRec::kAlarmHomingFailReset);
}

// ---------------------------------------------------------------- upload

namespace {

// "name", "/name" or "/sd/name" -> "name"; anything with a further '/' -> nullptr.
// The mount is matched in any case (Task 30 ruling 3), as FsMutate's sdForm and
// JobRecord's onSdCard do: "/SD/name" is a write to the card.
const char* bareFromSdPath(const char* p) {
    if (p == nullptr) {
        return nullptr;
    }
    if (p[0] == '/' && lowerAscii(p[1]) == 's' && lowerAscii(p[2]) == 'd' && p[3] == '/') {
        p += 4;
    } else if (p[0] == '/') {
        p += 1;
    }
    return strchr(p, '/') == nullptr ? p : nullptr;
}

}  // namespace

// RAII hold of the cache's lock; a null lock or null member means no lock (host).
class UploadCache::Guard {
public:
    explicit Guard(const UploadCache& c) : _l(c._lock) {
        if (_l != nullptr && _l->enter != nullptr) {
            _l->enter();
        }
    }
    ~Guard() {
        if (_l != nullptr && _l->exit != nullptr) {
            _l->exit();
        }
    }
    Guard(const Guard&)            = delete;
    Guard& operator=(const Guard&) = delete;

private:
    const Lock* _l;
};

void UploadCache::insert(const char* path, uint32_t size, const uint8_t sha[32], uint32_t epoch, uint32_t newest_seq_at_insert) {
    if (!validTargetName(path) || sha == nullptr) {
        return;
    }
    Guard  g(*this);
    Entry* slot = nullptr;
    for (auto& e : _e) {
        // Replacement matches the name only and deliberately ignores epoch, so
        // a card swap cannot leave two entries for one FAT name.
        if (e.seq != 0 && equalsIgnoreCase(e.path, path)) {
            slot = &e;  // the same file on FAT: the new bytes replace the old
            break;
        }
    }
    if (slot == nullptr) {
        for (auto& e : _e) {
            if (slot == nullptr || e.seq < slot->seq) {
                slot = &e;  // an empty slot (seq 0) or the oldest
            }
        }
    }
    copyBounded(slot->path, sizeof(slot->path), path);
    slot->size = size;
    memcpy(slot->sha256, sha, 32);
    slot->epoch = epoch;
    slot->seq   = ++_seq;
    slot->used  = false;  // a new verified upload: no start has used it (Amendment D12)
    slot->newest_seq_at_insert = newest_seq_at_insert;
}

bool UploadCache::lookup(const char* path, uint32_t size, const uint8_t sha[32], uint32_t epoch, uint32_t* cached_size,
                         bool* used_out, uint32_t* newest_seq_out) const {
    if (path == nullptr || sha == nullptr) {
        return false;
    }
    Guard     g(*this);
    const int i = exact(path, size, sha, epoch);
    if (i < 0) {
        return false;
    }
    if (cached_size != nullptr) {
        *cached_size = _e[i].size;
    }
    if (used_out != nullptr) {
        *used_out = _e[i].used;
    }
    if (newest_seq_out != nullptr) {
        *newest_seq_out = _e[i].newest_seq_at_insert;
    }
    return true;
}

void UploadCache::invalidate(const char* path) {
    const char* bare = bareFromSdPath(path);  // the one place a writer's path is normalised
    if (bare == nullptr) {
        return;
    }
    Guard g(*this);
    drop(bare);
}

void UploadCache::clear() {
    Guard g(*this);
    drop(nullptr);
}

void UploadCache::drop(const char* bare) {
    for (auto& e : _e) {
        if (e.seq != 0 && (bare == nullptr || equalsIgnoreCase(e.path, bare))) {
            e = Entry {};
        }
    }
    // After the entries are gone (spec 8.3): a start that read the epoch before this either
    // found the entry and now sees the epoch moved, or reads it after and misses. Reported
    // whether or not an entry matched, since a start may be about to look the name up.
    if (_invalidated != nullptr) {
        _invalidated();
    }
}

void applySdWrite(UploadCache& c, const char* a, const char* b, bool recursive) {
    if (recursive || a == nullptr || a[0] == '\0') {  // an empty path fails closed, as in JobRecord
        c.clear();
        return;
    }
    c.invalidate(a);
    if (b != nullptr) {
        c.invalidate(b);
    }
}

// Amendment D12. The exact-match rule of lookup; the caller holds the guard.
int UploadCache::exact(const char* path, uint32_t size, const uint8_t sha[32], uint32_t epoch) const {
    for (int i = 0; i < kEntries; ++i) {
        const Entry& e = _e[i];
        if (e.seq != 0 && e.epoch == epoch && strcmp(e.path, path) == 0 && e.size == size && memcmp(e.sha256, sha, 32) == 0) {
            return i;
        }
    }
    return -1;
}

bool UploadCache::claim(const char* path, uint32_t size, const uint8_t sha[32], uint32_t epoch) {
    if (path == nullptr || sha == nullptr) {
        return false;
    }
    Guard     g(*this);
    const int i = exact(path, size, sha, epoch);
    if (i < 0 || _e[i].used) {
        return false;
    }
    _e[i].used = true;
    return true;
}

void UploadCache::unclaim(const char* path, uint32_t size, const uint8_t sha[32], uint32_t epoch) noexcept {
    if (path == nullptr || sha == nullptr) {
        return;
    }
    Guard     g(*this);
    const int i = exact(path, size, sha, epoch);
    if (i >= 0) {
        _e[i].used = false;
    }
}

StartClaim claimStartProof(UploadCache& c, const StartBody& b, uint32_t media_gen, bool ids_saturated) {
    const bool claimed = c.claim(b.path, b.size, b.sha256, media_gen);
    // Not saturated: the flag is not consulted (row 3 as first written), so a
    // failed claim is no refusal; a dropped entry is caught at apiAccept by
    // the mutation epoch its invalidation moved. `ids_saturated` is the
    // snapshot's: a USB install on the protocol task may saturate the set
    // since. That is safe: unsaturated and Unknown at the snapshot proved the
    // id never admitted this power-on (the used flag and freshness only stand
    // in for memory lost after saturation), and apiAccept's locked id
    // re-check refuses an install of the id since
    // (UsbStart.saturationBetweenTheApiSnapshotAndTheClaimIsHarmless).
    return { ids_saturated && !claimed, claimed };
}

void fillStartCacheProof(StartSnapshot& s, const UploadCache& c, const StartBody& b, uint32_t media_gen, uint32_t forgotten_through,
                         const StartProofSources& src) {
    const bool blind_before = src.blind();
    uint32_t   cached       = 0;
    bool       used         = true;
    uint32_t   newest_seq   = 0;
    s.cache_hit             = c.lookup(b.path, b.size, b.sha256, media_gen, &cached, &used, &newest_seq);
    s.cache_unused          = s.cache_hit && !used;
    s.cache_fresh           = s.cache_hit && newest_seq >= forgotten_through;
    s.file_size_matches     = s.cache_hit && src.file_size_is(b.path, cached);
    // Spec 6.2 (PR3 review): the poller may process a card change or a blind
    // period between the media_gen read and here. Re-read both after the
    // lookup and the stat; any change makes the snapshot blind, so the proof
    // is not used (503 for an unknown id, row 4 once saturated).
    // Two named reads in a fixed order (blind, then the generation): as call
    // arguments their order would be unspecified.
    const bool     blind_after = src.blind();
    const uint32_t gen_after   = src.media_gen();
    s.detect_blind             = startProofBlind(blind_before, media_gen, blind_after, gen_after);
}

void releaseStartProof(UploadCache& c, const StartBody& b, uint32_t media_gen, const StartClaim& claim) noexcept {
    if (claim.claimed) {  // never a flag an earlier admitted start set
        c.unclaim(b.path, b.size, b.sha256, media_gen);
    }
}

StartClaim StartClaimGuard::take(bool ids_saturated) noexcept {
    _claim = claimStartProof(*_c, *_b, _gen, ids_saturated);
    _armed = _claim.claimed;
    return _claim;
}

void StartClaimGuard::release() noexcept {
    if (_armed) {
        _armed = false;
        releaseStartProof(*_c, *_b, _gen, _claim);
    }
}

JobRec::AcceptResult apiAcceptClaimed(const JobRec::SlotClaim& slot, StartClaimGuard& g, JobRec::Machine& m,
                                      const JobRec::ApiStart& start, const JobRec::LaunchSpec& launch, bool machine_idle,
                                      JobRec::Admission& out, JobRec::Record* snapshot) {
    // JobRec's critical section is entered and left inside apiAccept, and the
    // cache's inside claim/unclaim: the two never nest.
    const JobRec::AcceptResult r = m.apiAccept(slot, start, launch, machine_idle, out, snapshot);
    if (r == JobRec::AcceptResult::Accepted) {
        g.disarm();
    } else {
        g.release();
    }
    return r;
}

int UploadCache::size() const {
    Guard g(*this);
    int n = 0;
    for (const auto& e : _e) {
        n += e.seq != 0 ? 1 : 0;
    }
    return n;
}

bool uploadQueryValid(const char* path, const char* size, const char* sha256, UploadQuery& out) {
    if (!validTargetName(path) || !parseSizeDecimal(size, out.size) || !parseSha256Lower(sha256, out.sha256)) {
        return false;
    }
    copyBounded(out.path, sizeof(out.path), path);
    return true;
}

Code decideUploadStart(const UploadSnapshot& s) {
    if (!s.api_enabled) {
        return Code::ApiDisabled;
    }
    if (!s.headers_ok || !s.query_ok) {
        return Code::BadRequest;
    }
    // 4.8.2 as written: busy whenever the machine is not Idle, including any
    // Alarm an API cancel leaves. H1 (2026-09-25, HW85): after a cancel from
    // homing ALARM:6 does not latch, and the machine is Idle again about 0.5 s
    // later without $X (a stale cycleStopEvent, Stepper.cpp:207-218, reaches
    // protocol_do_cycle_stop's Alarm case, Protocol.cpp:1326-1347), so the
    // refused window is that transient. After a cancel from running it is the
    // same (HW85 2026-09-29; HandWriter 2026-12-13: ALARM:3, then Idle about
    // 0.5 s later), and a cancel from a settled hold raises no alarm at all
    // (PROTOCOL.md 2.5, 3.8). Open question Q-D3-1 (lead
    // and d4); pinned by ApiV2RulesTest.uploadInPostCancelAlarmIsBusy. Do not
    // widen here.
    if (s.machine != MachineState::Idle || s.slot_busy) {
        return Code::Busy;
    }
    if (static_cast<uint64_t>(s.size) > s.sd_free_bytes) {
        return Code::NoSpace;
    }
    if (UploadMemoryRules::memoryShort(s.heap_free, s.heap_largest)) {
        return Code::LowMemory;  //  R3.6: before the upload allocates anything
    }
    return Code::Ok;
}

UploadOutcome decideUploadFinish(const UploadFinish& f) {
    if (!f.writes_ok || !f.close_ok) {
        return UploadOutcome::Failed;
    }
    if (!f.size_ok || !f.digest_ok) {
        return UploadOutcome::Mismatch;
    }
    if (f.detect_blind || f.gen_now != f.gen_at_open) {
        return UploadOutcome::RetryLater;
    }
    return UploadOutcome::Created;
}

bool uploadMayCache(UploadOutcome o) {
    return o == UploadOutcome::Created;
}

bool cleanupMayDelete(uint32_t gen_at_open, uint32_t gen_now) {
    return gen_at_open == gen_now;
}

void uploadMismatchDetail(char* out, size_t n, bool size_mismatch, const uint8_t digest[32]) {
    if (n == 0) {
        return;
    }
    static const char hex[] = "0123456789abcdef";
    char              h[65];
    for (int i = 0; i < 32; ++i) {
        h[2 * i]     = hex[digest[i] >> 4];
        h[2 * i + 1] = hex[digest[i] & 0xf];
    }
    h[64] = '\0';
    snprintf(out, n, "%s mismatch; got %s", size_mismatch ? "size" : "sha256", h);
}

// ---------------------------------------------------------------- control

bool controlBodyValid(const FlatJson& j, const char*& token) {
    const char* t = fieldStr(j, "token");
    uint64_t    boot;
    uint32_t    seq;
    if (t == nullptr || !parseToken(t, boot, seq)) {
        return false;
    }
    token = t;
    return true;
}

void fillControlSnapshot(ControlSnapshot& s, bool token_found, const JobRec::Record& token_rec, bool live_exists,
                         const JobRec::Record& live) {
    s.token_found    = token_found;
    s.token_terminal = token_found && JobRec::isTerminal(static_cast<JobRec::State>(token_rec.state));
    s.live_exists    = live_exists;
    s.token_is_live  = token_found && live_exists && !s.token_terminal && strcmp(token_rec.token, live.token) == 0;
    s.live_state         = live_exists ? live.state : static_cast<int8_t>(JobRec::State::None);
    s.live_api_resumable = live_exists && live.api_resumable != 0;
}

ControlDecision decideControl(Control c, const ControlSnapshot& s) {
    const Route r = controlRoute(c);
    if (!s.api_enabled) {
        return controlReply(Code::ApiDisabled, r);
    }
    if (!s.headers_ok || !s.body_ok) {
        return controlReply(Code::BadRequest, r);
    }
    if (!s.token_found) {
        // Spec 3.2, the sequence rule: only a token issued this boot whose record left the ring is 409.
        return controlReply(s.token_find == JobRec::SeqFind::Evicted ? Code::HistoryUnavailable : Code::UnknownJob, r);
    }
    // Currency (M56). A terminal record of this boot (RAM only: nothing of an
    // earlier boot is kept): cancel is a safe retry, pause and resume
    // are not current.
    if (s.token_terminal) {
        if (c == Control::Cancel) {
            return { ControlAction::ReplyRecord, Code::Ok, 200, JobRef::Named };
        }
        return controlReply(Code::NotCurrent, r, JobRef::Named);
    }
    if (!s.token_is_live) {
        return controlReply(Code::NotCurrent, r, s.live_exists ? JobRef::Current : JobRef::Omit);
    }
    // Spec 3.1: the live record is controlled by its token whatever its origin (API, USB, menu
    // or [ESP220]); nothing answers not_owner.
    const auto st = static_cast<JobRec::State>(s.live_state);
    switch (c) {
        case Control::Cancel:
            if (st == JobRec::State::Cancelling) {
                return { ControlAction::NoOpRecord, Code::Ok, 202, JobRef::Current };  // already in progress
            }
            return { ControlAction::DoCancel, Code::Ok, 202, JobRef::Current };
        case Control::Pause:
            if (st == JobRec::State::Running) {
                return { ControlAction::DoPause, Code::Ok, 202, JobRef::Current };
            }
            if (st == JobRec::State::Paused || st == JobRec::State::AwaitingOperator) {
                return { ControlAction::NoOpRecord, Code::Ok, 200, JobRef::Current };
            }
            // accepted, homing, cancelling: no settled hold to reach (open question Q-D3-2).
            return controlReply(Code::Busy, r, JobRef::Current);
        case Control::Resume:
            if (st == JobRec::State::Paused) {
                if (s.live_api_resumable) {
                    return { ControlAction::DoResume, Code::Ok, 202, JobRef::Current };
                }
                return controlReply(Code::OperatorActionRequired, r);  // machine-button or Studio hold
            }
            if (st == JobRec::State::AwaitingOperator) {
                return controlReply(Code::OperatorActionRequired, r);  // M0: machine only (X5)
            }
            if (st == JobRec::State::Running) {
                return { ControlAction::NoOpRecord, Code::Ok, 200, JobRef::Current };
            }
            return controlReply(Code::Busy, r, JobRef::Current);  // open question Q-D3-2
    }
    return controlReply(Code::BadRequest, r);
}

void snapshotControl(const JobRec::Machine& m, const char* token, ControlSnapshot& s, JobRec::Record& token_rec,
                     JobRec::Record& live) {
    // Spec 3.2, the sequence rule: the token's boot and seq decide, as for the read
    // (lookupJobByToken). A null token (the body failed) is NotIssued; decideControl has
    // already answered 400 for it.
    uint64_t boot = 0;
    uint32_t seq  = 0;
    s.token_find  = token != nullptr && parseToken(token, boot, seq) ? m.findBySeq(boot, seq, token_rec)
                                                                     : JobRec::SeqFind::NotIssued;
    const bool have        = m.current(live);
    const bool live_exists = have && !JobRec::isTerminal(static_cast<JobRec::State>(live.state));
    // Two critical sections: the token's job can end between them (takeFinish on the protocol
    // task, onLineError on the poller). The later read wins, so a job read live in the first and
    // ended in the second is decided as ended, never as some other job's token.
    if (s.token_find == JobRec::SeqFind::Found && have && live.seq == token_rec.seq) {
        std::memcpy(&token_rec, &live, sizeof(JobRec::Record));
    }
    fillControlSnapshot(s, s.token_find == JobRec::SeqFind::Found, token_rec, live_exists, live);
}

namespace {
    IssuerCheck s_issuerCheck = nullptr;
}

void setIssuerCheck(IssuerCheck fn) {
    s_issuerCheck = fn;
}

QueuedDecision decideQueuedControl(JobRec::Machine& m, int handle) {
    QueuedDecision     d {};
    d.q = QueuedControl { false, { ControlAction::Reply, Code::Ok, 0, JobRef::Omit }, ControlEffect::None, 0, {} };
    JobRec::ControlCmd cmd;
    if (!m.takeControl(handle, cmd)) {
        return d;
    }
    d.q.taken = true;
    std::memcpy(d.q.token, cmd.token, sizeof(d.q.token));
    d.q.token[sizeof(d.q.token) - 1] = '\0';
    cmd.client_id[sizeof(cmd.client_id) - 1] = '\0';
    if (s_issuerCheck != nullptr && !s_issuerCheck(cmd.auth_gen, cmd.client_id)) {
        // The issuer was forgotten after admission (spec 4.7): drop it.
        d.q.decision = controlReply(Code::NotCurrent, controlRoute(static_cast<Control>(cmd.control)), JobRef::Omit);
        return d;
    }
    // Final review, I2: the two records are static, not about 600 bytes on the protocol
    // (loop) task's stack at whatever depth its event pump runs. Protocol task only: since
    // the third review's F1, dispatchQueuedControl runs a control (and so this) only on the
    // protocol task, and an off-task pump only defers it (JobTeardownSource pins that), so
    // there is never a second caller. Nothing here calls out, so they are dead on return:
    // snapshotControl fills them and fillControlSnapshot copies what decideControl reads.
    static JobRec::Record tok;
    static JobRec::Record live;
    tok  = JobRec::Record {};
    live = JobRec::Record {};
    ControlSnapshot s {};
    s.api_enabled = true;  // the request gates passed when the command was queued
    s.headers_ok  = true;
    s.body_ok     = true;
    snapshotControl(m, cmd.token, s, tok, live);
    d.q.decision = decideControl(static_cast<Control>(cmd.control), s);
    return d;
}

void applyQueuedDecision(JobRec::Machine& m, QueuedDecision& d) {
    QueuedControl& q = d.q;
    // The record changed between the decision and the mutation: nothing acts.
    auto notCurrent = [&q](Control c) {
        q.decision = controlReply(Code::NotCurrent, controlRoute(c), JobRef::Omit);
        q.effect   = ControlEffect::None;
    };
    switch (q.decision.action) {
        case ControlAction::DoCancel:
            switch (m.apiCancel(q.token, q.gate)) {  // J15, and J15a from accepted, for this job only; sets the gate
                case JobRec::CancelAction::ClearPendingRun:
                    q.effect = ControlEffect::ClearPendingRun;
                    break;
                case JobRec::CancelAction::Reset:
                    q.effect = ControlEffect::Reset;
                    break;
                case JobRec::CancelAction::NotCurrent:
                    notCurrent(Control::Cancel);
                    break;
                case JobRec::CancelAction::None:
                    break;
            }
            break;
        case ControlAction::DoPause:
            if (m.apiPauseRequested(q.token, q.gate)) {  // before the hold, read at J12; sets the gate
                q.effect = ControlEffect::FeedHold;
            } else {
                notCurrent(Control::Pause);
            }
            break;
        case ControlAction::DoResume:
            q.effect = ControlEffect::CycleStart;
            break;
        default:
            break;  // ineligible now (a resume into M0, an ended job): nothing happens
    }
}

ControlEffect confirmQueuedEffect(const JobRec::Machine& m, const QueuedControl& q) {
    switch (q.effect) {
        case ControlEffect::FeedHold:
            return m.confirmControlEffect(q.gate, q.token, JobRec::State::Running) ? q.effect : ControlEffect::None;
        case ControlEffect::Reset:
            // C1: a held job whose file had already closed is cancelled at once; its reset still
            // ends the Hold. The gate (set by this cancel, cleared only by onReset) and the live
            // token keep it to this job.
            return (m.confirmControlEffect(q.gate, q.token, JobRec::State::Cancelling) ||
                    m.confirmControlEffect(q.gate, q.token, JobRec::State::Cancelled))
                       ? q.effect
                       : ControlEffect::None;
        case ControlEffect::ClearPendingRun:
            return m.confirmControlEffect(q.gate, q.token, JobRec::State::Cancelled) ? q.effect : ControlEffect::None;
        case ControlEffect::CycleStart:
            // No gate (see runQueuedControl), but the record is read again: an operator may have
            // joined the hold since the decision (the latch), or the job left Paused.
            return m.confirmResume(q.token) ? q.effect : ControlEffect::None;
        default:
            return q.effect;  // None
    }
}

QueuedControl runQueuedControl(JobRec::Machine& m, int handle) {
    return runQueuedControl(m, handle, [](ControlEffect) {});
}

// ============================================================ encoding (T8)

const char* const kCommentVocabVersion = "1.0.0";

namespace {

// Every write is all-or-nothing: a write that does not fit sets overflow and
// leaves the buffer at its last complete write, NUL-terminated.
void put(Out& o, const char* p, size_t n) {
    if (o.overflow) {
        return;
    }
    if (o.cap == 0 || o.buf == nullptr || n > o.cap - 1 - o.len) {
        o.overflow = true;
        if (o.cap > 0 && o.buf != nullptr) {
            o.buf[o.len] = '\0';
        }
        return;
    }
    memcpy(o.buf + o.len, p, n);
    o.len += n;
    o.buf[o.len] = '\0';
}

void put(Out& o, const char* s) {
    put(o, s, strlen(s));
}

void putInt(Out& o, int64_t v) {
    char b[24];
    int  n = snprintf(b, sizeof(b), "%lld", static_cast<long long>(v));
    put(o, b, static_cast<size_t>(n));
}

void putU64(Out& o, uint64_t v) {
    char b[24];
    int  n = snprintf(b, sizeof(b), "%llu", static_cast<unsigned long long>(v));
    put(o, b, static_cast<size_t>(n));
}

void putNull(Out& o) {
    put(o, "null", 4);
}

// Length of s cut to at most `max` bytes without splitting a UTF-8 sequence.
size_t utf8Cut(const char* s, size_t max) {
    size_t n = strlen(s);
    if (n <= max) {
        return n;
    }
    size_t cut = max;
    while (cut > 0 && (static_cast<unsigned char>(s[cut]) & 0xC0) == 0x80) {
        --cut;
    }
    return cut;
}

// Byte count of the well-formed UTF-8 sequence at p (within n bytes), or 0.
size_t utf8Seq(const unsigned char* p, size_t n) {
    unsigned char c = p[0];
    size_t        len;
    uint32_t      cp;
    uint32_t      min;
    if (c >= 0xC2 && c <= 0xDF) {
        len = 2;
        cp  = c & 0x1F;
        min = 0x80;
    } else if ((c & 0xF0) == 0xE0) {
        len = 3;
        cp  = c & 0x0F;
        min = 0x800;
    } else if (c >= 0xF0 && c <= 0xF4) {
        len = 4;
        cp  = c & 0x07;
        min = 0x10000;
    } else {
        return 0;
    }
    if (len > n) {
        return 0;
    }
    for (size_t k = 1; k < len; ++k) {
        if ((p[k] & 0xC0) != 0x80) {
            return 0;
        }
        cp = (cp << 6) | (p[k] & 0x3F);
    }
    if (cp < min || cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) {
        return 0;
    }
    return len;
}

// A JSON string of s cut to `max` bytes (see the header for the escaping).
// `max` cuts the input at a UTF-8 boundary. With escapedMax the escaped
// output is held to `max` bytes as well: the string stops before the first
// escape, character or run byte that would cross it (an info field, so a
// string of quotes cannot double its share of the reply buffer).
void putStr(Out& o, const char* s, size_t max, bool escapedMax = false) {
    put(o, "\"", 1);
    if (s != nullptr) {
        const unsigned char* p    = reinterpret_cast<const unsigned char*>(s);
        size_t               n    = utf8Cut(s, max);
        size_t               i    = 0;
        size_t               room = escapedMax ? max : SIZE_MAX;
        while (i < n) {
            unsigned char c = p[i];
            if (c == '"' || c == '\\') {
                if (room < 2) {
                    break;
                }
                char esc[2] = { '\\', static_cast<char>(c) };
                put(o, esc, 2);
                room -= 2;
                ++i;
            } else if (c >= 0x20 && c < 0x80) {
                size_t j = i;
                while (j < n && j - i < room && p[j] >= 0x20 && p[j] < 0x80 && p[j] != '"' && p[j] != '\\') {
                    ++j;
                }
                if (j == i) {
                    break;
                }
                put(o, s + i, j - i);
                room -= j - i;
                i = j;
            } else if (size_t len = (c >= 0x80 ? utf8Seq(p + i, n - i) : 0)) {
                if (room < len) {
                    break;
                }
                put(o, s + i, len);
                room -= len;
                i += len;
            } else {
                if (room < 1) {
                    break;
                }
                put(o, "?", 1);  // control byte or invalid UTF-8
                --room;
                ++i;
            }
        }
    }
    put(o, "\"", 1);
}

void putStrOrNull(Out& o, const char* s, size_t max, bool escapedMax = false) {
    if (s == nullptr || s[0] == '\0') {
        putNull(o);
    } else {
        putStr(o, s, max, escapedMax);
    }
}

void putKey(Out& o, const char* key, bool first = false) {
    if (!first) {
        put(o, ",", 1);
    }
    put(o, "\"", 1);
    put(o, key);
    put(o, "\":", 2);
}

void putBt(Out& o, int bt) {
    char b[16];
    int  n = snprintf(b, sizeof(b), "\"BT-%d\"", bt);
    put(o, b, static_cast<size_t>(n));
}

const char* originName(int8_t o) {
    switch (static_cast<JobRec::Origin>(o)) {
        case JobRec::Origin::Api:
            return "api";
        case JobRec::Origin::Legacy:
            return "legacy";
        case JobRec::Origin::Menu:
            return "menu";
        case JobRec::Origin::Usb:
            return "usb";
    }
    return nullptr;
}

const char* cancelOriginName(int8_t c) {
    switch (static_cast<JobRec::CancelOrigin>(c)) {
        case JobRec::CancelOrigin::Api:
            return "api";
        case JobRec::CancelOrigin::Machine:
            return "machine";
        default:
            return nullptr;
    }
}

// Job error.code strings and their BT numbers (ledger 1.3).
struct JobErr {
    const char* code;
    int         bt;
};
JobErr jobErr(int8_t e) {
    switch (static_cast<JobRec::ErrCode>(e)) {
        case JobRec::ErrCode::OpenFailed:
            return { "open_failed", 455 };
        case JobRec::ErrCode::OpenFailedAfterHoming:
            return { "open_failed_after_homing", 456 };
        case JobRec::ErrCode::HomingFailed:
            return { "homing_failed", 454 };
        case JobRec::ErrCode::SdReadError:
            return { "sd_read_error", 457 };
        case JobRec::ErrCode::Alarm:
            return { "alarm", 453 };
        default:
            return { nullptr, 0 };
    }
}

// Every value with no in-range name encodes as null.
void putName(Out& o, const char* name) {
    if (name == nullptr) {
        putNull(o);
    } else {
        putStr(o, name, SIZE_MAX);
    }
}

void putIntOrNull(Out& o, int32_t v) {
    if (v == 0) {
        putNull(o);
    } else {
        putInt(o, v);
    }
}

void putHexLower(Out& o, const uint8_t* bytes, size_t n) {
    static const char digits[] = "0123456789abcdef";
    put(o, "\"", 1);
    for (size_t i = 0; i < n; ++i) {
        char h[2] = { digits[bytes[i] >> 4], digits[bytes[i] & 0x0F] };
        put(o, h, 2);
    }
    put(o, "\"", 1);
}

}  // namespace

void encodeJob(Out& o, const JobRec::Record* r) {
    if (r == nullptr) {
        putNull(o);
        return;
    }
    const JobRec::State st = static_cast<JobRec::State>(r->state);

    put(o, "{", 1);
    putKey(o, "token", true);
    putStr(o, r->token, sizeof(r->token) - 1);
    putKey(o, "client_job_id");
    // PR 7 ruling 11: any origin's; only apiAccept and admitUsb set one.
    putStrOrNull(o, r->client_job_id, sizeof(r->client_job_id) - 1);
    putKey(o, "origin");
    putName(o, originName(r->origin));
    putKey(o, "path");
    putStr(o, r->path, sizeof(r->path) - 1);
    putKey(o, "path_truncated");
    putInt(o, r->path_truncated ? 1 : 0);
    putKey(o, "size");
    putU64(o, r->size);
    putKey(o, "sha256");
    if (r->has_sha256) {
        putHexLower(o, r->sha256, 32);
    } else {
        putNull(o);
    }
    putKey(o, "state");
    putName(o, JobRec::stateName(st));
    putKey(o, "progress_permille");
    putInt(o, r->progress_permille);
    putKey(o, "line");
    putInt(o, r->line);
    putKey(o, "started_ms");
    putU64(o, r->started_ms);
    putKey(o, "ended_ms");
    if (r->ended_ms == 0) {
        putNull(o);
    } else {
        putU64(o, r->ended_ms);
    }
    putKey(o, "outcome");  // the terminal state name, else null (plan decision 11)
    putName(o, JobRec::isTerminal(st) ? JobRec::stateName(st) : nullptr);
    putKey(o, "cancel_origin");
    putName(o, cancelOriginName(r->cancel_origin));

    // error (plan decision 12): present when any error field is set.
    putKey(o, "error");
    if (r->error_code == 0 && r->alarm == 0 && r->fw_error == 0) {
        putNull(o);
    } else {
        JobErr e = jobErr(r->error_code);
        put(o, "{", 1);
        putKey(o, "code", true);
        putName(o, e.code);
        putKey(o, "bt_code");
        if (e.code != nullptr) {
            putBt(o, e.bt);
        } else if (r->fw_error != 0) {
            putBt(o, 453);  // J7 line error: plot-error, fw_error carries the status (ledger 1.1)
        } else {
            putNull(o);  // informational alarm only (J16)
        }
        putKey(o, "fw_error");
        putIntOrNull(o, r->fw_error);
        putKey(o, "alarm");
        putIntOrNull(o, r->alarm);
        putKey(o, "detail");
        putNull(o);
        put(o, "}", 1);
    }

    putKey(o, "pause");
    if (st == JobRec::State::Paused || st == JobRec::State::AwaitingOperator) {
        put(o, "{", 1);
        putKey(o, "instruction", true);
        putStrOrNull(o, r->instruction, sizeof(r->instruction) - 1);
        putKey(o, "api_resumable");
        putInt(o, r->api_resumable ? 1 : 0);
        put(o, "}", 1);
    } else {
        putNull(o);
    }
    put(o, "}", 1);
}

void encodeHistory(Out& o, const History& h) {
    static const char digits[] = "0123456789abcdef";
    put(o, "{", 1);
    putKey(o, "state", true);
    putStr(o, h.indeterminate ? "indeterminate" : "authoritative", SIZE_MAX);
    putKey(o, "reason");
    if (h.indeterminate) {
        putStr(o, "evicted", SIZE_MAX);
    } else {
        putNull(o);
    }
    putKey(o, "lineage");
    char lineage[18];
    lineage[0] = '"';
    for (int i = 0; i < 16; ++i) {
        lineage[1 + i] = digits[(h.lineage >> (60 - 4 * i)) & 0x0F];
    }
    lineage[17] = '"';
    put(o, lineage, sizeof(lineage));
    putKey(o, "reset_gen");
    putU64(o, 0);
    put(o, "}", 1);
}

History historyFor(const JobRec::Machine& m) {
    return History { m.historyIndeterminate(), m.bootId() };
}

void encodeEnvelope(Out& o, const JobRec::Record* r, const char* machine_state, const History* h) {
    put(o, "{", 1);
    putKey(o, "job", true);
    encodeJob(o, r);
    putKey(o, "machine_state");
    putName(o, machine_state);
    if (h != nullptr) {
        putKey(o, "history");
        encodeHistory(o, *h);
    }
    put(o, "}", 1);
}

void encodeError(Out& o, Code c, Route route, int32_t fw_error_or_min, const char* detail, const JobRec::Record* job,
                 bool include_job, const char* machine_state, const History* h) {
    ErrorInfo ei = errorInfo(c, route);
    put(o, "{", 1);
    putKey(o, "status", true);
    putStr(o, "error", SIZE_MAX);
    putKey(o, "code");
    putName(o, ei.code);
    putKey(o, "bt_code");
    putBt(o, ei.bt);
    putKey(o, "fw_error");
    if (fw_error_or_min == kNoFwError) {
        putNull(o);
    } else {
        putInt(o, fw_error_or_min);
    }
    putKey(o, "detail");
    putStr(o, detail != nullptr ? detail : "", kMaxDetail);
    if (include_job) {
        putKey(o, "job");
        encodeJob(o, job);
    }
    if (machine_state != nullptr) {
        putKey(o, "machine_state");
        putStr(o, machine_state, kMaxInfoField);
    }
    if (h != nullptr && (c == Code::UnknownJob || c == Code::HistoryUnavailable)) {  // PD4, spec 9.2
        // The code decides the form, not the caller's flag.
        const History form = { c == Code::HistoryUnavailable, h->lineage };
        putKey(o, "history");
        encodeHistory(o, form);
    }
    put(o, "}", 1);
}

namespace {

    // A read's error body (WebUI's replyError for Route::Job, JobRef::Omit): no job, no
    // machine_state; the history member only where encodeError writes one. Returns its status.
    int jobReadError(Out& o, Code c, const char* detail, const History& h) {
        encodeError(o, c, Route::Job, kNoFwError, detail, nullptr, false, nullptr, &h);
        return errorInfo(c, Route::Job).http;
    }

}  // namespace

int encodeJobRead(Out& o, const JobRec::Machine& m, JobQuery q, const char* arg, size_t len, const char* machine_state, const History& h,
                  JobRec::Record& a, JobRec::Record& b) {
    int status = 200;
    switch (q) {
        case JobQuery::Both:
            status = jobReadError(o, Code::BadRequest, kDetailTokenAndId, h);
            break;
        case JobQuery::TokenRepeated:
            status = jobReadError(o, Code::BadRequest, kDetailNotAToken, h);
            break;
        case JobQuery::IdRepeated:
            status = jobReadError(o, Code::BadRequest, kDetailNotAUuid, h);
            break;
        case JobQuery::ByToken: {
            // Spec 5.1 rows 2-6: the record is written into the caller's `a`.
            const TokenLookup l = lookupJobByToken(m, arg, len, a);
            if (l.code == Code::Ok) {
                encodeEnvelope(o, &a, machine_state, &h);
            } else {
                status = jobReadError(o, l.code, l.detail, h);
            }
            break;
        }
        case JobQuery::ById: {
            uint8_t u[16];
            // An embedded NUL is malformed, never the UUID before it.
            if (!wholeQueryArg(arg, len) || !parseUuid(arg, u)) {
                status = jobReadError(o, Code::BadRequest, kDetailNotAUuid, h);
                break;
            }
            char canon[37];  // the ring stores the lowercase canonical form
            snprintf(canon, sizeof(canon), "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x", u[0], u[1], u[2], u[3],
                     u[4], u[5], u[6], u[7], u[8], u[9], u[10], u[11], u[12], u[13], u[14], u[15]);
            // Spec 4.4: the record, the seen-ID entry (any entry for the id answers: a lookup
            // carries no digest) and the saturation, from ONE section, so an install of the id on
            // another task (a USB job on the protocol task, an API job on wifi_task) never lands
            // between them and turns a 404 or a 200 into a 409 true at neither instant.
            const JobRec::IdLookup l = m.lookupClientJobId(canon, a);
            switch (decideJobLookup(l.found, l.seen, l.saturated)) {
                case LookupAction::Found:
                    encodeEnvelope(o, &a, machine_state, &h);
                    break;
                case LookupAction::HistoryUnavailable:
                    status = jobReadError(o, Code::HistoryUnavailable, kDetailHistoryUnavailable, h);
                    break;
                case LookupAction::UnknownJob:
                    status = jobReadError(o, Code::UnknownJob, kDetailUnknownClientJobId, h);
                    break;
            }
            break;
        }
        case JobQuery::Current: {
            const bool have = m.current(b);
            encodeEnvelope(o, have ? &b : nullptr, machine_state, &h);  // {job:null, machine_state} on an empty ring (M59)
            break;
        }
    }
    if (o.overflow) {
        // Ruling 17: WebUI sendOut's 500, here so HTTP and USB send the same bytes. No real reply
        // overflows the 1 KB (spec 4.8).
        o.len      = 0;
        o.overflow = false;
        if (o.cap > 0) {
            o.buf[0] = '\0';
        }
        encodeError(o, static_cast<Code>(-1), Route::Unknown, kNoFwError, "reply too large", nullptr, false, nullptr, nullptr);
        status = 500;
    }
    return status;
}

void encodeInfo(Out& o, const InfoFields& f) {
    // Every string is held to kMaxInfoField bytes as escaped (review finding
    // 15): quotes or backslashes in a config string cannot push the reply,
    // pair_flows and history included, past kInfoCap.
    const size_t m = kMaxInfoField;
    put(o, "{\"proto\":[1,2]");
    putKey(o, "fw");
    putStr(o, f.fw, m, true);
    putKey(o, "git");
    putStr(o, f.git, m, true);
    putKey(o, "model");
    putStr(o, (f.model != nullptr && f.model[0] != '\0') ? f.model : "unknown", m, true);
    putKey(o, "dev");
    putStr(o, f.dev, m, true);
    if (f.enforcing || f.show_identity) {  // $Api/Info shows the kid in open mode too (spec 7.2)
        putKey(o, "kid");
        putStr(o, f.kid != nullptr ? f.kid : "", m, true);
    } else {
        put(o, ",\"kid\":null");  // v2a form (open mode)
    }
    putKey(o, "boot_id");
    putStr(o, f.boot_id, m, true);
    putKey(o, "config");
    put(o, "{", 1);
    putKey(o, "name", true);
    putStr(o, f.cfg_name, m, true);
    putKey(o, "board");
    putStr(o, f.cfg_board, m, true);
    putKey(o, "meta");
    putStr(o, f.cfg_meta, m, true);
    putKey(o, "sha256");
    putStrOrNull(o, f.cfg_sha256, m, true);
    put(o, "}", 1);
    put(o, ",\"features\":[");
    for (size_t i = 0; i < kFeatureCount; ++i) {
        if (i > 0) {
            put(o, ",", 1);
        }
        put(o, "\"", 1);
        put(o, kFeatures[i]);
        put(o, "\"", 1);
    }
    put(o, "]", 1);
    put(o, ",\"dialect\":{\"comments\":");
    putStr(o, f.comments_vocab != nullptr ? f.comments_vocab : kCommentVocabVersion, m, true);
    put(o, ",\"gcode\":\"fluidnc-2.10\"}");
    put(o, ",\"limits\":{\"max_path\":");
    putInt(o, kMaxPathInfo);
    putKey(o, "sd_free_bytes");
    if (f.sd_free_known) {
        putU64(o, f.sd_free_bytes);
    } else {
        put(o, "null");  // ruling 7: $Api/Info did not read the card
    }
    putKey(o, "ws_port");
    putInt(o, f.ws_port);
    put(o, ",\"http_single_threaded\":1}");
    putKey(o, "completion_marking");
    putInt(o, f.completion_marking ? 1 : 0);
    putKey(o, "api_enabled");
    putInt(o, f.api_enabled ? 1 : 0);
    if (f.show_identity) {
        putKey(o, "verbose_errors");
        putInt(o, f.verbose_errors ? 1 : 0);
    }
    if (f.enforcing) {
        put(o, ",\"auth\":\"bts1\",\"pair_open\":");
        put(o, f.pair_open ? "true" : "false");
        put(o, ",\"mode\":\"enforcing\"");
    } else {
        put(o, ",\"auth\":\"none\",\"pair_open\":");  // the v2a form (open mode)
        put(o, f.pair_open ? "1" : "0");
    }
    put(o, f.code_flow ? ",\"pair_flows\":[\"usb\",\"code\",\"invite\"]" : ",\"pair_flows\":[\"usb\",\"invite\"]");
    if (f.history != nullptr) {
        putKey(o, "history");
        encodeHistory(o, *f.history);
    }
    put(o, "}", 1);
}

bool pairTxtDue(bool open, bool lastOpen, bool retryPending, uint64_t now, uint64_t lastAttemptMs) {
    return open != lastOpen || (retryPending && now - lastAttemptMs >= kTxtRetryMs);
}

// ---------------------------------------------------------------- identity (4.4)

void deriveDevId(const uint8_t mac[6], char out[17]) {
    static const char kPrefix[] = "serama-dev";
    static const char digits[]  = "0123456789abcdef";
    Sha256Ctx         ctx;
    uint8_t           digest[32];
    sha256_init(ctx);
    sha256_update(ctx, reinterpret_cast<const uint8_t*>(kPrefix), sizeof(kPrefix) - 1);
    sha256_update(ctx, mac, 6);
    sha256_final(ctx, digest);
    for (int i = 0; i < 8; ++i) {
        out[2 * i]     = digits[digest[i] >> 4];
        out[2 * i + 1] = digits[digest[i] & 0x0F];
    }
    out[16] = '\0';
}

bool normalizeHashFsDigest(const char* hashfs, char out[65]) {
    out[0] = '\0';
    if (hashfs == nullptr || strlen(hashfs) != 66 || hashfs[0] != '"' || hashfs[65] != '"') {
        return false;
    }
    for (int i = 0; i < 64; ++i) {
        if (hexAny(hashfs[1 + i]) < 0) {
            return false;
        }
    }
    for (int i = 0; i < 64; ++i) {
        out[i] = lowerAscii(hashfs[1 + i]);
    }
    out[64] = '\0';
    return true;
}

void copyInfoField(char (&dst)[kInfoFieldCopy], const char* src, size_t len) {
    const size_t n = src == nullptr ? 0 : std::min(len, kInfoFieldCopy - 1);
    if (n > 0) {
        memcpy(dst, src, n);
    }
    dst[n] = '\0';
}

const char* resolveModel(const char* profile_id, bool config_hashed) {
    if (profile_id == nullptr || profile_id[0] == '\0' || !config_hashed) {
        return "unknown";
    }
    return profile_id;
}

void formatBootId(uint64_t id, char out[17]) {
    snprintf(out, 17, "%016llx", static_cast<unsigned long long>(id));
}

}  // namespace ApiV2Rules
