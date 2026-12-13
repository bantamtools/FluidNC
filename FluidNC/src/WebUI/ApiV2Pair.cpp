// Copyright (c) 2026 Bantam Tools
// Use of this source code is governed by a GPLv3 license (see LICENSE).

#include "ApiV2Pair.h"

#ifdef ENABLE_WIFI

#    include "../ApiV2Rules.h"
#    include "../JobRecord.h"
#    include "../Pairing/HttpGate.h"
#    include "../Pairing/HttpRules.h"
#    include "../Pairing/PairRoutes.h"
#    include "../Pairing/PairingService.h"
#    include "../Pairing/RateLimiter.h"
#    include "../Pairing/SecureRandom.h"

#    include <WebServer.h>

#    include <string>
#    include <utility>

// Nothing here logs: request bodies, keys, proofs and tokens never reach a log
// at any level. Every handler runs inside WebServer::handleClient(), called
// only from Web_Server::handle() on the wifi task, one request at a time, so
// the file-static RateLimiter needs no lock.

namespace WebUI {
    namespace ApiV2Pair {

        namespace {
            using namespace Pairing;

            // The device side of PairRoutes::Ports.
            class DevicePorts final : public PairRoutes::Ports {
            public:
                // noexcept and nothing else: GuardedTx's settle span calls it.
                uint64_t nowMs() noexcept override { return Pairing::nowMs(); }
                void     random(uint8_t* p, size_t n) override { fillSecureRandom(p, n); }
                bool     ecdh(const PairCrypto::Key32& clientPub, PairCrypto::Key32& shared) override {
                    return service().deviceShared(clientPub, shared);
                }
                PairCrypto::Key32 devPub() override { return service().devicePublic(); }
                std::string       kid() override { return service().kid(); }
                void              withBook(const std::function<void(FlowBook&)>& fn) override { service().withBook(fn); }
                Tx                addFromFlow(Record&& r, const std::function<Tx(FlowBook&)>& precommit, const std::function<void(FlowBook&, Tx)>& settle) override {
                    // The only write a pairing route makes takes the slot, here and only here
                    // (spec 2.4): start, key, cancel and a finish poll write nothing and never
                    // claim. A claim that is not held still goes to the service, whose guarded
                    // transaction settles Refused (pair_failed not_idle). The claim ends with
                    // this call, before the reply is sent.
                    JobRec::SlotClaim claim(JobRec::instance(), JobRec::SlotWho::of(JobRec::SlotOwner::Request), JobRec::SlotLabel::Pairing);
                    return service().addFromFlow(std::move(r), precommit, settle, claim);
                }
            };

            RateLimiter s_rate;  // wifi task only

            void sendReply(WebServer* s, const PairRoutes::Reply& rep) {
                s->sendHeader("Cache-Control", "no-cache");
                s->setContentLength(rep.body.size());
                s->send(rep.status, "application/json", "");
                if (s->method() != HTTP_HEAD) {
                    s->sendContent(rep.body.data(), rep.body.size());
                }
            }

            void handlePair(PairRoutes::Route route, WebServer* s) {
                // Allows in both modes for these paths (ruling 1); kept so every
                // route calls the gate first.
                if (Gate::Refused == gate(*s, nullptr, nullptr)) {
                    return;
                }
                // PROTOCOL 11.17 steps 1 and 2 first: the CSRF header, then the
                // rate limit, before the body or any other header is read.
                DevicePorts       ports;
                PairRoutes::Reply rep { 0, "" };
                if (!PairRoutes::admit(ApiV2Rules::apiHeaderOk(s->header("X-Bantam-Api").c_str()),
                                       static_cast<uint32_t>(s->client().remoteIP()),
                                       ports,
                                       s_rate,
                                       rep)) {
                    sendReply(s, rep);
                    return;
                }

                const long len = s->clientContentLength();

                PairRoutes::Request req {};
                req.route         = route;
                req.apiHeader     = true;  // admitted above
                req.isPost        = s->method() == HTTP_POST;
                req.contentLength = len;
                req.peer          = static_cast<uint32_t>(s->client().remoteIP());
                req.plainBody     = false;
                req.body          = "";
                req.bodyLen       = 0;
                // The body is touched only within the cap, and only as the
                // gate's plain-body view (HttpRules::BodyKind::Plain, the
                // core's last argument holding the whole body).
                if (len <= 1024) {
                    if (const String* b = plainBody(*s)) {
                        req.plainBody = true;
                        req.body      = b->c_str();
                        req.bodyLen   = b->length();
                    }
                }

                sendReply(s, PairRoutes::route(req, ports));
            }
        }  // namespace

        void registerRoutes(WebServer* server) {
            // The handlers capture a route and the server; the server outlives them.
            server->on("/api/v2/pair/start", HTTP_ANY, [server]() { handlePair(PairRoutes::Route::Start, server); });
            server->on("/api/v2/pair/key", HTTP_ANY, [server]() { handlePair(PairRoutes::Route::Key, server); });
            server->on("/api/v2/pair/finish", HTTP_ANY, [server]() { handlePair(PairRoutes::Route::Finish, server); });
            server->on("/api/v2/pair/cancel", HTTP_ANY, [server]() { handlePair(PairRoutes::Route::Cancel, server); });
            server->on("/api/v2/pair/redeem", HTTP_ANY, [server]() { handlePair(PairRoutes::Route::Redeem, server); });
        }

    }  // namespace ApiV2Pair
}  // namespace WebUI

#endif
