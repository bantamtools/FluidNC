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
#    include "WebSettings.h"  // runFile, git_info_short (Menu.h)

#    include "../ApiV2Rules.h"
#    include "../Error.h"
#    include "../FluidPath.h"
#    include "../HashFS.h"
#    include "../JobRecord.h"
#    include "../Logging.h"
#    include "../Machine/MachineConfig.h"
#    include "../MediaGen.h"  // the upload cache key (spec 6.2)
#    include "../Protocol.h"  // protocol_send_event_checked, apiControlEvent, rtReset
#    include "../Report.h"    // state_name, git_info
#    include "../SHA256Hex.h"
#    include "../ScopedSlot.h"  //  R1c: the v2 error capture
#    include "ApiV2Pair.h"
#    include "../Pairing/HttpGate.h"  // the BTS1 gate every route calls first
#    include "../Pairing/HttpRules.h"  // minimalInfoJson
#    include "../Pairing/PairingService.h"
#    include "../Pairing/RevokeRules.h"
#    include "../Pairing/UploadContract.h"  // discardAtEnd: the upload START's mode re-check
#    include "../Serial.h"  // allChannels
#    include "../Settings.h"  // settings_execute_line
#    include "../SettingsDefinitions.h"  // api_v2_enable, completion_marking, config_filename
#    include "../System.h"  // sys
#    include "Driver/localfs.h"  // sdName, localfsName

#    include <WebServer.h>
#    include <WiFi.h>
#    include <ESPmDNS.h>
#    include <esp_heap_caps.h>  // heap_caps_get_largest_free_block ( R3.6)
#    include <esp_system.h>     // esp_efuse_mac_get_default
#    include <freertos/FreeRTOS.h>  // portMUX_TYPE, the upload cache guard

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

        constexpr size_t kReplyCap = 1024;  // spec 4.8: no reply exceeds 1 KB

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
        // deep when a handler runs. About 2.8 KB, one task, one request at a time.
        struct Scratch {
            char                 reply[kReplyCap];
            ApiV2Rules::FlatJson json;
            Record               a;     // the named record (client_job_id or token)
            Record               b;     // the current record
            ApiV2Rules::History  hist;  // spec 9.2: this request's history (takeHistory)
        };
        Scratch s;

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

        // The upload's reservation of the card (spec 5.6), kept beside s_up
        // because s_up is cleared with memset. Taken at UPLOAD_FILE_START in
        // place of the old non-terminal-record check; while it is held no job
        // is admitted. Engaged only while s_up.started, and dropped with s_up
        // by resetUpload(), which every end of a v2 upload runs after the
        // file was closed and cleaned up: handleFiles (StatusReset),
        // UPLOAD_FILE_ABORTED (after uploadStop) and abandonUpload() (from
        // Web_Server's out-of-memory recovery and sweep, after their
        // uploadStop). A reservation never released would refuse every job
        // start until reboot.
        std::optional<JobRec::UploadReservation> s_upReservation;

        // The write scope first (invalidate, then release; a no-op once the
        // success path committed it), then the card reservation (PR 4 gate R1).
        void resetUpload() {
            Web_Server::endUploadScope(false);
            s_upReservation.reset();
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
                if (s_server->argName(i) == name) {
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
            std::error_code ec;
            FluidPath       p { config_filename->get(), localfsName, ec };
            if (ec) {
                return false;
            }
            std::string h = HashFS::hash(p);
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

        ApiV2Rules::Out newOut() {
            s.reply[0] = '\0';
            return ApiV2Rules::Out { s.reply, sizeof(s.reply), 0, false };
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
                    return "job history unavailable";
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
                detail = "unknown token";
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
                                                                         codeFlow);
            s_server->sendHeader("Cache-Control", "no-cache");
            s_server->setContentLength(body.size());
            s_server->send(200, "application/json", "");
            if (s_server->method() != HTTP_HEAD) {
                s_server->sendContent(body.data(), body.size());
            }
            return;
        }
        char dev[17], sha[65];
        devId(dev);
        // The same value the gate signs over (Service::bootIdHex).
        const std::string boot = Pairing::service().bootIdHex();
        const std::string kid  = Pairing::service().kid();
        bool hashed = configSha256(sha);

        ApiV2Rules::InfoFields f {};
        f.fw                 = git_info_short;
        f.git                = git_info;
        f.model              = ApiV2Rules::resolveModel(profileId(), hashed);
        f.dev                = dev;
        f.boot_id            = boot.c_str();
        f.enforcing          = enforcing;
        f.kid                = kid.c_str();
        f.pair_open          = pairOpen;
        f.code_flow          = codeFlow;
        f.cfg_name           = config != nullptr ? config->_name.c_str() : "";
        f.cfg_board          = config != nullptr ? config->_board.c_str() : "";
        f.cfg_meta           = config != nullptr ? config->_meta.c_str() : "";
        f.cfg_sha256         = hashed ? sha : nullptr;
        f.comments_vocab     = nullptr;  // kCommentVocabVersion
        f.sd_free_bytes      = sdFreeBytes();
        f.ws_port            = Web_Server::port() + 1;
        f.completion_marking = completion_marking != nullptr && completion_marking->get() ? 1 : 0;
        f.api_enabled        = api_v2_enable->get() ? 1 : 0;
        f.history            = &s.hist;  // spec 9.2

        ApiV2Rules::Out o = newOut();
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
                // Spec 5.6: reserving the card replaces the non-terminal-record
                // check. It fails while a job is admitted, homing, running,
                // paused or in teardown, or another upload (XModem) holds the
                // card; either way the upload is refused as busy.
                s_upReservation.emplace(JobRec::instance());
                // A pairing change holds this same reservation through its
                // write (PROTOCOL.md 11.1), so the mode cannot change while it
                // is held (review finding 6). One that committed between the
                // gate above and this point is seen here: an unsigned START
                // is refused once the machine enforces, before anything is
                // opened, and handleFiles' gate replies 400.
                if (s_upReservation->held() && Pairing::UploadContract::discardAtEnd(Pairing::service().enforcing(), Pairing::uploadSigned())) {
                    s_upReservation.reset();
                    s_up.code = Code::BadRequest;
                    return;
                }
                snap.non_terminal_exists = !s_upReservation->held();
                snap.sd_free_bytes       = sdFreeBytes();
                snap.size                = s_up.q.size;
                snap.heap_free           = xPortGetFreeHeapSize();  //  R3.6, before the upload allocates
                snap.heap_largest        = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
                s_up.code                = ApiV2Rules::decideUploadStart(snap);
                if (s_up.code == Code::LowMemory) {
                    log_warn("ApiV2 upload refused, low memory: free " << snap.heap_free << " largest " << snap.heap_largest);
                }
                if (s_up.code != Code::Ok) {
                    s_upReservation.reset();  // nothing opened, nothing written
                    return;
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
            snap.non_terminal_exists = JobRec::instance().hasNonTerminal();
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
            // D12 addendum: the entry records the admitted-API-start count (read under
            // JobRec's guard, before and outside the cache's).
            const uint32_t admissions = JobRec::instance().apiAdmissions();
            s_cache.insert(s_up.q.path, s_up.q.size, s_up.q.sha256, s_up.epoch, admissions);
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
        int n = snprintf(s.reply, sizeof(s.reply), "{\"path\":\"%s\",\"size\":%lu,\"sha256\":\"%s\"}", s_up.q.path,
                         static_cast<unsigned long>(s_up.q.size), sha);
        o.len = n > 0 ? static_cast<size_t>(n) : 0;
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
        bool haveCurrent = JobRec::instance().current(s.b);
        snap.non_terminal_exists = haveCurrent && !JobRec::isTerminal(static_cast<JobRec::State>(s.b.state));
        snap.machine             = machineNow();
        snap.last_is_api_cancel_with_unlock_alarm = haveCurrent && ApiV2Rules::unlockEligible(s.b);

        ApiV2Rules::StartDecision d = ApiV2Rules::decideStart(snap);

        // Amendment D12: a start bound for admission claims its cache entry
        // first, before anything changes (the unlock's $X included). Saturated
        // (as the snapshot read it) and the entry used or dropped since the
        // lookup: row 4's reply, nothing claimed. The guard owns the claim from
        // the moment it is taken: every exit before admission, an exception
        // included, releases it; apiAcceptClaimed disarms it on Accepted.
        ApiV2Rules::StartClaimGuard claim(s_cache, body, mediaGen);
        if (d.action == ApiV2Rules::StartAction::ProceedToAccept || d.action == ApiV2Rules::StartAction::UnlockThenAccept) {
            if (claim.take(snap.ids_saturated).refuse) {
                replyError(Route::Jobs, Code::HistoryUnavailable, JobRef::Omit, &s.b);
                return;
            }
        }

        switch (d.action) {
            case ApiV2Rules::StartAction::Reply: {
                const char* detail = d.detail;
                if (detail == nullptr && d.code == Code::Busy && d.job == JobRef::Current) {
                    detail = "another job is running";
                }
                replyError(Route::Jobs, d.code, d.job, d.job == JobRef::Named ? &s.a : &s.b, detail);
                return;
            }
            case ApiV2Rules::StartAction::Replay:
                replyEnvelope(200, &s.a);  // row 1: never a second plot
                return;
            case ApiV2Rules::StartAction::UnlockThenAccept: {
                // A refused start changes nothing (Task 20 review): an upload
                // that holds the card refuses it here, before the $X, as
                // apiAccept would after it. Both refusals here return with the
                // claim guard armed, so the claim is released (D12).
                if (JobRec::instance().uploadReserved()) {
                    bool live = liveRecord(s.b);
                    replyError(Route::Jobs, Code::Busy, live ? JobRef::Current : JobRef::Null, &s.b, "an upload is in progress; retry");
                    return;
                }
                // The unlock rule (ledger M50). STAGE 0 ONLY (H1, follow-up 15): clearing an
                // API-cancel Alarm and auto-homing on the next start is implicit
                // motion, accepted only on a .dev build with the user present,
                // and revisited at the increment-2 gate before Stage 1. The $X
                // command runs disable_alarm_lock itself (isStuck check,
                // AlarmUnlock message, Idle), so nothing of it is copied here.
                char unlock[] = "$X";
                settings_execute_line(unlock, allChannels, AuthenticationLevel::LEVEL_ADMIN);
                if (machineNow() != MachineState::Idle) {
                    replyError(Route::Jobs, Code::Alarm, JobRef::Omit, nullptr);
                    return;
                }
                break;
            }
            case ApiV2Rules::StartAction::ProceedToAccept:
                break;
        }

        // Admission (spec 5.1), one critical section: no upload reserved, no
        // live record or teardown, claim the seq, insert the seen ID, install
        // the Accepted record. The machine state is read in the call itself.
        // "/" + name opens /sd/<name> exactly once (plan decision 6, T10
        // finding); the pin is that file's canonical path (spec 8.3).
        char param[ApiV2Rules::kMaxBareName + 2];
        snprintf(param, sizeof(param), "/%s", body.path);
        const std::string    pin = protocol_job_pin_path(sdName, param);
        JobRec::ApiStart     start { body.client_job_id, body.path, body.size, body.sha256, mediaGen, pin.c_str(), mutationEpoch };
        JobRec::Admission    admitted;
        // The 202 body, copied inside the admission section (spec 5.4). Final review, I2: it is
        // s.a, the static scratch, not a 300-byte local held on wifi_task's 6 KB stack across
        // runFile. s.a (the record named by client_job_id) is dead here: decideStart has
        // decided, and only the Reply and Replay branches above read it, and they returned.
        // Nothing below writes it before the 202 is built: the refusal and failure replies
        // use s.b, and runFile never touches this file's scratch. One request at a time:
        // handlers run only from wifi_config.handle() on wifi_task and never re-enter it.
        JobRec::Record&      snapshot = s.a;
        // A refusal releases the claim at once (Amendment D12); Accepted disarms the guard, so the
        // claim stays whatever runFile does.
        JobRec::AcceptResult accepted =
            ApiV2Rules::apiAcceptClaimed(claim, JobRec::instance(), start, machineNow() == MachineState::Idle, admitted, &snapshot);
        takeHistory();  // the replies below report the history as the accept left it (it may latch saturation)
        if (accepted != JobRec::AcceptResult::Accepted) {
            // NotIdle is a lost race with another start (or a control effect in
            // flight, or an exhausted seq): busy with the live record, or "job":null
            // when the rival already finished. UploadReserved (spec 5.1, 5.6): an upload holds the card;
            // the spec names no reply, so it is the same 409 busy, with no job.
            bool live = liveRecord(s.b);
            if (accepted == JobRec::AcceptResult::UploadReserved) {
                replyError(Route::Jobs, Code::Busy, live ? JobRef::Current : JobRef::Null, &s.b, "an upload is in progress; retry");
            } else if (accepted == JobRec::AcceptResult::MutationReserved) {
                // Spec 8.3: a writer holds the file, or the cache proof went stale
                // under a write. The existing busy refusal; nothing was recorded.
                replyError(Route::Jobs, Code::Busy, live ? JobRef::Current : JobRef::Null, &s.b, "the file is being changed; retry");
            } else if (live) {
                replyError(Route::Jobs, Code::Busy, JobRef::Current, &s.b, "another job is running");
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

        // runFile executes this start's own admission handle and never
        // re-admits (spec 5.1); a stale handle (a reset or cancel landed
        // first) opens nothing and returns Ok, so the reply reads the record.
        Error err = runFile(sdName, param, AuthenticationLevel::LEVEL_ADMIN, allChannels, admitted);
        if (err != Error::Ok) {
            JobRec::instance().onRunFileError(static_cast<int32_t>(err));  // J4a (no-op after J4)
            JobRec::instance().current(s.b);
            replyError(Route::Jobs, Code::StartFailed, JobRef::Current, &s.b, errorString(err), static_cast<int32_t>(err));
            return;
        }
        replyEnvelope(202, &snapshot);  // not the live record: the protocol task may have advanced it already
    }

    // GET /api/v2/job[?client_job_id=<uuid>] (4.8.4)
    void ApiV2::handleJob() {
        if (Pairing::gate(*s_server, nullptr, nullptr) == Pairing::Gate::Refused) {
            return;
        }
        if (!methodGate(Route::Job)) {
            return;
        }
        if (s_server->hasArg("client_job_id")) {
            String  id = s_server->arg("client_job_id");
            uint8_t u[16];
            if (!ApiV2Rules::parseUuid(id.c_str(), u)) {
                replyError(Route::Job, Code::BadRequest, JobRef::Omit, nullptr, "client_job_id is not a UUID");
                return;
            }
            char canon[37];  // the ring stores the lowercase canonical form
            snprintf(canon,
                     sizeof(canon),
                     "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
                     u[0], u[1], u[2], u[3], u[4], u[5], u[6], u[7], u[8], u[9], u[10], u[11], u[12], u[13], u[14], u[15]);
            bool found = JobRec::instance().findByClientJobId(canon, s.a);
            // Spec 4.4: a lookup carries no digest; any seen-ID entry for the id
            // answers (SameDigest or OtherDigest), so the zero digest only
            // tells "seen" from Unknown.
            static const uint8_t kNoDigest[32] = {};
            JobRec::Seen         seen          = JobRec::instance().seen(canon, kNoDigest);
            switch (ApiV2Rules::decideJobLookup(found, seen, JobRec::instance().idsSaturated())) {
                case ApiV2Rules::LookupAction::Found:
                    replyEnvelope(200, &s.a);
                    return;
                case ApiV2Rules::LookupAction::HistoryUnavailable:
                    replyError(Route::Job, Code::HistoryUnavailable, JobRef::Omit, nullptr);
                    return;
                case ApiV2Rules::LookupAction::UnknownJob:
                    replyError(Route::Job, Code::UnknownJob, JobRef::Omit, nullptr, "unknown client_job_id");
                    return;
            }
            return;
        }
        bool have = JobRec::instance().current(s.b);
        replyEnvelope(200, have ? &s.b : nullptr);  // {job:null, machine_state} on an empty ring (M59)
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
