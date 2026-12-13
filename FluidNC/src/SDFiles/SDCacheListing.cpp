// FluidNC/src/SDFiles/SDCacheListing.cpp
// Copyright (c) 2026 Bantam Tools
// Use of this source code is governed by a GPLv3 license that can be found in the
// LICENSE file.

#include "src/SDFiles/SDCacheListing.h"

#include <cstdio>   // snprintf
#include <cstring>  // memcpy
#include <mutex>    // std::lock_guard (streamMenuCache)

namespace {

char classChar(sdfiles::FileClass cls) {
    switch (cls) {
        case sdfiles::FileClass::Gcode:    return 'g';
        case sdfiles::FileClass::Firmware: return 'f';
        case sdfiles::FileClass::Config:   return 'c';
    }
    return '?';  // defensive; unreachable for valid enumerators
}

}  // namespace

namespace sdfiles {

const char* sortToken(SortMode mode) {
    switch (mode) {
        case SortMode::NameAsc:  return "name_asc";
        case SortMode::NameDesc: return "name_desc";
        case SortMode::Oldest:   return "date_old";
        case SortMode::Newest:   return "date_new";
    }
    return "name_asc";  // defensive; unreachable for valid enumerators
}

void serializeEmptyMenuCache(ListingSink& sink) {
    sink.line("SDCACHE-BEGIN n=0 sort=name_asc complete=1");
    sink.line("SDCACHE-END n=0");
}

// The next listing line into buf (cap >= kMaxListingLineLen), advancing the
// cursor; false once SDCACHE-END has been produced. Header, then the sorted
// pre-order walk (each directory line followed by its subtree; childAt()
// yields a directory's children in the table's sort order), then the END line.
// No heap: depth is bounded by kMaxDepth, so the cursor's stack is bounded.
static bool nextLine(const SDFileTable& table, ListingCursor& c, char* buf, size_t cap) {
    using Phase = ListingCursor::Phase;
    switch (c.phase) {
        case Phase::Header:
            snprintf(buf, cap, "SDCACHE-BEGIN n=%u sort=%s complete=%d", static_cast<unsigned>(table.liveCount()),
                     sortToken(table.sortMode()), table.scanComplete() ? 1 : 0);
            c.revision = table.revision();
            c.sp       = 0;
            {
                uint16_t first = 0, count = 0;
                table.childRange(kRootParent, first, count);
                c.stack[0] = { first, static_cast<uint16_t>(first + count) };
            }
            c.phase = Phase::Body;
            return true;
        case Phase::Body:
            while (c.sp >= 0) {
                ListingCursor::Frame& f = c.stack[c.sp];
                if (f.pos >= f.end) {
                    --c.sp;
                    continue;
                }
                const EntryId id = table.indexAt(f.pos++);

                const bool dir = table.isDir(id);

                // type | class | depth | basename
                char* p = buf;
                *p++    = dir ? 'D' : 'F';
                *p++    = '|';
                *p++    = dir ? '-' : classChar(table.fileClass(id));
                *p++    = '|';
                p += snprintf(p, 8, "%d", c.sp);  // depth == current stack level
                *p++ = '|';

                // Real on-disk basename: re-prepend the completion prefix when set.
                if (!dir && table.isCompleted(id)) {
                    memcpy(p, kCompletionPrefix, kCompletionPrefixLen);  // UTF-8 checkmark
                    p += kCompletionPrefixLen;
                }
                table.copyName(id, p, cap - static_cast<size_t>(p - buf));

                if (dir && c.sp + 1 <= static_cast<int>(kMaxDepth)) {
                    uint16_t first = 0, count = 0;
                    table.childRange(id, first, count);
                    ++c.sp;
                    c.stack[c.sp] = { first, static_cast<uint16_t>(first + count) };
                }
                return true;
            }
            c.phase = Phase::End;
            [[fallthrough]];
        case Phase::End:
            snprintf(buf, cap, "SDCACHE-END n=%u", static_cast<unsigned>(table.liveCount()));
            c.phase = Phase::Done;
            return true;
        case Phase::Done:
            break;
    }
    return false;
}

void serializeMenuCache(const SDFileTable& table, ListingSink& sink) {
    // One reusable on-stack line buffer: type|class|depth| + checkmark + name.
    char          buf[kMaxListingLineLen];
    ListingCursor c;
    while (nextLine(table, c, buf, sizeof(buf))) {
        sink.line(buf);
    }
}

WindowResult serializeMenuCacheWindow(const SDFileTable& table, ListingCursor& cursor, size_t budget, std::string& out) {
    if (cursor.phase != ListingCursor::Phase::Header && table.revision() != cursor.revision) {
        return WindowResult::Changed;
    }
    char         buf[kMaxListingLineLen];
    const size_t start = out.size();
    while (out.size() - start < budget && nextLine(table, cursor, buf, sizeof(buf))) {
        out += buf;
        out += '\n';
    }
    return cursor.phase == ListingCursor::Phase::Done ? WindowResult::Done : WindowResult::More;
}

StreamResult streamMenuCache(const SDFileTable& table, size_t window, std::string& chunk, StreamSink& sink) {
    ListingCursor cursor;
    for (;;) {
        chunk.clear();
        WindowResult r;
        {
            std::lock_guard<std::recursive_mutex> lk(table.mutex());  // held only to fill the window
            r = serializeMenuCacheWindow(table, cursor, window, chunk);
        }
        if (r == WindowResult::Changed) {
            return StreamResult::Changed;
        }
        // Each line of the window ends in '\n': hand them over one by one.
        size_t start = 0;
        for (size_t nl; (nl = chunk.find('\n', start)) != std::string::npos; start = nl + 1) {
            chunk[nl] = '\0';
            if (!sink.line(chunk.c_str() + start)) {
                return StreamResult::Stopped;
            }
        }
        if (r == WindowResult::Done) {
            return StreamResult::Done;
        }
    }
}

}  // namespace sdfiles
