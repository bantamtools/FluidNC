// Copyright (c) 2026 Bantam Tools
// Use of this source code is governed by a GPLv3 license (see LICENSE).
#pragma once

// SD mutation wrappers and the mutation reservation (spec 8.2, 8.3). Every SD
// mutation in FluidNC/src goes through these wrappers; a grep audit keeps raw
// std::filesystem remove, remove_all, rename, create_directory and
// create_directories out of the tree everywhere but FsMutate.cpp.
//
// For a path on the SD card each wrapper runs
//   reserve -> the std::filesystem call -> invalidate -> release
// so a file a job was admitted to open (the pin) cannot be deleted, replaced
// or renamed before the job opens it, and the upload cache never keeps a
// proof for a file that was written to. A refused reservation sets
// ec = std::errc::device_or_resource_busy and touches nothing; the caller
// gives its existing busy reply. Once a reservation is granted, invalidation
// and release run on every way out, a failed call or a throw included. A path
// that is not on the card (LocalFS) bypasses the hooks, and with no hooks
// installed (the host, and before boot wiring) every wrapper behaves exactly
// like the std::filesystem error_code overload.
//
// Write-opens are not fsmut calls. A writer that opens a file for writing
// holds a WriteScope from before the open until the file is closed and
// cleaned up, and hands it to the FileStream it opens (FileStream.h). Any
// other write-mode open of an SD path goes through writeOpen() and
// writeClosed(), which hold a reservation the same way.
//
// Writers exclude writers (PR 4 gate, R1): a reservation is refused while a
// held one names the same path, or either is recursive and an ancestor of the
// other, or either is unattributed. A writer's own nested steps still work:
// WriteScope::remove takes no second slot, and the mkdir -p of a parent
// (create_parent_directories) runs under the file's own reservation.
//
// Lock order: reserve, release and conflicts take JobRecord's critical
// section; invalidate takes the upload cache's. The wrappers call them one
// after another, never one inside another.
#include <cstdint>
#include <filesystem>
#include <string>
#include <system_error>

namespace fsmut {

// Any member may be null (that step is skipped); install(nullptr) is a plain
// pass-through. Paths are the SD form "/sd/..." (sdForm). Every hook must be
// callable from any task and must not throw.
struct Hooks {
    // JobRec::Machine::reserveMutation: a handle, or -1 when refused (the
    // paths cover the pin, conflict with a held reservation, or the pool is full).
    int (*reserve)(const char* a, const char* b, bool recursive);
    // JobRec::Machine::releaseMutation.
    void (*release)(int handle);
    // ApiV2::noteSdMutation (ApiV2Rules::applySdWrite): per path; a recursive
    // write, or a null `a`, clears the whole cache.
    void (*invalidate)(const char* a, const char* b, bool recursive);
    // JobRec::Machine::mutationWouldConflict: the reserve check, taking no slot.
    // No wrapper calls it since the unscoped write-open takes a real reservation
    // (PR 4 gate, R1); kept so a check-only caller has the same predicate.
    bool (*conflicts)(const char* a, const char* b, bool recursive);
    // JobRec::Machine::extendMutationToAncestors: before a write-open creates its missing
    // parent directories under its own reservation `handle` (third review, F4). False: a pin
    // or a foreign reservation names one of those directories; create nothing, reply busy.
    bool (*extendToAncestors)(int handle);
};
void install(const Hooks* h);

// The one place a writer's path is classified and normalised. The path is
// first read as FatFs reads it: a backslash read as '/' (PR 4 gate, R2), runs
// of separators collapsed, no trailing '/', and trailing dots and spaces
// dropped from each component. True when it then
// starts with "/sd" in any case, followed by '/' or the end; `out` is "/sd"
// followed by the rest. False, and `out` untouched, for anything else (LocalFS
// included). Non-ASCII case folding is not modelled (a known limitation).
bool sdForm(const std::filesystem::path& p, std::string& out);
// A path whose SD form has a component containing '~' may be an 8.3 short-name
// alias of a long name, which no comparison can match (PR 4 gate, R2). Every
// wrapper, WriteScope and writeOpen treats it as unattributed: its reservation
// covers every pin and conflicts with every writer, and its invalidation clears
// the whole cache. API names never contain '~' or a backslash, so cache keys
// need neither rule. A path given longer than JobRec::kMutationInputMax bytes is
// treated as unattributed the same way (final review, M), so JobRec never scans an
// unbounded path inside its critical section.

// Host tests only: `root` stands in for "/sd" (a scratch directory); a path
// under it reaches the hooks as "/sd/<rest>". nullptr restores "/sd".
void setSdRootForTest(const char* root);

// True when `ec` is a refused reservation: the caller gives its busy reply.
inline bool refused(const std::error_code& ec) {
    return ec == std::errc::device_or_resource_busy;
}

// The five wrappers. remove_all reserves recursively and clears the cache.
// rename reserves both endpoints recursively (a directory rename covers what
// is beneath it; a file has nothing beneath it, so for a file it is exact)
// and invalidates each endpoint.
bool           remove(const std::filesystem::path& p, std::error_code& ec);
std::uintmax_t remove_all(const std::filesystem::path& p, std::error_code& ec);
void           rename(const std::filesystem::path& from, const std::filesystem::path& to, std::error_code& ec);
bool           create_directory(const std::filesystem::path& p, std::error_code& ec);
bool           create_directories(const std::filesystem::path& p, std::error_code& ec);

// A write-mode open of `p` made with no WriteScope (FileStream). It takes a
// real reservation of `p` and holds it in `hold` until the close (PR 4 gate,
// R1), so no job is admitted to the file and no other writer touches it while
// it is open. Refused when the reservation is refused (the file is pinned for
// a job, another writer holds it, or the pool is full): refuse the open as
// busy; nothing is held or invalidated. Tracked: the whole cache was cleared
// (the open is not attributed to a cache entry), the open may go ahead, and
// every way out after this, the open's own failure included, must call
// writeClosed(hold). Untracked: off the card, or no hooks; nothing to do.
struct WriteHold {
    int  handle    = -1;
    bool tracked   = false;  // writeOpen returned Tracked and writeClosed has not run yet
    bool held      = false;  // a reservation was granted and is not yet released
    bool coversAll = false;  // the reservation is unattributed (it covers every path)
};
enum class WriteOpen { Untracked, Tracked, Refused };
WriteOpen writeOpen(const std::filesystem::path& p, WriteHold& hold);
// The close of a Tracked write-open: the whole cache is cleared again, so no
// proof recorded while the file was being written survives it, and then the
// reservation is released. Idempotent. Takes no path and allocates nothing:
// it runs from ~FileStream.
void writeClosed(WriteHold& hold) noexcept;

// The mkdir -p of an unscoped write-open's parent directory, made while that
// open's reservation is held in `hold` (WriteScope::create_parent_directories
// is the scoped form). With a reservation held the directories are created
// under it and no second slot is taken (second review, B3), so a parent that
// truncates to the same stored bytes as the file, or a pool that is otherwise
// full, cannot refuse its own open's mkdir. That is sound because the file's
// reservation already excludes every foreign writer that could act on the
// parent (a rename or recursive delete of any ancestor is recursive and covers
// the file), and creating a directory changes no file and no cache entry.
// A foreign writer or a pin may still name one of the directories to be
// created (a `$CD` output reserved at "/sd/new" while an upload creates
// "/sd/new" for "/sd/new/file.nc"), so the reservation is first extended to
// the ancestors of the file (Hooks::extendToAncestors, third review F4): when
// that is refused nothing is created and ec is busy (refused(ec)); once it is
// granted, later writers and admissions naming those directories conflict
// with the file's reservation until it is released.
// Without a reservation (off the card, or no hooks) it is create_directories.
bool create_parent_directories(const std::filesystem::path& parent, const WriteHold& hold, std::error_code& ec);

// A reservation of one write-open's target, held from before the open until
// the file is closed and cleaned up. The constructor reserves; ok() false
// means refused (the file is pinned for a job, another writer holds it, or the
// pool is full): open nothing and reply busy. The destructor invalidates the
// path and then releases. Off the card, or with no hooks, it holds nothing
// and ok() is true.
class WriteScope {
public:
    explicit WriteScope(const char* path);
    ~WriteScope() noexcept;
    WriteScope(const WriteScope&)            = delete;
    WriteScope& operator=(const WriteScope&) = delete;

    bool ok() const { return _ok; }
    // True when ok() and `p` is the path this scope was made for: the same SD
    // form (ASCII case-insensitively), or, off the card, the same normalised path.
    bool covers(const std::filesystem::path& p) const;
    // Removes the scope's own file under the reservation it already holds, so
    // the cleanup of a failed write is never refused: its own reservation does
    // not refuse it and it needs no second slot. As std::filesystem::remove;
    // busy, touching nothing, when ok() is false.
    bool remove(std::error_code& ec);
    // Ends the scope without invalidating its own path: the reservation is
    // released (the epoch still moves), the destructor does nothing more, and
    // ok() and covers() are false from here on.
    // Only for a write that succeeded and whose cache entry the caller has just
    // published under this reservation (the v2 upload, PR 4 gate R1); every
    // other way out keeps the destructor's invalidate-then-release.
    void commit() noexcept;
    // True when the reservation is unattributed and so covers every path.
    bool coversAll() const { return _held && _all; }
    // True when a reservation is held for the file (on the card, with hooks).
    bool holdsReservation() const { return _held; }
    // The mkdir -p of this open's parent directory, under this scope's own
    // reservation when one is held, never a second slot (as the WriteHold form
    // of create_parent_directories); otherwise create_directories.
    bool create_parent_directories(const std::filesystem::path& parent, std::error_code& ec) const;

private:
    std::string  _path;  // as given: the remove() target
    std::string  _sd;    // sdForm(_path), empty off the card
    const Hooks* _hooks  = nullptr;
    int          _handle = -1;
    bool         _held   = false;  // a reservation was granted: invalidate and release at the end
    bool         _ok     = true;
    bool         _all    = false;  // reserved unattributed: covers every path, invalidates the whole cache
};

}  // namespace fsmut
