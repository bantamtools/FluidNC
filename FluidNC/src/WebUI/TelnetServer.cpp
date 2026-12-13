// Copyright (c) 2014 Luc Lebosse. All rights reserved.
// Use of this source code is governed by a GPLv3 license that can be found in the LICENSE file.
#include <ESPmDNS.h>
#include <new>  // ( Stage 1) std::nothrow for client/channel allocation
#include "../Machine/MachineConfig.h"
#include "TelnetClient.h"
#include "TelnetServer.h"
#include "WebSettings.h"

#ifdef ENABLE_WIFI

namespace WebUI {
    TelnetServer telnetServer  __attribute__((init_priority(107))) ;
}

#    include "WifiServices.h"

#    include "WifiConfig.h"
#    include "../Report.h"  // report_init_message()
#    include "Commands.h"   // COMMANDS
#    include "../Pairing/PairingService.h"
#    include "../TelnetMigration.h"

#    include <algorithm>

#    include <WiFi.h>

namespace WebUI {

    EnumSetting* telnet_enable;
    IntSetting*  telnet_port;

    TelnetServer::TelnetServer() {
        telnet_port = new IntSetting(
            "Telnet Port", WEBSET, WA, "ESP131", "Telnet/Port", DEFAULT_TELNETSERVER_PORT, MIN_TELNET_PORT, MAX_TELNET_PORT, NULL);

        telnet_enable = new EnumSetting("Telnet Enable", WEBSET, WA, "ESP130", "Telnet/Enable", DEFAULT_TELNET_STATE, &onoffOptions, NULL);
        telnet_port->setLocalOnly();
        telnet_enable->setLocalOnly();
    }

    // Upgrade step (see TelnetMigration.h), run once at boot right after the
    // settings load, before the radio starts, whether or not Wi-Fi is on.
    bool telnetHeldOff = false;

    namespace {
        class NvsTelnetStore : public TelnetMigrationStore {
        public:
            FlagRead readFlag() override {
                uint8_t   flag = 0;
                esp_err_t err  = nvs_get_u8(Setting::_handle, kTelnetMigratedKey, &flag);
                if (err == ESP_OK) {
                    if (flag) {
                        return FlagRead::Set;
                    }
                    // The writer stores 1; a stored 0 is not "missing" (final
                    // wave): hold off for this boot and write nothing.
                    log_error("Telnet migration flag holds 0; treated as invalid");
                    return FlagRead::Error;
                }
                if (err == ESP_ERR_NVS_NOT_FOUND) {
                    return FlagRead::Missing;
                }
                log_error("Telnet migration flag read failed " << int(err));
                return FlagRead::Error;
            }
            bool enabled() override { return telnet_enable->get() != 0; }
            bool turnOff() override {
                char off[] = "Off";
                if (telnet_enable->setStringValue(off) != Error::Ok || telnet_enable->get() != 0) {
                    return false;
                }
                // The setter's erase logs and swallows its own failure; read the key back.
                int8_t    v   = 0;
                esp_err_t err = nvs_get_i8(Setting::_handle, "Telnet/Enable", &v);
                return err == ESP_ERR_NVS_NOT_FOUND || (err == ESP_OK && v == 0);
            }
            bool writeFlag() override {
                return nvs_set_u8(Setting::_handle, kTelnetMigratedKey, 1) == ESP_OK && nvs_commit(Setting::_handle) == ESP_OK;
            }
        };
    }

    void migrateTelnetAtBoot() {
        NvsTelnetStore store;
        switch (runTelnetMigration(store, telnetHeldOff)) {
            case TelnetMigrationResult::ReadError:
            case TelnetMigrationResult::PersistFailed:
                log_error("Telnet upgrade migration did not complete; Telnet stays off this boot");
                break;
            default:
                break;
        }
    }

    bool TelnetServer::begin() {
        bool no_error = true;
        end();

        if (telnetHeldOff || !WebUI::telnet_enable->get()) {
            return false;
        }
        // Pairing (spec 4.6): telnet cannot authenticate, so it stays off
        // while the machine enforces, whatever Telnet/Enable says. A later
        // $Pair/AllowOpen does not start it: like a change to Telnet/Enable,
        // it takes effect at the next restart (or Wi-Fi restart), when this
        // runs again.
        if (Pairing::service().enforcing()) {
            log_info("Telnet off: pairing is enforcing");
            return false;
        }
        _port = WebUI::telnet_port->get();

        //create instance
        _wifiServer = new WiFiServer(_port, MAX_TLNT_CLIENTS);
        _wifiServer->setNoDelay(true);
        log_info("Telnet started on port " << _port);
        //start telnet server
        _wifiServer->begin();
        _setupdone = true;

        //add mDNS
        MDNS.addService("telnet", "tcp", _port);

        return no_error;
    }

    void TelnetServer::end() {
        _setupdone = false;
        if (_wifiServer) {
            delete _wifiServer;
            _wifiServer = NULL;
        }

        //remove mDNS
        mdns_service_remove("_telnet", "_tcp");
    }

    // Pops every client queued on _disconnected and kills it. wifi task only.
    void TelnetServer::reapDisconnected() {
        while (true) {
            // ( Stage-0/M2) pop under the lock, then release BEFORE kill() (which
            // takes AllChannels::_mutex) — keeps the order _mutex -> leaf and never
            // holds the leaf lock across heavier work.
            TelnetClient* client = nullptr;
            {
                std::lock_guard<std::mutex> lock(_disconnectedMutex);
                if (_disconnected.empty()) {
                    break;
                }
                client = _disconnected.front();
                _disconnected.pop();
            }
            log_debug("Telnet client disconnected");
            // ( /  SF-2) Route teardown through the kill mechanism
            // instead of deregistration + a raw delete. The raw delete bypassed
            // the deferred-free guards (_broadcastDepth / pendingOut), so a
            // telnet disconnect coinciding with an in-flight broadcast snapshot
            // or a queued output message still referencing this client freed
            // memory still in use -- a UAF / heap corruption that can crash
            // (reboot) under connect/disconnect churn. kill() deregisters and
            // frees it only once no holder still references the pointer.
            _live.erase(std::remove(_live.begin(), _live.end(), client), _live.end());
            allChannels.kill(client);
        }
    }

    void TelnetServer::handle() {
        if (!_setupdone || _wifiServer == NULL) {
            // The server is stopped, but a client can still be live: one whose
            // close lost the race at the enforcing switch (another task won
            // its CAS and queued it after this task's drain), or one left over
            // from a Wi-Fi stop. Keep reaping until every tracked client is
            // gone. While enforcing, queue the rest too (closeNow is
            // idempotent); their input already stops at once (TelnetClient).
            if (!_live.empty()) {
                if (Pairing::service().enforcing()) {
                    for (TelnetClient* c : _live) {
                        c->closeNow();
                    }
                }
                reapDisconnected();
            }
            return;
        }

        // Pairing (spec 4.6): the machine switched to enforcing while telnet
        // ran. Queue every live client for teardown (the loop below kills
        // them), then stop the server so no new client is accepted. It starts
        // again only from begin(), at the next restart, and begin() refuses
        // while enforcing; switching back to open does not restart it here.
        const bool shutDown = Pairing::service().enforcing();
        if (shutDown) {
            for (TelnetClient* c : _live) {
                c->closeNow();
            }
        }

        reapDisconnected();

        if (shutDown) {
            log_info("Telnet stopped: pairing is enforcing");
            end();
            return;
        }

        //check if there are any new clients
        if (_wifiServer->hasClient()) {
            WiFiClient* tcpClient = new (std::nothrow) WiFiClient(_wifiServer->available());
            if (!tcpClient) {
                log_error("Creating telnet client failed");
                return;
            }
            log_debug("Telnet from " << tcpClient->remoteIP());
            // ( Stage 1, M-5) nothrow + null-check: TelnetClient now embeds a
            // 512 B TX ring, so `new` needs a larger contiguous block that can fail
            // at the  heap floor. Degrade gracefully (free the socket, skip)
            // rather than let bad_alloc escape and abort/reboot. The pre-existing
            // code also dereferenced a null tcpClient and never null-checked tnc.
            TelnetClient* tnc = new (std::nothrow) TelnetClient(tcpClient);
            if (!tnc) {
                log_error("Creating telnet channel failed");
                delete tcpClient;
                return;
            }
            // Tracked before it is registered: an untracked client could not
            // be closed when enforcement starts, so at the heap floor it is
            // refused instead (nothing references it yet).
            try {
                _live.push_back(tnc);
            } catch (...) {
                log_error("Tracking telnet client failed");
                delete tnc;
                return;
            }
            allChannels.registration(tnc);
        }
    }
    TelnetServer::~TelnetServer() { end(); }
}

#endif
