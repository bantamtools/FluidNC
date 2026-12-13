#include "HashFS.h"
#include "FileStream.h"

#include <mbedtls/md.h>

#include <mutex>

std::map<std::string, std::string> HashFS::localFsHashes;

// Guards localFsHashes, which the protocol task ($Api/Info, $LocalFS/Hashes) and the Wi-Fi task
// (an upload's commit) both reach. A leaf: held only around a map operation, never while a file is
// read or hashed, a message is logged, or another lock is taken. Never taken in an ISR.
static std::mutex s_hashLock;

static char hexNibble(int i) {
    return "0123456789ABCDEF"[i & 0xf];
}

static Error hashFile(const std::filesystem::path& ipath, std::string& str) {  // No ESP command
    mbedtls_md_context_t ctx;

    uint8_t shaResult[32];

    try {
        FileStream inFile { ipath, "r" };
        uint8_t    buf[512];
        size_t     len;

        // Every step's code is checked (fix wave C6): a failed setup leaves the digest unwritten, so
        // any failure publishes no hash (info then reports the config's as unknown). The context is
        // freed whatever happened.
        mbedtls_md_init(&ctx);
        int rc = mbedtls_md_setup(&ctx, mbedtls_md_info_from_type(MBEDTLS_MD_SHA256), 0);
        if (rc == 0) {
            rc = mbedtls_md_starts(&ctx);
        }
        while (rc == 0 && (len = inFile.read(buf, 512)) > 0) {
            rc = mbedtls_md_update(&ctx, buf, len);
        }
        if (rc == 0) {
            rc = mbedtls_md_finish(&ctx, shaResult);
        }
        mbedtls_md_free(&ctx);
        if (rc != 0) {
            log_debug("Cannot hash file " << ipath << ": mbedtls " << rc);
            return Error::FsFailedRead;
        }
        if (inFile.readFailed()) {
            // A removed card or a read error: never a hash of a truncated file.
            log_debug("Cannot read file " << ipath);
            return Error::FsFailedRead;
        }
    } catch (const Error err) {
        log_debug("Cannot hash file " << ipath);
        return Error::FsFailedOpenFile;
    }

    str = '"';
    for (int i = 0; i < 32; i++) {
        uint8_t b = shaResult[i];
        str += hexNibble(b >> 4);
        str += hexNibble(b);
    }
    str += '"';

    return Error::Ok;
}

void HashFS::delete_file(const std::filesystem::path& path) {
    {
        std::lock_guard<std::mutex> lock(s_hashLock);
        localFsHashes.erase(path.filename());
    }
    log_debug("Deleting hash for " << path.filename());
}

bool HashFS::file_is_hashed(const std::filesystem::path& path) {
    int count = 0;
    for (auto it = path.begin(); it != path.end(); ++it) {
        ++count;
    }
    // The first component is "/", then e.g. "littlefs", then
    // the filename.  If there are more components, there is
    // a subdirectory and we do not hash it.
    if (count != 3) {
        return false;
    }
    auto fsname = *++path.begin();
    return fsname == "littlefs" || fsname == "spiffs" || fsname == "localfs";
}

void HashFS::rehash_file(const std::filesystem::path& path) {
    if (file_is_hashed(path)) {
        std::string hash;
        if (hashFile(path, hash) != Error::Ok) {
            delete_file(path);
            return;
        }
        {
            std::lock_guard<std::mutex> lock(s_hashLock);
            localFsHashes[path.filename()] = hash;
        }
        log_debug(path.filename() << " hash " << hash);
    }
}

// Hashes every top-level LocalFS file into a new map, outside the lock, then swaps it in whole, so
// a reader never finds the map emptied part-way. A failed directory open swaps in an empty map.
// Runs once, in setup() (Main.cpp), before the Wi-Fi bring-up and start_polling: a runtime call
// could drop a per-file update, since a rehash_file that lands between the walk and the swap is
// overwritten by the older map.
void HashFS::hash_all() {
    std::map<std::string, std::string> fresh;

    std::error_code ec;
    FluidPath       lfspath { "", localfsName, ec };
    if (!ec) {
        auto iter = stdfs::directory_iterator { lfspath, ec };
        if (ec) {
            log_error(lfspath << " " << ec.message());
        } else {
            for (auto const& dir_entry : iter) {
                const std::filesystem::path& path = dir_entry.path();
                if (!dir_entry.is_directory() && file_is_hashed(path)) {
                    std::string hash;
                    if (hashFile(path, hash) == Error::Ok) {
                        fresh[path.filename()] = hash;
                    }
                }
            }
        }
    }

    {
        std::lock_guard<std::mutex> lock(s_hashLock);
        localFsHashes.swap(fresh);
    }
}

std::string HashFS::hash(const std::filesystem::path& path) {
    if (file_is_hashed(path)) {
        std::lock_guard<std::mutex> lock(s_hashLock);
        auto                        it = localFsHashes.find(path.filename());
        if (it != localFsHashes.end()) {
            return it->second;
        }
    }
    return std::string();
}

std::map<std::string, std::string> HashFS::snapshot() {
    std::lock_guard<std::mutex> lock(s_hashLock);
    return localFsHashes;
}
