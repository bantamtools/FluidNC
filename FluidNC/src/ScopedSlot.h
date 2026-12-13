// Copyright (c) 2026 Bantam Tools
// Use of this source code is governed by a GPLv3 license (see LICENSE).
#pragma once

// Sets a variable for the life of a scope and puts the old value back on any
// exit, including an exception (, R1c). Pure; host-tested in
// tests/ScopedSlotTest.cpp.
//
// ApiV2 points Web_Server::_v2ErrorSink at its capture function around the
// Web_Server upload calls and cleared it by hand afterwards. Once an
// out-of-memory exception can be caught (R1a), an exception between the set
// and the clear would have left every later v1 upload error going to the v2
// capture function.
template <class T>
class ScopedSlot {
public:
    ScopedSlot(T& slot, T value) : _slot(slot), _old(slot) { _slot = value; }
    ~ScopedSlot() { _slot = _old; }

    ScopedSlot(const ScopedSlot&)            = delete;
    ScopedSlot& operator=(const ScopedSlot&) = delete;

private:
    T& _slot;
    T  _old;
};
