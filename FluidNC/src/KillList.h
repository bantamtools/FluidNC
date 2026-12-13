// Copyright (c) 2026 Bantam Tools
// Use of this source code is governed by a GPLv3 license (see LICENSE).
#pragma once

// The pending-deletion list behind AllChannels::kill() (Task 22b). It replaces
// a 16-deep FreeRTOS queue that kill() and the deferred re-queue both sent to
// with a zero timeout: a full queue silently dropped the channel after
// setKilled() had latched, so it was never deleted. For a job InputFile that
// meant ~InputFile never ran onFileClosed, and teardownPending() refused every
// job launch and upload until reboot.
//
// An intrusive lock-free stack has no capacity, so a kill can never be lost:
//   - push() never blocks, never allocates and cannot fail. It takes no lock,
//     so it is safe from any task, with or without AllChannels::_mutex held,
//     and cannot deadlock against anything.
//   - drain() has ONE consumer (the poller, via AllChannels::pollLine). It
//     detaches the whole list with one exchange, so there is no ABA hazard
//     (producers only CAS-push; nothing pops a single node by CAS).
//   - A node the drain keeps (deferred) is pushed back after its pass and is
//     retried on the next drain; it cannot be dropped either.
//
// T must provide `bool setKilled()` (true for exactly one caller) and a
// `T* _killNext` member that KillList may write (Channel befriends it).
// The setKilled() latch is what keeps a node on the list at most once, so a
// node is retired (deleted) at most once.
//
// Header-only and free of FreeRTOS so it is host-tested
// (tests/KillListTest.cpp).

#include <atomic>

template <class T>
class KillList {
    std::atomic<T*> _head { nullptr };

    void push(T* n) {
        T* head = _head.load(std::memory_order_relaxed);
        do {
            n->_killNext = head;
        } while (!_head.compare_exchange_weak(head, n, std::memory_order_release, std::memory_order_relaxed));
    }

public:
    // AllChannels::kill(). True when this call queued `n`; false for null or
    // for a node already killed (the idempotence that prevents a double delete).
    bool kill(T* n) {
        if (!n || !n->setKilled()) {
            return false;
        }
        push(n);
        return true;
    }

    bool empty() const { return _head.load(std::memory_order_acquire) == nullptr; }

    // Single consumer. Calls retire(n) once per queued node, oldest kill first.
    // retire returns true when it freed n, false to keep n for a later drain.
    // Kept nodes are pushed back only after the pass, so one drain never
    // revisits a node it just deferred.
    template <class Retire>
    void drain(Retire retire) {
        T* list = _head.exchange(nullptr, std::memory_order_acquire);
        T* fifo = nullptr;  // reverse: the stack is newest-first
        while (list) {
            T* next       = list->_killNext;
            list->_killNext = fifo;
            fifo          = list;
            list          = next;
        }
        T* kept = nullptr;
        while (fifo) {
            T* next = fifo->_killNext;  // read before retire() may free fifo
            if (!retire(fifo)) {
                fifo->_killNext = kept;
                kept            = fifo;
            }
            fifo = next;
        }
        while (kept) {
            T* next = kept->_killNext;
            push(kept);
            kept = next;
        }
    }
};
