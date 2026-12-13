// Copyright (c) 2026 Bantam Tools
// Use of this source code is governed by a GPLv3 license (see LICENSE).
#pragma once

// The BTS1 signed-request format: canonical string, HMAC-SHA256, hex helpers,
// constant-time compare and header/token parsing. Pure and host-tested in
// tests/Bts1Test.cpp; no Arduino types.
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace Bts1 {

struct Arg {
    std::string name, value;
};

// RFC 3986 unreserved characters kept; every other byte as %XX (uppercase).
std::string percentEncode(const std::string& in);

// Sorted by name then value (bytes), "name=value" joined by '&', both parts
// percent-encoded. Returns false when a name repeats. No arguments -> "".
bool canonicalQuery(const std::vector<Arg>& args, std::string& out);

// Nine lines joined by '\n', no trailing newline.
std::string canonicalRequest(const std::string& method,
                             const std::string& path,
                             const std::string& query,
                             const std::string& bodyHashHex,
                             const std::string& kid,
                             const std::string& bootId,
                             const std::string& clientId,
                             uint64_t           ctr);

// Five lines: BTS1-ws-open, kid, boot_id, client_id, counter.
std::string wsOpenMessage(const std::string& kid, const std::string& bootId, const std::string& clientId, uint64_t ctr);

void hmacSha256(const uint8_t* key, size_t keyLen, const uint8_t* msg, size_t msgLen, uint8_t out[32]);

std::string toHex(const uint8_t* data, size_t len);  // lowercase
// Accepts exactly outLen*2 hex digits (either case).
bool fromHex(const std::string& hex, uint8_t* out, size_t outLen);

bool equalConstantTime(const uint8_t* a, const uint8_t* b, size_t len);

struct Header {
    std::string id;
    uint64_t    ctr = 0;
    std::string macHex;
};

// "BTS1 id=<16 lowercase hex>, ctr=<decimal uint64>, mac=<64 lowercase hex>"
bool parseHeader(const std::string& value, Header& out);
// "<16 hex id>.<decimal ctr>.<64 hex mac>"
bool parseWsToken(const std::string& value, Header& out);

}  // namespace Bts1
