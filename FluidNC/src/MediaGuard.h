// Copyright (c) 2026 Bantam Tools
// Use of this source code is governed by a GPLv3 license (see LICENSE).
//
// "Run this only if the card is unchanged" (spec 9.6, K3, K7). The one copy of the rule
// behind every SD operation bound to one card that runs after the card was checked: an SD
// upload's cleanup removal and signed commit (UploadCleanup::withCardUnchanged), a start's
// put-back of a removed completion mark (StartPrep::putBack), and every mark rename
// (StartPrep::applyMark: the finish's ✓, the hold-skip's ✗).
//
// The generation `expectGen` was read earlier (under the lock or not). Under `lock`
// (MediaLock::mutex()), a detect-blind period or any other generation means the same name may
// now be another card's file, so fn is not called. The comparison and fn are atomic with
// respect to a card-detect edge, which bumps the generation under the same lock.
//
// Only the check and fn run under the lock: no menu sync, no SD arena lock, no FluidPath
// destroyed inside fn (MediaLock.h). Pure, header-only; host-tested in tests/StartPrepTest.cpp.
#pragma once

#include <cstdint>
#include <mutex>

namespace MediaGuard {

enum class Step : uint8_t { Ran, SkippedCardChanged };

// Under `lock`: when blind() or currentGen() != expectGen, SkippedCardChanged without calling
// fn; else fn() and Ran. fn's result, if any, is the caller's to capture.
template <class Lock, class Gen, class Blind, class Fn>
Step underSameCard(Lock& lock, uint32_t expectGen, Gen&& currentGen, Blind&& blind, Fn&& fn) {
    std::lock_guard<Lock> guard(lock);
    if (blind() || currentGen() != expectGen) {
        return Step::SkippedCardChanged;
    }
    fn();
    return Step::Ran;
}

}  // namespace MediaGuard
