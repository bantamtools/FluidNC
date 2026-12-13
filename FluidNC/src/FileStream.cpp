// Copyright (c) 2021 -	Mitch Bradley
// Use of this source code is governed by a GPLv3 license that can be found in the LICENSE file.

#include "FileStream.h"
#include "FileReadResult.h"
#include "FileOpenSize.h"
#include "FileStreamRules.h"
#include "FsMutate.h"
#include "Machine/MachineConfig.h"  // config->
#include "Utf8Bom.h"

#include <unistd.h>  // fsync

std::string FileStream::path() {
    return _fpath.c_str();
}

std::string FileStream::name() {
    return path();
}

int FileStream::available() {
    return size() - position();
}

int FileStream::read() {
    //  item 1: EOF is EOF even with a stale stdio error flag
    // (stdio_read_byte); a failed read is kReadError, never EOF.
    return stdio_read_byte(_fd);
}

int FileStream::peek() {
    return -1;
}

void FileStream::flush() {}

size_t FileStream::read(char* buffer, size_t length) {
    // A read error sets readFailed(), so a caller that stops on 0 does not
    // take it for the end of the file.
    return FileStreamRules::guardedBlock(_readFailed, [this, buffer, length](bool& err) {
        // A short read is a failure unless it ended at EOF .
        return stdio_read_block(_fd, buffer, length, err);
    });
}

size_t FileStream::write(uint8_t c) {
    return FileStream::write(&c, 1);
}

size_t FileStream::write(const uint8_t* buffer, size_t length) {
    // A read-only stream can still be handed bytes (e.g. an InputFile registered as a
    // broadcast channel receives log lines). fwrite on it would fail with EBADF and set
    // the stream's sticky error flag, which the read path then sees at EOF .
    if (!FileStreamRules::writeAllowed(_writable)) {
        return 0;
    }
    return fwrite(buffer, 1, length, _fd);
}

size_t FileStream::size() {
    return _size;
}

size_t FileStream::position() {
    if (_fd != nullptr) {
        long pos = ftell(_fd);
        if (pos >= 0) {
            _lastPos = size_t(pos);
        }
    }
    return _lastPos;
}

bool FileStream::skipUtf8Bom() {
    return skip_utf8_bom(_fd);
}

void FileStream::setup(const char* mode, Buffering buffering, const fsmut::WriteScope* scope) {
    bool opening = strcmp(mode, "w");

    // Spec 8.3 (Task 30): a write-open runs under the writer's own WriteScope,
    // passed in by the caller, or takes its own reservation here before
    // anything touches the card (PR 4 gate, R1), held in _hold until the
    // close. Passing the scope rather than setting a flag somewhere means no
    // other task's open can be taken for a scoped one.
    _writable = fopen_mode_writable(mode);
    // Whether the close must release is decided here, once: the close runs from
    // the destructor, where nothing may allocate (fsmut::writeClosed takes no path).
    const bool scoped = scope != nullptr && scope->covers(_fpath);
    if (_writable && !scoped) {
        switch (fsmut::writeOpen(_fpath, _hold)) {
            case fsmut::WriteOpen::Refused:
                log_info("Cannot write " << _fpath.c_str() << ": the file is pinned for a job or being changed");
                throw Error::AnotherInterfaceBusy;
            case fsmut::WriteOpen::Tracked:
                _unscoped = true;
                break;
            case fsmut::WriteOpen::Untracked:
                break;
        }
    }

    // From here a throw skips the destructor: the reservation just taken is
    // released before the throw propagates (noteUnscopedClose allocates nothing).
    try {
        // When creating a file, ensure parent directories exist (mkdir -p).
        // This makes file writes work regardless of whether the caller
        // pre-created the directory, giving consistent behavior across
        // XModem (USB) and HTTP (Wi-Fi) upload paths.
        // A file in the volume root, or in a directory that already exists, needs
        // none (, R3.1): create_directories allocates its work stack even then.
        // Made under the open's own reservation, never a second slot (second
        // review, B3): the scope's, or the unscoped open's _hold.
        if (!strcmp(mode, "w")) {
            auto parent = _fpath.parent_path();
            if (!parent.empty() && !FileStreamRules::isVolumeRoot(parent.c_str())) {
                std::error_code ec;
                if (!stdfs::is_directory(parent, ec)) {
                    if (scoped) {
                        scope->create_parent_directories(parent, ec);
                    } else {
                        fsmut::create_parent_directories(parent, _hold, ec);
                    }
                    // Third review, F4: a parent named by a pin or another writer's
                    // reservation is refused as busy, exactly as a refused write-open.
                    if (fsmut::refused(ec)) {
                        log_info("Cannot write " << _fpath.c_str() << ": its directory is pinned for a job or being changed");
                        throw Error::AnotherInterfaceBusy;
                    }
                    // Ignore any other ec — if directory creation fails, the fopen below
                    // will also fail and we'll report that error instead.
                }
            }
        }

        _fd = fopen(_fpath.c_str(), mode);

        if (!_fd) {
            log_verbose("Cannot " << (opening ? "open" : "create") << " file " << _fpath.c_str());
            throw opening ? Error::FsFailedOpenFile : Error::FsFailedCreateFile;
        }
        // The web upload stream gets no stdio buffer (, R3.4). newlib would
        // malloc BUFSIZ (1024 B) on the first write: ESP-IDF's FAT fstat leaves
        // st_blksize 0. FatFs already keeps a sector buffer in each FIL
        // (CONFIG_FATFS_PER_FILE_CACHE), so f_write takes any length at any offset
        // and the data and durability are the same: write() reaches f_write at
        // once instead of at the next fflush, and syncToMedia's fflush plus fsync
        // still ends in f_sync. Only the upload asks for it: it writes whole
        // chunks, while other writers (the $CD config dump, a token at a time)
        // would pay one VFS call per write. Not yet measured on the device, so
        // they keep the default. Must come before any I/O on the stream; a
        // failure just leaves the default buffering. Reads keep their buffer.
        if (FileStreamRules::unbufferedStdio(_writable, buffering == Buffering::Unbuffered)) {
            setvbuf(_fd, nullptr, _IONBF, 0);
        }
        // A throw from here on skips the destructor, so a failed size query
        // closes the file itself (FileOpenSize.h).
        bool sized = sizeOpenedOrClose(
            _fd, _size, [this](std::error_code& ec) { return size_t(stdfs::file_size(_fpath, ec)); }, [](FILE* f) { fclose(f); });
        if (!sized) {
            _fd = nullptr;  // sizeOpenedOrClose closed it
            log_verbose("Cannot size file " << _fpath.c_str());
            throw opening ? Error::FsFailedOpenFile : Error::FsFailedCreateFile;
        }
    } catch (...) {
        noteUnscopedClose();
        throw;
    }
}

FileStream::FileStream(const char* filename, const char* mode, const char* fs) : Channel("file"), _fpath(filename, fs) {
    setup(mode);
}

FileStream::FileStream(FluidPath fpath, const char* mode, Buffering buffering) : Channel("file") {
    std::swap(_fpath, fpath);
    setup(mode, buffering);
}

FileStream::FileStream(const char* filename, const char* mode, const fsmut::WriteScope& scope, const char* fs) :
    Channel("file"), _fpath(filename, fs) {
    setup(mode, Buffering::Default, &scope);
}

FileStream::FileStream(FluidPath fpath, const char* mode, const fsmut::WriteScope& scope, Buffering buffering) : Channel("file") {
    std::swap(_fpath, fpath);
    setup(mode, buffering, &scope);
}

bool FileStream::syncToMedia() {
    if (_fd == nullptr || fflush(_fd) != 0) {
        return false;
    }
    return fsync(fileno(_fd)) == 0;
}

bool FileStream::closeChecked() {
    if (FileStreamRules::closeAction(_fd != nullptr) == FileStreamRules::CloseAction::None) {
        return false;
    }
    int res = fclose(_fd);
    _fd     = nullptr;
    noteUnscopedClose();
    return res == 0;
}

void FileStream::closeHandle() {
    if (FileStreamRules::closeAction(_fd != nullptr) == FileStreamRules::CloseAction::Close) {
        fclose(_fd);
        _fd = nullptr;
        noteUnscopedClose();
    }
}

// The close of an unscoped SD write-open clears the upload cache again (spec
// 8.2). Runs from the destructor: no path, no allocation, nothing that throws.
void FileStream::noteUnscopedClose() noexcept {
    if (_unscoped) {
        _unscoped = false;
        fsmut::writeClosed(_hold);  // clears the cache, then releases the open's reservation
    }
}

void FileStream::close() {
    closeHandle();
}

// After close(), _fd is null (CloseAction::None), so the handle is not
// closed twice.
FileStream::~FileStream() {
    closeHandle();
    noteUnscopedClose();  // a no-op once the close above (or an earlier one) released it
}
