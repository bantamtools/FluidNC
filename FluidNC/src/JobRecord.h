// Copyright (c) 2026 Bantam Tools
// Use of this source code is governed by a GPLv3 license (see LICENSE).
#pragma once

// Pure job record state machine for the Serama v2a protocol (d3 spec 4.9,
// ledger M53). No Arduino, FreeRTOS or WebUI dependency: the lock and the
// clock are injected through Platform, so the whole table is host-tested
// (tests/JobRecordTest.cpp). The device platform lives in JobRecordEsp.cpp.
//
// RAM only (simplification design 3): nothing is persisted, nothing is
// restored at boot, and no transition makes a store call. A reboot starts
// with an empty ring, an empty seen-ID set and a new boot id.
//
// Every file run, whatever its origin, gets one record and one token, and takes
// a ring slot (spec 1.3 item 2): the ring holds the last kRingSize jobs of this
// boot, of every origin. The hooks are one-line calls at the firmware sites
// named in spec 4.9; each is a single transition under the platform's critical
// section and is a no-op when the record is not in that row's From set.
#include <atomic>
#include <cstddef>
#include <cstdint>

#include "MarkKind.h"  // JobRec::RemovedMark
#include "Types.h"  // ::State, the system state the operation slot's release reads

namespace JobRec {

enum class State : int8_t {
    None = 0,
    Accepted,
    Homing,
    Running,
    Paused,
    AwaitingOperator,
    Cancelling,  // non-terminal
    Succeeded,
    SucceededNoMarker,
    Truncated,
    Failed,
    HomingFailed,
    OpenFailed,
    Cancelled  // terminal
};
bool        isTerminal(State s);
const char* stateName(State s);  // ledger 1.4 strings: "accepted" ... "cancelled"; None -> nullptr

enum class Origin : int8_t { Api = 0, Legacy = 1, Menu = 2, Usb = 3 };  // "api" | "legacy" | "menu" | "usb"
enum class CancelOrigin : int8_t { None = 0, Api = 1, Machine = 2 };  // null | "api" | "machine"
enum class ErrCode : int8_t { None = 0, OpenFailed, OpenFailedAfterHoming, HomingFailed, SdReadError, Alarm };
// Machine::findBySeq's answer (spec 5.1 rows 3 to 6).
enum class SeqFind : int8_t { Found, OtherBoot, NotIssued, Evicted };

constexpr int32_t kAlarmNone = 0, kAlarmAbortCycle = 3, kAlarmHomingFailReset = 6;
constexpr size_t  kRingSize = 8;
// The last seq a boot issues (final review, M). Once it has been issued, admit and apiAccept
// refuse (busy) rather than wrap into a token issued earlier this boot.
constexpr uint32_t kSeqMax = UINT32_MAX;

// Seen-ID set (spec 4.2, 4.1): the last kSeenIds admitted IDs, API and USB, of this boot, RAM
// only, never persisted. An entry is the 16-byte client_job_id and an 8-byte digest: for an API
// start the first 8 bytes of the file's sha256 (all zero if an admitted start somehow carried
// none; API starts always do), for a USB start the first 8 bytes of SHA-256(path as sent). Each
// entry is tagged with its origin in a parallel array (SeenTag), so SeenEntry keeps its layout.
constexpr size_t kSeenIds = 64;
struct SeenEntry {
    uint8_t id[16];
    uint8_t digest[8];
};
static_assert(sizeof(SeenEntry) == 24, "seen-ID entry is 24 bytes");
// OtherOrigin: the ID is in the set under the other tag (PR 7 ruling 7), whatever the digest. An
// API digest and a USB digest are not comparable.
enum class Seen : int8_t { Unknown, SameDigest, OtherDigest, OtherOrigin };
// The origin a seen-ID entry was admitted under.
enum class SeenTag : uint8_t { Api = 0, Usb = 1 };

// Machine::lookupClientJobId's answer: the three facts of a by-UUID read, from one section.
struct IdLookup {
    bool found     = false;          // the live record or a ring entry has the id (copied out)
    Seen seen      = Seen::Unknown;  // the seen-ID entry for the id, looked up as seen() does with a zero digest
    bool saturated = false;          // idsSaturated()
};

// Spec 4.1 rows 1b-1g (1a is the caller's parse; Malformed answers a query it should have refused).
enum class UsbRow : uint8_t { Malformed, BootChanged, BaselineAhead, Replay, IdConflict, HistoryUnavailable, Busy, Claimed };
// What Machine::usbStartRows reads: the start's baseline, its ID and its path digest.
struct UsbStartQuery {
    uint64_t       boot_id;        // the baseline's
    uint32_t       seq;            // the baseline's; 0: no job admitted this power-on
    const char*    client_job_id;  // lowercase canonical, not nil
    const uint8_t* digest;         // 8 bytes: SHA-256(path as sent)[0:8]
};
// What Machine::admitUsb installs beside admit's record.
struct UsbStart {
    const char*    client_job_id;
    const uint8_t* digest;  // 8 bytes, as the query's
    uint32_t       size;    // the stat's
};

// "<16 lowercase hex boot_id>-<decimal uint32 seq>": the longest token, without its NUL. One
// width everywhere (final review, M): Record::token, ControlCmd::token, QueuedControl::token,
// formatToken and ApiV2Rules::parseToken all hold or accept the whole uint32 seq.
constexpr size_t kTokenMaxLen = 16 + 1 + 10;

// Writes the token of (boot_id, seq) into `out`, which holds kTokenMaxLen + 1 bytes: the record's
// own form, and $Job/Start's [JOBSTART:...] line's (design 1). Pure: no lock, no state.
void formatToken(char* out, uint64_t boot_id, uint32_t seq);

struct Record {                  // POD, ledger M53
    char     path[97];           // bare API name (<= 64) or legacy SD path cut to <= 96 bytes
    char     client_job_id[37];  // "" for non-API
    char     token[kTokenMaxLen + 1];  // "<16 hex boot_id>-<decimal seq>", formatToken
    char     instruction[65];    // pause.instruction, "" when none
    uint8_t  sha256[32];
    uint32_t size;
    uint32_t seq;
    int8_t   state, origin, cancel_origin, error_code;
    uint8_t  has_sha256, path_truncated, api_pause_requested, api_resumable;
    int32_t  pending_alarm, alarm, fw_error, line;
    int32_t  progress_permille;
    uint32_t started_ms, ended_ms;  // ended_ms 0 == null
};

// Owned control slots (spec 5.3). An API pause, resume or cancel is queued to
// the protocol task as the index of one of these slots; the slot owns the
// command until the protocol task takes it, the HTTP handler releases it after
// a failed send, or a reset releases them all. RAM only, under the critical
// section. `token` carries boot_id (its first 16 hex digits).
constexpr int    kControlSlots = 4;
// A control handle packs the slot (low kControlSlotBits) with the claim's
// generation (the rest). A handle is >= 0; -1 means no claim. takeControl and
// releaseControl act only on the claim whose generation matches, so an event
// that outlived a reset can never take or release a newer claim of its slot.
constexpr int kControlSlotBits = 2;
static_assert(kControlSlots == 1 << kControlSlotBits, "the slot fits the handle's low bits");
constexpr uint32_t kControlGenMask = 0x1FFFFFFFu;  // the generation part of a non-negative int
constexpr int      controlHandle(int slot, uint32_t gen) {
    return static_cast<int>(((gen & kControlGenMask) << kControlSlotBits) | static_cast<uint32_t>(slot));
}
constexpr int controlSlotOf(int handle) {
    return handle & (kControlSlots - 1);
}
constexpr uint32_t controlGenOf(int handle) {
    return static_cast<uint32_t>(handle) >> kControlSlotBits;
}
struct ControlCmd {
    char   token[kTokenMaxLen + 1];
    int8_t control;  // ApiV2Rules::Control
    // Pairing (spec 4.7): the auth generation read before the request's gate
    // ran, and the client that signed it (16 hex digits; empty when unsigned).
    // Read at dequeue by the issuer check (ApiV2Rules::setIssuerCheck).
    uint32_t auth_gen;
    char     client_id[17];
};
static_assert(sizeof(Record::token) == kTokenMaxLen + 1, "a record token holds the longest formatted token and its NUL");
static_assert(sizeof(ControlCmd::token) == sizeof(Record::token), "a control token and a record token have one width");

struct ApiStart {
    const char*    client_job_id;
    const char*    path;
    uint32_t       size;
    const uint8_t* sha256;
    // The card generation and the path pin come from the start's LaunchSpec (spec 2.7 step 2).
    // Machine::mutationEpoch() as read before the cache lookup (spec 8.3): apiAccept refuses
    // (MutationReserved) when an invalidation or a reservation release has happened since.
    uint32_t mutation_epoch = 0;
};

// Path pin and mutation reservations (spec 8.3). Every SD mutation reserves the
// paths it will change before its I/O and releases them after the I/O and the
// cache invalidation. A reservation is refused while it covers the pinned path
// (the file an admission will open); an admission is refused while a granted
// reservation covers its path. Both checks run under the critical section, so
// neither side can pass its check and act after the other installed its claim.
constexpr int kMutationSlots = 4;
// A pin or a reserved path is kept in a fixed buffer of this many bytes (no heap
// under the section). A longer path keeps its first kMutationPathMax bytes, cut
// the same way on both sides, and is compared in that form: fail-safe, since a
// path that covers another still covers it after the cut, so no writer slips
// past a cut pin and a cut reservation still blocks its file's admission. Long
// paths sharing their first kMutationPathMax bytes compare equal (over-blocked).
// A long admission is admitted.
constexpr size_t kMutationPathMax = 128;
// Final review, M: the longest input path a mutation or a pin is compared by. A longer one
// is treated as unattributed, decided before the critical section is entered (fail closed):
// as a reserved path it covers every pin and conflicts with every writer; as a pin it is
// covered by every writer (as a '~' pin is). So nothing under the section scans more than
// this many bytes of a caller's path. fsmut applies the same bound.
constexpr size_t kMutationInputMax = 255;
// The paths one mutation changes, canonical ("/sd/..."): `a` the target of a delete, write-open
// or format, or a rename's source; `b` a rename's destination, else nullptr. `recursive` covers
// every path beneath each (a directory delete or rename, a format of "/sd"). A null or empty `a`
// is a write that cannot name its paths: it covers every pin. Pins and reserved paths are compared
// as FatFs reads them: a backslash read as '/', runs of separators collapsed, no trailing '/', and
// no trailing dots or spaces in any component.
struct MutationPaths {
    const char* a;
    const char* b;
    bool        recursive;
};
// True iff a mutation of `reserved` (and, when `recursive`, everything beneath it) changes
// `pinned`: the two are equal, or `reserved` is an ancestor of `pinned` ending on a '/'
// boundary. ASCII case-insensitive (the card is FAT). False when either is null.
bool pathCovers(const char* reserved, bool recursive, const char* pinned);
// A pin with a component containing '~' (a possible 8.3 short-name alias, "$SD/Run=/LONGNA~1.GCO")
// may name any long file, so while it stands every SD writer conflicts with it, and a held writer
// of any path refuses its admission (review Minor 1, the pin side of PR 4 gate R2). The '~' is
// looked for on the complete path, before the cut (second review, B1).
// A mutation handle packs the slot and the claim's generation exactly as a control handle does
// (controlHandle), so a stale or double release can never free a newer claim of its slot.
static_assert(kMutationSlots == kControlSlots, "mutation handles share the control handle packing");

// The identity a launcher holds between admission and execute (spec 5.1, 5.5).
// gen is the admission generation (0 == none); seq is the admitted record's seq.
// "Current" means the latest admission of this boot with no reset since
// (onReset bumps the generation, spec 5.5). It stays true after the job goes
// terminal, until the next admission or reset; a launch queued for an earlier
// job, or from before a reset, can never open a file.
struct Admission {
    uint32_t gen = 0;
    uint32_t seq = 0;
};

// What execute re-checks before opening (spec 8.4): the card generation the start's
// step 2 read (spec 2.7), for every SD start whatever its origin (has_media), and, for an
// API start only, the size its cache proof vouched for (has_size). A LocalFS start records
// no media check.
struct Fingerprint {
    uint32_t media_gen = 0;
    uint32_t size      = 0;
    bool     has_size  = false;
    bool     has_media = false;
};

// The media_gen of a launch with no medium to record (a LocalFS launch).
// MediaGen::current() starts at 1, so 0 is never a real generation.
constexpr uint32_t kNoMediaGen = 0;

// The launch state (spec 2.7 step 3, 3.1): what a start's step 2 prepared, installed with its
// admission in the same critical section. RAM only, fixed buffers, copied with memcpy.
constexpr size_t kLaunchPathMax = 264;  // a 255-byte name plus the longest mount prefix, "/littlefs" (ruling 6)
enum class LaunchFs : uint8_t { LocalFs = 0, Sd = 1 };
using RemovedMark = MarkKind;  // the mark step 2 removed (ruling 2: one mark kind, MarkKind.h)
// OpenAfterHome: homing ended (Homing::done, which may run on wifi_task while it pumps events);
// only the protocol loop takes it and opens (final review F2).
enum class LaunchPhase : uint8_t { None = 0, Ready, AwaitingHome, OpenAfterHome };
struct LaunchSpec {                       // what step 2 prepared; copied into the launch state at install
    char        path[kLaunchPathMax + 1];  // canonical: "/sd/..." or "/littlefs/..."
    LaunchFs    fs;
    RemovedMark removed;
    uint32_t    media_gen;  // the generation read under the lock in step 2; kNoMediaGen for LocalFs
};
// A copy of the launch state, for host tests and the debug report.
struct LaunchView {
    LaunchPhase phase;
    Admission   handle;
    LaunchSpec  spec;
    bool        plottingBegan;
};
// What the protocol loop takes from the launch state (spec 2.7 step 4): the handle and what step 2
// prepared. About 280 bytes: a static scratch in firmware, never a local on a tight stack.
struct LaunchTicket {
    Admission  handle;
    LaunchSpec spec;
};
// takeLaunch's answer. None: no Ready launch. Dropped: a Ready launch whose handle is stale or
// whose record left Accepted; its phase is now None. Abandoned (ruling 18): the machine was not
// Idle; the record ended open_failed (J4). Open: open the file now. Home: home first; the phase
// is AwaitingHome until homing ends. takeOpenAfterHome answers None, Dropped, Abandoned (not Idle:
// the record ended as the open after homing, J5) or Open.
enum class LaunchTake : uint8_t { None, Dropped, Abandoned, Open, Home };

// What execute observed immediately before the open (spec 8.4), read outside the
// critical section: MediaGen::current(), and the size of the file the open will use.
// size_known false: the file could not be stat'ed (missing, no card).
struct ExecCheck {
    uint32_t media_gen;
    bool     size_known;
    uint32_t size;
};
// Ok: the launch may open the file. Stale: `a` is not the current admission, or its
// record left Accepted/Homing; nothing changed. Mismatch: the media generation or the
// size differs from the admitted fingerprint; the record was ended open_failed.
enum class ExecResult : int8_t { Ok, Stale, Mismatch };

// ApiOrigin: admit() was called with Origin::Api or Origin::Usb, an origin with its own install:
// apiAccept, admitUsb. admit never makes one.
// JobActive also covers teardownPending().
// MutationReserved: a granted mutation reservation covers the path (spec 8.3); answered as the
// existing busy refusal.
// NoSlot (spec 2.7 step 1): the caller's claim is not the held slot (refused, freed or converted);
// answered as the existing busy. Checked after the other busy refusals, so they keep their result.
// Changed (spec 2.7 step 3): since the claim or step 2, the reset epoch moved, a reboot became
// pending, or (an SD start) the card generation moved or a blind period is open; answered busy.
// Checked after NoSlot and before the pin and epoch checks.
// InvalidId (admitUsb only): the USB start's client_job_id or digest cannot key the seen-ID set (its
// rows refuse that as Malformed first). Refused before the section: nothing is spent.
enum class AdmitResult : int8_t { Admitted, MachineNotIdle, JobActive, ApiOrigin, MutationReserved, NoSlot, Changed, InvalidId };

// The operation slot (spec 2.1-2.3): at most one operation runs at a time. RAM only, never
// persisted. Every claim, release and query is one critical section of Machine. A claim is
// made only from Free; its holder marks it done when its own work has returned, and the
// protocol loop frees it (releaseSlotIfQuiet) once the machine is quiet as well.
enum class SlotOwner : uint8_t { Free = 0, Job, Channel, Request, Menu, Card, Startup };
enum class SlotLabel : uint8_t { None = 0, Setting, Gcode, File, Upload, Pairing, Menu, Prep, Macro, WifiSetup, Startup };
const char* slotOwnerName(SlotOwner o);  // "free" "job" "channel" "request" "menu" "card" "startup"
const char* slotLabelName(SlotLabel l);  // "" "setting" "gcode" "file" "upload" "pairing" "menu" "prep" "macro" "wifi_setup" "startup"

// Who asks for the slot. A Channel owner is the channel object and its slot generation
// (Channel::slotGen()), so a channel that was retired and replaced at the same address is
// another owner. A Job owner is never asked for: admission converts a held claim (Task 7).
struct SlotWho {
    SlotOwner   owner   = SlotOwner::Free;
    const void* channel = nullptr;  // SlotOwner::Channel only
    uint32_t    gen     = 0;        // SlotOwner::Channel only: Channel::slotGen()
    static SlotWho ofChannel(const void* ch, uint32_t gen) {
        SlotWho w;
        w.owner   = SlotOwner::Channel;
        w.channel = ch;
        w.gen     = gen;
        return w;
    }
    static SlotWho of(SlotOwner o) {  // Request, Menu, Card, Startup
        SlotWho w;
        w.owner = o;
        return w;
    }
};

// The machine states the slot may be freed in: Idle, Alarm, ConfigAlarm, CheckMode.
bool slotStateQuiet(::State s);

// What the protocol loop observed, outside the critical section, before releaseSlotIfQuiet.
// A launch waiting is not sampled here: the slot's done reads the launch state under the lock.
struct SlotQuiet {
    bool    plannerEmpty;  // plan_get_current_block() == nullptr
    bool    eventsEmpty;   // uxQueueMessagesWaiting(event_queue) == 0
    ::State state;         // sys.state; "quiet" is slotStateQuiet(state), "idle" is State::Idle
};

// What the protocol loop takes at the finish (spec 9.5, 2.3, K6): the job's end, copied out of the
// record's critical section so the mark is renamed after it. About 285 bytes: a static in
// firmware, never a local on a tight stack.
struct FinishTicket {
    Admission  handle;   // the job's: the launch's handle (the launch state is kept until release); {} when none
    State      outcome;  // the latched outcome written, or the K6 end state
    bool       mark;     // write ✓: Finished, marking on, outcome Succeeded or SucceededNoMarker, the launch on SD
    LaunchSpec spec;     // the launch's canonical path and generation (spec 9.5); zeroed when no launch state matches
};
// None: nothing ended. Finished: the latched outcome was written (Idle, drained). AlarmEnded (K6,
// ruling 6): the machine is quiet in Alarm or ConfigAlarm and the job was ended with no mark.
enum class FinishTake : uint8_t { None, Finished, AlarmEnded };

struct SlotInfo {
    SlotOwner owner;
    SlotLabel label;
    bool      done;            // stored: a Job owner's done is computed only at release
    bool      startupPending;  // the startup lines wait for the slot (K5)
};

// NotHeld: the slot was Free. Held: not done or not quiet; nothing changed. Freed: the slot is
// Free. FreedForStartup: freed, and a deferred Startup claim was installed in its place.
enum class SlotRelease : uint8_t { NotHeld, Held, Freed, FreedForStartup };

// The release's first phase (F3): the held claim the loop may free, taken under the lock only
// when its owner is already done. `id` 0 means no candidate. `arm` is the claim's arming count,
// which a renewal bumps, so a claim renewed (and done again) after the candidate was taken is
// not the same candidate.
struct SlotCandidate {
    uint32_t id  = 0;
    uint32_t arm = 0;
};

struct Platform {  // all members may be null (host, pre-boot)
    void (*enter)();  // critical section around every transition
    void (*exit)();
    uint32_t (*now_ms)();
};

// MutationReserved: a granted mutation reservation covers pin_path, or the mutation epoch moved
// since the start read it (spec 8.3); answered as the existing 409 busy.
// NoSlot: as AdmitResult::NoSlot, answered as the existing 409 busy.
// Changed: as AdmitResult::Changed, answered as the existing 409 busy.
// IdSeen (spec 4.1, PR 7 ruling 8): the start's client_job_id is in the seen-ID set under any tag,
// so another install of it (a USB job, on the protocol task) came after the start's step 0.
// Checked after NoSlot and before Changed; nothing changes. handleJobs re-runs the ID rows.
enum class AcceptResult : int8_t { Accepted, NotIdle, MutationReserved, NoSlot, Changed, IdSeen };

// Result of an API cancel: what the adapter must do after the record moved.
// NotCurrent: the token does not name the live record (it ended, and another
// may have been admitted, since the cancel was decided); nothing changed.
enum class CancelAction : int8_t { None, ClearPendingRun, Reset, NotCurrent };

class SlotClaim;

class Machine {
public:
    // Resets RAM state. `last_seq`: the seq taken as already issued this boot (0 at boot;
    // a host test starts near the cap with it).
    void init(const Platform* p, uint64_t boot_id, uint32_t last_seq = 0);

    // Hooks (spec 4.9). Each is one transition under enter()/exit(); no-op if not in the From set.
    // J1 api, as ONE critical section: validate (no non-terminal record, no teardown, the ID not
    // yet seen), claim the next seq, insert the seen ID (tag Api), install the record. NotIdle: machine_idle
    // is false (checked before the section) or a non-terminal record or teardown exists.
    // `out` is set only when the record is installed (Accepted); every refusal leaves it {} (gen 0), consumes no seq and inserts no seen ID.
    // `snapshot`, when given, receives a copy of the installed record taken inside that same
    // section (state Accepted), so the 202 body cannot show a later state; untouched on refusal.
    // Spec 8.3, in the same section: MutationReserved when s.mutation_epoch is not the current
    // mutationEpoch() or a granted reservation covers the pin (launch.path, an SD launch only);
    // on success the pin is installed. Every refusal changes nothing.
    // Spec 2.7: `claim` is the start's held prep claim. NoSlot, after the busy refusals and
    // before the epoch and pin checks, when it is not the held slot; then IdSeen (ruling 8), when
    // s.client_job_id is a usable key already in the seen-ID set under any tag; then Changed (see
    // AdmitResult); on success, in the same section, the fingerprint takes launch's medium
    // (has_media for an SD launch, its media_gen) and s.size, the launch state becomes
    // {Ready, out, launch, plotting not begun}, and the slot becomes {Job, out, Prep, not done,
    // a fresh id}, so the claim goes stale.
    AcceptResult apiAccept(const SlotClaim& claim, const ApiStart& s, const LaunchSpec& launch, bool machine_idle, Admission& out,
                           Record* snapshot = nullptr);
    // J1 for the Legacy and Menu launchers (spec 5.1), under the critical section. Origin::Api and
    // Origin::Usb are refused with ApiOrigin before anything else (the API start is apiAccept only,
    // the USB start admitUsb only). Requires the machine Idle (the caller's machine_idle, checked
    // first) and no non-terminal record; on success installs an Accepted record, consumes a seq
    // and sets `out`. A refusal changes
    // nothing, consumes no seq and leaves `out` {} (gen 0). `recordPath` is the record's path
    // (cut to 96 bytes); `launch` is what step 2 prepared. An SD launch pins launch.path: a granted
    // reservation covering it refuses with MutationReserved, and success installs the pin, as
    // apiAccept; a LocalFS launch pins nothing. No mutation-epoch check (a launcher has no cache
    // proof). `claim`, NoSlot, Changed, the fingerprint's medium (no size check), the launch
    // state and the conversion: as apiAccept.
    AdmitResult admit(const SlotClaim& claim, Origin o, const char* recordPath, bool machine_idle, Admission& out,
                      const LaunchSpec& launch);
    // Spec 4.1 rows 1b-1g and the start's claim, in ONE critical section (K10), first match wins:
    //   null field, or an id uuidKey refuses              -> Malformed
    //   q.boot_id != bootId()                             -> BootChanged
    //   q.seq > newest issued seq                         -> BaselineAhead
    //   the id seen with tag Usb and the same digest      -> Replay
    //   the id seen with tag Api, or another digest       -> IdConflict
    //   not seen, and forgottenThrough() > q.seq          -> HistoryUnavailable
    //   !machine_idle, jobActiveLocked(), seq exhausted, or claimSlot's refusal (slot held,
    //     startupPending, rebootPending)                  -> Busy
    //   otherwise: the slot is claimed for `who` with label Prep, claimId = its id -> Claimed
    // claimId is 0 on every answer but Claimed. Nothing else changes on any answer.
    // replaySeq (design 1), when not null: on Replay only, the seq of the admission that inserted
    // the matched seen-ID entry (its token is formatToken(bootId(), seq)), read in the same
    // section, so it holds after the ring has dropped that record; 0 on every other answer.
    UsbRow usbStartRows(const UsbStartQuery& q, const SlotWho& who, bool machine_idle, uint32_t& claimId,
                        uint32_t* replaySeq = nullptr);
    // The USB install (spec 4.1, 2.7 step 3): admit's refusals and effects, in admit's order and one
    // section, with origin Usb, u.client_job_id, u.size, has_sha256 0, and the seen-ID insert with tag
    // Usb, u.digest and the new seq. No row is re-checked (K10), so the contract is the caller's:
    // u.client_job_id and u.digest must be the id and digest of the query usbStartRows checked and
    // answered Claimed for, and `claim` the claim it returned. The seen set changes only at an
    // install, and an install needs the slot that claim holds, so the rows still hold here.
    AdmitResult admitUsb(const SlotClaim& claim, const UsbStart& u, const char* recordPath, bool machine_idle, Admission& out,
                         const LaunchSpec& launch);
    // Bumped by every onReset (spec 2.7 step 1: a claim records it; the install refuses when it
    // moved). Monotonic for the boot.
    uint32_t   resetEpoch() const;
    // A copy of the launch state. Host tests only (about 290 bytes by value); no firmware caller.
    LaunchView launchView() const;

    // The launch phases (spec 2.7 step 4), each one critical section with no I/O, heap or logging.
    // Every terminal path of an admitted, unopened job sets the phase to None in the section that
    // ends it (ruling 13): J3 (onFileOpened), J4/J5 for the current handle, onReset, apiCancel's
    // J15a, onAlarm's J19a and onHomingFailed's J6/J19. The path, the removed mark and the
    // generation stay until the job's slot is freed (K4), for the rollback.
    // takeLaunch: a Ready launch whose handle is current and whose record is Accepted is taken:
    // `out` is filled; when `idle` is false the record ends open_failed (J4) and the answer is
    // Abandoned (ruling 18); otherwise Home when wantHome and the launch is on SD (phase
    // AwaitingHome), else Open (phase None). A Ready launch that is stale or whose record left
    // Accepted is Dropped (phase None, `out` untouched). Anything else is None, an AwaitingHome
    // or OpenAfterHome launch included: homing's end publishes the one, takeOpenAfterHome takes the other.
    LaunchTake takeLaunch(bool wantHome, bool idle, LaunchTicket& out);
    // Lock-free: true while the phase is Ready or OpenAfterHome (an atomic written with the
    // phase), so a protocol pass with no launch for it takes no section. A change made
    // concurrently is seen on the next pass.
    bool launchReadyHint() const { return _launchReady.load(std::memory_order_relaxed); }
    // Homing's end (Homing::done, on the protocol task or on wifi_task pumping events): an
    // AwaitingHome launch whose handle is current and whose record is Homing becomes
    // OpenAfterHome: true. It opens nothing and ends nothing. False, with no change, otherwise.
    bool onHomingDone();
    // The protocol loop's take of an OpenAfterHome launch. Its handle current and its record
    // Homing: `out` filled, phase None, and Open; or, when `idle` is false (an alarm or a door
    // since homing ended), the record ends as a failed open after homing (J5) and Abandoned. A
    // stale one: phase None, Dropped. Any other phase: None, no change.
    LaunchTake takeOpenAfterHome(bool idle, LaunchTicket& out);
    // Homing that did not start (K11): an AwaitingHome launch for `a` goes to None: true.
    bool dropAwaitingHome(const Admission& a);
    // The unwind guard's clear: the launch for `a`, in any phase, goes to None.
    void dropLaunch(const Admission& a) noexcept;
    // Plotting began (spec 9.4): the job's file handed out its first line, or ended (ruling 4).
    // For the launch's own handle: plottingBegan, and the removed mark is forgotten.
    void notePlottingBegan(const Admission& a);
    // The rollback at release (spec 9.4): `c` is the held Job slot's current candidate, and its
    // launch has a removed mark, plotting never began and the phase is None.
    bool rollbackPending(const SlotCandidate& c) const;
    // As rollbackPending; then copies the spec to `out` and forgets the mark (taken once).
    bool takeRollback(const SlotCandidate& c, LaunchSpec& out);
    // Execute's re-check (spec 5.5, 8.4), one critical section. Stale, with no change, unless `a`
    // is the current admission and its record is Accepted or Homing (Stale wins over Mismatch).
    // Mismatch when the fingerprint disagrees with `now` (has_media: every SD start; has_size:
    // an API start only):
    // has_media and a different media_gen, or has_size and the size unknown or different. A Mismatch ends the record
    // as a failed open: J4 from Accepted (error OpenFailed), J5 from Homing (error
    // OpenFailedAfterHoming). Ok: the launch may open the file; J3 (onFileOpened) makes the
    // transition. `now` is read by the caller before the call: no I/O here.
    ExecResult beginExecute(const Admission& a, const ExecCheck& now);
    // a.gen != 0 and `a` is the latest admission of this boot, with no reset since. Stays true
    // after the job goes terminal, until the next admission or onReset.
    bool isCurrent(const Admission& a) const;
    // The live record's state when `a` is current, else None. One critical section, no copy.
    State admittedState(const Admission& a) const;
    // The admitted fingerprint; false unless current. JobLaunch::execute reads it once: has_media
    // (every SD start) decides the media lock and the card checks, has_size (an API start) the size.
    bool fingerprint(const Admission& a, Fingerprint& out) const;
    // J2 (ruling 14): only for the launch's own handle `a`, current, with the phase AwaitingHome
    // and the record Accepted. Another job's handle or a bare $H moves nothing. True iff the
    // record moved to Homing: false when an apiCancel (J15a) or a reset dropped the launch after
    // takeLaunch, and the caller then starts no homing cycle.
    bool         onHomingStarted(const Admission& a);
    // J3. True iff the record moved to Running: `a` is current and the
    // record is Accepted or Homing. False (and no change) when a reset or a later admission
    // retired `a`, or the record left Accepted/Homing (reset, API cancel, J19a) after
    // beginExecute: the caller must then destroy the just-opened InputFile with no events (F11).
    bool         onFileOpened(const Admission& a);
    // The end of a job's teardown (spec 5.6): called as the last statement of ~InputFile for a
    // job instance. Clears teardownPending() iff `a` is the admission whose open began it (gen and
    // seq equal, gen != 0), whether or not `a` is still current (a reset during the run retires
    // the handle, but its file is still open). A no-op for any other admission, including the
    // display-only Admission{} (PD11, Review Focus 4).
    // C1 backstop, for that same record only (never a successor): a closed file leaves no
    // non-terminal record that only a file event could end. After a reset since the open
    // (`a` no longer current): J16-J18, as the stopJob that missed the file. Otherwise Running
    // with a latched file-end outcome stays Running (spec 9.5: takeFinish ends it at the drain),
    // and Running without one ends truncated; Cancelling ends cancelled; Paused and
    // AwaitingOperator stay held (the machine is in Hold) with truncated latched if no outcome
    // was, so the resume and then the finish end them.
    void         onFileClosed(const Admission& a);
    // True from a successful onFileOpened(a) until onFileClosed(a): the job's InputFile is open
    // or being torn down.
    bool         teardownPending() const;
    // admit and apiAccept refuse (JobActive / NotIdle) while teardownPending(), so at most one
    // job file is open at a time and the single teardown slot is sound.
    // A reset (spec 5.5, PD9): Accepted or Homing -> Cancelled, cancel_origin Machine, alarm =
    // the latched pending_alarm (informational, as J16). Always bumps the admission generation,
    // so every handle taken before the reset is stale, and releases every control slot, so a
    // control queued before the reset does nothing when its event is dequeued. C1: any other
    // non-terminal record with no teardown pending (its file closed, or a Cancelling record that
    // never opened one) ends as J16-J18 classify it. A record whose teardown is pending is left
    // to its file (stopJob, or onFileClosed after this reset). A latched file-end outcome is
    // cleared (spec 9.5: a reset before the finish leaves no mark). One critical section, no blocking.
    void         onReset();
    // J4 / J5, an execute's own failed open (spec 5.5): act only while `a` is the current
    // admission. False, with no change, when a reset or a later admission retired
    // `a`, so a pending execute can never end a newer job. True otherwise: J4 ends an Accepted
    // record open_failed, J5 a Homing one (J19: Cancelling -> cancelled); either is a no-op
    // outside its From set.
    bool         onImmediateOpenFailed(const Admission& a);
    bool         onOpenAfterHomingFailed(const Admission& a);
    // J6, or J19 while Cancelling; no-op for HomingFailReset (the reset path cancels). When it ends
    // the record it also drops that record's launch (ruling 13): true when it dropped one.
    bool         onHomingFailed(int32_t alarm);
    void         onLineError(int32_t fw_error, int32_t line);         // J7
    void         onReadError(int32_t fw_error);                       // J8
    // J9-J11, latched (spec 9.5): from Running, Paused or AwaitingOperator the outcome is latched
    // beside the record (the first one stands; never on the wire) and the record keeps its state.
    // takeFinish writes it once the motion has drained.
    void         onFileEnd(bool saw_program_end, bool ended_midline);
    void         noteProgress(int32_t permille, int32_t line);        // plan decision 14
    void         onHoldSettled();                                     // J12; api_resumable = requested && no operator hold (ruling 12)
    void         onPauseInstruction(const char* text);                // J13
    // J14: Paused / AwaitingOperator -> Running, a latched file-end outcome kept (spec 9.5: the
    // machine runs out the final moves; takeFinish ends the record at the drain). On any live
    // non-terminal record, whatever its state, the operator-hold latch and api_pause_requested are
    // cleared first (ruling 12).
    void         onResumed();
    // An operator joined, or asked for, a hold of the live job: a sync feed hold (the machine
    // button, the feed-hold pin, '!' from any channel: at protocol_do_feedhold's entry and after its
    // drain, and where the '!' and the pin post the event), the safety door opening, an M0 before
    // its hold, and the OLED button's deferral during parking. On a live non-terminal record: latch
    // the operator hold; if the record is already Paused, api_resumable = 0 (the operator joined the
    // hold). Otherwise nothing. Any task; never from an ISR.
    void         onOperatorHoldRequested();
    // protocol_do_feedhold returned without holding (ConfigAlarm, Alarm, CheckMode, SafetyDoor,
    // Sleep, Homing, the show_limits return, a jog's cancel). sync: clear the operator-hold latch;
    // !sync: clear api_pause_requested.
    void         onFeedholdIgnored(bool sync);
    // The operator-hold latch, read under the critical section (host tests).
    bool         operatorHoldLatched() const;
    // The finish (spec 9.5, 2.3, K6), one critical section, no I/O, heap or logging; `out` is a copy.
    // Finished: the live record is Running with a latched file-end outcome, its file is closed, no
    // control effect is in flight, and `q` is drained (planner and event queue empty) in Idle:
    // the record ends with the latched outcome and the latch is cleared. out.mark: `marking`, the
    // outcome Succeeded or SucceededNoMarker, and the launch state of the live record's seq on SD
    // (no such launch state: no mark, out.spec zeroed).
    // AlarmEnded (K6, ruling 6): drained in Alarm or ConfigAlarm, file closed, no effect in flight,
    // and either a Running, Paused or AwaitingOperator record with a latch (ended as stopJob
    // classifies it, J17 or J18) or a Homing record whose launch waits for homing (homing_failed
    // with the noted alarm; its launch dropped). No mark.
    // None otherwise, with nothing changed (out untouched).
    FinishTake   takeFinish(const SlotQuiet& q, bool marking, FinishTicket& out);
    // Host tests only (finding 6): no firmware path leaves a running record without its own launch
    // state. h.gen 0: the launch state is zeroed; otherwise its handle becomes `h`.
    void         setLaunchHandleForTest(const Admission& h);
    // J17a (+ J19a, which drops the launch); true when J19a ended the record, any origin.
    // With no live non-terminal record: when no control effect is in flight, the unlock arming
    // is cleared (a later alarm is not the cancel's); while one is, an API-cancelled record that
    // ended with no alarm takes this one (its own reset's, raised in the final moves).
    bool         onAlarm(int32_t alarm, bool input_file_registered);
    // The machine entered Alarm without an alarm being raised (Homing::run_cycles when the
    // kinematics cannot home): disarms the start's unlock, as onAlarm does with nothing live. Any
    // task; one critical section.
    void         onAlarmEnteredDirectly();
    void         onStopJob();                                         // J16-J18
    // The API controls' record side (PR 4 gate, R4). `token` is the identity the control was
    // decided for; it is checked under the same critical section that changes the record, so a
    // control decided for job A can never act on a job B admitted in between.
    // apiCancel: NotCurrent, with no change, unless `token` names the live record; then J15, and
    // J15a when Accepted (None for a record already terminal or cancelling). C1: a Running,
    // Paused or AwaitingOperator record whose file has closed (no teardown pending) goes straight
    // to Cancelled; the action is still Reset (it ends the Hold) and the gate is set as usual.
    // A cancel that moves the record (ClearPendingRun or Reset) also sets the control-effect gate
    // below, in the same section, and writes its id to `gate` (0 when no gate was set). `gate` is
    // required, so no caller can set a gate nobody owns (third review, F3). While a gate is set
    // (another control's effect is pending) a cancel that would move the record is NotCurrent
    // and a pause is false, with no change: a gate is never replaced (third review, F1). A cancel
    // that moves the record clears a latched file-end outcome (spec 9.5), and arms the unlock
    // (see current(Record&, bool&)).
    CancelAction apiCancel(const char* token, uint32_t& gate);
    // Sets api_pause_requested iff `token` names the live record and it is Running: true, and the
    // control-effect gate is set as for a cancel. False, with no change, otherwise; the caller
    // then asks for no hold.
    bool         apiPauseRequested(const char* token, uint32_t& gate);

    // Control effect in flight (second review, B2). Set by a successful apiCancel or
    // apiPauseRequested, under the guard of that mutation, with a fresh nonzero id; while it is
    // set admit() answers JobActive and apiAccept() NotIdle (the existing busy replies), so the
    // machine effect that follows the mutation (feedhold, reset, dropped run) cannot land on a
    // job admitted after it. RAM only. Cleared by endControlEffect(id), which the protocol-task
    // handler runs once the effect ran or was skipped, on every way out but one: after a Reset
    // effect it leaves the gate to onReset(), which clears it when the reset has run (third
    // review, F2). A clear names its id, so a late clear never ends a newer gate.
    // confirmControlEffect: true iff the gate `gate` is still set and `token` still names the
    // live record in state `expected`, read under the guard immediately before the effect.
    bool controlEffectInFlight() const;
    bool confirmControlEffect(uint32_t gate, const char* token, State expected) const;
    void endControlEffect(uint32_t gate);
    // The check immediately before an API resume's cycle start, under the guard: `token` names
    // the live record, it is Paused and api_resumable, and no operator hold is latched.
    bool confirmResume(const char* token) const;

    // Control slots (spec 5.3), each one critical section; none blocks, so the reset path may
    // call them. claimControl copies `c` into a free slot and stamps it with a new generation:
    // the packed handle (controlHandle), or -1 when all kControlSlots are held (nothing
    // changes). takeControl copies the claim out and frees it; false (and `out` untouched) when
    // the handle's slot is free, holds a later claim, or the handle is negative. releaseControl
    // frees exactly the claim `handle` names (a failed send); idempotent, and a no-op on a later
    // claim of the slot. releaseAllControls frees every slot; onReset calls it. No slot call
    // touches the record, the ring, the seen-ID set or their flags.
    int  claimControl(const ControlCmd& c);
    bool takeControl(int handle, ControlCmd& out);
    void releaseControl(int handle);
    void releaseAllControls();
    // Deferred controls (third review, F1). An apiControlEvent dequeued by a pump on another
    // task (protocol_handle_events() reached from wifi_task) is not taken there: deferControl
    // marks the claim `handle` names as deferred and leaves it held (false, nothing marked, for
    // a stale or negative handle). takeDeferredControl, on the protocol task, unmarks the oldest
    // deferred claim (lowest generation) and returns its handle, which the caller then runs as
    // a dequeued control (takeControl frees it); -1 when none is deferred. A deferred claim is
    // still a claim: every release (releaseControl, releaseAllControls, onReset) and every
    // takeControl drops its mark, so at most kControlSlots are ever deferred and a reset leaves
    // none. hasDeferredControls is a lock-free hint for the protocol task's per-pass check: a
    // mark made concurrently is seen on the next pass.
    bool deferControl(int handle);
    int  takeDeferredControl();
    bool hasDeferredControls() const { return _ctlDeferredCount.load(std::memory_order_relaxed) != 0; }

    // Mutation reservations (spec 8.3), each one critical section with no I/O, heap or logging.
    // reserveMutation copies `p` into a free slot: the packed handle (controlHandle shape), or -1
    // when a path of `p` covers the pinned path (pathCovers, `p.recursive`), when `p` conflicts with
    // a held reservation, or when all kMutationSlots are held; a refusal changes nothing. Writers
    // exclude writers (PR 4 gate, R1): two reservations conflict when either is unattributed, or
    // an endpoint of one equals an endpoint of the other, or is its ancestor on a side that is
    // recursive. A non-recursive parent does not cover its child (the mkdir -p of a write-open
    // under its own reservation), and one reservation's own endpoints never conflict. The pin is the admitted file from admission until
    // onFileOpened(a) succeeds or the admission ends (the record goes terminal, or a reset or a
    // later admission retires it). releaseMutation frees exactly the claim `handle` names and
    // then bumps mutationEpoch(); a stale, double or negative handle is a no-op (no bump).
    // onReset does NOT release reservations: each belongs to a writer on another task that is
    // still mid-write after a Ctrl-X, and must hold until that writer releases it.
    int  reserveMutation(const MutationPaths& p);
    void releaseMutation(int handle);
    // The same predicate as reserveMutation, taking no slot: would `p` touch the pinned path or
    // conflict with a held reservation?
    bool mutationWouldConflict(const MutationPaths& p) const;
    // Third review, F4: a write-open about to create its missing parent directories extends its
    // own reservation `handle` to the ancestors of its path `a`, in one section, with no second
    // slot and no extra path buffer. Refused (false, nothing changes) when the active pin or any
    // other held reservation names an ancestor-or-equal of `a` (pathCovers, recursive, on the
    // stored cut forms: two long paths sharing their first kMutationPathMax bytes over-block; the
    // owner's own slot is never compared, so it never refuses itself), and for a stale or
    // negative handle. Otherwise the slot is marked: from then until its release, a reservation
    // with an endpoint, or an admission whose pin, is an ancestor-or-equal of `a` conflicts with
    // it. An unattributed owner already covers every path: true, nothing to mark.
    bool extendMutationToAncestors(int handle);
    // A counter that moves on every successful releaseMutation and every upload-cache
    // invalidation (noteCacheInvalidated). An API start reads it before its cache lookup and
    // apiAccept refuses when it moved, so a cache hit cannot be overtaken by an invalidation or
    // a finished writer between the lookup and the pin (spec 8.3). Lock-free: a plain atomic,
    // safe from inside another critical section (the cache's) and never taking this one.
    uint32_t mutationEpoch() const { return _mutationEpoch.load(); }
    void     noteCacheInvalidated() { _mutationEpoch.fetch_add(1); }

    // The operation slot (spec 2.1-2.3), each call one critical section. Every successful claim
    // and every conversion takes a fresh nonzero id from a counter that never resets, so a stale
    // id (a SlotClaim that outlived its claim) never touches a newer claim.
    // claimSlot: from Free only, and never while startupPending: the new id; 0 = refused.
    uint32_t    claimSlot(const SlotWho& who, SlotLabel label);
    // claimSlot, or rule 4's renewal: when `who` is the Channel owner of the held slot (channel
    // and gen equal), the held label is Gcode and `label` is Gcode, the held id is returned with
    // done cleared (a G-code line after its own G-code lines). Every other case is claimSlot.
    uint32_t    claimForLine(const SlotWho& who, SlotLabel label);
    bool        slotHeldBy(uint32_t id) const;  // id != 0 and the slot's current id
    void        slotDone(uint32_t id);          // sets done; no-op for a stale id or a Job owner
    bool        relabelSlot(uint32_t id, SlotLabel label);  // K1: macro -> prep; false for a stale id
    bool        slotOwnedBy(const SlotWho& who) const;      // held, and owner, channel and gen all equal
    bool        slotOwnedByJob(const Admission& a) const;   // Job owner with this gen and seq (gen != 0)
    void        slotChannelRetired(const void* ch, uint32_t gen);  // sets done if that channel owns the slot
    bool        slotHeld() const;  // "is anything running?": the slot is not Free
    SlotInfo    slotInfo() const;
    // K5: clears a stale startupPending; then installs a Startup claim from Free (its id) or, with
    // the slot held, sets startupPending and returns 0 (the lines wait for releaseSlotIfQuiet).
    uint32_t    beginStartupLines();
    // The protocol loop's release. NotHeld when Free. Done is the stored flag, except for a Job
    // owner, where it is computed: the live record terminal, no teardown pending, no control
    // effect in flight and no launch of the job waiting (phase None). Held while a rollback is
    // pending (rollbackPending): the loop takes it first, so no caller can free a slot whose mark
    // is still to be put back. Freeing a Job slot zeroes the launch state (spec 2.7). Freed when done, the planner and the event queue
    // are empty and slotStateQuiet(q.state). On a free with startupPending the flag is cleared in
    // the same section and, when q.state is Idle, a Startup claim is installed: its id goes to
    // `startupId` and the result is FreedForStartup (in Alarm the startup lines are skipped).
    // `startupId` is 0 on every other result. onReset does not touch the slot.
    // The two phases the protocol loop uses (F3), so a done set or a renewal between its quiet
    // sample and the free can never free the slot on a stale sample: slotReleaseCandidate,
    // under the lock, names the held claim only when its owner is already done (a Job owner's
    // done as above); the loop then samples the planner, the event queue
    // and the state outside the lock; releaseSlotCandidate revalidates, under the lock, that the
    // slot is still that candidate (same id, same arm, still done) and frees it as below.
    // releaseSlotCandidate is NotHeld when Free, Held when the candidate is none or stale.
    SlotCandidate slotReleaseCandidate() const;
    SlotRelease   releaseSlotCandidate(const SlotCandidate& c, const SlotQuiet& q, uint32_t& startupId);
    // Both phases at once, for a caller whose sample cannot race an owner (host tests).
    SlotRelease releaseSlotIfQuiet(const SlotQuiet& q, uint32_t& startupId);
    // F4: a reboot is scheduled. From then on no claim succeeds (claimSlot, claimForLine and its
    // renewal, beginStartupLines, the deferred startup claim); claims already held are untouched.
    // Never cleared: the restart ends it. RAM only.
    void        latchRebootPending();
    bool        rebootPending() const;
    // K5 at loop entry, before the first releaseSlotIfQuiet after a reset: a deferral from before
    // the reset is stale, so drop it (the slot itself is untouched). The slot then frees plainly
    // and the next beginStartupLines installs the Startup claim itself.
    void        discardStartupPending();

    // Reads (copy out under the critical section; spec 4.9).
    bool     current(Record& out) const;  // the live record (the latest job of this boot), if any
    // The same, and in the same critical section whether the unlock is armed: an API
    // cancel that moved the record armed it, and nothing has cleared it since (a new admission,
    // an alarm with nothing live and no control in flight, init). The start's unlock rule
    // requires it as well as the record's own fields.
    bool     current(Record& out, bool& unlockArmed) const;
    bool     findByClientJobId(const char* id, Record& out) const;
    // The by-UUID read's facts (spec 4.4) in ONE critical section, so an install of `id` on another
    // task never lands between them: `found` and `out` as findByClientJobId, `seen` as
    // seen(id, a zero digest) (any entry for the id is not Unknown), `saturated` as idsSaturated().
    // The key is parsed before the section; the section only compares bytes and copies.
    IdLookup lookupClientJobId(const char* id, Record& out) const;
    // Spec 5.1 rows 3-6, read under ONE critical section (ruling 4), in this order:
    //   boot_id != bootId()                    -> OtherBoot
    //   seq == 0 or seq > the newest issued seq -> NotIssued
    //   the live record or a ring entry has seq -> Found (copied into out)
    //   otherwise                               -> Evicted
    // `out` is written only on Found. No allocation, no logging.
    SeqFind findBySeq(uint64_t boot_id, uint32_t seq, Record& out) const;
    bool     hasNonTerminal() const;
    // The file-end outcome latched for the live non-terminal record (onFileEnd, or onFileClosed
    // during a hold), else None. Never on the wire.
    State    latchedFileEnd() const;
    // The seen-ID set only (the ring is findByClientJobId). Under the critical section. Looks up
    // with tag Api and the first 8 bytes of `sha256`: an ID a USB job used is OtherOrigin.
    Seen seen(const char* client_job_id, const uint8_t sha256[32]) const;
    // Latched, under the same critical section, when a seen-ID entry is overwritten (the 65th
    // admitted ID). Monotonic until boot.
    bool idsSaturated() const;
    // D12 addendum (upload age), in seq units: seq is the only clock (spec 4.1, PR 7 ruling 9).
    // newestSeq(): the newest seq issued this boot, by any origin (0 before the first admission;
    // init's last_seq on a host test). Under the critical section. The upload cache stamps each
    // entry with it.
    uint32_t newestSeq() const;
    // forgottenThrough(): the seq of the admission whose seen-ID entry was most recently
    // overwritten, i.e. the newest forgotten ID; 0 before saturation. Under the critical section.
    // An upload stamped with a newestSeq() >= forgottenThrough() arrived after every forgotten ID
    // was admitted.
    uint32_t forgottenThrough() const;
    // Spec 9.2 rev 3.2: ring eviction does NOT change it; the seen-ID set still answers those IDs.
    bool historyIndeterminate() const { return idsSaturated(); }
    uint64_t bootId() const;

private:
    class Guard;
    friend class Guard;

    void          beginRecord(Record& r, Origin o, uint32_t seq) const;  // J1 common effects into a zeroed record
    uint32_t      now() const;
    const Record& ringAt(size_t i) const;         // ring slot i, with the live record standing in for its own slot
    void          retireLive();                   // copy the live record into its ring slot before replacing it
    // The admission installs only (apiAccept, admitUsb): an entry for client_job_id with `tag`, the
    // 8-byte `digest` and the admitted record's `seq`. An unusable key inserts nothing.
    void          seenInsertLocked(const char* client_job_id, SeenTag tag, const uint8_t digest[8], uint32_t seq);
    // The entry for `id`: Unknown, OtherOrigin (another tag), else SameDigest or OtherDigest. When
    // admittedAt is not null and an entry matched (any answer but Unknown), *admittedAt = that
    // entry's _seenAdmittedAt; otherwise it is left untouched.
    Seen seenLookupLocked(const uint8_t id[16], SeenTag tag, const uint8_t digest[8], uint32_t* admittedAt = nullptr) const;
    bool          findByClientJobIdLocked(const char* id, Record& out) const;  // the live record, then the ring, newest first
    bool          seenAnyTagLocked(const uint8_t id[16]) const;  // `id` is in the set, whatever its tag
    // admit's and admitUsb's one body: `usb` null for Legacy and Menu, else the USB start's fields.
    AdmitResult   admitBody(const SlotClaim& claim, Origin o, const UsbStart* usb, const char* recordPath, bool machine_idle,
                            Admission& out, const LaunchSpec& launch);
    void          ringInsert(const Record& r);    // newest last; evicts the oldest when full
    bool          currentLocked(const Admission& a) const;  // isCurrent, the caller holding the section
    bool          liveTokenLocked(const char* token) const;  // `token` names the live record
    Admission     admitLocked(const Fingerprint& fp);       // the new record is _live: take the next gen
    void          bumpAdmitGenLocked();                     // the next generation, skipping 0
    void          immediateOpenFailedLocked();              // J4 effects
    void          stopJobLocked();                          // J16-J18 effects (onStopJob); clears the latch
    void          openAfterHomingFailedLocked();            // J5 / J19 effects
    void          releaseAllControlsLocked();               // every control slot free
    bool          pinActiveLocked() const;                  // the pin names a still-admitted, unopened job
    bool          pinConflictLocked(const MutationPaths& p) const;  // p covers the active pin
    bool          reservedCoversLocked(const char* pin, bool pinAll) const;  // a granted slot covers pin (stored form); pinAll: any slot
    bool          writerConflictLocked(const MutationPaths& p) const;  // p conflicts with a held reservation (R1)
    // Spec 2.7 step 3: the claim's reset epoch moved, a reboot is pending, or (an SD launch) the
    // card generation moved or a blind period is open. Reads MediaGen's atomics only.
    bool          launchChangedLocked(const LaunchSpec& launch) const;
    // The launch state of admission `a` (after admitLocked): {Ready, a, launch, false}, by memcpy.
    void          installLaunchLocked(const Admission& a, const LaunchSpec& launch);
    // No launch: every field zeroed in place (memset), never a ~290-byte temporary (final review F6).
    void          clearLaunchLocked();
    // Install the pin for admission `a` (after admitLocked). A path not on the SD card: none.
    // pinAll: the complete pin path has a '~' component (scanned before the section, B1).
    void          installPinLocked(const char* pin_path, const Admission& a, bool pinAll);

    struct MutationSlot {
        char a[kMutationPathMax + 1];  // cut to kMutationPathMax, as the pin
        char b[kMutationPathMax + 1];
        bool has_a, has_b;  // has_a false: an unattributed write, covering every pin
        bool recursive;
        bool ancestors;  // F4: also covers every ancestor of `a` (extendMutationToAncestors)
    };

    const Platform* _platform = nullptr;
    uint64_t        _bootId   = 0;
    uint32_t        _seq      = 0;  // last seq issued this boot
    bool            _hasLive  = false;
    Record          _live {};              // the live record, or the most recent terminal one
    Record          _ring[kRingSize] {};   // every job of this boot, oldest first; the live record's slot may be stale
    size_t          _ringCount = 0;
    uint32_t        _admitGen  = 0;  // bumped at every admission and reset (0 == none yet); never hands out 0
    Fingerprint     _admitFp {};     // the fingerprint of admission _admitGen
    bool            _teardown = false;  // a job's InputFile is open (J3 until ~InputFile)
    Admission       _teardownAdm {};     // the admission whose open began the teardown
    State           _fileEnd = State::None;  // spec 9.5: the live record's latched file-end outcome, until the finish
    // Ruling 12: an operator joined or asked for a hold of the live record (onOperatorHoldRequested).
    // Never on the wire and never in Record. Cleared by J14, a swallowed sync request, a new live
    // record, onReset and init. J12 makes no hold the operator joined API-resumable.
    bool            _operatorHold = false;
    // The unlock arming: an API cancel moved the record and no later alarm has been raised with nothing
    // live and no control in flight, nor a new record admitted. RAM only, never on the wire.
    bool            _unlockArmed = false;
    SeenEntry       _seen[kSeenIds] {};  // circular; _seenNext is the write index
    uint8_t         _seenTag[kSeenIds] {};  // each entry's SeenTag (ruling 7), parallel so SeenEntry stays 24 bytes
    size_t          _seenNext      = 0;
    size_t          _seenCount     = 0;
    bool            _idsSaturated  = false;
    // D12 addendum: a parallel array, so SeenEntry keeps its 24-byte layout (spec 4.2). 256 bytes.
    uint32_t        _seenAdmittedAt[kSeenIds] {};  // the seq of the admission that inserted each entry
    uint32_t        _forgottenThrough = 0;         // the seq of the most recently overwritten entry; 0 before saturation
    ControlCmd      _ctl[kControlSlots] {};
    bool            _ctlHeld[kControlSlots] {};
    uint32_t        _ctlGenOf[kControlSlots] {};  // the generation of each slot's current claim
    uint32_t        _ctlGen = 0;                   // the last generation issued; never reset, never 0 issued
    bool            _ctlDeferred[kControlSlots] {};  // held and deferred by an off-task pump (F1)
    std::atomic<uint32_t> _ctlDeferredCount { 0 };   // how many _ctlDeferred are set; written under the guard
    void            undeferControlLocked(int slot);  // drop slot's deferred mark, if any
    // The path pin (spec 8.3): active only while _pinSet, _pinAdm is current and the record is
    // non-terminal (pinActiveLocked). onFileOpened clears _pinSet; a reset or a later admission
    // retires _pinAdm; a terminal record ends it. So no transition can leave it behind.
    char            _pin[kMutationPathMax + 1] {};  // cut to kMutationPathMax
    bool            _pinSet = false;
    bool            _pinAll = false;  // the pin has a '~' component (a possible 8.3 alias): it covers every SD path
    Admission       _pinAdm {};
    MutationSlot    _mut[kMutationSlots] {};
    bool            _mutHeld[kMutationSlots] {};
    uint32_t        _mutGenOf[kMutationSlots] {};
    uint32_t        _mutGen = 0;  // the last generation issued; never reset, never 0 issued
    std::atomic<uint32_t> _mutationEpoch { 0 };
    uint32_t        _effectGate    = 0;  // the control effect in flight (B2); 0: none
    uint32_t        _effectGateGen = 0;  // the last gate id issued; never 0 issued
    uint32_t        setEffectGateLocked();  // a fresh nonzero id, now the gate

    // The operation slot record {owner, channel, gen, label, done, id, jobAdm}.
    struct Slot {
        SlotOwner   owner   = SlotOwner::Free;
        const void* channel = nullptr;
        uint32_t    gen     = 0;
        SlotLabel   label   = SlotLabel::None;
        bool        done    = false;
        uint32_t    id      = 0;
        uint32_t    arm     = 0;  // F3: bumped by every renewal (the release candidate's check)
        uint32_t    epoch   = 0;  // spec 2.7 step 1: the reset epoch when the claim was installed
        Admission   jobAdm {};  // SlotOwner::Job only
    };
    Slot     _slot {};
    bool     _startupPending = false;  // K5: the startup lines wait for the slot
    bool     _rebootPending  = false;  // F4: a reboot is scheduled; no claim succeeds
    uint32_t _resetEpoch     = 0;      // bumped by every onReset; never reset (spec 2.7)
    LaunchView _launch {};             // the launch state (spec 2.7 step 3, 3.1); RAM only
    std::atomic<bool> _launchReady { false };  // phase Ready or OpenAfterHome; written only by setLaunchPhaseLocked
    void     setLaunchPhaseLocked(LaunchPhase p);  // the phase and its lock-free hint together
    // Ruling 13: the live record's launch (same seq), in any phase, goes to None. True if it was not None.
    bool     clearLiveLaunchLocked();
    bool     launchIsLocked(const Admission& a) const;  // the launch's handle is `a` (gen != 0)
    bool     rollbackPendingLocked(const SlotCandidate& c) const;
    bool     slotDoneLocked() const;  // the release's done (Job computed)
    uint32_t _slotIdGen      = 0;      // the last slot id issued; never reset, never 0 issued
    uint32_t nextSlotIdLocked();                                   // a fresh nonzero id
    uint32_t installSlotLocked(const SlotWho& who, SlotLabel label);  // the slot was Free: claim it
    // A fresh claim by `who` may be installed: who.owner is neither Free nor Job, the slot is Free,
    // and neither startupPending nor rebootPending is set (claimSlot, claimForLine, usbStartRows).
    bool     claimableLocked(const SlotWho& who) const;
    bool     slotHeldByLocked(uint32_t id) const;
    // Admission's conversion (spec 2.7 step 3): the held claim becomes {Job, a, Prep, not done, a fresh id}.
    void     convertSlotToJobLocked(const Admission& a);
    // A job still occupies the machine: a non-terminal live record, a file's teardown, or a
    // control effect in flight (B2). admit's and apiAccept's busy refusal.
    bool     jobActiveLocked() const;
};

// RAII holder of one slot claim: done() (once) in the destructor. Non-copyable; movable so a path
// can hand it on. A claim's id names it for life: once the slot was freed or converted, every call
// through a stale holder is a no-op.
class SlotClaim {
public:
    SlotClaim(Machine& m, const SlotWho& who, SlotLabel label) : _m(&m), _id(m.claimSlot(who, label)) {}
    static SlotClaim forLine(Machine& m, const SlotWho& who, SlotLabel label) { return SlotClaim(m, m.claimForLine(who, label)); }
    static SlotClaim adopt(Machine& m, uint32_t id) { return SlotClaim(m, id); }  // a claim the machine installed (startup)
    static SlotClaim none(Machine& m) { return SlotClaim(m, 0); }                 // id 0: never held
    SlotClaim(SlotClaim&& o) noexcept : _m(o._m), _id(o._id), _done(o._done) { o._done = true; }
    SlotClaim(const SlotClaim&)            = delete;
    SlotClaim& operator=(const SlotClaim&) = delete;
    SlotClaim& operator=(SlotClaim&&)      = delete;
    ~SlotClaim() { done(); }

    bool     held() const { return _m->slotHeldBy(_id); }
    uint32_t id() const { return _id; }
    Machine& machine() const { return *_m; }
    void     done() {
        if (!_done) {
            _done = true;
            if (_id != 0) {
                _m->slotDone(_id);
            }
        }
    }

private:
    SlotClaim(Machine& m, uint32_t id) : _m(&m), _id(id) {}
    Machine* _m;
    uint32_t _id;
    bool     _done = false;
};

Machine& instance();  // the global, statically initialised, null platform until boot()
// Once per power-on, before start_polling(): initialises the machine with the
// device platform and a fresh boot id (JobRecordEsp.cpp). On the host it
// initialises the machine with no platform and a fixed boot id (JobRecord.cpp).
void boot();
}  // namespace JobRec
