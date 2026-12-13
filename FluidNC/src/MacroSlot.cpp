// Copyright (c) 2026 Bantam Tools
// Use of this source code is governed by a GPLv3 license that can be found in the
// LICENSE file.

#include "MacroSlot.h"

#include <atomic>
#include <optional>

namespace MacroSlot {

namespace {
    std::optional<JobRec::SlotClaim> claim;
    std::atomic<uint32_t>            deferred { 0 };
}

bool start(JobRec::Machine& m, const JobRec::SlotWho& inputBuffer, bool idle, Queued (*run)(size_t), size_t n) {
    if (claim && !claim->held()) {
        claim.reset();  // stale: its slot was freed or converted
    }
    if (!idle || claim) {
        return false;
    }
    claim.emplace(m, inputBuffer, JobRec::SlotLabel::Macro);
    if (!claim->held()) {
        claim.reset();
        return false;
    }
    if (run(n) == Queued::Nothing) {
        claim.reset();  // done at once
    }
    return true;
}

const JobRec::SlotClaim* held() {
    return (claim && claim->held()) ? &*claim : nullptr;  // stale once converted or freed
}

void lineReturned(bool inputIdle) {
    if (claim && inputIdle) {
        claim.reset();
    }
}

void abandon() {
    claim.reset();
}

void defer(size_t n) {
    if (n < kDeferBits) {
        deferred.fetch_or(uint32_t(1) << n);
    }
}

uint32_t takeDeferred() {
    return deferred.exchange(0);
}

Escape checkEscapes(const std::string& macro, bool (*known)(const std::string& code)) {
    for (size_t i = 0; i < macro.length(); i++) {
        if (macro[i] != '#') {
            continue;
        }
        if ((i + 3) > macro.length()) {
            return Escape::Short;
        }
        if (!known(macro.substr(i + 1, 2))) {
            return Escape::Unknown;
        }
        i += 2;  // past the 3-character escape with the loop's ++; the same step as run_macro
    }
    return Escape::Ok;
}

}  // namespace MacroSlot
