// Copyright (c) 2026 Bantam Tools
// Use of this source code is governed by a GPLv3 license (see LICENSE).
#include "JobRecord.h"

#include <cstddef>
#include <cstdint>
#include <cstring>

namespace JobRec {

namespace {

State stateOf(const Record& r) {
    return static_cast<State>(r.state);
}

// Copy at most `cap` bytes of `src` into `dst` (which holds cap + 1), cutting
// at a UTF-8 character boundary. Returns true when anything was cut. A
// character that straddles the limit is dropped whole: step back over up to
// three continuation bytes (10xxxxxx) from the first byte past the limit to
// the straddling character's lead byte, and cut before it.
bool copyCut(char* dst, size_t cap, const char* src) {
    if (src == nullptr) {
        dst[0] = '\0';
        return false;
    }
    size_t len = 0;
    while (len <= cap && src[len] != '\0') {
        ++len;
    }
    if (len <= cap) {
        std::memcpy(dst, src, len);
        dst[len] = '\0';
        return false;
    }
    size_t cut = cap;
    for (int back = 0; back < 3 && cut > 0 && (static_cast<uint8_t>(src[cut]) & 0xC0) == 0x80; ++back) {
        --cut;
    }
    if ((static_cast<uint8_t>(src[cut]) & 0xC0) == 0x80) {
        cut = cap;  // not valid UTF-8 here; a plain byte cut is all that is possible
    }
    std::memcpy(dst, src, cut);
    dst[cut] = '\0';
    return true;
}

void formatToken(char* out, uint64_t boot_id, uint32_t seq) {
    static const char hex[] = "0123456789abcdef";
    size_t            n     = 0;
    for (int shift = 60; shift >= 0; shift -= 4) {
        out[n++] = hex[(boot_id >> shift) & 0xF];
    }
    out[n++] = '-';
    // Every digit of the uint32 seq (at most 10): `out` holds kTokenMaxLen + 1 bytes, so no
    // token is ever cut, and two seqs never format alike (final review, M).
    char   digits[10];
    size_t d = 0;
    do {
        digits[d++] = static_cast<char>('0' + seq % 10);
        seq /= 10;
    } while (seq != 0);
    static_assert(sizeof(digits) == kTokenMaxLen - 17, "a uint32 has at most 10 decimal digits");
    while (d > 0) {
        out[n++] = digits[--d];
    }
    out[n] = '\0';
}

int hexVal(char c) {
    if (c >= '0' && c <= '9') {
        return c - '0';
    }
    if (c >= 'a' && c <= 'f') {
        return c - 'a' + 10;
    }
    if (c >= 'A' && c <= 'F') {
        return c - 'A' + 10;
    }
    return -1;
}

// Canonical 8-4-4-4-12 UUID text (either case) to 16 bytes. The adapter
// validates client_job_id before accept (ApiV2Rules); anything else is
// zeros rather than guessed at.
void uuidToBytes(const char* s, uint8_t out[16]) {
    std::memset(out, 0, 16);
    uint8_t tmp[16];
    size_t  n = 0;
    for (size_t i = 0; i < 36; ++i) {
        bool dash = i == 8 || i == 13 || i == 18 || i == 23;
        if (s[i] == '\0') {
            return;
        }
        if (dash) {
            if (s[i] != '-') {
                return;
            }
            continue;
        }
        int hi = hexVal(s[i]);
        int lo = hexVal(s[i + 1]);
        if (hi < 0 || lo < 0) {
            return;
        }
        tmp[n++] = static_cast<uint8_t>(hi << 4 | lo);
        ++i;
    }
    if (s[36] != '\0') {
        return;
    }
    std::memcpy(out, tmp, 16);
}

// A usable seen-set key: non-null, canonical UUID text, and not the all-zero nil id (which is
// also what uuidToBytes yields for malformed text, so it must never be a key).
bool uuidKey(const char* s, uint8_t out[16]) {
    if (s == nullptr) {
        return false;
    }
    uuidToBytes(s, out);
    for (size_t i = 0; i < 16; ++i) {
        if (out[i] != 0) {
            return true;
        }
    }
    return false;
}

bool inState(const Record& r, State a) {
    return stateOf(r) == a;
}
bool inState(const Record& r, State a, State b) {
    return stateOf(r) == a || stateOf(r) == b;
}
bool inState(const Record& r, State a, State b, State c) {
    return stateOf(r) == a || stateOf(r) == b || stateOf(r) == c;
}

// A terminal transition (spec 4.9): set the state and ended_ms. Every terminal
// hook makes it once, under the section, from its own From set (spec 7: each
// identity becomes terminal once).
void endRecord(Record& r, State to, uint32_t t) {
    r.state    = static_cast<int8_t>(to);
    r.ended_ms = t != 0 ? t : 1;  // 0 encodes null, so a terminal record never reports 0
}

// J9-J11: the outcome of a file end, with the same precedence as
// evaluate_file_end (FileEndOutcome.cpp): the marker wins, then a midline end.
State fileEndOutcome(bool saw_program_end, bool ended_midline) {
    return saw_program_end ? State::Succeeded : (ended_midline ? State::Truncated : State::SucceededNoMarker);
}

char lowerAscii(char c) {
    return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
}

// Length of the common ASCII-case-insensitive prefix of a and b.
size_t commonPrefixCi(const char* a, const char* b) {
    size_t n = 0;
    while (a[n] != '\0' && b[n] != '\0' && lowerAscii(a[n]) == lowerAscii(b[n])) {
        ++n;
    }
    return n;
}

// FatFs reads a backslash as a separator, exactly like '/' (PR 4 gate, R2), so
// "/sd/\job.gcode" is copied as "/sd/job.gcode".
bool isSep(char c) {
    return c == '/' || c == '\\';
}

// Copy at most kMutationPathMax bytes: a plain byte cut, the same on both sides
// (the buffer is only compared, never shown). Fail-safe without any extra rule:
// if a reserved path covers a pin, its cut form covers the pin's cut form. A
// reserved path no longer than the cut is unchanged and still a prefix of the
// cut pin, ending on the same '/' boundary (or equal to it); a longer one is cut
// at the same byte as the pin it prefixes, so the two cut forms are equal. The
// cost is over-blocking: long paths that agree on their first kMutationPathMax
// bytes compare equal.
//
// The copy is of the path normalised as FatFs reads it (Task 30 addendum A and
// review Minor 2; a backslash is a separator, PR 4 gate R2): runs of
// separators collapse to one '/', a trailing '/' is dropped (but "/" stays), and trailing dots and spaces are dropped from each component
// (FatFs strips them, so "/sd/x.nc." opens "/sd/x.nc"); a component left empty
// is dropped. A '/' is written only once a name character follows it, so the
// copy is always a prefix of the fully normalised path and the cut is taken on
// that form, the same on both sides: the argument above holds. Known
// limitation: FAT folds case beyond ASCII too, which is not modelled.
// One pass (review B): it runs inside the critical section on HTTP-supplied
// names. A run of dots and spaces is scanned once: dropped when it ends its
// component, otherwise written as it stands and the scan resumes after it.
// The loop stops once the copy is full.
void copyMutationPath(char (&dst)[kMutationPathMax + 1], const char* src) {
    size_t       n       = 0;
    bool         slash   = false;  // a '/' is pending
    const bool   leading = isSep(src[0]);
    const size_t cap     = kMutationPathMax;
    auto         put     = [&](char c) {
        if (slash && (n > 0 || leading) && n < cap) {
            dst[n++] = '/';
        }
        slash = false;
        if (n < cap) {
            dst[n++] = c;
        }
    };
    size_t i = 0;
    while (src[i] != '\0' && n < cap) {
        const char c = src[i];
        if (isSep(c)) {
            slash = true;
            ++i;
            continue;
        }
        if (c == '.' || c == ' ') {
            size_t j = i;
            while (src[j] == '.' || src[j] == ' ') {
                ++j;
            }
            if (!isSep(src[j]) && src[j] != '\0') {  // inside the name: kept as it stands
                for (size_t k = i; k < j && n < cap; ++k) {
                    put(src[k]);
                }
            }
            i = j;  // a trailing run is dropped
            continue;
        }
        put(c);
        ++i;
    }
    if (n == 0 && leading) {
        dst[n++] = '/';  // the root
    }
    dst[n] = '\0';
}

// A null or empty `a`: a write that cannot name its paths (Task 30 addendum B:
// an empty path fails closed, as a null one does).
bool unattributed(const char* a) {
    return a == nullptr || a[0] == '\0';
}

// Final review, M: true when `p` is longer than kMutationInputMax bytes. Reads at most
// kMutationInputMax + 1 bytes; called before the critical section is entered.
bool overlong(const char* p) {
    if (p == nullptr) {
        return false;
    }
    for (size_t n = 0; n <= kMutationInputMax; ++n) {
        if (p[n] == '\0') {
            return false;
        }
    }
    return true;
}

// The paths a mutation is compared by: an overlong endpoint makes the whole mutation
// unattributed (a null `a`), so the section never scans it.
MutationPaths bounded(const MutationPaths& p) {
    if (overlong(p.a) || overlong(p.b)) {
        return MutationPaths { nullptr, nullptr, p.recursive };
    }
    return p;
}

// A component containing '~' may be an 8.3 short-name alias of a long name
// (review Minor 1, the pin side of PR 4 gate R2): no comparison can match it to
// that name, so such a pin covers every SD path. Scanned on the complete input
// path, before copyMutationPath cuts it (second review, B1: a '~' past the cut
// would otherwise vanish). The input is unbounded, so the scan runs before the
// critical section is entered, and its one result is passed to both the
// admission-time check and the pin install.
bool pathHasTilde(const char* p) {
    if (p == nullptr) {
        return false;
    }
    for (; *p != '\0'; ++p) {
        if (*p == '~') {
            return true;
        }
    }
    return false;
}

// "/sd" or "/sd/..." in any case, either separator: a path on the SD card, which the pin protects.
bool onSdCard(const char* p) {
    return p != nullptr && isSep(p[0]) && lowerAscii(p[1]) == 's' && lowerAscii(p[2]) == 'd' && (p[3] == '\0' || isSep(p[3]));
}

}  // namespace

bool pathCovers(const char* reserved, bool recursive, const char* pinned) {
    if (reserved == nullptr || pinned == nullptr) {
        return false;
    }
    const size_t n = commonPrefixCi(reserved, pinned);
    if (reserved[n] != '\0') {
        return false;  // reserved is not a prefix of pinned
    }
    if (pinned[n] == '\0') {
        return true;  // equal
    }
    // An ancestor only on a '/' boundary: "/sd/jobs" covers "/sd/jobs/a" but not "/sd/jobs2".
    return recursive && n > 0 && (reserved[n - 1] == '/' || pinned[n] == '/');
}

bool isTerminal(State s) {
    switch (s) {
        case State::Succeeded:
        case State::SucceededNoMarker:
        case State::Truncated:
        case State::Failed:
        case State::HomingFailed:
        case State::OpenFailed:
        case State::Cancelled:
            return true;
        default:
            return false;
    }
}

const char* stateName(State s) {
    switch (s) {
        case State::Accepted:
            return "accepted";
        case State::Homing:
            return "homing";
        case State::Running:
            return "running";
        case State::Paused:
            return "paused";
        case State::AwaitingOperator:
            return "awaiting_operator";
        case State::Cancelling:
            return "cancelling";
        case State::Succeeded:
            return "succeeded";
        case State::SucceededNoMarker:
            return "succeeded_no_marker";
        case State::Truncated:
            return "truncated";
        case State::Failed:
            return "failed";
        case State::HomingFailed:
            return "homing_failed";
        case State::OpenFailed:
            return "open_failed";
        case State::Cancelled:
            return "cancelled";
        default:
            return nullptr;
    }
}

// RAII critical section; a null platform or null member means no lock (host,
// pre-boot single-threaded startup).
class Machine::Guard {
public:
    explicit Guard(const Machine& m) : _p(m._platform) {
        if (_p != nullptr && _p->enter != nullptr) {
            _p->enter();
        }
    }
    ~Guard() {
        if (_p != nullptr && _p->exit != nullptr) {
            _p->exit();
        }
    }
    Guard(const Guard&)            = delete;
    Guard& operator=(const Guard&) = delete;

private:
    const Platform* _p;
};

uint32_t Machine::now() const {
    return (_platform != nullptr && _platform->now_ms != nullptr) ? _platform->now_ms() : 0;
}

void Machine::init(const Platform* p, uint64_t boot_id, uint32_t last_seq) {
    _platform = p;
    _bootId   = boot_id;
    _seq      = last_seq;
    _hasLive  = false;
    std::memset(&_live, 0, sizeof(_live));
    std::memset(_ring, 0, sizeof(_ring));
    _ringCount = 0;
    // _admitGen is not reset: generations stay monotonic for the object's
    // lifetime, so a handle taken before init() can never match one after it.
    _admitFp     = Fingerprint {};
    _teardown       = false;
    _teardownAdm    = Admission {};
    _fileEnd        = State::None;
    _uploadReserved = false;
    std::memset(_seen, 0, sizeof(_seen));
    _seenNext     = 0;
    _seenCount    = 0;
    _idsSaturated = false;
    std::memset(_seenAdmittedAt, 0, sizeof(_seenAdmittedAt));
    _apiAdmissions    = 0;
    _forgottenThrough = 0;
    _ringEvicted  = false;
    releaseAllControlsLocked();
    // A fresh boot: no pin, no reservation. Generations and the epoch stay monotonic.
    _pin[0]  = '\0';
    _pinSet  = false;
    _pinAll  = false;
    _pinAdm  = Admission {};
    _effectGate = 0;  // no control effect in flight (B2); _effectGateGen stays monotonic
    for (bool& held : _mutHeld) {
        held = false;
    }
}

const Record& Machine::ringAt(size_t i) const {
    const Record& r = _ring[i];
    if (_hasLive && static_cast<Origin>(_live.origin) == Origin::Api && std::strcmp(r.token, _live.token) == 0) {
        return _live;
    }
    return r;
}

void Machine::retireLive() {
    if (!_hasLive || static_cast<Origin>(_live.origin) != Origin::Api) {
        return;
    }
    for (size_t i = 0; i < _ringCount; ++i) {
        if (std::strcmp(_ring[i].token, _live.token) == 0) {
            _ring[i] = _live;
            return;
        }
    }
}

void Machine::ringInsert(const Record& r) {
    if (_ringCount == kRingSize) {
        std::memmove(&_ring[0], &_ring[1], sizeof(Record) * (kRingSize - 1));
        --_ringCount;
        _ringEvicted = true;  // caller holds the section
    }
    _ring[_ringCount++] = r;
}

// Caller holds the section. Called only from apiAccept's install.
void Machine::seenInsertLocked(const char* client_job_id, const uint8_t sha256[32]) {
    uint8_t id[16];
    if (!uuidKey(client_job_id, id)) {
        return;  // never key the set on an invalid or all-zero id
    }
    SeenEntry& e = _seen[_seenNext];
    ++_apiAdmissions;
    if (_seenCount == kSeenIds) {
        _idsSaturated     = true;                          // an entry is overwritten, in this same section
        _forgottenThrough = _seenAdmittedAt[_seenNext];    // the ID being forgotten was admitted at this count
    } else {
        ++_seenCount;
    }
    std::memcpy(e.id, id, sizeof(id));
    std::memcpy(e.digest, sha256, sizeof(e.digest));
    _seenAdmittedAt[_seenNext] = _apiAdmissions;
    _seenNext = (_seenNext + 1) % kSeenIds;
}

Seen Machine::seen(const char* client_job_id, const uint8_t sha256[32]) const {
    uint8_t id[16];
    if (!uuidKey(client_job_id, id)) {
        return Seen::Unknown;
    }
    Guard g(*this);
    for (size_t i = 0; i < _seenCount; ++i) {
        if (std::memcmp(_seen[i].id, id, sizeof(id)) == 0) {
            return std::memcmp(_seen[i].digest, sha256, sizeof(_seen[i].digest)) == 0 ? Seen::SameDigest : Seen::OtherDigest;
        }
    }
    return Seen::Unknown;
}

bool Machine::idsSaturated() const {
    Guard g(*this);
    return _idsSaturated;
}

uint32_t Machine::apiAdmissions() const {
    Guard g(*this);
    return _apiAdmissions;
}

uint32_t Machine::forgottenThrough() const {
    Guard g(*this);
    return _forgottenThrough;
}

bool Machine::ringEvicted() const {
    Guard g(*this);
    return _ringEvicted;
}

void Machine::beginRecord(Record& r, Origin o, uint32_t seq) const {
    // J1 effects: new token, origin, pending_alarm and pause flags cleared
    // (the zeroed record), started_ms set (overwritten at J3).
    std::memset(&r, 0, sizeof(r));
    r.seq    = seq;
    r.state  = static_cast<int8_t>(State::Accepted);
    r.origin = static_cast<int8_t>(o);
    formatToken(r.token, _bootId, seq);
    r.started_ms = now();
}

// An admission's identity: the next generation (skipping 0, which means none)
// and the seq of the record just made live. Caller holds the section.
void Machine::bumpAdmitGenLocked() {
    if (++_admitGen == 0) {
        _admitGen = 1;
    }
}

Admission Machine::admitLocked(const Fingerprint& fp) {
    bumpAdmitGenLocked();
    _admitFp = fp;
    Admission a;
    a.gen = _admitGen;
    a.seq = _live.seq;
    return a;
}

bool Machine::currentLocked(const Admission& a) const {
    return a.gen != 0 && a.gen == _admitGen && _hasLive && _live.seq == a.seq;
}

bool Machine::isCurrent(const Admission& a) const {
    Guard g(*this);
    return currentLocked(a);
}

State Machine::admittedState(const Admission& a) const {
    Guard g(*this);
    return currentLocked(a) ? stateOf(_live) : State::None;
}

bool Machine::fingerprint(const Admission& a, Fingerprint& out) const {
    Guard g(*this);
    if (!currentLocked(a)) {
        return false;
    }
    out = _admitFp;
    return true;
}

// Execute's re-check (spec 5.5, 8.4): only the current admission, and only
// before J3, may open its file; an API start also only while the card
// generation and the file's size are the ones admitted (a non-API fingerprint
// carries neither check, spec 6.2). Staleness is decided first:
// a retired handle changes nothing, whatever its check says. A mismatch ends
// the record as the failed open it replaces: J4 from Accepted, J5 from Homing
// (the J4/J5 effects; the record is current and in exactly one of those From
// sets). The record going terminal also ends the path pin (pinActiveLocked).
ExecResult Machine::beginExecute(const Admission& a, const ExecCheck& now) {
    Guard g(*this);
    if (!currentLocked(a)) {
        return ExecResult::Stale;
    }
    State s = stateOf(_live);
    if (s != State::Accepted && s != State::Homing) {
        return ExecResult::Stale;
    }
    const bool mediaChanged = _admitFp.has_media && now.media_gen != _admitFp.media_gen;
    const bool sizeChanged  = _admitFp.has_size && (!now.size_known || now.size != _admitFp.size);
    if (!mediaChanged && !sizeChanged) {
        return ExecResult::Ok;
    }
    if (s == State::Homing) {
        openAfterHomingFailedLocked();
    } else {
        immediateOpenFailedLocked();
    }
    return ExecResult::Mismatch;
}

bool Machine::needsExecCheck(const Admission& a) const {
    Guard g(*this);
    return currentLocked(a) && (_admitFp.has_media || _admitFp.has_size);
}

// J1 api (spec 4.2, 5.1, 5.6): one critical section. Validate, claim the seq,
// insert the seen ID, install. A refusal changes nothing: no record, no seq, no
// seen-ID entry.
AcceptResult Machine::apiAccept(const ApiStart& s, bool machine_idle, Admission& out, Record* snapshot) {
    out = Admission {};
    if (!machine_idle) {
        return AcceptResult::NotIdle;
    }
    // B1: on the complete path, outside the section. An overlong pin is covered by every
    // writer, as a possible alias is, and is never copied (final review, M).
    const bool pinAll = overlong(s.pin_path) || pathHasTilde(s.pin_path);
    Guard      g(*this);
    if (_uploadReserved) {
        return AcceptResult::UploadReserved;  // spec 5.6
    }
    if ((_hasLive && !isTerminal(stateOf(_live))) || _teardown || _effectGate != 0 || _seq == kSeqMax) {
        // Not in J1's From set, a control effect in flight (B2), or the seq is exhausted (final
        // review, M: it never wraps into a token issued earlier this boot): busy.
        return AcceptResult::NotIdle;
    }
    // Spec 8.3, step 1 (cache validation): the handler validated the cache under its own lock.
    // An invalidation or a finished writer since then moved the epoch, so that proof is stale.
    if (s.mutation_epoch != _mutationEpoch.load()) {
        return AcceptResult::MutationReserved;
    }
    // Step 2: no granted reservation covers the file. Step 3, below: install the pin.
    if (onSdCard(s.pin_path)) {
        char pin[kMutationPathMax + 1];
        pin[0] = '\0';
        if (!pinAll) {
            copyMutationPath(pin, s.pin_path);  // an all-covering pin is never compared by its text
        }
        if (reservedCoversLocked(pin, pinAll)) {
            return AcceptResult::MutationReserved;
        }
    }
    Record r;
    beginRecord(r, Origin::Api, _seq + 1);
    copyCut(r.client_job_id, sizeof(r.client_job_id) - 1, s.client_job_id);
    r.path_truncated = copyCut(r.path, sizeof(r.path) - 1, s.path) ? 1 : 0;
    r.size           = s.size;
    if (s.sha256 != nullptr) {
        std::memcpy(r.sha256, s.sha256, sizeof(r.sha256));
        r.has_sha256 = 1;
    }
    retireLive();
    ringInsert(r);
    _seq     = r.seq;
    _live    = r;
    _hasLive = true;
    _fileEnd = State::None;  // C1: a latched file end belongs to the record it was latched for
    Fingerprint fp;
    fp.media_gen = s.media_gen;
    fp.has_media = s.media_gen != kNoMediaGen && onSdCard(s.pin_path);
    fp.size      = s.size;
    fp.has_size  = true;
    out          = admitLocked(fp);
    installPinLocked(s.pin_path, out, pinAll);
    seenInsertLocked(r.client_job_id, r.sha256);  // the only insert (spec 4.2)
    if (snapshot != nullptr) {
        *snapshot = _live;  // still in the admission section: the record as admitted
    }
    return AcceptResult::Accepted;
}

AdmitResult Machine::admit(Origin o, const char* path, bool machine_idle, Admission& out, uint32_t media_gen, const char* pin_path) {
    out = Admission {};
    if (o == Origin::Api) {
        return AdmitResult::ApiOrigin;  // the API start is apiAccept only
    }
    if (!machine_idle) {
        return AdmitResult::MachineNotIdle;
    }
    const bool pinAll = overlong(pin_path) || pathHasTilde(pin_path);  // B1 and final review M, as apiAccept
    Guard      g(*this);
    if (_uploadReserved) {
        return AdmitResult::UploadReserved;
    }
    if ((_hasLive && !isTerminal(stateOf(_live))) || _teardown || _effectGate != 0 || _seq == kSeqMax) {
        return AdmitResult::JobActive;  // includes an API start admitted and not yet executed, B2's gate, an exhausted seq
    }
    if (onSdCard(pin_path)) {  // spec 8.3, as apiAccept (no cache proof, so no epoch check)
        char pin[kMutationPathMax + 1];
        pin[0] = '\0';
        if (!pinAll) {
            copyMutationPath(pin, pin_path);
        }
        if (reservedCoversLocked(pin, pinAll)) {
            return AdmitResult::MutationReserved;
        }
    }
    Record r;
    beginRecord(r, o, _seq + 1);
    r.path_truncated = copyCut(r.path, sizeof(r.path) - 1, path) ? 1 : 0;
    retireLive();  // a finished API record keeps its ring slot, for replay (F0-05)
    _seq             = r.seq;
    _live            = r;
    _hasLive         = true;
    _fileEnd         = State::None;  // C1: a latched file end belongs to the record it was latched for
    Fingerprint fp;
    fp.media_gen = media_gen;
    fp.has_media = false;  // spec 6.2: media_gen guards the upload cache; a non-API job checks currency only
    out          = admitLocked(fp);
    installPinLocked(pin_path, out, pinAll);
    return AdmitResult::Admitted;
}

void Machine::onHomingStarted() {
    Guard g(*this);
    if (_hasLive && stateOf(_live) == State::Accepted) {
        _live.state = static_cast<int8_t>(State::Homing);
    }
}

// J3. Only the current admission's open counts (spec 5.1): a stale or foreign
// handle is ignored. False tells the opener to discard the file (F11).
bool Machine::onFileOpened(const Admission& a) {
    Guard g(*this);
    if (!currentLocked(a)) {
        return false;
    }
    State s = stateOf(_live);
    if (s != State::Accepted && s != State::Homing) {
        return false;
    }
    _live.state      = static_cast<int8_t>(State::Running);
    _live.started_ms = now();
    _teardown        = true;
    _teardownAdm     = a;
    _pinSet          = false;  // spec 8.3: the pin is held until execute has opened the file
    return true;
}

// The end of teardown (spec 5.6): only the close of the file J3 opened counts.
// Compared against the stored opener, not currentLocked: a reset during the run
// retires the handle while its file is still open.
//
// C1 backstop: the file is closed, so the record it belongs to (the live one: no
// admission is possible while the teardown is pending, so the opener's seq is the
// live seq) must not stay in a state that only a file event could end.
//   - A reset ran since the open (the admission is no longer current) and the
//     record is still non-terminal: its stopJob missed the file (the file was
//     already deregistered for deletion). Classified as stopJob would have (J16-J18).
//   - Running: a file end that never reached the record. The latched outcome if
//     any, else truncated (the file closed with no end of file the record saw).
//   - Cancelling: the cancel's reset has nothing left to end; cancelled (J16).
//   - Paused / AwaitingOperator: the machine is still in Hold. The record stays
//     held; with no outcome latched yet, truncated is latched, so the resume ends
//     it. A cancel ends it at once and a reset ends it (no teardown pending).
void Machine::onFileClosed(const Admission& a) {
    Guard g(*this);
    if (!_teardown || a.gen == 0 || a.gen != _teardownAdm.gen || a.seq != _teardownAdm.seq) {
        return;
    }
    _teardown    = false;
    _teardownAdm = Admission {};
    if (!_hasLive || _live.seq != a.seq || isTerminal(stateOf(_live))) {
        return;  // never a successor, never a finished record
    }
    if (!currentLocked(a)) {
        stopJobLocked();
        return;
    }
    switch (stateOf(_live)) {
        case State::Running:
            endRecord(_live, _fileEnd != State::None ? _fileEnd : State::Truncated, now());
            break;
        case State::Cancelling:
            _live.alarm = _live.pending_alarm;  // J16, informational
            endRecord(_live, State::Cancelled, now());
            break;
        case State::Paused:
        case State::AwaitingOperator:
            if (_fileEnd == State::None) {
                _fileEnd = State::Truncated;
            }
            break;
        default:
            break;
    }
}

bool Machine::teardownPending() const {
    Guard g(*this);
    return _teardown;
}

bool Machine::reserveUpload() {
    Guard g(*this);
    if (_uploadReserved || _teardown || (_hasLive && !isTerminal(stateOf(_live)))) {
        return false;
    }
    _uploadReserved = true;
    return true;
}

void Machine::releaseUpload() {
    Guard g(*this);
    _uploadReserved = false;
}

bool Machine::uploadReserved() const {
    Guard g(*this);
    return _uploadReserved;
}

// Control slots (spec 5.3). The wifi task claims and releases, the protocol
// task takes, a reset releases all; each is one short critical section.
int Machine::claimControl(const ControlCmd& c) {
    Guard g(*this);
    for (int i = 0; i < kControlSlots; ++i) {
        if (!_ctlHeld[i]) {
            _ctlGen = (_ctlGen + 1) & kControlGenMask;
            if (_ctlGen == 0) {
                _ctlGen = 1;
            }
            _ctl[i]                                  = c;
            _ctl[i].token[sizeof(_ctl[i].token) - 1] = '\0';
            undeferControlLocked(i);  // a free slot has no mark; kept exact regardless
            _ctlHeld[i]                              = true;
            _ctlGenOf[i]                             = _ctlGen;
            return controlHandle(i, _ctlGen);
        }
    }
    return -1;  // the pool is full; nothing changed
}

bool Machine::takeControl(int handle, ControlCmd& out) {
    if (handle < 0) {
        return false;
    }
    const int slot = controlSlotOf(handle);
    Guard     g(*this);
    if (!_ctlHeld[slot] || _ctlGenOf[slot] != controlGenOf(handle)) {
        return false;  // released by a reset, or a later claim holds the slot
    }
    out            = _ctl[slot];
    _ctlHeld[slot] = false;
    undeferControlLocked(slot);
    return true;
}

void Machine::releaseControl(int handle) {
    if (handle < 0) {
        return;
    }
    const int slot = controlSlotOf(handle);
    Guard     g(*this);
    if (_ctlGenOf[slot] == controlGenOf(handle)) {
        _ctlHeld[slot] = false;
        undeferControlLocked(slot);
    }
}

void Machine::releaseAllControls() {
    Guard g(*this);
    releaseAllControlsLocked();
}

void Machine::releaseAllControlsLocked() {
    for (int i = 0; i < kControlSlots; ++i) {
        _ctlHeld[i] = false;
        undeferControlLocked(i);
    }
}

void Machine::undeferControlLocked(int slot) {
    if (_ctlDeferred[slot]) {
        _ctlDeferred[slot] = false;
        _ctlDeferredCount.fetch_sub(1, std::memory_order_relaxed);
    }
}

// Third review, F1: a control dequeued off the protocol task stays claimed and is
// marked; the protocol task's own event pass takes it (takeDeferredControl).
bool Machine::deferControl(int handle) {
    if (handle < 0) {
        return false;
    }
    const int slot = controlSlotOf(handle);
    Guard     g(*this);
    if (!_ctlHeld[slot] || _ctlGenOf[slot] != controlGenOf(handle) || _ctlDeferred[slot]) {
        return false;  // released by a reset, a later claim holds the slot, or already marked
    }
    _ctlDeferred[slot] = true;
    _ctlDeferredCount.fetch_add(1, std::memory_order_relaxed);
    return true;
}

int Machine::takeDeferredControl() {
    Guard    g(*this);
    int      best    = -1;
    uint32_t bestAge = 0;
    for (int i = 0; i < kControlSlots; ++i) {
        if (!_ctlHeld[i] || !_ctlDeferred[i]) {
            continue;
        }
        // Generations are issued in claim order (mod the mask): the oldest claim is the
        // furthest behind the last one issued.
        const uint32_t age = (_ctlGen - _ctlGenOf[i]) & kControlGenMask;
        if (best < 0 || age > bestAge) {
            best    = i;
            bestAge = age;
        }
    }
    if (best < 0) {
        return -1;
    }
    undeferControlLocked(best);
    return controlHandle(best, _ctlGenOf[best]);
}

// ---------------------------------------------------------------- path pin and mutation reservations (spec 8.3)

// The pin is derived, not cleared transition by transition: it stands only while
// its admission is current (a reset or a later admission retires it), the record
// is non-terminal (every ending is a terminal transition) and execute has not
// opened the file (onFileOpened clears _pinSet). Cancelling before the open
// (an API cancel from Homing) keeps it until the reset that follows ends it.
bool Machine::pinActiveLocked() const {
    return _pinSet && currentLocked(_pinAdm) && !isTerminal(stateOf(_live));
}

void Machine::installPinLocked(const char* pin_path, const Admission& a, bool pinAll) {
    if (!onSdCard(pin_path)) {
        _pinSet = false;  // a LocalFS job: the SD reservations cannot touch it
        return;
    }
    if (pinAll) {
        _pin[0] = '\0';  // covers every path: never compared by its text, so never scanned here
    } else {
        copyMutationPath(_pin, pin_path);
    }
    _pinAll = pinAll;
    _pinAdm = a;
    _pinSet = true;
}

bool Machine::pinConflictLocked(const MutationPaths& p) const {
    if (!pinActiveLocked()) {
        return false;
    }
    if (unattributed(p.a) || _pinAll) {
        return true;  // an unattributed write covers every pin; a possible-alias pin, every SD writer
    }
    char buf[kMutationPathMax + 1];
    copyMutationPath(buf, p.a);
    if (pathCovers(buf, p.recursive, _pin)) {
        return true;
    }
    if (p.b != nullptr) {
        copyMutationPath(buf, p.b);
        if (pathCovers(buf, p.recursive, _pin)) {
            return true;
        }
    }
    return false;
}

bool Machine::reservedCoversLocked(const char* pin, bool pinAll) const {
    // pinAll: a possible-alias pin (pathHasTilde on the full path): any held writer covers it.
    for (int i = 0; i < kMutationSlots; ++i) {
        if (!_mutHeld[i]) {
            continue;
        }
        const MutationSlot& m = _mut[i];
        if (pinAll || !m.has_a || pathCovers(m.a, m.recursive, pin) || (m.has_b && pathCovers(m.b, m.recursive, pin))) {
            return true;
        }
        if (m.ancestors && pathCovers(pin, true, m.a)) {
            return true;  // F4: the pin names a directory this writer may be creating
        }
    }
    return false;
}

// Writers exclude writers (PR 4 gate, R1): `p` conflicts with a held reservation
// when either is unattributed, or an endpoint of one covers an endpoint of the
// other (pathCovers: equal, or an ancestor when that side is recursive). Only
// held slots are compared, so the two endpoints of `p` itself never conflict.
// Stack buffers only: no heap under the section.
bool Machine::writerConflictLocked(const MutationPaths& p) const {
    const bool pAll = unattributed(p.a);
    char       pa[kMutationPathMax + 1];
    char       pb[kMutationPathMax + 1];
    if (!pAll) {
        copyMutationPath(pa, p.a);
        if (p.b != nullptr) {
            copyMutationPath(pb, p.b);
        }
    }
    for (int i = 0; i < kMutationSlots; ++i) {
        if (!_mutHeld[i]) {
            continue;
        }
        const MutationSlot& m = _mut[i];
        if (pAll || !m.has_a) {
            return true;
        }
        const char* mine[2]   = { pa, p.b != nullptr ? pb : nullptr };
        const char* theirs[2] = { m.a, m.has_b ? m.b : nullptr };
        for (const char* x : mine) {
            for (const char* y : theirs) {
                if (x != nullptr && y != nullptr && (pathCovers(x, p.recursive, y) || pathCovers(y, m.recursive, x))) {
                    return true;
                }
            }
            if (x != nullptr && m.ancestors && pathCovers(x, true, m.a)) {
                return true;  // F4: x names a directory the held writer may be creating
            }
        }
    }
    return false;
}

int Machine::reserveMutation(const MutationPaths& in) {
    const MutationPaths p = bounded(in);  // final review, M: before the section
    Guard               g(*this);
    if (pinConflictLocked(p) || writerConflictLocked(p)) {
        return -1;
    }
    for (int i = 0; i < kMutationSlots; ++i) {
        if (_mutHeld[i]) {
            continue;
        }
        _mutGen = (_mutGen + 1) & kControlGenMask;
        if (_mutGen == 0) {
            _mutGen = 1;
        }
        MutationSlot& m = _mut[i];
        m.has_a         = !unattributed(p.a);
        m.has_b         = p.b != nullptr;
        copyMutationPath(m.a, m.has_a ? p.a : "");
        copyMutationPath(m.b, m.has_b ? p.b : "");
        m.recursive  = p.recursive;
        m.ancestors  = false;  // F4: a new claim starts unextended
        _mutHeld[i]  = true;
        _mutGenOf[i] = _mutGen;
        return controlHandle(i, _mutGen);
    }
    return -1;  // the pool is full; nothing changed
}

void Machine::releaseMutation(int handle) {
    if (handle < 0) {
        return;
    }
    const int slot = controlSlotOf(handle);
    Guard     g(*this);
    if (_mutHeld[slot] && _mutGenOf[slot] == controlGenOf(handle)) {
        _mutHeld[slot] = false;
        // In the same section as the free, so no admission sees the slot free and the epoch
        // unmoved: a cache proof read before this write finished is stale. A plain atomic add.
        _mutationEpoch.fetch_add(1);
    }
}

// Third review, F4. One section: check, then mark, so no foreign writer or
// admission can name a directory between the check and the mkdir that follows.
bool Machine::extendMutationToAncestors(int handle) {
    if (handle < 0) {
        return false;
    }
    const int slot = controlSlotOf(handle);
    Guard     g(*this);
    if (!_mutHeld[slot] || _mutGenOf[slot] != controlGenOf(handle)) {
        return false;  // stale: not the caller's reservation
    }
    MutationSlot& o = _mut[slot];
    if (!o.has_a) {
        return true;  // unattributed: it already covers and conflicts with every path
    }
    if (pinActiveLocked() && (_pinAll || pathCovers(_pin, true, o.a))) {
        return false;
    }
    for (int i = 0; i < kMutationSlots; ++i) {
        if (i == slot || !_mutHeld[i]) {
            continue;  // never the owner itself: equal cut forms must not refuse their own mkdir
        }
        const MutationSlot& f = _mut[i];
        if (!f.has_a || pathCovers(f.a, true, o.a) || (f.has_b && pathCovers(f.b, true, o.a))) {
            return false;
        }
    }
    o.ancestors = true;
    return true;
}

bool Machine::mutationWouldConflict(const MutationPaths& in) const {
    const MutationPaths p = bounded(in);  // final review, M: before the section
    Guard               g(*this);
    return pinConflictLocked(p) || writerConflictLocked(p);
}

// Reset before open (spec 5.5, PD9). The generation moves on whatever the
// state, so no launch queued before the reset can open a file.
void Machine::onReset() {
    Guard g(*this);
    bumpAdmitGenLocked();        // also retires the path pin (pinActiveLocked)
    releaseAllControlsLocked();  // a control queued before the reset finds its slot free
    _effectGate = 0;             // B2: no control effect survives a reset (the handler's later clear is a no-op)
    // Mutation reservations are NOT released (spec 8.3, rulings item 2): each belongs to a writer
    // on another task that is still mid-write after a Ctrl-X and releases it itself.
    if (!_hasLive || isTerminal(stateOf(_live))) {
        return;
    }
    if (inState(_live, State::Accepted, State::Homing)) {
        _live.cancel_origin = static_cast<int8_t>(CancelOrigin::Machine);
        _live.alarm         = _live.pending_alarm;  // the latched cause, informational (as J16)
        endRecord(_live, State::Cancelled, now());
        return;
    }
    // C1: any other non-terminal record with no file open (its file has closed, or a
    // Cancelling record that never opened one) has nothing left that could end it.
    // Classified as stopJob would (J16-J18). With its teardown pending the record is
    // left to its own file: stopJob, or the close (onFileClosed, after this reset).
    if (!_teardown) {
        stopJobLocked();
    }
}

// J9-J11 from Running. C1: from Paused or AwaitingOperator (a hold settled between
// the last line's ack and the poller's end of file) the same outcome is latched
// beside the record, which stays held so the API can still resume it and the wire
// keeps saying paused / awaiting_operator while the machine is in Hold; the resume
// (J14) applies it. The first outcome latched for the record stands.
void Machine::onFileEnd(bool saw_program_end, bool ended_midline) {
    Guard g(*this);
    if (!_hasLive) {
        return;
    }
    const State to = fileEndOutcome(saw_program_end, ended_midline);
    if (inState(_live, State::Running)) {
        endRecord(_live, to, now());
    } else if (inState(_live, State::Paused, State::AwaitingOperator) && _fileEnd == State::None) {
        _fileEnd = to;
    }
}

void Machine::noteProgress(int32_t permille, int32_t line) {
    Guard g(*this);
    if (!_hasLive) {
        return;
    }
    State s = stateOf(_live);
    if (s == State::Running || s == State::Paused || s == State::AwaitingOperator) {
        _live.progress_permille = permille;
        _live.line              = line;
    }
}

// J4: immediate openFile error (runFile and the menu starts).
void Machine::immediateOpenFailedLocked() {
    if (!_hasLive || !inState(_live, State::Accepted)) {
        return;
    }
    _live.error_code = static_cast<int8_t>(ErrCode::OpenFailed);
    endRecord(_live, State::OpenFailed, now());
}

bool Machine::onImmediateOpenFailed(const Admission& a) {
    Guard g(*this);
    if (!currentLocked(a)) {
        return false;  // a stale execute never ends a newer job (spec 5.5)
    }
    immediateOpenFailedLocked();
    return true;
}

// J4a: runFile returned an error before homing or open (API records only).
void Machine::onRunFileError(int32_t fw_error) {
    Guard g(*this);
    if (!_hasLive || !inState(_live, State::Accepted) || static_cast<Origin>(_live.origin) != Origin::Api) {
        return;
    }
    _live.error_code = static_cast<int8_t>(ErrCode::OpenFailed);
    _live.fw_error   = fw_error;
    endRecord(_live, State::OpenFailed, now());
}

// J5: the open after homing failed; J19 while cancelling.
void Machine::openAfterHomingFailedLocked() {
    if (!_hasLive) {
        return;
    }
    if (inState(_live, State::Homing)) {
        _live.error_code = static_cast<int8_t>(ErrCode::OpenFailedAfterHoming);
        endRecord(_live, State::OpenFailed, now());
    } else if (inState(_live, State::Cancelling)) {
        endRecord(_live, State::Cancelled, now());  // J19
    }
}

bool Machine::onOpenAfterHomingFailed(const Admission& a) {
    Guard g(*this);
    if (!currentLocked(a)) {
        return false;  // a stale execute never ends a newer job (spec 5.5)
    }
    openAfterHomingFailedLocked();
    return true;
}

// J6: a genuine homing failure (approach, pull-off, door); J19 while cancelling.
// A reset during homing (HomingFailReset) is not a homing failure (spec 7):
// Homing::fail reaches here from the rtReset branch before protocol_reset, whose
// onAlarm (J19a) and onReset then end the record cancelled. So it is left alone.
void Machine::onHomingFailed(int32_t alarm) {
    if (alarm == kAlarmHomingFailReset) {
        return;
    }
    Guard g(*this);
    if (!_hasLive) {
        return;
    }
    if (inState(_live, State::Homing)) {
        _live.error_code = static_cast<int8_t>(ErrCode::HomingFailed);
        _live.alarm      = alarm;
        endRecord(_live, State::HomingFailed, now());
    } else if (inState(_live, State::Cancelling)) {
        endRecord(_live, State::Cancelled, now());  // J19
    }
}

// J7: a line error from InputFile::ack. error.code stays null; the encoder
// reports bt_code internal tracker with fw_error and line (plan decision 12).
void Machine::onLineError(int32_t fw_error, int32_t line) {
    Guard g(*this);
    if (!_hasLive || !inState(_live, State::Running, State::Paused, State::AwaitingOperator)) {
        return;
    }
    _live.fw_error = fw_error;
    _live.line     = line;
    endRecord(_live, State::Failed, now());
}

// J8: an SD read error in pollLine.
void Machine::onReadError(int32_t fw_error) {
    Guard g(*this);
    if (!_hasLive || !inState(_live, State::Running, State::Paused, State::AwaitingOperator)) {
        return;
    }
    _live.error_code = static_cast<int8_t>(ErrCode::SdReadError);
    _live.fw_error   = fw_error;
    endRecord(_live, State::Failed, now());
}

// J12: the hold settled. api_resumable is copied from the request flag, which
// is then cleared.
void Machine::onHoldSettled() {
    Guard g(*this);
    if (!_hasLive || !inState(_live, State::Running)) {
        return;
    }
    _live.state               = static_cast<int8_t>(State::Paused);
    _live.api_resumable       = _live.api_pause_requested;
    _live.api_pause_requested = 0;
}

// J13: an M0 instruction. Only the machine clears awaiting_operator (X5).
void Machine::onPauseInstruction(const char* text) {
    Guard g(*this);
    if (!_hasLive || !inState(_live, State::Running, State::Paused)) {
        return;
    }
    _live.state = static_cast<int8_t>(State::AwaitingOperator);
    copyCut(_live.instruction, sizeof(_live.instruction) - 1, text);
    _live.api_resumable = 0;
}

// J14: resumed. pause becomes null and a pending API request is dropped.
// C1: with a file-end outcome latched (the file ended during the hold), the resume
// ends the record with it: there is no file left whose events could end a Running
// record. The machine may still be running the last planner blocks; admit and
// apiAccept still refuse until the machine is Idle (their machine_idle check).
void Machine::onResumed() {
    Guard g(*this);
    if (!_hasLive || !inState(_live, State::Paused, State::AwaitingOperator)) {
        return;
    }
    _live.instruction[0]      = '\0';
    _live.api_resumable       = 0;
    _live.api_pause_requested = 0;
    if (_fileEnd != State::None) {
        endRecord(_live, _fileEnd, now());
        return;
    }
    _live.state = static_cast<int8_t>(State::Running);
}

// J17a at protocol_do_alarm, plus J19a (a reset during homing, ledger B5).
// pending_alarm is noted on the live non-terminal record only: a finished
// record is never changed by a later alarm, and J1 clears it for the next job.
bool Machine::onAlarm(int32_t alarm, bool input_file_registered) {
    Guard g(*this);
    if (!_hasLive || isTerminal(stateOf(_live))) {
        return false;
    }
    _live.pending_alarm = alarm;  // J17a
    bool j19a           = alarm == kAlarmHomingFailReset &&
                (inState(_live, State::Homing) || (inState(_live, State::Cancelling) && !input_file_registered));
    if (!j19a) {
        return false;
    }
    _live.alarm         = alarm;
    _live.cancel_origin = static_cast<int8_t>(inState(_live, State::Cancelling) ? CancelOrigin::Api : CancelOrigin::Machine);
    endRecord(_live, State::Cancelled, now());
    return static_cast<Origin>(_live.origin) == Origin::Api;  // the caller clears PendingFileRun
}

// J16-J18 at InputFile::stopJob, classified by pending_alarm (ledger B5).
void Machine::onStopJob() {
    Guard g(*this);
    stopJobLocked();
}

void Machine::stopJobLocked() {
    if (!_hasLive) {
        return;
    }
    if (inState(_live, State::Cancelling)) {
        _live.alarm = _live.pending_alarm;  // J16, informational
        endRecord(_live, State::Cancelled, now());
    } else if (inState(_live, State::Running, State::Paused, State::AwaitingOperator)) {
        if (_live.pending_alarm == kAlarmNone || _live.pending_alarm == kAlarmAbortCycle) {
            _live.cancel_origin = static_cast<int8_t>(CancelOrigin::Machine);  // J18
            endRecord(_live, State::Cancelled, now());
        } else {
            _live.error_code = static_cast<int8_t>(ErrCode::Alarm);  // J17
            _live.alarm      = _live.pending_alarm;
            endRecord(_live, State::Failed, now());
        }
    }
}

bool Machine::liveTokenLocked(const char* token) const {
    return token != nullptr && token[0] != '\0' && _hasLive && std::strncmp(_live.token, token, sizeof(_live.token)) == 0;
}

// J15, then J15a from accepted (ledger M50). A record already cancelling is
// left alone and asks for nothing: the first cancel's reset is in flight. The
// identity is checked in the same section (PR 4 gate, R4).
uint32_t Machine::setEffectGateLocked() {
    if (++_effectGateGen == 0) {
        _effectGateGen = 1;
    }
    _effectGate = _effectGateGen;
    return _effectGate;
}

bool Machine::controlEffectInFlight() const {
    Guard g(*this);
    return _effectGate != 0;
}

bool Machine::confirmControlEffect(uint32_t gate, const char* token, State expected) const {
    Guard g(*this);
    return gate != 0 && _effectGate == gate && liveTokenLocked(token) && stateOf(_live) == expected;
}

void Machine::endControlEffect(uint32_t gate) {
    Guard g(*this);
    if (gate != 0 && _effectGate == gate) {
        _effectGate = 0;
    }
}

CancelAction Machine::apiCancel(const char* token, uint32_t& gate) {
    gate = 0;
    Guard g(*this);
    if (!liveTokenLocked(token)) {
        return CancelAction::NotCurrent;
    }
    if (isTerminal(stateOf(_live)) || inState(_live, State::Cancelling)) {
        return CancelAction::None;
    }
    if (_effectGate != 0) {
        return CancelAction::NotCurrent;  // F1: another control's effect is pending; never replace its gate
    }
    bool fromAccepted   = inState(_live, State::Accepted);
    // C1: a job whose file has already closed (it opened one: Running, Paused or
    // AwaitingOperator, and no teardown is pending) has no close left to end a
    // Cancelling record, so it is cancelled at once. The machine effect is still the
    // reset, which ends the Hold, and the gate still stands until onReset.
    bool fileGone = !_teardown && inState(_live, State::Running, State::Paused, State::AwaitingOperator);
    _live.state         = static_cast<int8_t>(State::Cancelling);  // J15
    _live.cancel_origin = static_cast<int8_t>(CancelOrigin::Api);
    gate = setEffectGateLocked();  // B2: until the handler's effect ran or was skipped (a Reset: until onReset)
    if (fromAccepted) {
        endRecord(_live, State::Cancelled, now());  // J15a
        return CancelAction::ClearPendingRun;
    }
    if (fileGone) {
        _live.alarm = _live.pending_alarm;  // as J16, informational
        endRecord(_live, State::Cancelled, now());
    }
    return CancelAction::Reset;
}

// Set before the adapter requests the feedhold (spec 4.8.5); read at J12. Only
// for the record `token` names, and only while it is Running (PR 4 gate, R4).
bool Machine::apiPauseRequested(const char* token, uint32_t& gate) {
    gate = 0;
    Guard g(*this);
    if (!liveTokenLocked(token) || !inState(_live, State::Running) || _effectGate != 0) {
        return false;  // F1: also while another control's effect is pending (its gate is never replaced)
    }
    _live.api_pause_requested = 1;
    gate                      = setEffectGateLocked();  // B2: until the handler's effect ran or was skipped
    return true;
}

bool Machine::current(Record& out) const {
    Guard g(*this);
    if (_hasLive) {
        std::memcpy(&out, &_live, sizeof(Record));
        return true;
    }
    return false;  // RAM only: a ring entry exists only after a live record
}

bool Machine::findByClientJobId(const char* id, Record& out) const {
    if (id == nullptr || id[0] == '\0') {
        return false;
    }
    Guard g(*this);
    if (_hasLive && stateOf(_live) != State::None && std::strcmp(_live.client_job_id, id) == 0) {
        std::memcpy(&out, &_live, sizeof(Record));
        return true;
    }
    for (size_t i = _ringCount; i-- > 0;) {
        const Record& r = ringAt(i);
        if (std::strcmp(r.client_job_id, id) == 0) {
            std::memcpy(&out, &r, sizeof(Record));
            return true;
        }
    }
    return false;
}

bool Machine::findByToken(const char* token, Record& out) const {
    if (token == nullptr || token[0] == '\0') {
        return false;
    }
    Guard g(*this);
    if (_hasLive && std::strcmp(_live.token, token) == 0) {
        std::memcpy(&out, &_live, sizeof(Record));
        return true;
    }
    for (size_t i = _ringCount; i-- > 0;) {
        const Record& r = ringAt(i);
        if (std::strcmp(r.token, token) == 0) {
            std::memcpy(&out, &r, sizeof(Record));
            return true;
        }
    }
    return false;
}

State Machine::latchedFileEnd() const {
    Guard g(*this);
    return _hasLive && !isTerminal(stateOf(_live)) ? _fileEnd : State::None;
}

bool Machine::hasNonTerminal() const {
    Guard g(*this);
    return _hasLive && !isTerminal(stateOf(_live));
}

uint64_t Machine::bootId() const {
    return _bootId;
}

namespace {
Machine g_machine;  // constant-initialised: no constructor with side effects
}

Machine& instance() {
    return g_machine;
}

#if !(defined(ESP32) && ESP32)
// Host (tests, pausesim): no lock, no clock; a fixed boot id.
void boot() {
    g_machine.init(nullptr, 0x0000000000000001ULL);
}
#endif

}  // namespace JobRec
