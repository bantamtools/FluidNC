// Copyright (c) 2026 Bantam Tools
// Use of this source code is governed by a GPLv3 license (see LICENSE).
#pragma once

// The pairing v2 wire bodies (client pairing design, sections 4 and 5): a
// strict flat-JSON parser (string values only, valid UTF-8), the request
// decoders and the exact reply encoders. Pure and host-tested in
// tests/PairWireTest.cpp against the shared fixtures. No Arduino types.
#include "PairCrypto.h"
#include "PairStore.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace Pairing {
namespace PairWire {

using PairCrypto::Key32;
using PairCrypto::Nonce16;

constexpr size_t kMaxBody = 1024;

struct Field {
    std::string key, value;
};

// A flat JSON object with string values only: at most 8 members, unique
// non-empty keys, nothing after the object but whitespace, len <= kMaxBody.
// Raw UTF-8 must be valid; escapes are decoded to UTF-8 (a lone surrogate and
// \u0000 are refused). Clears `out` first.
bool parseObject(const char* body, size_t len, std::vector<Field>& out);

const std::string* get(const std::vector<Field>& f, const char* key);

// Exactly 2n characters from [0-9a-f]; fills n bytes.
bool lowerHex(const std::string& s, uint8_t* out, size_t n);

// 1 to 32 bytes of valid UTF-8, no control character (U+0000-U+001F,
// U+007F-U+009F), none of , [ ].
bool validFlowName(const std::string& name);
bool validInstallId(const std::string& id);

struct StartReq {
    std::string clientName, installId;
};
struct KeyReq {
    Nonce16 session;
    Key32   clientPub;
    Nonce16 clientNonce;
};
struct ProofReq {
    Nonce16 session;
    Key32   proof;
};
struct RedeemReq {
    std::array<uint8_t, 4> inviteId;
    Nonce16                session;
    std::string            clientName, installId;
    Key32                  clientPub;
    Nonce16                clientNonce;
    Key32                  mac;
};

bool decodeStart(const char* body, size_t len, StartReq& out);
bool decodeKey(const char* body, size_t len, KeyReq& out);
bool decodeProof(const char* body, size_t len, ProofReq& out);  // finish and cancel
bool decodeRedeem(const char* body, size_t len, RedeemReq& out);

enum class FailReason : uint8_t { None, Full, NotIdle, Storage };
const char* reasonText(FailReason r);
FailReason  failReasonOf(Tx t);

std::string startReply(const Nonce16& session, const Key32& commit);
std::string keyReply(const Key32& devPub, const Nonce16& devNonce);
std::string finishReply(const std::string& clientId, const std::string& kid, const Key32& deviceProof);
std::string redeemReply(const Key32&      devPub,
                        const Nonce16&    devNonce,
                        const std::string& clientId,
                        const std::string& kid,
                        const Key32&      deviceProof);
std::string errorBody(const char* code);
std::string failedBody(FailReason r);
std::string emptyBody();
std::string inviteLine(const std::array<uint8_t, 4>& id, const std::array<uint8_t, 16>& token, const std::string& kid);

}  // namespace PairWire
}  // namespace Pairing
