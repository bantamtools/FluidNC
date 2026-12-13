// Copyright (c) 2026 Bantam Tools
// Use of this source code is governed by a GPLv3 license (see LICENSE).

#include "UploadContract.h"

#include "../FileStreamRules.h"  // kScratchSuffix

namespace Pairing {
namespace UploadContract {

    namespace {
        // The one argument named `name`; false when absent or repeated.
        bool exactlyOne(const std::vector<Bts1::Arg>& args, const char* name, const std::string*& out) {
            out = nullptr;
            for (const auto& a : args) {
                if (a.name == name) {
                    if (out != nullptr) {
                        return false;
                    }
                    out = &a.value;
                }
            }
            return out != nullptr;
        }

        bool parseSize(const std::string& v, uint32_t& out) {
            if (v.empty() || v.size() > 10) {
                return false;
            }
            uint64_t n = 0;
            for (char c : v) {
                if (c < '0' || c > '9') {
                    return false;
                }
                n = n * 10 + static_cast<uint64_t>(c - '0');
            }
            if (n > UINT32_MAX) {
                return false;
            }
            out = static_cast<uint32_t>(n);
            return true;
        }

        bool parseSha(const std::string& v, uint8_t out[32]) {
            if (v.size() != 64) {
                return false;
            }
            for (char c : v) {
                if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) {
                    return false;
                }
            }
            return Bts1::fromHex(v, out, 32);
        }
    }  // namespace

    Decision check(const std::vector<Bts1::Arg>& urlArgs,
                   const std::string&            multipartFilename,
                   int                           filePartIndex,
                   const Resolve&                resolve,
                   Signed&                       out,
                   const IsDirectory&            isDirectory) {
        out = Signed();
        if (filePartIndex != 0) {
            return Decision::RefuseSecondFile;
        }
        const std::string *path, *size, *sha;
        if (!exactlyOne(urlArgs, "path", path) || !exactlyOne(urlArgs, "size", size) || !exactlyOne(urlArgs, "sha256", sha)) {
            return Decision::RefuseMissing;
        }
        if (path->empty() || path->back() == '/') {
            return Decision::RefuseMissing;
        }
        Signed s;
        if (!parseSize(*size, s.size) || !parseSha(*sha, s.sha256)) {
            return Decision::RefuseMissing;
        }
        if (multipartFilename.empty()) {
            return Decision::RefuseMismatch;
        }
        s.dest = resolve(*path);
        if (s.dest.empty() || resolve(multipartFilename) != s.dest) {
            return Decision::RefuseMismatch;
        }
        if (isDirectory && isDirectory(s.dest)) {
            return Decision::RefuseDirectory;
        }
        out = s;
        return Decision::Accept;
    }

    std::string partPath(const std::string& dest) { return dest + FileStreamRules::kScratchSuffix; }

    const char* directoryStatus() { return "Destination is a directory"; }

    EndDecision atEnd(const Signed& s, uint64_t bytesReceived, const uint8_t got[32]) {
        if (bytesReceived != s.size) {
            return EndDecision::DeleteMismatch;
        }
        uint8_t diff = 0;
        for (int i = 0; i < 32; ++i) {
            diff |= static_cast<uint8_t>(got[i] ^ s.sha256[i]);
        }
        return diff == 0 ? EndDecision::Keep : EndDecision::DeleteMismatch;
    }

    std::string digestMismatchJson() { return "{\"code\":\"digest_mismatch\"}"; }

    const char* replaceFailedStatus() { return "Could not replace the file; upload again"; }

    ReplaceOutcome decideReplace(Step first, Step removeDest, Step second) {
        ReplaceOutcome o;
        switch (first) {
            case Step::Ok:
                o.result = Replace::Replaced;
                return o;
            case Step::Busy:
                o.result = Replace::RefusedBusy;  // nothing touched
                return o;
            case Step::Exists:
                break;
            default:  // Failed (or NotRun): the destination is never touched
                o.result = Replace::Failed;
                return o;
        }
        // FAT: the destination exists. Remove it, then rename again.
        if (removeDest == Step::Busy) {
            o.result = Replace::RefusedBusy;  // pinned: nothing touched
            return o;
        }
        if (removeDest != Step::Ok) {
            o.result = Replace::Failed;  // the old file is still in place
            return o;
        }
        if (second == Step::Ok) {
            o.result = Replace::Replaced;
            return o;
        }
        o.result      = Replace::Failed;  // the old file is gone: one reply, upload again
        o.destRemoved = true;
        return o;
    }

    ReplaceOutcome replacePart(const std::string& part, const std::string& dest, const RenameFn& rename, const RemoveFn& remove) {
        Step first = rename(part, dest), removeDest = Step::NotRun, second = Step::NotRun;
        if (first == Step::Exists) {
            removeDest = remove(dest);
            if (removeDest == Step::Ok) {
                second = rename(part, dest);
            }
        }
        return decideReplace(first, removeDest, second);
    }

    bool discardAtEnd(bool enforcingNow, bool startSigned) { return enforcingNow && !startSigned; }

}  // namespace UploadContract
}  // namespace Pairing
