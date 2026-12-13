// Copyright (c) 2026 Bantam Tools
// Use of this source code is governed by a GPLv3 license (see LICENSE).
#include "PairCrypto.h"

#include "Bts1.h"
#include "../SHA256Hex.h"

#include <cassert>
#include <cstdio>
#include <cstring>

namespace Pairing {
namespace PairCrypto {

namespace {
const char kTranscriptLabel[] = "BTS1-pair-v2";
const char kCommitLabel[]     = "BTS1-commit";
const char kSasLabel[]        = "BTS1-sas";
const char kHkdfInfo[]        = "BTS1-K";
const char kFinishReq[]       = "BTS1-finish-req\n";
const char kCancel[]          = "BTS1-cancel\n";
const char kFinishOk[]        = "BTS1-finish-ok\n";
const char kQrVersion[]       = "BTPAIR1";

void appendClientFields(Bytes&             out,
                        const std::string& flow,
                        const Nonce16&     session,
                        const std::string& clientName,
                        const std::string& installId,
                        const Key32&       clientPub,
                        const Nonce16&     clientNonce) {
    appendLp(out, kTranscriptLabel);
    appendLp(out, flow);
    appendLp(out, session.data(), session.size());
    appendLp(out, clientName);
    appendLp(out, installId);
    appendLp(out, clientPub.data(), clientPub.size());
    appendLp(out, clientNonce.data(), clientNonce.size());
}

Key32 hmacKey(const Key32& K, const std::string& msg) {
    Key32 out;
    Bts1::hmacSha256(K.data(), K.size(), (const uint8_t*)msg.data(), msg.size(), out.data());
    return out;
}
}  // namespace

void appendLp(Bytes& out, const uint8_t* p, size_t n) {
#ifndef ARDUINO
    assert(n <= 0xFFFF);  // host debug check of the documented precondition
#endif
    out.push_back((uint8_t)((n >> 8) & 0xFF));
    out.push_back((uint8_t)(n & 0xFF));
    if (n != 0) {
        out.insert(out.end(), p, p + n);
    }
}

void appendLp(Bytes& out, const std::string& s) {
    appendLp(out, (const uint8_t*)s.data(), s.size());
}

Bytes transcript(const std::string& flow,
                 const Nonce16&     session,
                 const std::string& clientName,
                 const std::string& installId,
                 const Key32&       clientPub,
                 const Nonce16&     clientNonce,
                 const Key32&       devPub,
                 const Nonce16&     devNonce) {
    Bytes out;
    appendClientFields(out, flow, session, clientName, installId, clientPub, clientNonce);
    appendLp(out, devPub.data(), devPub.size());
    appendLp(out, devNonce.data(), devNonce.size());
    return out;
}

Bytes transcriptClient(const std::string& flow,
                       const Nonce16&     session,
                       const std::string& clientName,
                       const std::string& installId,
                       const Key32&       clientPub,
                       const Nonce16&     clientNonce) {
    Bytes out;
    appendClientFields(out, flow, session, clientName, installId, clientPub, clientNonce);
    appendLp(out, nullptr, 0);  // dev_pub
    appendLp(out, nullptr, 0);  // dev_nonce
    return out;
}

Key32 sha256(const uint8_t* p, size_t n) {
    Sha256Ctx ctx;
    sha256_init(ctx);
    sha256_update(ctx, p, n);
    Key32 out;
    sha256_final(ctx, out.data());
    return out;
}

Key32 commit(const Key32& devPub, const Nonce16& devNonce) {
    Bytes m;
    appendLp(m, kCommitLabel);
    appendLp(m, devPub.data(), devPub.size());
    appendLp(m, devNonce.data(), devNonce.size());
    return sha256(m.data(), m.size());
}

Key32 sasHash(const Bytes& T) {
    Bytes m;
    appendLp(m, kSasLabel);
    m.insert(m.end(), T.begin(), T.end());
    return sha256(m.data(), m.size());
}

std::string sas(const Bytes& T) {
    Key32    h = sasHash(T);
    uint32_t v = ((uint32_t)h[0] << 24) | ((uint32_t)h[1] << 16) | ((uint32_t)h[2] << 8) | (uint32_t)h[3];
    char     buf[8];
    snprintf(buf, sizeof(buf), "%06u", (unsigned)(v % 1000000u));
    return std::string(buf);
}

void hkdfSha256(const uint8_t* ikm,
                size_t         ikmLen,
                const uint8_t* salt,
                size_t         saltLen,
                const uint8_t* info,
                size_t         infoLen,
                uint8_t*       out,
                size_t         outLen) {
    if (outLen > 255 * 32) {
        if (out != nullptr) {
            memset(out, 0, outLen);
        }
        return;
    }
    // Extract: PRK = HMAC(salt, IKM); an absent salt is 32 zero bytes.
    uint8_t zeroSalt[32] = {};
    if (saltLen == 0) {
        salt    = zeroSalt;
        saltLen = sizeof(zeroSalt);
    }
    uint8_t prk[32];
    Bts1::hmacSha256(salt, saltLen, ikm, ikmLen, prk);

    // Expand: T(i) = HMAC(PRK, T(i-1) || info || i).
    // Reserved up front: block holds T(i-1), and a reallocation would leave
    // a copy of it behind unwiped.
    Bytes block;
    block.reserve(32 + infoLen + 1);
    uint8_t t[32];
    size_t  tLen = 0;
    size_t  done = 0;
    for (uint8_t i = 1; done < outLen; ++i) {
        block.clear();
        block.insert(block.end(), t, t + tLen);
        if (infoLen != 0) {
            block.insert(block.end(), info, info + infoLen);
        }
        block.push_back(i);
        Bts1::hmacSha256(prk, sizeof(prk), block.data(), block.size(), t);
        tLen     = sizeof(t);
        size_t n = outLen - done < tLen ? outLen - done : tLen;
        memcpy(out + done, t, n);
        done += n;
    }
    secureZero(prk, sizeof(prk));
    secureZero(t, sizeof(t));
    secureZero(block.data(), block.size());
}

Key32 deriveK(const Key32& shared, const uint8_t* extra, size_t extraLen, const Bytes& T) {
    // Reserve the whole length first, so the shared secret is never left in
    // an unwiped buffer by a reallocation when extra is appended.
    Bytes ikm;
    ikm.reserve(shared.size() + extraLen);
    ikm.insert(ikm.end(), shared.begin(), shared.end());
    if (extraLen != 0) {
        ikm.insert(ikm.end(), extra, extra + extraLen);
    }
    Key32 salt = sha256(T.data(), T.size());
    Key32 K;
    hkdfSha256(ikm.data(), ikm.size(), salt.data(), salt.size(), (const uint8_t*)kHkdfInfo, sizeof(kHkdfInfo) - 1, K.data(), K.size());
    secureZero(ikm.data(), ikm.size());
    return K;
}

bool isAllZero(const Key32& v) {
    uint8_t acc = 0;
    for (uint8_t b : v) {
        acc |= b;
    }
    return acc == 0;
}

Key32 finishProof(const Key32& K, const std::string& sessionHex) {
    return hmacKey(K, std::string(kFinishReq) + sessionHex);
}

Key32 cancelProof(const Key32& K, const std::string& sessionHex) {
    return hmacKey(K, std::string(kCancel) + sessionHex);
}

Key32 deviceProof(const Key32& K, const std::string& sessionHex, const std::string& clientId, const std::string& kid) {
    return hmacKey(K, std::string(kFinishOk) + sessionHex + "\n" + clientId + "\n" + kid);
}

Key32 inviteMac(const uint8_t token[16], const Bytes& tClient) {
    Key32 out;
    Bts1::hmacSha256(token, 16, tClient.data(), tClient.size(), out.data());
    return out;
}

std::string kidOf(const Key32& devPub) {
    Key32       h   = sha256(devPub.data(), devPub.size());
    std::string kid = Bts1::toHex(h.data(), 8);
#ifndef ARDUINO
    assert(isKid(kid));  // a longer kid would overflow what CodeFlow::reserve sized
#endif
    return kid;
}

bool isKid(const std::string& s) {
    if (s.size() != 16) {
        return false;
    }
    for (char c : s) {
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) {
            return false;
        }
    }
    return true;
}

std::string formatQr(const std::string& kid, const std::string& inviteIdHex, const std::string& tokenHex) {
    std::string s = std::string(kQrVersion) + ":" + kid + ":" + inviteIdHex + ":" + tokenHex;
    for (char& c : s) {
        if (c >= 'a' && c <= 'z') {
            c = (char)(c - 'a' + 'A');
        }
    }
    return s;
}

void secureZero(void* p, size_t n) {
    volatile uint8_t* v = (volatile uint8_t*)p;
    while (n-- != 0) {
        *v++ = 0;
    }
}

}  // namespace PairCrypto
}  // namespace Pairing
