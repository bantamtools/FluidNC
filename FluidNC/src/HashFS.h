#pragma once
#include <string>
#include <map>
#include <filesystem>

class HashFS {
public:
    static bool file_is_hashed(const std::filesystem::path& path);
    // Each takes the map's lock only around its map operation; hashing and logging run outside it.
    static void        delete_file(const std::filesystem::path& path);
    static void        rehash_file(const std::filesystem::path& path);
    static void        hash_all();
    static std::string hash(const std::filesystem::path& path);  // a copy made under the lock
    // A copy of every LocalFS hash, taken under the map's lock (for $LocalFS/Hashes).
    static std::map<std::string, std::string> snapshot();

private:
    // Read and written by the protocol task and the Wi-Fi task: only under s_hashLock (HashFS.cpp).
    static std::map<std::string, std::string> localFsHashes;
};
