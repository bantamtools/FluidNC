// Copyright (c) 2026 Bantam Tools
// Use of this source code is governed by a GPLv3 license (see LICENSE).
#pragma once

// Pure request rules for the Serama v2a protocol (d3 spec 4.7, 4.8, 4.10;
// ledger 1.3). No Arduino, WebServer or FreeRTOS dependency: WebUI/ApiV2.cpp
// parses a request with these helpers, takes a snapshot, asks for a decision
// and encodes the reply. Host-tested in tests/ApiV2RulesTest.cpp.
//
// Every parser takes a NUL-terminated C string (or an explicit length for the
// JSON body), never allocates, and rejects anything outside its grammar.
#include <cstddef>
#include <cstdint>

#include "JobRecord.h"

namespace ApiV2Rules {

enum class Code : int8_t {
    Ok = 0,
    BadRequest,
    MethodNotAllowed,
    ApiDisabled,
    Busy,
    Alarm,
    IdConflict,
    UploadMismatch,
    NoSpace,
    NotCurrent,
    NotOwner,
    OperatorActionRequired,
    UnknownJob,
    StartFailed,
    HistoryUnavailable,  // spec 4.3, 4.4: the RAM history cannot answer for an unknown id or token
    LowMemory,           //  R3.6: an upload refused at its start, memory short (503, Retry-After)
    Unavailable          // PD3: a transient 503 (detect-blind start); Retry-After 1
};
enum class Route : int8_t { Info, Files, Jobs, Job, JobCancel, JobPause, JobResume, Unknown };

// Ledger 1.3 verbatim: the HTTP-level `code` string, the HTTP status and the
// BT number. `busy` is internal tracker on Files (diag only) and internal tracker elsewhere. Ok
// gives {nullptr, 200, 0}; a value outside the enum gives {nullptr, 500, 423}
// (spec 4.10: any other 500 is internal tracker). history_unavailable is
// {"history_unavailable", 409, 450} on Job, Jobs, JobCancel, JobPause and
// JobResume (spec 4.3, 4.4); no other route answers it, so there it is
// the out-of-enum row. low_memory is {"low_memory", 503, 438} on Files only
// ( R3.6); elsewhere it is the out-of-enum row too. unavailable is
// {"unavailable", 503, 423} on Files, Jobs, JobCancel, JobPause and JobResume
// (PD3); elsewhere it is the out-of-enum row.
struct ErrorInfo {
    const char* code;
    int         http;
    int         bt;
};
ErrorInfo errorInfo(Code c, Route r);

// The Retry-After header (seconds) an error reply carries, or 0 for none:
// low_memory (UploadMemoryRules::kRetryAfterS) and unavailable (1, PD3).
uint32_t retryAfterSeconds(Code c);

// Exact match on the path part of the URI (the WebServer strips the query):
// no trailing slash, no path parameters, case-sensitive.
Route routeFor(const char* uri);

// ^[A-Za-z0-9._-]{1,64}$ (spec 4.8, ledger M4). "." and ".." pass.
bool validBareName(const char* s);
// Exactly 64 lowercase hex digits.
bool parseSha256Lower(const char* s, uint8_t out[32]);
// 8-4-4-4-12 hex, either case.
bool parseUuid(const char* s, uint8_t out[16]);
// "<16 lowercase hex>-<seq>": seq is 1..10 decimal digits, no leading 0, 1..UINT32_MAX
// (the whole uint32 seq formatToken writes; at most JobRec::kTokenMaxLen bytes in all).
bool parseToken(const char* s, uint64_t& boot_id, uint32_t& seq);
// Query form of `size`: 0|[1-9][0-9]*, at most 10 digits, <= UINT32_MAX.
bool parseSizeDecimal(const char* s, uint32_t& out);

enum class Method : int8_t { Get, Head, Post, Other };
// "GET", "HEAD", "POST" exactly (HTTP methods are case-sensitive); anything
// else, including "OPTIONS", is Other.
Method methodFromName(const char* name);

// Info and Job allow GET and HEAD ("GET, HEAD"); every mutation allows POST
// ("POST"). `allow` is the Allow header value for the route, also set when
// the method is allowed. Unknown: never allowed, allow nullptr (bare 404).
struct MethodDecision {
    bool        allowed;
    const char* allow;
};
MethodDecision decideMethod(Route r, Method m);

// Mutation header gate (4.7): X-Bantam-Api must be exactly "2"; Content-Type
// must be application/json (case-insensitive, parameters such as
// "; charset=utf-8" allowed) for every mutation except Files. Info and Job are
// not mutations and always pass; Unknown never passes.
bool mutationHeadersOk(Route r, const char* x_bantam_api, const char* content_type);
// The X-Bantam-Api part of that gate alone: the value is exactly "2" (no
// trimming, case or alternatives). The pairing routes use it too.
bool apiHeaderOk(const char* x_bantam_api);

// Flat JSON object: string and non-negative integer values only, keys unique
// (after unescaping) and non-empty, at most 8 members, body at most 512 bytes,
// no nesting, nothing after the object but whitespace. Strings are printable
// ASCII only: raw bytes 0x20-0x7E except '"' and '\', and the escapes \" \\ \/
// \b \f \n \r \t and \uXXXX for 0x20-0x7E. Keys are at most 23 bytes and
// string values at most 96 bytes after unescaping. Numbers are 0|[1-9][0-9]*
// below 2^53. On false, `out` is unspecified.
struct JsonField {
    char     key[24];
    char     str[97];
    uint64_t num;
    bool     is_num;
};
struct FlatJson {
    JsonField f[8];
    int       n;
};
bool             parseFlatJson(const char* body, size_t len, FlatJson& out);
const JsonField* field(const FlatJson& j, const char* key);
// The string member `key`, or nullptr when absent or a number.
const char* fieldStr(const FlatJson& j, const char* key);
// The number member `key` when present, a number and <= UINT32_MAX.
bool fieldU32(const FlatJson& j, const char* key, uint32_t& out);

// ============================================================ decisions (T7)
//
// Each decide* function is a straight-line walk of the spec's check order over
// a snapshot the adapter takes (under JobRec's critical section where it reads
// the record). Nothing here has a side effect: the adapter acts on the
// returned action, so a refused request changes nothing.

// From sys.state; the adapter maps ConfigAlarm to Alarm.
enum class MachineState : int8_t { Idle, Alarm, Other };

// Which record an error or success body carries (spec 4.10, M55).
//   Omit:    no `job` member.
//   Null:    `"job":null` (busy with no record: a jog, a bare $H or a hold).
//   Current: the live non-terminal record (busy, not_current, no-op replies).
//   Named:   the record the request named (the client_job_id's on a replay,
//            the token's on a terminal-token reply).
enum class JobRef : int8_t { Omit, Null, Current, Named };

// Longest bare name plus NUL; the firmware grammar is {1,64} (4.8, M4).
constexpr size_t kMaxBareName = 64;

// validBareName, not ending in '.' or ' ' (a 400 like any other bad path).
// FatFs drops a name's trailing dots and spaces, so such a name is an alias:
// "x.nc." is the file "x.nc", and "." and ".." name the SD root or its parent
// once "/sd/" is prepended. An alias cannot be an upload target, a start path
// or a cache key: the write would be invalidated under the other name.
bool validTargetName(const char* s);

// ---------------------------------------------------------------- start (4.8.3)

// The four required members of a start body, validated (the bad-request gate).
struct StartBody {
    char     client_job_id[37];  // canonical 8-4-4-4-12, lowercased
    char     path[kMaxBareName + 1];
    uint32_t size;
    uint8_t  sha256[32];
};
// true iff client_job_id is a UUID string, path a string passing
// validTargetName, size a number <= UINT32_MAX and sha256 64 lowercase hex.
// Other members are ignored. On false, `out` is unspecified.
bool startBodyValid(const FlatJson& j, StartBody& out);

struct StartSnapshot {                        // everything decideStart reads, taken by the adapter
    bool         api_enabled;                 // api_disabled gate
    bool         headers_ok;                  // bad-request gate: mutationHeadersOk(Route::Jobs, ...)
    bool         body_ok;                     // bad-request gate: parseFlatJson && startBodyValid
    bool         id_known;                    // row 1: the API ring holds this client_job_id
    bool         id_same_sha;                 // row 1: that record's sha256 == body sha256
    JobRec::Seen seen;                        // row 2: JobRec::Machine::seen (the seen-ID set)
    bool         ids_saturated;               // row 4: JobRec::Machine::idsSaturated
    bool         detect_blind;                // MediaGen::blind()
    bool         cache_hit;                   // row 3: UploadCache::lookup(path, size, sha256, media_gen)
    bool         cache_unused;                // row 3 (D12): that entry has backed no admitted start; read only when cache_hit
    bool         cache_fresh;                 // row 3 (D12 addendum): that entry was stamped with a newest seq
                                              // >= JobRec forgottenThrough(); read only when cache_hit and saturated
    bool         file_size_matches;           // row 3: stat("/sd/"+path) size == cached size
    bool         slot_busy;         // busy: the slot is held, or a live job record exists (any origin)
    MachineState machine;                     // busy, unlock, alarm, other
    bool         last_is_api_cancel_with_unlock_alarm;  // unlockEligible(most recent record)
};
enum class StartAction : int8_t {
    Reply,             // error reply: code, job
    Replay,            // 200 with the known record (row 1)
    ProceedToAccept,   // admit (apiAccept), then execute (spec 5.1)
    UnlockThenAccept   // clear the Alarm by the $X path (unlock rule, M50), then admit and execute
};
struct StartDecision {
    StartAction action;
    Code        code;              // meaningful when action == Reply, else Ok
    JobRef      job;               // body `job` member
    const char* detail = nullptr;  // the reply's `detail` when the rule names one, else the adapter's default
};
// Spec 4.3. After the api_disabled and bad-request gates, in this order:
//   row 1  ring record: same sha -> Replay, else 409 id_conflict;
//   row 2  seen-ID set: SameDigest -> 409 history_unavailable, OtherDigest or
//          OtherOrigin (a USB job's ID) -> 409 id_conflict (also inside a blind period);
//   row 4  ids_saturated, unless an exact, unused cache entry, uploaded
//          after every forgotten ID was admitted, outside a blind period
//          proves the start new (Amendment D12 and its upload-age addendum)
//          -> 409 history_unavailable;
//   blind  detect_blind (unknown id) -> 503 unavailable;
//   row 4  no exact cache match (miss, or size differs) -> 409
//          history_unavailable;
//   row 3  then busy, unlock, alarm, other as before; then proceed.
// The id checks come before every machine check. Admission and execute are
// the adapter's.
StartDecision decideStart(const StartSnapshot& s);

// Spec 6.2: the snapshot's detect_blind. The cache proof a start uses stands
// only if no blind period was open before the lookup or after the lookup and
// the stat, and the media generation the lookup matched under is still current
// after them. A card change or blind period that another task processed in
// between (the poller handles card-detect edges) makes the snapshot blind, so
// an unknown id is answered 503 unavailable; the seen and known id rows still
// answer first. The adapter reads blind_after and gen_after after the stat.
bool startProofBlind(bool blind_before, uint32_t gen_at_lookup, bool blind_after, uint32_t gen_after);

// GET /api/v2/job?client_job_id=X (spec 4.4): the ring holds X -> Found; X in
// the seen-ID set, or the set saturated -> HistoryUnavailable (409); else
// UnknownJob (404, authoritative history).
enum class LookupAction : int8_t { Found, HistoryUnavailable, UnknownJob };
LookupAction decideJobLookup(bool found, JobRec::Seen seen, bool ids_saturated);

// GET /api/v2/job?token=X (spec 5.1). The `detail` strings, verbatim.
inline constexpr char kDetailTokenAndId[]   = "give token or client_job_id, not both";
inline constexpr char kDetailNotAToken[]    = "token is not a job token";
inline constexpr char kDetailEarlierBoot[]  = "token is from an earlier power-on";
inline constexpr char kDetailUnknownToken[] = "unknown token";
// Today's default text for history_unavailable, shared (WebUI detailFor returns it too).
inline constexpr char kDetailHistoryUnavailable[] = "job history unavailable";

// The client_job_id branch's malformed detail (400), verbatim.
inline constexpr char kDetailNotAUuid[] = "client_job_id is not a UUID";
// The client_job_id branch's unknown id (404), verbatim.
inline constexpr char kDetailUnknownClientJobId[] = "unknown client_job_id";

// Row 1 and the branch choice, from how many URL query arguments carry each
// name: both -> Both (400, kDetailTokenAndId); token only -> ByToken, or
// TokenRepeated (400, kDetailNotAToken) when it occurs more than once;
// client_job_id only -> ById, or IdRepeated (400, kDetailNotAUuid) when it
// occurs more than once; neither -> Current (the no-argument read). Row 1
// applies whatever the two values or counts are. A repeated name is never
// answered from its first value.
enum class JobQuery : int8_t { Both, TokenRepeated, IdRepeated, ByToken, ById, Current };
JobQuery decideJobQuery(int tokenCount, int idCount);

struct TokenLookup {
    Code        code;    // Ok (found), BadRequest, UnknownJob or HistoryUnavailable
    const char* detail;  // one of the constants above; nullptr for Ok only
};
// Rows 2-6. parsed false -> {BadRequest, kDetailNotAToken}; OtherBoot ->
// {UnknownJob, kDetailEarlierBoot}; NotIssued -> {UnknownJob,
// kDetailUnknownToken}; Found -> {Ok, nullptr}; Evicted ->
// {HistoryUnavailable, kDetailHistoryUnavailable}.
TokenLookup decideTokenLookup(bool parsed, JobRec::SeqFind f);
// A query argument as the WebServer hands it over: true when `s` is non-null
// and its C string is all `len` bytes. urlDecode can put a NUL in the String
// (%00), and the bytes before it must not pass as the whole value: an
// argument that is not whole is malformed (400 with its branch's detail).
bool wholeQueryArg(const char* s, size_t len);
// wholeQueryArg(token, len), then parseToken, then m.findBySeq (only when
// both pass), then decideTokenLookup. `len` is the argument's length (the
// String's length() over HTTP). `out` is written only on Ok. No Record
// local: the caller supplies `out` (the HTTP scratch s.a).
TokenLookup lookupJobByToken(const JobRec::Machine& m, const char* token, size_t len, JobRec::Record& out);

// Unlock rule input (ledger M50): `r` is the most recent record
// (JobRec::current when nothing is live), an API job's (origin api), and is
// `cancelled` with cancel_origin api and error.alarm AbortCycle (3) or
// HomingFailReset (6). A legacy or menu job cancelled over the API does not
// qualify: the Alarm it leaves is not cleared by the next API start.
bool unlockEligible(const JobRec::Record& r);
// The start's read of the most recent record (JobRec::current into `out`, the HTTP scratch) and
// the unlock rule's input: unlockEligible(out), and the unlock still armed, read in the same
// critical section. An API cancel arms it; an alarm raised later with nothing live and no
// control in flight (a jog into a limit, a failed bare $H, a Ctrl-X during a jog) and any new
// admission clear it, so an old cancel never authorises clearing an alarm nobody acknowledged.
// Returns whether a record exists.
bool snapshotStartRecord(const JobRec::Machine& m, JobRec::Record& out, bool& unlock_eligible);

// ---------------------------------------------------------------- upload (4.8.2)

// The last 4 verified uploads, RAM only. Paths are bare names. Names compare
// case-insensitively for replacement and invalidation (the SD card is FAT, so
// "A.gcode" and "a.gcode" are one file) and exactly for lookup.
//
// Serialized (spec 8.2): the cache is touched from the HTTP, protocol and
// polling tasks, so every member takes `Lock` once, unnested, around RAM work
// only (no I/O, no logging inside). The device supplies a portMUX critical
// section (ApiV2.cpp), the pattern of JobRec::Platform; a null lock or null
// members mean no lock (host).
//
// Every invalidation also calls `invalidated` (spec 8.3): the device passes a
// function bumping JobRec's mutation epoch, so an API start whose cache hit an
// invalidation overtook is refused at apiAccept. It is called inside the lock,
// so it must be a plain atomic increment that takes no other lock.
class UploadCache {
public:
    static constexpr int kEntries = 4;
    struct Lock {
        void (*enter)();
        void (*exit)();
    };
    constexpr UploadCache() = default;
    explicit constexpr UploadCache(const Lock* lock, void (*invalidated)() = nullptr) : _lock(lock), _invalidated(invalidated) {}
    // Replaces an entry for the same file, else evicts the oldest. `epoch` is
    // the media generation the upload was verified under (MediaGen, spec 6.2).
    // `newest_seq_at_insert` is JobRec newestSeq() as the upload path read it
    // (D12 addendum: upload age, in seq units, PR 7 ruling 9); 0 is the oldest
    // possible, so an entry inserted without it never proves a start once the
    // set is saturated.
    void insert(const char* path, uint32_t size, const uint8_t sha[32], uint32_t epoch, uint32_t newest_seq_at_insert = 0);
    // true iff an entry matches path (exactly), size, sha and epoch (exactly:
    // an entry from another mount, a swapped card, is never found); *cached_size
    // is the entry's size, for the adapter's stat comparison; *used_out is its
    // `used` flag (Amendment D12); *newest_seq_out its newest_seq_at_insert.
    // No side effect.
    bool lookup(const char* path, uint32_t size, const uint8_t sha[32], uint32_t epoch, uint32_t* cached_size = nullptr,
                bool* used_out = nullptr, uint32_t* newest_seq_out = nullptr) const;
    // Amendment D12, the single-use proof: test-and-set of the exact match's
    // `used` flag. true only if an exact, unused entry was found and is now
    // marked used. unclaim clears the flag on the exact match if it is still
    // present. Neither is an invalidation (no drop, no epoch hook).
    bool claim(const char* path, uint32_t size, const uint8_t sha[32], uint32_t epoch);
    void unclaim(const char* path, uint32_t size, const uint8_t sha[32], uint32_t epoch) noexcept;
    // An attributed SD write touching `path`. Accepts a bare name, "/name" or
    // "/sd/name"; a path in a subdirectory (or LocalFS) touches no entry.
    void invalidate(const char* path);
    void clear();  // an unattributed write: card change, format, a directory delete
    int  size() const;

private:
    class Guard;
    // Every invalidation, attributed (`bare`, case-insensitive) or not
    // (nullptr: every entry), goes through here and nowhere else; an eviction
    // or a same-name replacement in insert() is not an invalidation. The
    // caller holds the guard.
    void drop(const char* bare);

    struct Entry {
        char     path[kMaxBareName + 1];
        uint32_t size;
        uint8_t  sha256[32];
        uint32_t epoch;
        uint32_t seq;   // insertion order; 0 == empty
        bool     used;  // Amendment D12: a start backed by this entry was admitted; false on insert
        uint32_t newest_seq_at_insert;  // D12 addendum: JobRec newestSeq() when the upload was inserted
    };
    // The index of the entry lookup, claim and unclaim match exactly, or -1. The caller holds the guard.
    int exact(const char* path, uint32_t size, const uint8_t sha[32], uint32_t epoch) const;

    Entry       _e[kEntries] {};
    uint32_t    _seq  = 0;
    const Lock* _lock = nullptr;
    void (*_invalidated)() = nullptr;
};

// The cache side of one SD mutation (spec 8.2), in the shape of the fsmut
// invalidate hook (Task 30): `a` and `b` are the paths the write touched (both
// endpoints of a rename; `b` null otherwise). A recursive write (a directory
// delete) or one with no path (null or empty: a write that cannot be attributed, a format)
// clears the cache; otherwise each endpoint is invalidated.
void applySdWrite(UploadCache& c, const char* a, const char* b, bool recursive);

// Amendment D12: the claim an admission-bound start (ProceedToAccept or
// UnlockThenAccept) takes on its cache entry before admission. `ids_saturated`
// is the value the start snapshot read. Saturated and not claimed (the entry
// was used or dropped since the lookup): `refuse`, answered as row 4 (409
// history_unavailable) with nothing changed. Not saturated: the result is not
// consulted (the flag is still set, so it is right by the time saturation
// latches). `claimed`: this request set the flag; only then does a refusal
// release it.
struct StartClaim {
    bool refuse;
    bool claimed;
};
StartClaim claimStartProof(UploadCache& c, const StartBody& b, uint32_t media_gen, bool ids_saturated);

// The cache proof of a start snapshot (spec 4.3 rows 3-4, 6.2, Amendment D12),
// the one place handleJobs and the tests build it: reads `blind` before the
// lookup, looks `b` up exactly under `media_gen` (cache_hit, cache_unused =
// the entry's flag is clear, cache_fresh = the entry was stamped with a
// newest seq >= `forgotten_through`, JobRec forgottenThrough() as the
// handler read it before the lookup), stats the card for the cached size
// (file_size_matches), then re-reads `blind` and `media_gen` after the lookup
// and the stat (detect_blind = startProofBlind), so a blind period or card
// change in between means the proof is not used. The adapter passes
// MediaGen::blind, MediaGen::current and its card stat.
struct StartProofSources {
    bool (*blind)();
    uint32_t (*media_gen)();
    bool (*file_size_is)(const char* bare, uint32_t size);
};
void fillStartCacheProof(StartSnapshot& s, const UploadCache& c, const StartBody& b, uint32_t media_gen, uint32_t forgotten_through,
                         const StartProofSources& src);
// Releases this request's claim (a no-op unless `claim.claimed`), for every
// refusal after the claim: the flag is set exactly when a start backed by the
// entry was admitted.
void releaseStartProof(UploadCache& c, const StartBody& b, uint32_t media_gen, const StartClaim& claim) noexcept;

// Owns a start's claim from the moment it is taken (second adversarial review
// C1): take() claims through claimStartProof and arms the guard only when this
// request set the flag; the destructor releases an armed claim, so every exit
// before admission (a refusal, the unlock route's refusals, an exception such
// as bad_alloc from the pin path) gives the entry back. disarm() after
// Accepted keeps it. Holds pointers only: no allocation, nothing throws, and a
// claim this request did not make is never released.
class StartClaimGuard {
public:
    StartClaimGuard(UploadCache& c, const StartBody& b, uint32_t media_gen) noexcept : _c(&c), _b(&b), _gen(media_gen) {}
    ~StartClaimGuard() { release(); }
    StartClaimGuard(const StartClaimGuard&)            = delete;
    StartClaimGuard& operator=(const StartClaimGuard&) = delete;

    StartClaim take(bool ids_saturated) noexcept;
    void       release() noexcept;  // now, if armed; then disarmed (never twice)
    void       disarm() noexcept { _armed = false; }
    bool       armed() const noexcept { return _armed; }

private:
    UploadCache*     _c;
    const StartBody* _b;
    uint32_t         _gen;
    StartClaim       _claim {};
    bool             _armed = false;
};

// apiAccept for a start holding the slot claim `slot` (spec 2.7) and `g`: Accepted disarms `g`
// (the flag stays set, whatever execute then does) and converts `slot` to the job; any refusal
// releases `g` at once.
JobRec::AcceptResult apiAcceptClaimed(const JobRec::SlotClaim& slot, StartClaimGuard& g, JobRec::Machine& m,
                                      const JobRec::ApiStart& start, const JobRec::LaunchSpec& launch, bool machine_idle,
                                      JobRec::Admission& out, JobRec::Record* snapshot = nullptr);

// The query of POST /api/v2/files, validated (4.8.2; sha256 mandatory, M6).
struct UploadQuery {
    char     path[kMaxBareName + 1];
    uint32_t size;
    uint8_t  sha256[32];
};
bool uploadQueryValid(const char* path, const char* size, const char* sha256, UploadQuery& out);

struct UploadSnapshot {
    bool         api_enabled;
    bool         headers_ok;  // mutationHeadersOk(Route::Files, ...)
    bool         query_ok;    // uploadQueryValid
    MachineState machine;
    bool         slot_busy;
    uint64_t     sd_free_bytes;
    uint32_t     size;
    uint32_t     heap_free;     // $Heap "free" at START (UploadMemoryRules)
    uint32_t     heap_largest;  // $Heap "maxblk" at START
};
// Ok, ApiDisabled, BadRequest, Busy, NoSpace or LowMemory, in that order
// ( R3.6: low memory is last, so a request that would fail for good gets
// that answer rather than a retry). Busy whenever
// the machine is not Idle, including any Alarm an API cancel leaves behind
// (4.8.2 as written; open question Q-D3-1). After a cancel from homing that
// Alarm is transient (about 0.5 s, H1 2026-09-25); see decideUploadStart.
Code decideUploadStart(const UploadSnapshot& s);

// Spec 6.2 and 8.1: the verdict when the upload's last byte is on the card.
// The adapter reads MediaGen::blind() and current() once, at finish.
struct UploadFinish {
    bool     writes_ok, size_ok, digest_ok, close_ok;
    uint32_t gen_at_open, gen_now;  // MediaGen::current() at open and at finish
    bool     detect_blind;          // MediaGen::blind() at finish
};
// Created: publish the cache entry (201). Mismatch: 422 upload_mismatch.
// Failed: a short write or a close failure. RetryLater: 503 unavailable,
// Retry-After 1, no cache entry (a blind period, or the media generation
// changed since open). Failed and Mismatch outrank RetryLater.
enum class UploadOutcome : int8_t { Created, Mismatch, Failed, RetryLater };
UploadOutcome decideUploadFinish(const UploadFinish& f);
// Spec 8.1: a failed upload never adds a cache entry. True only for Created.
bool uploadMayCache(UploadOutcome o);
// Spec 8.1: after a media generation change a failed upload's file is left
// alone, since the same name may now be another card's file. True only when
// the generation is the one the file was opened under (exact, wrap-safe).
bool cleanupMayDelete(uint32_t gen_at_open, uint32_t gen_now);
// The 422 detail: "size mismatch; got <hex>" or "sha256 mismatch; got <hex>",
// <hex> the received bytes' SHA-256 in 64 lowercase hex. Cut to n - 1 bytes,
// always terminated (n > 0).
void uploadMismatchDetail(char* out, size_t n, bool size_mismatch, const uint8_t digest[32]);

// ---------------------------------------------------------------- control (4.8.5)

enum class Control : int8_t { Cancel, Pause, Resume };

// {token}: the member is a string that parseToken accepts. `token` points
// into `j`. Other members are ignored.
bool controlBodyValid(const FlatJson& j, const char*& token);

struct ControlSnapshot {
    bool   api_enabled;
    bool   headers_ok;
    bool   body_ok;
    bool   token_found;         // token_find == JobRec::SeqFind::Found
    bool   token_is_live;       // the token names the live non-terminal record
    bool   token_terminal;      // the token's record is terminal
    bool   live_exists;         // a non-terminal record exists, of any origin (spec 3.1)
    int8_t live_state;          // its JobRec::State
    bool   live_api_resumable;  // its api_resumable
    JobRec::SeqFind token_find;  // snapshotControl: findBySeq's answer for the token (NotIssued when the
                                 // token is null). decideControl reads it only when !token_found:
                                 // Evicted -> 409 history_unavailable, anything else -> 404 unknown_job.
};
// Fills the token_* and live_* members from the lookups the adapter made.
// `live` is only read when live_exists.
void fillControlSnapshot(ControlSnapshot& s, bool token_found, const JobRec::Record& token_rec, bool live_exists,
                         const JobRec::Record& live);

// The one snapshot both halves of a control decide on (request time in the
// adapter, dequeue time in runQueuedControl), so they cannot drift: parses
// `token` with parseToken and reads it with JobRec::Machine::findBySeq into
// `token_rec` (the sequence rule, spec 3.2; a null token is NotIssued), the
// live non-terminal record into `live`, and fills every token_* and live_*
// member. The two reads are two critical sections: when the second finds the
// token's own record (the same seq), it replaces the first, so a job that ended
// between them is decided as ended. The gate members (api_enabled, headers_ok,
// body_ok) are the caller's.
void snapshotControl(const JobRec::Machine& m, const char* token, ControlSnapshot& s, JobRec::Record& token_rec,
                     JobRec::Record& live);

enum class ControlAction : int8_t {
    Reply,        // error reply: code, http, job
    ReplyRecord,  // success reply with the named (terminal) record
    DoCancel,     // JobRec::apiCancel(token), then act on its CancelAction
    DoPause,      // JobRec::apiPauseRequested(token), then request the feedhold
    DoResume,     // cycle start
    NoOpRecord    // success reply with the current record, nothing changes
};
struct ControlDecision {
    ControlAction action;
    Code          code;  // Ok unless action == Reply
    int           http;  // status for every action
    JobRef        job;   // body `job` member
};
// An unknown token follows the sequence rule (spec 3.2), as the token read
// does: token_find Evicted is 409 history_unavailable; OtherBoot and NotIssued
// are 404 unknown_job. Every other branch is unchanged.
ControlDecision decideControl(Control c, const ControlSnapshot& s);

// Dequeue-time revalidation (spec 5.3). Runs on the protocol task when an
// apiControlEvent is dequeued: takes the claim `handle` names (JobRec
// controlHandle; a stale handle takes nothing), rebuilds the
// snapshot from the record as it is now (the request gates passed when it was
// queued), decides with decideControl, and runs the record side of DoCancel
// (apiCancel) and DoPause (apiPauseRequested, before the hold). Every other
// decision changes nothing. `effect` is the machine action the caller must
// then take, in this order after the record moved.
enum class ControlEffect : int8_t {
    None,
    ClearPendingRun,  // apiCancel ended an Accepted record: drop the queued post-homing run
    Reset,            // apiCancel moved the record to Cancelling (or Cancelled, C1): mc_reset
    FeedHold,         // DoPause: protocol_do_feedhold with sync=false
    CycleStart        // DoResume: protocol_do_cycle_start
};
struct QueuedControl {
    bool            taken;     // false: the claim is gone (a reset released it); nothing ran
    ControlDecision decision;  // set only when taken
    ControlEffect   effect;
    uint32_t        gate;      // the control-effect gate the mutation set (JobRec, B2); 0: none
    char            token[JobRec::kTokenMaxLen + 1];  // the identity the decision was made for
};

// The two halves runQueuedControl composes, and nothing else calls in
// production (PR 4 gate, R4): exposed so a test can run another task's
// transitions between them. decideQueuedControl takes the claim and decides on
// a snapshot; applyQueuedDecision runs the record mutation for DoCancel and
// DoPause with the decided token, which the mutation checks under the same
// critical section that changes the record, and sets `effect`. When the record
// no longer matches (the token's job ended, or a pause target left Running),
// nothing changes: `decision` becomes the NotCurrent reply and `effect` None.
struct QueuedDecision {
    QueuedControl q;
};
QueuedDecision decideQueuedControl(JobRec::Machine& m, int handle);
// Pairing (spec 4.7): decideQueuedControl asks this, once the claim is taken
// and before anything is decided, whether the control's issuer may still act
// (auth_gen and client_id from the claim). false drops it: the decision is
// the NotCurrent reply, nothing mutates and no effect runs, so a running job
// keeps running. Null (the host default) admits every claim. The device
// installs it once at boot, before the polling tasks start; it runs on the
// protocol task only.
using IssuerCheck = bool (*)(uint32_t authGen, const char* clientId);
void setIssuerCheck(IssuerCheck fn);
void           applyQueuedDecision(JobRec::Machine& m, QueuedDecision& d);
// Second review, B2: the check immediately before the machine effect, under the guard: q.effect
// when q's gate is still set and q.token still names the live record in the state the effect
// needs (FeedHold: Running; Reset: Cancelling, or Cancelled for a job whose file had already
// closed (C1); ClearPendingRun: the cancelled record itself),
// else None (the job ended meanwhile, or a reset cleared the gate). CycleStart has no gate (see
// runQueuedControl); it is CycleStart only while JobRec::Machine::confirmResume holds (the token's
// record is still Paused and api_resumable, and no operator hold is latched), else None.
ControlEffect confirmQueuedEffect(const JobRec::Machine& m, const QueuedControl& q);

// The protocol task's whole handling of a dequeued control (spec 5.3, second review B2):
// decide, run the identity-checked mutation (which sets the gate when it succeeds), confirm,
// then call act(effect) with no lock held, unless the confirmed effect is None. The gate is
// cleared by an RAII guard when the effect is skipped, when act throws, and after act returns
// for every effect but Reset. A Reset's act is mc_reset(), which only raises rtReset; the
// reset itself (protocol_do_late_reset -> stopJob, then protocol_reset -> onReset) runs later
// on the protocol task, and onReset clears the gate (third review, F2). So after a Reset act
// returns the guard is disarmed and the gate stands until that onReset: no start can be
// admitted between job A's stopJob and the onReset that would then cancel it. Every raise of
// rtReset reaches onReset, or (the hard/soft-limit alarm wait, which drops a pending rtReset)
// leaves the machine in Alarm, refusing every admission, until the next reset, which does.
// Returns the control with `effect` the one confirmed.
// A resume takes no gate: it mutates no record, and no successor can be admitted before its
// cycle start. A Paused or AwaitingOperator record implies the machine is in Hold, Hold is not
// Idle, and admit and apiAccept refuse a machine that is not Idle; only the cycle start (or a
// reset or alarm) takes the machine out of Hold. The record itself can leave Paused on another
// task meanwhile (onLineError / onReadError from the poller end it), so the cycle start may
// release a Hold that no longer has a job, but never acts on a successor's.
template <class Act>
QueuedControl runQueuedControl(JobRec::Machine& m, int handle, Act&& act) {
    QueuedDecision d = decideQueuedControl(m, handle);
    applyQueuedDecision(m, d);
    struct GateEnd {
        JobRec::Machine& m;
        uint32_t         gate;
        bool             armed;
        ~GateEnd() {
            if (armed) {
                m.endControlEffect(gate);
            }
        }
    } end { m, d.q.gate, true };
    d.q.effect = confirmQueuedEffect(m, d.q);
    if (d.q.effect != ControlEffect::None) {
        act(d.q.effect);
        if (d.q.effect == ControlEffect::Reset) {
            end.armed = false;  // F2: onReset clears it, once the reset has run
        }
    }
    return d.q;
}
// The same with no machine action (host tests).
QueuedControl runQueuedControl(JobRec::Machine& m, int handle);

// Third review, F1: the whole mutation -> confirm -> effect interval runs on the protocol task
// only. protocol_handle_events() is also pumped from other tasks (protocol_execute_realtime()
// from the [ESP222] checksum handler on wifi_task, and legacy command paths), so the
// apiControlEvent handler is dispatchQueuedControl with `onProtocolTask` the task-identity
// check. Off the protocol task it takes nothing, mutates nothing and acts on nothing: it marks
// the claim deferred (JobRec deferControl; a stale handle marks nothing) and returns at once,
// sending nothing back into the event queue, so the pump that dequeued it ends when its queue
// is empty. On the protocol task it first runs every older deferred control, then this one.
// drainDeferredControls is the protocol task's own pass (protocol_handle_events, on that task
// only): it runs each deferred claim once, oldest first, through runQueuedControl, which takes
// and so frees its slot. At most kControlSlots claims exist, so at most that many are deferred;
// a reset releases them as it releases queued ones (their generation makes the handle stale).
// Returns how many were run.
template <class Act>
int drainDeferredControls(JobRec::Machine& m, Act&& act) {
    int n = 0;
    for (int h = m.takeDeferredControl(); h >= 0; h = m.takeDeferredControl()) {
        runQueuedControl(m, h, act);
        ++n;
    }
    return n;
}
template <class Act>
QueuedControl dispatchQueuedControl(JobRec::Machine& m, int handle, bool onProtocolTask, Act&& act) {
    if (!onProtocolTask) {
        m.deferControl(handle);
        return QueuedControl { false, { ControlAction::Reply, Code::Ok, 0, JobRef::Omit }, ControlEffect::None, 0, {} };
    }
    if (m.hasDeferredControls()) {
        drainDeferredControls(m, act);  // dequeued earlier than this one
    }
    return runQueuedControl(m, handle, act);
}

// ============================================================ encoding (T8)
//
// Bounded JSON encoders for every v2a reply body (spec 4.8.1, 4.8.4, 4.10).
// They write into a caller buffer and never allocate; the adapter streams the
// result. Field order and names follow the spec exactly. Numbers are
// integers only, printed with snprintf; there are never floats.
//
// Strings are escaped so the output is always valid JSON: '"' and '\' are
// backslash-escaped, valid multi-byte UTF-8 (the U+2713 completion prefix of
// an observed legacy path) passes through unchanged, and a control byte or an
// invalid UTF-8 byte is written as '?'. That keeps the worst-case expansion
// at 2x, so every reply fits in 1 KB (spec 4.8).

// Bounded writer. `cap` is the size of `buf` including the terminating NUL:
// at most cap - 1 bytes are written and buf[len] is always NUL when cap > 0.
// A write that does not fit sets `overflow` and writes nothing further; the
// adapter answers 500 on overflow (never a truncated body).
struct Out {
    char*  buf;
    size_t cap;
    size_t len;
    bool   overflow;
};

constexpr size_t kReplyCap = 1024;  // spec 4.8: no reply exceeds 1 KB (HTTP and $Job/Status)
constexpr size_t kInfoCap  = 1280;  // GET /api/v2/info and $Api/Info (ruling 4); job replies keep kReplyCap

// info.features (spec 8), in its order. Strings are only ever added.
inline constexpr const char* kFeatures[] = { "operation_slot",  "control_any_origin", "usb_jobs",
                                             "job_token_lookup", "run_checks_file",   "usb_info",
                                             "skip_mark",        "mark_after_motion", "line_integrity",
                                             "usb_start_token",  "sync" };
constexpr size_t             kFeatureCount = sizeof(kFeatures) / sizeof(kFeatures[0]);

// d2's comment vocabulary version (semver), reported as info.dialect.comments
// (Q-OUT10). Must equal "comment_vocab" in the vendored
// tests/generated/comment-vocabulary.json (test dialectMatchesVendoredVocab).
extern const char* const kCommentVocabVersion;
constexpr int            kMaxPathInfo  = 68;   // limits.max_path: "/sd/" + 64 (spec 4.8)
constexpr size_t         kMaxDetail    = 128;  // error body `detail`, cut at a UTF-8 boundary
constexpr size_t         kMaxInfoField = 64;   // each info string, cut at a UTF-8 boundary, so info fits kInfoCap

// A config string's copy for info (fix wave C3), taken under the config string lock: at most
// kMaxInfoField + 1 bytes and a NUL. The extra byte is the one encodeInfo's UTF-8 cut reads, so the
// copy encodes exactly as the live string would. A null src copies as "".
constexpr size_t kInfoFieldCopy = kMaxInfoField + 2;
void             copyInfoField(char (&dst)[kInfoFieldCopy], const char* src, size_t len);

// A job record (4.8.4 `job` object), or `null` when r == nullptr.
//   client_job_id: null unless non-empty (any origin; only API and USB records have one, PR 7
//     ruling 11); sha256: null unless has_sha256.
//   ended_ms: null when 0. outcome: the terminal state name, else null (plan decision 11).
//   error: null unless error_code, alarm or fw_error is set (plan decision 12);
//     code/bt_code from the job error.code (ledger 1.3), a line error (no code,
//     fw_error set) is code null with "internal tracker"; fw_error and alarm are null when 0;
//     detail is null (the record carries no text).
//   pause: {instruction|null, api_resumable} in paused and awaiting_operator, else null.
void encodeJob(Out& o, const JobRec::Record* r);
// The history object (spec 9.2):
// {"state":"authoritative"|"indeterminate","reason":null|"evicted","lineage":"<boot_id, 16 lowercase hex>","reset_gen":0}.
// reason is "evicted" exactly when indeterminate; reset_gen is always 0.
struct History {
    bool     indeterminate;  // JobRec::historyIndeterminate() (ids_saturated only)
    uint64_t lineage;        // boot_id
};
void encodeHistory(Out& o, const History& h);
// The History a reply reports (spec 9.2): m.historyIndeterminate() and m.bootId().
// WebUI/ApiV2.cpp takes it with this at the start of every request and again
// after apiAccept; tests/ApiV2ProjectionTest.cpp builds each reply's history
// the same way.
History historyFor(const JobRec::Machine& m);
// {"job":<record|null>,"machine_state":"<state_name()>"[,"history":{...}]} (M55,
// M59; spec 9.2). h == nullptr writes no history member.
void encodeEnvelope(Out& o, const JobRec::Record* r, const char* machine_state, const History* h);

// fw_error value that encodes as null in the error body.
constexpr int32_t kNoFwError = INT32_MIN;
// 4.10 error body: {"status":"error","code","bt_code","fw_error","detail"[,"job"][,"machine_state"][,"history"]}.
// `detail` (nullptr -> "") is cut to kMaxDetail bytes at a UTF-8 boundary.
// `job` is written only when include_job (null when job == nullptr); machine_state
// only when non-null. `history` only for UnknownJob and HistoryUnavailable with
// h non-null (PD4), and the code overrides h's flag: HistoryUnavailable always
// writes indeterminate, UnknownJob always authoritative; h supplies only the
// lineage. Every other error body is unchanged, so the F0-01..F0-21
// transcripts stay valid. UnknownJob and HistoryUnavailable bodies never carry a
// job (include_job false): the widest detail, machine_state and history fit
// 1023 bytes only without one (pinned by historyErrorBodiesFitTheReplyBuffer).
void encodeError(Out& o, Code c, Route route, int32_t fw_error_or_min, const char* detail, const JobRec::Record* job,
                 bool include_job, const char* machine_state, const History* h);

// GET /api/v2/job's reply body for query `q` into `o` (spec 4.2: $Job/Status sends these bytes, PR 7
// ruling 16); returns the HTTP status. Both, TokenRepeated, IdRepeated: 400 with their details.
// ByToken: lookupJobByToken(m, arg, len, a). ById: wholeQueryArg and parseUuid, else 400
// kDetailNotAUuid; then the lowercase canonical id, m.lookupClientJobId(id, a) (the record into
// `a`, the seen-ID entry and the saturation, in one section), and decideJobLookup (404 kDetailUnknownClientJobId; 409 kDetailHistoryUnavailable).
// Current: current(b). A record reply is encodeEnvelope(o, rec, machine_state, &h); an error is
// encodeError(o, code, Route::Job, kNoFwError, detail, nullptr, false, nullptr, &h). `len` is the
// argument's length as delivered (the String's over HTTP, the line's over USB), never recomputed.
// Ruling 17: when the body overflows `o`, `o` is rewritten as the 500 "reply too large" body
// (WebUI sendOut's) and 500 is returned, so HTTP and USB agree even then. No Record local: the
// caller supplies `a` and `b` (the HTTP request scratch, or UsbJobs' statics).
int encodeJobRead(Out& o, const JobRec::Machine& m, JobQuery q, const char* arg, size_t len, const char* machine_state, const History& h,
                  JobRec::Record& a, JobRec::Record& b);

// GET /api/v2/info (4.8.1). A null string encodes as "" except model
// ("unknown"), cfg_sha256 (null) and comments_vocab (kCommentVocabVersion).
struct InfoFields {
    const char* fw;
    const char* git;
    const char* model;
    const char* dev;
    const char* boot_id;
    const char* cfg_name;
    const char* cfg_board;
    const char* cfg_meta;
    const char* cfg_sha256;  // normalised 64 lowercase hex, or nullptr (not hashed)
    const char* comments_vocab;
    uint64_t    sd_free_bytes;
    int         ws_port;
    int         completion_marking;
    int         api_enabled;
    const History* history;  // nullptr: no history member (spec 9.2)
    // v2b. While enforcing, the full form reports the device kid, auth "bts1",
    // pair_open false and mode "enforcing". Otherwise (the zero default, open
    // mode) it is the v2a form: kid null, auth "none", pair_open 0.
    bool        enforcing = false;
    const char* kid       = nullptr;  // used only when enforcing
    // The pairing window is open now (a bool while enforcing, 0/1 in open mode),
    // and the machine can show a code (an OLED), which adds "code" to pair_flows.
    bool        pair_open = false;
    bool        code_flow = false;
    // $Api/Info (spec 7.2): kid is f.kid in both modes, and verbose_errors follows api_enabled.
    // False (the network forms): kid is null in open mode, and there is no verbose_errors member.
    bool show_identity  = false;
    int  verbose_errors = 0;  // config->_verboseErrors; written only with show_identity
    // Ruling 7: false writes "sd_free_bytes":null. Only $Api/Info sets it false.
    bool sd_free_known = true;
};
// features lists kFeatures in order (the minimal form, HttpRules::minimalInfoJson, has none). With
// show_identity (the $Api/Info form) kid is f.kid in both modes and "verbose_errors":0|1 follows
// api_enabled; the mode fields are the network form's for f.enforcing. The history member, when
// present, is the last member of the object. Every form fits kInfoCap - 1 bytes with the widest
// strings and history (pinned by infoBudgetsForJsonEscaping); write it into an Out of kInfoCap.
void encodeInfo(Out& o, const InfoFields& f);

// mDNS TXT (PROTOCOL 11.12): whether the wifi task writes the pairing keys
// (auth, kid, mode, pair) now. A change of the window (open != lastOpen) is
// written at once. A write the SDK refused (retryPending) is retried on the
// first pass kTxtRetryMs after the last attempt, so a persistently failing
// mDNS is not called on every pass.
constexpr uint64_t kTxtRetryMs = 1000;
bool               pairTxtDue(bool open, bool lastOpen, bool retryPending, uint64_t now, uint64_t lastAttemptMs);

// The pairing TXT state the wifi task keeps (fix round 1). attempt() records
// the attempt first (the window value, the time, a retry pending), then runs
// write(open): true clears the retry. An exception out of write (a kid copy
// or an SDK allocation that fails) is contained here, leaving the retry
// pending and paced like a refusal, so it never reaches the wifi task's
// auth-sweep catch (which would re-arm the WebSocket sweep).
struct PairTxtSync {
    bool     lastOpen = false;
    bool     retry    = false;
    uint64_t triedMs  = 0;

    bool due(bool open, uint64_t now) const { return pairTxtDue(open, lastOpen, retry, now, triedMs); }

    template <class Write>
    void attempt(bool open, uint64_t now, Write&& write) noexcept {
        lastOpen = open;
        triedMs  = now;
        retry    = true;
        try {
            retry = !write(open);
        } catch (...) {
            // stays pending; due() retries it kTxtRetryMs from now
        }
    }
};

// ---------------------------------------------------------------- identity (4.4)

// dev = hex(SHA-256("serama-dev" || mac))[0:16], lowercase.
void deriveDevId(const uint8_t mac[6], char out[17]);
// HashFS stores a digest as quoted uppercase hex ("\"ABC...\""). Exactly a
// quote, 64 hex digits (either case) and a quote gives true and 64 lowercase
// hex; anything else gives false and out[0] = NUL.
bool normalizeHashFsDigest(const char* hashfs, char out[65]);
// profile_id when it is non-empty and the config is hashed, else "unknown" (4.4, B3).
const char* resolveModel(const char* profile_id, bool config_hashed);
// 16 lowercase hex digits, zero-padded.
void formatBootId(uint64_t id, char out[17]);

}  // namespace ApiV2Rules
