// CompletionMark.h
//
// Tracks plot completion state on the SD card by prefixing successfully-
// completed filenames with U+2713 (✓). The prefix is the on-disk source
// of truth — no sidecar database. A single Setting (completion_marking)
// gates both adding the prefix at the job's finish and stripping it on re-run.
//
// Design spec: docs/plans/2026-04-27-completed-file-checkmark-design.md
// Plan:        docs/plans/2026-04-27-completed-file-checkmark-plan.md
// Issue:       internal tracker
//
// Public seam: has_completion_prefix() is the predicate that future
// Plot Next File logic  should consume to detect completed
// files. Do not build a parallel detection mechanism.

#pragma once

#include <cstddef>
#include <string>

#include "Error.h"

namespace CompletionMark {

// UTF-8 encoding of U+2713 (✓), the completion sentinel byte sequence.
// Exact byte match — not Unicode-equivalence, not "check-like" glyphs.
// The prefix is a sentinel byte sequence the firmware writes and reads;
// treating other glyphs as equivalent invites a UTF-8 normalization
// rabbit hole and breaks the round-trip guarantee that what we wrote
// is what we read.
inline constexpr char   kPrefix[]  = "\xE2\x9C\x93";
inline constexpr size_t kPrefixLen = 3;

// Public seam for /. Returns true iff `basename` starts with
// the exact 3-byte sentinel. No I/O. Safe to call on null or empty
// input.
bool has_completion_prefix(const char* basename);

// There is no clobbering rename here (Codex C5): every mark rename is StartPrep::applyMark under
// the media lock (StartFw::mark: the finish's ✓, the hold-skip's ✗, the start's strip and
// put-back), and only the finish replaces an older ✓ copy (ruling 8, remove_no_sync).

// The start's rename (spec 2.7 step 2, 9.4), for StartFw's rename port: called under the media
// lock, so it makes no menu sync (no SD arena lock under MediaLock, spec 9.6); the caller runs
// sync_menu_after_rename after the lock. `from` and `to` are canonical VFS paths ("/sd/...").
// Never a clobber (ruling 2): an existing `to` refuses, and so does a stat of `to` that fails
// for any reason but ENOENT. Otherwise fsmut::rename (its mutation reservation and the upload
// cache's invalidation). True when renamed. Never throws.
bool rename_no_clobber(const char* from, const char* to) noexcept;
// The menu sync for a rename made by rename_no_clobber, after the media lock is released (it
// takes the SD arena lock and may redraw the menu).
void sync_menu_after_rename(const char* from, const char* to);

// The finish's removal of a superseded `✓` copy (plan ruling 8), for StartFw's remove port: called
// under the media lock, so it makes no menu sync (spec 9.6); the caller runs
// sync_menu_after_remove after the lock when the rename that followed failed. `path` is a
// canonical VFS path ("/sd/..."). Removes only a regular file (a directory, or a stat that fails,
// refuses), through fsmut::remove (its mutation reservation and the upload cache's invalidation).
// True when removed. Never throws.
bool remove_no_sync(const char* path) noexcept;
// The menu sync for a removal made under the media lock, after the lock is released (it takes
// the SD arena lock and may redraw the menu): drops the entry of `path` (canonical "/sd/...").
void sync_menu_after_remove(const char* path);

// NVS-backed toggle accessor. Reads fresh each call (no caching).
// Returns true when the feature is enabled.
bool completion_marking_enabled();

}  // namespace CompletionMark
