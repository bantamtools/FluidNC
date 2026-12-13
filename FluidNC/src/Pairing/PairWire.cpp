// Copyright (c) 2026 Bantam Tools
// Use of this source code is governed by a GPLv3 license (see LICENSE).
#include "PairWire.h"

#include "Bts1.h"
#include "PairInput.h"

namespace Pairing {
namespace PairWire {

namespace {

void appendUtf8(std::string& s, uint32_t cp) {
    if (cp < 0x80) {
        s += (char)cp;
    } else if (cp < 0x800) {
        s += (char)(0xC0 | (cp >> 6));
        s += (char)(0x80 | (cp & 0x3F));
    } else if (cp < 0x10000) {
        s += (char)(0xE0 | (cp >> 12));
        s += (char)(0x80 | ((cp >> 6) & 0x3F));
        s += (char)(0x80 | (cp & 0x3F));
    } else {
        s += (char)(0xF0 | (cp >> 18));
        s += (char)(0x80 | ((cp >> 12) & 0x3F));
        s += (char)(0x80 | ((cp >> 6) & 0x3F));
        s += (char)(0x80 | (cp & 0x3F));
    }
}

// Decodes one UTF-8 sequence at p (n bytes left). Returns its length, or 0
// when it is invalid (bad lead, truncated, overlong, surrogate, > U+10FFFF).
size_t decodeUtf8(const uint8_t* p, size_t n, uint32_t& cp) {
    uint8_t b = p[0];
    if (b < 0x80) {
        cp = b;
        return 1;
    }
    size_t   need;
    uint32_t min;
    if (b >= 0xC2 && b <= 0xDF) {
        need = 2;
        cp   = b & 0x1F;
        min  = 0x80;
    } else if (b >= 0xE0 && b <= 0xEF) {
        need = 3;
        cp   = b & 0x0F;
        min  = 0x800;
    } else if (b >= 0xF0 && b <= 0xF4) {
        need = 4;
        cp   = b & 0x07;
        min  = 0x10000;
    } else {
        return 0;
    }
    if (n < need) {
        return 0;
    }
    for (size_t i = 1; i < need; ++i) {
        if ((p[i] & 0xC0) != 0x80) {
            return 0;
        }
        cp = (cp << 6) | (p[i] & 0x3F);
    }
    if (cp < min || cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) {
        return 0;
    }
    return need;
}

bool hex4(const char* p, size_t left, uint32_t& v) {
    if (left < 4) {
        return false;
    }
    v = 0;
    for (int i = 0; i < 4; ++i) {
        char c = p[i];
        int  d;
        if (c >= '0' && c <= '9') {
            d = c - '0';
        } else if (c >= 'a' && c <= 'f') {
            d = c - 'a' + 10;
        } else if (c >= 'A' && c <= 'F') {
            d = c - 'A' + 10;
        } else {
            return false;
        }
        v = (v << 4) | (uint32_t)d;
    }
    return true;
}

struct Cursor {
    const char* p;
    size_t      n;
    size_t      i = 0;
    bool        eof() const { return i >= n; }
    void        skipWs() {
        while (i < n && (p[i] == ' ' || p[i] == '\t' || p[i] == '\n' || p[i] == '\r')) {
            ++i;
        }
    }
};

bool parseString(Cursor& c, std::string& out) {
    out.clear();
    if (c.eof() || c.p[c.i] != '"') {
        return false;
    }
    ++c.i;
    while (true) {
        if (c.eof()) {
            return false;
        }
        uint8_t b = (uint8_t)c.p[c.i];
        if (b == '"') {
            ++c.i;
            return true;
        }
        if (b < 0x20) {
            return false;
        }
        if (b != '\\') {
            uint32_t cp;
            size_t   l = decodeUtf8((const uint8_t*)c.p + c.i, c.n - c.i, cp);
            if (l == 0) {
                return false;
            }
            out.append(c.p + c.i, l);
            c.i += l;
            continue;
        }
        ++c.i;
        if (c.eof()) {
            return false;
        }
        char e = c.p[c.i++];
        switch (e) {
            case '"': out += '"'; break;
            case '\\': out += '\\'; break;
            case '/': out += '/'; break;
            case 'b': out += '\b'; break;
            case 'f': out += '\f'; break;
            case 'n': out += '\n'; break;
            case 'r': out += '\r'; break;
            case 't': out += '\t'; break;
            case 'u': {
                uint32_t u;
                if (!hex4(c.p + c.i, c.n - c.i, u)) {
                    return false;
                }
                c.i += 4;
                if (u == 0) {
                    return false;
                }
                if (u >= 0xDC00 && u <= 0xDFFF) {
                    return false;
                }
                if (u >= 0xD800 && u <= 0xDBFF) {
                    uint32_t lo;
                    if (c.n - c.i < 6 || c.p[c.i] != '\\' || c.p[c.i + 1] != 'u' || !hex4(c.p + c.i + 2, c.n - c.i - 2, lo) ||
                        lo < 0xDC00 || lo > 0xDFFF) {
                        return false;
                    }
                    c.i += 6;
                    u = 0x10000 + ((u - 0xD800) << 10) + (lo - 0xDC00);
                }
                appendUtf8(out, u);
                break;
            }
            default: return false;
        }
    }
}

bool nameFlow(const std::vector<Field>& f, const char* key, std::string& out) {
    const std::string* v = get(f, key);
    if (v == nullptr) {
        return false;
    }
    out = *v;
    return true;
}

template <size_t N>
bool hexMember(const std::vector<Field>& f, const char* key, std::array<uint8_t, N>& out) {
    const std::string* v = get(f, key);
    return v != nullptr && lowerHex(*v, out.data(), N);
}

std::string q(const std::string& hex) {
    return "\"" + hex + "\"";
}
std::string hx(const uint8_t* p, size_t n) {
    return Bts1::toHex(p, n);
}

}  // namespace

bool parseObject(const char* body, size_t len, std::vector<Field>& out) {
    out.clear();
    if (body == nullptr || len > kMaxBody) {
        return false;
    }
    Cursor c { body, len };
    c.skipWs();
    if (c.eof() || c.p[c.i] != '{') {
        return false;
    }
    ++c.i;
    c.skipWs();
    if (!c.eof() && c.p[c.i] == '}') {
        ++c.i;
    } else {
        while (true) {
            c.skipWs();
            Field fld;
            if (!parseString(c, fld.key) || fld.key.empty()) {
                out.clear();
                return false;
            }
            c.skipWs();
            if (c.eof() || c.p[c.i] != ':') {
                out.clear();
                return false;
            }
            ++c.i;
            c.skipWs();
            if (!parseString(c, fld.value)) {
                out.clear();
                return false;
            }
            for (const Field& e : out) {
                if (e.key == fld.key) {
                    out.clear();
                    return false;
                }
            }
            if (out.size() >= 8) {
                out.clear();
                return false;
            }
            out.push_back(std::move(fld));
            c.skipWs();
            if (c.eof()) {
                out.clear();
                return false;
            }
            if (c.p[c.i] == ',') {
                ++c.i;
                continue;
            }
            if (c.p[c.i] == '}') {
                ++c.i;
                break;
            }
            out.clear();
            return false;
        }
    }
    c.skipWs();
    if (!c.eof()) {
        out.clear();
        return false;
    }
    return true;
}

const std::string* get(const std::vector<Field>& f, const char* key) {
    for (const Field& e : f) {
        if (e.key == key) {
            return &e.value;
        }
    }
    return nullptr;
}

bool lowerHex(const std::string& s, uint8_t* out, size_t n) {
    if (s.size() != 2 * n) {
        return false;
    }
    for (char c : s) {
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) {
            return false;
        }
    }
    return Bts1::fromHex(s, out, n);
}

bool validFlowName(const std::string& name) {
    if (name.empty() || name.size() > 32) {
        return false;
    }
    const uint8_t* p = (const uint8_t*)name.data();
    size_t         i = 0;
    while (i < name.size()) {
        uint32_t cp;
        size_t   l = decodeUtf8(p + i, name.size() - i, cp);
        if (l == 0 || cp < 0x20 || (cp >= 0x7F && cp <= 0x9F) || cp == ',' || cp == '[' || cp == ']') {
            return false;
        }
        i += l;
    }
    return true;
}

bool validInstallId(const std::string& id) {
    return Pairing::validInstallId(id);
}

bool decodeStart(const char* body, size_t len, StartReq& out) {
    std::vector<Field> f;
    StartReq           r;
    if (!parseObject(body, len, f) || !nameFlow(f, "client_name", r.clientName) || !nameFlow(f, "install_id", r.installId) ||
        !validFlowName(r.clientName) || !validInstallId(r.installId)) {
        return false;
    }
    out = std::move(r);
    return true;
}

bool decodeKey(const char* body, size_t len, KeyReq& out) {
    std::vector<Field> f;
    KeyReq             r;
    if (!parseObject(body, len, f) || !hexMember(f, "session", r.session) || !hexMember(f, "client_pub", r.clientPub) ||
        !hexMember(f, "client_nonce", r.clientNonce)) {
        return false;
    }
    out = r;
    return true;
}

bool decodeProof(const char* body, size_t len, ProofReq& out) {
    std::vector<Field> f;
    ProofReq           r;
    if (!parseObject(body, len, f) || !hexMember(f, "session", r.session) || !hexMember(f, "proof", r.proof)) {
        return false;
    }
    out = r;
    return true;
}

bool decodeRedeem(const char* body, size_t len, RedeemReq& out) {
    std::vector<Field> f;
    RedeemReq          r;
    if (!parseObject(body, len, f) || !hexMember(f, "invite_id", r.inviteId) || !hexMember(f, "session", r.session) ||
        !nameFlow(f, "client_name", r.clientName) || !nameFlow(f, "install_id", r.installId) ||
        !hexMember(f, "client_pub", r.clientPub) || !hexMember(f, "client_nonce", r.clientNonce) || !hexMember(f, "mac", r.mac) ||
        !validFlowName(r.clientName) || !validInstallId(r.installId)) {
        return false;
    }
    out = std::move(r);
    return true;
}

const char* reasonText(FailReason r) {
    switch (r) {
        case FailReason::Full: return "full";
        case FailReason::NotIdle: return "not_idle";
        case FailReason::Storage: return "storage";
        default: return "";
    }
}

FailReason failReasonOf(Tx t) {
    switch (t) {
        case Tx::Full: return FailReason::Full;
        case Tx::Refused: return FailReason::NotIdle;
        case Tx::StorageError: return FailReason::Storage;
        default: return FailReason::None;
    }
}

std::string startReply(const Nonce16& session, const Key32& commit) {
    return "{\"session\":" + q(hx(session.data(), session.size())) + ",\"commit\":" + q(hx(commit.data(), commit.size())) + "}";
}

std::string keyReply(const Key32& devPub, const Nonce16& devNonce) {
    return "{\"dev_pub\":" + q(hx(devPub.data(), devPub.size())) + ",\"dev_nonce\":" + q(hx(devNonce.data(), devNonce.size())) + "}";
}

std::string finishReply(const std::string& clientId, const std::string& kid, const Key32& deviceProof) {
    return "{\"client_id\":" + q(clientId) + ",\"kid\":" + q(kid) + ",\"device_proof\":" + q(hx(deviceProof.data(), deviceProof.size())) +
           "}";
}

std::string redeemReply(const Key32&       devPub,
                        const Nonce16&     devNonce,
                        const std::string& clientId,
                        const std::string& kid,
                        const Key32&       deviceProof) {
    return "{\"dev_pub\":" + q(hx(devPub.data(), devPub.size())) + ",\"dev_nonce\":" + q(hx(devNonce.data(), devNonce.size())) +
           ",\"client_id\":" + q(clientId) + ",\"kid\":" + q(kid) + ",\"device_proof\":" + q(hx(deviceProof.data(), deviceProof.size())) + "}";
}

std::string errorBody(const char* code) {
    return std::string("{\"code\":\"") + code + "\"}";
}

std::string failedBody(FailReason r) {
    return std::string("{\"code\":\"pair_failed\",\"reason\":\"") + reasonText(r) + "\"}";
}

std::string emptyBody() {
    return "{}";
}

std::string inviteLine(const std::array<uint8_t, 4>& id, const std::array<uint8_t, 16>& token, const std::string& kid) {
    return "[INVITE:id=" + hx(id.data(), id.size()) + ",token=" + hx(token.data(), token.size()) + ",kid=" + kid + ",expires=600]";
}

}  // namespace PairWire
}  // namespace Pairing
