// Copyright (c) 2026 Bantam Tools
// Use of this source code is governed by a GPLv3 license that can be found in the
// LICENSE file.
//
// Command classes and the line route for the operation slot (spec 2.5, Table A).
// Host-testable: no firmware headers. A caller classifies a line with ofCommand,
// ofKey or ofGcodeLine, then asks route() whether the line claims the slot.
#pragma once

#include <cstddef>
#include <cstdint>

#include "JobRecord.h"

namespace SlotClass {

enum class Class : uint8_t { Read, Exempt, Start, Change };

struct Entry {
    const char*        fullName;
    Class              noArg;
    Class              withArg;
    JobRec::SlotLabel  label;  // the label a claim takes (Change and Start only)
};

const Entry* find(const char* fullName);  // ASCII case-insensitive; nullptr when absent
size_t       count();
const Entry& at(size_t i);

struct Decision {
    Class             cls;
    JobRec::SlotLabel label;
    bool operator==(const Decision& o) const { return cls == o.cls && label == o.label; }
};

Decision ofCommand(const Entry* e, bool hasValue);  // e null: {Change, Setting} (fail-safe)
Decision ofKey(bool hasValue);                      // settings, config-tree and unknown keys
Decision ofGcodeLine();                             // {Change, Gcode}

enum class Route : uint8_t { NoClaim, UseHeld, Claim };

struct LineFacts {
    Class cls;
    bool  jobFileLine;   // a line the running job reads from its own file
    bool  heldByCaller;  // the calling channel already holds the slot
};

// Read/Exempt or jobFileLine: NoClaim; heldByCaller: UseHeld; else Claim.
Route route(const LineFacts& f);

// K1: a Start inside a macro's claim relabels that claim to Prep.
bool relabelToPrep(Class cls, JobRec::SlotLabel heldLabel);

}  // namespace SlotClass
