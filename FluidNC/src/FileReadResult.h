// Copyright (c) 2026 Bantam Tools
// Use of this source code is governed by a GPLv3 license (see LICENSE).
#pragma once
#include <cstddef>
#include <cstdio>
#include <cstring>
// Byte-source contract shared by FileStream::read() and assemble_line() :
// a value >= 0 is a byte 0..255, kReadEof is end of input, kReadError is an I/O error.
constexpr int kReadEof   = -1;
constexpr int kReadError = -2;
// res is fread's return for a one-byte read; eof is feof(fd) after it.
// Only EOF ends input cleanly; ferror() is deliberately not consulted: stdio's error flag is sticky, so a stale one (e.g. from a
// failed fwrite on a read-only stream) must not turn a clean end of file into a read
// error. A genuine read failure (VFS read returns -1) sets the error flag without EOF,
// so it stays kReadError. A short read with neither flag is impossible on newlib/glibc
// and is treated as an error so it can never end a job as success.
inline int classify_byte_read(size_t res, unsigned char byte, bool eof) {
    if (res == 1) {
        return byte;  // never negative: 0x80..0xFF stay data
    }
    return eof ? kReadEof : kReadError;
}
// One-byte read from a stdio stream, classified. This is FileStream::read().
inline int stdio_read_byte(FILE* fd) {
    unsigned char data = 0;
    size_t        res  = fread(&data, 1, 1, fd);
    return classify_byte_read(res, data, res != 1 && feof(fd) != 0);
}
// Bulk read from a stdio stream. This is FileStream::read(char*, size_t). err is
// set when the read came back short without reaching EOF (a genuine read failure),
// cleared otherwise. As in stdio_read_byte(), ferror() is not consulted: a stale
// error flag must not fail a clean end of file .
inline size_t stdio_read_block(FILE* fd, char* buffer, size_t length, bool& err) {
    size_t n = fread(buffer, 1, length, fd);
    err      = n < length && feof(fd) == 0;
    return n;
}
// True when an fopen() mode string permits writing. FileStream uses it to refuse
// writes to read-only streams: an fwrite on one sets the sticky error flag .
// False for nullptr: the write gate refuses an unknown mode. The path policy's
// FileStreamRules::isWriteMode() is the same test but true for nullptr, so an
// unknown mode is checked there rather than waved through.
inline bool fopen_mode_writable(const char* mode) {
    return mode != nullptr && strpbrk(mode, "wa+") != nullptr;
}
