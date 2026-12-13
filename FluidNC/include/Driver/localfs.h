#pragma once
#include <filesystem>
#include <string>

bool localfs_format(const char* fsname);
bool localfs_mount();
void localfs_unmount();

// The canonical VFS path ("/sd/...", "/littlefs/..."). Reentrant.
std::string canonicalPath(const char* filename, const char* defaultFs);

std::uintmax_t localfs_size();

extern const char* localfsName;

// Set at boot when a non-blank local filesystem partition failed to mount.
// It was left intact (not formatted); the machine raises ConfigAlarm .
extern bool localfs_damaged;

constexpr const char* sdName       = "sd";
constexpr const char* spiffsName   = "spiffs";
constexpr const char* littlefsName = "littlefs";

#ifdef USE_LITTLEFS
constexpr const char* defaultLocalfsName = littlefsName;
#else
constexpr const char* defaultLocalfsName = spiffsName;
#endif
