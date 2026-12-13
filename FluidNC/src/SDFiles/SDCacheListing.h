// FluidNC/src/SDFiles/SDCacheListing.h
// Copyright (c) 2026 Bantam Tools
// Use of this source code is governed by a GPLv3 license that can be found in the
// LICENSE file.
//
// Serializes the SD menu's SDFileTable arena into the compact, count-framed,
// line-based "SDCACHE" listing format consumed by BT_SVG. Pure C++; no transport
// or hardware dependencies; host-testable.
//
// ZERO HEAP: the walk uses a fixed on-stack traversal stack and a fixed on-stack
// line buffer, so it allocates nothing on the heap regardless of file count. Each
// finished line is handed to a ListingSink. This matters on the device: a large
// card fills the arena to its cap, and building the whole listing in one growing
// std::string previously exhausted the fragmented heap (operator new -> bad_alloc
// -> abort). Streaming line-by-line keeps peak memory bounded.
//
// LOCKING: the caller MUST hold table.mutex() for the duration of the call. The
// walk only reads the arena; the sink decides how each line is delivered.

#pragma once

#include "src/SDFiles/SDFileTable.h"

#include <cstddef>
#include <cstdint>
#include <string>

namespace sdfiles {

// Maps a SortMode to its wire token (one token per order; never ambiguous).
const char* sortToken(SortMode mode);

// Receives one listing line at a time, WITHOUT a trailing newline. The
// implementation decides how to deliver and terminate it (serial channel, HTTP
// chunk, or a test buffer). Called once per line, in emission order.
class ListingSink {
public:
    virtual ~ListingSink() = default;
    virtual void line(const char* text) = 0;
};

// Streams the listing to `sink`: a header line, one line per live entry in the
// table's sort order and pre-order (each directory immediately followed by its
// subtree), then a terminator line. No heap allocation in the walk. The caller
// MUST hold table.mutex() across the call.
void serializeMenuCache(const SDFileTable& table, ListingSink& sink);

// The serializer's line buffer: the longest listing line plus its NUL.
constexpr size_t kMaxListingLineLen = kMaxNameLen + 64;
// The capacity a window buffer needs for a byte budget: the budget, plus one
// line that starts under it and ends over it, plus its '\n'.
constexpr size_t kListingWindowCapacity(size_t budget) {
    return budget + kMaxListingLineLen + 1;
}

// Where a windowed listing stands: the phase, the table revision it started
// from, and the pre-order walk's stack. Small (a few hundred bytes), kept by
// the caller between windows, so each window continues where the last one
// stopped: no re-walk.
struct ListingCursor {
    enum class Phase : uint8_t { Header, Body, End, Done };
    // A directory's children are one run of the sorted index
    // (SDFileTable::childRange): pos is the next index position, end one past
    // the last. Each row is then one indexAt(), with no search.
    struct Frame {
        uint16_t pos;
        uint16_t end;
    };
    Phase    phase    = Phase::Header;
    uint32_t revision = 0;
    int      sp       = 0;
    Frame    stack[kMaxDepth + 2];
};

enum class WindowResult {
    More,     // a window was appended; call again
    Done,     // the window holding SDCACHE-END was appended
    Changed,  // the table changed since the listing began: nothing appended
};

// One window of the listing, for a sender that must not hold the arena lock
// while it writes to a socket (WebServer /sdmenu): the next lines from
// `cursor`, each with '\n', appended to `out` until this window holds
// `budget` bytes or more (at least one line when any remain). Allocates
// nothing beyond `out` (none when `out` has kListingWindowCapacity(budget)
// reserved). The caller MUST hold table.mutex() across each call, and may
// release it between calls; if the table's revision moved in between, the
// call appends nothing and returns Changed, and the listing must be
// abandoned (the lines already sent belong to another state of the table).
WindowResult serializeMenuCacheWindow(const SDFileTable& table, ListingCursor& cursor, size_t budget, std::string& out);

// Receives a streamed listing one line at a time (no '\n'). Returns false to
// stop the listing: the line was not sent (out of time) or the host stopped
// reading (the line was sent but the reply is already cut).
class StreamSink {
public:
    virtual ~StreamSink()             = default;
    virtual bool line(const char* text) = 0;
};

enum class StreamResult {
    Done,     // every line, SDCACHE-END last, went to the sink
    Changed,  // the table changed mid-listing: no footer was sent
    Stopped,  // the sink stopped the listing: no footer, or a cut reply
};

// The $SD/ListMenu emitter: streams the whole listing to `sink` window by
// window (serializeMenuCacheWindow), taking table.mutex() only to fill each
// window, never while a line is being sent. `chunk` is the window buffer;
// reserve kListingWindowCapacity(window) in it to allocate nothing here.
StreamResult streamMenuCache(const SDFileTable& table, size_t window, std::string& chunk, StreamSink& sink);

// Streams the well-formed empty listing (n=0). Used when no SD-menu arena is
// available (no OLED / legacy backend). Matches serializeMenuCache() on an empty,
// freshly-built table.
void serializeEmptyMenuCache(ListingSink& sink);

}  // namespace sdfiles
