// Copyright (c) 2026 Bantam Tools
// Use of this source code is governed by a GPLv3 license (see LICENSE).
#pragma once

// Refuse an upload at its start when memory is short ( R3.6, owner
// decision 2026-10-05: 503, a new BT code, Retry-After). Checked at
// UPLOAD_FILE_START, before the upload allocates anything of its own (the
// FileStream, its buffers), on every upload route: v2
// /api/v2/files (ApiV2Rules::decideUploadStart, 503 low_memory) and v1
// /upload and /files (WebServer.cpp, 503 with a JSON status).
// Pure and header-only: host-tested in tests/UploadMemoryRulesTest.cpp and
// through ApiV2RulesTest.cpp.
//
// The inputs are the two values $Heap prints first: free is
// xPortGetFreeHeapSize() ("Heap free"), largest is the largest free internal
// 8-bit block ("maxblk").
//
// PROVISIONAL thresholds, pending a bench $Heap run with  R1, R3.1 and
// R3.4 in place. They come from the pass-B upload investigation: an upload
// start needs about 9-12 KB, and the hwm1 crash came with 1.37 KB free and a
// 372 B largest block. Below these values an upload is a near-certain
// failure, so only those are refused.
#include <cstdint>

namespace UploadMemoryRules {

constexpr uint32_t kMinFreeBytes    = 4096;  // PROVISIONAL: total free heap below this refuses
constexpr uint32_t kMinLargestBlock = 2048;  // PROVISIONAL: largest free block below this refuses
constexpr uint32_t kRetryAfterS     = 5;     // PROVISIONAL: the Retry-After the 503 carries, in seconds

constexpr bool memoryShort(uint32_t freeBytes, uint32_t largestBlock) {
    return freeBytes < kMinFreeBytes || largestBlock < kMinLargestBlock;
}

}  // namespace UploadMemoryRules
