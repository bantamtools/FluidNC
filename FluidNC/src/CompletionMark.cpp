// CompletionMark.cpp — see CompletionMark.h for the design.

#include "CompletionMark.h"

#include <cerrno>
#include <cstring>
#include <exception>
#include <filesystem>
#include <mutex>
#include <string>
#include <sys/stat.h>

#include "FsMutate.h"
#include "Machine/MachineConfig.h"  // config->_oled->_menu for menu state sync
#include "Menu.h"
#include "OLED.h"
#include "SDFiles/MenuSortConfig.h"  // sdfiles::menuSortMode()
#include "SDFiles/SDFileTable.h"     // sd_table().mutex() — arena lock
#include "SDFiles/SDScan.h"          // sdfiles::SDScan::applyCompletionTransition
#include "SettingsDefinitions.h"

namespace CompletionMark {

bool completion_marking_enabled() {
    // Read fresh each call. Two reads per job at most; no caching.
    // Null guard handles the early-boot window before make_settings()
    // has run; treat as disabled rather than crash.
    return completion_marking != nullptr && completion_marking->get() != 0;
}


bool has_completion_prefix(const char* basename) {
    if (basename == nullptr) {
        return false;
    }
    return std::strncmp(basename, kPrefix, kPrefixLen) == 0;
}

// Strip the leading "/sd" mount prefix from a fully-qualified SD
// path so the result matches the form the menu cache stores. The
// populate function in esp32/sdmmc.cpp / sdspi.cpp builds cache
// keys via `full_path.substr(strlen(base_path))` where `base_path`
// is "/sd" (no trailing slash), so the stored form is e.g.
// "/foo.gcode" -- with the leading slash preserved. Match "/sd"
// only when followed by '/' or end-of-string so paths like
// "/sdcard/..." don't get mis-stripped. Returns the input
// unchanged when the prefix isn't present.
static const char* strip_sd_prefix(const char* p) {
    if (p == nullptr) return p;
    if (strncmp(p, "/sd", 3) != 0) return p;
    char tail = p[3];
    if (tail != '/' && tail != '\0') return p;
    return p + 3;
}

// After a successful on-disk rename, propagates the completion state change into the
// arena (SDFileTable). `source_path` is the pre-rename fully-qualified path;
// `dest_path` is the post-rename path.
//
// When a same-canonical twin is collapsed, the sorted index changes, so rebuildIndex
// and a full repaint are triggered. When only the stored mark changes (no removal),
// the sort position is unchanged and no rebuild is needed.
static void sync_menu_after_transition(const char* source_path,
                                       const char*  dest_path) {
    if (config == nullptr || config->_oled == nullptr || config->_oled->_menu == nullptr) {
        return;
    }
    const char* source_rel = strip_sd_prefix(source_path);
    const char* dest_rel   = strip_sd_prefix(dest_path);
    bool indexChanged;
    {
        std::lock_guard<std::recursive_mutex> lk(config->_oled->_menu->sd_table().mutex());
        indexChanged = sdfiles::SDScan::applyCompletionTransition(
            config->_oled->_menu->sd_table(), source_rel, dest_rel);
        if (indexChanged) {
            config->_oled->_menu->sd_table().rebuildIndex(sdfiles::menuSortMode());
        }
    }
    if (indexChanged) {
        config->_oled->refresh_display(true);
    }
}

// When a removal took the destination off the disk but the rename then failed,
// the dest file is gone yet the menu still lists it. Drop the stale entry so
// the menu matches disk. Mirrors sync_menu_after_transition's locking and
// refresh. After the media lock (it takes the SD arena lock).
void sync_menu_after_remove(const char* dest_path) {
    if (config == nullptr || config->_oled == nullptr || config->_oled->_menu == nullptr) {
        return;
    }
    const char* dest_rel = strip_sd_prefix(dest_path);
    bool removed;
    {
        std::lock_guard<std::recursive_mutex> lk(config->_oled->_menu->sd_table().mutex());
        removed = sdfiles::SDScan::removeEntryByPath(
            config->_oled->_menu->sd_table(), dest_rel);
        if (removed) {
            config->_oled->_menu->sd_table().rebuildIndex(sdfiles::menuSortMode());
        }
    }
    if (removed) {
        config->_oled->refresh_display(true);
    }
}

void sync_menu_after_rename(const char* from, const char* to) {
    sync_menu_after_transition(from, to);
}

bool rename_no_clobber(const char* from, const char* to) noexcept {
    if (from == nullptr || to == nullptr || *from == '\0' || *to == '\0') {
        return false;
    }
    // Ruling 2: never replace `to`. A stat that cannot establish its absence refuses too.
    struct stat st;
    if (::stat(to, &st) == 0 || errno != ENOENT) {
        return false;
    }
    // The paths allocate, and so may the mutation reservation: out of memory is a failed rename.
    try {
        std::error_code ec;
        fsmut::rename(std::filesystem::path(from), std::filesystem::path(to), ec);
        return !ec;  // a refused reservation (fsmut::refused) is an error too
    } catch (...) {
        return false;
    }
}

bool remove_no_sync(const char* path) noexcept {
    if (path == nullptr || *path == '\0') {
        return false;
    }
    // Ruling 8: only a regular file is ever removed (never a directory, never on a failed stat).
    struct stat st;
    if (::stat(path, &st) != 0 || !S_ISREG(st.st_mode)) {
        return false;
    }
    // The path allocates, and so may the mutation reservation: out of memory is a failed removal.
    try {
        std::error_code ec;
        const bool      removed = fsmut::remove(std::filesystem::path(path), ec);
        return removed && !ec;  // a refused reservation (fsmut::refused) is an error too
    } catch (...) {
        return false;
    }
}

}  // namespace CompletionMark
