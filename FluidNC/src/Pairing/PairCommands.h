// Copyright (c) 2026 Bantam Tools
// Use of this source code is governed by a GPLv3 license (see LICENSE).
#pragma once

namespace Pairing {
// Registers the eight local-only $Pair/* commands. Called from
// make_user_commands(). Device only.
void registerCommands();
}
