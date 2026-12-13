// Copyright (c) 2026 Bantam Tools
// Use of this source code is governed by a GPLv3 license (see LICENSE).
#pragma once

// The HTTP gate's pure decisions: which unsigned requests are discovery,
// which bytes go in the body-hash slot, and the whole accept/refuse choice
// with authenticate injected. Pure and host-tested in tests/HttpRulesTest.cpp;
// no Arduino types. The device glue (HttpGate.cpp) reads the request from the
// web server core and calls these.
#include "Bts1.h"
#include "PairingService.h"  // Service::Auth (the enum only; nothing here calls the Service)

#include <array>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace Pairing {
namespace HttpRules {

    // Answered without a signature while enforcing (Global Constraints):
    //   GET /;
    //   GET or HEAD /api/v2/info with no body (the handler serves the minimal form);
    //   GET /command with no body whose only arguments are exactly one
    //   commandText whose whole decoded value is [ESP800], plus at most one PAGEID.
    // `method` is uppercase, `path` exactly as the core's uri() returns it,
    // `args` the decoded URL query arguments only.
    bool isUnsignedDiscovery(const std::string& method, const std::string& path, const std::vector<Bts1::Arg>& args, bool hasBody);

    // The five unsigned pairing routes (plan ruling 1): an exact match of the
    // path as uri() returns it (no query, case-sensitive, no trailing path).
    bool isPairingRoute(const std::string& path);

    // What the request body is, mirroring the core's _parseRequest
    // (Parsing.cpp): only POST, PUT, PATCH and DELETE bodies are read.
    //   None        no body: the body hash is that of the empty string.
    //   Plain       a non-form body, stored by the core as a last "plain" argument.
    //   Multipart   a multipart form: the body hash is the sha256 query argument,
    //               decided at UPLOAD_FILE_START.
    //   Unsupported a body that cannot be hashed: a urlencoded form (the core
    //               merges it into the arguments), a chunked body (the core does
    //               not read one) or any body on another method (never read).
    enum class BodyKind { None, Plain, Multipart, Unsupported };
    BodyKind classifyBody(const std::string& method,
                          const std::string& contentType,          // collected header, last one wins as in the core
                          const std::string& contentLengthHeader,  // collected header (used for methods whose body is never read)
                          long               clientContentLength,  // the core's parsed Content-Length (body methods)
                          bool               hasTransferEncoding);

    // For a Plain body: the core appended the body as the last argument,
    // named "plain", truncated at the first NUL. Pops it into `body` and
    // leaves the URL query arguments in `args`. False (args untouched) when
    // the last argument is not a "plain" whose length is the Content-Length.
    bool splitPlainBody(std::vector<Bts1::Arg>& args, long contentLength, std::string& body);

    // The test splitPlainBody applies to the last argument, for a caller that
    // hashes the body where the core keeps it instead of copying it out.
    bool isPlainBody(const std::string& lastName, size_t lastLen, long contentLength);

    // A plain body the core cut short (L1, spec 4.5): it builds its "plain"
    // argument with String(char*), so a body holding a NUL arrives as its
    // prefix. True when the headers classify the body as Plain and the last
    // argument is not a "plain" of the whole Content-Length. The handler
    // refuses such a request instead of running the prefix, in either mode.
    bool plainBodyCut(BodyKind kind, const std::string& lastName, size_t lastLen, long contentLength);

    // Which bytes a handler (/command, the v2 JSON routes) reads as its
    // "plain" body. hasView: the request has a plain body the gate can hash
    // (HttpGate.h, plainBody). hasNamed: the core's hasArg("plain").
    //   Open mode: Named, the core's arg("plain"), as main always read it;
    //     with both a URL "plain" and a body, the URL value wins.
    //   Enforcing: View when there is a body (the bytes the gate hashed; a
    //     URL "plain" beside a body is refused at the gate), otherwise Named
    //     (then a signed URL argument).
    enum class PlainFrom { None, View, Named };
    PlainFrom plainSource(bool enforcing, bool hasView, bool hasNamed);

    // For a multipart upload: the one sha256 query argument, 64 lowercase hex.
    bool uploadBodyHash(const std::vector<Bts1::Arg>& urlArgs, std::string& out);

    // Same names and values in the same order.
    bool sameArgs(const std::vector<Bts1::Arg>& a, const std::vector<Bts1::Arg>& b);

    // A query argument's key is `name` exactly: same length, same bytes. A key holding a NUL
    // (urlDecode of "%00") is never a shorter name. Null key or name: false.
    bool queryKeyIs(const char* key, size_t key_len, const char* name);

    // Lowercase hex SHA-256.
    std::string sha256Hex(const std::string& data);
    std::string sha256Hex(const uint8_t* data, size_t len);

    // Reply bodies (Global Constraints).
    std::string pairRequiredJson(const std::string& kid, const std::string& bootId);
    std::string staleCtrJson(const std::string& kid, const std::string& bootId, uint64_t lastCtr);
    std::string badRequestJson();
    // The unsigned /api/v2/info while enforcing. Members, in order: fw, proto, kid, boot_id, api_enabled,
    // auth, pair_open, mode, pair_flows (no features, spec 8). apiEnabled is Bantam/ApiV2Enable (spec 7.1).
    std::string minimalInfoJson(const std::string& fw, const std::string& kid, const std::string& bootId, bool enforcing, bool pairOpen,
                                bool codeFlow, bool apiEnabled);

    // The whole decision for one request while enforcing.
    struct GateInput {
        std::string            method;  // uppercase
        std::string            path;    // as uri() returns it
        std::vector<Bts1::Arg> args;    // URL query arguments only, decoded
        bool                   hasBody = false;
        bool                   bodyOk  = false;  // bodyHashHex holds the body hash
        std::string            bodyHashHex;
        bool                   hasAuth = false;  // an Authorization header was sent
        std::string            auth;             // its value, trimmed
        std::string            kid, bootId;
    };
    struct GateOutcome {
        bool        allow  = false;
        int         status = 0;   // when refused: 400 or 401
        std::string body;         // when refused: the JSON reply
        std::string clientId;     // when allowed signed; empty for unsigned discovery
    };
    using MacFn  = std::function<bool(const std::array<uint8_t, 32>& K)>;
    using AuthFn = std::function<Service::Auth(const std::string& clientId, uint64_t ctr, const MacFn& mac, uint64_t* lastCtr)>;

    // Order:
    //   1. a repeated argument name, or with a hashable body a URL argument
    //      named "plain" (the core's name for the body): 400 bad_request
    //      (an unhashable body keeps the order below: 401 unsigned, 400 signed);
    //   2. no Authorization header: discovery passes unsigned, anything else 401 pair_required;
    //   3. a malformed header: 400 bad_request;
    //   4. a body that cannot be hashed: 400 bad_request;
    //   5. authenticate (record, MAC in constant time, then the counter):
    //      Ok passes; UnknownClient and BadMac 401 pair_required; StaleCtr
    //      401 stale_ctr with last_ctr.
    // The MAC callback handed to `auth` is pure: HMAC and a constant-time compare.
    GateOutcome decide(const GateInput& in, const AuthFn& auth);

}  // namespace HttpRules
}  // namespace Pairing
