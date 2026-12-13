// Copyright (c) 2026 Bantam Tools
// Use of this source code is governed by a GPLv3 license (see LICENSE).
#pragma once

// Thin WebServer adapter for the Serama v2a protocol (d3 spec 4.7, 4.8,
// 4.16). Each handler reads the request, takes a snapshot, asks the pure
// ApiV2Rules for a decision, acts on it, and encodes the reply with the
// ApiV2Rules encoders. Every rule lives in ApiV2Rules and JobRecord, which
// are host-tested; this file is glue and is exercised on hardware (H4).

#include "../Config.h"  // ENABLE_WIFI

#ifdef ENABLE_WIFI

#    include <cstdint>
#    include <string>

#    include "../ApiV2Rules.h"  // InfoFields, kInfoFieldCopy (InfoScratch's bounded copies)

class WebServer;

namespace WebUI {
    class ApiV2 {
    public:
        // Registers the seven /api/v2 routes (each once, HTTP_ANY; the handler
        // dispatches on method()) and the request headers they read. Call
        // after Web_Server's own collectHeaders: the core's list is replaced,
        // not extended, so this call carries the v1 key too.
        static void registerRoutes(WebServer* server);

        // Pairing (spec 4.7): installs the dequeue-time issuer check for
        // queued cancel, pause and resume. Once, at boot, before
        // start_polling (Main.cpp, after Pairing::service().begin()).
        static void installIssuerCheck();
        static bool issuerMayAct(uint32_t authGen, const char* clientId);

        // The fsmut invalidate hook (spec 8.2): an SD mutation changed `a`
        // (and `b`, a rename's destination). Forwards to ApiV2Rules::applySdWrite:
        // each endpoint's cache entry is dropped, compared case-insensitively;
        // a recursive write, or a null or empty `a`, clears the whole cache.
        // Any task may call.
        static void noteSdMutation(const char* a, const char* b, bool recursive);

        // mDNS TXT keys on the _http._tcp service (spec 4.4). STA only; call
        // after MDNS.addService and after the boot's HashFS::hash_all() (Main.cpp),
        // because `model` needs the config hash.
        static void addTxt();
        // Re-sets the pairing keys (auth, kid, mode) after a pairing change
        // that needs no restart (first pairing, $Pair/AllowOpen). wifi_task only.
        static void refreshPairingTxt();
        // Keeps TXT pair= equal to "the pairing window is open". wifi_task, every
        // loop, after serviceAuthChange; allocates only when the value changed.
        static void servicePairTxt();

        // Forget the POST /api/v2/files in flight without replying (, R1a):
        // Web_Server's out-of-memory recovery dropped the request. The caller
        // has already closed and removed any open upload file.
        static void abandonUpload();
        // A POST /api/v2/files upload has started and its handler has not yet
        // run. True once Web_Server's handleClient() call has returned means
        // the core dropped the request without UPLOAD_FILE_ABORTED and without
        // calling handleFiles ( F4); Web_Server then abandons it.
        static bool uploadStarted();

        // The strings InfoFields points into, owned by the caller (the HTTP request, or UsbInfo's static).
        // The config strings are bounded copies taken under Configuration::stringLock (fix wave C3).
        struct InfoScratch {
            char        dev[17];
            char        sha[65];
            std::string boot;
            std::string kid;
            char        name[ApiV2Rules::kInfoFieldCopy];
            char        board[ApiV2Rules::kInfoFieldCopy];
            char        meta[ApiV2Rules::kInfoFieldCopy];
            char        profile[ApiV2Rules::kInfoFieldCopy];
        };
        // Every InfoFields member GET /api/v2/info reports, read now: fw, git, model, dev, boot_id,
        // enforcing, kid, pair_open, code_flow, the config strings and hash, comments_vocab, ws_port,
        // completion_marking, api_enabled, and verbose_errors. NOT sd_free_bytes (it reads the card;
        // each caller decides, PR 8 ruling 7), history or show_identity. Any task: HashFS is read under
        // its lock. Never touches the card.
        static void fillInfo(ApiV2Rules::InfoFields& f, InfoScratch& s);
        // The card's free space now (stdfs::space), or 0 if it cannot be read.
        static uint64_t cardFreeBytes();

    private:
        static void handleInfo();
        static void handleFiles();
        static void uploadFiles();
        static void handleJobs();
        static void handleJob();
        static void handleCancel();
        static void handlePause();
        static void handleResume();
    };
}

#endif
