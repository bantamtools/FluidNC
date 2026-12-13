// Copyright (c) 2026 Bantam Tools
// Use of this source code is governed by a GPLv3 license (see LICENSE).
#pragma once

// The pure refusal rules for writes and uploads while a job runs, and the HTTP
// response rules of a failed v1 upload. No FreeRTOS, Arduino or NVS
// dependency: host-tested in tests/UploadRefusalRulesTest.cpp (env:tests).
#include "Types.h"  // State

#include <cstdint>

namespace UploadRefusalRules {

// $CD (Config/Dump). Printing it to the channel writes nothing and is allowed
// in any state; dumping it to a file is allowed only in Idle, Alarm or
// ConfigAlarm (a job file line "$CD=<file>" would otherwise write LittleFS
// from the protocol task mid-cycle). Refused with error 8 (IdleError).
bool configDumpAllowed(bool toFile, State s);

// A LocalFS write over HTTP (upload, delete, deletedir, createdir, rename),
// and applying wifi_setup.txt: only in
// Idle, Alarm or ConfigAlarm and with no non-terminal job record (a job that
// is paused, or between moves, still counts as running).
bool backgroundWriteAllowed(State s, bool jobNonTerminal);

// A runtime pairing credential write (owner decision 2026-11-30, "refuse writes
// unless idle"; boot initialization is exempt): backgroundWriteAllowed (Idle,
// Alarm or ConfigAlarm, no live job) and no planner block queued. Plain reads,
// best effort: motion that starts during or after the check is not interlocked
// (PROTOCOL.md 11.1). Job and upload exclusion comes from the upload
// reservation the write holds (JobRecord.h UploadReservation, Pairing/GuardedTx.h).
bool pairingWriteAllowed(State s, bool jobNonTerminal, bool plannerEmpty);

// Refuse uploads while a job runs (owner decision 2026-10-02). A file
// received from a client -- the v1 SD upload (POST /upload) and XModem
// ($XR / $Xmodem/Receive) -- is accepted only under the same rule as
// backgroundWriteAllowed: Idle, Alarm or ConfigAlarm and no non-terminal job
// record. The record covers the Idle moments inside a job (homing before the
// run, a pause); the state covers the moves draining after end of file and a
// streamed job.
bool uploadAllowed(State s, bool jobNonTerminal);

// One step (start, write, end) of a v1 HTTP upload. Every step is checked, so
// a job that starts mid-upload also stops it.
//   Refuse: nothing may run; the upload fails as busy (409).
//   Run:    run the step (SD or LocalFS). An SD upload also holds the upload
//           reservation for its whole life (JobRecord.h UploadReservation,
//           spec 5.6), which refuses a job admission meanwhile.
enum class UploadStep : uint8_t { Refuse, Run };
UploadStep uploadStep(State s, bool jobNonTerminal);

// A failed v1 upload normally drops the connection (cancelUpload), so the
// client stops sending. A busy refusal keeps it: the body is read to the end
// and skipped, and the request handler then replies 409 Busy. Dropping it
// would hide the 409 behind a reset and leave the failed status for the next,
// unrelated request.
bool dropConnectionOnUploadFailure(bool refusedBusy);

// The HTTP status pushError sends at once for a failed v1 upload step
// ( item 1). A failure whose reply follows the body sends none
// (kNoEarlyReply): the body is read to the end and the request handler then
// replies. That is a busy refusal (409) and every END failure of a signed
// upload (422, 409 or 500 "upload again"; Task 6, review finding 12). Any
// other failure sends 500 while the client still has unread bytes. pushError
// used to take this as a bool, so every early reply went out as HTTP status 1.
constexpr int kNoEarlyReply = 0;
int uploadFailureEarlyStatus(bool replyFollowsBody);

// The request handler of /upload and /files reports the failure of the upload
// the request carried. A GET carries none (a listing, Studio's /files
// heartbeat, a delete): it ignores a failed status left by an upload whose
// client disconnected before its handler ran.
bool reportUploadFailure(bool requestIsGet);

}  // namespace UploadRefusalRules
