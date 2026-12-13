// Copyright (c) 2021 -	Mitch Bradley
// Use of this source code is governed by a GPLv3 license that can be found in the LICENSE file.

// The Channel class is for controlling FluidNC via a two-way communications
// channel, such as a USB serial link, a Bluetooth serial link, a Telnet-style
// TCP connection or a WebSocket stream.  Channel inherits from the Arduino
// File Stream (character input), which inherits from Print (character output).
//
// On top of those base classes, Channel adds the pollLine() method to collect
// a line of input - delimited by newline - while processing "realtime characters"
// that take effect immediately without regard to line boundaries.  It further
// adds the ack() method for flow control, to prevent GCode senders from
// overrunning input buffers.  The default implementation of ack() sends
// "ok" and "error:" messages via the standard Grbl serial protocol, but it
// could be implemented in other ways for different channel protocols.

#pragma once

#include "Error.h"  // Error
#include "GCode.h"  // gc_modal_t
#include "Types.h"  // State
#include "ChannelInputQueue.h"  // ChannelInputQueue (_queue)
#include "OutputQueueRules.h"   // OutputQueue::ReplyHold (_replyHold)
#include "LineIngress.h"        // LineIngress (_ingress)
#include <Stream.h>
#include <freertos/FreeRTOS.h>  // TickType_T
#include <queue>  // no longer used here; kept for files that get std::queue transitively
#include <atomic>
#include <cstdint>

template <class T>
class KillList;  // KillList.h

namespace JobRec {
    struct Admission;  // JobRecord.h
}

// A fresh slot generation for each channel (spec 2.1): a channel retired and replaced at the
// same address is another slot owner. Header-only, so pausesim needs no new .cpp.
inline uint32_t nextChannelSlotGen() {
    static std::atomic<uint32_t> g { 0 };
    return ++g;
}

class Channel : public Stream {
public:
    static const int maxLine = 255;

protected:
    const char* _name;
    char        _line[maxLine];
    size_t      _linelen;
    bool        _addCR     = false;

    // The line just completed is refused with error:11 (too long, a refused
    // WebSocket frame, or a queue loss).  Set by pollLine on the polling task
    // just before it returns that line; taken there when the line is published
    // (Protocol.cpp polling_loop), so it travels with the line.  flushRx()
    // clears it.
    std::atomic<bool> _lineOverflow { false };
    bool              _lineOverflowing = false;  // base lineComplete: current line is over maxLine
    char              _lastWasCR       = false;

    // Per-byte ingress classifier (realtime only at line start, resync after queue loss).
    LineIngress _ingress;
    // True for channels whose _queue is filled by another task or by macros with
    // unclassified bytes (WSChannel, inputBuffer); pollLine classifies those on pop.
    bool _queueFromOutside = false;

    // Input bytes saved for later (pollLine with no line buffer, WS/macro pushes).
    // Allocated on first push, so the many channels that never queue (FileStream,
    // InputFile, ...) carry no ~560 B deque map+node. See ChannelInputQueue.h.
    ChannelInputQueue _queue;

    const uint32_t _slotGen;

    uint32_t _reportInterval = 0;
    int32_t  _nextReportTime = 0;

    gc_modal_t _lastModal;
    uint8_t    _lastTool;
    float      _lastSpindleSpeed;
    float      _lastFeedRate;
    State      _lastState;
    MotorMask  _lastLimits;
    bool       _lastProbe;
//    char       _lastComment[maxLine];

    bool       _reportWco = true;
    CoordIndex _reportNgc = CoordIndex::End;

    // Set by AllChannels::kill() when the channel is first queued for
    // deletion.  Guards against enqueueing the same pointer twice, which
    // would cause a double-free when the kill queue is drained.
    //  Atomic: kill() can be called concurrently from the output task,
    // the polling task, and core-1 (InputFile); a non-atomic check-then-set
    // would let two callers both win and enqueue the pointer twice -> double free.
    std::atomic<bool> _killed { false };

    // (Task 22b) Link in AllChannels' pending-deletion list (KillList.h).
    // Written only by KillList: by the one kill() whose setKilled() won, then by
    // the poller's drain. Never read by anything else.
    Channel* _killNext = nullptr;
    template <class T>
    friend class KillList;

    // Number of queued output messages (LogMessage) that still hold a raw
    // pointer to this channel and have not yet been delivered. The output
    // pipeline in Protocol.cpp increments it when a message is queued and
    // decrements it after the message is delivered or dropped. AllChannels
    // ::pollLine() will not free a killed channel while this is nonzero, so
    // the output task never delivers a message to a freed channel. Touched
    // from the producer, output, and polling tasks, hence atomic.
    std::atomic<int32_t> _pendingOut { 0 };

    // (BT_SVG ) Set while a command writes a reply a host parses (e.g. the
    // $SD/ListMenu listing): lines sent to this channel then wait for queue
    // space like an ack instead of being dropped (OutputQueueRules.h).
    OutputQueue::ReplyHold _replyHold;

    // ( Stage 2 / M4) Guard _queue against cross-task access. After the WS server
    // moves to the wifi_task, WSChannel::push (wifi_task) races the poller's pollLine
    // front/pop/size on the same std::queue -> a concurrent push can realloc the deque
    // under the poller and corrupt the heap. WSChannel overrides these with a per-channel
    // portMUX; non-network channels (USB/telnet/OLED) keep the no-op (zero overhead, their
    // _queue is poller-only). Each critical section wraps ONLY a _queue structural op —
    // never a socket op or an AllChannels call (lock order: AllChannels::_mutex -> this).
    virtual void lockInput() {}
    virtual void unlockInput() {}

public:
    // Accessor used by AllChannels::kill() to make enqueue idempotent.
    //  Atomic compare-exchange: exactly ONE caller wins the false->true
    // transition and returns true (and thus enqueues the kill once); concurrent
    // callers get false. Replaces the racy check-then-set.
    bool setKilled() {
        bool expected = false;
        return _killed.compare_exchange_strong(expected, true, std::memory_order_acq_rel);
    }

    // Output-queue reference accounting. Increment when a LogMessage that
    // points at this channel is queued; decrement once it has been delivered
    // or dropped. pendingOut() reports whether any queued message still
    // references this channel.
    void    pendingOutInc() { _pendingOut.fetch_add(1, std::memory_order_acq_rel); }
    void    pendingOutDec() { _pendingOut.fetch_sub(1, std::memory_order_acq_rel); }
    int32_t pendingOut() const { return _pendingOut.load(std::memory_order_acquire); }

    // A command handler holds its reply for its own duration with
    // OutputQueue::ReplyHold::Scope hold(out.replyHold(), reply_hold_owner());
    OutputQueue::ReplyHold& replyHold() { return _replyHold; }

    Channel(const char* name, bool addCR = false) : _name(name), _linelen(0), _addCR(addCR), _slotGen(nextChannelSlotGen()) {}
    virtual ~Channel() = default;

    // The operation slot (spec 2.2). slotGen(): this channel's owner generation, set once here.
    // jobAdmission(): the admission whose file this channel reads (InputFile), else nullptr.
    // isMacroInput(): the channel a macro's lines arrive on (WebUI::inputBuffer).
    // inputIdle(): nothing queued and no partial line. Race-free for inputBuffer only on the
    // protocol task while that channel's line is active (the poller then reads realtime only).
    uint32_t                         slotGen() const { return _slotGen; }
    virtual const JobRec::Admission* jobAdmission() const { return nullptr; }
    virtual bool                     isMacroInput() const { return false; }
    bool                             inputIdle() const { return _queue.empty() && _linelen == 0; }

    virtual void     handle() {};
    virtual Channel* pollLine(char* line);
    virtual void     ack(Error status);
    const char*      name() { return _name; }

    // A local channel is one at the machine or over a cable: USB or UART.
    // Network channels (HTTP, WebSocket, telnet) are not local. Local-only
    // settings and commands refuse writes from any other channel.
    virtual bool isLocal() const { return false; }

    // ( Phase-2 Stage 1) Drain this channel's TX ring, doing the actual
    // (possibly blocking) socket send. Network channels (WSChannel/TelnetClient)
    // override; all others are a no-op. `buf`/`cap` is a shared, single-consumer
    // scratch buffer the drain copies each record into before sending (so no
    // lock is held across the send). Sets committedAny=true if at least one
    // record was sent this pass; returns true if records remain (bound hit or
    // back-pressure). See AllChannels::drainTxRings().
    virtual bool drainTx(uint8_t* buf, size_t cap, bool& committedAny) { return false; }

    // rx_buffer_available() is the number of bytes that can be sent without overflowing
    // a reception buffer, even if the system is busy.  Channels that can handle external
    // input via an interrupt or other background mechanism should override it to return
    // the remaining space that mechanism has available.
    // The queue can handle more than 256 characters but we don't want it to get too
    // large, so we report a limited size.
    virtual int rx_buffer_available() { return std::max(0, 256 - int(_queue.size())); }

    // flushRx() discards any characters that have already been received.  It is used
    // after a reset, so that anything already sent will not be processed.
    virtual void flushRx();

    // realtimeOkay() returns true if the channel can currently interpret the character as
    // a Grbl realtime character.  Some situations where it might return false are when
    // the channel is being used for file upload or if the channel is doing line editing
    // and is in the middle of an escape sequence that could include what would otherwise
    // be a realtime character.
    virtual bool realtimeOkay(char c) { return true; }

    // lineComplete() accumulates the character into the line, returning true if a line
    // end is seen.
    virtual bool lineComplete(char* line, char c);

    // Returns true once if the last completed line overflowed, and clears the flag.
    // The polling task takes it when it publishes the line, and the protocol loop
    // refuses such a line with Error::Overflow.
    bool takeLineOverflow() { return _lineOverflow.exchange(false); }

    // Puts the ingress classifier back at line start, as after a flush, without
    // discarding anything.  Called while polling is paused, at the end of an
    // XModem transfer, whose bytes were never classified.
    void resetIngress() { _ingress.reset(); }

    // discardPartialLine() drops the line being accumulated, after the input queue
    // lost bytes.  Subclasses with a line editor also restart it.
    virtual void discardPartialLine() {
        _linelen         = 0;
        _lastWasCR       = false;
        _lineOverflowing = false;
    }

    virtual size_t timedReadBytes(char* buffer, size_t length, TickType_t timeout) {
        setTimeout(timeout);
        return readBytes(buffer, length);
    }

    virtual void stopJob() {}

    size_t timedReadBytes(uint8_t* buffer, size_t length, TickType_t timeout) { return timedReadBytes((char*)buffer, length, timeout); }

    bool setCr(bool on) {
        bool retval = _addCR;
        _addCR      = on;
        return retval;
    }

    void notifyWco() { _reportWco = true; }
    void notifyNgc(CoordIndex coord) { _reportNgc = coord; }

    int peek() override { return -1; }
    int read() override { return -1; }
    int available() override { return _queue.size(); }

    uint32_t     setReportInterval(uint32_t ms);
    uint32_t     getReportInterval() { return _reportInterval; }
    virtual void autoReport();
    void         autoReportGCodeState();
};
