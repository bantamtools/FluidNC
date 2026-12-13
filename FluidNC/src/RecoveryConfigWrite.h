// Copyright (c) 2026 Bantam Tools
// Use of this source code is governed by a GPLv3 license (see LICENSE).
#pragma once

#include <cstdint>

// Writes the recovery config.yaml in one pass: remove, check gone, write,
// check present. There is no retry and, by construction, no format: the ops
// table has no format member .
struct RecoveryFsOps {
    void* ctx;
    bool (*remove)(void* ctx, const char* path);                   // true = removed or absent
    bool (*exists)(void* ctx, const char* path);
    bool (*write)(void* ctx, const char* path, const char* text);  // true = opened and fully written
};

enum class RecoveryWriteResult : int8_t { Ok, DeleteFailed, OpenFailed, VerifyFailed };

RecoveryWriteResult write_recovery_config(const RecoveryFsOps& ops, const char* path, const char* yaml);
