#include "Driver/localfs.h"
#include "Driver/spiffs.h"    // spiffs_format
#include "Driver/littlefs.h"  // littlefs_format
#include <cstddef>            // NULL
#include <cstdlib>            // malloc, free
#include <cstring>
#include "src/Config.h"
#include "esp_partition.h"
#include "src/LocalFsMountPolicy.h"

const char* localfsName = NULL;
bool        localfs_damaged = false;

static const esp_partition_t* find_partition(const char* label) {
    return esp_partition_find_first(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_ANY, label);
}

static bool has_partition(const char* label) {
    return find_partition(label) != NULL;
}

// True only when every byte of the partition reads as 0xFF (erased flash, a
// factory first boot). A read error counts as not blank, so it never leads to
// a format.
//
// Only the mount-failure path calls this, so its buffer is not a static (4 KB
// of internal DRAM held for the whole run; the HW85 RAM fix, 2026-10-01): a
// 4 KB heap buffer for this call, or, if the heap cannot spare one, a small
// stack chunk. The result is the same either way; only the read size differs.
static bool partition_is_blank(const char* label) {
    auto part = find_partition(label);
    if (part == NULL) {
        return false;
    }
    constexpr size_t kHeapChunk  = 4096;
    constexpr size_t kStackChunk = 256;
    uint8_t          stackBuf[kStackChunk];
    uint8_t*         heapBuf = static_cast<uint8_t*>(malloc(kHeapChunk));
    uint8_t*         buf     = heapBuf != NULL ? heapBuf : stackBuf;
    const size_t     chunk   = heapBuf != NULL ? kHeapChunk : kStackChunk;
    bool             blank   = true;
    for (size_t offset = 0; blank && offset < part->size; offset += chunk) {
        size_t len = part->size - offset;
        if (len > chunk) {
            len = chunk;
        }
        if (esp_partition_read(part, offset, buf, len) != ESP_OK) {
            blank = false;
            break;
        }
        for (size_t i = 0; i < len; ++i) {
            if (buf[i] != 0xFF) {
                blank = false;
                break;
            }
        }
    }
    free(heapBuf);  // free(NULL) is a no-op
    return blank;
}

bool localfs_mount() {
    LfsInputs in {};
    in.spiffs_partition   = has_partition(spiffsName);
    in.littlefs_partition = !in.spiffs_partition && has_partition(littlefsName);

    // Every probe mounts WITHOUT formatting .
    const char* label = in.spiffs_partition ? spiffsName : littlefsName;
    if (in.spiffs_partition) {
        in.spiffs_ok = !spiffs_mount(spiffsName, false);
        if (!in.spiffs_ok) {
            // Migration - littlefs in spiffs partition
            in.littlefs_ok = !littlefs_mount(spiffsName, false);
        }
    } else if (in.littlefs_partition) {
        in.littlefs_ok = !littlefs_mount(littlefsName, false);
    }
    if ((in.spiffs_partition || in.littlefs_partition) && !in.spiffs_ok && !in.littlefs_ok) {
        in.blank = partition_is_blank(label);
    }

    switch (decide_localfs_mount(in)) {
        case LfsAction::UseSpiffs:
            localfsName = spiffsName;
            return false;
        case LfsAction::UseLittlefs:
            localfsName = littlefsName;
            return false;
        case LfsAction::FormatSpiffs:
            if (!spiffs_mount(spiffsName, true)) {
                log_info("Created new spiffs filesystem on a blank partition");
                localfsName = spiffsName;
                return false;
            }
            log_error("Cannot create a local filesystem in the blank spiffs partition");
            return true;
        case LfsAction::FormatLittlefs:
            if (!littlefs_mount(littlefsName, true)) {
                log_info("Created new littlefs filesystem on a blank partition");
                localfsName = littlefsName;
                return false;
            }
            log_error("Cannot create a local filesystem in the blank littlefs partition");
            return true;
        case LfsAction::RefuseDamaged:
            localfs_damaged = true;
            // "" (not NULL) is the existing "no local filesystem" value (see
            // localfs_format); path code calls strlen/strcmp on it.
            localfsName = "";
            log_error("Local filesystem failed to mount and is not blank; it was NOT formatted. Use $LocalFS/Format=FORMAT to erase it");
            return true;
        case LfsAction::NoPartition:
        default:
            break;
    }
    log_error("The partition map has neither a spiffs partition nor a littlefs partition");
    return true;
}
void localfs_unmount() {
    if (localfsName == spiffsName) {
        spiffs_unmount();
        return;
    }
    if (localfsName == littlefsName) {
        littlefs_unmount();
        return;
    }
    localfsName = NULL;
}
bool localfs_format(const char* fsname) {
    if (!strcasecmp(fsname, "format") || !strcasecmp(fsname, "localfs")) {
        fsname = defaultLocalfsName;
    }
    if (!strcasecmp(fsname, spiffsName)) {
        localfs_unmount();
        if (!spiffs_format(spiffsName)) {
            if (!spiffs_mount(spiffsName)) {
                localfsName = spiffsName;
                return false;
            }
        }
    }
    if (!strcasecmp(fsname, littlefsName)) {
        localfs_unmount();
        if (!littlefs_format(littlefsName)) {
            if (!littlefs_mount(littlefsName)) {
                localfsName = littlefsName;
                return false;
            }
        }
        log_debug("Trying LittleFS in spiffs partition");
        if (!littlefs_format(spiffsName)) {
            if (!littlefs_mount(spiffsName)) {
                localfsName = littlefsName;
                return false;
            }
        }
        localfs_mount();
        return true;
    }
    localfsName = "";
    return true;
}

uint64_t localfs_size() {
    std::error_code ec;

    auto space = std::filesystem::space(localfsName, ec);
    if (ec) {
        return 0;
    }
    return space.capacity;
}

static void insertFsName(char* s, const char* prefix) {
    size_t slen = strlen(s);
    size_t plen = strlen(prefix);
    memmove(s + 1 + plen, s, slen + 1);
    memmove(s + 1, prefix, plen);
    *s = '/';
}

static bool replacedFsName(char* s, const char* replaced, const char* with) {
    if (*s != '/') {
        return false;
    }

    char*       head = s + 1;
    const char* tail = strchrnul(head, '/');  // tail string after prefix
    size_t      plen = tail - head;           // Prefix length
    size_t      rlen = strlen(replaced);      // replaced length

    if (plen != rlen) {
        return false;
    }

    if (strncasecmp(head, replaced, rlen) == 0) {
        // replaced matches the prefix of s

        size_t tlen = strlen(tail);
        size_t wlen = strlen(with);

        if (wlen != rlen) {
            // Move tail to new location
            memmove(head + wlen, tail, tlen + 1);
        }

        // Insert with at the beginning
        memmove(head, with, wlen);
        return true;
    }
    return false;
}

// Reentrant: the result is the caller's own string, so opens on different
// tasks (HTTP, protocol, polling) never share a buffer. The old static char[128] let a concurrent
// open swap another task's path, and a name near 128 characters overflowed
// it when the file system prefix was inserted.
std::string canonicalPath(const char* filename, const char* defaultFs) {
    // Room for the name, one inserted "/<fs>" prefix and the longest rename
    // of a file system name (localfs -> littlefs).
    std::string buf(strlen(filename) + 1 + strlen(defaultFs) + (localfsName ? strlen(localfsName) : 0) + 16, '\0');
    char*       path = &buf[0];
    strcpy(path, filename);

    // log_debug("filename is " << filename << " deffs " << defaultFs);

    // Map file system names to canonical form.  The input name is case-independent,
    // while the canonical name is lower case.
    if (!(replacedFsName(path, "localfs", localfsName) || replacedFsName(path, spiffsName, localfsName) ||
          replacedFsName(path, littlefsName, localfsName) ||
          // The following looks like a no-op but it is not because of case independence
          replacedFsName(path, sdName, sdName))) {
        if (*filename != '/') {
            insertFsName(path, "");
        }
        // path now begins with /
        if (!strcmp(defaultFs, "")) {
            // If the default filesystem is empty, insert
            // the local file system prefix
            insertFsName(path, localfsName);
        } else {
            // If the default filesystem is not empty, insert
            // the defaultFs name as the mountpoint name
            insertFsName(path, defaultFs);
        }
    }
    // log_debug("path is " << path);
    buf.resize(strlen(path));
    return buf;
}
