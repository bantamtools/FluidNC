// Copyright (c) 2026 Bantam Tools
// Use of this source code is governed by a GPLv3 license (see LICENSE).
#include "PairInput.h"

#include "PairCrypto.h"

namespace Pairing {

bool validName(const std::string& name) {
    if (name.size() > 32) {
        return false;
    }
    for (char c : name) {
        if (c == ',' || c == '[' || c == ']' || c == '\r' || c == '\n') {
            return false;
        }
    }
    return true;
}

bool validInstallId(const std::string& id) {
    if (id.empty() || id.size() > 36) {
        return false;
    }
    for (char c : id) {
        bool ok = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-';
        if (!ok) {
            return false;
        }
    }
    return true;
}

bool parseAddArgs(const char* value, std::string& name, std::string& installId) {
    if (value == nullptr) {
        return false;
    }
    std::string v(value);
    size_t      comma = v.rfind(',');
    if (comma == std::string::npos) {
        return false;
    }
    name      = v.substr(0, comma);
    installId = v.substr(comma + 1);
    return validName(name) && validInstallId(installId);
}

AddCheck checkAdd(const char* value, const std::string& kid, std::string& name, std::string& installId) {
    if (!parseAddArgs(value, name, installId)) {
        return AddCheck::Usage;
    }
    return PairCrypto::isKid(kid) ? AddCheck::Ok : AddCheck::KeyNotReady;
}

bool validClientId(const std::string& id) {
    if (id.size() != 16) {
        return false;
    }
    for (char c : id) {
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) {
            return false;
        }
    }
    return true;
}

std::string toHex(const uint8_t* data, size_t len) {
    static const char digits[] = "0123456789abcdef";
    std::string       s;
    s.reserve(len * 2);
    for (size_t i = 0; i < len; ++i) {
        s += digits[data[i] >> 4];
        s += digits[data[i] & 15];
    }
    return s;
}

}  // namespace Pairing
