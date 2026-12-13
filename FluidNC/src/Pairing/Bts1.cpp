// Copyright (c) 2026 Bantam Tools
// Use of this source code is governed by a GPLv3 license (see LICENSE).
#include "Bts1.h"

#include "../SHA256Hex.h"

#include <algorithm>
#include <cstring>

namespace Bts1 {

namespace {
    const char* const HEXDIGITS = "0123456789abcdef";

    // A wipe the compiler cannot drop. Local rather than
    // PairCrypto::secureZero: PairCrypto depends on Bts1, and Bts1 stays
    // free of a dependency back on it.
    void wipe(void* p, size_t n) {
        volatile uint8_t* v = (volatile uint8_t*)p;
        while (n-- != 0) {
            *v++ = 0;
        }
    }

    bool isLowerHex(const std::string& s, size_t len) {
        if (s.size() != len) {
            return false;
        }
        for (char c : s) {
            if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) {
                return false;
            }
        }
        return true;
    }

    // Decimal uint64: 1-20 digits, no overflow.
    bool parseU64(const std::string& s, uint64_t& out) {
        if (s.empty() || s.size() > 20) {
            return false;
        }
        uint64_t v = 0;
        for (char c : s) {
            if (c < '0' || c > '9') {
                return false;
            }
            uint64_t d = (uint64_t)(c - '0');
            if (v > (UINT64_MAX - d) / 10) {
                return false;
            }
            v = v * 10 + d;
        }
        out = v;
        return true;
    }

    bool validFields(const std::string& id, const std::string& ctr, const std::string& mac, Header& out) {
        uint64_t c;
        if (!isLowerHex(id, 16) || !isLowerHex(mac, 64) || !parseU64(ctr, c)) {
            return false;
        }
        out.id     = id;
        out.ctr    = c;
        out.macHex = mac;
        return true;
    }
}

std::string percentEncode(const std::string& in) {
    std::string out;
    for (unsigned char c : in) {
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '.' || c == '_' || c == '~') {
            out += (char)c;
        } else {
            out += '%';
            out += "0123456789ABCDEF"[c >> 4];
            out += "0123456789ABCDEF"[c & 15];
        }
    }
    return out;
}

bool canonicalQuery(const std::vector<Arg>& args, std::string& out) {
    // Sort pointers, not copies of the arguments.
    std::vector<const Arg*> order;
    order.reserve(args.size());
    for (const Arg& a : args) {
        order.push_back(&a);
    }
    std::sort(order.begin(), order.end(), [](const Arg* a, const Arg* b) {
        int c = a->name.compare(b->name);
        return c != 0 ? c < 0 : a->value.compare(b->value) < 0;
    });
    for (size_t i = 1; i < order.size(); ++i) {
        if (order[i]->name == order[i - 1]->name) {
            return false;
        }
    }
    out.clear();
    for (size_t i = 0; i < order.size(); ++i) {
        if (i) {
            out += '&';
        }
        out += percentEncode(order[i]->name);
        out += '=';
        out += percentEncode(order[i]->value);
    }
    return true;
}

std::string canonicalRequest(const std::string& method,
                             const std::string& path,
                             const std::string& query,
                             const std::string& bodyHashHex,
                             const std::string& kid,
                             const std::string& bootId,
                             const std::string& clientId,
                             uint64_t           ctr) {
    std::string m = method;
    for (char& c : m) {
        if (c >= 'a' && c <= 'z') {
            c = (char)(c - 'a' + 'A');
        }
    }
    return "BTS1\n" + m + "\n" + path + "\n" + query + "\n" + bodyHashHex + "\n" + kid + "\n" + bootId + "\n" + clientId + "\n" +
           std::to_string(ctr);
}

std::string wsOpenMessage(const std::string& kid, const std::string& bootId, const std::string& clientId, uint64_t ctr) {
    return "BTS1-ws-open\n" + kid + "\n" + bootId + "\n" + clientId + "\n" + std::to_string(ctr);
}

void hmacSha256(const uint8_t* key, size_t keyLen, const uint8_t* msg, size_t msgLen, uint8_t out[32]) {
    uint8_t k[64];
    std::memset(k, 0, sizeof(k));
    if (keyLen > sizeof(k)) {
        Sha256Ctx h;
        sha256_init(h);
        sha256_update(h, key, keyLen);
        sha256_final(h, k);
        wipe(&h, sizeof(h));
    } else if (keyLen) {
        std::memcpy(k, key, keyLen);
    }
    uint8_t ipad[64], opad[64];
    for (size_t i = 0; i < 64; ++i) {
        ipad[i] = k[i] ^ 0x36;
        opad[i] = k[i] ^ 0x5c;
    }
    uint8_t  inner[32];
    Sha256Ctx c;
    sha256_init(c);
    sha256_update(c, ipad, 64);
    if (msgLen) {
        sha256_update(c, msg, msgLen);
    }
    sha256_final(c, inner);
    sha256_init(c);
    sha256_update(c, opad, 64);
    sha256_update(c, inner, 32);
    sha256_final(c, out);
    // Everything here is derived from the key: wipe it before return.
    wipe(k, sizeof(k));
    wipe(ipad, sizeof(ipad));
    wipe(opad, sizeof(opad));
    wipe(inner, sizeof(inner));
    wipe(&c, sizeof(c));
}

std::string toHex(const uint8_t* data, size_t len) {
    std::string s;
    s.reserve(len * 2);
    for (size_t i = 0; i < len; ++i) {
        s += HEXDIGITS[data[i] >> 4];
        s += HEXDIGITS[data[i] & 15];
    }
    return s;
}

bool fromHex(const std::string& hex, uint8_t* out, size_t outLen) {
    if (hex.size() != outLen * 2) {
        return false;
    }
    auto nib = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    };
    for (size_t i = 0; i < outLen; ++i) {
        int hi = nib(hex[2 * i]), lo = nib(hex[2 * i + 1]);
        if (hi < 0 || lo < 0) {
            return false;
        }
        out[i] = (uint8_t)(hi << 4 | lo);
    }
    return true;
}

bool equalConstantTime(const uint8_t* a, const uint8_t* b, size_t len) {
    uint8_t diff = 0;
    for (size_t i = 0; i < len; ++i) {
        diff |= (uint8_t)(a[i] ^ b[i]);
    }
    return diff == 0;
}

bool parseHeader(const std::string& value, Header& out) {
    static const std::string prefix = "BTS1 id=";
    if (value.compare(0, prefix.size(), prefix) != 0) {
        return false;
    }
    size_t p1 = value.find(", ctr=", prefix.size());
    if (p1 == std::string::npos) {
        return false;
    }
    size_t p2 = value.find(", mac=", p1 + 6);
    if (p2 == std::string::npos) {
        return false;
    }
    Header h;
    if (!validFields(value.substr(prefix.size(), p1 - prefix.size()), value.substr(p1 + 6, p2 - p1 - 6), value.substr(p2 + 6), h)) {
        return false;
    }
    out = h;
    return true;
}

bool parseWsToken(const std::string& value, Header& out) {
    size_t p1 = value.find('.');
    if (p1 == std::string::npos) {
        return false;
    }
    size_t p2 = value.find('.', p1 + 1);
    if (p2 == std::string::npos) {
        return false;
    }
    Header h;
    if (!validFields(value.substr(0, p1), value.substr(p1 + 1, p2 - p1 - 1), value.substr(p2 + 1), h)) {
        return false;
    }
    out = h;
    return true;
}

}  // namespace Bts1
