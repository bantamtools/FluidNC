// Copyright (c) 2026 Bantam Tools
// Use of this source code is governed by a GPLv3 license (see LICENSE).

// The only file in FluidNC/src that calls the std::filesystem mutations
// directly. See FsMutate.h.
#include "FsMutate.h"
#include "JobRecord.h"  // kMutationInputMax: the one bound on a compared path (final review, M)

#include <atomic>

namespace fsmut {

namespace {

std::atomic<const Hooks*> s_hooks { nullptr };
std::string               s_root = "/sd";  // written only by setSdRootForTest (host tests)

char lowerAscii(char c) {
    return (c >= 'A' && c <= 'Z') ? char(c - 'A' + 'a') : c;
}

// FatFs reads a backslash as a separator, exactly like '/' (PR 4 gate, R2).
bool isSep(char c) {
    return c == '/' || c == '\\';
}

// The path as FatFs reads it: a backslash read as '/', runs of separators collapsed
// to one '/', no trailing '/' (but "/" stays), and trailing dots and spaces
// dropped from each component (FatFs strips them, so "x.nc." opens "x.nc"). A
// component left empty is dropped. Non-ASCII case folding is not modelled (a
// known limitation).
std::string normalise(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    size_t i = 0;
    while (i < s.size()) {
        if (isSep(s[i])) {
            ++i;
            continue;
        }
        size_t j = i;
        while (j < s.size() && !isSep(s[j])) {
            ++j;
        }
        size_t end = j;
        while (end > i && (s[end - 1] == '.' || s[end - 1] == ' ')) {
            --end;
        }
        if (end > i) {
            if (!out.empty() || isSep(s[0])) {
                out += '/';
            }
            out.append(s, i, end - i);
        }
        i = j;
    }
    if (out.empty() && !s.empty() && isSep(s[0])) {
        out = "/";
    }
    return out;
}

// A component containing '~' may be an 8.3 short-name alias of a long name
// ("LONGNA~1.GCO"), which no string comparison can match to that name. Such a
// write is treated as unattributed (PR 4 gate, R2): its reservation covers
// every pin and conflicts with every writer, and its invalidation clears the
// whole cache. API names never contain '~' (ApiV2Rules::validBareName).
bool maybeShortAlias(const std::string& sd) {
    return sd.find('~') != std::string::npos;
}

// Final review, M: the bound JobRec applies (JobRec::kMutationInputMax). A path given
// longer than that is treated as unattributed, as a possible alias is: its reservation
// covers every pin and conflicts with every writer, and its invalidation clears the whole
// cache. Decided on the path as given, before anything reaches a hook.
bool overlongInput(const std::string& given) {
    return given.size() > JobRec::kMutationInputMax;
}

std::error_code busy() {
    return std::make_error_code(std::errc::device_or_resource_busy);
}

const char* orNull(const std::string& s) {
    return s.empty() ? nullptr : s.c_str();
}

// One wrapper's reservation. Its destructor invalidates and releases, so both
// run on every way out of the wrapper once the reservation was granted: a
// failed call, and a throw (std::bad_alloc) from the std::filesystem call,
// included. A leaked reservation would hold one of the four slots for good.
struct Claim {
    const Hooks* h = nullptr;
    std::string  a, b;  // SD forms; empty is none
    bool         invalidateRecursive = false;
    int          handle              = -1;
    bool         held                = false;

    Claim() = default;
    Claim(const Claim&)            = delete;
    Claim& operator=(const Claim&) = delete;
    ~Claim() noexcept {  // only hook calls and string destructors: nothing allocates or throws
        if (!held) {
            return;
        }
        if (h->invalidate != nullptr) {
            h->invalidate(orNull(a), orNull(b), invalidateRecursive);
        }
        if (h->release != nullptr) {
            h->release(handle);
        }
    }

    // False when refused: ec is busy and the caller touches nothing. The path
    // copies (which can throw) are made before anything is reserved.
    bool take(const std::filesystem::path& p, const std::filesystem::path* q, bool reserveRecursive, bool invRecursive,
              std::error_code& ec) {
        h = s_hooks.load();
        if (h == nullptr) {
            return true;
        }
        std::string sp, sq;
        const bool  onP = sdForm(p, sp);
        const bool  onQ = q != nullptr && sdForm(*q, sq);
        if (!onP && !onQ) {
            return true;  // LocalFS: no reservation, no cache entry
        }
        if (onP) {
            a = std::move(sp);
            b = std::move(sq);
        } else {
            a = std::move(sq);
        }
        if (maybeShortAlias(a) || maybeShortAlias(b) || overlongInput(p.string()) ||
            (q != nullptr && overlongInput(q->string()))) {
            a.clear();  // unattributed: reserve and invalidate with no path
            b.clear();
        }
        invalidateRecursive = invRecursive;
        if (h->reserve != nullptr) {
            const int r = h->reserve(orNull(a), orNull(b), reserveRecursive);
            if (r < 0) {
                ec = busy();
                return false;
            }
            handle = r;
        }
        held = true;
        return true;
    }
};

}  // namespace

void install(const Hooks* h) {
    s_hooks.store(h);
}

void setSdRootForTest(const char* root) {
    s_root = root != nullptr ? normalise(root) : std::string("/sd");
}

bool sdForm(const std::filesystem::path& p, std::string& out) {
    const std::string s = normalise(p.string());
    const size_t      n = s_root.size();
    if (n == 0 || s.size() < n) {
        return false;
    }
    for (size_t i = 0; i < n; ++i) {
        if (lowerAscii(s[i]) != lowerAscii(s_root[i])) {
            return false;
        }
    }
    if (s.size() > n && s[n] != '/') {
        return false;  // "/sdcard": not the mount
    }
    out = "/sd" + s.substr(n);
    return true;
}

bool remove(const std::filesystem::path& p, std::error_code& ec) {
    Claim c;
    if (!c.take(p, nullptr, false, false, ec)) {
        return false;
    }
    return std::filesystem::remove(p, ec);
}

std::uintmax_t remove_all(const std::filesystem::path& p, std::error_code& ec) {
    Claim c;
    if (!c.take(p, nullptr, true, true, ec)) {
        return 0;
    }
    return std::filesystem::remove_all(p, ec);
}

void rename(const std::filesystem::path& from, const std::filesystem::path& to, std::error_code& ec) {
    // Reserved recursively without a stat: exact for a file (nothing is beneath
    // it) and complete for a directory. The cache holds only files in the card's
    // root, so invalidating each endpoint is complete for a directory too.
    Claim c;
    if (!c.take(from, &to, true, false, ec)) {
        return;
    }
    std::filesystem::rename(from, to, ec);
}

bool create_directory(const std::filesystem::path& p, std::error_code& ec) {
    Claim c;
    if (!c.take(p, nullptr, false, false, ec)) {
        return false;
    }
    return std::filesystem::create_directory(p, ec);
}

bool create_directories(const std::filesystem::path& p, std::error_code& ec) {
    Claim c;
    if (!c.take(p, nullptr, false, false, ec)) {
        return false;
    }
    return std::filesystem::create_directories(p, ec);
}

WriteOpen writeOpen(const std::filesystem::path& p, WriteHold& hold) {
    hold           = WriteHold {};
    const Hooks* h = s_hooks.load();
    std::string  s;
    if (h == nullptr || !sdForm(p, s)) {
        return WriteOpen::Untracked;
    }
    hold.coversAll = maybeShortAlias(s) || overlongInput(p.string());
    if (h->reserve != nullptr) {
        const int r = h->reserve(hold.coversAll ? nullptr : s.c_str(), nullptr, false);
        if (r < 0) {
            hold.coversAll = false;
            return WriteOpen::Refused;
        }
        hold.handle = r;
        hold.held   = true;
    }
    hold.tracked = true;
    if (h->invalidate != nullptr) {
        h->invalidate(nullptr, nullptr, true);
    }
    return WriteOpen::Tracked;
}

// Reached from ~FileStream: no path, no allocation, nothing that throws. The
// invalidate hook clears the cache under its portMUX and moves the epoch
// atomically; the release frees a slot under JobRecord's section. One after
// the other, never nested.
void writeClosed(WriteHold& hold) noexcept {
    if (!hold.tracked) {
        return;  // Untracked, Refused, or already closed
    }
    hold.tracked   = false;
    const Hooks* h = s_hooks.load();
    if (h != nullptr && h->invalidate != nullptr) {
        h->invalidate(nullptr, nullptr, true);
    }
    if (hold.held) {
        hold.held = false;
        if (h != nullptr && h->release != nullptr) {
            h->release(hold.handle);
        }
    }
    hold.handle = -1;
}

namespace {
// Under the open's own held reservation: no second slot (B3). The reservation is
// first extended to the ancestors of the open's path (third review, F4), which
// is refused while a pin or a foreign writer names one of them: busy, nothing
// created. Otherwise the ordinary wrapper (a pass-through off the card or with
// no hooks). The callers reach here only when the parent is not yet a directory.
bool mkdirUnder(const Hooks* h, bool ownHeld, int handle, const std::filesystem::path& parent, std::error_code& ec) {
    if (ownHeld) {
        if (h != nullptr && h->extendToAncestors != nullptr && handle >= 0 && !h->extendToAncestors(handle)) {
            ec = busy();
            return false;
        }
        return std::filesystem::create_directories(parent, ec);
    }
    return fsmut::create_directories(parent, ec);
}
}  // namespace

bool create_parent_directories(const std::filesystem::path& parent, const WriteHold& hold, std::error_code& ec) {
    return mkdirUnder(s_hooks.load(), hold.held, hold.handle, parent, ec);
}

WriteScope::WriteScope(const char* path) : _path(path != nullptr ? path : "") {
    if (!sdForm(_path, _sd)) {
        _sd.clear();
        return;
    }
    _hooks = s_hooks.load();
    if (_hooks == nullptr) {
        return;
    }
    _all = maybeShortAlias(_sd) || overlongInput(_path);
    if (_hooks->reserve != nullptr) {
        const int r = _hooks->reserve(_all ? nullptr : _sd.c_str(), nullptr, false);
        if (r < 0) {
            _ok = false;
            return;
        }
        _handle = r;
    }
    _held = true;
}

WriteScope::~WriteScope() noexcept {  // hook calls only: nothing allocates or throws
    if (!_held) {
        return;
    }
    if (_hooks->invalidate != nullptr) {
        _hooks->invalidate(_all ? nullptr : _sd.c_str(), nullptr, false);
    }
    if (_hooks->release != nullptr) {
        _hooks->release(_handle);
    }
}

void WriteScope::commit() noexcept {
    if (!_held) {
        return;
    }
    _held = false;  // the destructor now does nothing
    _ok   = false;  // and the scope covers nothing: its file is no longer reserved
    if (_hooks->release != nullptr) {
        _hooks->release(_handle);
    }
}

bool WriteScope::create_parent_directories(const std::filesystem::path& parent, std::error_code& ec) const {
    return mkdirUnder(_hooks, _held, _handle, parent, ec);
}

bool WriteScope::covers(const std::filesystem::path& p) const {
    if (!_ok) {
        return false;
    }
    std::string s;
    if (!sdForm(p, s)) {
        // Both off the card: the same path, compared as written (LocalFS is case-sensitive).
        return _sd.empty() && normalise(p.string()) == normalise(_path);
    }
    if (s.size() != _sd.size()) {
        return false;
    }
    for (size_t i = 0; i < s.size(); ++i) {
        if (lowerAscii(s[i]) != lowerAscii(_sd[i])) {
            return false;
        }
    }
    return true;
}

bool WriteScope::remove(std::error_code& ec) {
    if (!_ok) {
        ec = busy();
        return false;
    }
    return std::filesystem::remove(_path, ec);
}

}  // namespace fsmut
