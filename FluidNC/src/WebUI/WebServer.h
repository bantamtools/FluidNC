// Copyright (c) 2014 Luc Lebosse. All rights reserved.
// Use of this source code is governed by a GPLv3 license that can be found in the LICENSE file.

#pragma once

#include "../Config.h"  // ENABLE_*
#include "../FileStream.h"

#ifdef ENABLE_WIFI

#    include "../Settings.h"
#    include "Authentication.h"  // AuthenticationLevel
#    include "Commands.h"

class WebSocketsServer;
class WebServer;

namespace WebUI {
    static const int DEFAULT_HTTP_STATE                 = 1;
    static const int DEFAULT_HTTP_BLOCKED_DURING_MOTION = 1;
    static const int DEFAULT_HTTP_PORT                  = 80;

    static const int MIN_HTTP_PORT = 1;
    static const int MAX_HTTP_PORT = 65001;

    extern EnumSetting* http_enable;
    extern IntSetting*  http_port;

#    ifdef ENABLE_AUTHENTICATION
    struct AuthenticationIP {
        IPAddress           ip;
        AuthenticationLevel level;
        char                userID[17];
        char                sessionID[17];
        uint32_t            last_time;
        AuthenticationIP*   _next;
    };
#    endif

    //Upload status
    enum class UploadStatus : uint8_t { NONE = 0, FAILED = 1, CANCELLED = 2, SUCCESSFUL = 3, ONGOING = 4 };

    class Web_Server {
    public:
        Web_Server();

        bool begin();
        void end();
        void handle();

        static long     get_client_ID();
        static uint16_t port() { return _port; }
        static size_t   getUploadBytesReceived() { return _uploadBytesReceived; }
        static size_t   getUploadTotalSize() { return _uploadTotalSize; }
        static void     uploadStop();  // Public, but only the web server and ApiV2 call it (on wifi_task)
        // Ends the upload's write scope (PR 4 gate, R1). commit: release the
        // reservation without invalidating the path, for a v2 upload whose cache
        // entry was just inserted under it; otherwise invalidate, then release.
        // A no-op when no scope is held. Allocates nothing, never throws: it runs
        // from ApiV2's resetUpload (destructors and the out-of-memory recovery).
        static void     endUploadScope(bool commit) noexcept;

        // The upload's slot claim (spec 2.8), one HTTP request at a time.
        // claimUpload: at START, a Request/Upload claim; true when held (also
        // when this request's earlier file part already holds it). ApiV2 calls
        // it at its START too. finishUploadRequest: the request is over, the
        // claim is set done (sweepAfterRequest after every handleClient(),
        // dropRequest, Web_Server::end and ApiV2's resetUpload).
        static bool     claimUpload();
        static void     finishUploadRequest() noexcept;
        static bool     uploadHoldsClaim();

        ~Web_Server();

    private:
        friend class ApiV2;                                   // d3 plan decision 7: v2 upload reuses the statics below
        static void (*_v2ErrorSink)(int code, const char* st);  // d3: when set, pushError reports here only (ApiV2.cpp)
        static bool              _setupdone;
        static WebServer*        _webserver;
        static WebSocketsServer* _socket_server;
        static uint16_t          _port;
        static UploadStatus      _upload_status;
        static FileStream*       _uploadFile;
        static size_t            _uploadBytesReceived;
        static size_t            _uploadTotalSize;
        static uint32_t          _uploadGenAtOpen;  // MediaGen::current() when _uploadFile was opened (spec 6.2, 8.1)


        static AuthenticationLevel is_authenticated();
#    ifdef ENABLE_AUTHENTICATION
        static AuthenticationIP*   _head;
        static uint8_t             _nb_ip;
        static bool                AddAuthIP(AuthenticationIP* item);
        static char*               create_session_ID();
        static bool                ClearAuthIP(IPAddress ip, const char* sessionID);
        static AuthenticationIP*   GetAuth(IPAddress ip, const char* sessionID);
        static AuthenticationLevel ResetAuthIP(IPAddress ip, const char* sessionID);
#    endif
#    ifdef ENABLE_SSDP
        static void handle_SSDP();
#    endif
        static void handle_root();
        static void handle_login();
        static void handle_not_found();
        static void _handle_web_command(bool);
        static void handle_web_command() { _handle_web_command(false); }
        static void handle_web_command_silent() { _handle_web_command(true); }
        static void handle_Websocket_Event(uint8_t num, uint8_t type, uint8_t* payload, size_t length);
        static void LocalFSFileupload();
        static void handleFileList();
        static void handle_sdmenu();
        static void handleUpdateRefused();
        static void discardUpload();

        static void pushError(int code, const char* st, int web_error = 500, uint16_t timeout = 1000);  // web_error: an HTTP status, or 0 for none

        static void cancelUpload();
        static void handleFileOps(const char* mountpoint);
        static void handle_direct_SDFileList();
        static void fileUpload(const char* fs);
        static void SDFileUpload();
        static void uploadStart(const char* filename, size_t filesize, const char* fs);
        static void uploadStartOrThrow(const char* filename, size_t filesize, const char* fs);
        static void recoverFromOutOfMemory();
        static void recoverFromRequestFault();
        static void dropRequest(const char* warning);  // warning: a string literal (queued without copying)
        static void sweepAfterRequest();
        // Every end of an upload (spec 2.8). Closes the open file, then runs
        // the one guarded step (UploadCleanup::withCardUnchanged): Keep runs
        // none, Commit puts a signed upload's verified part file in place,
        // Remove removes the file. Then the bookkeeping outside the media
        // lock, the write scope's end (kept on a v2 Keep, for handleFiles'
        // cache entry) and the open record cleared. The claim is not released
        // here. Never throws: it runs inside the out-of-memory unwind.
        // holdScope (Keep only, the v2 success): the write scope stays held.
        enum class UploadEnd : uint8_t { Keep, Commit, Remove };
        static void endUpload(UploadEnd how, bool holdScope = false) noexcept;
        static void uploadWrite(uint8_t* buffer, size_t length);
        static void uploadEnd(size_t filesize);
        // false when closeChecked() failed (spec 8.1). keepScope (the v2 upload):
        // on success the write scope stays held for the cache publication, which
        // ends it with endUploadScope(true); on failure it is released here as before.
        static bool uploadEndChecked(size_t filesize, bool keepScope = false);
        static bool commitUploadPart(std::string& pathname);
        // The last upload start was refused as busy (409): a job holds the card or
        // pins the target file (spec 5.6, 8.3). For ApiV2's busy reply.
        static bool uploadRefusedBusy();
        static void uploadCheck();

        static void sendFSError(Error err);
        static void sendJSON(int code, const char* s);
        static void sendJSON(int code, const std::string& s) { sendJSON(code, s.c_str()); }
        static void flushJsonChunk(std::string& buf, size_t threshold);
        static void sendAuth(const char* status, const char* level, const char* user);
        static void sendAuthFailed();
        static void sendStatus(int code, const char* str);

        static int getPageid();
    };

    extern Web_Server webServer;
}

#endif
