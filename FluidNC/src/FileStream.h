// Copyright (c) 2021 -	Mitch Bradley
// Use of this source code is governed by a GPLv3 license that can be found in the LICENSE file.

// FileStream inherits from Channel, making it possible to use a
// file on either SD or the local FLASH filesystem as a source
// or sink for data that would otherwise be sent over a Channel.
// That is useful for things like logging to a file or transferring
// data between files and other channels.
// The methods are the same as for the Channel class.

#pragma once

#include "Channel.h"
#include "FluidPath.h"
#include "FsMutate.h"  // fsmut::WriteHold: the unscoped write-open's reservation

extern "C" {
#include <stdio.h>
}

// The stdio-level  rules (FileStreamRules.h, host-tested): a read that
// fails is reported as one (readFailed(), kReadError), never as the end of
// the file, and only a stream opened writable reaches fwrite.
class FileStream : public Channel {
public:
    // Unbuffered: no stdio buffer ( R3.4). Only Web_Server's upload
    // stream asks for it (FileStreamRules::unbufferedStdio); every other
    // stream keeps newlib's default buffering until the cost of writing
    // unbuffered is measured on the bench.
    enum class Buffering { Default, Unbuffered };

private:
    FluidPath _fpath;  // Keeps the volume mounted while the file is in use
    FILE*     _fd         = nullptr;
    size_t    _size       = 0;
    size_t    _lastPos    = 0;      // position() once the stream is closed
    bool      _readFailed = false;  // sticky; see readFailed()
    bool      _writable   = false;  // opened with a mode that permits writing 
    bool      _unscoped   = false;  // set in setup: an SD write-open with no WriteScope, fsmut::writeClosed() at close
    fsmut::WriteHold _hold;          // that open's reservation, held until the close (PR 4 gate, R1)

    void setup(const char* mode, Buffering buffering = Buffering::Default, const fsmut::WriteScope* scope = nullptr);
    void closeHandle();  // fclose when open, then _fd = nullptr
    void noteUnscopedClose() noexcept;

public:
    FileStream() = default;
    FileStream(std::string filename, const char* mode, const char* defaultFs = "") : FileStream(filename.c_str(), mode, defaultFs) {}
    FileStream(const char* filename, const char* mode, const char* defaultFs = "");
    FileStream(FluidPath fpath, const char* mode, Buffering buffering = Buffering::Default);
    // A write-open made under the writer's own mutation reservation (spec 8.3,
    // FsMutate.h), held by the caller until the file is closed and cleaned up.
    // The scope must be for this path and granted, else the open is treated as
    // unscoped. An unscoped write-mode open of an SD path takes its own
    // reservation of the file (fsmut::writeOpen) and holds it until the close,
    // released on every way out, a failed open included; refused with
    // Error::AnotherInterfaceBusy when the file is pinned for a job, another
    // writer holds it, or the pool is full. It clears the upload cache at open
    // and again at close.
    FileStream(const char* filename, const char* mode, const fsmut::WriteScope& scope, const char* defaultFs = "");
    FileStream(FluidPath fpath, const char* mode, const fsmut::WriteScope& scope, Buffering buffering = Buffering::Default);

    FluidPath fpath() { return _fpath; }
    // The path without a copy: for log lines and failure diagnostics, which
    // must not allocate ( F6). Valid while the stream lives.
    const char* pathCStr() const { return _fpath.c_str(); }

    std::string path();
    std::string name();
    int         available() override;
    int         read() override;
    int         peek() override;
    void        flush() override;

    size_t readBytes(char* buffer, size_t length) { return read((uint8_t*)buffer, length); }

    // Read chars from the stream into buffer. 0 at the end of the file, and
    // also when the read failed: check readFailed().
    size_t read(char* buffer, size_t length);
    size_t read(uint8_t* buffer, size_t length) { return read((char*)buffer, length); }
    // A bulk read ended on a read error, not at the end of the file. Sticky.
    bool readFailed() const { return _readFailed; }

    size_t write(uint8_t c) override;
    size_t write(const uint8_t* buffer, size_t length) override;

    size_t size();
    size_t position();

    // Consumes a UTF-8 byte-order mark at the start of a file opened for
    // reading. Call before the first read. Returns true if a mark was consumed.
    bool skipUtf8Bom();

    // fflush then fsync(fileno), each checked (storage design 8.1).
    bool syncToMedia();
    // fclose, checked. The stream is closed afterwards whatever the result;
    // only the destructor may follow.
    bool closeChecked();
    // Closes now what the destructor would close: the same unchecked fclose,
    // or nothing when already closed. The destructor is then a no-op for the
    // handle. For ~InputFile, which ends a job's teardown only once its file
    // is closed (spec 5.6). Idempotent; only the destructor may follow.
    void close();

    // pollLine() is a required method of the Channel class that
    // FileStream implements as a no-op.
    Channel* pollLine(char* line) override { return nullptr; }

    ~FileStream();
};
