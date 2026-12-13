// Copyright (c) 2026 Bantam Tools
// Use of this source code is governed by a GPLv3 license (see LICENSE).
#pragma once

// The guard every OLED menu edit on the protocol task uses to suspend the
// polling task. Kept pure so the host tests can drive it
// (tests/ScopedSuspendTest.cpp) with a recording lock and fake suspend and
// resume. The device code instantiates it with the SD arena
// std::recursive_mutex and vTaskSuspend / vTaskResume(pollingTask).
//
// Why the lock comes first: the poller takes the arena lock to draw. A
// protocol-task edit that suspended the poller first could catch it holding
// that lock, then wait for it in its own redraw, and never reach the resume:
// the controller freezes. Taking the lock before the suspension means the
// poller is never suspended while it holds the lock.
//
// Order: lock(), suspend() in the constructor; resume(), unlock() in the
// destructor, so a throw from the edit still resumes the poller and releases
// the lock. If suspend() throws, the lock is released and nothing is resumed.
//
// FreeRTOS does not count suspensions: one vTaskResume undoes any number of
// vTaskSuspend calls. With the real poller hooks, do not nest guards; the
// inner destructor would resume the poller inside the outer guard. No arduino
// types.

#include <utility>

namespace Pairing {

template <class Lock, class Suspend, class Resume>
class ScopedSuspend {
public:
    ScopedSuspend(Lock& lock, Suspend suspend, Resume resume) : _lock(lock), _resume(std::move(resume)) {
        _lock.lock();
        try {
            suspend();
        } catch (...) {
            _lock.unlock();
            throw;
        }
    }
    ~ScopedSuspend() {
        _resume();
        _lock.unlock();
    }

    ScopedSuspend(const ScopedSuspend&)            = delete;
    ScopedSuspend& operator=(const ScopedSuspend&) = delete;

private:
    Lock&  _lock;
    Resume _resume;
};

}  // namespace Pairing
