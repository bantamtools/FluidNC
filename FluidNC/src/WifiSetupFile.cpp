#include "WifiSetupFile.h"
#include "Machine/MachineConfig.h"
#include "WebUI/WifiConfig.h"
#include "OLED.h"
#include "SSD1306_I2C.h"
#include "Driver/sdmmc.h"
#include "NutsBolts.h"
#include "FsMutate.h"  // SD mutation wrappers and the mutation reservation (spec 8.3)
#include "WifiSetupFlow.h"     // the claim, the writes, the delete and the reboot, in order
#include "JobRecord.h"
#include "System.h"  // sys.state, for the flow's state check
#include <system_error>
#include <cstdio>
#include <cstring>
#include <Esp.h>

#ifdef ENABLE_WIFI

static const char* WIFI_SETUP_PATH = "/sd/wifi_setup.txt";

// Show a persistent OLED message. Uses popup_msg(s, 0) for persistent
// semantics (no auto-clear). check_wifi_setup_file() runs only on the polling
// task (CardDetectPin::update, from poll_gpios: no other task polls the pins
// outside homing, and XModem hands its post-pause poll to it), which is the OLED
// flusher: when this returns to it, its processDisplayRefresh() sends the frame
// one bounded page per pass ( D). Only reboot_on_click(), which blocks the
// polling task, flushes synchronously (flushNow); the other messages can be
// shown during a job ("machine busy"), where a whole-frame burst is not wanted.
static void wifi_setup_oled_msg(const char* msg) {
    if (config && config->_oled) {
        config->_oled->popup_msg(std::string(msg), 0);
    }
}

// Whole-frame push for a message the polling task will not get back to flush.
static void wifi_setup_oled_flush_now() {
    if (config && config->_oled) {
        SSD1306_I2C* ssd1306 = static_cast<SSD1306_I2C*>(config->_oled->_oled);
        if (ssd1306) {
            ssd1306->flushNow();
        }
    }
}

// Wait for enter button press (blocking, for use during boot)
static void wait_for_button_press() {
    if (!config || !config->_control) return;
    // Wait for button release first (in case it's held from boot)
    while (config->_control->enter_pressed()) {
        delay_ms(50);
    }
    // Wait for press
    while (!config->_control->enter_pressed()) {
        delay_ms(50);
    }
    // Wait for release
    while (config->_control->enter_pressed()) {
        delay_ms(50);
    }
}

// Reboot with OLED feedback
static void reboot_on_click() {
    wifi_setup_oled_flush_now();  // the "Click to restart" message: this blocks the poller
    wait_for_button_press();
    wifi_setup_oled_msg("Now Rebooting...");
    wifi_setup_oled_flush_now();
    ESP.restart();
    while (1) {}
}

// Trim leading/trailing whitespace in place, return pointer to trimmed start
static char* ws_trim(char* s) {
    while (*s == ' ' || *s == '\t') s++;
    char* end = s + strlen(s) - 1;
    while (end > s && (*end == ' ' || *end == '\t' || *end == '\n' || *end == '\r')) {
        *end = '\0';
        end--;
    }
    return s;
}

// The parsed file, gathered for WifiSetupFlow's ports (spec 2.9). Pointers
// reference check_wifi_setup_file's locals, which outlive apply().
struct ParsedWifiSetup {
    char*       mode_val;
    char*       ssid_val;
    char*       pass_val;
    char*       hostname_val;
    bool        has_hostname;
    bool        is_join;
    bool        is_hotspot;
    bool        is_off;
    bool        config_controls_mode;
};

// The NVS writes, under the flow's claim.
static void wifi_setup_write_settings(void* ctx) {
    const ParsedWifiSetup& f = *static_cast<ParsedWifiSetup*>(ctx);
    if (f.is_join) {
        WebUI::wifi_sta_ssid->setStringValue(f.ssid_val);
        WebUI::wifi_sta_password->setStringValue(f.pass_val);
        log_info("WiFi STA credentials updated from wifi_setup.txt");
        if (!f.config_controls_mode) {
            WebUI::wifi_mode->setStringValue((char*)"STA>AP");
            log_info("WiFi mode set to Fallback");
        }
    } else if (f.is_hotspot) {
        WebUI::wifi_ap_ssid->setStringValue(f.ssid_val);
        WebUI::wifi_ap_password->setStringValue(f.pass_val);
        log_info("WiFi AP credentials updated from wifi_setup.txt");
        if (!f.config_controls_mode) {
            WebUI::wifi_mode->setStringValue((char*)"AP");
            log_info("WiFi mode set to AP");
        }
    } else if (f.is_off) {
        if (!f.config_controls_mode) {
            // Save current mode for restore-on-toggle before turning off
            int8_t currentMode = WebUI::wifi_mode->get();
            if (currentMode != 0 && currentMode != WebUI::wifi_on_mode->get()) {
                const char* modeStr = "STA>AP";  // default
                switch (currentMode) {
                    case 1: modeStr = "STA"; break;
                    case 2: modeStr = "AP"; break;
                    case 3: modeStr = "STA>AP"; break;
                }
                WebUI::wifi_on_mode->setStringValue((char*)modeStr);
            }
            WebUI::wifi_mode->setStringValue((char*)"Off");
            log_info("WiFi mode set to Off");
        }
    }

    if (f.has_hostname) {
        // Log the value only if the hostname setting's checker accepted it
        // (letters, digits and '-'), never raw card text.
        if (WebUI::wifi_hostname->setStringValue(f.hostname_val) == Error::Ok) {
            log_info("WiFi hostname set from wifi_setup.txt: " << f.hostname_val);
        } else {
            log_warn("wifi_setup.txt: hostname not accepted");
        }
    }
}

static void wifi_setup_delete_file(void*) {
    std::error_code remove_ec;
    if (fsmut::remove(WIFI_SETUP_PATH, remove_ec) && !remove_ec) {
        log_info("wifi_setup.txt deleted from SD card");
    } else if (fsmut::refused(remove_ec)) {
        log_warn("Failed to delete wifi_setup.txt: pinned for a job or reservations full");  // spec 8.3
    } else {
        log_warn("Failed to delete wifi_setup.txt");
    }
}

// False only for "mode off and config already has WiFi off".
static bool wifi_setup_restart_needed(void* ctx) {
    const ParsedWifiSetup& f = *static_cast<ParsedWifiSetup*>(ctx);
    return !(f.is_off && config->_wifiMode == 0);
}

static void wifi_setup_message(void*, const char* text) {
    wifi_setup_oled_msg(text);
}

static State wifi_setup_machine_state(void*) {
    return sys.state;
}

// Show the appropriate message and reboot on click (never returns).
static void wifi_setup_reboot(void* ctx) {
    const ParsedWifiSetup& f = *static_cast<ParsedWifiSetup*>(ctx);
    if (f.is_off) {
        if (f.config_controls_mode) {
            wifi_setup_oled_msg("Wi-Fi off requested, but mode is locked by config. Click to restart.");
        } else {
            wifi_setup_oled_msg("Wi-Fi set to off. Click to restart.");
        }
    } else if (config->_wifiMode == 0) {
        wifi_setup_oled_msg("Wi-Fi credentials saved. Wi-Fi is disabled by config. Click to restart.");
    } else if (f.config_controls_mode) {
        // Check if credentials match the enforced mode
        bool mode_matches = (f.is_join && (config->_wifiMode == 1 || config->_wifiMode == 3)) ||
                            (f.is_hotspot && (config->_wifiMode == 2 || config->_wifiMode == 3));
        if (mode_matches) {
            wifi_setup_oled_msg("Wi-Fi credentials updated. Click to restart.");
        } else if (f.is_join) {
            wifi_setup_oled_msg("STA credentials saved (config uses AP). Click to restart.");
        } else {
            wifi_setup_oled_msg("AP credentials saved (config uses STA). Click to restart.");
        }
    } else {
        // Config -1, join or hotspot
        if (f.is_join) {
            wifi_setup_oled_msg("Wi-Fi network credentials updated. Click to restart.");
        } else {
            wifi_setup_oled_msg("Wi-Fi hotspot credentials updated. Click to restart.");
        }
    }
    reboot_on_click();
}

void check_wifi_setup_file() {
    // SD card must be mounted
    if (!sd_card_is_present()) return;

    // Check if file exists
    FILE* file = fopen(WIFI_SETUP_PATH, "r");
    if (!file) return;

    log_info("wifi_setup.txt detected on SD card");

    // Parse the file
    char line[96];
    char mode_val[16] = {0};
    char ssid_val[33] = {0};   // max SSID is 32 chars
    char pass_val[64] = {0};   // max WiFi password is 63 chars
    char hostname_val[33] = {0};
    bool has_mode = false;
    bool has_ssid = false;
    bool has_password = false;
    bool has_hostname = false;
    bool parse_error = false;
    char error_msg[80] = {0};
    int  line_no   = 0;
    int  mode_line = 0;

    while (fgets(line, sizeof(line), file)) {
        ++line_no;
        char* trimmed = ws_trim(line);
        if (trimmed[0] == '\0') continue;  // skip blank lines

        // Find the colon separator
        char* colon = strchr(trimmed, ':');
        if (!colon) {
            snprintf(error_msg, sizeof(error_msg), "wifi_setup.txt: bad line format");
            parse_error = true;
            break;
        }

        // Split key and value
        *colon = '\0';
        char* key = ws_trim(trimmed);
        char* value = ws_trim(colon + 1);

        if (strcmp(key, "mode") == 0) {
            strncpy(mode_val, value, sizeof(mode_val) - 1);
            has_mode  = true;
            mode_line = line_no;
        } else if (strcmp(key, "ssid") == 0) {
            strncpy(ssid_val, value, sizeof(ssid_val) - 1);
            has_ssid = true;
        } else if (strcmp(key, "password") == 0) {
            strncpy(pass_val, value, sizeof(pass_val) - 1);
            has_password = true;
        } else if (strcmp(key, "hostname") == 0) {
            strncpy(hostname_val, value, sizeof(hostname_val) - 1);
            has_hostname = true;
        } else {
            snprintf(error_msg, sizeof(error_msg), "wifi_setup.txt: unknown key on line %d", line_no);
            parse_error = true;
            break;
        }
    }
    fclose(file);

    // Validate
    if (parse_error) {
        log_error(error_msg);
        wifi_setup_oled_msg(error_msg);
        return;  // file preserved
    }

    if (!has_mode) {
        log_error("wifi_setup.txt: missing 'mode'");
        wifi_setup_oled_msg("wifi_setup.txt: missing 'mode'");
        return;
    }

    // Determine mode
    bool is_join = (strcmp(mode_val, "join") == 0);
    bool is_hotspot = (strcmp(mode_val, "hotspot") == 0);
    bool is_off = (strcmp(mode_val, "off") == 0);

    if (!is_join && !is_hotspot && !is_off) {
        char msg[80];
        snprintf(msg, sizeof(msg), "wifi_setup.txt: invalid mode on line %d", mode_line);
        log_error(msg);
        wifi_setup_oled_msg(msg);
        return;
    }

    // For join/hotspot, ssid and password lines are required
    if ((is_join || is_hotspot) && !has_ssid) {
        log_error("wifi_setup.txt: missing 'ssid'");
        wifi_setup_oled_msg("wifi_setup.txt: missing 'ssid'");
        return;
    }
    if ((is_join || is_hotspot) && !has_password) {
        log_error("wifi_setup.txt: missing 'password'");
        wifi_setup_oled_msg("wifi_setup.txt: missing 'password'");
        return;
    }
    if ((is_join || is_hotspot) && strlen(ssid_val) == 0) {
        log_error("wifi_setup.txt: ssid cannot be empty");
        wifi_setup_oled_msg("wifi_setup.txt: ssid is empty");
        return;
    }
    if (has_hostname && strlen(hostname_val) == 0) {
        log_error("wifi_setup.txt: hostname cannot be empty");
        wifi_setup_oled_msg("wifi_setup.txt: hostname is empty");
        return;
    }

    // --- File parsed successfully ---

    bool config_controls_mode = (config->_wifiMode >= 0);

    // Not applied while the machine is busy (the setters check Idle only, and
    // Idle moments inside a job are not safe). WifiSetupFlow claims the operation
    // slot first, then checks the state (Idle, Alarm or ConfigAlarm); a refusal
    // shows the busy text and the file stays for the next insert.
    ParsedWifiSetup parsed {
        .mode_val = mode_val,
        .ssid_val = ssid_val,
        .pass_val = pass_val,
        .hostname_val = hostname_val,
        .has_hostname = has_hostname,
        .is_join = is_join,
        .is_hotspot = is_hotspot,
        .is_off = is_off,
        .config_controls_mode = config_controls_mode,
    };

    WifiSetupFlow::Ports ports {
        .ctx           = &parsed,
        .writeSettings = wifi_setup_write_settings,
        .deleteFile    = wifi_setup_delete_file,
        .restartNeeded = wifi_setup_restart_needed,
        .message       = wifi_setup_message,
        .rebootOnClick = wifi_setup_reboot,
        .machineState  = wifi_setup_machine_state,
    };
    if (WifiSetupFlow::apply(JobRec::instance(), ports) == WifiSetupFlow::Outcome::RefusedBusy) {
        log_warn("wifi_setup.txt: not applied while the machine is busy; reinsert the card when idle");
        return;  // file preserved
    }
    // Only AppliedNoRestart returns on the device (Restarting reboots inside apply).
    wifi_setup_oled_msg("Wi-Fi is already disabled by config.");
}

#else
// No WiFi support compiled in
void check_wifi_setup_file() {}
#endif
