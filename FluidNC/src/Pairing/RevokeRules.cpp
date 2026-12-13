// Copyright (c) 2026 Bantam Tools
// Use of this source code is governed by a GPLv3 license (see LICENSE).
#include "RevokeRules.h"
#include "WsRules.h"

#include <cstdlib>

namespace Pairing {
namespace RevokeRules {

    std::vector<uint8_t> socketsToClose(bool enforcing, const std::vector<Socket>& sockets,
                                        const std::function<bool(const std::string&)>& hasClient) {
        std::vector<uint8_t> out;
        for (const Socket& s : sockets) {
            const bool close = s.clientId.empty() ? enforcing : !hasClient(s.clientId);
            if (close) {
                out.push_back(s.num);
            }
        }
        return out;
    }

    std::optional<uint8_t> fallbackAfterChange(bool enforcing, bool sweepCompleted, std::optional<uint8_t> currentFallback,
                                               const std::vector<Socket>& surviving) {
        if (enforcing || !sweepCompleted || !currentFallback) {
            return std::nullopt;
        }
        for (const Socket& s : surviving) {
            if (s.num == *currentFallback) {
                return s.num;
            }
        }
        return std::nullopt;
    }

    int pageidOf(bool present, const char* data, size_t len, bool enforcing) {
        if (!present) {
            return -1;
        }
        if (!enforcing) {
            return data == nullptr ? 0 : static_cast<int>(atol(data));
        }
        if (data == nullptr || len == 0 || len > 3) {
            return kBadPageid;
        }
        int n = 0;
        for (size_t i = 0; i < len; ++i) {
            const char c = data[i];
            if (c < '0' || c > '9') {
                return kBadPageid;
            }
            n = n * 10 + (c - '0');
        }
        return n <= 255 ? n : kBadPageid;
    }

    Route routeCommand(bool enforcing, int pageid, const std::string& requestClientId, std::optional<uint8_t> fallback,
                       const std::function<const std::string*(uint8_t)>& boundIdOf) {
        if (enforcing) {
            if (pageid < 0 || pageid > 255) {
                return { std::nullopt, fallback };
            }
            const std::string* bound = boundIdOf(uint8_t(pageid));
            if (!bound || !WsRules::boundTo(*bound, requestClientId)) {
                return { std::nullopt, fallback };
            }
            return { uint8_t(pageid), uint8_t(pageid) };
        }
        std::optional<uint8_t> socket;
        if (pageid != -1) {
            if (boundIdOf(uint8_t(pageid))) {
                socket = uint8_t(pageid);
            }
        } else if (fallback && boundIdOf(*fallback)) {
            socket = fallback;
        }
        return { socket, socket };
    }

    bool queuedControlMayRun(uint32_t admittedGen, uint32_t currentGen, bool issuerPresent) {
        return admittedGen == currentGen || issuerPresent;
    }

    bool inputMayRun(bool enforcing, const std::string& boundClientId) {
        return !enforcing || !boundClientId.empty();
    }

}  // namespace RevokeRules
}  // namespace Pairing
