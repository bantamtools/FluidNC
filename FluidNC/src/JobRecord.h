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
// Every file run, whatever its origin, gets one record and one token. The
// hooks are one-line calls at the firmware sites named in spec 4.9; each is a
// single transition under the platform's critical section and is a no-op when
// the record is not in that row's From set.
#include <atomic>
#include <cstddef>
#include <cstdint>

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

enum class Origin : int8_t { Api = 0, Legacy = 1, Menu = 2 };         // "api" | "legacy" | "menu"
enum class CancelOrigin : int8_t { None = 0, Api = 1, Machine = 2 };  // null | "api" | "machine"
enum class ErrCode : int8_t { None = 0, OpenFailed, OpenFailedAfterHoming, HomingFailed, SdReadError, Alarm };

constexpr int32_t kAlarmNone = 0, kAlarmAbortCycle = 3, kAlarmHomingFailReset = 6;
constexpr size_t  kRingSize = 8;
// The last seq a boot issues (final review, M). Once it has been issued, admit and apiAccept
// refuse (busy) rather than wrap into a token issued earlier this boot.
constexpr uint32_t kSeqMax = UINT32_MAX;

// Seen-ID set (spec 4.2): the last kSeenIds API attempts admitted this boot, RAM only, never
// persisted. An entry is the 16-byte client_job_id and the first 8 bytes of the sha256 (all
// zero if an admitted start somehow carried no sha256; API starts always do).
constexpr size_t kSeenIds = 64;
struct SeenEntry {
    uint8_t id[16];
    uint8_t digest[8];
};
static_assert(sizeof(SeenEntry) == 24, "seen-ID entry is 24 bytes");
enum class Seen : int8_t { Unknown, SameDigest, OtherDigest };

// "<16 lowercase hex boot_id>-<decimal uint32 seq>": the longest token, without its NUL. One
// width everywhere (final review, M): Record::token, ControlCmd::token, QueuedControl::token,
// formatToken and ApiV2Rules::parseToken all hold or accept the whole uint32 seq.
constexpr size_t kTokenMaxLen = 16 + 1 + 10;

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
    uint32_t       media_gen = 0;  // the card generation the start was checked against (spec 6.2, 8.4); kNoMediaGen: none
    // The file execute will open, in canonical VFS form ("/sd/<name>", spec 8.3): the path pin.
    // Null or not on the SD card: no pin.
    const char* pin_path = nullptr;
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

// What execute re-checks before opening (spec 8.4), for an API start only: the card
// generation and the size the start's cache proof vouched for. media_gen protects
// the upload cache, not file handles (spec 6.2; D11 keeps main's card-removal
// behaviour for other jobs), so a Menu or Legacy admission records neither check
// (has_media and has_size false) and its execute checks currency only. has_media is
// also false for an API start whose file is not on the SD card, or that carried
// kNoMediaGen.
struct Fingerprint {
    uint32_t media_gen = 0;
    uint32_t size      = 0;
    bool     has_size  = false;
    bool     has_media = false;
};

// The media_gen an admission passes when it has none to record (every Menu and
// Legacy launch). MediaGen::current() starts at 1, so 0 is never a real generation.
constexpr uint32_t kNoMediaGen = 0;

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

// ApiOrigin: admit() was called with Origin::Api. The API start goes only
// through apiAccept, so admit never makes one.
// UploadReserved: an upload holds the card (spec 5.6). JobActive also covers teardownPending().
// MutationReserved: a granted mutation reservation covers the path (spec 8.3); answered as the
// existing busy refusal.
enum class AdmitResult : int8_t { Admitted, MachineNotIdle, JobActive, ApiOrigin, UploadReserved, MutationReserved };

struct Platform {  // all members may be null (host, pre-boot)
    void (*enter)();  // critical section around every transition
    void (*exit)();
    uint32_t (*now_ms)();
};

// MutationReserved: a granted mutation reservation covers pin_path, or the mutation epoch moved
// since the start read it (spec 8.3); answered as the existing 409 busy.
enum class AcceptResult : int8_t { Accepted, NotIdle, UploadReserved, MutationReserved };

// Result of an API cancel: what the adapter must do after the record moved.
// NotCurrent: the token does not name the live record (it ended, and another
// may have been admitted, since the cancel was decided); nothing changed.
enum class CancelAction : int8_t { None, ClearPendingRun, Reset, NotCurrent };

class Machine {
public:
    // Resets RAM state. `last_seq`: the seq taken as already issued this boot (0 at boot;
    // a host test starts near the cap with it).
    void init(const Platform* p, uint64_t boot_id, uint32_t last_seq = 0);

    // Hooks (spec 4.9). Each is one transition under enter()/exit(); no-op if not in the From set.
    // J1 api, as ONE critical section: validate (no upload reserved, no non-terminal record, no
    // teardown), claim the next seq, insert the seen ID, install the record. NotIdle: machine_idle
    // is false (checked before the section) or a non-terminal record or teardown exists.
    // UploadReserved: an upload holds the card. `out` is set only when the record is installed
    // (Accepted); every refusal leaves it {} (gen 0), consumes no seq and inserts no seen ID.
    // `snapshot`, when given, receives a copy of the installed record taken inside that same
    // section (state Accepted), so the 202 body cannot show a later state; untouched on refusal.
    // Spec 8.3, in the same section: MutationReserved when s.mutation_epoch is not the current
    // mutationEpoch() or a granted reservation covers s.pin_path; on success the pin is installed
    // (an SD pin_path only). Every refusal changes nothing.
    AcceptResult apiAccept(const ApiStart& s, bool machine_idle, Admission& out, Record* snapshot = nullptr);
    // J1 for the Legacy and Menu launchers (spec 5.1), under the critical section. Origin::Api is
    // refused with ApiOrigin before anything else (the API start is apiAccept only). Requires the
    // machine Idle (the caller's machine_idle, checked first) and no non-terminal record; on
    // success installs an Accepted record, consumes a seq and sets `out`. A refusal changes
    // nothing, consumes no seq and leaves `out` {} (gen 0). `media_gen` is stored for reference
    // only: a non-API admission takes no execute-time media or size check (spec 6.2, 8.4).
    // `pin_path` is the file execute will open in canonical form ("/sd/..."); a granted reservation
    // covering it refuses with MutationReserved, and success installs the pin, as apiAccept. Null
    // or not on the SD card (a LocalFS job): no pin. No epoch check (a launcher has no cache proof).
    AdmitResult admit(Origin o, const char* path, bool machine_idle, Admission& out, uint32_t media_gen = 0,
                      const char* pin_path = nullptr);
    // Execute's re-check (spec 5.5, 8.4), one critical section. Stale, with no change, unless `a`
    // is the current admission and its record is Accepted or Homing (Stale wins over Mismatch).
    // Mismatch, for an API start only (spec 6.2: media_gen guards the upload cache, so other
    // origins are checked for currency only), when the fingerprint disagrees with `now`:
    // has_media and a different media_gen, or has_size and the size unknown or different. A Mismatch ends the record
    // as a failed open: J4 from Accepted (error OpenFailed), J5 from Homing (error
    // OpenFailedAfterHoming). Ok: the launch may open the file; J3 (onFileOpened) makes the
    // transition. `now` is read by the caller before the call: no I/O here.
    ExecResult beginExecute(const Admission& a, const ExecCheck& now);
    // True iff `a` is current and its fingerprint carries a media or size check (an API start,
    // spec 6.2, 8.4): only then does execute read an ExecCheck. Otherwise beginExecute is given a
    // default ExecCheck, which it ignores (no check) or never reaches (Stale).
    bool needsExecCheck(const Admission& a) const;
    // a.gen != 0 and `a` is the latest admission of this boot, with no reset since. Stays true
    // after the job goes terminal, until the next admission or onReset.
    bool isCurrent(const Admission& a) const;
    // The live record's state when `a` is current, else None. One critical section, no copy.
    State admittedState(const Admission& a) const;
    bool fingerprint(const Admission& a, Fingerprint& out) const;  // the admitted fingerprint; false unless current
    void         onHomingStarted();                                   // J2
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
    // ends with the latched file-end outcome, else truncated; Cancelling ends cancelled; Paused
    // and AwaitingOperator stay held (the machine is in Hold) with truncated latched if no
    // outcome was, so the resume ends them.
    void         onFileClosed(const Admission& a);
    // True from a successful onFileOpened(a) until onFileClosed(a): the job's InputFile is open
    // or being torn down, so an upload may not reserve the card (spec 5.6).
    bool         teardownPending() const;
    // Upload reservation (spec 5.6), under the critical section with the non-terminal and teardown
    // checks. reserveUpload() is false while a record is non-terminal or teardownPending(), or an
    // upload is already reserved. While reserved, admit and apiAccept answer UploadReserved (no
    // record, no seq, no seen-ID entry). releaseUpload() is idempotent. RAM only, never persisted.
    // admit and apiAccept also refuse (JobActive / NotIdle) while teardownPending(), so at most one
    // job file is open at a time and the single teardown slot is sound.
    bool         reserveUpload();
    void         releaseUpload();
    bool         uploadReserved() const;
    // A reset (spec 5.5, PD9): Accepted or Homing -> Cancelled, cancel_origin Machine, alarm =
    // the latched pending_alarm (informational, as J16). Always bumps the admission generation,
    // so every handle taken before the reset is stale, and releases every control slot, so a
    // control queued before the reset does nothing when its event is dequeued. C1: any other
    // non-terminal record with no teardown pending (its file closed, or a Cancelling record that
    // never opened one) ends as J16-J18 classify it. A record whose teardown is pending is left
    // to its file (stopJob, or onFileClosed after this reset). One critical section, no blocking.
    void         onReset();
    // J4 / J5, an execute's own failed open (spec 5.5): act only while `a` is the current
    // admission. False, with no change, when a reset or a later admission retired
    // `a`, so a pending execute can never end a newer job. True otherwise: J4 ends an Accepted
    // record open_failed, J5 a Homing one (J19: Cancelling -> cancelled); either is a no-op
    // outside its From set.
    bool         onImmediateOpenFailed(const Admission& a);
    bool         onOpenAfterHomingFailed(const Admission& a);
    void         onRunFileError(int32_t fw_error);                    // J4a (api, Accepted)
    void         onHomingFailed(int32_t alarm);                       // J6, or J19 while Cancelling; no-op for HomingFailReset (the reset path cancels)
    void         onLineError(int32_t fw_error, int32_t line);         // J7
    void         onReadError(int32_t fw_error);                       // J8
    // J9-J11 from Running. C1: from Paused / AwaitingOperator the same outcome is latched beside
    // the record (first one stands; never on the wire) and the record stays held; J14 applies it.
    void         onFileEnd(bool saw_program_end, bool ended_midline);
    void         noteProgress(int32_t permille, int32_t line);        // plan decision 14
    void         onHoldSettled();                                     // J12
    void         onPauseInstruction(const char* text);                // J13
    // J14: Paused / AwaitingOperator -> Running; C1: with a file-end outcome latched, ends the
    // record with it instead (its file has ended, so nothing else would).
    void         onResumed();
    bool         onAlarm(int32_t alarm, bool input_file_registered);  // J17a (+ J19a); true = caller clears PendingFileRun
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
    // and a pause is false, with no change: a gate is never replaced (third review, F1).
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

    // Reads (copy out under the critical section; spec 4.9).
    bool     current(Record& out) const;  // the live record (the latest job of this boot), if any
    bool     findByClientJobId(const char* id, Record& out) const;
    bool     findByToken(const char* token, Record& out) const;  // live, or a ring entry of this boot
    bool     hasNonTerminal() const;
    // C1: the file-end outcome latched for the live non-terminal record (onFileEnd or
    // onFileClosed during a hold), else None. Never on the wire.
    State    latchedFileEnd() const;
    // The seen-ID set only (the ring is findByClientJobId). Under the critical section.
    Seen seen(const char* client_job_id, const uint8_t sha256[32]) const;
    // Latched, under the same critical section, when a seen-ID entry is overwritten (the 65th
    // admitted ID). Monotonic until boot.
    bool idsSaturated() const;
    // D12 addendum (upload age), under the critical section. apiAdmissions(): the API starts
    // admitted this boot (each seen-ID insert counts one; monotonic until boot). forgottenThrough():
    // the apiAdmissions() value at which the most recently overwritten seen-ID entry was itself
    // admitted, i.e. the newest forgotten ID; 0 before saturation. An upload inserted at a count
    // >= forgottenThrough() arrived after every forgotten ID was admitted.
    uint32_t apiAdmissions() const;
    uint32_t forgottenThrough() const;
    // Latched when ringInsert drops a record. Used only for unknown-token control replies
    // (Task 17); it does not make history indeterminate.
    bool ringEvicted() const;
    // Spec 9.2 rev 3.2: ring eviction does NOT change it; the seen-ID set still answers those IDs.
    bool historyIndeterminate() const { return idsSaturated(); }
    uint64_t bootId() const;

private:
    class Guard;
    friend class Guard;

    void          beginRecord(Record& r, Origin o, uint32_t seq) const;  // J1 common effects into a zeroed record
    uint32_t      now() const;
    const Record& ringAt(size_t i) const;         // ring slot i, with the live record standing in for its own slot
    void          retireLive();                   // copy a live API record into its ring slot before replacing it
    void          seenInsertLocked(const char* client_job_id, const uint8_t sha256[32]);  // admission install only
    void          ringInsert(const Record& r);    // newest last; evicts the oldest when full
    bool          currentLocked(const Admission& a) const;  // isCurrent, the caller holding the section
    bool          liveTokenLocked(const char* token) const;  // `token` names the live record
    Admission     admitLocked(const Fingerprint& fp);       // the new record is _live: take the next gen
    void          bumpAdmitGenLocked();                     // the next generation, skipping 0
    void          immediateOpenFailedLocked();              // J4 effects
    void          stopJobLocked();                          // J16-J18 effects (onStopJob)
    void          openAfterHomingFailedLocked();            // J5 / J19 effects
    void          releaseAllControlsLocked();               // every control slot free
    bool          pinActiveLocked() const;                  // the pin names a still-admitted, unopened job
    bool          pinConflictLocked(const MutationPaths& p) const;  // p covers the active pin
    bool          reservedCoversLocked(const char* pin, bool pinAll) const;  // a granted slot covers pin (stored form); pinAll: any slot
    bool          writerConflictLocked(const MutationPaths& p) const;  // p conflicts with a held reservation (R1)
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
    Record          _ring[kRingSize] {};   // API records, oldest first; the live API record's slot may be stale
    size_t          _ringCount = 0;
    uint32_t        _admitGen  = 0;  // bumped at every admission and reset (0 == none yet); never hands out 0
    Fingerprint     _admitFp {};     // the fingerprint of admission _admitGen
    bool            _uploadReserved = false;  // an upload holds the card (spec 5.6)
    bool            _teardown = false;  // a job's InputFile is open (J3 until ~InputFile)
    Admission       _teardownAdm {};     // the admission whose open began the teardown
    State           _fileEnd = State::None;  // C1: the live record's file-end outcome latched during a hold
    SeenEntry       _seen[kSeenIds] {};  // circular; _seenNext is the write index
    size_t          _seenNext      = 0;
    size_t          _seenCount     = 0;
    bool            _idsSaturated  = false;
    // D12 addendum: a parallel array, so SeenEntry keeps its 24-byte layout (spec 4.2). 256 bytes.
    uint32_t        _seenAdmittedAt[kSeenIds] {};  // the apiAdmissions() count each entry was admitted at
    uint32_t        _apiAdmissions    = 0;
    uint32_t        _forgottenThrough = 0;
    bool            _ringEvicted   = false;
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
};

// RAII holder for the upload reservation (preflight F23): reserves in the constructor, releases in
// the destructor if still held. Non-copyable; movable so a path can hand it on.
class UploadReservation {
public:
    explicit UploadReservation(Machine& m) : _m(&m), _held(m.reserveUpload()) {}
    UploadReservation(UploadReservation&& o) noexcept : _m(o._m), _held(o._held) { o._held = false; }
    UploadReservation(const UploadReservation&)            = delete;
    UploadReservation& operator=(const UploadReservation&) = delete;
    UploadReservation& operator=(UploadReservation&&)      = delete;
    bool               held() const { return _held; }
    void               release() {
        if (_held) {
            _held = false;
            _m->releaseUpload();
        }
    }
    ~UploadReservation() { release(); }

private:
    Machine* _m;
    bool     _held;
};

Machine& instance();  // the global, statically initialised, null platform until boot()
// Once per power-on, before start_polling(): initialises the machine with the
// device platform and a fresh boot id (JobRecordEsp.cpp). On the host it
// initialises the machine with no platform and a fixed boot id (JobRecord.cpp).
void boot();
}  // namespace JobRec
