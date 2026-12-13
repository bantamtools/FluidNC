// FluidNC/src/SDFiles/SDScan.cpp
// Copyright (c) 2026 Bantam Tools
// Use of this source code is governed by a GPLv3 license that can be found in the
// LICENSE file.

#include "src/SDFiles/SDScan.h"
#include "src/SDFiles/SDMenu.h"

#include <cstddef>
#include <cstring>
#include <string>

namespace sdfiles {
namespace SDScan {

// : callers may pass a card-relative path without the leading '/' (a WebUI or
// USB $SD/Run name such as "✓name.gcode"). SDMenu::resolvePath requires
// the rooted form and keeps that strict contract, so the path-keyed cache updates
// below root their arguments first. Null/empty -> empty (resolves to nothing).
static std::string rootedMenuPath(const char* p) {
    if (p == nullptr || p[0] == '\0') return std::string();
    if (p[0] == '/') return std::string(p);
    return std::string("/") + p;
}

bool addScannedEntry(SDFileTable& t, const char* relPath, bool isDir,
                     uint32_t mtime, FileClass cls) {
    if (relPath == nullptr || relPath[0] != '/') return false;
    if (isHiddenPath(relPath)) return false;
    const char* lastSlash = std::strrchr(relPath, '/');
    if (lastSlash == nullptr) return false;
    const char* basename = lastSlash + 1;
    if (basename[0] == '\0') return false;  // trailing slash -> no basename
    EntryId parent;
    if (lastSlash == relPath) {
        parent = kRootParent;  // child of root (e.g. "/a.gcode" or "/jobs")
    } else {
        size_t prefixLen = static_cast<size_t>(lastSlash - relPath);
        if (prefixLen >= 1024) return false;
        char prefixBuf[1024];
        std::memcpy(prefixBuf, relPath, prefixLen);
        prefixBuf[prefixLen] = '\0';
        parent = SDMenu::resolvePath(t, prefixBuf);
        if (parent == kInvalidEntry) return false;
    }
    EntryId id = t.addEntry(parent, cls, isDir, mtime, basename);
    return id != kInvalidEntry;
}

// Folders Windows creates at the root of removable cards . They hold no
// user files and would otherwise surface in the SDCACHE listing.
static const char* const kSystemRootFolders[] = { "System Volume Information", "$RECYCLE.BIN" };

// True if the first component of relPath ("/<first>" or "/<first>/...") equals
// name, ignoring ASCII case.
static bool firstComponentIs(const char* relPath, const char* name) {
    const char* p = relPath + 1;
    for (; *name != '\0'; ++p, ++name) {
        char a = *p, b = *name;
        if (a >= 'A' && a <= 'Z') a = static_cast<char>(a - 'A' + 'a');
        if (b >= 'A' && b <= 'Z') b = static_cast<char>(b - 'A' + 'a');
        if (a != b) return false;  // also stops at the terminator of a shorter path
    }
    return *p == '\0' || *p == '/';
}

bool isHiddenPath(const char* relPath) {
    if (relPath == nullptr) return false;
    // Hidden first component: path begins with "/.".
    if (relPath[0] == '/' && relPath[1] == '.') return true;
    // Windows system folder at the card root, and anything below it.
    if (relPath[0] == '/') {
        for (const char* name : kSystemRootFolders) {
            if (firstComponentIs(relPath, name)) return true;
        }
    }
    // Hidden leaf: basename (after the last '/') begins with '.'.
    const char* lastSlash = std::strrchr(relPath, '/');
    if (lastSlash != nullptr && lastSlash[1] == '.') return true;
    return false;
}

bool addOrReplaceEntry(SDFileTable& t, const char* relPath, bool isDir,
                       uint32_t mtime, FileClass cls) {
    if (relPath == nullptr || relPath[0] != '/') return false;
    if (isHiddenPath(relPath)) return false;
    const char* lastSlash = std::strrchr(relPath, '/');
    if (lastSlash == nullptr) return false;
    const char* basename = lastSlash + 1;
    if (basename[0] == '\0') return false;  // trailing slash -> no basename

    // Idempotent overwrite: the existing live entry at this exact path is dropped only once the
    // new leaf is in (below), so a failed add leaves it live and no id the sorted index still
    // holds is tombstoned and redirected (codex-verify #5).
    const EntryId existing = SDMenu::resolvePath(t, relPath);

    // Resolve the parent directory chain, creating missing directories as we go. Each
    // component's mark is stripped and matched exactly, so an event under /✓d/ or /✗d/
    // reuses that stored directory; a missing one is created from the raw component
    // (addEntry stores its mark).
    EntryId parent = kRootParent;
    const char* p = relPath + 1;
    while (p < lastSlash) {
        const char* end = p;
        while (end < lastSlash && *end != '/') ++end;
        size_t compLen = static_cast<size_t>(end - p);
        if (compLen == 0 || compLen > kMaxNameLen) return false;
        char buf[kMaxNameLen + 1];
        std::memcpy(buf, p, compLen);
        buf[compLen] = '\0';
        const char*    canon    = buf;
        size_t         canonLen = compLen;
        const MarkKind kind     = SDMenu::stripMarkInPlace(canon, canonLen);
        EntryId        child    = t.findChild(parent, canon, kind);
        if (child == kInvalidEntry) {
            child = t.addEntry(parent, FileClass::Gcode, /*isDir=*/true, 0, buf);
            if (child == kInvalidEntry) {
                t.compact();
                child = t.addEntry(parent, FileClass::Gcode, true, 0, buf);
                if (child == kInvalidEntry) return false;
            }
        }
        parent = child;
        p = (end < lastSlash) ? end + 1 : end;
    }

    // Append the leaf, with one compact-then-retry on a full arena; then drop the old entry.
    EntryId id = t.addEntry(parent, cls, isDir, mtime, basename);
    if (id == kInvalidEntry) {
        t.compact();
        id = t.addEntry(parent, cls, isDir, mtime, basename);
    }
    if (id != kInvalidEntry) {
        if (existing != kInvalidEntry) {
            t.removeEntry(existing);
        }
        return true;
    }
    // Still no room. At the entry limit nothing frees an id (compact() keeps them): fail with the
    // old entry live. Otherwise the arena is full: the old entry's bytes are exactly what the new
    // leaf needs (the same parent and name, so no directory was created above), so dropping it
    // and compacting makes the add succeed.
    if (existing == kInvalidEntry || t.atEntryLimit()) {
        return false;
    }
    t.removeEntry(existing);
    t.compact();
    return t.addEntry(parent, cls, isDir, mtime, basename) != kInvalidEntry;
}

bool removeEntryByPath(SDFileTable& t, const char* relPath) {
    EntryId id = SDMenu::resolvePath(t, rootedMenuPath(relPath).c_str());
    if (id == kInvalidEntry) return false;
    return t.removeEntry(id);
}

bool removeSubtreeByPath(SDFileTable& t, const char* relPath) {
    EntryId id = SDMenu::resolvePath(t, rootedMenuPath(relPath).c_str());
    if (id == kInvalidEntry) return false;
    t.removeSubtree(id);
    return true;
}

bool applyCompletionTransition(SDFileTable& t, const char* sourceRel,
                               const char* destRel) {
    // No destination says nothing about the new state: change nothing.
    if (destRel == nullptr || destRel[0] == '\0') return false;

    // The new mark is the destination leaf's exact mark (none, ✓ or ✗).
    const char*    lastSlash = std::strrchr(destRel, '/');
    const char*    leaf      = (lastSlash != nullptr) ? lastSlash + 1 : destRel;
    const MarkKind newMark   = markOf(leaf);

    // Resolve the source entry (pre-transition path). Nothing to do if absent.
    EntryId src = SDMenu::resolvePath(t, rootedMenuPath(sourceRel).c_str());
    if (src == kInvalidEntry) return false;

    // Resolve the twin (the existing entry at the destination path, with the exact
    // mark and the exact sibling name) unconditionally, BEFORE any mutation, while
    // src still carries its old mark and differs from the twin. The arena determines
    // whether a same-canonical twin exists; disk state (clobbered or not) is
    // irrelevant — stale twins must be collapsed regardless.
    EntryId twin = SDMenu::resolvePath(t, rootedMenuPath(destRel).c_str());

    // Remove the twin if it exists and is distinct from src.
    bool removed = false;
    if (twin != kInvalidEntry && twin != src) {
        t.removeEntry(twin);
        removed = true;
    }

    // Give the source entry its new mark.
    t.setMark(src, newMark);

    return removed;
}

}  // namespace SDScan
}  // namespace sdfiles
