// Copyright (c) 2026 Bantam Tools
// Use of this source code is governed by a GPLv3 license (see LICENSE).

#include "HttpGate.h"

#ifdef ENABLE_WIFI

#    include "HttpRules.h"
#    include "PairingService.h"

#    include <WebServer.h>

#    include <utility>
#    include <vector>

// Where the web server core keeps the arguments (dependencies/arduino-esp32/
// libraries/WebServer/src): the indexed accessors args(), argName(i) and
// arg(i) read _currentArgs only; arg(name) and hasArg(name) search the
// multipart form fields (_postArgs) first. _currentArgs holds:
//   GET, HEAD and other non-body methods: the URL query only (Parsing.cpp:280);
//   a plain (non-form) POST: the URL query, then the body as a last "plain"
//     argument (Parsing.cpp:235-240); a urlencoded POST: the URL query and the
//     body arguments merged, indistinguishable (Parsing.cpp:229-235);
//   a multipart POST: the URL query only while the form is parsed, so at
//     UPLOAD_FILE_START (Parsing.cpp:250, before _parseForm at :251), and the
//     form fields followed by the URL query once it is done (Parsing.cpp:653-671).
// So the gate reads the URL query by index, decides a multipart request at
// UPLOAD_FILE_START, and refuses the bodies it cannot separate or hash.

namespace Pairing {

    namespace {
        struct RequestState {
            bool                        startDecided = false;  // gateUploadStart ran while enforcing
            int                         starts       = 0;      // UPLOAD_FILE_START events seen (file parts)
            HttpRules::GateOutcome      start;
            std::vector<Bts1::Arg>      startArgs;  // the URL query at START
        };
        RequestState s_req;

        const char* methodName(HTTPMethod m) {
            switch (m) {
#    define XX(num, name, string)                                                                                                          \
        case HTTP_##name:                                                                                                                  \
            return #name;
                HTTP_METHOD_MAP(XX)
#    undef XX
                default:
                    return "";
            }
        }

        std::string str(const String& s) { return std::string(s.c_str(), s.length()); }

        std::string trimmedHeader(WebServer& s, const char* name) {
            String v = s.header(name);
            v.trim();
            return str(v);
        }

        // Read-only access to the core's argument array, so the plain body is
        // hashed where the core keeps it: WebServer::arg(i) returns a String
        // copy. A pointer to a protected member may be formed through a
        // derived class and applied to the base; CoreArgs is never constructed.
        struct CoreArgs : WebServer {
            static const String& key(WebServer& s, int i) { return (s.*(&CoreArgs::_currentArgs))[i].key; }
            static const String& value(WebServer& s, int i) { return (s.*(&CoreArgs::_currentArgs))[i].value; }
        };

        // The first n of the core's indexed arguments (all of them by default).
        std::vector<Bts1::Arg> indexedArgs(WebServer& s, int n = -1) {
            if (n < 0 || n > s.args()) {
                n = s.args();
            }
            std::vector<Bts1::Arg> v;
            v.reserve(n);
            for (int i = 0; i < n; ++i) {
                v.push_back({ str(CoreArgs::key(s, i)), str(CoreArgs::value(s, i)) });
            }
            return v;
        }

        HttpRules::GateInput baseInput(WebServer& s) {
            HttpRules::GateInput in;
            in.method = methodName(s.method());
            in.path   = str(s.uri());
            in.auth   = trimmedHeader(s, "Authorization");
            in.hasAuth = !in.auth.empty();
            in.kid    = service().kid();
            in.bootId = service().bootIdHex();
            return in;
        }

        HttpRules::GateOutcome run(const HttpRules::GateInput& in) {
            return HttpRules::decide(in, [](const std::string& id, uint64_t ctr, const HttpRules::MacFn& mac, uint64_t* last) {
                return service().authenticate(id, ctr, mac, last);
            });
        }

        HttpRules::BodyKind bodyKind(WebServer& s, const std::string& method) {
            return HttpRules::classifyBody(method, trimmedHeader(s, "Content-Type"), trimmedHeader(s, "Content-Length"), s.clientContentLength(),
                                           !trimmedHeader(s, "Transfer-Encoding").empty());
        }

        // The core's last argument when it is the plain body: the
        // HttpRules::isPlainBody test, applied to the core's buffer.
        const String* plainTail(WebServer& s, HttpRules::BodyKind kind) {
            const int n = s.args();
            if (kind != HttpRules::BodyKind::Plain || n <= 0 ||
                !HttpRules::isPlainBody(str(CoreArgs::key(s, n - 1)), CoreArgs::value(s, n - 1).length(), s.clientContentLength())) {
                return nullptr;
            }
            return &CoreArgs::value(s, n - 1);
        }

        void sendRefusal(WebServer& s, int status, const std::string& body) {
            s.sendHeader("Cache-Control", "no-cache");
            s.setContentLength(body.size());
            s.send(status, "application/json", "");
            if (s.method() != HTTP_HEAD) {
                s.sendContent(body.data(), body.size());
            }
        }

        Gate finish(WebServer& s, const HttpRules::GateOutcome& o, std::string* outClientId) {
            if (o.allow) {
                if (outClientId != nullptr) {
                    *outClientId = o.clientId;
                }
                return Gate::Allow;
            }
            sendRefusal(s, o.status, o.body);
            return Gate::Refused;
        }
    }  // namespace

    Gate gate(WebServer& s, const char* bodyHashHexOrNull, std::string* outClientId) {
        if (outClientId != nullptr) {
            outClientId->clear();
        }
        // Plan ruling 1: the five pairing routes ignore Authorization and pass
        // in both modes, so a client holding a forgotten credential can pair
        // again. Nothing is parsed and no client id is attributed.
        if (HttpRules::isPairingRoute(str(s.uri()))) {
            return Gate::Allow;
        }
        // Open mode: stage 1 behaviour, nothing parsed.
        if (!service().enforcing()) {
            return Gate::Allow;
        }

        HttpRules::GateInput      in   = baseInput(s);
        const HttpRules::BodyKind kind = bodyKind(s, in.method);
        // A plain body is the core's last argument. It is not copied into
        // in.args; it is hashed in place below, from the view handlers read
        // (plainBody).
        const String* body = plainTail(s, kind);
        in.args            = indexedArgs(s, body != nullptr ? s.args() - 1 : s.args());

        if (kind == HttpRules::BodyKind::Multipart) {
            HttpRules::GateOutcome o;
            if (!s_req.startDecided) {
                // No file part reached START, so the URL query cannot be told
                // from the form fields: nothing to verify against.
                o.status = 400;
                o.body   = HttpRules::badRequestJson();
            } else if (!s_req.start.allow) {
                o = s_req.start;
            } else if (!HttpRules::sameArgs(in.args, s_req.startArgs)) {
                // The core put form fields ahead of the URL query. They were not
                // signed and arg(name) would return them first.
                o.status = 400;
                o.body   = HttpRules::badRequestJson();
            } else {
                o = s_req.start;
            }
            return finish(s, o, outClientId);
        }

        if (s_req.startDecided) {
            // The core parsed a multipart form and ran START, but the headers
            // now classify the body otherwise (duplicate Content-Type headers,
            // say): the body that was hashed is not the body that was signed.
            HttpRules::GateOutcome o;
            o.status = 400;
            o.body   = HttpRules::badRequestJson();
            return finish(s, o, outClientId);
        }
        in.hasBody = kind != HttpRules::BodyKind::None;
        switch (kind) {
            case HttpRules::BodyKind::None:
                in.bodyOk      = true;
                in.bodyHashHex = HttpRules::sha256Hex("");
                break;
            case HttpRules::BodyKind::Plain:
                // HttpRules::splitPlainBody's test, applied to the core's
                // buffer: false leaves the last argument in in.args, as there.
                in.bodyOk = body != nullptr;
                if (in.bodyOk) {
                    in.bodyHashHex = HttpRules::sha256Hex(reinterpret_cast<const uint8_t*>(body->c_str()), body->length());
                }
                break;
            default:
                in.bodyOk = false;
                break;
        }
        if (bodyHashHexOrNull != nullptr && in.bodyOk) {
            in.bodyHashHex = bodyHashHexOrNull;
        }
        return finish(s, run(in), outClientId);
    }

    const String* plainBody(WebServer& s) { return plainTail(s, bodyKind(s, methodName(s.method()))); }

    bool plainBodyCut(WebServer& s) {
        const int n = s.args();
        return HttpRules::plainBodyCut(bodyKind(s, methodName(s.method())),
                                       n > 0 ? str(CoreArgs::key(s, n - 1)) : std::string(),
                                       n > 0 ? CoreArgs::value(s, n - 1).length() : 0,
                                       s.clientContentLength());
    }

    const String* queryArgRef(WebServer& s, const char* name, int& count) {
        count               = 0;
        const String* first = nullptr;
        for (int i = 0; i < s.args(); ++i) {
            const String& k = CoreArgs::key(s, i);
            if (HttpRules::queryKeyIs(k.c_str(), k.length(), name)) {
                if (count++ == 0) {
                    first = &CoreArgs::value(s, i);
                }
            }
        }
        return first;
    }

    const String* handlerPlain(WebServer& s, String& owned, bool& failed) {
        failed                 = false;
        const bool    enforcing = service().enforcing();
        const String* view      = enforcing ? plainBody(s) : nullptr;
        switch (HttpRules::plainSource(enforcing, view != nullptr, s.hasArg("plain"))) {
            case HttpRules::PlainFrom::View:
                return view;  // borrowed: the bytes the gate hashed
            case HttpRules::PlainFrom::Named:
            {
                // Checked as the temporary (final fix wave A6): a move would
                // turn an invalidated String into a valid empty one.
                String tmp = s.arg("plain");
                if (tmp.c_str() == nullptr) {
                    failed = true;  // the copy could not allocate
                    return nullptr;
                }
                owned = std::move(tmp);
                return &owned;
            }
            default:
                return nullptr;
        }
    }

    Gate gateUploadStart(WebServer& s) {
        ++s_req.starts;
        if (!service().enforcing()) {
            return Gate::Allow;
        }
        if (!s_req.startDecided) {
            HttpRules::GateInput in = baseInput(s);
            in.args                 = indexedArgs(s);  // the URL query only, before the core merges the form
            s_req.startDecided      = true;
            if (bodyKind(s, in.method) != HttpRules::BodyKind::Multipart) {
                // The core parsed a form the headers do not describe as one (a
                // Transfer-Encoding header, a second Content-Type): refused
                // before any file is written, and before the counter is spent.
                s_req.start        = HttpRules::GateOutcome();
                s_req.start.status = 400;
                s_req.start.body   = HttpRules::badRequestJson();
            } else {
                in.hasBody  = true;
                in.bodyOk   = HttpRules::uploadBodyHash(in.args, in.bodyHashHex);
                s_req.start = run(in);
            }
            // Kept for the gate's same-query check; moved, not copied.
            s_req.startArgs = std::move(in.args);
        }
        return s_req.start.allow ? Gate::Allow : Gate::Refused;
    }

    bool uploadRefused() { return s_req.startDecided && !s_req.start.allow; }

    bool uploadSigned() { return s_req.startDecided && s_req.start.allow; }

    int uploadPartIndex() { return s_req.starts > 0 ? s_req.starts - 1 : 0; }

    std::string uploadClientId() { return uploadSigned() ? s_req.start.clientId : std::string(); }

    void resetRequest() {
        s_req.startDecided = false;
        s_req.starts       = 0;
        s_req.start        = HttpRules::GateOutcome();
        s_req.startArgs.clear();
    }

}  // namespace Pairing

#endif
