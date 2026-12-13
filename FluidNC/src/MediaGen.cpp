// Copyright (c) 2026 Bantam Tools
// Use of this source code is governed by a GPLv3 license (see LICENSE).
#include "MediaGen.h"

#include <atomic>

namespace MediaGen {

    namespace {
        std::atomic<uint32_t> generation { 1 };
        std::atomic<uint32_t> detect_blind { 0 };
        std::atomic<uint32_t> pending_blind_exits { 0 };

        void bump() {
            generation.fetch_add(1, std::memory_order_relaxed);
        }
    }

    uint32_t current() {
        return generation.load(std::memory_order_relaxed);
    }

    void onMountResult(bool was_mounted, bool now_mounted) {
        if (!was_mounted && now_mounted) {
            bump();
        }
    }

    void onUnmount(bool was_mounted) {
        if (was_mounted) {
            bump();
        }
    }

    void onCardDetectEdge() {
        bump();
    }

    void blindEnter() {
        detect_blind.fetch_add(1, std::memory_order_acq_rel);
        bump();
    }

    void blindExit() {
        bump();
        detect_blind.fetch_sub(1, std::memory_order_acq_rel);
    }

    bool blind() {
        return detect_blind.load(std::memory_order_acquire) > 0;
    }

    void armPendingBlindExit() {
        pending_blind_exits.fetch_add(1, std::memory_order_acq_rel);
    }

    uint32_t takePendingBlindExits() {
        return pending_blind_exits.exchange(0, std::memory_order_acq_rel);
    }

    void resetForTest() {
        generation.store(1);
        detect_blind.store(0);
        pending_blind_exits.store(0);
    }

}
