// Copyright (c) 2026 Bantam Tools
// Use of this source code is governed by a GPLv3 license (see LICENSE).
#pragma once
#include "JobRecord.h"  // JobRec::Admission

#include <string>

// Neutral owner for "an SD file to run once the homing cycle triggered by a
// file-run completes." Set ONLY by the file-run launchers (before
// run_cycles), with the admission they took; consumed (take) in Homing::done,
// which executes that admission's handle (spec 5.1: PendingFileRun keeps only
// its post-homing role, it never admits); cleared on homing failure /
// soft-reset so a later bare $H never auto-runs a stale path.
// Single-threaded use: set/take run on the protocol path; not ISR-safe.
namespace PendingFileRun {
void        set(const std::string& path, const JobRec::Admission& a);
bool        has();
std::string take(JobRec::Admission& a);  // returns the path, sets a, clears both
void        clear();                     // clears the path and the admission
// Final review, I1: clear() iff the armed run belongs to admission `a` (the launch
// guard's unwind). Never allocates or throws.
// True while the stash is the one set for admission `a`.
bool holds(const JobRec::Admission& a) noexcept;
void clearIf(const JobRec::Admission& a) noexcept;
}
