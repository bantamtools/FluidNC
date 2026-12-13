// Copyright (c) 2026 Bantam Tools
// Use of this source code is governed by a GPLv3 license (see LICENSE).
#include "ResetRules.h"

namespace Pairing {
namespace ResetRules {

    bool mayResetToDefault(bool channelIsLocal, bool wordIsLocalOnly) {
        return channelIsLocal || !wordIsLocalOnly;
    }

}  // namespace ResetRules
}  // namespace Pairing
