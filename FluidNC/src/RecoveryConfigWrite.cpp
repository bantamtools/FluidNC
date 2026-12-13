// Copyright (c) 2026 Bantam Tools
// Use of this source code is governed by a GPLv3 license (see LICENSE).
#include "RecoveryConfigWrite.h"

RecoveryWriteResult write_recovery_config(const RecoveryFsOps& ops, const char* path, const char* yaml) {
    // Step 1: delete the existing config. Its result is not trusted; step 2 checks.
    ops.remove(ops.ctx, path);
    // Step 2: the old file must be gone.
    if (ops.exists(ops.ctx, path)) {
        return RecoveryWriteResult::DeleteFailed;
    }
    // Step 3: write the new config.
    if (!ops.write(ops.ctx, path, yaml)) {
        return RecoveryWriteResult::OpenFailed;
    }
    // Step 4: the new file must exist.
    if (!ops.exists(ops.ctx, path)) {
        return RecoveryWriteResult::VerifyFailed;
    }
    return RecoveryWriteResult::Ok;
}
