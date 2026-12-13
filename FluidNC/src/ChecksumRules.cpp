// Copyright (c) 2026 Bantam Tools
// Use of this source code is governed by a GPLv3 license (see LICENSE).
#include "ChecksumRules.h"

namespace ChecksumRules {

Step step(bool onProtocolTask, bool idleOrAlarm, bool abort) {
    if (abort) {
        return Step::StopAborted;
    }
    if (!idleOrAlarm) {
        return Step::StopBusy;
    }
    return onProtocolTask ? Step::Pump : Step::Yield;
}

}  // namespace ChecksumRules
