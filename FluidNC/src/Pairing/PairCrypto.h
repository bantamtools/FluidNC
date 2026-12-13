// Copyright (c) 2026 Bantam Tools
// Use of this source code is governed by a GPLv3 license (see LICENSE).
#pragma once

// The pairing v2 byte profile (client pairing design, section 3): the
// length-prefixed transcript, the commit, the SAS, HKDF-SHA256 for K, the
// proofs, the invite mac, kid and the QR string. Pure and host-tested in
// tests/PairCryptoTest.cpp against the shared fixture
// docs/gcode-library/fixtures/pairing-v2.json. No Arduino types. X25519 is
// not here; it runs on the device only (mbedTLS).
#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace Pairing {
namespace PairCrypto {

using Bytes   = std::vector<uint8_t>;
using Key32   = std::array<uint8_t, 32>;
using Nonce16 = std::array<uint8_t, 16>;

// lp(x): a 2-byte big-endian length, then the raw bytes.
// Precondition: n <= 0xFFFF. Host builds assert it; every caller passes a
// length bounded far below that (the largest field is 36 bytes).
void appendLp(Bytes& out, const uint8_t* p, size_t n);
void appendLp(Bytes& out, const std::string& s);

// T = lp("BTS1-pair-v2") || lp(flow) || lp(session) || lp(client_name)
//     || lp(install_id) || lp(client_pub) || lp(client_nonce) || lp(dev_pub) || lp(dev_nonce)
Bytes transcript(const std::string& flow,
                 const Nonce16&     session,
                 const std::string& clientName,
                 const std::string& installId,
                 const Key32&       clientPub,
                 const Nonce16&     clientNonce,
                 const Key32&       devPub,
                 const Nonce16&     devNonce);

// T_client: T with dev_pub and dev_nonce as zero-length fields (00 00 each).
Bytes transcriptClient(const std::string& flow,
                       const Nonce16&     session,
                       const std::string& clientName,
                       const std::string& installId,
                       const Key32&       clientPub,
                       const Nonce16&     clientNonce);

Key32 sha256(const uint8_t* p, size_t n);

// SHA-256(lp("BTS1-commit") || lp(dev_pub) || lp(dev_nonce))
Key32 commit(const Key32& devPub, const Nonce16& devNonce);

// SHA-256(lp("BTS1-sas") || T)
Key32 sasHash(const Bytes& T);
// Big-endian uint32 of sasHash(T)[0:4], mod 1000000, as 6 zero-padded digits.
std::string sas(const Bytes& T);

// RFC 5869 extract-then-expand over HMAC-SHA256. outLen is at most 8160
// (255 blocks); a larger outLen fills out with zeros and derives nothing.
void hkdfSha256(const uint8_t* ikm,
                size_t         ikmLen,
                const uint8_t* salt,
                size_t         saltLen,
                const uint8_t* info,
                size_t         infoLen,
                uint8_t*       out,
                size_t         outLen);

// K = HKDF-SHA256(ikm = shared || extra, salt = SHA-256(T), info = "BTS1-K", L = 32).
// extra is empty for the code flow and the 16 token bytes for an invite.
Key32 deriveK(const Key32& shared, const uint8_t* extra, size_t extraLen, const Bytes& T);

// Constant time over all 32 bytes.
bool isAllZero(const Key32& v);

// HMAC(K, "BTS1-finish-req\n" + session_hex)
Key32 finishProof(const Key32& K, const std::string& sessionHex);
// HMAC(K, "BTS1-cancel\n" + session_hex)
Key32 cancelProof(const Key32& K, const std::string& sessionHex);
// HMAC(K, "BTS1-finish-ok\n" + session_hex + "\n" + client_id + "\n" + kid)
Key32 deviceProof(const Key32& K, const std::string& sessionHex, const std::string& clientId, const std::string& kid);

// HMAC-SHA256(token, T_client)
Key32 inviteMac(const uint8_t token[16], const Bytes& tClient);

// lowercase_hex(SHA-256(dev_pub)[0:8]): 16 characters. Host builds assert
// isKid on the result.
std::string kidOf(const Key32& devPub);
// Exactly 16 lowercase hex characters.
bool isKid(const std::string& s);

// "BTPAIR1:<KID>:<ID>:<TOKEN>", uppercased (66 characters for valid inputs).
std::string formatQr(const std::string& kid, const std::string& inviteIdHex, const std::string& tokenHex);

// Zeroes n bytes through a volatile pointer so the store is not elided.
void secureZero(void* p, size_t n);

}  // namespace PairCrypto
}  // namespace Pairing
