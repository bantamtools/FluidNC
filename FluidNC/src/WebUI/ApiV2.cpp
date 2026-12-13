// Copyright (c) 2026 Bantam Tools
// Use of this source code is governed by a GPLv3 license (see LICENSE).

// Serama v2a WebServer adapter (d3 spec 4.7, 4.8, 4.16; plan T11).
//
// No host test covers this file: it is WebServer glue. Every rule it applies
// is in ApiV2Rules and JobRecord (host-tested, T3-T8), and the routes are
// exercised on hardware by H4 (machine-mode F0-01..21).
//
// Threading: the HTTP server runs only on the fnc_wifi task, one
// handleClient() per loop (Protocol.cpp wifi_task), so the static scratch
// below is touched by one task only. JobRecord state is read through
// JobRec::instance(), which copies under its critical section. The one
// exception is s_cache, which SD writers on other tasks invalidate through
// noteSdMutation (the fsmut invalidate hook): it takes its own portMUX
// critical section on every operation.

#include "ApiV2.h"

#ifdef ENABLE_WIFI

#    include "WebServer.h"    // Web_Server (friend ApiV2), UploadStatus
#    include "WebSettings.h"  // git_info_short (Menu.h)

#    include "../ApiUnlockHandshake.h"  // the start's unlock request (audit 2026-12-13 )
#    include "../ApiV2Rules.h"
#    include "../Error.h"
#    include "../FluidPath.h"
#    include "../HashFS.h"
#    include "../JobRecord.h"
#    include "../Logging.h"
#    include "../Machine/MachineConfig.h"
#    include "../Configuration/StringLock.h"  // fillInfo copies the config strings under it
#    include "../MediaGen.h"  // the upload cache key (spec 6.2)
#    include "../Protocol.h"  // protocol_send_event_checked, apiControlEvent, rtReset
#    include "../Report.h"    // state_name, git_info
#    include "../SHA256Hex.h"
#    include "../ScopedSlot.h"  //  R1c: the v2 error capture
#    include "../StartFw.h"     // StartFw::start: the API start's step 2 (spec 2.7)
#    include "../StartPrep.h"   // StartPrep::Outcome, lineError
#    include "ApiV2Pair.h"
#    include "../Pairing/HttpGate.h"  // the BTS1 gate every route calls first
#    include "../Pairing/HttpRules.h"  // minimalInfoJson
#    include "../Pairing/PairingService.h"
#    include "../Pairing/RevokeRules.h"
#    include "../Pairing/UploadContract.h"  // discardAtEnd: the upload START's mode re-check
#    include "../Serial.h"  // allChannels
#    include "../Settings.h"
#    include "../SettingsDefinitions.h"  // api_v2_enable, completion_marking, config_filename
#    include "../System.h"  // sys
#    include "Driver/localfs.h"  // sdName, localfsName

#    include <WebServer.h>
#    include <WiFi.h>
#    include <ESPmDNS.h>
#    include <esp_heap_caps.h>  // heap_caps_get_largest_free_block ( R3.6)
#    include <esp_system.h>     // esp_efuse_mac_get_default
#    include <freertos/FreeRTOS.h>  // portMUX_TYPE, the upload cache guard

#    include <algorithm>  // std::min
#    include <cstdio>
#    include <cstring>
#    include <optional>
#    include <system_error>

namespace WebUI {
    // Plan decision 7: while set, Web_Server::pushError hands its code and
    // message here instead of writing to the WebSocket and the HTTP client.
    // ApiV2 sets it only around its own calls into the upload statics.
    void (*Web_Server::_v2ErrorSink)(int code, const char* st) = nullptr;

    namespace {
        using ApiV2Rules::Code;
        using ApiV2Rules::JobRef;
        using ApiV2Rules::MachineState;
        using ApiV2Rules::Route;
        using JobRec::Record;

        // errorInfo documents that a value outside the enum is {nullptr, 500,
        // 423}: spec 4.10 "any other HTTP 500 ... the status class decides".
        // Used for a filesystem failure inside the reused upload statics and
        // for an encoder overflow; no new `code` string is minted (ledger 1.3).
        constexpr Code kInternal = static_cast<Code>(-1);

        WebServer* s_server = nullptr;

        // The upload cache's guard (spec 8.2): a portMUX critical section, as
        // JobRecordEsp.cpp gives JobRecord. Every cache operation is a few
        // compares and copies over 4 entries with no I/O or logging, and a
        // spinlock never waits on a suspended task (protocol_reset() runs
        // with the poller suspended).
        portMUX_TYPE s_cacheMux = portMUX_INITIALIZER_UNLOCKED;
        void         cacheEnter() { portENTER_CRITICAL(&s_cacheMux); }
        void         cacheExit() { portEXIT_CRITICAL(&s_cacheMux); }
        const ApiV2Rules::UploadCache::Lock kCacheLock { cacheEnter, cacheExit };
        // Every invalidation moves JobRec's mutation epoch (spec 8.3): a plain atomic
        // increment, so it nests in the cache's portMUX without taking JobRec's.
        void                    cacheInvalidated() { JobRec::instance().noteCacheInvalidated(); }
        ApiV2Rules::UploadCache s_cache { &kCacheLock, cacheInvalidated };

        // Request scratch. Static rather than on the stack: the fnc_wifi task
        // has 6144 bytes (Protocol.cpp:867) and handleClient() is already
        // deep when a handler runs. About 3.1 KB, one task, one request at a time.
        // reply holds info's kInfoCap; every other route writes at most kReplyCap of it (newOut).
        struct Scratch {
            char                 reply[ApiV2Rules::kInfoCap];
            ApiV2Rules::FlatJson json;
            Record               a;     // the named record (client_job_id or token)
            Record               b;     // the current record
            ApiV2Rules::History  hist;  // spec 9.2: this request's history (takeHistory)
        };
        Scratch s;
        static_assert(ApiV2Rules::kInfoCap >= ApiV2Rules::kReplyCap, "s.reply holds every newOut cap");

        // One POST /api/v2/files in flight (the server is single-threaded).
        struct Upload {
            bool                    started;   // UPLOAD_FILE_START seen for this request
            bool                    opened;    // Web_Server::uploadStart opened the file
            bool                    finished;  // UPLOAD_FILE_END ran: `fin` holds the end-of-upload checks
            bool                    internal;  // a reused static failed (pushError captured)
            Code                    code;  // refusal decided in the callback, Ok otherwise
            ApiV2Rules::UploadQuery q;
            Sha256Ctx               sha;
            uint8_t                 got[32];  // the received bytes' digest (echoed in a 422)
            ApiV2Rules::UploadFinish fin;  // spec 8.1: writes, size, digest, checked close, gen at open
            uint32_t                epoch;  // MediaGen::current() when the file was opened (spec 6.2)
            char                    detail[64];
        };
        Upload s_up;

        // The upload's slot claim (spec 2.8) is Web_Server's (claimUpload),
        // taken at UPLOAD_FILE_START in place of the old card reservation.
        // resetUpload() sets it done, which every end of a v2 upload runs
        // after the file was closed and cleaned up: handleFiles (StatusReset),
        // UPLOAD_FILE_ABORTED (after uploadStop) and abandonUpload() (from
        // Web_Server's out-of-memory recovery and sweep). The sweep after the
        // request sets it done as well.
        //
        // The write scope first (invalidate, then release; a no-op once the
        // success path committed it), then the claim (PR 4 gate R1).
        void resetUpload() {
            Web_Server::endUploadScope(false);
            Web_Server::finishUploadRequest();
            std::memset(&s_up, 0, sizeof(s_up));
        }

        void captureError(int code, const char* st) {
            s_up.internal = true;
            snprintf(s_up.detail, sizeof(s_up.detail), "%s", st != nullptr ? st : "upload failed");
            log_info("ApiV2 upload error " << code << ": " << s_up.detail);
        }

        // Holds Web_Server's error reporting on captureError for one call and
        // clears it on every way out, an exception included (, R1c).
        // Constructed in ApiV2 members only: the sink is private to Web_Server,
        // whose friend ApiV2 is.
        using V2ErrorCapture = ScopedSlot<void (*)(int, const char*)>;

        // ------------------------------------------------------------ snapshot helpers

        ApiV2Rules::Method methodNow() {
            switch (s_server->method()) {
                case HTTP_GET:
                    return ApiV2Rules::Method::Get;
                case HTTP_HEAD:
                    return ApiV2Rules::Method::Head;
                case HTTP_POST:
                    return ApiV2Rules::Method::Post;
                default:
                    return ApiV2Rules::Method::Other;
            }
        }

        // H1 reconcile notes section 4: a reset in progress (rtReset set by
        // mc_reset, sys.abort until the main loop re-enters) is a non-Idle
        // machine, so every mutation answers busy there instead of racing the
        // protocol task's soft reset for sys.state.
        MachineState machineNow() {
            if (rtReset || sys.abort) {
                return MachineState::Other;
            }
            switch (sys.state) {
                case State::Idle:
                    return MachineState::Idle;
                case State::Alarm:
                case State::ConfigAlarm:
                    return MachineState::Alarm;
                default:
                    return MachineState::Other;
            }
        }

        // `live` is filled with the current record; true iff it is non-terminal.
        bool liveRecord(Record& live) {
            return JobRec::instance().current(live) && !JobRec::isTerminal(static_cast<JobRec::State>(live.state));
        }

        uint64_t sdFreeBytes() {
            std::error_code ec;
            FluidPath       root { "", sdName, ec };
            if (ec) {
                return 0;
            }
            auto space = stdfs::space(root, ec);
            return ec ? 0 : static_cast<uint64_t>(space.available);
        }

        // Plan decision 5: a cache hit counts only if the card still holds a
        // file of the cached size. One directory lookup, never a hash.
        bool sdFileSizeIs(const char* bare, uint32_t size) {
            char path[ApiV2Rules::kMaxBareName + 2];
            snprintf(path, sizeof(path), "/%s", bare);
            std::error_code ec;
            FluidPath       fp { path, sdName, ec };
            if (ec) {
                return false;
            }
            auto n = stdfs::file_size(fp, ec);
            return !ec && n == static_cast<std::uintmax_t>(size);
        }

        const char* header(const char* name, String& holder) {
            holder = s_server->header(name);
            return holder.c_str();
        }

        bool headersOk(Route r) {
            String api, ct;
            return ApiV2Rules::mutationHeadersOk(r, header("X-Bantam-Api", api), header("Content-Type", ct));
        }

        // The JSON body of a POST: while enforcing the bytes the gate hashed,
        // in open mode main's arg("plain") lookup (Pairing::handlerPlain).
        bool parseBody() {
            String        owned;
            bool          failed = false;
            const String* body   = Pairing::handlerPlain(*s_server, owned, failed);
            if (body == nullptr) {
                return false;  // none, or a copy that could not allocate: the route's bad_request
            }
            return ApiV2Rules::parseFlatJson(body->c_str(), body->length(), s.json);
        }

        // A query argument by index, so a multipart form field of the same
        // name cannot shadow it during an upload (the core searches form
        // fields first in arg(name)). A repeated key is refused.
        bool queryArg(const char* name, String& out) {
            bool found = false;
            for (int i = 0; i < s_server->args(); ++i) {
                const String& k = s_server->argName(i);
                if (Pairing::HttpRules::queryKeyIs(k.c_str(), k.length(), name)) {
                    if (found) {
                        return false;
                    }
                    out   = s_server->arg(i);
                    found = true;
                }
            }
            return found;
        }

        bool uploadQuery(ApiV2Rules::UploadQuery& q) {
            String path, size, sha;
            if (!queryArg("path", path) || !queryArg("size", size) || !queryArg("sha256", sha)) {
                return false;
            }
            return ApiV2Rules::uploadQueryValid(path.c_str(), size.c_str(), sha.c_str(), q);
        }

        bool configSha256(char out[65]) {
            out[0] = '\0';
            if (config_filename == nullptr) {
                return false;
            }
            // A plain path, not a FluidPath: HashFS::hash only looks the name up in its map, and a
            // FluidPath mounts the card for a "/sd/..." Config/Filename (fix wave C1).
            const std::filesystem::path p { canonicalPath(config_filename->get(), localfsName) };
            std::string                 h = HashFS::hash(p);
            return ApiV2Rules::normalizeHashFsDigest(h.c_str(), out);
        }

        void devId(char out[17]) {
            uint8_t mac[6] = {};
            esp_efuse_mac_get_default(mac);
            ApiV2Rules::deriveDevId(mac, out);
        }

        const char* profileId() { return config != nullptr ? config->_profileId.c_str() : ""; }

        // Spec 9.2: the history every reply of this request carries. Indeterminate
        // only once ids_saturated (the 65th admitted ID this boot); ring eviction
        // does not change it. methodGate takes it first thing in every handler;
        // handleJobs takes it again after apiAccept, so a 202 that latched
        // saturation reports it. Every encoder gets &s.hist, never nullptr:
        // encodeError writes it only on unknown_job and history_unavailable
        // (PD4) and forces their form, so a nullptr would drop the member.
        void takeHistory() { s.hist = ApiV2Rules::historyFor(JobRec::instance()); }

        // ------------------------------------------------------------ replies

        // A reply over s.reply, bounded at `cap`: kReplyCap (spec 4.8) for every route but info,
        // which passes kInfoCap (ruling 4).
        ApiV2Rules::Out newOut(size_t cap = ApiV2Rules::kReplyCap) {
            s.reply[0] = '\0';
            return ApiV2Rules::Out { s.reply, cap, 0, false };
        }

        // Content-Length from the bounded buffer (the body is complete before
        // the first byte is sent), so HEAD gets the same headers and no body.
        void sendOut(int status, ApiV2Rules::Out& o, const char* allow = nullptr) {
            if (o.overflow) {
                log_error("ApiV2 reply overflow on " << s_server->uri().c_str());
                o      = newOut();
                status = 500;
                ApiV2Rules::encodeError(o, kInternal, Route::Unknown, ApiV2Rules::kNoFwError, "reply too large", nullptr, false, nullptr,
                                        nullptr);
            }
            if (allow != nullptr) {
                s_server->sendHeader("Allow", allow);
            }
            s_server->sendHeader("Cache-Control", "no-cache");
            s_server->setContentLength(o.len);
            s_server->send(status, "application/json", "");
            if (s_server->method() != HTTP_HEAD && o.len != 0) {
                s_server->sendContent(o.buf, o.len);
            }
        }

        // Default `detail` per code; the F0 transcripts carry these strings.
        const char* detailFor(Code c, Route r) {
            switch (c) {
                case Code::BadRequest:
                    return "malformed request";
                case Code::MethodNotAllowed:
                    return (r == Route::Info || r == Route::Job) ? "use GET or HEAD" : "use POST";
                case Code::ApiDisabled:
                    return "Bantam/ApiV2Enable is OFF";
                case Code::Busy:
                    return "machine not idle";
                case Code::Alarm:
                    return "clear the alarm at the machine";
                case Code::IdConflict:
                    return "client_job_id known with another sha256";
                case Code::UploadMismatch:
                    return "upload mismatch";
                case Code::NoSpace:
                    return "not enough space on the SD card";
                case Code::NotCurrent:
                    return "token is not the current job";
                case Code::NotOwner:
                    return "job not started through the API";
                case Code::OperatorActionRequired:
                    return "resume at the machine";
                case Code::UnknownJob:
                    return "unknown job";
                case Code::StartFailed:
                    return "file did not start";
                case Code::HistoryUnavailable:
                    return ApiV2Rules::kDetailHistoryUnavailable;
                case Code::LowMemory:
                    return "low memory, retry";
                case Code::Unavailable:
                    return "temporarily unavailable, retry";
                default:
                    return "internal error";
            }
        }

        // 4.10 error body. `job` is written when ref != Omit (Null writes
        // "job":null); machine_state is added on busy (4.10, M55).
        void replyError(Route r, Code c, JobRef ref, const Record* job, const char* detail = nullptr,
                        int32_t fw_error = ApiV2Rules::kNoFwError, const char* allow = nullptr) {
            ApiV2Rules::Out o      = newOut();
            const bool      incl   = ref != JobRef::Omit;
            const Record*   rec    = ref == JobRef::Null ? nullptr : job;
            const char*     mstate = c == Code::Busy ? state_name() : nullptr;
            // PD4: encodeError writes `history` only on unknown_job and
            // history_unavailable bodies.
            ApiV2Rules::encodeError(o, c, r, fw_error, detail != nullptr ? detail : detailFor(c, r), rec, incl, mstate, &s.hist);
            const uint32_t retryAfter = ApiV2Rules::retryAfterSeconds(c);
            if (retryAfter != 0) {
                s_server->sendHeader("Retry-After", String(retryAfter));  //  R3.6: low_memory
            }
            sendOut(ApiV2Rules::errorInfo(c, r).http, o, allow);
        }

        void replyEnvelope(int status, const Record* rec) {
            ApiV2Rules::Out o = newOut();
            ApiV2Rules::encodeEnvelope(o, rec, state_name(), &s.hist);  // spec 9.2: every job envelope
            sendOut(status, o);
        }

        // Method gate (4.7). false = replied (405, or a bare 404 for Unknown).
        bool methodGate(Route r) {
            takeHistory();
            ApiV2Rules::MethodDecision d = ApiV2Rules::decideMethod(r, methodNow());
            if (d.allowed) {
                return true;
            }
            if (d.allow == nullptr) {
                s_server->send(404);
                return false;
            }
            replyError(r, Code::MethodNotAllowed, JobRef::Omit, nullptr, nullptr, ApiV2Rules::kNoFwError, d.allow);
            return false;
        }

        // ------------------------------------------------------------ control (4.8.5)

        // The route handler for cancel, pause and resume (ApiV2::handleCancel,
        // handlePause, handleResume).
        void handleControl(ApiV2Rules::Control c, Route r) {
            // Pairing (spec 4.7): the auth generation is read BEFORE the gate,
            // so a forget that lands after this read always shows as a change
            // at dequeue, and the issuer check (ApiV2::issuerMayAct) then drops
            // the control unless its issuer is still paired.
            const uint32_t authGen = Pairing::service().status().gen;
            std::string    issuer;
            if (Pairing::gate(*s_server, nullptr, &issuer) == Pairing::Gate::Refused) {
                return;
            }
            if (!methodGate(r)) {
                return;
            }
            ApiV2Rules::ControlSnapshot snap {};
            snap.api_enabled = api_v2_enable->get() != 0;
            snap.headers_ok  = headersOk(r);
            const char* token = nullptr;
            snap.body_ok      = parseBody() && ApiV2Rules::controlBodyValid(s.json, token);

            // The same snapshot runQueuedControl rebuilds at dequeue.
            ApiV2Rules::snapshotControl(JobRec::instance(), snap.body_ok ? token : nullptr, snap, s.a, s.b);

            ApiV2Rules::ControlDecision d = ApiV2Rules::decideControl(c, snap);
            const char*                 detail = nullptr;
            if (d.action == ApiV2Rules::ControlAction::Reply && d.code == Code::Busy) {
                detail = c == ApiV2Rules::Control::Resume ? "job is not paused" : "no settled hold to reach";
            } else if (d.action == ApiV2Rules::ControlAction::Reply && d.code == Code::UnknownJob) {
                detail = ApiV2Rules::decideTokenLookup(true, snap.token_find).detail;
            }
            switch (d.action) {
                case ApiV2Rules::ControlAction::Reply:
                    replyError(r, d.code, d.job, d.job == JobRef::Named ? &s.a : &s.b, detail);
                    return;
                case ApiV2Rules::ControlAction::ReplyRecord:
                    replyEnvelope(d.http, &s.a);
                    return;
                case ApiV2Rules::ControlAction::NoOpRecord:
                    replyEnvelope(d.http, &s.b);
                    return;
                case ApiV2Rules::ControlAction::DoCancel:
                case ApiV2Rules::ControlAction::DoPause:
                case ApiV2Rules::ControlAction::DoResume:
                    break;
            }
            // Spec 5.3: the action runs on the protocol task (apiControlEvent),
            // which revalidates against the record as it is then and acts only
            // if still eligible (ApiV2Rules::runQueuedControl). A full pool or
            // a full event queue is 503 and changes nothing. The handler runs
            // only on the wifi task, so no other claim can interleave between
            // the claim and the send.
            JobRec::ControlCmd cmd {};
            std::snprintf(cmd.token, sizeof(cmd.token), "%s", token);  // parseToken bounded it (<= kTokenMaxLen)
            cmd.control  = static_cast<int8_t>(c);
            cmd.auth_gen = authGen;
            std::snprintf(cmd.client_id, sizeof(cmd.client_id), "%s", issuer.c_str());  // 16 hex digits, or empty
            const int handle = JobRec::instance().claimControl(cmd);  // slot and generation (spec 5.3)
            if (handle < 0) {
                replyError(r, Code::Unavailable, JobRef::Omit, nullptr, "control queue full, retry");
                return;
            }
            if (!protocol_send_event_checked(&apiControlEvent, reinterpret_cast<void*>(static_cast<intptr_t>(handle)))) {
                JobRec::instance().releaseControl(handle);
                replyError(r, Code::Unavailable, JobRef::Omit, nullptr, "control queue full, retry");
                return;
            }
            replyEnvelope(d.http, &s.b);  // PD6: the record as it was before the protocol task acts
        }

    }  // namespace

    // ================================================================ routes

    void ApiV2::registerRoutes(WebServer* server) {
        s_server = server;
        // The core replaces its collected-header list on every call, so the
        // keys Web_Server::begin registered are repeated here. This call runs
        // last. Authorization needs no entry: the core puts it first in every
        // list (WebServer.cpp collectHeaders). The gate also reads the body
        // headers (Pairing/HttpGate.cpp).
        static const char* keys[] = { "If-None-Match", "X-Bantam-Api", "Content-Type", "Content-Length", "Transfer-Encoding" };
        server->collectHeaders(keys, sizeof(keys) / sizeof(keys[0]));

        server->on("/api/v2/info", HTTP_ANY, handleInfo);
        server->on("/api/v2/files", HTTP_ANY, handleFiles, uploadFiles);
        server->on("/api/v2/jobs", HTTP_ANY, handleJobs);
        server->on("/api/v2/job", HTTP_ANY, handleJob);
        server->on("/api/v2/job/cancel", HTTP_ANY, handleCancel);
        server->on("/api/v2/job/pause", HTTP_ANY, handlePause);
        server->on("/api/v2/job/resume", HTTP_ANY, handleResume);
        ApiV2Pair::registerRoutes(server);  // the five unsigned pairing routes (ruling 1)
    }

    void ApiV2::noteSdMutation(const char* a, const char* b, bool recursive) { ApiV2Rules::applySdWrite(s_cache, a, b, recursive); }


    void ApiV2::abandonUpload() { resetUpload(); }

    bool ApiV2::uploadStarted() { return s_up.started; }

    namespace {
        bool                    s_txtAdded = false;  // set by addTxt (setup task, before wifi_task exists); read by wifi_task
        ApiV2Rules::PairTxtSync s_txt;               // the pairing keys' window value and retry (wifi_task after addTxt)

        // The overload that returns the SDK result: the const char* one
        // discards it (ESPmDNS.h). It only reads its arguments.
        bool setTxt(const char* key, const char* value) {
            return MDNS.addServiceTxt(const_cast<char*>("http"), const_cast<char*>("tcp"), const_cast<char*>(key), const_cast<char*>(value));
        }

        bool isPairingKey(const char* k) {
            return strcmp(k, "auth") == 0 || strcmp(k, "kid") == 0 || strcmp(k, "mode") == 0 || strcmp(k, "pair") == 0;
        }

        // auth, kid, mode and pair; false when any write failed (each is
        // still attempted). May throw (the kid copy): run it through
        // s_txt.attempt, which contains that.
        bool writePairingTxt(bool pairOpen) {
            const std::string kid = Pairing::service().kid();
            bool              ok  = setTxt("auth", "bts1");
            ok                    = setTxt("kid", kid.c_str()) && ok;
            ok                    = setTxt("mode", Pairing::service().enforcing() ? "enforcing" : "open") && ok;
            ok                    = setTxt("pair", pairOpen ? "1" : "0") && ok;
            return ok;
        }
    }

    void ApiV2::addTxt() {
        if (WiFi.getMode() != WIFI_STA) {
            return;
        }
        char dev[17];
        devId(dev);
        char sha[65];
        bool hashed = configSha256(sha);
        char ws[8];
        snprintf(ws, sizeof(ws), "%u", static_cast<unsigned>(Web_Server::port() + 1));

        struct Kv {
            const char* k;
            const char* v;
        };
        // Pairing state (v2b). kid() is a copy, so the c_str() lives here.
        const std::string kid  = Pairing::service().kid();
        const char*       mode = Pairing::service().enforcing() ? "enforcing" : "open";
        const bool        pairOpen = Pairing::service().pairWindowOpen(Pairing::nowMs());
        const Kv txt[] = {
            { "txtvers", "1" },
            { "proto", "1,2" },
            { "dev", dev },
            { "model", ApiV2Rules::resolveModel(profileId(), hashed) },
            { "fw", git_info_short },
            { "api", "/api/v2" },
            { "ws", ws },
            { "pair", pairOpen ? "1" : "0" },
            { "auth", "bts1" },
            { "kid", kid.c_str() },
            { "mode", mode },
        };
        size_t total = 0;  // each string is a length byte plus "key=value"
        for (const auto& kv : txt) {
            total += 1 + strlen(kv.k) + 1 + strlen(kv.v);
        }
        if (total >= 400) {
            log_warn("ApiV2: mDNS TXT is " << total << " bytes, spec 4.4 limit is 400");
        }
        // Only a failed pairing key is retried (11.12's next-pass update);
        // the others are fixed for this boot, as before.
        bool pairingOk = true;
        for (const auto& kv : txt) {
            if (!setTxt(kv.k, kv.v) && isPairingKey(kv.k)) {
                pairingOk = false;
            }
        }
        s_txt.attempt(pairOpen, Pairing::nowMs(), [pairingOk](bool) { return pairingOk; });  // records the result only
        s_txtAdded = true;
    }

    // wifi_task only (WSChannels::serviceAuthChange). mdns_service_txt_item_set
    // replaces the value of a key that is already set.
    void ApiV2::refreshPairingTxt() {
        if (!s_txtAdded || WiFi.getMode() != WIFI_STA) {
            return;
        }
        const uint64_t now = Pairing::nowMs();
        s_txt.attempt(Pairing::service().pairWindowOpen(now), now, writePairingTxt);
    }

    // wifi_task, every loop. Cheap: one lock-free load and a compare; it calls
    // MDNS (which allocates) only when the window opened or closed, or to
    // retry a refused write once kTxtRetryMs has passed (ApiV2Rules::pairTxtDue).
    void ApiV2::servicePairTxt() {
        if (!s_txtAdded || WiFi.getMode() != WIFI_STA) {
            return;
        }
        const uint64_t now  = Pairing::nowMs();
        const bool     open = Pairing::service().pairWindowOpen(now);
        if (!s_txt.due(open, now)) {
            return;
        }
        s_txt.attempt(open, now, writePairingTxt);  // never throws: a failure is retried, paced
    }

    // Shared by GET /api/v2/info and $Api/Info (UsbInfo::info, spec 7.2). The card is not read here:
    // each caller sets sd_free_bytes itself (PR 8 ruling 7).
    void ApiV2::fillInfo(ApiV2Rules::InfoFields& f, InfoScratch& s) {
        devId(s.dev);
        // The same value the gate signs over (Service::bootIdHex).
        s.boot = Pairing::service().bootIdHex();
        s.kid  = Pairing::service().kid();
        const bool hashed = configSha256(s.sha);
        // A runtime write ($/name=... over Wi-Fi /command) can reallocate these strings while this
        // runs on another task: copy them, bounded, under the lock that write takes, and encode
        // from the copies after it is released (fix wave C3). Copies only under the lock.
        s.name[0] = s.board[0] = s.meta[0] = s.profile[0] = '\0';
        if (config != nullptr) {
            std::lock_guard<std::mutex> lock(Configuration::stringLock());
            ApiV2Rules::copyInfoField(s.name, config->_name.c_str(), config->_name.size());
            ApiV2Rules::copyInfoField(s.board, config->_board.c_str(), config->_board.size());
            ApiV2Rules::copyInfoField(s.meta, config->_meta.c_str(), config->_meta.size());
            ApiV2Rules::copyInfoField(s.profile, config->_profileId.c_str(), config->_profileId.size());
        }

        f.fw                 = git_info_short;
        f.git                = git_info;
        f.model              = ApiV2Rules::resolveModel(s.profile, hashed);
        f.dev                = s.dev;
        f.boot_id            = s.boot.c_str();
        f.enforcing          = Pairing::service().enforcing();
        f.kid                = s.kid.c_str();
        // The window is "open now"; the code flow needs the machine's OLED and buttons.
        f.pair_open          = Pairing::service().pairWindowOpen(Pairing::nowMs());
        f.code_flow          = config != nullptr && config->_oled != nullptr && config->_oled->isUsable();
        f.cfg_name           = s.name;
        f.cfg_board          = s.board;
        f.cfg_meta           = s.meta;
        f.cfg_sha256         = hashed ? s.sha : nullptr;
        f.comments_vocab     = nullptr;  // kCommentVocabVersion
        f.ws_port            = Web_Server::port() + 1;
        f.completion_marking = completion_marking != nullptr && completion_marking->get() ? 1 : 0;
        f.api_enabled        = api_v2_enable->get() ? 1 : 0;
        f.verbose_errors     = (config != nullptr && config->_verboseErrors) ? 1 : 0;
    }

    uint64_t ApiV2::cardFreeBytes() { return sdFreeBytes(); }

    // GET /api/v2/info (4.8.1)
    void ApiV2::handleInfo() {
        std::string client;
        if (Pairing::gate(*s_server, nullptr, &client) == Pairing::Gate::Refused) {
            return;
        }
        if (!methodGate(Route::Info)) {
            return;
        }
        const bool enforcing = Pairing::service().enforcing();
        // The window is "open now"; the code flow needs the machine's OLED and buttons.
        // config is set before the web server starts; guard anyway.
        const bool pairOpen = Pairing::service().pairWindowOpen(Pairing::nowMs());
        const bool codeFlow = config != nullptr && config->_oled != nullptr && config->_oled->isUsable();
        if (client.empty() && enforcing) {
            // Unsigned while enforcing: the minimal form only.
            const std::string body = Pairing::HttpRules::minimalInfoJson(git_info_short,
                                                                         Pairing::service().kid(),
                                                                         Pairing::service().bootIdHex(),
                                                                         enforcing,
                                                                         pairOpen,
                                                                         codeFlow,
                                                                         api_v2_enable->get() != 0);
            s_server->sendHeader("Cache-Control", "no-cache");
            s_server->setContentLength(body.size());
            s_server->send(200, "application/json", "");
            if (s_server->method() != HTTP_HEAD) {
                s_server->sendContent(body.data(), body.size());
            }
            return;
        }
        // The form's three values are the ones it was chosen by, not a second read (Fable I3).
        static InfoScratch     sc;  // off wifi_task's tight stack (about 360 bytes); one request at a time
        ApiV2Rules::InfoFields f {};
        fillInfo(f, sc);
        f.enforcing     = enforcing;
        f.pair_open     = pairOpen;
        f.code_flow     = codeFlow;
        f.sd_free_bytes = cardFreeBytes();
        f.history       = &s.hist;  // spec 9.2

        ApiV2Rules::Out o = newOut(ApiV2Rules::kInfoCap);
        ApiV2Rules::encodeInfo(o, f);
        sendOut(200, o);
    }

    // POST /api/v2/files, upload callback (4.8.2). Runs before handleFiles.
    // Nothing reaches the client from here; handleFiles replies.
    void ApiV2::uploadFiles() {
        HTTPUpload& up = s_server->upload();
        if (up.status != UPLOAD_FILE_START && Pairing::uploadRefused()) {
            return;  // START was refused: nothing was reserved or opened
        }
        switch (up.status) {
            case UPLOAD_FILE_START: {
                // The BTS1 gate, before the reservation or any open. handleFiles
                // sends the refusal once the body is read.
                if (Pairing::gateUploadStart(*s_server) == Pairing::Gate::Refused) {
                    return;
                }
                if (s_up.started) {  // exactly one file part (4.8.2)
                    if (s_up.code == Code::Ok) {
                        s_up.code = Code::BadRequest;
                    }
                    return;
                }
                resetUpload();
                s_up.started = true;
                if (s_server->method() != HTTP_POST) {  // 4.7: never open a file for another method
                    s_up.code = Code::MethodNotAllowed;
                    return;
                }
                ApiV2Rules::UploadSnapshot snap {};
                snap.api_enabled         = api_v2_enable->get() != 0;
                snap.headers_ok          = headersOk(Route::Files);
                snap.query_ok            = uploadQuery(s_up.q);
                snap.machine             = machineNow();
                // Spec 2.8: the upload claims the slot. Refused while anything
                // else holds it (a job, motion, a menu action, another request,
                // an XModem receive): the existing busy.
                const bool claimed = Web_Server::claimUpload();
                // A pairing change holds the slot through its write (PROTOCOL.md
                // 11.1), so the mode cannot change while the claim is held
                // (review finding 6). One that committed between the gate
                // above and this point is seen here: an unsigned START is
                // refused once the machine enforces, before anything is
                // opened, and handleFiles' gate replies 400.
                if (claimed && Pairing::UploadContract::discardAtEnd(Pairing::service().enforcing(), Pairing::uploadSigned())) {
                    s_up.code = Code::BadRequest;
                    return;
                }
                snap.slot_busy = !claimed;
                snap.sd_free_bytes       = sdFreeBytes();
                snap.size                = s_up.q.size;
                snap.heap_free           = xPortGetFreeHeapSize();  //  R3.6, before the upload allocates
                snap.heap_largest        = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
                s_up.code                = ApiV2Rules::decideUploadStart(snap);
                if (s_up.code == Code::LowMemory) {
                    log_warn("ApiV2 upload refused, low memory: free " << snap.heap_free << " largest " << snap.heap_largest);
                }
                if (s_up.code != Code::Ok) {
                    return;  // nothing opened, nothing written; the claim ends with the request
                }
                char target[ApiV2Rules::kMaxBareName + 2];
                snprintf(target, sizeof(target), "/%s", s_up.q.path);
                sha256_init(s_up.sha);
                {
                    V2ErrorCapture capture(Web_Server::_v2ErrorSink, captureError);
                    Web_Server::uploadStart(target, s_up.q.size, sdName);  // reserves the file; its release invalidates the old cache entry
                }
                if (Web_Server::_upload_status == UploadStatus::ONGOING) {
                    s_up.opened = true;
                    s_up.epoch  = Web_Server::_uploadGenAtOpen;  // read where the file was opened
                } else if (Web_Server::uploadRefusedBusy()) {
                    // Spec 8.3: the upload's write reservation was refused (a job is
                    // admitted to this file, or reservations are full). The existing
                    // 409 busy; nothing opened.
                    s_up.code = Code::Busy;
                } else {
                    s_up.internal = true;
                }
                return;
            }
            case UPLOAD_FILE_WRITE:
                if (!s_up.opened) {
                    return;
                }
                sha256_update(s_up.sha, up.buf, up.currentSize);
                {
                    V2ErrorCapture capture(Web_Server::_v2ErrorSink, captureError);
                    Web_Server::uploadWrite(up.buf, up.currentSize);
                }
                if (Web_Server::_upload_status != UploadStatus::ONGOING) {
                    s_up.opened   = false;
                    s_up.internal = true;
                    Web_Server::uploadStop();  // deletes the partial file
                }
                return;
            case UPLOAD_FILE_END: {
                if (!s_up.opened) {
                    return;
                }
                s_up.opened = false;
                sha256_final(s_up.sha, s_up.got);
                // Bytes written to the card (uploadWrite counts only successful
                // writes); size_t is 32 bits on the ESP32.
                uint32_t bytes = static_cast<uint32_t>(Web_Server::_uploadBytesReceived);
                s_up.finished        = true;
                s_up.fin.writes_ok   = true;  // a failed write stopped the upload before END
                s_up.fin.size_ok     = bytes == s_up.q.size;
                s_up.fin.digest_ok   = std::memcmp(s_up.got, s_up.q.sha256, sizeof(s_up.got)) == 0;
                s_up.fin.close_ok    = true;  // the checked close below; a mismatched file is removed instead
                s_up.fin.gen_at_open = s_up.epoch;
                // The code comes from the same two flags replyMismatch words its text from.
                Code c = (s_up.fin.size_ok && s_up.fin.digest_ok) ? Code::Ok : Code::UploadMismatch;
                if (c != Code::Ok) {
                    // Deleted before uploadEnd would announce it to the SD menu.
                    s_up.code = c;
                    log_info("ApiV2 upload mismatch on " << s_up.q.path << ", deleting");
                    Web_Server::uploadStop();
                    return;
                }
                {
                    V2ErrorCapture capture(Web_Server::_v2ErrorSink, captureError);
                    // Closes (checked), rehashes, lists; re-checks the size on the card.
                    // On success the write scope stays held until handleFiles publishes.
                    s_up.fin.close_ok = Web_Server::uploadEndChecked(s_up.q.size, true);
                }
                // After a good close the only other failure is the size
                // re-check on the card: the bytes did not all land.
                s_up.fin.writes_ok = !s_up.fin.close_ok || Web_Server::_upload_status == UploadStatus::SUCCESSFUL;
                return;
            }
            case UPLOAD_FILE_ABORTED:
                // The client went away (F0-01): delete the partial file, no
                // cache entry, and no reply (the core closes the connection
                // and does not call handleFiles).
                if (s_up.opened) {
                    Web_Server::uploadStop();
                }
                resetUpload();
                Web_Server::_upload_status = UploadStatus::NONE;
                return;
        }
    }

    // POST /api/v2/files, request handler (4.8.2).
    void ApiV2::handleFiles() {
        // A v1 handler must not see this request's upload status.
        struct StatusReset {
            ~StatusReset() {
                Web_Server::_upload_status = UploadStatus::NONE;
                resetUpload();
            }
        } statusReset;

        // A refusal here can follow a file END already wrote and verified: the
        // signed START was allowed and a form field after the file part makes
        // the gate answer 400 (pairing Task 6). That file is kept, without a
        // cache entry (StatusReset -> resetUpload -> endUploadScope(false)
        // invalidates its path): its name, size and digest are the signed
        // ones, and the destination was already overwritten in place, so
        // removing it would not bring the old file back.
        if (Pairing::gate(*s_server, nullptr, nullptr) == Pairing::Gate::Refused) {
            return;
        }
        if (!methodGate(Route::Files)) {
            return;
        }
        Code code = s_up.code;
        if (!s_up.started) {
            // No file part. Evaluate the gates for the right code; with every
            // gate passed this is still a 400 (exactly one file part).
            ApiV2Rules::UploadQuery    q;
            ApiV2Rules::UploadSnapshot snap {};
            snap.api_enabled         = api_v2_enable->get() != 0;
            snap.headers_ok          = headersOk(Route::Files);
            snap.query_ok            = uploadQuery(q);
            snap.machine             = machineNow();
            snap.slot_busy = JobRec::instance().slotHeld();
            snap.sd_free_bytes       = UINT64_MAX;  // nothing to write
            snap.size                = 0;
            snap.heap_free           = UINT32_MAX;  // nothing to allocate
            snap.heap_largest        = UINT32_MAX;
            code                     = ApiV2Rules::decideUploadStart(snap);
            if (code == Code::Ok) {
                code = Code::BadRequest;
            }
        }
        // Spec 8.1: 422 upload_mismatch, echoing the received bytes' digest.
        auto replyMismatch = [] {
            char detail[ApiV2Rules::kMaxDetail + 1];
            ApiV2Rules::uploadMismatchDetail(detail, sizeof(detail), !s_up.fin.size_ok, s_up.got);
            replyError(Route::Files, Code::UploadMismatch, JobRef::Omit, nullptr, detail);
        };
        // An open or write failure: the upload never reached its end.
        if (code == Code::Ok && !s_up.finished) {
            replyError(Route::Files, kInternal, JobRef::Omit, nullptr, s_up.detail[0] != '\0' ? s_up.detail : "upload failed");
            return;
        }
        if (code == Code::Busy) {
            bool live = liveRecord(s.b);
            replyError(Route::Files, code, live ? JobRef::Current : JobRef::Null, &s.b);
            return;
        }
        if (code == Code::UploadMismatch) {
            replyMismatch();
            return;
        }
        if (code != Code::Ok) {
            replyError(Route::Files, code, JobRef::Omit, nullptr);
            return;
        }

        // Spec 6.2, 8.1: the verdict on the end-of-upload checks. No cache
        // proof inside a blind period, or after the media generation changed
        // since open. blind() and current() are read once, here, because other
        // tasks change them (this runs on wifi_task).
        ApiV2Rules::UploadFinish fin = s_up.fin;
        fin.detect_blind             = MediaGen::blind();
        fin.gen_now                  = MediaGen::current();
        const ApiV2Rules::UploadOutcome outcome = ApiV2Rules::decideUploadFinish(fin);
        switch (outcome) {
            case ApiV2Rules::UploadOutcome::Failed:
                // The file was removed (uploadEndChecked), unless the card changed.
                replyError(Route::Files, kInternal, JobRef::Omit, nullptr,
                           !fin.close_ok ? "file close failed" : (s_up.detail[0] != '\0' ? s_up.detail : "upload failed"));
                return;
            case ApiV2Rules::UploadOutcome::Mismatch:  // answered above (s_up.code); kept for completeness
                replyMismatch();
                return;
            case ApiV2Rules::UploadOutcome::RetryLater:
                // The verified file stays on the card (harmless without a cache
                // proof; a re-upload replaces it). No cache entry.
                replyError(Route::Files, Code::Unavailable, JobRef::Omit, nullptr);
                return;
            case ApiV2Rules::UploadOutcome::Created:
                break;
        }
        // The entry carries the media generation the file was opened under. It is
        // inserted while the upload's write scope is still held, so no foreign
        // writer can have replaced the file since its checked close (writers
        // exclude writers, PR 4 gate R1); then the scope is committed: released
        // without invalidating the entry just made (the epoch still moves).
        // Every other exit ends the scope in resetUpload (invalidate, release).
        if (ApiV2Rules::uploadMayCache(outcome)) {
            // D12 addendum: the entry records the newest issued seq, the one clock (PR 7
            // ruling 9; read under JobRec's guard, before and outside the cache's).
            const uint32_t newestSeq = JobRec::instance().newestSeq();
            s_cache.insert(s_up.q.path, s_up.q.size, s_up.q.sha256, s_up.epoch, newestSeq);
            Web_Server::endUploadScope(true);
        }
        static const char hex[] = "0123456789abcdef";
        char              sha[65];
        for (int i = 0; i < 32; ++i) {
            sha[2 * i]     = hex[s_up.q.sha256[i] >> 4];
            sha[2 * i + 1] = hex[s_up.q.sha256[i] & 0xf];
        }
        sha[64] = '\0';
        // The query values echoed exactly: path passed the bare-name grammar
        // and sha256 was 64 lowercase hex, so neither needs escaping.
        ApiV2Rules::Out o = newOut();
        int n = snprintf(s.reply, o.cap, "{\"path\":\"%s\",\"size\":%lu,\"sha256\":\"%s\"}", s_up.q.path,
                         static_cast<unsigned long>(s_up.q.size), sha);
        // snprintf reports the length it wanted: a cut reply is the overflow's 500, never a read past it.
        o.len      = n > 0 ? std::min(static_cast<size_t>(n), o.cap - 1) : 0;
        o.overflow = n < 0 || static_cast<size_t>(n) >= o.cap;  // fail closed
        sendOut(201, o);
    }

    // POST /api/v2/jobs (spec 4.3, 5.1)
    void ApiV2::handleJobs() {
        if (Pairing::gate(*s_server, nullptr, nullptr) == Pairing::Gate::Refused) {
            return;
        }
        if (!methodGate(Route::Jobs)) {
            return;
        }
        ApiV2Rules::StartSnapshot snap {};
        ApiV2Rules::StartBody     body {};
        snap.api_enabled = api_v2_enable->get() != 0;
        snap.headers_ok  = headersOk(Route::Jobs);
        snap.body_ok     = parseBody() && ApiV2Rules::startBodyValid(s.json, body);
        // The media generation the cache match is checked under, and the one
        // admission records (spec 6.2, 8.4).
        const uint32_t mediaGen = MediaGen::current();
        // Spec 8.3: the mutation epoch, read before the cache lookup. apiAccept
        // refuses if a cache invalidation or a finished writer moved it since,
        // so the cache proof and the pin act as one step.
        const uint32_t mutationEpoch = JobRec::instance().mutationEpoch();
        if (snap.body_ok) {
            snap.id_known = JobRec::instance().findByClientJobId(body.client_job_id, s.a);
            snap.id_same_sha = snap.id_known && s.a.has_sha256 && std::memcmp(s.a.sha256, body.sha256, sizeof(body.sha256)) == 0;
            snap.seen          = JobRec::instance().seen(body.client_job_id, body.sha256);
            snap.ids_saturated = JobRec::instance().idsSaturated();
            // D12 addendum: read with the saturated flag, under JobRec's guard,
            // before the cache lookup (the cache never calls into JobRec).
            const uint32_t forgottenThrough = JobRec::instance().forgottenThrough();
            // cache_hit, cache_unused (Amendment D12), cache_fresh (its upload-age
            // addendum), file_size_matches and detect_blind, with the
            // blind/generation re-read after the lookup and the stat (spec 6.2).
            static const ApiV2Rules::StartProofSources kProofSources { MediaGen::blind, MediaGen::current, sdFileSizeIs };
            ApiV2Rules::fillStartCacheProof(snap, s_cache, body, mediaGen, forgottenThrough, kProofSources);
        }
        // The machine state first, then the record with the unlock arming: protocol_do_alarm
        // notes an alarm (onAlarm, which disarms the unlock) before the state becomes Alarm, so
        // an Alarm read here was already noted when the arming is read below.
        snap.machine        = machineNow();
        bool unlockEligible = false;
        bool haveCurrent    = ApiV2Rules::snapshotStartRecord(JobRec::instance(), s.b, unlockEligible);
        snap.slot_busy = haveCurrent && !JobRec::isTerminal(static_cast<JobRec::State>(s.b.state));
        snap.last_is_api_cancel_with_unlock_alarm = unlockEligible;

        ApiV2Rules::StartDecision d = ApiV2Rules::decideStart(snap);

        // Spec 2.7 step 0: the replies that change nothing come before any claim, so a
        // retry of a live job still gets its record, not busy. True when it answered. The
        // install's IdSeen answers through it too (ruling 8).
        auto answerStepZero = [&](const ApiV2Rules::StartDecision& dd) -> bool {
            switch (dd.action) {
                case ApiV2Rules::StartAction::Reply: {
                    const char* detail = dd.detail;
                    if (detail == nullptr && dd.code == Code::Busy && dd.job == JobRef::Current) {
                        detail = "another job is running";
                    }
                    replyError(Route::Jobs, dd.code, dd.job, dd.job == JobRef::Named ? &s.a : &s.b, detail);
                    return true;
                }
                case ApiV2Rules::StartAction::Replay:
                    replyEnvelope(200, &s.a);  // row 1: never a second plot
                    return true;
                case ApiV2Rules::StartAction::UnlockThenAccept:
                case ApiV2Rules::StartAction::ProceedToAccept:
                    break;
            }
            return false;
        };
        if (answerStepZero(d)) {
            return;
        }

        // Step 1: the start claims the operation slot with label prep. A refusal (another
        // operation holds it: a job, an upload, a client's move) is the existing busy reply
        // and touches nothing. The admission converts the claim to the job; every exit before
        // it sets the claim done, and the protocol loop frees the slot.
        JobRec::SlotClaim slot(JobRec::instance(), JobRec::SlotWho::of(JobRec::SlotOwner::Request), JobRec::SlotLabel::Prep);
        if (!slot.held()) {
            bool live = liveRecord(s.b);
            replyError(Route::Jobs, Code::Busy, live ? JobRef::Current : JobRef::Null, &s.b, live ? "another job is running" : "busy; retry");
            return;
        }

        // Amendment D12: a start bound for admission claims its cache entry
        // next, before anything changes (the unlock's $X included). Saturated
        // (as the snapshot read it) and the entry used or dropped since the
        // lookup: row 4's reply, nothing claimed. The guard owns the claim from
        // the moment it is taken: every exit before admission, an exception
        // included, releases it; apiAcceptClaimed disarms it on Accepted.
        // A USB job on the protocol task may saturate the seen-ID set between
        // the snapshot and this take. That is safe: unsaturated and Unknown at
        // the snapshot proved this id never admitted this power-on (saturation
        // only grows, and it forgets the oldest entry, which was not this id),
        // and apiAccept's locked id re-check refuses an install of it since.
        ApiV2Rules::StartClaimGuard claim(s_cache, body, mediaGen);
        if (claim.take(snap.ids_saturated).refuse) {
            replyError(Route::Jobs, Code::HistoryUnavailable, JobRef::Omit, &s.b);
            return;
        }

        if (d.action == ApiV2Rules::StartAction::UnlockThenAccept) {
            // The unlock rule (ledger M50): an API cancel's Alarm is cleared by the next API
            // start, then the job homes and plots. The unlock is $X's own (alarm_unlock: the
            // isStuck check, the AlarmUnlock message, Idle), run on the protocol task, which owns
            // sys.state (audit 2026-12-13 finding ; PROTOCOL.md 3.6). This handler opens a
            // request for the record it decided on, posts apiUnlockEvent and waits at most
            // 500 ms (ApiUnlockHandshake.h). The protocol task re-checks the decision before it
            // acts, and acts only while this start still waits: on the bound the request is
            // abandoned and can no longer unlock. A full event queue is 503 and changes nothing.
            // The start keeps its slot claim across the wait; the protocol task takes none.
            ApiUnlock::Handshake& unlock = ApiUnlock::instance();
            const uint32_t        req    = unlock.open(s.b.seq);
            if (!protocol_send_event_checked(&apiUnlockEvent, reinterpret_cast<void*>(static_cast<uintptr_t>(req)))) {
                unlock.withdraw(req);
                replyError(Route::Jobs, Code::Unavailable, JobRef::Omit, nullptr, "event queue full, retry");
                return;
            }
            unlock.await(req, [](uint32_t ms) { vTaskDelay(pdMS_TO_TICKS(ms)); });
            // As before: Idle proceeds; anything else (a stuck control pin, a declined or
            // abandoned unlock) is 409 alarm.
            if (machineNow() != MachineState::Idle) {
                replyError(Route::Jobs, Code::Alarm, JobRef::Omit, nullptr);
                return;
            }
        }

        // Step 2 (spec 2.7, 6; F4), through StartPrep under the slot and cache claims: under the
        // media lock the mount, the generation, the mark resolution and the stat of /sd/<name>
        // ("/" + name, opened exactly once: plan decision 6, T10 finding). The generation step 2
        // expects is the one the cache proof was checked under (ruling 7): a card change or a
        // blind period since is busy. The cache proved the bare name exists, so nothing is
        // stripped (StartPrep's decide is OpenAsIs). The launch spec and the canonical path are
        // StartFw::scratch() (this handler holds the start's prep claim; no 300-byte local on
        // wifi_task's 6 KB stack).
        char param[ApiV2Rules::kMaxBareName + 2];
        snprintf(param, sizeof(param), "/%s", body.path);
        JobRec::ApiStart  start { body.client_job_id, body.path, body.size, body.sha256, mutationEpoch };
        JobRec::Admission admitted;
        // The 202 body, copied inside the admission section (spec 5.4). Final review, I2: it is
        // s.a, the static scratch, not a 300-byte local held on wifi_task's 6 KB stack across
        // the reply. s.a (the record named by client_job_id) is dead here: decideStart has
        // decided, and only the Reply and Replay branches above read it, and they returned.
        // Nothing below writes it before the 202 is built: the refusal and failure replies
        // use s.b. One request at a time:
        // handlers run only from wifi_config.handle() on wifi_task and never re-enter it.
        JobRec::Record&      snapshot = s.a;
        JobRec::AcceptResult accepted = JobRec::AcceptResult::NotIdle;  // set by the install
        // Step 3, the install (StartPrep runs it with the media lock released): admission (spec
        // 5.1), one critical section: no upload reserved, no live record or teardown, the slot
        // claim held (converted to the job), the generation and launch state unchanged, claim the
        // seq, insert the seen ID, install the Accepted record. A refusal releases the cache claim
        // at once (Amendment D12); Accepted disarms the guard: the claim is the job's now. The
        // history is taken after every accept, a refused one included (finding 13): the replies
        // below report it as the accept left it (it may latch saturation). A refusal before the
        // install leaves the guard armed: its scope's end releases the claim, and no ID is spent.
        const StartPrep::Outcome o =
            StartFw::start(slot, sdName, param, mediaGen, [&](const JobRec::LaunchSpec& spec, const char* /*recordPath: body.path*/) -> bool {
                accepted = ApiV2Rules::apiAcceptClaimed(slot, claim, JobRec::instance(), start, spec, machineNow() == MachineState::Idle, admitted, &snapshot);
                takeHistory();
                return accepted == JobRec::AcceptResult::Accepted;
            });
        switch (o) {
            case StartPrep::Outcome::Installed:
                // Spec 2.7 step 4: the protocol loop homes or opens it on its next pass; a failed
                // open there ends the record open_failed, which the client reads from
                // /api/v2/job. Nothing here opens a file.
                replyEnvelope(202, &snapshot);  // not the live record: the protocol task may have advanced it already
                return;
            case StartPrep::Outcome::InstallRefused: {
                if (accepted == JobRec::AcceptResult::IdSeen) {
                    // Spec 4.1, ruling 8: another install of this ID (a USB job, on the protocol
                    // task) came after step 0. Refresh the ID rows as step 0 reads them and decide
                    // again: the ID rows come first, so the answer is the one step 0 would have
                    // given had that install come first (Replay, id_conflict, history_unavailable).
                    // Anything else cannot happen, and is the existing busy: never an accept.
                    snap.id_known    = JobRec::instance().findByClientJobId(body.client_job_id, s.a);
                    snap.id_same_sha = snap.id_known && s.a.has_sha256 && std::memcmp(s.a.sha256, body.sha256, sizeof(body.sha256)) == 0;
                    snap.seen        = JobRec::instance().seen(body.client_job_id, body.sha256);
                    d                = ApiV2Rules::decideStart(snap);
                    const bool idRow = d.action == ApiV2Rules::StartAction::Replay ||
                                       (d.action == ApiV2Rules::StartAction::Reply &&
                                        (d.code == Code::IdConflict || d.code == Code::HistoryUnavailable));
                    if (idRow && answerStepZero(d)) {
                        return;
                    }
                    replyError(Route::Jobs, Code::Busy, JobRef::Null, &s.b, "busy; retry");
                    return;
                }
                // NotIdle is a lost race with another start (or a control effect in
                // flight, or an exhausted seq): busy with the live record, or "job":null
                // when the rival already finished. NoSlot (the slot claim was lost, spec 2.7) and
                // Changed (spec 2.7 step 3) are the same busy, below.
                bool live = liveRecord(s.b);
                if (accepted == JobRec::AcceptResult::MutationReserved) {
                    // Spec 8.3: a writer holds the file, or the cache proof went stale
                    // under a write. The existing busy refusal; nothing was recorded.
                    replyError(Route::Jobs, Code::Busy, live ? JobRef::Current : JobRef::Null, &s.b, "the file is being changed; retry");
                } else if (live) {
                    replyError(Route::Jobs, Code::Busy, JobRef::Current, &s.b, "another job is running");
                } else if (accepted == JobRec::AcceptResult::Changed) {
                    // Spec 2.7 step 3: a reset, a card change or blind period since step 2, or a
                    // pending reboot (ruling 15). The existing busy refusal; nothing was recorded.
                    replyError(Route::Jobs, Code::Busy, JobRef::Null, &s.b, "busy; retry");
                } else if (JobRec::instance().controlEffectInFlight()) {
                    // A control's machine effect is pending (second review B2; a cancel holds
                    // it until its reset ran, F2): the same 409, with a neutral detail (F3). Read
                    // after the refusal, so a gate cleared meanwhile gets the text below: the
                    // code and status are the same either way.
                    replyError(Route::Jobs, Code::Busy, JobRef::Null, &s.b, "busy; retry");
                } else {
                    replyError(Route::Jobs, Code::Busy, JobRef::Null, &s.b, "another start was accepted first; retry");
                }
                return;
            }
            case StartPrep::Outcome::Busy: {
                // Ruling 8: a blind period or a generation moved since the cache proof (ruling
                // 7), or out of memory building the canonical path. Nothing was recorded.
                bool live = liveRecord(s.b);
                replyError(Route::Jobs, Code::Busy, live ? JobRef::Current : JobRef::Null, &s.b, "busy; retry");
                return;
            }
            case StartPrep::Outcome::NoCard:
            case StartPrep::Outcome::Missing:
            case StartPrep::Outcome::TooLong:
            case StartPrep::Outcome::StripRefused:
            case StartPrep::Outcome::StripFailed:
            case StartPrep::Outcome::Invalid:  // not reached: a valid bare name is never empty or marked
                // Ruling 8: step 2 refused the file. There is no record, so 500 start_failed with
                // "job": null and fw_error the code a line would get (60 no card, 66 missing,
                // 70 a refused strip).
                replyError(Route::Jobs, Code::StartFailed, JobRef::Null, nullptr, errorString(StartPrep::lineError(o)), static_cast<int32_t>(StartPrep::lineError(o)));
                return;
        }
    }

    // GET /api/v2/job[?client_job_id=<uuid> | ?token=<token>] (4.8.4, automation spec 5.1). The
    // reply is ApiV2Rules::encodeJobRead's, the same bytes $Job/Status sends over USB (spec 4.2).
    void ApiV2::handleJob() {
        if (Pairing::gate(*s_server, nullptr, nullptr) == Pairing::Gate::Refused) {
            return;
        }
        if (!methodGate(Route::Job)) {
            return;
        }
        // The URL query arguments where the core keeps them, borrowed (a String copy can
        // fail to allocate and read a valid value as malformed), each counted so a
        // repeated name is refused, never answered from its first value.
        int                        tokenCount = 0;
        int                        idCount    = 0;
        const String*              token      = Pairing::queryArgRef(*s_server, "token", tokenCount);
        const String*              id         = Pairing::queryArgRef(*s_server, "client_job_id", idCount);
        const ApiV2Rules::JobQuery q          = ApiV2Rules::decideJobQuery(tokenCount, idCount);
        // The argument of the branch q names (its count is 1 there, so it is non-null), else none.
        const String* arg = q == ApiV2Rules::JobQuery::ByToken ? token : q == ApiV2Rules::JobQuery::ById ? id : nullptr;
        ApiV2Rules::Out o  = newOut();
        const int       st = ApiV2Rules::encodeJobRead(o, JobRec::instance(), q, arg ? arg->c_str() : nullptr, arg ? arg->length() : 0,
                                                       state_name(), s.hist, s.a, s.b);
        if (st == 500) {  // the read's own codes are 200, 400, 404 and 409: only ruling 17's overflow is 500
            log_error("ApiV2 reply overflow on " << s_server->uri().c_str());
        }
        sendOut(st, o);
    }

    // The issuer check for queued controls (ApiV2Rules::setIssuerCheck). Runs
    // on the protocol task at dequeue, never under a Service lock: status()
    // and hasClient() each take the Service's state lock briefly (two
    // snapshots; a forget between them reads as a changed generation and an
    // absent issuer, which drops the control, as it should).
    bool ApiV2::issuerMayAct(uint32_t authGen, const char* clientId) {
        Pairing::Service& svc     = Pairing::service();
        const uint32_t    now     = svc.status().gen;
        const bool        present = now != authGen && clientId != nullptr && clientId[0] != '\0' && svc.hasClient(clientId);
        if (Pairing::RevokeRules::queuedControlMayRun(authGen, now, present)) {
            return true;
        }
        log_info("API control dropped: its device is no longer paired");
        return false;
    }

    void ApiV2::installIssuerCheck() { ApiV2Rules::setIssuerCheck(&ApiV2::issuerMayAct); }

    void ApiV2::handleCancel() { handleControl(ApiV2Rules::Control::Cancel, Route::JobCancel); }
    void ApiV2::handlePause() { handleControl(ApiV2Rules::Control::Pause, Route::JobPause); }
    void ApiV2::handleResume() { handleControl(ApiV2Rules::Control::Resume, Route::JobResume); }
}

#endif  // ENABLE_WIFI
