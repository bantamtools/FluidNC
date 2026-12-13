// Copyright (c) 2014 Luc Lebosse. All rights reserved.
// Use of this source code is governed by a GPLv3 license that can be found in the LICENSE file.

#include "WifiConfig.h"

#include "../Settings.h"
#include "../Pairing/ResetRules.h"
#include "../Machine/MachineConfig.h"
#include <sstream>
#include <iomanip>

WebUI::WiFiConfig wifi_config  __attribute__((init_priority(109))) ;

#ifdef ENABLE_WIFI
#    include "../Config.h"
#    include "../Main.h"
#    include "Commands.h"      // COMMANDS
#    include "WifiServices.h"  // wifi_services.start() etc.
#    include "WebSettings.h"   // split_params(), get_params()

#    include "WebServer.h"             // webServer.port()
#    include "TelnetServer.h"          // telnetServer
#    include "NotificationsService.h"  // notificationsservice
#    include "RSSReader.h"             // rssReader

#    include <WiFi.h>
#    include <esp_wifi.h>
#    include <ESPmDNS.h>
#    include "Driver/localfs.h"
#    include <cstring>

#    include <esp_timer.h>
#    include "../OLED.h"
#    include "../SSD1306_I2C.h"
#    include <freertos/FreeRTOS.h>
#    include <freertos/task.h>

// ( Stage 2) The wifi_task (defined at global scope in Protocol.cpp) is the sole
// owner of the WiFi-service lifecycle. nullptr until start_polling() creates it (boot
// begin() runs earlier, on core-1). Declared at global scope so the in-namespace
// requestEnd() resolves the real ::wifiTask, not a phantom WebUI::wifiTask.
extern TaskHandle_t wifiTask;

namespace WebUI {
    enum_opt_t wifiModeOptions = {
        { "Off", WiFiOff },
        { "STA", WiFiSTA },
        { "AP", WiFiAP },
        { "STA>AP", WiFiFallback },
    };

    enum WiFiContry {
        WiFiCountry01 = 0,  // country "01" is the safest set of settings which complies with all regulatory domains
        WiFiCountryAT,
        WiFiCountryAU,
        WiFiCountryBE,
        WiFiCountryBG,
        WiFiCountryBR,
        WiFiCountryCA,
        WiFiCountryCH,
        WiFiCountryCN,
        WiFiCountryCY,
        WiFiCountryCZ,
        WiFiCountryDE,
        WiFiCountryDK,
        WiFiCountryEE,
        WiFiCountryES,
        WiFiCountryFI,
        WiFiCountryFR,
        WiFiCountryGB,
        WiFiCountryGR,
        WiFiCountryHK,
        WiFiCountryHR,
        WiFiCountryHU,
        WiFiCountryIE,
        WiFiCountryIN,
        WiFiCountryIS,
        WiFiCountryIT,
        WiFiCountryJP,
        WiFiCountryKR,
        WiFiCountryLI,
        WiFiCountryLT,
        WiFiCountryLU,
        WiFiCountryLV,
        WiFiCountryMT,
        WiFiCountryMX,
        WiFiCountryNL,
        WiFiCountryNO,
        WiFiCountryNZ,
        WiFiCountryPL,
        WiFiCountryPT,
        WiFiCountryRO,
        WiFiCountrySE,
        WiFiCountrySI,
        WiFiCountrySK,
        WiFiCountryTW,
        WiFiCountryUS,
    };

    enum_opt_t wifiContryOptions = {
        { "01", WiFiCountry01 }, { "AT", WiFiCountryAT }, { "AU", WiFiCountryAU }, { "BE", WiFiCountryBE }, { "BG", WiFiCountryBG },
        { "BR", WiFiCountryBR }, { "CA", WiFiCountryCA }, { "CH", WiFiCountryCH }, { "CN", WiFiCountryCN }, { "CY", WiFiCountryCY },
        { "CZ", WiFiCountryCZ }, { "DE", WiFiCountryDE }, { "DK", WiFiCountryDK }, { "EE", WiFiCountryEE }, { "ES", WiFiCountryES },
        { "FI", WiFiCountryFI }, { "FR", WiFiCountryFR }, { "GB", WiFiCountryGB }, { "GR", WiFiCountryGR }, { "HK", WiFiCountryHK },
        { "HR", WiFiCountryHR }, { "HU", WiFiCountryHU }, { "IE", WiFiCountryIE }, { "IN", WiFiCountryIN }, { "IS", WiFiCountryIS },
        { "IT", WiFiCountryIT }, { "JP", WiFiCountryJP }, { "KR", WiFiCountryKR }, { "LI", WiFiCountryLI }, { "LT", WiFiCountryLT },
        { "LU", WiFiCountryLU }, { "LV", WiFiCountryLV }, { "MT", WiFiCountryMT }, { "MX", WiFiCountryMX }, { "NL", WiFiCountryNL },
        { "NO", WiFiCountryNO }, { "NZ", WiFiCountryNZ }, { "PL", WiFiCountryPL }, { "PT", WiFiCountryPT }, { "RO", WiFiCountryRO },
        { "SE", WiFiCountrySE }, { "SI", WiFiCountrySI }, { "SK", WiFiCountrySK }, { "TW", WiFiCountryTW }, { "US", WiFiCountryUS },
    };

    EnumSetting* wifi_mode;
    EnumSetting* wifi_on_mode;
    StringSetting* wifi_config_name;

    StringSetting* wifi_sta_ssid;
    StringSetting* wifi_sta_password;

    EnumSetting*   wifi_fast_scan;
    EnumSetting*   wifi_sta_min_security;
    EnumSetting*   wifi_sta_mode;
    IPaddrSetting* wifi_sta_ip;
    IPaddrSetting* wifi_sta_gateway;
    IPaddrSetting* wifi_sta_netmask;

    StringSetting* wifi_ap_ssid;
    StringSetting* wifi_ap_password;
    EnumSetting*   wifi_ap_country;

    IPaddrSetting* wifi_ap_ip;

    IntSetting* wifi_ap_channel;

    StringSetting* wifi_hostname;

    enum_opt_t staModeOptions = {
        { "DHCP", DHCP_MODE },
        { "Static", STATIC_MODE },
    };

    enum_opt_t staSecurityOptions = {
        { "OPEN", WIFI_AUTH_OPEN },
        { "WEP", WIFI_AUTH_WEP },
        { "WPA-PSK", WIFI_AUTH_WPA_PSK },
        { "WPA2-PSK", WIFI_AUTH_WPA2_PSK },
        { "WPA-WPA2-PSK", WIFI_AUTH_WPA_WPA2_PSK },
        { "WPA2-ENTERPRISE", WIFI_AUTH_WPA2_ENTERPRISE },
    };

    static void print_mac(Channel& out, const char* prefix, const char* mac) { log_to(out, prefix, " (" << mac << ")"); }

    static Error showIP(char* parameter, AuthenticationLevel auth_level, Channel& out) {  // ESP111
        log_to(out, parameter, IP_string(WiFi.getMode() == WIFI_STA ? WiFi.localIP() : WiFi.softAPIP()));
        return Error::Ok;
    }

    static Error showSetStaParams(char* parameter, AuthenticationLevel auth_level, Channel& out) {  // ESP103
        if (*parameter == '\0') {
            log_to(out,
                   "",
                   "IP:" << wifi_sta_ip->getStringValue() << " GW:" << wifi_sta_gateway->getStringValue()
                         << " MSK:" << wifi_sta_netmask->getStringValue());
            return Error::Ok;
        }
        if (!split_params(parameter)) {
            return Error::InvalidValue;
        }
        char* gateway = get_param("GW", false);
        char* netmask = get_param("MSK", false);
        char* ip      = get_param("IP", false);

        Error err = wifi_sta_ip->setStringValue(ip);
        if (err == Error::Ok) {
            err = wifi_sta_netmask->setStringValue(netmask);
        }
        if (err == Error::Ok) {
            err = wifi_sta_gateway->setStringValue(gateway);
        }
        return err;
    }

    void WiFiConfig::showWifiStats(Channel& out) {
        log_to(out, "Sleep mode: ", (WiFi.getSleep() ? "Modem" : "None"));
        int mode = WiFi.getMode();
        if (mode != WIFI_MODE_NULL) {
            log_to(out, "Available Size for LocalFS: ", formatBytes(localfs_size()));
            log_to(out, "Web port: ", webServer.port());
            log_to(out, "Data port: ", telnetServer.port());
            log_to(out, "Hostname: ", wifi_config.Hostname());
        }

        switch (mode) {
            case WIFI_STA:
                print_mac(out, "Current WiFi Mode: STA", WiFi.macAddress().c_str());

                if (WiFi.isConnected()) {  //in theory no need but ...
                    log_to(out, "Connected to: ", WiFi.SSID().c_str());
                    log_to(out, "Signal: ", wifi_config.getSignal(WiFi.RSSI()) << "%");

                    uint8_t PhyMode;
                    esp_wifi_get_protocol(WIFI_IF_STA, &PhyMode);
                    const char* modeName;
                    switch (PhyMode) {
                        case WIFI_PROTOCOL_11B | WIFI_PROTOCOL_11G | WIFI_PROTOCOL_11N:
                            modeName = "11n";
                            break;
                        case WIFI_PROTOCOL_11B | WIFI_PROTOCOL_11G:
                            modeName = "11g";
                            break;
                        case WIFI_PROTOCOL_11B:
                            modeName = "11b";
                            break;
                        default:
                            modeName = "???";
                    }
                    log_to(out, "Phy Mode: ", modeName);
                    log_to(out, "Channel: ", WiFi.channel());

                    //  RF diagnostics for upload stalls on congested 2.4 GHz networks.
                    // Raw dBm because "Signal: N%" above is a lossy 2*(RSSI+100) remap;
                    // BSSID names WHICH AP we are on when several share an SSID; the in-use
                    // bandwidth decides whether HT40 adjacent-channel desense is in play; and the
                    // beacon-inactivity window is the timer that actually ends a stalled
                    // upload -- its documented 6s default has never been confirmed at
                    // runtime, and measured silence->BEACON_TIMEOUT is 8.5-12.6s.
                    log_to(out, "RSSI: ", WiFi.RSSI() << " dBm");
                    log_to(out, "BSSID: ", WiFi.BSSIDstr().c_str());

                    // esp_wifi_get_bandwidth() is the configured value; the channel's
                    // secondary offset is what the link is using (none = 20 MHz).
                    wifi_bandwidth_t bw;
                    if (esp_wifi_get_bandwidth(WIFI_IF_STA, &bw) == ESP_OK) {
                        log_to(out, "Bandwidth (configured): ", (bw == WIFI_BW_HT40 ? "HT40" : "HT20"));
                    }
                    uint8_t            primary;
                    wifi_second_chan_t second;
                    if (esp_wifi_get_channel(&primary, &second) == ESP_OK) {
                        log_to(out, "Bandwidth (in use): ", (second == WIFI_SECOND_CHAN_NONE ? "HT20" : "HT40"));
                    }

                    uint16_t inactive_sec = 0;
                    if (esp_wifi_get_inactive_time(WIFI_IF_STA, &inactive_sec) == ESP_OK) {
                        log_to(out, "Beacon inactive time: ", inactive_sec << "s");
                    }

                    tcpip_adapter_dhcp_status_t dhcp_status;
                    tcpip_adapter_dhcpc_get_status(TCPIP_ADAPTER_IF_STA, &dhcp_status);
                    log_to(out, "IP Mode: ", (dhcp_status == TCPIP_ADAPTER_DHCP_STARTED ? "DHCP" : "Static"));
                    log_to(out, "IP: ", IP_string(WiFi.localIP()));
                    log_to(out, "Gateway: ", IP_string(WiFi.gatewayIP()));
                    log_to(out, "Mask: ", IP_string(WiFi.subnetMask()));
                    log_to(out, "DNS: ", IP_string(WiFi.dnsIP()));

                }  //this is web command so connection => no command
                print_mac(out, "Disabled Mode: AP", WiFi.softAPmacAddress().c_str());
                break;
            case WIFI_AP:
                print_mac(out, "Current WiFi Mode: AP", WiFi.softAPmacAddress().c_str());

                wifi_config_t  conf;
                wifi_country_t country;
                esp_wifi_get_config(WIFI_IF_AP, &conf);
                esp_wifi_get_country(&country);
                log_to(out, "SSID: ", (const char*)conf.ap.ssid);
                log_to(out, "Visible: ", (conf.ap.ssid_hidden == 0 ? "Yes" : "No"));
                log_to(out,
                       "Radio country set: ",
                       country.cc << " (channels " << country.schan << "-" << (country.schan + country.nchan - 1) << ", max power "
                                  << country.max_tx_power << "dBm)");

                const char* mode;
                switch (conf.ap.authmode) {
                    case WIFI_AUTH_OPEN:
                        mode = "None";
                        break;
                    case WIFI_AUTH_WEP:
                        mode = "WEP";
                        break;
                    case WIFI_AUTH_WPA_PSK:
                        mode = "WPA-PSK";
                        break;
                    case WIFI_AUTH_WPA2_PSK:
                        mode = "WPA2-PSK";
                        break;
                    case WIFI_AUTH_WPA_WPA2_PSK:
                        mode = "WPA-WPA2-PSK";
                        break;
                    default:
                        mode = "WPA/WPA2";
                }

                log_to(out, "Authentication: ", mode);
                log_to(out, "Max Connections: ", conf.ap.max_connection);

                tcpip_adapter_dhcp_status_t dhcp_status;
                tcpip_adapter_dhcps_get_status(TCPIP_ADAPTER_IF_AP, &dhcp_status);
                log_to(out, "DHCP Server: ", (dhcp_status == TCPIP_ADAPTER_DHCP_STARTED ? "Started" : "Stopped"));

                log_to(out, "IP: ", IP_string(WiFi.softAPIP()));

                tcpip_adapter_ip_info_t ip_AP;
                tcpip_adapter_get_ip_info(TCPIP_ADAPTER_IF_AP, &ip_AP);
                log_to(out, "Gateway: ", IP_string(IPAddress(ip_AP.gw.addr)));
                log_to(out, "Mask: ", IP_string(IPAddress(ip_AP.netmask.addr)));

                wifi_sta_list_t          station;
                tcpip_adapter_sta_list_t tcpip_sta_list;
                esp_wifi_ap_get_sta_list(&station);
                tcpip_adapter_get_sta_list(&station, &tcpip_sta_list);
                log_to(out, "Connected channels: ", station.num);

                for (int i = 0; i < station.num; i++) {
                    log_to(out,
                           "",
                           wifi_config.mac2str(tcpip_sta_list.sta[i].mac) << " " << IP_string(IPAddress(tcpip_sta_list.sta[i].ip.addr)));
                }
                print_mac(out, "Disabled Mode: STA", WiFi.macAddress().c_str());
                break;
            case WIFI_AP_STA:  //we should not be in this state but just in case ....
                log_to(out, "");

                print_mac(out, "Mixed: STA", WiFi.macAddress().c_str());
                print_mac(out, "Mixed: AP", WiFi.softAPmacAddress().c_str());
                break;
            default:  //we should not be there if no wifi ....

                log_to(out, "Current WiFi Mode: Off");
                break;
        }

        LogStream s(out, "Notifications: ");
        s << (notificationsService.started() ? "Enabled" : "Disabled");
        if (notificationsService.started()) {
            s << "(" << notificationsService.getTypeString() << ")";
        }

        LogStream s2(out, "RSS Reader: ");
        s2 << (rssReader.started() ? "Enabled" : "Disabled");
        if (rssReader.started()) {
            s2 << " (" << rssReader.get_url().c_str() << ")";
        }
    }

    std::string WiFiConfig::_hostname("");
    bool        WiFiConfig::_events_registered = false;

    WiFiConfig::WiFiConfig() {
        new WebCommand(NULL, WEBCMD, WU, "ESP410", "WiFi/ListAPs", listAPs);

        wifi_hostname = new StringSetting("Hostname",
                                          WEBSET,
                                          WA,
                                          "ESP112",
                                          "Hostname",
                                          DEFAULT_HOSTNAME,
                                          MIN_HOSTNAME_LENGTH,
                                          MAX_HOSTNAME_LENGTH,
                                          (bool (*)(char*))WiFiConfig::isHostnameValid);

        wifi_ap_channel =
            new IntSetting("AP Channel", WEBSET, WA, "ESP108", "AP/Channel", DEFAULT_AP_CHANNEL, MIN_CHANNEL, MAX_CHANNEL, NULL);
        wifi_ap_ip       = new IPaddrSetting("AP Static IP", WEBSET, WA, "ESP107", "AP/IP", DEFAULT_AP_IP, NULL);
        wifi_ap_password = new StringSetting("AP Password",
                                             WEBSET,
                                             WA,
                                             "ESP106",
                                             "AP/Password",
                                             DEFAULT_AP_PWD,
                                             MIN_PASSWORD_LENGTH,
                                             MAX_PASSWORD_LENGTH,
                                             (bool (*)(char*))WiFiConfig::isPasswordValid);
        wifi_ap_ssid = new StringSetting("AP SSID", WEBSET, WA, "ESP105", "AP/SSID", DEFAULT_AP_SSID, MIN_SSID_LENGTH, MAX_SSID_LENGTH, NULL);
        wifi_ap_country  = new EnumSetting("AP regulatory domain", WEBSET, WA, NULL, "AP/Country", WiFiCountry01, &wifiContryOptions, NULL);
        wifi_sta_netmask = new IPaddrSetting("Station Static Mask", WEBSET, WA, NULL, "Sta/Netmask", DEFAULT_STA_MK, NULL);
        wifi_sta_gateway = new IPaddrSetting("Station Static Gateway", WEBSET, WA, NULL, "Sta/Gateway", DEFAULT_STA_GW, NULL);
        wifi_sta_ip      = new IPaddrSetting("Station Static IP", WEBSET, WA, NULL, "Sta/IP", DEFAULT_STA_IP, NULL);
        wifi_sta_mode  = new EnumSetting("Station IP Mode", WEBSET, WA, "ESP102", "Sta/IPMode", DEFAULT_STA_IP_MODE, &staModeOptions, NULL);
        wifi_fast_scan = new EnumSetting("WiFi Fast Scan", WEBSET, WA, NULL, "WiFi/FastScan", 0, &onoffOptions, NULL);
        wifi_sta_min_security =
            new EnumSetting("Station IP Mode", WEBSET, WA, NULL, "Sta/MinSecurity", DEFAULT_STA_MIN_SECURITY, &staSecurityOptions, NULL);
        wifi_sta_password = new StringSetting("Station Password",
                                              WEBSET,
                                              WA,
                                              "ESP101",
                                              "Sta/Password",
                                              DEFAULT_STA_PWD,
                                              MIN_PASSWORD_LENGTH,
                                              MAX_PASSWORD_LENGTH,
                                              (bool (*)(char*))WiFiConfig::isPasswordValid);
        wifi_sta_ssid =
            new StringSetting("Station SSID", WEBSET, WA, "ESP100", "Sta/SSID", DEFAULT_STA_SSID, MIN_SSID_LENGTH, MAX_SSID_LENGTH, NULL);

        wifi_mode = new EnumSetting("WiFi mode", WEBSET, WA, "ESP116", "WiFi/Mode", WiFiFallback, &wifiModeOptions, NULL);
        wifi_on_mode = new EnumSetting("WiFi restore mode", WEBSET, WA, NULL, "WiFi/OnMode", WiFiFallback, &wifiModeOptions, NULL);
        wifi_config_name = new StringSetting("Config name tracker", WEBSET, WA, NULL, "WiFi/ConfigName", "", 0, MAX_HOSTNAME_LENGTH, NULL);

        new WebCommand(NULL, WEBCMD, WG, "ESP111", "System/IP", showIP);
        new WebCommand("IP=ipaddress MSK=netmask GW=gateway", WEBCMD, WA, "ESP103", "Sta/Setup", showSetStaParams);
    }

    //just simple helper to convert mac address to string
    char* WiFiConfig::mac2str(uint8_t mac[8]) {
        static char macstr[18];
        if (0 > sprintf(macstr, "%02X:%02X:%02X:%02X:%02X:%02X", mac[0], mac[1], mac[2], mac[3], mac[4], mac[5])) {
            strcpy(macstr, "00:00:00:00:00:00");
        }
        return macstr;
    }

    std::string WiFiConfig::webInfo() {
        std::string s;
        s += " # webcommunication: Sync: ";
        s += std::to_string(webServer.port() + 1) + ":";
        switch (WiFi.getMode()) {
            case WIFI_MODE_AP:
                s += IP_string(WiFi.softAPIP());
                break;
            case WIFI_MODE_STA:
                s += IP_string(WiFi.localIP());
                break;
            case WIFI_MODE_APSTA:
                s += IP_string(WiFi.softAPIP());
                break;
            default:
                s += "0.0.0.0";
                break;
        }
        s += " # hostname:" + wifi_config.Hostname();
        if (WiFi.getMode() == WIFI_AP) {
            s += "(AP mode)";
        }
        return s;
    }

    std::string WiFiConfig::station_info() {
        std::string result;

        if ((WiFi.getMode() == WIFI_MODE_STA) || (WiFi.getMode() == WIFI_MODE_APSTA)) {
            result += "Mode=STA:SSID=";
            result += WiFi.SSID().c_str();
            result += ":Status=";
            result += (WiFi.status() == WL_CONNECTED) ? "Connected" : "Not connected";
            result += ":IP=";
            result += IP_string(WiFi.localIP());
            result += ":MAC=";
            std::string mac(WiFi.macAddress().c_str());
            std::replace(mac.begin(), mac.end(), ':', '-');
            result += mac;
        }
        return result;
    }

    std::string WiFiConfig::ap_info() {
        std::string result;

        if ((WiFi.getMode() == WIFI_MODE_AP) || (WiFi.getMode() == WIFI_MODE_APSTA)) {
            if (WiFi.getMode() == WIFI_MODE_APSTA) {
                result += "]\n[MSG:";
            }
            result += "Mode=AP:SSID=";
            wifi_config_t conf;
            esp_wifi_get_config(WIFI_IF_AP, &conf);
            result += (const char*)conf.ap.ssid;
            result += ":IP=";
            result += IP_string(WiFi.softAPIP());
            result += ":MAC=";
            std::string mac(WiFi.softAPmacAddress().c_str());
            std::replace(mac.begin(), mac.end(), ':', '-');
            result += mac;
        }
        return result;
    }

    /**
     * Check if Hostname string is valid
     */

    bool WiFiConfig::isHostnameValid(const char* hostname) {
        //limited size
        if (!hostname) {
            return true;
        }
        char c;
        // length is checked automatically by string setting
        //only letter and digit
        for (int i = 0; i < strlen(hostname); i++) {
            c = hostname[i];
            if (!(isdigit(c) || isalpha(c) || c == '-')) {
                return false;
            }
            if (c == ' ') {
                return false;
            }
        }
        return true;
    }

    /**
     * Check if password string is valid
     */

    bool WiFiConfig::isPasswordValid(const char* password) {
        if (!password) {
            return true;
        }
        if (strlen(password) == 0) {
            return true;  //open network
        }

        // Limited size. Length is checked automatically by string setting

        return true;
    }

    /**
     * Check if IP string is valid
     */
    bool WiFiConfig::isValidIP(const char* string) {
        IPAddress ip;
        return ip.fromString(string);
    }

    /**
     * WiFi events
     * SYSTEM_EVENT_WIFI_READY               < ESP32 WiFi ready
     * SYSTEM_EVENT_SCAN_DONE                < ESP32 finish scanning AP
     * SYSTEM_EVENT_STA_START                < ESP32 station start
     * SYSTEM_EVENT_STA_STOP                 < ESP32 station stop
     * SYSTEM_EVENT_STA_CONNECTED            < ESP32 station connected to AP
     * SYSTEM_EVENT_STA_DISCONNECTED         < ESP32 station disconnected from AP
     * SYSTEM_EVENT_STA_AUTHMODE_CHANGE      < the auth mode of AP connected by ESP32 station changed
     * SYSTEM_EVENT_STA_GOT_IP               < ESP32 station got IP from connected AP
     * SYSTEM_EVENT_STA_LOST_IP              < ESP32 station lost IP and the IP is reset to 0
     * SYSTEM_EVENT_STA_WPS_ER_SUCCESS       < ESP32 station wps succeeds in enrollee mode
     * SYSTEM_EVENT_STA_WPS_ER_FAILED        < ESP32 station wps fails in enrollee mode
     * SYSTEM_EVENT_STA_WPS_ER_TIMEOUT       < ESP32 station wps timeout in enrollee mode
     * SYSTEM_EVENT_STA_WPS_ER_PIN           < ESP32 station wps pin code in enrollee mode
     * SYSTEM_EVENT_AP_START                 < ESP32 soft-AP start
     * SYSTEM_EVENT_AP_STOP                  < ESP32 soft-AP stop
     * SYSTEM_EVENT_AP_STACONNECTED          < a station connected to ESP32 soft-AP
     * SYSTEM_EVENT_AP_STADISCONNECTED       < a station disconnected from ESP32 soft-AP
     * SYSTEM_EVENT_AP_PROBEREQRECVED        < Receive probe request packet in soft-AP interface
     * SYSTEM_EVENT_GOT_IP6                  < ESP32 station or ap or ethernet interface v6IP addr is preferred
     * SYSTEM_EVENT_ETH_START                < ESP32 ethernet start
     * SYSTEM_EVENT_ETH_STOP                 < ESP32 ethernet stop
     * SYSTEM_EVENT_ETH_CONNECTED            < ESP32 ethernet phy link up
     * SYSTEM_EVENT_ETH_DISCONNECTED         < ESP32 ethernet phy link down
     * SYSTEM_EVENT_ETH_GOT_IP               < ESP32 ethernet got IP from connected AP
     * SYSTEM_EVENT_MAX
     */

    volatile bool WiFiConfig::_sta_got_ip = false;
    std::atomic<bool> WiFiConfig::_sta_tx_suspect{ false };  // 

    //  Pin the station to HT20 on 2.4 GHz.
    //
    // The band has room for three non-overlapping 20 MHz channels and none at 40 MHz,
    // so an HT40 station's receiver is open across 40 MHz and is desensed by any
    // neighbouring AP whose own 40 MHz span reaches into it -- the overlap is forced by
    // the band edges, not a misconfiguration: channel 1 at 40 MHz must extend upward
    // (2402-2442) and channel 11 at 40 MHz must extend downward (2432-2472).
    //
    // This costs nothing we are using. Measured upload throughput is ~182 kbps, orders
    // of magnitude below what HT20 delivers, so the extra width buys no real capacity
    // while widening the window through which interference arrives.
    //
    // Must run BEFORE association: bandwidth is advertised in the association request,
    // and esp_wifi_get_bandwidth() reports the configured value, not what was negotiated,
    // so setting it on a live link cannot be confirmed to change anything. Called from
    // StartSTA() between WiFi.mode(WIFI_STA) and WiFi.begin(), the only path into STA
    // mode; the setting is driver configuration, so auto-reconnects keep it.
    static void setStaBandwidthHT20() {
        wifi_bandwidth_t bw;
        if (esp_wifi_get_bandwidth(WIFI_IF_STA, &bw) != ESP_OK) {
            log_warn("WiFi STA bandwidth: interface not ready, HT20 not set");
            return;
        }
        if (bw == WIFI_BW_HT20) {
            return;  // already configured
        }
        if (esp_wifi_set_bandwidth(WIFI_IF_STA, WIFI_BW_HT20) == ESP_OK) {
            log_info("WiFi STA bandwidth set to HT20 (was HT40)");
        } else {
            log_warn("WiFi STA bandwidth: could not set HT20");
        }
    }

    void WiFiConfig::WiFiEvent(arduino_event_id_t event, arduino_event_info_t info) {
        switch (event) {
            case ARDUINO_EVENT_WIFI_STA_GOT_IP:
                _sta_got_ip = true;
                //  link is back: re-allow network-channel writes.
                _sta_tx_suspect.store(false, std::memory_order_relaxed);
                // ( review B3) Re-pin WiFi power-save OFF on EVERY (re)connect. The
                // boot-time raw esp_wifi_set_ps(WIFI_PS_NONE) does not update the Arduino
                // core's _sleepEnabled, so the core re-applies modem-sleep on a reconnect
                // (bench-observed "Sleep mode: Modem" after a drop) -> added RX latency
                // that worsens exactly the congestion responsiveness  cares about.
                // WiFi.setSleep(false) sets ps=NONE AND the core bookkeeping.
                WiFi.setSleep(false);
                //  Log the BSSID/RSSI we landed on so a reconnect can be compared
                // against the disconnect below -- a changed BSSID means we roamed.
                log_info("WiFi STA connected - IP is " << IP_string(WiFi.localIP()) << " (bssid " << WiFi.BSSIDstr().c_str()
                                                       << ", rssi " << WiFi.RSSI() << " dBm)");
                break;
            case ARDUINO_EVENT_WIFI_STA_DISCONNECTED: {
                _sta_got_ip = false;
                //  STA dropped: the WS/telnet sockets are now half-open (no
                // FIN/RST). Suppress their writes so the core-0 broadcast can't park
                // ~1.3-10s in lwIP send() per leaf and wedge the comms tasks. Just a
                // flag store — no channel free / container mutation off this task.
                _sta_tx_suspect.store(true, std::memory_order_relaxed);
                //  The event already carries the RSSI at the moment of loss and the
                // BSSID we were associated to; both were being discarded. On a multi-AP
                // network the BSSID distinguishes a roam from a link that simply faded,
                // and the RSSI says whether it faded at all -- in the captured failures
                // the signal was a healthy -64 dBm right up to the disconnect, which
                // points at contention/collisions rather than range.
                const auto& dis    = info.wifi_sta_disconnected;
                auto        reason = (wifi_err_reason_t)dis.reason;
                char        bssid[18];
                snprintf(bssid,
                         sizeof(bssid),
                         "%02x:%02x:%02x:%02x:%02x:%02x",
                         dis.bssid[0],
                         dis.bssid[1],
                         dis.bssid[2],
                         dis.bssid[3],
                         dis.bssid[4],
                         dis.bssid[5]);
                log_info("WiFi STA disconnected (reason: " << WiFi.disconnectReasonName(reason) << ", rssi: " << (int)dis.rssi
                                                           << " dBm, bssid: " << bssid << ")");
                break;
            }
            default:
                break;
        }
    }

    // --- WiFi init debug breadcrumbs  ---
    // Displays short status messages on OLED during boot, when the
    // normal polling loop isn't running.  Each call also logs the
    // elapsed time since wifi_breadcrumb_init() was called, so we
    // can see exactly which step is taking the time.

    static int64_t _wifi_debug_t0 = 0;

    static void wifi_breadcrumb_init() {
        _wifi_debug_t0 = esp_timer_get_time();
    }

    static void wifi_breadcrumb(const char* msg) {
        int32_t elapsed_ms = (int32_t)((esp_timer_get_time() - _wifi_debug_t0) / 1000);
        log_info("WiFi dbg +" << elapsed_ms << "ms: " << msg);
    }
    // --- end breadcrumbs ---

    // Show a status message on the OLED during boot, when the normal
    // polling loop isn't running.  Forces an I2C push to the display.
    // Uses popup_msg(s, 0) for persistent semantics (no auto-clear);
    // see WifiSetupFile.cpp for the same idiom and reasoning.
    static void wifi_oled_status(const char* msg) {
        if (config && config->_oled) {
            config->_oled->popup_msg(std::string(msg), 0);
            SSD1306_I2C* ssd1306 = static_cast<SSD1306_I2C*>(config->_oled->_oled);
            if (ssd1306) {
                ssd1306->flushNow();
            }
        }
    }

    /*
     * Get WiFi signal strength
     */
    int32_t WiFiConfig::getSignal(int32_t RSSI) {
        if (RSSI <= -100) {
            return 0;
        }
        if (RSSI >= -50) {
            return 100;
        }
        return 2 * (RSSI + 100);
    }

    /*
     * Connect client to AP
     */

    bool WiFiConfig::ConnectSTA2AP() {
        std::string msg, msg_out;
        uint8_t     dot = 0;
        //  Only BLOCK the boot briefly for a FAST connect. This runs inside
        // setup(), and the USB console + FluidNC protocol loop do not start until
        // setup() returns — so a long blocking wait here leaves the plotter MUTE
        // to USB for the full connect (~17s on a slow AP, HW-measured). WiFi.begin()
        // has already kicked off the connection asynchronously; if it hasn't landed
        // within this short window, proceed OPTIMISTICALLY: begin() will start the
        // services and enable auto-reconnect, and the connection completes in the
        // background (the GOT_IP event + WiFiEvent handler set _sta_got_ip). Genuine
        // failures (WL_NO_SSID_AVAIL / WL_CONNECT_FAILED) still return false so the
        // AP-fallback path runs. Boot-block capped at ~3s (6×500ms) vs the old ~20s
        // (10×2000ms). Slow-but-successful STA still connects — just without holding
        // USB hostage during the join.
        constexpr int kBootConnectPolls   = 6;
        constexpr int kBootConnectPollMs  = 500;
        for (int i = 0; i < kBootConnectPolls; ++i) {
            char buf[32];
            snprintf(buf, sizeof(buf), "STA poll %d s=%d", (int)(i + 1), (int)WiFi.status());
            wifi_breadcrumb(buf);
            switch (WiFi.status()) {
                case WL_NO_SSID_AVAIL:
                    log_info("No SSID");
                    wifi_breadcrumb("STA: no SSID");
                    return false;
                case WL_CONNECT_FAILED:
                    log_info("Connection failed");
                    wifi_breadcrumb("STA: connect fail");
                    return false;
                case WL_CONNECTED:
                    log_info("Connected - IP is " << IP_string(WiFi.localIP()));
                    wifi_breadcrumb("STA: connected!");
                    return true;
                default:
                    if ((dot > 3) || (dot == 0)) {
                        dot     = 0;
                        msg_out = "Connecting";
                    }
                    msg_out += ".";
                    msg = msg_out;
                    dot++;
                    break;
            }
            // Update OLED with dot spinner
            {
                char oled_buf[40];
                snprintf(oled_buf, sizeof(oled_buf), "Joining Wi-Fi network%.*s", (int)dot, "....");
                wifi_oled_status(oled_buf);
            }
            log_info(msg);
            delay_ms(kBootConnectPollMs);
        }
        // Not connected within the short boot window — do NOT block the boot any
        // longer. Continue optimistically; the STA connection finishes in the
        // background (auto-reconnect + GOT_IP), and the USB console comes up now.
        log_info("WiFi still connecting — continuing boot; will connect in background");
        wifi_breadcrumb("STA: async continue");
        return true;
    }

    /*
     * Start client mode (Station)
     */

    bool WiFiConfig::StartSTA() {
        wifi_breadcrumb("STA: svc end");
        //stop active service
        wifi_services.end();

        // Disable auto-reconnect during our controlled connection
        // sequence to prevent the Arduino event handler from racing
        // with ConnectSTA2AP(). Re-enabled in begin() after success.
        WiFi.setAutoReconnect(false);

        wifi_breadcrumb("STA: cleanup");
        //Sanity check
        if ((WiFi.getMode() == WIFI_STA) || (WiFi.getMode() == WIFI_AP_STA)) {
            WiFi.disconnect();
        }
        if ((WiFi.getMode() == WIFI_AP) || (WiFi.getMode() == WIFI_AP_STA)) {
            WiFi.softAPdisconnect();
        }

        WiFi.enableAP(false);

        // Set the number of receive and transmit buffers that the
        // WiFi stack can use.  Making these numbers too large
        // can eat up a lot of memory at 1.6K per buffer.  It
        // can be especially bad when there are many dynamic buffers,
        // allowing external network traffic to use a lot of the heap.
        // The bawin parameters are for AMPDU aggregation; ba_win_rx=0
        // disables AMPDU RX entirely, which limits 802.11 throughput
        // roughly 10x (one MPDU per 802.11 frame).
        //
        // Scaled up to match sdkconfig recipe for TCP_WND=11520:
        //   static_rx=16, dynamic_rx=64, ba_win_rx=16 — AMPDU enabled,
        //   matched to STATIC_RX_BUFFER_NUM per Kconfig guidance.
        //   static_tx=4 (stock); ba_win_tx=6 (IDF default for TX AMPDU).
        // rx: static dynamic bawin  tx: static dynamic bawin cache
        WiFi.setBuffers(16, 64, 16, 4, 0, 6, 4);

        //SSID
        const char* SSID = wifi_sta_ssid->get();
        if (strlen(SSID) == 0) {
            log_info("STA SSID is not set");
            wifi_breadcrumb("STA: no SSID set");
            return false;
        }
        wifi_breadcrumb("STA: WiFi.mode");
        WiFi.mode(WIFI_STA);
        wifi_breadcrumb("STA: mode set");
        setStaBandwidthHT20();  //  before WiFi.begin(): must precede association
        WiFi.setMinSecurity(static_cast<wifi_auth_mode_t>(wifi_sta_min_security->get()));
        WiFi.setScanMethod(wifi_fast_scan->get() ? WIFI_FAST_SCAN : WIFI_ALL_CHANNEL_SCAN);
        //Get parameters for STA
        WiFi.setHostname(wifi_hostname->get());
        //password
        const char* password = wifi_sta_password->get();
        int8_t      IP_mode  = wifi_sta_mode->get();
        int32_t     IP       = wifi_sta_ip->get();
        int32_t     GW       = wifi_sta_gateway->get();
        int32_t     MK       = wifi_sta_netmask->get();
        //if not DHCP
        if (IP_mode != DHCP_MODE) {
            IPAddress ip(IP), mask(MK), gateway(GW);
            WiFi.config(ip, gateway, mask);
        }
        wifi_breadcrumb("STA: WiFi.begin");
        if (WiFi.begin(SSID, (strlen(password) > 0) ? password : NULL)) {
            log_info("Connecting to STA SSID:" << SSID);
            wifi_breadcrumb("STA: connecting");
            return ConnectSTA2AP();
        } else {
            log_info("Starting client failed");
            wifi_breadcrumb("STA: begin fail");
            return false;
        }
    }

    /**
     * Setup and start Access point
     */

    bool WiFiConfig::StartAP() {
        wifi_breadcrumb("AP: cleanup");
        //Sanity check
        if ((WiFi.getMode() == WIFI_STA) || (WiFi.getMode() == WIFI_AP_STA)) {
            WiFi.disconnect();
        }
        if ((WiFi.getMode() == WIFI_AP) || (WiFi.getMode() == WIFI_AP_STA)) {
            WiFi.softAPdisconnect();
        }

        WiFi.enableSTA(false);
        wifi_breadcrumb("AP: WiFi.mode");
        WiFi.mode(WIFI_AP);
        wifi_breadcrumb("AP: mode set");

        const char* country = wifi_ap_country->getStringValue();
        if (ESP_OK != esp_wifi_set_country_code(country, true)) {
            log_error("failed to set Wifi regulatory domain to " << country);
        }

        //Get parameters for AP
        //SSID
        const char* SSID = wifi_ap_ssid->get();
        if (strlen(SSID) == 0) {
            SSID = DEFAULT_AP_SSID;
        }

        const char* password = wifi_ap_password->get();

        int8_t channel = int8_t(wifi_ap_channel->get());
        if (channel == 0) {
            channel = DEFAULT_AP_CHANNEL;
        }

        IPAddress ip(wifi_ap_ip->get());
        IPAddress mask;
        mask.fromString(DEFAULT_AP_MK);

        log_info("AP SSID " << SSID << " IP " << IP_string(ip) << " mask " << IP_string(mask) << " channel " << channel);

        //Set static IP
        WiFi.softAPConfig(ip, ip, mask);

        //Start AP
        wifi_oled_status("Starting Wi-Fi hotspot...");
        wifi_breadcrumb("AP: softAP");
        if (WiFi.softAP(SSID, (strlen(password) > 0) ? password : NULL, channel)) {
            log_info("AP started");
            wifi_breadcrumb("AP: started!");
            return true;
        }

        log_info("AP did not start");
        wifi_breadcrumb("AP: failed");
        return false;
    }

    /**
     * Stop WiFi
     */

    void WiFiConfig::reset() {
        WiFi.persistent(false);
        WiFi.disconnect(true);
        WiFi.enableSTA(false);
        WiFi.enableAP(false);
        WiFi.mode(WIFI_OFF);
    }

    void WiFiConfig::StopWiFi() {
        if (WiFi.getMode() != WIFI_MODE_NULL) {
            // Tear down mDNS before dropping the WiFi interface.
            // mdns_free() unregisters its WIFI_EVENT / IP_EVENT handlers
            // and joins the mdns task synchronously, so the subsequent
            // WiFi.disconnect(true) can no longer dispatch an
            // interface-state event to a live mdns task whose netif
            // handle is being invalidated under it.
            MDNS.end();

            // Stop user-facing WiFi services before disconnecting the
            // radio.  Services that own LwIP sockets (SSDP, HTTP and
            // WebSocket, telnet) close them in their end() methods.
            // lwip_close drains any RX packets still queued on the socket
            // via pbuf_free, which on ESP-IDF calls back into the WiFi
            // driver to release the underlying RX buffer (zero-copy
            // pbufs reference WiFi-managed memory).  If WiFi.disconnect()
            // has already torn down the per-netif RX-buffer state, that
            // callback dereferences a freed struct and the ROM helper
            // panics with LoadProhibited at offset 0x130 .
            // StartSTA() and begin() use this same ordering.
            wifi_services.end();

            if ((WiFi.getMode() == WIFI_STA) || (WiFi.getMode() == WIFI_AP_STA)) {
                WiFi.disconnect(true);
            }
            if ((WiFi.getMode() == WIFI_AP) || (WiFi.getMode() == WIFI_AP_STA)) {
                WiFi.softAPdisconnect(true);
            }
            WiFi.enableSTA(false);
            WiFi.enableAP(false);
            WiFi.mode(WIFI_OFF);
        }
        log_info("WiFi Off");
    }

    /**
     * begin WiFi setup
     */
    bool WiFiConfig::begin() {
        wifi_breadcrumb_init();

        // Determine WiFi mode: config is authoritative when it
        // specifies a mode (0-3). NVS is only consulted when
        // config defers to user control (-1).
        int mode;
        if (config->_wifiMode >= 0) {
            mode = config->_wifiMode;
        } else {
            mode = wifi_mode->get();  // read from NVS
        }

        // When config enforces a mode (0-3), keep NVS in sync so that
        // switching to config -1 later inherits the correct value.
        if (config->_wifiMode >= 0) {
            if (wifi_mode->get() != config->_wifiMode) {
                const char* modeStr = "Off";
                switch (config->_wifiMode) {
                    case 0: modeStr = "Off"; break;
                    case 1: modeStr = "STA"; break;
                    case 2: modeStr = "AP"; break;
                    case 3: modeStr = "STA>AP"; break;
                }
                wifi_mode->setStringValue((char*)modeStr);
            }
            // OnMode should match for modes 1-3 (not 0/Off)
            if (config->_wifiMode > 0 && wifi_on_mode->get() != config->_wifiMode) {
                const char* modeStr = "STA>AP";
                switch (config->_wifiMode) {
                    case 1: modeStr = "STA"; break;
                    case 2: modeStr = "AP"; break;
                    case 3: modeStr = "STA>AP"; break;
                }
                wifi_on_mode->setStringValue((char*)modeStr);
            }
        }

        char modebuf[32];
        snprintf(modebuf, sizeof(modebuf), "WiFi begin m=%d", mode);
        wifi_breadcrumb(modebuf);

        //stop active services
        wifi_services.end();

        switch (mode) {
            case WiFiOff:
                log_info("WiFi is disabled");
                wifi_breadcrumb("WiFi: OFF");
                return false;
            case WiFiSTA:
                wifi_breadcrumb("WiFi: try STA");
                if (StartSTA()) {
                    goto wifi_on;
                }
                goto wifi_off;
            case WiFiFallback:
                wifi_breadcrumb("WiFi: try Fallback");
                if (StartSTA()) {
                    goto wifi_on;
                }
                wifi_breadcrumb("WiFi: STA failed, try AP");
                // fall through to fallback to AP mode
            case WiFiAP:
                wifi_breadcrumb("WiFi: try AP");
                if (StartAP()) {
                    goto wifi_on;
                }
                goto wifi_off;
        }

    wifi_off:
        wifi_breadcrumb("WiFi: OFF final");
        log_info("WiFi off");
        WiFi.mode(WIFI_OFF);
        return false;

    wifi_on:
        //Get hostname
        _hostname = wifi_hostname->get();

        //setup events
        if (!_events_registered) {
            //cumulative function and no remove so only do once
            WiFi.onEvent(WiFiConfig::WiFiEvent);
            _events_registered = true;
        }

        // The GOT_IP event fires during ConnectSTA2AP() before the event
        // handler is registered above, so _sta_got_ip never gets set.
        // Sync it now to prevent handle() from triggering a spurious reconnect.
        if (WiFi.status() == WL_CONNECTED) {
            _sta_got_ip = true;
            _sta_tx_suspect.store(false, std::memory_order_relaxed);  //  link up
        }
        // ( review B3) WiFi.setSleep(false) instead of raw esp_wifi_set_ps so the
        // Arduino core's _sleepEnabled stays OFF and ps=NONE survives reconnects (the
        // GOT_IP handler also re-pins it). Modem sleep adds RX latency under congestion.
        WiFi.setSleep(false);

        // WiFi is up — enable auto-reconnect for idle-state recovery.
        // This will be disabled during plots  to protect motion control.
        WiFi.setAutoReconnect(true);

        wifi_breadcrumb("WiFi: ON");
        log_info("WiFi on");
        wifi_breadcrumb("WiFi: svc begin");
        wifi_services.begin();
        wifi_breadcrumb("WiFi: svc started");
        return true;
    }

    /**
     * End WiFi
     */
    void WiFiConfig::end() { StopWiFi(); }

    /**
     * Reset ESP
     */
    void WiFiConfig::reset_settings(bool channelIsLocal) {
        bool error = false;
        // XXX this is probably wrong for YAML land.
        // We might want this function to go away.
        Pairing::ResetRules::resetWords(
            channelIsLocal, Setting::List, [](Setting* s) { return s->getDescription() != nullptr; }, [](Setting* s) { s->setDefault(); });
        // TODO commit the changes and check that for errors
        if (error) {
            log_info("WiFi reset error");
        }
        log_info("WiFi reset done");
    }
    bool WiFiConfig::isOn() { return !(WiFi.getMode() == WIFI_MODE_NULL); }

    // ( Stage 2) Deferred-teardown latch. See WifiConfig.h for the contract.
    std::atomic<bool> WiFiConfig::_endRequested { false };

    void WiFiConfig::requestEnd() {
        if (::wifiTask == nullptr) {
            // Boot / no wifi_task yet -> no concurrency, tear down directly on the
            // calling task (core-1 setup).
            end();
            return;
        }
        // Fire-and-forget for ALL cross-task callers (HTTP /command on the wifi_task,
        // OLED menu + $ESP on core-1). The wifi_task runs end() at lifecycleService().
        // NEVER block here: core-1 (motion) must not stall on a parked WiFi socket op,
        // and the wifi_task must not delete the server it is running inside.
        _endRequested.store(true, std::memory_order_release);
    }

    void WiFiConfig::lifecycleService() {
        // Runs ONLY on the wifi_task, at its loop top BEFORE handle() — a safe point
        // (we are not inside webServer.handle()/handleClient) to delete the servers.
        if (_endRequested.exchange(false, std::memory_order_acq_rel)) {
            end();  // = StopWiFi(): wifi_services.end() + radio down
        }
    }

    /**
     * Handle not critical actions that must be done in sync environment
     */
    void WiFiConfig::handle() {
        wifi_services.handle();

        // Periodic WiFi reconnect .  The Arduino core's built-in
        // auto-reconnect calls WiFi.begin() which fails silently during
        // disconnect events.  We poll here instead and use WiFi.reconnect()
        // which calls esp_wifi_connect() directly.
        // Respects the autoReconnect flag (disabled during motion per ).
        if (WiFi.getAutoReconnect() && !_sta_got_ip) {
            // : elapsed time, not a stored deadline. millis() wraps after
            // ~49.7 days, and a deadline left over from before a long
            // connected spell (over ~24.8 days) would read as far in the future.
            static bool     attempted       = false;
            static uint32_t lastReconnectAt = 0;
            const uint32_t  now             = millis();
            if (!attempted || now - lastReconnectAt >= 10000) {
                attempted       = true;
                lastReconnectAt = now;
                if (WiFi.getMode() & WIFI_MODE_STA) {
                    log_info("WiFi: attempting reconnect");
                    WiFi.reconnect();
                }
            }
        }
    }

    // Used by js/scanwifidlg.js
    Error WiFiConfig::listAPs(char* parameter, AuthenticationLevel auth_level, Channel& out) {  // ESP410
        JSONencoder j(true, &out);
        j.begin();
        j.begin_array("AP_LIST");
        // Scan is triggered on demand — the first call returns an empty
        // list and kicks off an async scan; subsequent calls return results.
        int n = WiFi.scanComplete();
        switch (n) {
            case -2:                      // Scan not triggered
                WiFi.scanNetworks(true);  // Begin async scan
                break;
            case -1:  // Scan in progress
                break;
            default:
                for (int i = 0; i < n; ++i) {
                    j.begin_object();
                    j.member("SSID", WiFi.SSID(i).c_str());
                    j.member("SIGNAL", wifi_config.getSignal(WiFi.RSSI(i)));
                    j.member("IS_PROTECTED", WiFi.encryptionType(i) != WIFI_AUTH_OPEN);
                    //            j->member("IS_PROTECTED", WiFi.encryptionType(i) == WIFI_AUTH_OPEN ? "0" : "1");
                    j.end_object();
                }
                WiFi.scanDelete();
                // Restart the scan in async mode so new data will be available
                // when we ask again.
                n = WiFi.scanComplete();
                if (n == -2) {
                    WiFi.scanNetworks(true);
                }
                break;
        }
        j.end_array();
        j.end();
        return Error::Ok;
    }

    WiFiConfig::~WiFiConfig() { end(); }
}
#endif
