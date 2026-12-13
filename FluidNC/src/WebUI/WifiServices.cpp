// Copyright (c) 2014 Luc Lebosse. All rights reserved.
// Use of this source code is governed by a GPLv3 license that can be found in the LICENSE file.

#include "WifiServices.h"

#include "../Machine/MachineConfig.h"

#ifndef ENABLE_WIFI
namespace WebUI {
    WiFiServices wifi_services;

    WiFiServices::WiFiServices() {}
    WiFiServices::~WiFiServices() { end(); }

    bool WiFiServices::begin() { return false; }
    void WiFiServices::end() {}
    void WiFiServices::handle() {}
}
#else
#    include "WifiConfig.h"
#    include "WebServer.h"
#    include "TelnetServer.h"
#    include "NotificationsService.h"
#    include "RSSReader.h"
#    include "Commands.h"

#    include <WiFi.h>
#    include "Driver/localfs.h"
#    include <ESPmDNS.h>
#    include "WebSettings.h"

// ( r4) global instrumentation flag (defined in Protocol.cpp)
extern volatile uint8_t g_wifi_svc;

namespace WebUI {
    WiFiServices wifi_services;

    WiFiServices::WiFiServices() {}
    WiFiServices::~WiFiServices() { end(); }

    bool WiFiServices::begin() {
        bool no_error = true;

        if (WiFi.getMode() == WIFI_OFF) {
            return false;
        }

        //no need in AP mode
        if (WiFi.getMode() == WIFI_STA) {
            //start mDns
            const char* h = wifi_hostname->get();
            if (!MDNS.begin(h)) {
                log_info("Cannot start mDNS");
                no_error = false;
            } else {
                log_info("Start mDNS with hostname:http://" << h << ".local/");
            }
        }
        webServer.begin();
        telnetServer.begin();
        log_info("Starting notification and RSS services");
        notificationsService.begin();
        rssReader.begin();

        // Network scanning is deferred to listAPs() (ESP410) so it only
        // runs when the WebUI actually requests a network list.  The old
        // boot-time WiFi.scanNetworks(true) call caused two problems:
        //   - In AP mode it transiently set WIFI_MODE_APSTA 
        //   - In STA mode it triggered an ASSOC_LEAVE disconnect/reconnect
        return no_error;
    }
    void WiFiServices::end() {
        // mdns teardown is intentionally elsewhere — see WiFiConfig::StopWiFi().
        rssReader.end();
        notificationsService.end();
        telnetServer.end();
        webServer.end();
    }

    void WiFiServices::handle() {
        //to avoid mixed mode due to scan network
        if (WiFi.getMode() == WIFI_AP_STA) {
            // In principle it should be sufficient to check for != WIFI_SCAN_RUNNING,
            // but that does not work well.  Doing so makes scans in AP mode unreliable.
            // Sometimes the first try works, but subsequent scans fail.
            if (WiFi.scanComplete() >= 0) {
                WiFi.enableSTA(false);
            }
        }
        // ( r4) mark which service the poller is in, to pin where wifi_config.handle parks.
        ::g_wifi_svc = 1;  // 1 = unused, was OTA (kept so diagnostic dumps stay comparable)
        ::g_wifi_svc = 2;
        webServer.handle();
        ::g_wifi_svc = 3;
        telnetServer.handle();
        ::g_wifi_svc = 4;
        rssReader.handle();
        ::g_wifi_svc = 0;
    }
}
#endif
