// Copyright (c) 2026 Bantam Tools
// Use of this source code is governed by a GPLv3 license (see LICENSE).
#pragma once

// The RAM flow state the Service guards with `_flows`: the code flow and the
// invite book. clearAll is clearFlows' RAM half (plan ruling 11). Pure.
#include "CodeFlow.h"
#include "InviteBook.h"

#include <cstdint>

namespace Pairing {

struct FlowBook {
    CodeFlow   code;
    InviteBook invites;
    void       clearAll(uint64_t now) {
        code.cancelAll(now);
        invites.clear();
    }
    // The factory reset's RAM half: as clearAll, but every code session is
    // forgotten rather than kept as Cancelled (CodeFlow::eraseAll).
    void eraseAll(uint64_t now) {
        code.eraseAll(now);
        invites.clear();
    }
};

}  // namespace Pairing
