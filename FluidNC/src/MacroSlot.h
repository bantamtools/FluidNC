// Copyright (c) 2026 Bantam Tools
// Use of this source code is governed by a GPLv3 license that can be found in the
// LICENSE file.
//
// A macro's single slot claim (spec 2.4.1, K1). Host-testable: no firmware headers.
// The claim is held from the macro's start until its lines have run, so the lines
// the macro pushes (homing, settings, a file run) use the held claim.
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

#include "JobRecord.h"

namespace MacroSlot {

enum class Queued : uint8_t { Line, Nothing };  // what Macros::run_macro reports

// Refused (false, nothing pushed) unless idle and the claim succeeds. `run` queues the
// macro's lines; Nothing means no line was queued, so the claim is done at once.
bool start(JobRec::Machine& m, const JobRec::SlotWho& inputBuffer, bool idle, Queued (*run)(size_t), size_t n);

// The macro's claim while the machine still holds it, else nullptr (a claim the slot was
// converted or freed away from is stale and reads as none).
const JobRec::SlotClaim* held();

// After each inputBuffer line: the macro is done when the input is idle.
void lineReturned(bool inputIdle);

// Drop the macro's claim (done): a reset emptied inputBuffer.
void abandon();

// F5: a macro trigger pumped off the protocol task (an HTTP SD checksum pumps realtime events on
// wifi_task) is not run there: defer(n) records it and the protocol task's event pump runs each
// deferred macro once (takeDeferred returns the mask and clears it). n >= kDeferBits is dropped.
// Lock-free; callable from any task.
constexpr size_t kDeferBits = 32;
void             defer(size_t n);
uint32_t         takeDeferred();

// The macro's #xx realtime escapes, walked as Macros::run_macro walks them. Short: fewer than two
// characters after a '#'; Unknown: `known` refuses the code. run_macro checks the whole macro
// before it pushes anything, so a bad escape never leaves a partial line in inputBuffer (a line
// with no '\n' would keep inputIdle() false and strand the claim).
enum class Escape : uint8_t { Ok, Short, Unknown };
Escape checkEscapes(const std::string& macro, bool (*known)(const std::string& code));

}  // namespace MacroSlot
