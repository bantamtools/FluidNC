// Copyright (c) 2026 Bantam Tools
// Use of this source code is governed by a GPLv3 license (see LICENSE).

#include "HttpRules.h"

#include "../SHA256Hex.h"

#include <cstring>
#include <utility>

namespace Pairing {
namespace HttpRules {

    namespace {
        bool startsWith(const std::string& s, const char* prefix) { return s.compare(0, strlen(prefix), prefix) == 0; }

        bool isBodyMethod(const std::string& m) { return m == "POST" || m == "PUT" || m == "PATCH" || m == "DELETE"; }

        void putJsonString(std::string& o, const std::string& s) {
            o += '"';
            for (unsigned char c : s) {
                if (c == '"' || c == '\\') {
                    o += '\\';
                    o += (char)c;
                } else if (c < 0x20) {
                    static const char hex[] = "0123456789abcdef";
                    o += "\\u00";
                    o += hex[c >> 4];
                    o += hex[c & 0xf];
                } else {
                    o += (char)c;
                }
            }
            o += '"';
        }

        bool hasPlainArg(const std::vector<Bts1::Arg>& args) {
            for (const auto& a : args) {
                if (a.name == "plain") {
                    return true;
                }
            }
            return false;
        }

        GateOutcome refuse(int status, std::string body) {
            GateOutcome o;
            o.status = status;
            o.body   = std::move(body);
            return o;
        }
    }  // namespace

    bool isPairingRoute(const std::string& path) {
        return path == "/api/v2/pair/start" || path == "/api/v2/pair/key" || path == "/api/v2/pair/finish" || path == "/api/v2/pair/cancel" ||
               path == "/api/v2/pair/redeem";
    }

    bool isUnsignedDiscovery(const std::string& method, const std::string& path, const std::vector<Bts1::Arg>& args, bool hasBody) {
        if (path == "/") {
            return method == "GET";
        }
        if (hasBody) {
            return false;
        }
        if (path == "/api/v2/info") {
            return method == "GET" || method == "HEAD";
        }
        if (path == "/command" && method == "GET") {
            int commandText = 0, pageId = 0;
            for (const auto& a : args) {
                if (a.name == "commandText") {
                    if (a.value != "[ESP800]") {
                        return false;
                    }
                    ++commandText;
                } else if (a.name == "PAGEID") {
                    ++pageId;
                } else {
                    return false;
                }
            }
            return commandText == 1 && pageId <= 1;
        }
        return false;
    }

    BodyKind classifyBody(const std::string& method,
                          const std::string& contentType,
                          const std::string& contentLengthHeader,
                          long               clientContentLength,
                          bool               hasTransferEncoding) {
        if (hasTransferEncoding) {
            return BodyKind::Unsupported;
        }
        if (!isBodyMethod(method)) {
            // The core never reads this body. Any declared length but zero is a body.
            bool declared = !contentLengthHeader.empty() && contentLengthHeader.find_first_not_of(" \t0") != std::string::npos;
            return declared ? BodyKind::Unsupported : BodyKind::None;
        }
        // The core's order: text/plain, then urlencoded, then multipart; anything else is a plain body.
        if (startsWith(contentType, "multipart/")) {
            return BodyKind::Multipart;
        }
        if (clientContentLength <= 0) {
            return BodyKind::None;
        }
        if (startsWith(contentType, "application/x-www-form-urlencoded")) {
            return BodyKind::Unsupported;
        }
        return BodyKind::Plain;
    }

    bool splitPlainBody(std::vector<Bts1::Arg>& args, long contentLength, std::string& body) {
        if (args.empty() || contentLength <= 0) {
            return false;
        }
        Bts1::Arg& last = args.back();
        if (!isPlainBody(last.name, last.value.size(), contentLength)) {
            return false;
        }
        body = std::move(last.value);
        args.pop_back();
        return true;
    }

    bool isPlainBody(const std::string& lastName, size_t lastLen, long contentLength) {
        return contentLength > 0 && lastName == "plain" && lastLen == static_cast<size_t>(contentLength);
    }

    bool plainBodyCut(BodyKind kind, const std::string& lastName, size_t lastLen, long contentLength) {
        return kind == BodyKind::Plain && !isPlainBody(lastName, lastLen, contentLength);
    }

    PlainFrom plainSource(bool enforcing, bool hasView, bool hasNamed) {
        if (enforcing && hasView) {
            return PlainFrom::View;
        }
        return hasNamed ? PlainFrom::Named : PlainFrom::None;
    }

    bool uploadBodyHash(const std::vector<Bts1::Arg>& urlArgs, std::string& out) {
        const std::string* found = nullptr;
        for (const auto& a : urlArgs) {
            if (a.name == "sha256") {
                if (found != nullptr) {
                    return false;
                }
                found = &a.value;
            }
        }
        if (found == nullptr || found->size() != 64) {
            return false;
        }
        for (char c : *found) {
            if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) {
                return false;
            }
        }
        out = *found;
        return true;
    }

    bool sameArgs(const std::vector<Bts1::Arg>& a, const std::vector<Bts1::Arg>& b) {
        if (a.size() != b.size()) {
            return false;
        }
        for (size_t i = 0; i < a.size(); ++i) {
            if (a[i].name != b[i].name || a[i].value != b[i].value) {
                return false;
            }
        }
        return true;
    }

    bool queryKeyIs(const char* key, size_t key_len, const char* name) {
        if (key == nullptr || name == nullptr) {
            return false;
        }
        return key_len == strlen(name) && memcmp(key, name, key_len) == 0;
    }

    std::string sha256Hex(const std::string& data) { return sha256Hex(reinterpret_cast<const uint8_t*>(data.data()), data.size()); }

    std::string sha256Hex(const uint8_t* data, size_t len) {
        Sha256Ctx ctx;
        uint8_t   d[32];
        sha256_init(ctx);
        if (len != 0) {
            sha256_update(ctx, data, len);
        }
        sha256_final(ctx, d);
        return Bts1::toHex(d, sizeof(d));
    }

    std::string pairRequiredJson(const std::string& kid, const std::string& bootId) {
        std::string o = "{\"code\":\"pair_required\",\"kid\":";
        putJsonString(o, kid);
        o += ",\"boot_id\":";
        putJsonString(o, bootId);
        o += '}';
        return o;
    }

    std::string staleCtrJson(const std::string& kid, const std::string& bootId, uint64_t lastCtr) {
        std::string o = "{\"code\":\"stale_ctr\",\"kid\":";
        putJsonString(o, kid);
        o += ",\"boot_id\":";
        putJsonString(o, bootId);
        o += ",\"last_ctr\":";
        o += std::to_string(lastCtr);
        o += '}';
        return o;
    }

    std::string badRequestJson() { return "{\"code\":\"bad_request\"}"; }

    std::string minimalInfoJson(const std::string& fw, const std::string& kid, const std::string& bootId, bool enforcing,
                                bool pairOpen, bool codeFlow, bool apiEnabled) {
        std::string o = "{\"fw\":";
        putJsonString(o, fw);
        o += ",\"proto\":[1,2],\"kid\":";
        putJsonString(o, kid);
        o += ",\"boot_id\":";
        putJsonString(o, bootId);
        o += apiEnabled ? ",\"api_enabled\":1" : ",\"api_enabled\":0";
        o += ",\"auth\":\"bts1\",\"pair_open\":";
        o += pairOpen ? "true" : "false";
        o += ",\"mode\":";
        o += enforcing ? "\"enforcing\"" : "\"open\"";
        o += codeFlow ? ",\"pair_flows\":[\"usb\",\"code\",\"invite\"]" : ",\"pair_flows\":[\"usb\",\"invite\"]";
        o += '}';
        return o;
    }

    GateOutcome decide(const GateInput& in, const AuthFn& auth) {
        std::string query;
        if (!Bts1::canonicalQuery(in.args, query)) {
            return refuse(400, badRequestJson());
        }
        if (in.hasBody && in.bodyOk && hasPlainArg(in.args)) {
            // The core stores the body as a last "plain" argument and
            // arg("plain") returns the first: a URL "plain" would be what a
            // handler reads, while the body is what was hashed.
            return refuse(400, badRequestJson());
        }
        if (!in.hasAuth) {
            if (isUnsignedDiscovery(in.method, in.path, in.args, in.hasBody)) {
                GateOutcome o;
                o.allow = true;
                return o;
            }
            return refuse(401, pairRequiredJson(in.kid, in.bootId));
        }
        if (in.kid.empty() || in.bootId.empty()) {
            // No device key or no boot id yet: nothing can be verified against an empty line.
            return refuse(401, pairRequiredJson(in.kid, in.bootId));
        }
        Bts1::Header h;
        uint8_t      want[32];
        if (!Bts1::parseHeader(in.auth, h) || !Bts1::fromHex(h.macHex, want, sizeof(want))) {
            return refuse(400, badRequestJson());
        }
        if (!in.bodyOk) {
            return refuse(400, badRequestJson());
        }
        const std::string canonical = Bts1::canonicalRequest(in.method, in.path, query, in.bodyHashHex, in.kid, in.bootId, h.id, h.ctr);
        MacFn             mac       = [&canonical, &want](const std::array<uint8_t, 32>& K) {
            uint8_t got[32];
            Bts1::hmacSha256(K.data(), K.size(), reinterpret_cast<const uint8_t*>(canonical.data()), canonical.size(), got);
            return Bts1::equalConstantTime(got, want, sizeof(got));
        };
        uint64_t last = 0;
        switch (auth(h.id, h.ctr, mac, &last)) {
            case Service::Auth::Ok: {
                GateOutcome o;
                o.allow    = true;
                o.clientId = h.id;
                return o;
            }
            case Service::Auth::StaleCtr:
                return refuse(401, staleCtrJson(in.kid, in.bootId, last));
            case Service::Auth::UnknownClient:
            case Service::Auth::BadMac:
            default:
                return refuse(401, pairRequiredJson(in.kid, in.bootId));
        }
    }

}  // namespace HttpRules
}  // namespace Pairing
