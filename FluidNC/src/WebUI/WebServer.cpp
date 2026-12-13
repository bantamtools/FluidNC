// Copyright (c) 2014 Luc Lebosse. All rights reserved.
// Use of this source code is governed by a GPLv3 license that can be found in the LICENSE file.

#include "src/LineIngress.h"
#include "../Machine/MachineConfig.h"
#include "../Config.h"
#include "../Serial.h"    // is_realtime_command()
#include "../Settings.h"  // settings_execute_line()
#include "../SDMenuEvents.h"  // sd_files_added/_removed/_renamed
#include "../SDFiles/SDCacheListing.h"   // serializeMenuCache(), serializeEmptyMenuCache()
#include <mutex>                         // std::lock_guard, std::recursive_mutex
#include <string>                        // std::string

#ifdef ENABLE_WIFI

#    include "WifiServices.h"
#    include "WifiConfig.h"  // wifi_config

#    include "WebServer.h"
#    include "UploadAbortRules.h"  // ABORTED-after-END decisions (fork 24ac5642, )

#    include <WebSocketsServer.h>
#    include <WiFi.h>
#    include <WebServer.h>
// SSDP is compiled out unless ENABLE_SSDP is defined (RAM fix pass B: no client
// uses it, and leaving the library unlinked drops its static buffers and object).
#    ifdef ENABLE_SSDP
#        include <ESP32SSDP.h>
#    endif
#    include <StreamString.h>
#    include <esp_wifi_types.h>
#    include <esp_wifi.h>  //  esp_wifi_get/set_inactive_time for the upload link guard
#    include <sys/socket.h>  // shutdown: the out-of-memory recovery drops the connection 
#    include <new>           // std::bad_alloc
#    include <ESPmDNS.h>
#    include <DNSServer.h>
#    include "WebSettings.h"
#    include "ApiV2.h"  // d3: /api/v2

#    include "WSChannel.h"

#    include "WebClient.h"

#    include "src/Protocol.h"  // protocol_send_event
#    include "src/FluidPath.h"
#    include "src/FsMutate.h"  // SD mutation wrappers and the upload's WriteScope (spec 8.3)
#    include "src/LocalOnlyRules.h"  // refuseRename: HTTP rename guard
#    include "src/FileStreamRules.h"  // isSdPath: an upload is classified by its resolved path
#    include "src/WebUI/JSONEncoder.h"

#    include "src/HashFS.h"
#    include "src/UploadRefusalRules.h"  // uploadStep
#    include "UploadCleanupRules.h"    //  F4/F5: abandoned and out-of-memory upload cleanup
#    include "src/UploadMemoryRules.h"  //  R3.6: refuse an upload at its start when memory is short
#    include "src/JobRecord.h"        // SlotClaim: uploads, /files actions and /login claim the slot
#    include "src/MediaLock.h"        // an SD upload's removal and commit (spec 9.6)
#    include "src/MediaGen.h"         // spec 8.1: a failed upload's cleanup is gated on the media generation
#    include "src/ApiV2Rules.h"       // cleanupMayDelete
#    include "src/System.h"           // sys
#    include "../OLED.h"
#    include "WebUploadPath.h"
#    include "src/Pairing/HttpGate.h"  // the BTS1 gate every route calls first
#    include "src/Pairing/HttpRules.h"       // badRequestJson
#    include "src/Pairing/PairingService.h"  // enforcing(): an open-mode upload still in flight is discarded
#    include "src/Pairing/RevokeRules.h"     // pageidOf
#    include "src/Pairing/UploadContract.h"  // the v1 upload contract's pure decisions
#    include "src/SHA256Hex.h"               // Sha256Ctx: the received bytes' digest
#    include <cstdio>  // ::remove: an upload's removal allocates nothing (spec 2.8)
#    include <list>
#    include <optional>
#    include <esp_heap_caps.h>  // heap_caps_get_largest_free_block ( R3.6)

namespace WebUI {
    const byte DNS_PORT = 53;
    DNSServer  dnsServer;
}

namespace WebUI {
    // Error codes for upload
    const int ESP_ERROR_AUTHENTICATION   = 1;
    const int ESP_ERROR_FILE_CREATION    = 2;
    const int ESP_ERROR_FILE_WRITE       = 3;
    const int ESP_ERROR_UPLOAD           = 4;
    const int ESP_ERROR_NOT_ENOUGH_SPACE = 5;
    const int ESP_ERROR_UPLOAD_CANCELLED = 6;
    const int ESP_ERROR_FILE_CLOSE       = 7;

    static const char LOCATION_HEADER[] = "Location";

    //  Beacon-inactivity guard for the duration of an upload.
    //
    // On a congested 2.4 GHz network the station routinely loses the downlink for several
    // seconds and recovers. Uploads that fail do so not because of the blackout itself but
    // because it outlasts the driver's beacon-inactivity window: the driver declares
    // BEACON_TIMEOUT, the netif goes down, the socket closes under the upload handler, and
    // a transfer that was seconds from finishing is discarded. Captured failures showed
    // blackouts up to ~20 s while blackouts of several seconds were survived routinely.
    //
    // Widening that window only while an upload is in flight buys the transfer time to ride
    // out a blackout, and leaves idle disconnect detection at its normal value. The ceiling
    // is deliberately below HTTP_MAX_SEND_WAIT (30 s, WebServer.h) so the HTTP read timeout
    // stays the governing deadline and a genuinely dead link still fails in bounded time.
    static const uint16_t UPLOAD_BEACON_INACTIVE_S = 25;

    // The current upload's target already existed, so a failed upload has destroyed a
    // listed file and must unlist it . A new name was never listed.
    static bool s_upload_replaces_existing = false;

    // Previous inactive-time value while the guard is raised; 0 means "not raised".
    static uint16_t s_saved_inactive_s = 0;

    // An upload and a /files action (delete, deletedir, createdir, rename),
    // SD or LocalFS, claim the operation slot first (spec 2.8): refused with
    // this 409 while anything else holds it (a job, motion, a menu action,
    // another request). An upload is also refused outside Idle
    // (UploadRefusalRules::uploadStep; owner decision 2026-10-02).
    static const char kFlashBusy[] = "Busy: a job is running or motion is active";

    // The v1 SD listing (GET /upload with no action) during a job, or outside
    // Idle, Alarm and ConfigAlarm: refused with 409 before the card is touched
    // (UploadRefusalRules::sdListingBusy; audit 2026-12-13 finding #3).
    static const char kSdListingBusy[] = "Busy: a job is running";

    // The upload in progress goes to LocalFS (set at UPLOAD_FILE_START).
    static bool s_upload_localfs = false;
    // The last upload (SD or LocalFS) failed because it was refused as
    // busy: its final reply is 409 "Busy" rather than a generic failure.
    static bool s_upload_busy = false;

    //  R3.6: an upload (/upload, /files) refused at its
    // start because memory is short (UploadMemoryRules). Like a busy refusal
    // the body is read to the end and skipped, then the handler replies 503
    // with Retry-After and this status.
    static const char kLowMemory[]         = "Low memory: retry later";
    static bool       s_upload_low_memory  = false;

    static bool uploadMemoryShortNow() {
        return UploadMemoryRules::memoryShort(xPortGetFreeHeapSize(),
                                              heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
    }

    // A refusal whose reply follows the body (409 busy, 503 low memory) keeps
    // the connection (UploadRefusalRules::dropConnectionOnUploadFailure).
    // While enforcing (pairing Task 6, Pairing/UploadContract.h), a v1 upload
    // (/upload, /files) takes its destination, size and digest from the signed
    // URL query. It is written to "<dest>.part", hashed as it arrives, and
    // only at END, once the size and digest are the signed ones, does the part
    // file replace the destination (commitUploadPart). The destination is never
    // opened, so a refused, short, mismatched, aborted or dropped upload leaves
    // the existing file untouched. The part file is firmware scratch (owner
    // decision 2026-11-30): opened with truncation, and every failure path
    // removes it (the file the upload opened, _uploadFile) exactly as it
    // removed the partial destination before. Decided at START; reset at every START and
    // before every request (handle), so it never outlives its request. Never
    // active in open mode, and never for a v2 upload (ApiV2 has its own).
    struct V1Contract {
        bool                           active = false;
        Pairing::UploadContract::Signed sig;
        Sha256Ctx                      sha;
    };
    static V1Contract s_contract;
    // Refusals whose reply follows the body, like busy and low memory: the
    // contract refused START (400 bad_request; nothing opened), and the bytes
    // did not match the signed size or digest (422 digest_mismatch; the part
    // file removed, the destination untouched).
    static bool s_upload_contract_refused = false;
    static bool s_upload_refused_dir      = false;  // that refusal: the destination is a directory (400 with its status)
    static bool s_upload_digest_mismatch  = false;
    // A signed upload failed at END after its bytes verified (the close, the
    // size re-check, the card or the replace; not a busy refusal): its part
    // file is removed and the handler replies 500 replaceFailedStatus(). The
    // END step sets this and sends nothing; the handler is the one writer of
    // the reply (review finding 12).
    static bool s_upload_end_failed = false;

    // keepEndOutcome: a later file part's START, which must not clear the
    // first part's END outcome (its 422 or 500 reply).
    static void resetUploadContract(bool keepEndOutcome = false) {
        s_contract.active         = false;
        s_contract.sig            = Pairing::UploadContract::Signed();
        s_upload_contract_refused = false;
        s_upload_refused_dir      = false;
        if (!keepEndOutcome) {
            s_upload_digest_mismatch = false;
            s_upload_end_failed      = false;
        }
    }

    // The URL query by index: at UPLOAD_FILE_START the core holds the URL
    // query only (Pairing/HttpGate.cpp), and arg(name) would search the form
    // fields first.
    static std::vector<Bts1::Arg> uploadQueryArgs(WebServer& ws) {
        std::vector<Bts1::Arg> v;
        const int              n = ws.args();
        v.reserve(n);
        for (int i = 0; i < n; ++i) {
            const String& name  = ws.argName(i);
            const String& value = ws.arg(i);
            v.push_back({ std::string(name.c_str(), name.length()), std::string(value.c_str(), value.length()) });
        }
        return v;
    }

    // A refusal whose reply follows the body (409 busy, 503 low memory, 400
    // and 422 from the upload contract) keeps the connection
    // (UploadRefusalRules::dropConnectionOnUploadFailure).
    static bool uploadRefusedWithReply() {
        return s_upload_busy || s_upload_low_memory || s_upload_contract_refused || s_upload_digest_mismatch || s_upload_end_failed;
    }

    // Where an upload's file really goes: by its resolved path, not by the
    // endpoint, so a /files (LocalFS) upload named "/sd/x.nc" counts as an SD
    // upload and is cleaned up as an SD file (under the media lock, spec 9.6).
    // canonicalPath neither mounts nor touches the card.
    static bool resolvesToSd(const char* filename, const char* fs) {
        return FileStreamRules::isSdPath(canonicalPath(filename, fs).c_str());
    }

    // The upload's slot claim (spec 2.8), v1 and v2, SD and LocalFS: one
    // HTTP request at a time, on the server task. Taken at UPLOAD_FILE_START
    // (claimUpload), before the state check and the open; while it is held no
    // job, motion, menu action or other request runs. The upload's own WRITE
    // and END are never checked against the slot (spec 2.2 rule 7). Set done
    // only when the request is over (finishUploadRequest): by the sweep after
    // every handleClient(), and by dropRequest, Web_Server::end and ApiV2's
    // resetUpload. An END, failed or not, keeps it, so a later file part of
    // the same request and its handler find it held. The protocol loop then
    // frees the slot.
    static std::optional<JobRec::SlotClaim> s_uploadClaim;

    // The open upload file (UploadCleanupRules.h): path, SD or not, and the
    // media generation, recorded at the open so the end allocates nothing.
    static UploadCleanup::OpenRecord s_uploadOpen {};

    // The upload's write-open reservation (spec 8.3, Task 30; FsMutate.h), for
    // v1 and v2 alike: both open through uploadStartOrThrow. Taken just before
    // the file is opened, so no job can be admitted to the file and, since
    // writers exclude writers (PR 4 gate, R1), no other writer can touch it
    // while it is held. A single static rather than a stack object: the open
    // and the close are in different HTTP callbacks.
    //
    // Where it ends (Task 30 report's exit table, revised by R1):
    // - v2 success: held past the checked close and the verification until
    //   handleFiles has inserted the new cache entry, then committed (released
    //   without invalidating its own path, endUploadScope(true)). So no foreign
    //   write can replace the file between its close and its cache proof.
    // - every other exit invalidates the path, then releases, in endUpload: v1
    //   success and failure (uploadEndChecked, uploadStop, a failed
    //   uploadCheck), a v2 failure, mismatch, retry-later or abort (uploadStop,
    //   and resetUpload -> endUploadScope(false), which every end of a v2
    //   upload runs), and, as backstops, dropRequest, sweepAfterRequest and
    //   Web_Server::end. A v1 upload has
    //   no cache entry to publish, but it did replace the file's bytes, so it
    //   invalidates: an earlier v2 proof for the name must not survive it.
    // - a failed open releases it at once (uploadStartOrThrow, uploadStart).
    // A leaked scope would hold one of the four reservation slots, the pin
    // check on its path, and (writers excluding writers) that path, for good.
    static std::optional<fsmut::WriteScope> s_upload_write_scope;

    bool Web_Server::claimUpload() {
        if (s_uploadClaim && s_uploadClaim->held()) {
            return true;
        }
        s_uploadClaim.reset();
        s_uploadClaim.emplace(JobRec::instance(), JobRec::SlotWho::of(JobRec::SlotOwner::Request), JobRec::SlotLabel::Upload);
        return s_uploadClaim->held();
    }

    void Web_Server::finishUploadRequest() noexcept {
        s_uploadClaim.reset();  // done(); the protocol loop frees the slot
    }

    bool Web_Server::uploadHoldsClaim() {
        return s_uploadClaim && s_uploadClaim->held();
    }

    void Web_Server::endUploadScope(bool commit) noexcept {
        if (commit && s_upload_write_scope) {
            s_upload_write_scope->commit();  // the cache entry was inserted under it: keep it
        }
        s_upload_write_scope.reset();  // otherwise invalidate the path, then release
    }

    static void raiseUploadLinkGuard() {
        // Always check the driver's live value rather than trusting s_saved_inactive_s:
        // the driver re-applies its default when WiFi restarts, so a guard recorded as
        // raised can have silently lapsed. Re-widen in that case, keeping the saved value.
        uint16_t current = 0;
        if (esp_wifi_get_inactive_time(WIFI_IF_STA, &current) != ESP_OK) {
            return;  // not in STA mode / WiFi not started -- nothing to guard
        }
        if (current >= UPLOAD_BEACON_INACTIVE_S) {
            return;  // already at least this tolerant (or already raised); leave it alone
        }
        if (esp_wifi_set_inactive_time(WIFI_IF_STA, UPLOAD_BEACON_INACTIVE_S) == ESP_OK) {
            if (!s_saved_inactive_s) {
                s_saved_inactive_s = current;
            }
            log_debug("Upload link guard: beacon inactive time " << current << "s -> " << UPLOAD_BEACON_INACTIVE_S << "s");
        }
    }

    static void releaseUploadLinkGuard() {
        if (!s_saved_inactive_s) {
            return;
        }
        // Restore whatever was in force before, rather than assuming the documented
        // default -- the value is not persisted and is re-applied by the driver on connect.
        esp_wifi_set_inactive_time(WIFI_IF_STA, s_saved_inactive_s);
        log_debug("Upload link guard released: beacon inactive time -> " << s_saved_inactive_s << "s");
        s_saved_inactive_s = 0;
    }

    Web_Server webServer __attribute__((init_priority(108))) ;
    bool       Web_Server::_setupdone = false;
    uint16_t   Web_Server::_port      = 0;

    UploadStatus      Web_Server::_upload_status        = UploadStatus::NONE;
    size_t            Web_Server::_uploadBytesReceived  = 0;
    size_t            Web_Server::_uploadTotalSize      = 0;
    WebServer*        Web_Server::_webserver            = NULL;
    WebSocketsServer* Web_Server::_socket_server        = NULL;
#    ifdef ENABLE_AUTHENTICATION
    AuthenticationIP* Web_Server::_head  = NULL;
    uint8_t           Web_Server::_nb_ip = 0;
    const int         MAX_AUTH_IP        = 10;
#    endif
    FileStream* Web_Server::_uploadFile = nullptr;
    uint32_t    Web_Server::_uploadGenAtOpen = 0;

    EnumSetting *http_enable, *http_block_during_motion;
    IntSetting*  http_port;

    Web_Server::Web_Server() {
        http_port   = new IntSetting("HTTP Port", WEBSET, WA, "ESP121", "HTTP/Port", DEFAULT_HTTP_PORT, MIN_HTTP_PORT, MAX_HTTP_PORT, NULL);
        http_enable = new EnumSetting("HTTP Enable", WEBSET, WA, "ESP120", "HTTP/Enable", DEFAULT_HTTP_STATE, &onoffOptions, NULL);
        http_block_during_motion = new EnumSetting("Block serving HTTP content during motion",
                                                   WEBSET,
                                                   WA,
                                                   "",
                                                   "HTTP/BlockDuringMotion",
                                                   DEFAULT_HTTP_BLOCKED_DURING_MOTION,
                                                   &onoffOptions,
                                                   NULL);
        http_port->setLocalOnly();
        http_enable->setLocalOnly();
        http_block_during_motion->setLocalOnly();
    }
    Web_Server::~Web_Server() { end(); }

    bool Web_Server::begin() {
        bool no_error = true;
        _setupdone    = false;

        if (!WebUI::http_enable->get()) {
            return false;
        }
        _port = WebUI::http_port->get();

        //create instance
        _webserver = new WebServer(_port);
#    ifdef ENABLE_AUTHENTICATION
        //here the list of headers to be recorded
        const char* headerkeys[]   = { "Cookie" };
        size_t      headerkeyssize = sizeof(headerkeys) / sizeof(char*);
        //ask server to track these headers
        _webserver->collectHeaders(headerkeys, headerkeyssize);
#    endif

        //here the list of headers to be recorded. The core always collects
        //Authorization itself (it is entry 0 of every list); the gate also reads
        //the body headers. ApiV2::registerRoutes replaces this list with its own,
        //which carries the same keys.
        const char* headerkeys[]   = { "If-None-Match", "Content-Type", "Content-Length", "Transfer-Encoding" };
        size_t      headerkeyssize = sizeof(headerkeys) / sizeof(char*);
        _webserver->collectHeaders(headerkeys, headerkeyssize);

        _socket_server = new WebSocketsServer(_port + 1);
        _socket_server->begin();
        _socket_server->onEvent(handle_Websocket_Event);

        //events functions
        //_web_events->onConnect(handle_onevent_connect);
        //events management
        // _webserver->addHandler(_web_events);

        //Web server handlers
        _webserver->on("/", HTTP_ANY, handle_root);

        //Page not found handler
        _webserver->onNotFound(handle_not_found);

        //need to be there even no authentication to say to UI no authentication
        _webserver->on("/login", HTTP_ANY, handle_login);

        //web commands
        _webserver->on("/command", HTTP_ANY, handle_web_command);
        _webserver->on("/command_silent", HTTP_ANY, handle_web_command_silent);

        //LocalFS
        _webserver->on("/files", HTTP_ANY, handleFileList, LocalFSFileupload);

        _webserver->on("/sdmenu", HTTP_ANY, handle_sdmenu);

        // Firmware update over Wi-Fi is not supported: always 403
        _webserver->on("/updatefw", HTTP_ANY, handleUpdateRefused, discardUpload);

        //Direct SD management
        _webserver->on("/upload", HTTP_ANY, handle_direct_SDFileList, SDFileUpload);
        ApiV2::registerRoutes(_webserver);  // d3 4.8: /api/v2 routes and their request headers
        //_webserver->on("/SD", HTTP_ANY, handle_SDCARD);

        if (WiFi.getMode() == WIFI_AP) {
            // if DNSServer is started with "*" for domain name, it will reply with
            // provided IP to all DNS request
            dnsServer.start(DNS_PORT, "*", WiFi.softAPIP());
            log_info("Captive Portal Started");
            _webserver->on("/generate_204", HTTP_ANY, handle_root);
            _webserver->on("/gconnectivitycheck.gstatic.com", HTTP_ANY, handle_root);
            //do not forget the / at the end
            _webserver->on("/fwlink/", HTTP_ANY, handle_root);
        }

#    ifdef ENABLE_SSDP
        //SSDP service presentation
        if (WiFi.getMode() == WIFI_STA) {
            _webserver->on("/description.xml", HTTP_GET, handle_SSDP);
            //Add specific for SSDP
            SSDP.setSchemaURL("description.xml");
            SSDP.setHTTPPort(_port);
            SSDP.setName(wifi_config.Hostname().c_str());
            SSDP.setURL("/");
            SSDP.setDeviceType("upnp:rootdevice");
            /*Any customization could be here
        SSDP.setModelName (ESP32_MODEL_NAME);
        SSDP.setModelURL (ESP32_MODEL_URL);
        SSDP.setModelNumber (ESP_MODEL_NUMBER);
        SSDP.setManufacturer (ESP_MANUFACTURER_NAME);
        SSDP.setManufacturerURL (ESP_MANUFACTURER_URL);
        */

            //Start SSDP
            log_info("SSDP Started");
            SSDP.begin();
        }
#    endif

        log_info("HTTP started on port " << WebUI::http_port->get());
        //start webserver
        _webserver->begin();

        //add mDNS
        if (WiFi.getMode() == WIFI_STA) {
            MDNS.addService("http", "tcp", _port);
        }

        ApiV2::addTxt();  // d3 4.4: TXT on _http._tcp (STA only); `model` needs the config hash, built in setup() (Main.cpp) before Wi-Fi starts

        _setupdone = true;
        return no_error;
    }

    void Web_Server::end() {
        _setupdone = false;
        // Don't carry a raised upload guard across a WiFi stop/start .
        releaseUploadLinkGuard();
        // Spec 2.8: an upload still in flight ends here, before the server is
        // torn down: its file closed and removed, its claim set done.
        endUpload(UploadEnd::Remove);
        ApiV2::abandonUpload();
        finishUploadRequest();
        _upload_status = UploadStatus::NONE;
        if (config && config->_oled) {
            config->_oled->clearBusy(BusyReason::FileUpload);
        }

#    ifdef ENABLE_SSDP
        SSDP.end();
#    endif

        //remove mDNS
        mdns_service_remove("_http", "_tcp");

        if (_socket_server) {
            // Drain every tracked WSChannel before freeing the backing
            // WebSocketsServer.  Each WSChannel holds a raw pointer to
            // _socket_server; leaving them registered with allChannels
            // would leave pollChannels() with dangling pointers to use.
            // removeAllChannels() markDead()s each channel (so any later
            // write()/drainTx() bails before touching _server) and enqueues a
            // deferred kill.
            WSChannels::removeAllChannels();
            // ( Stage 1) But a broadcast/TX-drain snapshot that started BEFORE
            // the markDead may still be mid-sendBIN on _socket_server. Wait it out
            // before the delete, or that in-flight drainTx() dereferences freed
            // memory (UAF) -- reachable when WiFi is reconfigured/rebooted from the
            // WebUI while a plot is streaming WS output.
            allChannels.waitForDrainQuiescent();
            delete _socket_server;
            _socket_server = NULL;
        }

        if (_webserver) {
            delete _webserver;
            _webserver = NULL;
        }

#    ifdef ENABLE_AUTHENTICATION
        while (_head) {
            AuthenticationIP* current = _head;
            _head                     = _head->_next;
            delete current;
        }
        _nb_ip = 0;
#    endif
    }

    // The machine serves no web page: Studio sets it up and controls it.
    void Web_Server::handle_root() {
        _webserver->send(200, "text/plain", "This machine is set up and controlled with Bantam Tools Studio.");
    }

    // Anything not explicitly registered. No file is served by path.
    void Web_Server::handle_not_found() {
        std::string path(_webserver->urlDecode(_webserver->uri()).c_str());

        if (path.rfind("/api/", 0) == 0) {
            _webserver->send(404);
            return;
        }

        _webserver->send(404, "text/plain", "Not found.");
    }

#    ifdef ENABLE_SSDP
    //http SSDP xml presentation
    void Web_Server::handle_SSDP() {
        if (Pairing::gate(*_webserver, nullptr, nullptr) == Pairing::Gate::Refused) {
            return;
        }
        StreamString sschema;
        if (!sschema.reserve(1024)) {
            _webserver->send(500);
            return;
        }
        const char* templ = "<?xml version=\"1.0\"?>"
                            "<root xmlns=\"urn:schemas-upnp-org:device-1-0\">"
                            "<specVersion>"
                            "<major>1</major>"
                            "<minor>0</minor>"
                            "</specVersion>"
                            "<URLBase>http://%s:%u/</URLBase>"
                            "<device>"
                            "<deviceType>upnp:rootdevice</deviceType>"
                            "<friendlyName>%s</friendlyName>"
                            "<presentationURL>/</presentationURL>"
                            "<serialNumber>%s</serialNumber>"
                            "<modelName>ESP32</modelName>"
                            "<modelNumber>Marlin</modelNumber>"
                            "<modelURL>http://espressif.com/en/products/hardware/esp-wroom-32/overview</modelURL>"
                            "<manufacturer>Espressif Systems</manufacturer>"
                            "<manufacturerURL>http://espressif.com</manufacturerURL>"
                            "<UDN>uuid:%s</UDN>"
                            "</device>"
                            "</root>\r\n"
                            "\r\n";
        char        uuid[37];
        const char* sip    = IP_string(WiFi.localIP()).c_str();
        uint32_t    chipId = (uint16_t)(ESP.getEfuseMac() >> 32);
        sprintf(uuid,
                "38323636-4558-4dda-9188-cda0e6%02x%02x%02x",
                (uint16_t)((chipId >> 16) & 0xff),
                (uint16_t)((chipId >> 8) & 0xff),
                (uint16_t)chipId & 0xff);
        const char* serialNumber = std::to_string(chipId).c_str();
        sschema.printf(templ, sip, _port, wifi_config.Hostname().c_str(), serialNumber, uuid);
        _webserver->send(200, "text/xml", sschema);
    }
#    endif

    // WebUI sends a PAGEID arg to identify the websocket it is using. While
    // enforcing the whole value must be a socket number (RevokeRules::pageidOf),
    // so an invalid one never reads as socket 0.
    int Web_Server::getPageid() {
        // The String's own length, so a decoded NUL is part of the value, and
        // its buffer may be null (a copy that failed to allocate).
        const bool   present = _webserver->hasArg("PAGEID");
        const String v       = present ? _webserver->arg("PAGEID") : String();
        const char*  d       = v.c_str();
        return Pairing::RevokeRules::pageidOf(present, d, d != nullptr ? v.length() : 0, Pairing::service().enforcing());
    }

    void Web_Server::_handle_web_command(bool silent) {
        // The signing client (empty when unsigned or open): while enforcing a
        // PAGEID may route lines only onto a socket that client opened.
        std::string signer;
        if (Pairing::gate(*_webserver, nullptr, &signer) == Pairing::Gate::Refused) {
            return;
        }
        // L1: a body the core cut at a NUL (its "plain" argument is a C-string
        // copy) is refused whole, not run as its prefix. While enforcing the
        // gate already refuses it; this covers open mode. A GET commandText
        // keeps a decoded %00 (urlDecode appends it), so the check below sees it.
        if (Pairing::plainBodyCut(*_webserver)) {
            _webserver->send(400, "text/plain", "Invalid command");
            return;
        }
        AuthenticationLevel auth_level = is_authenticated();
        std::string         cmd;
        // While enforcing, the bytes the gate hashed; in open mode main's
        // arg("plain") lookup (Pairing::handlerPlain).
        String        owned;
        bool          failed = false;
        const String* plain  = Pairing::handlerPlain(*_webserver, owned, failed);
        if (plain != nullptr) {
            cmd = std::string(plain->c_str(), plain->length());
        } else if (failed) {
            _webserver->send(200, "text/plain", "Invalid command");  // the copy could not allocate
            return;
        } else if (_webserver->hasArg("commandText")) {
            String text = _webserver->arg("commandText");
            cmd         = std::string(text.c_str(), text.length());
        } else {
            _webserver->send(200, "text/plain", "Invalid command");
            return;
        }
        // Refuse an overlong or NUL-bearing command whole (L1), before any C-string use.
        if (!commandTextAcceptable(cmd.data(), cmd.length())) {
            _webserver->send(400, "text/plain", "Invalid command");
            return;
        }
        // An internal command [ESPXXX]<parameter> runs inline here, on wifi_task, only when
        // the line starts with "[ESP" (after optional blanks). Anything else, "$H [ESP]"
        // included, takes the G-code path to the protocol task ( HC-25).
        if (isEspCommand(cmd.data(), cmd.length())) {
            char line[256];
            memcpy(line, cmd.data(), cmd.length());
            line[cmd.length()] = '\0';
            webClient.attachWS(_webserver, silent);
            Error       err = settings_execute_line(line, webClient, auth_level, SlotContext::forRequest());
            std::string answer;
            if (err == Error::Ok) {
                answer = "ok\n";
            } else {
                const char* msg = errorString(err);
                answer          = "Error: ";
                if (msg) {
                    answer += msg;
                } else {
                    answer += std::to_string(static_cast<int>(err));
                }
                answer += "\n";
            }

            // Give the output task a chance to dequeue and forward a message
            // to webClient, if there is one.
            vTaskDelay(10);

            if (!webClient.anyOutput()) {
                _webserver->send(err != Error::Ok ? 500 : 200, "text/plain", answer.c_str());
            }
            webClient.detachWS();
        } else {  //execute GCODE
            if (auth_level == AuthenticationLevel::LEVEL_GUEST) {
                _webserver->send(401, "text/plain", "Authentication failed\n");
                return;
            }
            bool hasError = WSChannels::runGCode(getPageid(), cmd, signer);

            _webserver->send(200, "text/plain", hasError ? "Error" : "");
        }
    }

    //login status check
    void Web_Server::handle_login() {
        if (Pairing::gate(*_webserver, nullptr, nullptr) == Pairing::Gate::Refused) {
            return;
        }
#    ifdef ENABLE_AUTHENTICATION
        const char* smsg;
        std::string sUser, sPassword;
        const char* auths;
        int         code            = 200;
        bool        msg_alert_error = false;
        //disconnect can be done anytime no need to check credential
        if (_webserver->hasArg("DISCONNECT")) {
            std::string cookie(_webserver->header("Cookie").c_str());
            int         pos = cookie.find("ESPSESSIONID=");
            std::string sessionID;
            if (pos != std::string::npos) {
                int pos2  = cookie.find(";", pos);
                sessionID = cookie.substr(pos + strlen("ESPSESSIONID="), pos2);
            }
            ClearAuthIP(_webserver->client().remoteIP(), sessionID);
            _webserver->sendHeader("Set-Cookie", "ESPSESSIONID=0");
            _webserver->sendHeader("Cache-Control", "no-cache");
            sendAuth("Ok", "guest", "");
            //_webserver->client().stop();
            return;
        }

        AuthenticationLevel auth_level = is_authenticated();
        if (auth_level == AuthenticationLevel::LEVEL_GUEST) {
            auths = "guest";
        } else if (auth_level == AuthenticationLevel::LEVEL_USER) {
            auths = "user";
        } else if (auth_level == AuthenticationLevel::LEVEL_ADMIN) {
            auths = "admin";
        } else {
            auths = "???";
        }

        //check is it is a submission or a query
        if (_webserver->hasArg("SUBMIT")) {
            //is there a correct list of query?
            if (_webserver->hasArg("PASSWORD") && _webserver->hasArg("USER")) {
                //USER
                sUser = _webserver->arg("USER").c_str();
                if (!((sUser == DEFAULT_ADMIN_LOGIN) || (sUser == DEFAULT_USER_LOGIN))) {
                    msg_alert_error = true;
                    smsg            = "Error : Incorrect User";
                    code            = 401;
                }

                if (msg_alert_error == false) {
                    //Password
                    sPassword = _webserver->arg("PASSWORD").c_str();
                    std::string sadminPassword(admin_password->get());
                    std::string suserPassword(user_password->get());

                    if (!(sUser == DEFAULT_ADMIN_LOGIN && sPassword == sadminPassword) ||
                        (sUser == DEFAULT_USER_LOGIN && sPassword == suserPassword)) {
                        msg_alert_error = true;
                        smsg            = "Error: Incorrect password";
                        code            = 401;
                    }
                }
            } else {
                msg_alert_error = true;
                smsg            = "Error: Missing data";
                code            = 500;
            }
            //change password
            if (_webserver->hasArg("PASSWORD") && _webserver->hasArg("USER") && _webserver->hasArg("NEWPASSWORD") &&
                (msg_alert_error == false)) {
                std::string newpassword(_webserver->arg("NEWPASSWORD").c_str());

                char pwdbuf[MAX_LOCAL_PASSWORD_LENGTH + 1];
                newpassword.toCharArray(pwdbuf, MAX_LOCAL_PASSWORD_LENGTH + 1);

                if (COMMANDS::isLocalPasswordValid(pwdbuf)) {
                    // A setting write: it claims the slot first (spec 2.4).
                    JobRec::SlotClaim pwClaim(JobRec::instance(), JobRec::SlotWho::of(JobRec::SlotOwner::Request), JobRec::SlotLabel::Setting);
                    if (!pwClaim.held()) {
                        msg_alert_error = true;
                        smsg            = "Error: Busy";
                        code            = 409;
                    } else {
                        Error err;

                        if (sUser == DEFAULT_ADMIN_LOGIN) {
                            err = admin_password->setStringValue(pwdbuf);
                        } else {
                            err = user_password->setStringValue(pwdbuf);
                        }
                        if (err != Error::Ok) {
                            msg_alert_error = true;
                            smsg            = "Error: Cannot apply changes";
                            code            = 500;
                        }
                    }
                } else {
                    msg_alert_error = true;
                    smsg            = "Error: Incorrect password";
                    code            = 500;
                }
            }
            if ((code == 200) || (code == 500)) {
                AuthenticationLevel current_auth_level;
                if (sUser == DEFAULT_ADMIN_LOGIN) {
                    current_auth_level = AuthenticationLevel::LEVEL_ADMIN;
                } else if (sUser == DEFAULT_USER_LOGIN) {
                    current_auth_level = AuthenticationLevel::LEVEL_USER;
                } else {
                    current_auth_level = AuthenticationLevel::LEVEL_GUEST;
                }
                //create Session
                if ((current_auth_level != auth_level) || (auth_level == AuthenticationLevel::LEVEL_GUEST)) {
                    AuthenticationIP* current_auth = new AuthenticationIP;
                    current_auth->level            = current_auth_level;
                    current_auth->ip               = _webserver->client().remoteIP();
                    strcpy(current_auth->sessionID, create_session_ID());
                    strcpy(current_auth->userID, sUser.c_str());
                    current_auth->last_time = millis();
                    if (AddAuthIP(current_auth)) {
                        std::string tmps = "ESPSESSIONID=";
                        tmps += current_auth->sessionID.c_str();
                        _webserver->sendHeader("Set-Cookie", tmps);
                        _webserver->sendHeader("Cache-Control", "no-cache");
                        switch (current_auth->level) {
                            case AuthenticationLevel::LEVEL_ADMIN:
                                auths = "admin";
                                break;
                            case AuthenticationLevel::LEVEL_USER:
                                auths = "user";
                                break;
                            default:
                                auths = "guest";
                                break;
                        }
                    } else {
                        delete current_auth;
                        msg_alert_error = true;
                        code            = 500;
                        smsg            = "Error: Too many connections";
                    }
                }
            }
            if (code == 200) {
                smsg = "Ok";
            }

            sendAuth("Ok", "guest", "");
        } else {
            if (auth_level != AuthenticationLevel::LEVEL_GUEST) {
                std::string cookie(_webserver->header("Cookie").c_str());
                int         pos = cookie.find("ESPSESSIONID=");
                std::string sessionID;
                if (pos != std::string::npos) {
                    int pos2                            = cookie.find(";", pos);
                    sessionID                           = cookie.substr(pos + strlen("ESPSESSIONID="), pos2);
                    AuthenticationIP* current_auth_info = GetAuth(_webserver->client().remoteIP(), sessionID.c_str());
                    if (current_auth_info != NULL) {
                        sUser = current_auth_info->userID;
                    }
                }
            }
            sendAuth(smsg, auths, "");
        }
#    else
        sendAuth("Ok", "admin", "");
#    endif
    }

    //push error code and message to websocket.  Used by upload code
    void Web_Server::pushError(int code, const char* st, int web_error, uint16_t timeout) {
        if (_v2ErrorSink) { _v2ErrorSink(code, st); return; }  // d3: a v2 upload reports in its own reply, no WS
        if (_socket_server && st) {
            std::string s("ERROR:");
            s += std::to_string(code) + ":";
            s += st;

            WSChannels::sendError(getPageid(), st, Pairing::uploadClientId());

            if (web_error != 0 && _webserver && _webserver->client().available() > 0) {
                _webserver->send(web_error, "text/xml", st);
            }

            uint32_t start_time = millis();
            while ((millis() - start_time) < timeout) {
                _socket_server->loop();
                delay(10);
            }
        }
    }

    //abort reception of packages
    void Web_Server::cancelUpload() {
        if (_webserver && _webserver->client().available() > 0) {
            HTTPUpload& upload = _webserver->upload();
            upload.status      = UPLOAD_FILE_ABORTED;
            errno              = ECONNABORTED;
            _webserver->client().stop();
            delay(100);
        }
    }

    //LocalFS files uploader handle
    void Web_Server::fileUpload(const char* fs) {
        HTTPUpload& upload = _webserver->upload();
        // The BTS1 gate, before any reservation, open or busy screen. A refused
        // START makes this request's later events no-ops; the route handler
        // sends the refusal once the body is read.
        if (upload.status == UPLOAD_FILE_START && Pairing::gateUploadStart(*_webserver) == Pairing::Gate::Refused) {
            return;
        }
        if (Pairing::uploadRefused()) {
            return;
        }
        //this is only for admin and user
        if (is_authenticated() == AuthenticationLevel::LEVEL_GUEST) {
            _upload_status = UploadStatus::FAILED;
            log_info("Upload rejected");
            sendJSON(401, "{\"status\":\"Authentication failed!\"}");
            pushError(ESP_ERROR_AUTHENTICATION, "Upload rejected", UploadRefusalRules::kNoEarlyReply);  // the 401 was just sent
        } else {
            if ((_upload_status != UploadStatus::FAILED) || (upload.status == UPLOAD_FILE_START)) {
                if (upload.status == UPLOAD_FILE_START) {
                    s_upload_localfs    = !resolvesToSd(upload.filename.c_str(), fs);
                    s_upload_busy       = false;
                    s_upload_low_memory = false;
                    resetUploadContract(Pairing::uploadPartIndex() > 0);  // a second part keeps the first part's 422 or 500
                    // ".part" names are firmware scratch (Task 6 fix round 1):
                    // refused in both modes, before the signed contract, any
                    // reservation or open, with the contract's 400.
                    if (FileStreamRules::isReservedScratchName(canonicalPath(upload.filename.c_str(), fs).c_str())) {
                        _upload_status            = UploadStatus::FAILED;
                        s_upload_contract_refused = true;
                        log_info("Upload refused: " << upload.filename.c_str() << " names a reserved scratch file");
                        uploadCheck();  // nothing was opened or reserved: keeps the connection for the 400
                        return;
                    }
                    if (Pairing::uploadSigned()) {
                        // After the gate allowed the request, before any
                        // reservation, open or busy screen. Keyed to the gate's
                        // own START decision, not the mode read again: a switch
                        // between the two cannot skip the contract.
                        const Pairing::UploadContract::Decision d = Pairing::UploadContract::check(
                            uploadQueryArgs(*_webserver),
                            std::string(upload.filename.c_str(), upload.filename.length()),
                            Pairing::uploadPartIndex(),
                            [fs](const std::string& name) { return canonicalPath(name.c_str(), fs); },
                            s_contract.sig,
                            [](const std::string& dest) {
                                std::error_code ec;
                                FluidPath       p { dest.c_str(), "", ec };
                                return !ec && stdfs::is_directory(p, ec) && !ec;
                            });
                        if (d != Pairing::UploadContract::Decision::Accept) {
                            _upload_status            = UploadStatus::FAILED;
                            s_upload_contract_refused = true;
                            s_upload_refused_dir      = d == Pairing::UploadContract::Decision::RefuseDirectory;
                            log_info("Upload refused: " << (d == Pairing::UploadContract::Decision::RefuseDirectory ? Pairing::UploadContract::directoryStatus()
                                                            : d == Pairing::UploadContract::Decision::RefuseSecondFile ? "a second file part"
                                                            : d == Pairing::UploadContract::Decision::RefuseMismatch ? "the file name is not the signed path"
                                                                                                                     : "the signed path, size or sha256 is missing"));
                            uploadCheck();  // nothing was opened or reserved: clears the busy screen and any reservation, keeps the connection
                            return;
                        }
                        s_contract.active = true;
                        s_upload_localfs  = !resolvesToSd(s_contract.sig.dest.c_str(), fs);  // the same resolution as the name's
                    }
                }
                bool ran = true;
                if (upload.status == UPLOAD_FILE_START) {
                    // Spec 2.8: the slot is claimed first, SD and LocalFS alike,
                    // then the state (owner decision 2026-10-02: no upload
                    // outside Idle), then memory; all before the file is opened
                    // and the busy screen set. A refused claim is the existing
                    // busy. WRITE and END run under this claim, unchecked.
                    if (!claimUpload() || UploadRefusalRules::uploadStep(sys.state) == UploadRefusalRules::UploadStep::Refuse) {
                        ran = false;
                    } else if (Pairing::UploadContract::discardAtEnd(Pairing::service().enforcing(), Pairing::uploadSigned())) {
                        // As v2 does: a pairing change holds the slot through its
                        // write, so one that committed between the gate and this
                        // claim is seen here, and none can commit after it. An
                        // unsigned upload begun in open mode is refused before
                        // anything is opened or truncated (the contract's 400).
                        _upload_status            = UploadStatus::FAILED;
                        s_upload_contract_refused = true;
                        log_info("Upload refused: begun before pairing was enforced, nothing opened");
                    } else if (uploadMemoryShortNow()) {
                        //  R3.6: before the file is opened, the busy screen set
                        // or anything allocated for it. A busy refusal wins.
                        _upload_status      = UploadStatus::FAILED;
                        s_upload_low_memory = true;
                        log_warn("Upload rejected: " << kLowMemory);
                        pushError(ESP_ERROR_UPLOAD, kLowMemory, UploadRefusalRules::kNoEarlyReply);  // no early reply: the handler sends the 503
                    } else if (s_contract.active) {
                        // The signed size, and the part file beside the signed
                        // destination: the destination itself is not opened.
                        const std::string part = Pairing::UploadContract::partPath(s_contract.sig.dest);
                        sha256_init(s_contract.sha);
                        uploadStart(part.c_str(), s_contract.sig.size, fs);
                        // The part file is new: a failure must not unlist the
                        // destination, which was never touched .
                        s_upload_replaces_existing = false;
                    } else {
                        std::string sizeargname(upload.filename.c_str());
                        sizeargname += "S";
                        size_t filesize = _webserver->hasArg(sizeargname.c_str()) ? _webserver->arg(sizeargname.c_str()).toInt() : 0;
                        uploadStart(upload.filename.c_str(), filesize, fs);
                    }
                } else if (upload.status == UPLOAD_FILE_WRITE) {
                    if (s_contract.active) {
                        sha256_update(s_contract.sha, upload.buf, upload.currentSize);
                    }
                    uploadWrite(upload.buf, upload.currentSize);
                } else if (upload.status == UPLOAD_FILE_END && s_contract.active) {
                    uint8_t got[32];
                    sha256_final(s_contract.sha, got);
                    if (Pairing::UploadContract::atEnd(s_contract.sig, _uploadBytesReceived, got) != Pairing::UploadContract::EndDecision::Keep) {
                        log_info("Upload refused: size or digest is not the signed one, " << s_contract.sig.dest << " untouched");
                        s_upload_digest_mismatch = true;
                        uploadStop();  // closes and removes the part file; sets the claim done
                    } else {
                        uploadEnd(s_contract.sig.size);  // closes, checks, then the part file replaces the destination
                    }
                } else if (upload.status == UPLOAD_FILE_END &&
                           Pairing::UploadContract::discardAtEnd(Pairing::service().enforcing(), Pairing::uploadSigned())) {
                    // Begun in open mode; the machine enforces now. An unsigned
                    // file is not kept: the partial file is removed (the route
                    // handler's gate then refuses the request 400).
                    log_info("Upload discarded: begun before pairing was enforced");
                    uploadStop();
                } else if (upload.status == UPLOAD_FILE_END) {
                    std::string sizeargname(upload.filename.c_str());
                    sizeargname += "S";
                    size_t filesize = _webserver->hasArg(sizeargname.c_str()) ? _webserver->arg(sizeargname.c_str()).toInt() : 0;
                    uploadEnd(filesize);
                } else {  //Upload cancelled
                    if (v1AbortFollowsEnd(_uploadFile != nullptr)) {
                        // ABORTED after END: a later part of the request failed
                        // to parse. END already closed and kept the file, so
                        // there is nothing to remove (see UploadAbortRules.h).
                        // No request handler follows ABORTED, so nothing consumes
                        // END's SUCCESSFUL; clear it, or a later request would
                        // read it.
                        _upload_status = UploadStatus::NONE;
                        releaseUploadLinkGuard();
                        if (config && config->_oled) {
                            config->_oled->clearBusy(BusyReason::FileUpload);
                        }
                        return;
                    }
                    uploadStop();
                    // The request is over (no request handler follows ABORTED), so
                    // nothing would consume this FAILED. Left set, the next upload's
                    // uploadStart() refused to open its file, and every chunk of that
                    // upload then went through uploadCheck() -> cancelUpload(), whose
                    // stop() on a copy of the client does not close it but does sleep
                    // 100 ms: a 10 MB retry drained for ~12 minutes and ended in 500
                    // (bench, HW85). cancelUpload()'s own ABORTED only arrives while
                    // FAILED, which the gate above keeps out of this branch.
                    _upload_status = UploadStatus::NONE;
                    return;
                }
                if (!ran) {
                    _upload_status = UploadStatus::FAILED;
                    s_upload_busy  = true;
                    log_info("Upload rejected: " << kFlashBusy);
                    pushError(ESP_ERROR_UPLOAD, kFlashBusy, UploadRefusalRules::kNoEarlyReply);  // no early reply: the handler sends the 409
                }
            }
        }
        if (s_upload_localfs && _upload_status == UploadStatus::FAILED && _uploadFile) {
            // uploadCheck closes and removes the partial file.
            uploadCheck();
            return;
        }
        uploadCheck();
    }

    void Web_Server::sendJSON(int code, const char* s) {
        _webserver->sendHeader("Cache-Control", "no-cache");
        _webserver->send(code, "application/json", s);
    }

    // Flush the accumulated JSON fragment to the chunked HTTP response when
    // it crosses the threshold. Intended for use during streaming JSON
    // responses where the caller has already opened a chunked response via
    // setContentLength(CONTENT_LENGTH_UNKNOWN) + send(200, ..., "").
    //
    // Threshold is a soft target; callers flush at logical JSON boundaries
    // (e.g. after each array element) rather than mid-token, so the buffer
    // may exceed the threshold by one entry's worth. That is intentional —
    // flushing mid-token would corrupt the JSON stream.
    void Web_Server::flushJsonChunk(std::string& buf, size_t threshold) {
        if (buf.size() >= threshold) {
            _webserver->sendContent(buf.c_str(), buf.size());
            buf.clear();  // retains capacity; no reallocation on next fill
        }
    }

    void Web_Server::sendAuth(const char* status, const char* level, const char* user) {
        std::string s;
        JSONencoder j(false, &s);
        j.begin();
        j.member("status", status);
        if (*level != '\0') {
            j.member("authentication_lvl", level);
        }
        if (*user != '\0') {
            j.member("user", user);
        }
        j.end();
        sendJSON(200, s);
    }

    void Web_Server::sendStatus(int code, const char* status) {
        std::string s;
        JSONencoder j(false, &s);
        j.begin();
        j.member("status", status);
        j.end();
        sendJSON(code, s);
    }

    void Web_Server::sendAuthFailed() { sendStatus(401, "Authentication failed"); }

    void Web_Server::LocalFSFileupload() { fileUpload(localfsName); }
    void Web_Server::SDFileUpload() { fileUpload(sdName); }

    // Firmware update over Wi-Fi is not supported (decision 2026-11-25): the
    // supported paths are the USB updater and a firmware file run from the SD
    // menu (Flashing.cpp). The web server core parses a multipart body to its
    // end before the handler runs, so the route keeps an upload callback that
    // discards the bytes, and the handler then sends the 403.
    void Web_Server::discardUpload() {
        if (_webserver->upload().status == UPLOAD_FILE_START) {
            Pairing::gateUploadStart(*_webserver);  // decided here so the handler can replay it
        }
    }

    void Web_Server::handleUpdateRefused() {
        if (Pairing::gate(*_webserver, nullptr, nullptr) == Pairing::Gate::Refused) {
            return;
        }
        _webserver->send(
            403, "text/plain", "Firmware update over Wi-Fi is not supported. Use the Bantam Tools firmware updater over USB.");
    }

    void Web_Server::handleFileOps(const char* fs) {
        if (Pairing::gate(*_webserver, nullptr, nullptr) == Pairing::Gate::Refused) {
            _upload_status = UploadStatus::NONE;  // a refused upload never started
            return;
        }
        //this is only for admin and user
        if (is_authenticated() == AuthenticationLevel::LEVEL_GUEST) {
            _upload_status = UploadStatus::NONE;
            sendAuthFailed();
            return;
        }

        std::error_code ec;

        if (_upload_status == UploadStatus::FAILED && UploadRefusalRules::reportUploadFailure(_webserver->method() == HTTP_GET)) {
            _upload_status = UploadStatus::NONE;
            // The first file part's END outcome wins over a later part's 400.
            if (s_upload_digest_mismatch) {
                resetUploadContract();
                sendJSON(422, Pairing::UploadContract::digestMismatchJson());
                return;
            }
            if (s_upload_end_failed) {
                resetUploadContract();
                sendStatus(500, Pairing::UploadContract::replaceFailedStatus());
                return;
            }
            if (s_upload_contract_refused) {
                const bool dir = s_upload_refused_dir;
                resetUploadContract();
                if (dir) {
                    sendStatus(400, Pairing::UploadContract::directoryStatus());
                } else {
                    sendJSON(400, Pairing::HttpRules::badRequestJson());
                }
                return;
            }
            if (s_upload_busy) {
                s_upload_busy = false;
                sendStatus(409, kFlashBusy);
                return;
            }
            if (s_upload_low_memory) {
                s_upload_low_memory = false;
                _webserver->sendHeader("Retry-After", String(UploadMemoryRules::kRetryAfterS));
                sendStatus(503, kLowMemory);
                return;
            }
            sendStatus(500, "Upload failed");
            return;
        }
        // A GET carries no upload: a failed status left by an upload whose
        // client disconnected before this handler ran is not this request's.
        _upload_status      = UploadStatus::NONE;
        s_upload_busy       = false;
        s_upload_low_memory = false;
        resetUploadContract();

        // The v1 SD listing reads the card on this task (mount, directory walk,
        // free space) with no claim of its own, while a job reads its file from
        // the same card. A pure listing is refused as busy before any of that.
        // A request with an action keeps its own slot claim and state check below.
        if (strcmp(fs, sdName) == 0 &&
            UploadRefusalRules::sdListingBusy(
                _webserver->method() == HTTP_GET, _webserver->hasArg("action"), sys.state, JobRec::instance().hasNonTerminal())) {
            sendStatus(409, kSdListingBusy);
            return;
        }

        std::string path("");
        std::string sstatus("Ok");
        bool     list_files = true;
        uint64_t totalspace = 0;
        uint64_t usedspace  = 0;

        //get current path
        if (_webserver->hasArg("path")) {
            path += _webserver->arg("path").c_str();
            path = normalizeWebUploadPath(path);
        }

        FluidPath fpath { path, fs, ec };
        if (ec) {
            sendJSON(200, "{\"status\":\"No SD card\"}");
            return;
        }

        // Spec 2.4: a delete, deletedir, createdir or rename, SD or LocalFS,
        // claims the slot first; refused with 409 while anything else holds
        // it. An upload in this same request already holds its own claim.
        // The listing that follows only reads.
        std::optional<JobRec::SlotClaim> fileClaim;
        if (_webserver->hasArg("action") && _webserver->hasArg("filename") && !uploadHoldsClaim()) {
            fileClaim.emplace(JobRec::instance(), JobRec::SlotWho::of(JobRec::SlotOwner::Request), JobRec::SlotLabel::File);
            if (!fileClaim->held()) {
                sendStatus(409, kFlashBusy);
                return;
            }
        }
        // Spec 2.2 rule 7: under the claim (this one, or the upload's) the action keeps the
        // machine-state check. The slot can be Free outside Idle (CheckMode after $C).
        if (_webserver->hasArg("action") && _webserver->hasArg("filename")) {
            if (!UploadRefusalRules::backgroundWriteAllowed(sys.state)) {
                sendStatus(409, kFlashBusy);
                return;
            }
        }

        // Handle deletions and directory creation
        if (_webserver->hasArg("action") && _webserver->hasArg("filename")) {
            std::string action(_webserver->arg("action").c_str());
            std::string filename = std::string(_webserver->arg("filename").c_str());
            if (action == "delete") {
                log_debug("Deleting " << fpath << " / " << filename);
                if (fsmut::remove(fpath / filename, ec)) {  // also drops the cache entry (spec 8.2)
                    sstatus = filename + " deleted";
                    HashFS::delete_file(fpath / filename);
                    // Incremental SD menu refresh .
                    sd_files_removed((fpath / filename).c_str(), false);
                } else if (fsmut::refused(ec)) {
                    sendStatus(409, kFlashBusy);  // spec 8.3: the file is pinned for a job or reservations are full
                    return;
                } else {
                    sstatus = "Cannot delete ";
                    sstatus += filename + " " + ec.message();
                }
            } else if (action == "deletedir") {
                stdfs::path dirpath { fpath / filename };
                log_debug("Deleting directory " << dirpath);
                int count = fsmut::remove_all(dirpath, ec);
                if (count > 0) {
                    sstatus = filename + " deleted";
                    // Incremental SD menu refresh .
                    sd_files_removed((fpath / filename).c_str(), true);
                } else if (fsmut::refused(ec)) {
                    sendStatus(409, kFlashBusy);  // spec 8.3: a pinned file is beneath it, or reservations are full
                    return;
                } else {
                    log_debug("remove_all returned " << count);
                    sstatus = "Cannot delete ";
                    sstatus += filename + " " + ec.message();
                }
            } else if (action == "createdir") {
                if (fsmut::create_directory(fpath / filename, ec)) {
                    sstatus = filename + " created";
                } else if (fsmut::refused(ec)) {
                    sendStatus(409, kFlashBusy);
                    return;
                } else {
                    sstatus = "Cannot create ";
                    sstatus += filename + " " + ec.message();
                }
                // No SD-event call: directories are not menu entries.
            } else if (action == "rename") {
                if (!_webserver->hasArg("newname")) {
                    sstatus = "Missing new filename";
                } else {
                    std::string newname = std::string(_webserver->arg("newname").c_str());
                    // HTTP is never a local channel: no move between card and flash,
                    // and nothing into /sd/localfs. Both names resolve as the rename resolves them.
                    if (LocalOnlyRules::refuseRename(false,
                                                     canonicalPath((fpath / filename).c_str(), fs).c_str(),
                                                     canonicalPath((fpath / newname).c_str(), fs).c_str())) {
                        sendStatus(403, "Card files can be read only over USB.");
                        return;
                    }
                    fsmut::rename(fpath / filename, fpath / newname, ec);  // also drops both cache entries (spec 8.2)
                    if (fsmut::refused(ec)) {
                        sendStatus(409, kFlashBusy);  // spec 8.3: an endpoint is pinned for a job or reservations are full
                        return;
                    }
                    if (ec) {
                        sstatus = "Cannot rename ";
                        sstatus += filename + " " + ec.message();
                    } else {
                        sstatus = filename + " renamed to " + newname;
                        // Incremental SD menu refresh .
                        sd_files_renamed((fpath / filename).c_str(),
                                         (fpath / newname).c_str());
                    }
                }
            }
        }

        //check if no need build file list
        if (_webserver->hasArg("dontlist") && _webserver->arg("dontlist") == "yes") {
            list_files = false;
        }

        // Stream the JSON response via chunked transfer encoding instead of
        // building the full body in one std::string. Peak heap for this
        // response is bounded by the flush threshold (~512 bytes) plus one
        // directory entry's worth of JSON, which makes the handler robust
        // to heap fragmentation. See issue.
        //
        // CONTENT_LENGTH_UNKNOWN causes the pinned arduino-esp32 fork to
        // emit Transfer-Encoding: chunked and switch sendContent() into
        // chunk-framing mode. The terminating sendContent("") below closes
        // the chunked response.
        static constexpr size_t JSON_FLUSH_THRESHOLD = 512;

        _webserver->sendHeader("Cache-Control", "no-cache");
        _webserver->setContentLength(CONTENT_LENGTH_UNKNOWN);
        _webserver->send(200, "application/json", "");

        std::string        s;
        s.reserve(JSON_FLUSH_THRESHOLD + 128);  // one-shot allocation; no growth
        WebUI::JSONencoder j(false, &s);
        j.begin();

        if (list_files) {
            auto iter = stdfs::directory_iterator { fpath, ec };
            if (!ec) {
                j.begin_array("files");
                // Nothing in this loop may throw: an exception here is not caught
                // anywhere on the Wi-Fi task and ends in abort(). A card can hold
                // an entry that cannot be stat'ed (a name FatFs cannot convert
                // reads back as "?" and stat fails with EINVAL), and the throwing
                // forms of is_directory(), file_size() and the iterator increment
                // crashed the firmware on such a card. An entry that cannot be
                // read is left out of the listing.
                const auto endIter = stdfs::directory_iterator {};
                int        skipped = 0;
                while (iter != endIter) {
                    const auto&     dir_entry = *iter;
                    std::error_code entryEc;
                    const bool      isDir = dir_entry.is_directory(entryEc);
                    uintmax_t       size  = 0;
                    if (!entryEc && !isDir) {
                        size = dir_entry.file_size(entryEc);
                    }
                    if (entryEc) {
                        ++skipped;
                    } else {
                        j.begin_object();
                        j.member("name", dir_entry.path().filename());
                        j.member("shortname", dir_entry.path().filename());
                        j.member("size", isDir ? -1 : size);
                        j.member("datetime", "");
                        j.end_object();
                        // Flush at a JSON-valid boundary (after end_object inside
                        // the array). Never flush mid-token.
                        flushJsonChunk(s, JSON_FLUSH_THRESHOLD);
                    }
                    std::error_code stepEc;
                    iter.increment(stepEc);
                    if (stepEc) {
                        log_warn("File listing stopped early: " << stepEc.message());
                        break;
                    }
                }
                if (skipped) {
                    log_warn("File listing left out " << skipped << " unreadable entries");
                }
                j.end_array();
            }
        }

        auto space = stdfs::space(fpath, ec);
        totalspace = space.capacity;
        usedspace  = totalspace - space.available;

        j.member("path", path.c_str());
        j.member("total", formatBytes(totalspace));
        j.member("used", formatBytes(usedspace + 1));

        uint32_t percent = totalspace ? (usedspace * 100) / totalspace : 100;

        j.member("occupation", percent);
        j.member("status", sstatus);
        j.end();

        // Final flush — any remaining JSON including the closing brace.
        if (!s.empty()) {
            _webserver->sendContent(s.c_str(), s.size());
        }
        // Terminate the chunked response with a zero-length chunk.
        _webserver->sendContent("");
    }

    void Web_Server::handle_direct_SDFileList() { handleFileOps(sdName); }
    void Web_Server::handleFileList() { handleFileOps(localfsName); }

    // Ends an /sdmenu reply mid-body as a failed transfer. client() returns a
    // copy, so stop() on it would leave the server's own reference open and
    // _finalizeResponse() would then send the terminating chunk: a clean 200
    // with a partial listing. Shutting the socket down (the  pattern)
    // makes that final write fail, so the client sees the connection close
    // before the body ended.
    static void abortSdmenuTransfer(WebServer* ws) {
        int fd = ws->client().fd();
        if (fd >= 0) {
            shutdown(fd, SHUT_RDWR);
        }
    }

    void Web_Server::handle_sdmenu() {
        if (Pairing::gate(*_webserver, nullptr, nullptr) == Pairing::Gate::Refused) {
            return;
        }
        // SD file listing is for admin and user only, mirroring handleFileOps.
        if (is_authenticated() == AuthenticationLevel::LEVEL_GUEST) {
            sendAuthFailed();
            return;
        }

        // Stream the listing in bounded windows with one reusable buffer and a
        // resumable cursor: each window (~512 bytes of whole lines) continues
        // where the last stopped, is filled under the arena lock, and is sent
        // with the lock released. The lock is never held across a socket
        // write, and RAM stays one window whatever the card holds.
        //
        // If the table changes between two windows (its revision moved), the
        // response is never completed: the socket is shut down mid-body, so an
        // HTTP/1.1 client sees a failed transfer (no terminating chunk) and an
        // HTTP/1.0 client a body without SDCACHE-END; either retries
        // (PROTOCOL.md, /sdmenu).
        enum : size_t { WINDOW = 512 };
        std::string chunk;
        try {
            chunk.reserve(sdfiles::kListingWindowCapacity(WINDOW));
        } catch (const std::bad_alloc&) {
            ++g_http_oom;
            _webserver->send(503, "text/plain", "Out of memory");
            return;
        }

        if (!(config && config->_oled && config->_oled->_menu)) {
            struct EmptySink : public sdfiles::ListingSink {
                std::string& out;
                explicit EmptySink(std::string& o) : out(o) {}
                void line(const char* text) override {
                    out += text;
                    out += '\n';
                }
            } sink(chunk);
            sdfiles::serializeEmptyMenuCache(sink);
            _webserver->sendHeader("Cache-Control", "no-cache");
            _webserver->setContentLength(CONTENT_LENGTH_UNKNOWN);  // -> chunked
            _webserver->send(200, "text/plain", "");
            _webserver->sendContent(chunk.c_str(), chunk.size());
            _webserver->sendContent("");  // close the chunked response
            return;
        }

        auto&                  table = config->_oled->_menu->sd_table();
        sdfiles::ListingCursor cursor;
        for (bool first = true;; first = false) {
            chunk.clear();
            sdfiles::WindowResult r;
            {
                std::lock_guard<std::recursive_mutex> lk(table.mutex());  // held only to fill the window
                r = sdfiles::serializeMenuCacheWindow(table, cursor, WINDOW, chunk);
            }
            if (r == sdfiles::WindowResult::Changed) {
                log_info("/sdmenu: the SD list changed mid-listing; transfer aborted");
                abortSdmenuTransfer(_webserver);  // no terminating chunk: a failed transfer
                return;
            }
            if (first) {
                _webserver->sendHeader("Cache-Control", "no-cache");
                _webserver->setContentLength(CONTENT_LENGTH_UNKNOWN);  // -> chunked
                _webserver->send(200, "text/plain", "");
            }
            _webserver->sendContent(chunk.c_str(), chunk.size());
            if (r == sdfiles::WindowResult::Done) {
                break;
            }
            if (!_webserver->client().connected()) {
                return;  // the client went away: stop filling windows nobody reads
            }
        }
        _webserver->sendContent("");  // close the chunked response
    }

    // File upload
    //
    // Out of memory anywhere in here (FluidPath, the FileStream and its
    // channel, mkdir -p) fails the upload like any other open failure, so a v2
    // client gets its 500 reply instead of a dropped connection (, R1b).
    void Web_Server::uploadStart(const char* filename, size_t filesize, const char* fs) {
        try {
            uploadStartOrThrow(filename, filesize, fs);
        } catch (const std::bad_alloc&) {
            ++g_http_oom;
            if (_uploadFile) {  // opened before the allocation failed: remove it again
                try {
                    uploadStop();
                } catch (...) {}
                endUpload(UploadEnd::Remove);  // a no-op unless uploadStop threw before its own
            }
            s_uploadOpen.active = false;   // nothing open is left: nothing to remove later
            s_upload_write_scope.reset();  // and no write is in flight
            _upload_status = UploadStatus::FAILED;
            send_line(allChannels, "[MSG:WARN: Upload failed: out of memory]", true);  // a literal: no allocation
            try {
                pushError(ESP_ERROR_FILE_CREATION, "Out of memory");
            } catch (const std::bad_alloc&) {}
        }
    }

    void Web_Server::uploadStartOrThrow(const char* filename, size_t filesize, const char* fs) {
        std::error_code ec;

        // Set here, the step every upload (v1 and v2) passes through, so this
        // upload's file is classified by its own filesystem, not a previous v1
        // upload's. By the resolved path, as fileUpload() decides.
        s_upload_localfs = !resolvesToSd(filename, fs);

        FluidPath fpath { filename, fs, ec };
        if (ec) {
            _upload_status = UploadStatus::FAILED;
            log_info("Upload filesystem inaccessible");
            pushError(ESP_ERROR_FILE_CREATION, "Upload rejected, filesystem inaccessible");
            return;
        }
        auto space = stdfs::space(fpath);
        if (filesize && filesize > space.available) {
            // If the file already exists, maybe there will be enough space
            // when we replace it.
            auto existing_size = stdfs::file_size(fpath, ec);
            if (ec || (filesize > (space.available + existing_size))) {
                _upload_status = UploadStatus::FAILED;
                log_info("Upload not enough space");
                pushError(ESP_ERROR_NOT_ENOUGH_SPACE, "Upload rejected, not enough space");
                return;
            }
        }

        if (_upload_status != UploadStatus::FAILED) {
            s_upload_replaces_existing = stdfs::exists(fpath, ec);
            //Create file for writing
            try {
                // Read before the open, so a card change during the open is
                // seen as a change (spec 8.1: cleanup then deletes nothing).
                _uploadGenAtOpen = MediaGen::current();
                // Spec 2.8: the path and generation are recorded before the
                // open, so every end can remove the file without allocating.
                // A path the record cannot hold is refused: its file could
                // not be cleaned up.
                if (!UploadCleanup::recordOpen(s_uploadOpen, fpath.c_str(), !s_upload_localfs, _uploadGenAtOpen)) {
                    _upload_status = UploadStatus::FAILED;
                    log_info("Upload failed - path too long: " << fpath.c_str());
                    pushError(ESP_ERROR_FILE_CREATION, "File creation failed");
                    return;
                }
                // Spec 8.3: the file is reserved before it is opened; refused while
                // a job is admitted to it (the pin). Its release drops the path's
                // cache entry (d3 4.8.3 step 8).
                s_upload_write_scope.reset();
                s_upload_write_scope.emplace(fpath.c_str());
                if (!s_upload_write_scope->ok()) {
                    s_upload_write_scope.reset();
                    s_uploadOpen.active = false;  // nothing opened
                    _upload_status = UploadStatus::FAILED;
                    s_upload_busy  = true;
                    log_info("Upload rejected: " << fpath.c_str() << " is pinned for a job or reservations full");
                    pushError(ESP_ERROR_UPLOAD, kFlashBusy, UploadRefusalRules::kNoEarlyReply);  // no early reply: the handler sends the 409
                    return;
                }
                _uploadFile    = new FileStream(fpath, "w", *s_upload_write_scope, FileStream::Buffering::Unbuffered);  //  R3.4
                _upload_status       = UploadStatus::ONGOING;
                _uploadBytesReceived = 0;
                _uploadTotalSize     = filesize;
                raiseUploadLinkGuard();  //  ride out transient RF blackouts
                if (config && config->_oled) {
                    config->_oled->setBusy(BusyReason::FileUpload);
                }
            } catch (const Error err) {
                _uploadFile    = nullptr;
                s_upload_write_scope.reset();  // nothing open: the open's own reservation ends here
                s_uploadOpen.active = false;
                _upload_status = UploadStatus::FAILED;
                log_info("Upload failed - cannot create file");
                pushError(ESP_ERROR_FILE_CREATION, "File creation failed");
            } catch (...) {
                // F9: any other throw (bad_alloc, a filesystem error) before the
                // open succeeded: the record was armed for a file this upload
                // never opened, which may be a pre-existing file. Disarm it, so
                // no end removes that file. Once opened, the record stays, so
                // the caller's cleanup removes the file this upload truncated.
                if (_uploadFile == nullptr) {
                    s_upload_write_scope.reset();
                    s_uploadOpen.active = false;
                }
                throw;
            }
        }
    }

    void Web_Server::uploadWrite(uint8_t* buffer, size_t length) {
        // [fix/upload-backpressure] Removed vTaskDelay(1 / portTICK_RATE_MS).
        // At the ESP32's default 100 Hz FreeRTOS tick that yields ~10 ms per
        // 1436-byte chunk — roughly 34 seconds of pure scheduler yield on a
        // 5 MB upload, with no drain benefit. fwrite()/SD_MMC already yield
        // during their own blocking waits. Removing this lets _parseForm
        // drain the WiFi recv buffer at a rate closer to actual SD write
        // bandwidth instead of being gated by the scheduler tick, reducing
        // TCP backpressure that was causing mid-body UPLOAD_FILE_ABORTED.
        // See internal tracker.
        if (_uploadFile && _upload_status == UploadStatus::ONGOING) {
            //no error write post data
            if (length != _uploadFile->write(buffer, length)) {
                _upload_status = UploadStatus::FAILED;
                log_info("Upload failed - file write failed");
                pushError(ESP_ERROR_FILE_WRITE, "File write failed");
            } else {
                _uploadBytesReceived += length;
            }
        } else {  //if error set flag UploadStatus::FAILED
            _upload_status = UploadStatus::FAILED;
            log_info("Upload failed - file not open");
            pushError(ESP_ERROR_FILE_WRITE, "File not open");
        }
    }

    // v1: a failed close is reported like a failed write (FAILED, "File
    // close failed"), with the reply v1 already sends for a failed upload.
    void Web_Server::uploadEnd(size_t filesize) {
        (void)uploadEndChecked(filesize);
    }

    // Spec 8.1: the upload is kept only after a checked close. False when
    // closeChecked() failed (or no file was open); the file is then removed,
    // unless the media changed since it was opened (endUpload).
    bool Web_Server::uploadEndChecked(size_t filesize, bool keepScope) {
        releaseUploadLinkGuard();  //  restore normal disconnect detection
        // A signed v1 upload (the contract) sends nothing from here: each
        // failure sets state, and the route handler alone replies (422, 409
        // or 500 "upload again"; review finding 12). Other uploads keep the
        // early 500 while the client has unread bytes.
        const bool signedEnd = s_contract.active && !keepScope;
        const int  early     = UploadRefusalRules::uploadFailureEarlyStatus(signedEnd);
        //if file is open close it
        std::string pathname;
        bool        closed   = false;
        if (_uploadFile) {
            pathname = _uploadFile->fpath();
            closed   = _uploadFile->closeChecked();
            delete _uploadFile;  // already closed: the destructor does not close again
            _uploadFile = nullptr;
            log_debug("pathname " << pathname);

            // The error_code forms only (final fix wave A1): the card can be
            // gone by now, and a throw here would escape the Wi-Fi task. An
            // unreachable card is a failed upload, reported like a failed close.
            std::error_code pathEc;
            FluidPath       filepath { pathname, "", pathEc };

            if (!closed) {
                _upload_status = UploadStatus::FAILED;
                log_warn("Upload failed - file close failed: " << pathname);
                pushError(ESP_ERROR_FILE_CLOSE, "File close failed", early);
            } else if (pathEc) {
                _upload_status = UploadStatus::FAILED;
                log_warn("Upload failed - filesystem inaccessible: " << pathname);
                pushError(ESP_ERROR_FILE_CLOSE, "Upload failed, filesystem inaccessible", early);
            } else {
                HashFS::rehash_file(filepath);
            }

            // Check size
            if (closed && !pathEc && filesize) {
                std::error_code sizeEc;
                uint32_t        actual_size = stdfs::file_size(filepath, sizeEc);
                if (sizeEc) {
                    actual_size = 0;
                }

                if (filesize != actual_size) {
                    _upload_status = UploadStatus::FAILED;
                    pushError(ESP_ERROR_UPLOAD, "File upload mismatch", early);
                    log_info("Upload failed - size mismatch - exp " << filesize << " got " << actual_size);
                }
            }

            // The upload contract (enforcing, v1 only): the part file, closed,
            // its size and digest verified at END, now replaces the
            // destination. On success pathname names the destination for the
            // listing below; on failure the part file was removed in the
            // same step (commitUploadPart, endUpload).
            if (signedEnd && closed && _upload_status != UploadStatus::FAILED && !commitUploadPart(pathname)) {
                _upload_status = UploadStatus::FAILED;
            }
        }
        // A failed close, a size mismatch or a failed commit (the only ways to
        // reach here FAILED: fileUpload() skips uploadEnd() once an upload has
        // failed) must not leave the file on the card: it is removed below
        // (endUpload), and gets no added-file notifications.
        if (!pathname.empty() && _upload_status != UploadStatus::FAILED) {
            log_info("uploadEnd, no error, filepath: " << pathname);

            // Incremental SD menu refresh . Helper
            // no-ops on /localfs/ paths and applies the extension
            // allowlist (yaml uploads are filtered out). Must run
            // BEFORE the set_recent_file block below, since that
            // mutates pathname via erase(0, 3).
            sd_files_added(pathname.c_str());

            // note path is "/sd/file" or "/sd/path/to/file"
            // want to store as latest file, without "/sd" prefix
            if ( !(pathname.size()>4 && pathname.substr(pathname.size()-4) == "yaml") ) { // (unless it was a config file)
                char recent_file_path[LIST_NAME_MAX_PATH];
                strncpy(recent_file_path, pathname.erase(0,3).c_str(), LIST_NAME_MAX_PATH);
                config->_oled->_menu->set_recent_file(recent_file_path, true);
            }
        } else if (pathname.empty()) {
            _upload_status = UploadStatus::FAILED;
            log_info("Upload failed - file not open");
            pushError(ESP_ERROR_FILE_CLOSE, "File close failed", early);
        }
        if (_upload_status == UploadStatus::ONGOING) {
            _upload_status = UploadStatus::SUCCESSFUL;
        } else {
            _upload_status = UploadStatus::FAILED;
            if (signedEnd && !s_upload_busy) {
                s_upload_end_failed = true;  // the handler's 500; keeps the connection (uploadRefusedWithReply)
            }
            pushError(ESP_ERROR_UPLOAD, "Upload error 8", early);
        }
        if (config && config->_oled) {
            config->_oled->clearBusy(BusyReason::FileUpload);
        }
        // Either way the claim stays held until the request is over
        // (sweepAfterRequest), so a later file part and this request's own
        // handler find it held.
        if (_upload_status != UploadStatus::SUCCESSFUL) {
            endUpload(UploadEnd::Remove);  // the failed file is removed (spec 2.8)
        } else {
            // Kept (a signed upload was committed above). A v2 upload's write
            // scope is held until handleFiles has published the cache entry
            // (endUploadScope).
            endUpload(UploadEnd::Keep, keepScope);
        }
        return closed;
    }

    // What the last endUpload(Commit) did, for commitUploadPart's reply.
    static UploadCleanup::CardStep                 s_commitStep = UploadCleanup::CardStep::NothingOpen;
    static Pairing::UploadContract::ReplaceOutcome s_commitOutcome {};
    static bool                                    s_commitPartLeft = false;  // a failed commit's part file could not be removed

    // The upload contract's replace step: the verified part file takes the
    // signed destination's name (UploadContract::replacePart, host-tested,
    // run as endUpload's guarded step): a rename, and on FAT, where a rename
    // over an existing file is refused, remove the destination and rename
    // again. No recovery copy is kept (owner decision 2026-11-30). True,
    // pathname = the destination, on success. False, pathname untouched,
    // when the file could not be put in place: the part file was then
    // removed in the same step (unless the card changed), and s_upload_busy
    // is set for a refused (pinned) name (the reply is 409); any other
    // failure replies 500 "upload again".
    bool Web_Server::commitUploadPart(std::string& pathname) {
        const std::string& dest = s_contract.sig.dest;
        std::error_code    ec;
        FluidPath          destPath { dest.c_str(), "", ec };  // holds the card mounted across the renames
        if (ec) {
            log_warn("Upload not kept, filesystem inaccessible: " << dest);
            pushError(ESP_ERROR_FILE_CLOSE, "Upload failed: filesystem inaccessible", UploadRefusalRules::kNoEarlyReply);
            return false;
        }
        endUpload(UploadEnd::Commit);
        switch (s_commitStep) {
            case UploadCleanup::CardStep::Ran:
                break;
            case UploadCleanup::CardStep::SkippedCardChanged:
                // Spec 8.1: another card may hold these names now.
                log_warn("Upload not kept, the card changed: " << dest);
                pushError(ESP_ERROR_UPLOAD, "Upload failed: the card changed", UploadRefusalRules::kNoEarlyReply);
                return false;
            case UploadCleanup::CardStep::NothingOpen:
                s_commitOutcome = {};  // nothing was recorded: nothing was put in place
                break;
        }
        switch (s_commitOutcome.result) {
            case Pairing::UploadContract::Replace::Replaced:
                pathname = dest;
                return true;
            case Pairing::UploadContract::Replace::RefusedBusy:
                s_upload_busy = true;  // the handler replies 409; the part file was removed as any failed upload's
                log_info("Upload not kept: " << dest << " is pinned for a job or reservations full");
                pushError(ESP_ERROR_UPLOAD, kFlashBusy, UploadRefusalRules::kNoEarlyReply);
                return false;
            case Pairing::UploadContract::Replace::Failed:
                break;
        }
        log_error("Upload not kept: could not replace " << dest << (s_commitOutcome.destRemoved ? "; the old file was removed" : "; it is unchanged"));
        pushError(ESP_ERROR_FILE_CLOSE, "Upload failed: could not replace the file", UploadRefusalRules::kNoEarlyReply);
        return false;
    }

    // Spec 2.8: every end of an upload, in order: close, the one guarded
    // step, the bookkeeping that must stay outside the media lock, the write
    // scope's end, the record cleared. The claim is left to the caller.
    void Web_Server::endUpload(UploadEnd how, bool holdScope) noexcept {
        try {
            // Runs last, on the way out of a throw too: a leaked write scope
            // would hold its reservation and its path for good.
            struct Finish {
                bool holdScope;
                ~Finish() {
                    if (!holdScope) {
                        s_upload_write_scope.reset();  // invalidate the path, then release its reservation
                    }  // a v2 Keep: held until handleFiles publishes the cache entry (endUploadScope)
                    s_uploadOpen.active = false;
                }
            } finish { how == UploadEnd::Keep && holdScope };

            // 1. Close.
            if (_uploadFile) {
                delete _uploadFile;  // closes the file
                _uploadFile = nullptr;
            }

            // 2. The guarded step: for SD, only the generation comparison and
            // fn run under MediaLock. No logging, rehash or menu work inside.
            bool                    ok   = false;
            UploadCleanup::CardStep step = UploadCleanup::CardStep::NothingOpen;
            if (how == UploadEnd::Remove) {
                step = UploadCleanup::withCardUnchanged(
                    s_uploadOpen,
                    MediaLock::mutex(),
                    MediaGen::current,
                    [](const char* path) {
                        // Spec 2.8: allocates nothing, so it also runs inside
                        // the out-of-memory unwind. The record holds the full
                        // VFS path ("/sd/...", "/littlefs/..."), the one the
                        // write scope was taken on: the scope, still held
                        // here, covers it by construction, and Finish
                        // invalidates and releases it afterwards.
                        return ::remove(path) == 0;
                    },
                    ok);
            } else if (how == UploadEnd::Commit) {
                s_commitStep     = UploadCleanup::CardStep::NothingOpen;
                s_commitOutcome  = {};
                s_commitPartLeft = false;
                // The part file's own reservation ends here (invalidate,
                // release): fsmut::rename reserves both names itself, and a
                // held reservation of the same name would refuse it. The
                // claim stays held, so no job can be admitted in between.
                s_upload_write_scope.reset();
                using Pairing::UploadContract::Step;
                try {
                    step = UploadCleanup::withCardUnchanged(
                        s_uploadOpen,
                        MediaLock::mutex(),
                        MediaGen::current,
                        [](const char* part) {
                            s_commitOutcome = Pairing::UploadContract::replacePart(
                                part,
                                s_contract.sig.dest,
                                [](const std::string& from, const std::string& to) {
                                    std::error_code e;
                                    fsmut::rename(std::filesystem::path(from), std::filesystem::path(to), e);
                                    if (!e) {
                                        return Step::Ok;
                                    }
                                    if (fsmut::refused(e)) {
                                        return Step::Busy;
                                    }
                                    // FAT refuses to rename over a file with FR_EXIST -> EEXIST.
                                    return e == std::errc::file_exists ? Step::Exists : Step::Failed;
                                },
                                [](const std::string& p) {
                                    std::error_code e;
                                    fsmut::remove(std::filesystem::path(p), e);
                                    return !e ? Step::Ok : fsmut::refused(e) ? Step::Busy : Step::Failed;
                                });
                            if (s_commitOutcome.result != Pairing::UploadContract::Replace::Replaced) {
                                // A failed upload's part file goes, in the same step.
                                std::error_code e;
                                fsmut::remove(std::filesystem::path(part), e);
                                s_commitPartLeft = static_cast<bool>(e);  // logged after the lock
                            }
                            return s_commitOutcome.result == Pairing::UploadContract::Replace::Replaced;
                        },
                        ok);
                } catch (...) {
                    // F7: an allocation in the commit (its paths and strings)
                    // failed, maybe before the rename or the part's removal.
                    // The record is still active here (Finish clears it on the
                    // way out), so the part file goes with the same
                    // generation-checked, allocation-free removal as any
                    // failed upload. After a rename that already ran, the part
                    // name holds nothing and the removal finds nothing. The
                    // upload is reported failed; the literal allocates nothing.
                    s_commitOutcome = {};
                    bool removed    = false;
                    step            = UploadCleanup::withCardUnchanged(
                        s_uploadOpen, MediaLock::mutex(), MediaGen::current, [](const char* part) { return ::remove(part) == 0; }, removed);
                    send_line(allChannels, "[MSG:WARN: Upload not kept: out of memory during the commit]", true);
                }
                s_commitStep = step;
            }

            // 3. After the lock.
            if (step == UploadCleanup::CardStep::SkippedCardChanged) {
                log_warn("Upload cleanup skipped, the card changed: " << s_uploadOpen.path);
            } else if (step == UploadCleanup::CardStep::Ran && how == UploadEnd::Remove) {
                if (!ok) {
                    log_warn("Upload cleanup failed, could not remove " << s_uploadOpen.path);
                }
                HashFS::rehash_file(std::filesystem::path(s_uploadOpen.path));
                if (s_upload_replaces_existing) {
                    sd_files_removed(s_uploadOpen.path, false);  // a failed overwrite unlists the original 
                }
            } else if (step == UploadCleanup::CardStep::Ran && how == UploadEnd::Commit) {
                HashFS::rehash_file(std::filesystem::path(s_uploadOpen.path));
                HashFS::rehash_file(std::filesystem::path(s_contract.sig.dest));
                if (s_commitPartLeft) {
                    log_warn("Upload cleanup failed, could not remove " << s_uploadOpen.path);
                }
                if (s_commitOutcome.result == Pairing::UploadContract::Replace::Failed && s_commitOutcome.destRemoved) {
                    sd_files_removed(s_contract.sig.dest.c_str(), false);  // the name holds nothing now: unlist it 
                }
            }
        } catch (...) {
            // Out of memory in the bookkeeping (the removal itself allocates
            // nothing): reported with a literal, which send_line queues
            // without copying.
            send_line(allChannels, "[MSG:WARN: Upload cleanup interrupted: out of memory]", true);
        }
    }

    bool Web_Server::uploadRefusedBusy() {
        return s_upload_busy;
    }

    void Web_Server::uploadStop() {
        releaseUploadLinkGuard();  //  restore normal disconnect detection
        _upload_status = UploadStatus::FAILED;
        if (config && config->_oled) {
            config->_oled->clearBusy(BusyReason::FileUpload);
        }
        log_info("Upload cancelled");
        endUpload(UploadEnd::Remove);  // closes and removes the partial file; the claim ends with the request (sweep)
    }
    void Web_Server::uploadCheck() {
        if (_upload_status == UploadStatus::FAILED) {
            //  Belt and braces: a rejected/aborted upload can reach FAILED without
            // passing through uploadStop(), which would otherwise leave the widened
            // beacon-inactivity window in force indefinitely. Releasing is idempotent.
            releaseUploadLinkGuard();
            if (UploadRefusalRules::dropConnectionOnUploadFailure(uploadRefusedWithReply())) {
                cancelUpload();  // a busy or low-memory refusal reads the body to the end, so the handler sends the 409 or 503
            }
            endUpload(UploadEnd::Remove);  // closes and removes the partial file, if one is open
            // Clear busy screen on upload failure — without this,
            // FileUpload busy state is stuck permanently (no idle timeout).
            if (config && config->_oled) {
                config->_oled->clearBusy(BusyReason::FileUpload);
            }
            // The claim ends with the request (sweepAfterRequest), so a later
            // file part and the handler's reply are not refused as busy.
        }
    }

    void Web_Server::handle() {
        static uint32_t start_time = millis();
        if (WiFi.getMode() == WIFI_AP) {
            dnsServer.processNextRequest();
        }
        if (_webserver) {
            Pairing::resetRequest();  // handleClient parses and handles at most one request
            resetUploadContract();    // so is the v1 upload contract's state
            try {
                _webserver->handleClient();
            } catch (const std::bad_alloc&) {
                recoverFromOutOfMemory();
            } catch (...) {
                recoverFromRequestFault();  // e.g. a filesystem error (final fix wave A1): drop the request, not the task
            }
            try {
                sweepAfterRequest();
            } catch (...) {}  // whatever is left is retried on the next call
        }
        // The socket loop and the ping get the same allocation catch as the
        // HTTP request (finding 9). A connect contains its own failure
        // (WSChannels::handleEvent rolls back an open that could not register);
        // this is the backstop for anything else on this task, so one failed
        // allocation drops that event rather than abort the board.
        try {
            if (_socket_server && _setupdone) {
                _socket_server->loop();
            }
            if ((millis() - start_time) > 10000 && _socket_server) {
                start_time = millis();
                WSChannels::sendPing();
            }
        } catch (...) {}
    }

    // An allocation failed somewhere under handleClient (, R1a): in the
    // core's request parser, a handler, or our upload code. Before, nothing
    // caught std::bad_alloc on this task and the board aborted. Drop the
    // request and put everything it held back, without allocating:
    //   - no v2 error capture left pointing at ApiV2 (ScopedSlot normally
    //     does this; belt and braces);
    //   - an open upload file is closed and removed (uploadStop), or at least
    //     closed if uploadStop itself runs out of memory;
    //   - the OLED's upload-busy flag is cleared;
    //   - the v2 upload state is reset, so the next request starts clean;
    //   - the connection is shut down, so the client sees a reset at once
    //     and stops sending. WiFiClient::stop() on the copy client() returns
    //     would only drop that copy's reference to the socket. The core then
    //     finds the client gone (or quiet past HTTP_MAX_DATA_WAIT) on a later
    //     call and frees the client, its receive buffer and the HTTPUpload.
    // The warning is a string literal, which send_line queues without copying.
    // The count is reported by $Heap (http_oom).
    void Web_Server::recoverFromOutOfMemory() {
        ++g_http_oom;
        dropRequest("[MSG:WARN: HTTP request dropped: out of memory]");
    }

    // Any other exception out of handleClient (final fix wave A1), such as a
    // filesystem error from a card removed mid-request: the same cleanup, so
    // it ends this request rather than the Wi-Fi task.
    void Web_Server::recoverFromRequestFault() {
        dropRequest("[MSG:WARN: HTTP request dropped: internal error]");
    }

    void Web_Server::dropRequest(const char* warning) {
        _v2ErrorSink = nullptr;
        switch (UploadCleanup::openFileAction(_uploadFile != nullptr)) {
            case UploadCleanup::OpenFile::None:
                break;
            case UploadCleanup::OpenFile::StopNow:  // closed and removed at once, SD or LocalFS (spec 2.8)
                try {
                    uploadStop();
                } catch (...) {}
                break;
        }
        // Whatever uploadStop could not finish (it can run out of memory
        // before its own endUpload), and a file closed but not yet ended:
        // closed and removed now. endUpload allocates nothing it cannot lose.
        endUpload(UploadEnd::Remove);
        // The OLED's upload-busy flag is cleared whether or not a file was
        // open: uploadEnd() nulls _uploadFile before the work that can run
        // out of memory and clears the flag only at its end, so a throw in
        // between would leave the busy screen up. Flag-only; no allocation.
        if (config && config->_oled) {
            config->_oled->clearBusy(BusyReason::FileUpload);
        }
        s_upload_replaces_existing = false;
        releaseUploadLinkGuard();
        ApiV2::abandonUpload();  // the v2 upload's state and write scope
        finishUploadRequest();   // spec 2.8: after the file was closed and removed above
        _upload_status = UploadStatus::NONE;
        if (_webserver) {
            int fd = _webserver->client().fd();
            if (fd >= 0) {
                shutdown(fd, SHUT_RDWR);
            }
        }
        send_line(allChannels, warning, true);
    }

    // Once handleClient() has returned no upload is in flight (UploadCleanupRules.h):
    // clean up after a request the core dropped without UPLOAD_FILE_ABORTED and
    // without running its handler ( F4), then end the request's claim.
    // Cheap when there is nothing to do: a few flag reads.
    void Web_Server::sweepAfterRequest() {
        // Spec 2.3: the request's handler and cleanup have finished. Set done
        // on every way out, a throw included, so no claim reaches the next
        // request.
        struct ReleaseAtEnd {
            ~ReleaseAtEnd() { finishUploadRequest(); }
        } releaseAtEnd;
        const UploadCleanup::AfterRequest a =
            UploadCleanup::afterRequest(ApiV2::uploadStarted(), _uploadFile != nullptr, uploadRefusedWithReply());
        switch (a.file) {
            case UploadCleanup::OpenFile::None:
                break;
            case UploadCleanup::OpenFile::StopNow:
                send_line(allChannels, "[MSG:WARN: Upload dropped by the server: partial file removed]", true);
                uploadStop();  // closes and removes the file, releases the link guard, clears the busy screen
                break;
        }
        if (a.resetV2) {
            ApiV2::abandonUpload();  // the v2 upload's state and write scope, after the file switch above
        }
        // No upload is in flight once handleClient() has returned, and any
        // open file was ended above: a write scope or an open record still
        // held here belongs to a request that ended without its cleanup.
        endUpload(UploadEnd::Remove);
        if (a.clearStatus) {
            _upload_status = UploadStatus::NONE;
            s_upload_replaces_existing = false;
        }
        if (a.clearRefusal) {
            s_upload_busy       = false;
            s_upload_low_memory = false;
            resetUploadContract();
        }
    }

    void Web_Server::handle_Websocket_Event(uint8_t num, uint8_t type, uint8_t* payload, size_t length) {
        WSChannels::handleEvent(_socket_server, num, type, payload, length);
    }

    //check authentification
    AuthenticationLevel Web_Server::is_authenticated() {
#    ifdef ENABLE_AUTHENTICATION
        if (_webserver->hasHeader("Cookie")) {
            std::string cookie(_webserver->header("Cookie").c_str());
            size_t      pos = cookie.find("ESPSESSIONID=");
            if (pos != std::string::npos) {
                size_t      pos2      = cookie.find(";", pos);
                std::string sessionID = cookie.substr(pos + strlen("ESPSESSIONID="), pos2);
                IPAddress   ip        = _webserver->client().remoteIP();
                //check if cookie can be reset and clean table in same time
                return ResetAuthIP(ip, sessionID.c_str());
            }
        }
        return AuthenticationLevel::LEVEL_GUEST;
#    else
        return AuthenticationLevel::LEVEL_ADMIN;
#    endif
    }

#    ifdef ENABLE_AUTHENTICATION

    //add the information in the linked list if possible
    bool Web_Server::AddAuthIP(AuthenticationIP* item) {
        if (_nb_ip > MAX_AUTH_IP) {
            return false;
        }
        item->_next = _head;
        _head       = item;
        _nb_ip++;
        return true;
    }

    //Session ID based on IP and time using 16 char
    char* Web_Server::create_session_ID() {
        static char sessionID[17];
        //reset SESSIONID
        for (int i = 0; i < 17; i++) {
            sessionID[i] = '\0';
        }
        //get time
        uint32_t now = millis();
        //get remote IP
        IPAddress remoteIP = _webserver->client().remoteIP();
        //generate SESSIONID
        if (0 > sprintf(sessionID,
                        "%02X%02X%02X%02X%02X%02X%02X%02X",
                        remoteIP[0],
                        remoteIP[1],
                        remoteIP[2],
                        remoteIP[3],
                        (uint8_t)((now >> 0) & 0xff),
                        (uint8_t)((now >> 8) & 0xff),
                        (uint8_t)((now >> 16) & 0xff),
                        (uint8_t)((now >> 24) & 0xff))) {
            strcpy(sessionID, "NONE");
        }
        return sessionID;
    }

    bool Web_Server::ClearAuthIP(IPAddress ip, const char* sessionID) {
        AuthenticationIP* current  = _head;
        AuthenticationIP* previous = NULL;
        bool              done     = false;
        while (current) {
            if ((ip == current->ip) && (strcmp(sessionID, current->sessionID) == 0)) {
                //remove
                done = true;
                if (current == _head) {
                    _head = current->_next;
                    _nb_ip--;
                    delete current;
                    current = _head;
                } else {
                    previous->_next = current->_next;
                    _nb_ip--;
                    delete current;
                    current = previous->_next;
                }
            } else {
                previous = current;
                current  = current->_next;
            }
        }
        return done;
    }

    //Get info
    AuthenticationIP* Web_Server::GetAuth(IPAddress ip, const char* sessionID) {
        AuthenticationIP* current = _head;
        //AuthenticationIP * previous = NULL;
        while (current) {
            if (ip == current->ip) {
                if (strcmp(sessionID, current->sessionID) == 0) {
                    //found
                    return current;
                }
            }
            //previous = current;
            current = current->_next;
        }
        return NULL;
    }

    //Review all IP to reset timers
    AuthenticationLevel Web_Server::ResetAuthIP(IPAddress ip, const char* sessionID) {
        AuthenticationIP* current  = _head;
        AuthenticationIP* previous = NULL;
        while (current) {
            if ((millis() - current->last_time) > 360000) {
                //remove
                if (current == _head) {
                    _head = current->_next;
                    _nb_ip--;
                    delete current;
                    current = _head;
                } else {
                    previous->_next = current->_next;
                    _nb_ip--;
                    delete current;
                    current = previous->_next;
                }
            } else {
                if (ip == current->ip && strcmp(sessionID, current->sessionID) == 0) {
                    //reset time
                    current->last_time = millis();
                    return (AuthenticationLevel)current->level;
                }
                previous = current;
                current  = current->_next;
            }
        }
        return AuthenticationLevel::LEVEL_GUEST;
    }
#    endif
}
#endif
