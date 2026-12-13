// Copyright (c) 2026 Bantam Tools
// Use of this source code is governed by a GPLv3 license (see LICENSE).
#pragma once

// The v1 upload contract while the machine is enforcing (/upload and /files,
// Web_Server::fileUpload). Pure and host-tested in tests/UploadContractTest.cpp;
// no Arduino types. The device glue (WebServer.cpp) reads the request and acts.
//
// The BTS1 signature covers the URL query, and for a multipart upload it
// takes the sha256 query argument as the body hash (HttpRules). So while
// enforcing, the destination, size and digest are read from the signed URL
// query only, never from the multipart part header or a form field:
//   START  check(): exactly one each of path, size and sha256 in the URL
//          query; the part's filename resolves to the same destination; only
//          the first file part of the request. The file is then written to
//          partPath(dest), never to dest itself.
//   END    atEnd(): the received size and digest equal the signed ones. Only
//          then does the part file replace dest (replacePart); otherwise it
//          is deleted and the reply is 422 digestMismatchJson(). The part
//          file is firmware scratch: an existing one is overwritten, and it
//          is removed on every failure.
// Open mode never calls these: stage 1 behaviour is unchanged.
#include "Bts1.h"

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace Pairing {
namespace UploadContract {

    enum class Decision {
        Accept,
        RefuseMismatch,    // the part's filename resolves to another destination than path
        RefuseMissing,     // path, size or sha256 missing, repeated or malformed
        RefuseSecondFile,  // a file part after the first
        RefuseDirectory,   // the signed destination is a directory: no part file is opened, nothing renamed
    };

    // The signed upload, filled on Accept.
    struct Signed {
        std::string dest;  // resolve(path): the destination the signer named
        uint32_t    size = 0;
        uint8_t     sha256[32] = {};
    };

    // Maps a name to the path it is written at (the device passes
    // canonicalPath(name, <route fs>)). Both names go through the same one.
    using Resolve = std::function<std::string(const std::string&)>;

    // True when the resolved destination is an existing directory (the device
    // asks the filesystem). Empty: never.
    using IsDirectory = std::function<bool(const std::string& dest)>;

    // At UPLOAD_FILE_START, after the gate allowed the request.
    // urlArgs: the URL query arguments only, read by index (never arg(name),
    // which a form field before the file part would shadow).
    // filePartIndex: 0 for the request's first file part.
    //   path    non-empty, not ending in '/';
    //   size    decimal digits only, at most 4294967295 (the device's size_t);
    //   sha256  64 lowercase hex.
    Decision check(const std::vector<Bts1::Arg>& urlArgs,
                   const std::string&            multipartFilename,
                   int                           filePartIndex,
                   const Resolve&                resolve,
                   Signed&                       out,
                   const IsDirectory&            isDirectory = IsDirectory());

    // The 400 status for RefuseDirectory.
    const char* directoryStatus();

    // The file actually written while the upload is in flight.
    std::string partPath(const std::string& dest);

    // At UPLOAD_FILE_END: Keep (replace dest with the part file) only when
    // the bytes received and their digest are the signed ones.
    enum class EndDecision { Keep, DeleteMismatch };
    EndDecision atEnd(const Signed& s, uint64_t bytesReceived, const uint8_t got[32]);

    // The 422 reply body for DeleteMismatch.
    std::string digestMismatchJson();

    // ---------------------------------------------------------- replace step
    // After atEnd() == Keep and a checked close: the verified part file takes
    // the destination's name. The part file is firmware scratch (owner
    // decision 2026-11-30): it is truncated at START, and the caller removes
    // it on every failure, so no recovery copy is ever kept and a failure has
    // one reply, replaceFailedStatus(). The client still has the file.
    //
    // LittleFS renames over a file in one step. FAT refuses with EEXIST
    // (FR_EXIST): the destination is then removed and the rename tried again.
    // If that second rename fails the name holds nothing (the old file is
    // gone, the part file is removed by the caller): the reply is the same.
    //
    // One rename's or remove's result:
    //   Ok      done;
    //   Exists  the target exists (std::errc::file_exists): only a first
    //           rename's Exists leads to removing the destination;
    //   Busy    refused by the mutation reservation (fsmut::refused: a pinned
    //           file); nothing was touched;
    //   Failed  any other error; nothing is assumed about the target.
    //   NotRun  the step was not reached.
    enum class Step { NotRun, Ok, Exists, Busy, Failed };

    enum class Replace {
        Replaced,     // the destination holds the new file
        RefusedBusy,  // the destination is untouched (pinned); reply 409 busy
        Failed,       // reply 500 replaceFailedStatus()
    };

    struct ReplaceOutcome {
        Replace result      = Replace::Failed;
        bool    destRemoved = false;  // the destination name holds nothing now (unlist it)
    };

    // The 500 status for every failure after the bytes verified. Names no file.
    const char* replaceFailedStatus();

    // The decision table, from the steps' results (a step not reached is NotRun):
    //   first       rename part -> dest
    //   removeDest  remove dest            (only after first == Exists)
    //   second      rename part -> dest    (only after removeDest == Ok)
    ReplaceOutcome decideReplace(Step first, Step removeDest, Step second);

    // Runs the sequence with the device's rename and remove, calling each step
    // only when the table says it is reached, and returns decideReplace's
    // outcome. It touches only `part` and `dest`, and never removes `part`.
    using RenameFn = std::function<Step(const std::string& from, const std::string& to)>;
    using RemoveFn = std::function<Step(const std::string& path)>;
    ReplaceOutcome replacePart(const std::string& part, const std::string& dest, const RenameFn& rename, const RemoveFn& remove);

    // ------------------------------------------------- mode change mid-upload
    // The contract applies exactly when the gate decided and allowed this
    // request's START (Pairing::uploadSigned), never from the mode read again
    // later. At UPLOAD_FILE_END of an upload outside the contract: true when
    // the machine enforces now but the gate did not decide the START (the
    // upload began in open mode). The partial file is then removed, not kept.
    // ApiV2's upload asks the same once its card reservation is held, before
    // it opens anything: a pairing change takes that reservation too
    // (PROTOCOL.md 11.1), so one committed between the gate and the
    // reservation is seen there, and none can commit after it.
    bool discardAtEnd(bool enforcingNow, bool startSigned);

}  // namespace UploadContract
}  // namespace Pairing
