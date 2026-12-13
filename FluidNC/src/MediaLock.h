// Copyright (c) 2026 Bantam Tools
// Use of this source code is governed by a GPLv3 license (see LICENSE).
//
// The media lock (spec 9.6, K7). Serializes card turnover with SD operations
// bound to one card, so a "same card?" check and the operation it guards are
// atomic with respect to a card-detect edge. PR 2's holders:
// CardDetectPin::update (the edge's generation bump, the unmount and the
// mount) and an SD upload's cleanup removal and signed commit
// (UploadCleanup::withCardUnchanged). PR 3's holders (spec 9.6), each one
// short section on the task named:
// - a start's step 2: mount, generation read, strip and stat (StartFw::start ->
//   StartPrep::start), on the starting task (protocol for a line or the menu,
//   wifi_task for /command or the API);
// - a launch's open, from the generation check through the open and the
//   same-card re-check (protocol_execute_job_file -> JobLaunch::execute), on
//   the protocol task only;
// - the rollback put-back at the job's release (protocol_release_slot ->
//   StartPrep::putBack), on the protocol task, never at loop entry; and a
//   start's own put-back after a refused install (StartPrep::start);
// - the finish's ✓ and Run Next's hold-skip ✗ (StartFw::mark ->
//   StartPrep::applyMark), on the protocol task.
//
// Never take it on the protocol task inside with_poller_suspended: the poller
// (card-detect) may be suspended while holding it, so that would deadlock.
//
// Never wait on wifi_task while holding it: an SD upload's end takes it on
// wifi_task.
//
// Hold it briefly: no menu rebuild and no SD arena lock (sd_files_removed)
// inside it. A holder may log (sd_mount and sd_unmount do), but the upload's
// step adds none of its own.
#pragma once

#include <mutex>

namespace MediaLock {
    inline std::mutex& mutex() {
        static std::mutex m;
        return m;
    }
    using Guard = std::lock_guard<std::mutex>;
}
