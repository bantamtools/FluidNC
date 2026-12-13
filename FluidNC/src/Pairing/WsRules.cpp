// Copyright (c) 2026 Bantam Tools
// Use of this source code is governed by a GPLv3 license (see LICENSE).

#include "WsRules.h"

#include <array>
#include <cstring>

namespace Pairing {
namespace WsRules {

    namespace {
        const char   kReportPrefix[] = "$Report/Interval=";
        const size_t kReportPrefixLen = sizeof(kReportPrefix) - 1;
        const size_t kMaxFrame        = 32;
        const size_t kMaxDigits       = 6;
        const char   kOpenPrefix[]    = "/?bts1=";
        const size_t kOpenPrefixLen   = sizeof(kOpenPrefix) - 1;
    }  // namespace

    bool acceptFrame(bool isBinary, const uint8_t* data, size_t len) {
        if (isBinary || data == nullptr || len == 0 || len > kMaxFrame) {
            return false;
        }
        if (data[0] == '?') {
            return len == 1 || (len == 2 && data[1] == '\n') || (len == 3 && data[1] == '\r' && data[2] == '\n');
        }
        if (len < kReportPrefixLen || std::memcmp(data, kReportPrefix, kReportPrefixLen) != 0) {
            return false;
        }
        size_t i      = kReportPrefixLen;
        size_t digits = 0;
        while (i < len && data[i] >= '0' && data[i] <= '9') {
            ++i;
            ++digits;
        }
        if (digits == 0 || digits > kMaxDigits) {
            return false;
        }
        if (i < len && data[i] == '\r') {
            ++i;
        }
        return i + 1 == len && data[i] == '\n';
    }

    bool acceptFrameFrom(const std::string& boundId, bool isBinary, const uint8_t* data, size_t len) {
        return !boundId.empty() && acceptFrame(isBinary, data, len);
    }

    bool openModeSendsIds(const std::string& uri) {
        Bts1::Header h;
        return uri == "/" || parseOpenUri(uri, h);
    }

    std::string loggablePath(const std::string& uri) { return uri.substr(0, uri.find('?')); }

    bool parseOpenUri(const std::string& uri, Bts1::Header& out) {
        if (uri.size() <= kOpenPrefixLen || uri.compare(0, kOpenPrefixLen, kOpenPrefix) != 0) {
            return false;
        }
        // parseWsToken accepts only [0-9a-f.] in fixed fields, so a '&', '=',
        // '%', '#' or NUL anywhere in the rest is refused there.
        return Bts1::parseWsToken(uri.substr(kOpenPrefixLen), out);
    }

    OpenOutcome decideOpen(const std::string& uri, const std::string& kid, const std::string& bootId, const HttpRules::AuthFn& auth) {
        OpenOutcome  o;
        Bts1::Header h;
        if (kid.empty() || bootId.empty() || !parseOpenUri(uri, h)) {
            return o;
        }
        uint8_t want[32];
        if (!Bts1::fromHex(h.macHex, want, sizeof(want))) {
            return o;
        }
        const std::string msg = Bts1::wsOpenMessage(kid, bootId, h.id, h.ctr);
        HttpRules::MacFn  mac = [&msg, &want](const std::array<uint8_t, 32>& K) {
            uint8_t got[32];
            Bts1::hmacSha256(K.data(), K.size(), reinterpret_cast<const uint8_t*>(msg.data()), msg.size(), got);
            return Bts1::equalConstantTime(got, want, sizeof(got));
        };
        uint64_t last = 0;
        if (auth(h.id, h.ctr, mac, &last) == Service::Auth::Ok) {
            o.allow    = true;
            o.clientId = h.id;
        }
        return o;
    }

    bool boundTo(const std::string& socketClientId, const std::string& requestClientId) {
        return !socketClientId.empty() && socketClientId == requestClientId;
    }

}  // namespace WsRules
}  // namespace Pairing
