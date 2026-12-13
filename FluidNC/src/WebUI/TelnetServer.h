// Copyright (c) 2014 Luc Lebosse. All rights reserved.
// Use of this source code is governed by a GPLv3 license that can be found in the LICENSE file.

#pragma once

#include "../Config.h"  // ENABLE_*
#include "../Channel.h"
#include <queue>
#include <mutex>
#include <vector>

#ifdef ENABLE_WIFI

#    include "../Settings.h"

#    include <WiFi.h>

class TelnetClient;

namespace WebUI {
    class TelnetServer {
        // Telnet is off by default. Turn it on over USB with $Telnet/Enable=ON and a restart.
        static const int DEFAULT_TELNET_STATE      = 0;
        static const int DEFAULT_TELNETSERVER_PORT = 23;

        static const int MAX_TELNET_PORT = 65001;
        static const int MIN_TELNET_PORT = 1;

        static const int MAX_TLNT_CLIENTS = 2;

        static const int FLUSHTIMEOUT = 500;

    public:
        TelnetServer();

        bool begin();
        void end();
        void handle();

        uint16_t port() { return _port; }

        std::queue<TelnetClient*> _disconnected;
        // ( Stage-0/M2) guards _disconnected: producers are TelnetClient::read
        // (poller) and TelnetClient::write/closeOnDisconnect (output task, wifi_task
        // after the move); consumer is handle() (poller, soon wifi_task).
        std::mutex _disconnectedMutex;

        ~TelnetServer();

    private:
        void reapDisconnected();

        // Every client accepted and not yet killed, so a switch to enforcing
        // can close the live ones. Touched only by handle() (wifi task).
        std::vector<TelnetClient*> _live;

        bool        _setupdone  = false;
        WiFiServer* _wifiServer = nullptr;
        uint16_t    _port       = 0;
    };

    extern TelnetServer telnetServer;

    // Once at boot after settings load; see TelnetMigration.h.
    void migrateTelnetAtBoot();
}

#endif
