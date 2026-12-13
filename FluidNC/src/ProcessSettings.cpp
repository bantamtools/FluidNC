// Copyright (c) 2020 Mitch Bradley
// Use of this source code is governed by a GPLv3 license that can be found in the LICENSE file.

#include "Settings.h"
#include "LocalOnlyRules.h"
#include "Pairing/ResetRules.h"

#include "Machine/MachineConfig.h"
#include "Configuration/RuntimeSetting.h"
#include "Configuration/BootOnlyKeys.h"
#include "Configuration/AfterParse.h"
#include "Configuration/Validator.h"
#include "Configuration/ParseException.h"
#include "Machine/Axes.h"
#include "Regex.h"
#include "WebUI/Authentication.h"
#include "WebUI/WifiConfig.h"
#include "Report.h"
#include "MotionControl.h"
#include "System.h"
#include "Limits.h"               // homingAxes
#include "SettingsDefinitions.h"  // build_info
#include "Protocol.h"             // LINE_BUFFER_SIZE
#include "UartChannel.h"          // Uart0.write()
#include "FileStream.h"           // FileStream()
#include "FsMutate.h"             // SD mutation wrappers and the mutation reservation (spec 8.3)
#include "UploadRefusalRules.h"  // configDumpAllowed (D3), uploadAllowed
#include "JobRecord.h"            // job record and slot
#include "SlotClassRules.h"       // the line route (spec 2.2, 2.5)
#include "MacroSlot.h"            // a macro's held claim (spec 2.4.1)
#include "UsbJobs.h"              // $Job/Start, $Job/Status (spec 4.1, 4.2)
#include "UsbInfo.h"              // $Api/Info (spec 7.2)
#include "SyncRules.h"            // $Sync=<nonce> (design 2)
#include "Machine/Macros.h"       // runMacroClaimed
#include <optional>
#include "MediaGen.h"             // BlindHandoff: XModem pauses polling (spec 6.2)
#include "FileStreamRules.h"      // isSdPath: only an SD target reserves the card (PD10)
#include "xmodem.h"               // xmodemReceive(), xmodemTransmit()
#include "OLED.h"
#include "OledDump.h"             // oleddump::rowToHex()
#include "NutsBolts.h"            // delay_ms()
#include "GCode.h"  //  reemit_pause_instruction()
#include "StartupLog.h"           // startupLog
#include "Driver/fluidnc_gpio.h"  // gpio_dump()
#include <esp_heap_caps.h>        // heap_caps_get_largest_free_block() for $Heap
#ifdef USE_SDMMC
#include "Driver/sdmmc.h"         // sd_populate_files_menu()
#else
#include "Driver/sdspi.h"         // sd_populate_files_menu()
#endif
#include "SDMenuEvents.h"          // sd_files_added()

#include "FluidPath.h"
#include "HashFS.h"

#include <Arduino.h>              // millis()

#include <cstdint>
#include "Pairing/PairCommands.h"
#include <cstdio>
#include <cstring>
#include <map>
#include <memory>
#include <optional>
#include <new>
#include <filesystem>
#include <string>

// WG Readable and writable as guest
// WU Readable and writable as user and admin
// WA Readable as user and admin, writable as admin

// If authentication is disabled, auth_level will be LEVEL_ADMIN
static bool auth_failed(Word* w, const char* value, WebUI::AuthenticationLevel auth_level) {
    permissions_t permissions = w->getPermissions();
    switch (auth_level) {
        case WebUI::AuthenticationLevel::LEVEL_ADMIN:  // Admin can do anything
            return false;                              // Nothing is an Admin auth fail
        case WebUI::AuthenticationLevel::LEVEL_GUEST:  // Guest can only access open settings
            return permissions != WG;                  // Anything other than RG is Guest auth fail
        case WebUI::AuthenticationLevel::LEVEL_USER:   // User is complicated...
            if (!value) {                              // User can read anything
                return false;                          // No read is a User auth fail
            }
            return permissions == WA;                  // User cannot write WA
        default:
            return true;
    }
}

// The one gate for the name, compatible-name and command branches of
// do_command_or_setting: the permission check first, then the local-only rule.
// Logs a local-only refusal to the requester. Returns true when refused.
static bool access_refused(Word* w, bool isCommand, const char* value, WebUI::AuthenticationLevel auth_level, Channel& out) {
    if (auth_failed(w, value, auth_level)) {
        return true;
    }
    if (LocalOnlyRules::refuseWrite(out.isLocal(), w->isLocalOnly(), isCommand, value != nullptr)) {
        if (isCommand) {
            log_error_to(out, w->getName() << " can be run only at the machine or over USB.");
        } else {
            log_error_to(out, w->getName() << " can be changed only at the machine or over USB.");
        }
        return true;
    }
    // Config/Filename names the file load_file opens from flash; a card path
    // there would read the card at the next load. `value` is already URI
    // decoded: it is the string that gets stored.
    if (w == config_filename && value != nullptr &&
        LocalOnlyRules::refuseConfigFilename(out.isLocal(), canonicalPath(value, localfsName).c_str())) {
        log_error_to(out, "Card files can be read only over USB.");
        return true;
    }
    return false;
}

// Replace GRBL realtime characters with the corresponding URI-style
// escape sequence.
static std::string uriEncodeGrblCharacters(const char* clear) {
    std::string escaped;
    char        c;
    while ((c = *clear++) != '\0') {
        switch (c) {
            case '%':  // The escape character itself
                escaped += "%25";
                break;
            case '!':  // Cmd::FeedHold
                escaped += "%21";
                break;
            case '?':  // Cmd::StatusReport
                escaped += "%3F";
                break;
            case '~':  // Cmd::CycleStart
                escaped += "%7E";
                break;
            default:
                escaped += c;
                break;
        }
    }
    return escaped;
}

// Replace URI-style escape sequences like %HH with the character
// corresponding to the hex number HH.  This works with any escaped
// characters, not only those that are special to Grbl
static char* uriDecode(const char* s) {
    const int   dlen = 100;
    static char decoded[dlen + 1];
    char*       out = decoded;
    char        c;
    while ((c = *s++) != '\0') {
        if (c == '%') {
            if (strlen(s) < 2) {
                log_error("Bad % encoding - too short");
                goto done;
            }
            char escstr[3];
            escstr[0] = *s++;
            escstr[1] = *s++;
            escstr[2] = '\0';
            char*   endptr;
            uint8_t esc = strtol(escstr, &endptr, 16);
            if (endptr != &escstr[2]) {
                log_error("Bad % encoding - not hex");
                goto done;
            }
            c = (char)esc;
        }
        if ((out - decoded) == dlen) {
            log_error("String value too long");
            goto done;
        }
        *out++ = c;
    }
done:
    *out = '\0';
    return decoded;
}

static void show_setting(const char* name, const char* value, const char* description, Channel& out) {
    LogStream s(out, "$");
    s << name << "=" << uriEncodeGrblCharacters(value);
    if (description) {
        s << "    ";
        s << description;
    }
}

bool settings_restore(uint8_t restore_flag, bool channelIsLocal) {
    bool offsetsSaved = true;
    if (restore_flag & SettingsRestore::Wifi) {
        WebUI::wifi_config.reset_settings(channelIsLocal);
    }

    if (restore_flag & SettingsRestore::Defaults) {
        bool restore_startup = restore_flag & SettingsRestore::StartupLines;
        Pairing::ResetRules::resetWords(
            channelIsLocal,
            Setting::List,
            [](Setting* s) { return !s->getDescription(); },
            [restore_startup](Setting* s) {
                const char* name = s->getName();
                if (restore_startup) {                                                      // all settings get restored
                    s->setDefault();
                } else if ((strcmp(name, "Line0") != 0) && (strcmp(name, "Line1") != 0)) {  // non startup settings get restored
                    s->setDefault();
                }
            });
        log_info("Settings reset done");
    }
    if (restore_flag & SettingsRestore::Parameters) {
        offsetsSaved = coords_reset_all(coords, CoordIndex::End);
        coords[gc_state.modal.coord_select]->get(gc_state.coord_system);
        report_wco_counter = 0;  // force next report to include WCO
        if (!offsetsSaved) {
            log_error("Position offsets reset in RAM, but not all were saved to flash; a stored offset may return after a restart");
        }
    }
    log_info("Position offsets reset done");
    return offsetsSaved;
}

// Get settings values from non volatile storage into memory
static void load_settings() {
    for (Setting* s : Setting::List) {
        s->load();
    }
}

extern void make_settings();
extern void make_user_commands();

namespace WebUI {
    extern void make_web_settings();
}

void settings_init() {
    make_settings();
    WebUI::make_web_settings();
    load_settings();
}

static Error show_help(const char* value, WebUI::AuthenticationLevel auth_level, Channel& out) {
    log_to(out, "HLP:", "$$ $+ $# $S $L $G $I $N $x=val $Nx=line $J=line $SLP $C $X $H $F $E=err ~ ! ? ctrl-x");
    return Error::Ok;
}

static Error report_gcode(const char* value, WebUI::AuthenticationLevel auth_level, Channel& out) {
    report_gcode_modes(out);
    return Error::Ok;
}

static void show_settings(Channel& out, type_t type) {
    for (Setting* s : Setting::List) {
        if (s->getType() == type && s->getGrblName()) {
            // The following test could be expressed more succinctly with XOR,
            // but is arguably clearer when written out
            show_setting(s->getGrblName(), s->getCompatibleValue(), NULL, out);
        }
    }
}
static Error report_normal_settings(const char* value, WebUI::AuthenticationLevel auth_level, Channel& out) {
    // $$ is the GRBL settings dump senders parse, longer than the output
    // queue: hold it so no setting line is dropped (BT_SVG ).
    OutputQueue::ReplyHold::Scope hold(out.replyHold(), reply_hold_owner());
    show_settings(out, GRBL);  // GRBL non-axis settings
    return Error::Ok;
}
static Error list_grbl_names(const char* value, WebUI::AuthenticationLevel auth_level, Channel& out) {
    for (Setting* setting : Setting::List) {
        const char* gn = setting->getGrblName();
        if (gn) {
            log_to(out, "$", gn << " => $" << setting->getName());
        }
    }
    return Error::Ok;
}
static Error list_settings(const char* value, WebUI::AuthenticationLevel auth_level, Channel& out) {
    for (Setting* s : Setting::List) {
        const char* displayValue = auth_failed(s, value, auth_level) ? "<Authentication required>" : s->getStringValue();
        if (s->getType() != PIN) {
            show_setting(s->getName(), displayValue, NULL, out);
        }
    }
    return Error::Ok;
}
static Error list_changed_settings(const char* value, WebUI::AuthenticationLevel auth_level, Channel& out) {
    for (Setting* s : Setting::List) {
        const char* value = s->getStringValue();
        if (!auth_failed(s, value, auth_level) && strcmp(value, s->getDefaultString())) {
            if (s->getType() != PIN) {
                show_setting(s->getName(), value, NULL, out);
            }
        }
    }
    log_to(out, "(Passwords not shown)");
    return Error::Ok;
}
static Error list_commands(const char* value, WebUI::AuthenticationLevel auth_level, Channel& out) {
    for (Command* cp : Command::List) {
        const char* name    = cp->getName();
        const char* oldName = cp->getGrblName();
        LogStream   s(out, "$");
        s << name;
        if (oldName) {
            s << " or $" << oldName;
        }
        const char* description = cp->getDescription();
        if (description) {
            s << " =" << description;
        }
    }
    return Error::Ok;
}
static Error toggle_check_mode(const char* value, WebUI::AuthenticationLevel auth_level, Channel& out) {
    if (sys.state == State::ConfigAlarm) {
        return Error::ConfigurationInvalid;
    }

    // Perform reset when toggling off. Check g-code mode should only work when
    // idle and ready, regardless of alarm locks. This is mainly to keep things
    // simple and consistent.
    if (sys.state == State::CheckMode) {
        log_debug("Check mode");
        mc_reset();
        report_feedback_message(Message::Disabled);
    } else {
        if (sys.state != State::Idle) {
            return Error::IdleError;  // Requires no alarm mode.
        }
        sys.state = State::CheckMode;
        report_feedback_message(Message::Enabled);
    }
    return Error::Ok;
}
static Error isStuck() {
    // Block if a control pin is stuck on
    if (config->_control->safety_door_ajar()) {
        rtAlarm = ExecAlarm::ControlPin;
        return Error::CheckDoor;
    }
    // Skip stuck alarm if enter pressed (long press)
    if (config->_control->enter_pressed()) {
        return Error::Ok;
    }
    if (config->_control->stuck()) {
        log_info("Control pins:" << config->_control->report_status());
        rtAlarm = ExecAlarm::ControlPin;
        return Error::CheckControlPins;
    }
    return Error::Ok;
}
// The unlock ($X), shared by the $X command and the API start's unlock, which runs it on the
// protocol task (Protocol.cpp protocol_service_api_unlock; audit 2026-12-13 finding ).
Error alarm_unlock() {
    if (sys.state == State::ConfigAlarm) {
        return Error::ConfigurationInvalid;
    }
    if (sys.state == State::Alarm) {
        Error err = isStuck();
        if (err != Error::Ok) {
            return err;
        }
        report_feedback_message(Message::AlarmUnlock);
        sys.state = State::Idle;

        // Don't run startup script. Prevents stored moves in startup from causing accidents.
    }  // Otherwise, no effect.
    return Error::Ok;
}
static Error disable_alarm_lock(const char* value, WebUI::AuthenticationLevel auth_level, Channel& out) {
    return alarm_unlock();
}
static Error report_ngc(const char* value, WebUI::AuthenticationLevel auth_level, Channel& out) {
    report_ngc_parameters(out);
    return Error::Ok;
}
static Error home(AxisMask axisMask) {
    if (axisMask != Machine::Homing::AllCycles) {  // if not AllCycles we need to make sure the cycle is not prohibited
        // if there is a cycle it is the axis from $H<axis>
        auto n_axis = config->_axes->_numberAxis;
        for (int axis = 0; axis < n_axis; axis++) {
            if (bitnum_is_true(axisMask, axis)) {
                auto axisConfig     = config->_axes->_axis[axis];
                auto homing_allowed = axisConfig->_homing->_allow_single_axis;
                if (!homing_allowed)
                    return Error::SingleAxisHoming;
            }
        }
    }

    if (sys.state == State::ConfigAlarm) {
        return Error::ConfigurationInvalid;
    }
    if (!Machine::Axes::homingMask) {
        return Error::SettingDisabled;
    }

    if (config->_control->safety_door_ajar()) {
        return Error::CheckDoor;  // Block if safety door is ajar.
    }

    Machine::Homing::run_cycles(axisMask);

    do {
        protocol_execute_realtime();
    } while (sys.state == State::Homing);

    settings_execute_startup();

    return Error::Ok;
}
static Error home_all(const char* value, WebUI::AuthenticationLevel auth_level, Channel& out) {
    AxisMask requestedAxes = Machine::Homing::AllCycles;
    auto     retval        = Error::Ok;

    // value can be a list of cycle numbers like "21", which will run homing cycle 2 then cycle 1,
    // or a list of axis names like "XZ", which will home the X and Z axes simultaneously
    if (value) {
        int ndigits = 0;
        for (int i = 0; i < strlen(value); i++) {
            char cycleName = value[i];
            if (isdigit(cycleName)) {
                if (!Machine::Homing::axis_mask_from_cycle(cycleName - '0')) {
                    log_error("No axes for homing cycle " << cycleName);
                    return Error::InvalidValue;
                }
                ++ndigits;
            }
        }
        if (ndigits) {
            if (ndigits != strlen(value)) {
                log_error("Invalid homing cycle list");
                return Error::InvalidValue;
            } else {
                for (int i = 0; i < strlen(value); i++) {
                    char cycleName = value[i];
                    requestedAxes  = Machine::Homing::axis_mask_from_cycle(cycleName - '0');
                    retval         = home(requestedAxes);
                    if (retval != Error::Ok) {
                        return retval;
                    }
                }
                return retval;
            }
        }
        if (!config->_axes->namesToMask(value, requestedAxes)) {
            return Error::InvalidValue;
        }
    }

    return home(requestedAxes);
}

static Error home_x(const char* value, WebUI::AuthenticationLevel auth_level, Channel& out) {
    return home(bitnum_to_mask(X_AXIS));
}
static Error home_y(const char* value, WebUI::AuthenticationLevel auth_level, Channel& out) {
    return home(bitnum_to_mask(Y_AXIS));
}
static Error home_z(const char* value, WebUI::AuthenticationLevel auth_level, Channel& out) {
    return home(bitnum_to_mask(Z_AXIS));
}
static Error home_a(const char* value, WebUI::AuthenticationLevel auth_level, Channel& out) {
    return home(bitnum_to_mask(A_AXIS));
}
static Error home_b(const char* value, WebUI::AuthenticationLevel auth_level, Channel& out) {
    return home(bitnum_to_mask(B_AXIS));
}
static Error home_c(const char* value, WebUI::AuthenticationLevel auth_level, Channel& out) {
    return home(bitnum_to_mask(C_AXIS));
}
static std::string limit_set(uint32_t mask) {
    const char* motor0AxisName = "xyzabc";
    std::string s;
    for (int axis = 0; axis < MAX_N_AXIS; axis++) {
        s += bitnum_is_true(mask, Machine::Axes::motor_bit(axis, 0)) ? char(motor0AxisName[axis]) : ' ';
    }
    const char* motor1AxisName = "XYZABC";
    for (int axis = 0; axis < MAX_N_AXIS; axis++) {
        s += bitnum_is_true(mask, Machine::Axes::motor_bit(axis, 1)) ? char(motor1AxisName[axis]) : ' ';
    }
    return s;
}
static Error show_limits(const char* value, WebUI::AuthenticationLevel auth_level, Channel& out) {
    log_to(out, "Send ! to exit");
    log_to(out, "Homing Axes : ", limit_set(Machine::Axes::homingMask));
    log_to(out, "Limit Axes : ", limit_set(Machine::Axes::limitMask));
    log_to(out, "  PosLimitPins NegLimitPins Probe");

    const TickType_t interval = 500;
    TickType_t       limit    = xTaskGetTickCount();
    runLimitLoop              = true;
    do {
        TickType_t thisTime = xTaskGetTickCount();
        if (((long)(thisTime - limit)) > 0) {
            log_to(out,
                   ": ",
                   limit_set(Machine::Axes::posLimitMask)
                       << " " << limit_set(Machine::Axes::negLimitMask) << (config->_probe->get_state() ? " P" : ""));
            limit = thisTime + interval;
        }
        vTaskDelay(1);
        protocol_handle_events();
    } while (runLimitLoop);
    log_to(out, "");
    return Error::Ok;
}
static Error go_to_sleep(const char* value, WebUI::AuthenticationLevel auth_level, Channel& out) {
    protocol_send_event(&sleepEvent);
    return Error::Ok;
}
static Error get_report_build_info(const char* value, WebUI::AuthenticationLevel auth_level, Channel& out) {
    if (!value) {
        // $I: the host reads its [VER:] line to identify the firmware (BT_SVG ).
        OutputQueue::ReplyHold::Scope hold(out.replyHold(), reply_hold_owner());
        report_build_info(build_info->get(), out);
        //  Studio's reconnect probe sends `$I` alongside `?`; re-emit the
        // cached pause instruction so a mid-pause reconnect recovers it. Self-gated.
        reemit_pause_instruction();
        return Error::Ok;
    }
    return Error::InvalidStatement;
}
static Error report_startup_lines(const char* value, WebUI::AuthenticationLevel auth_level, Channel& out) {
    for (int i = 0; i < config->_macros->n_startup_lines; i++) {
        log_to(out, "$N", i << "=" << config->_macros->startup_line(i));
    }
    return Error::Ok;
}

std::map<const char*, uint8_t, cmp_str> restoreCommands = {
    { "$", SettingsRestore::Defaults },   { "settings", SettingsRestore::Defaults },
    { "#", SettingsRestore::Parameters }, { "gcode", SettingsRestore::Parameters },
    { "*", SettingsRestore::All },        { "all", SettingsRestore::All },
    { "@", SettingsRestore::Wifi },       { "wifi", SettingsRestore::Wifi },
};
static Error restore_settings(const char* value, WebUI::AuthenticationLevel auth_level, Channel& out) {
    if (!value) {
        return Error::InvalidStatement;
    }
    auto it = restoreCommands.find(value);
    if (it == restoreCommands.end()) {
        return Error::InvalidStatement;
    }
    // A coordinate default that was not persisted is reported (final fix wave A5).
    if (!settings_restore(it->second, out.isLocal())) {
        return Error::NvsSetFailed;
    }
    return Error::Ok;
}

static Error showState(const char* value, WebUI::AuthenticationLevel auth_level, Channel& out) {
    const char* name;
    const State state = sys.state;
    auto        it    = StateName.find(state);
    name              = it == StateName.end() ? "<invalid>" : it->second;

    log_to(out, "State ", int(state) << " (" << name << ")");
    return Error::Ok;
}

static Error doJog(const char* value, WebUI::AuthenticationLevel auth_level, Channel& out) {
    if (sys.state == State::ConfigAlarm) {
        return Error::ConfigurationInvalid;
    }

    // For jogging, you must give gc_execute_line() a line that
    // begins with $J=.  There are several ways we can get here,
    // including  $J, $J=xxx, [J]xxx.  For any form other than
    // $J without =, we reconstruct a $J= line for gc_execute_line().
    if (!value) {
        return Error::InvalidStatement;
    }
    char jogLine[LINE_BUFFER_SIZE];
    strcpy(jogLine, "$J=");
    strcat(jogLine, value);
    return gc_execute_line(jogLine);
}

static const char* alarmString(ExecAlarm alarmNumber) {
    auto it = AlarmNames.find(alarmNumber);
    return it == AlarmNames.end() ? NULL : it->second;
}

static Error listAlarms(const char* value, WebUI::AuthenticationLevel auth_level, Channel& out) {
    if (sys.state == State::ConfigAlarm) {
        log_to(out, "Configuration alarm is active. Check the boot messages for 'ERR'.");
    } else if (rtAlarm != ExecAlarm::None) {
        log_to(out, "Active alarm: ", int(rtAlarm) << " (" << alarmString(rtAlarm));
    }
    if (value) {
        char*   endptr      = NULL;
        uint8_t alarmNumber = uint8_t(strtol(value, &endptr, 10));
        if (*endptr) {
            log_to(out, "Malformed alarm number: ", value);
            return Error::InvalidValue;
        }
        const char* alarmName = alarmString(static_cast<ExecAlarm>(alarmNumber));
        if (alarmName) {
            log_to(out, "", alarmNumber << ": " << alarmName);
            return Error::Ok;
        } else {
            log_to(out, "Unknown alarm number: ", alarmNumber);
            return Error::InvalidValue;
        }
    }

    for (auto it = AlarmNames.begin(); it != AlarmNames.end(); it++) {
        log_to(out, "", static_cast<int>(it->first) << ": " << it->second);
    }
    return Error::Ok;
}

const char* errorString(Error errorNumber) {
    auto it = ErrorNames.find(errorNumber);
    return it == ErrorNames.end() ? NULL : it->second;
}

static Error listErrors(const char* value, WebUI::AuthenticationLevel auth_level, Channel& out) {
    if (value) {
        char* endptr      = NULL;
        int   errorNumber = strtol(value, &endptr, 10);
        if (*endptr) {
            log_to(out, "Malformed error number: ", value);
            return Error::InvalidValue;
        }
        const char* errorName = errorString(static_cast<Error>(errorNumber));
        if (errorName) {
            log_to(out, "", errorNumber << ": " << errorName);
            return Error::Ok;
        } else {
            log_to(out, "Unknown error number: ", errorNumber);
            return Error::InvalidValue;
        }
    }

    for (auto it = ErrorNames.begin(); it != ErrorNames.end(); it++) {
        log_to(out, "", static_cast<int>(it->first) << ": " << it->second);
    }
    return Error::Ok;
}

static Error motor_control(const char* value, bool disable) {
    if (sys.state == State::ConfigAlarm) {
        return Error::ConfigurationInvalid;
    }

    while (value && isspace(*value)) {
        ++value;
    }
    if (!value || *value == '\0') {
        log_info((disable ? "Dis" : "En") << "abling all motors");
        config->_axes->set_disable(disable);
        return Error::Ok;
    }

    auto axes = config->_axes;

    if (axes->_sharedStepperDisable.defined()) {
        log_error("Cannot " << (disable ? "dis" : "en") << "able individual axes with a shared disable pin");
        return Error::InvalidStatement;
    }

    for (int i = 0; i < config->_axes->_numberAxis; i++) {
        char axisName = axes->axisName(i);

        if (strchr(value, axisName) || strchr(value, tolower(axisName))) {
            log_info((disable ? "Dis" : "En") << "abling " << axisName << " motors");
            axes->set_disable(i, disable);
        }
    }
    return Error::Ok;
}
static Error motor_disable(const char* value, WebUI::AuthenticationLevel auth_level, Channel& out) {
    return motor_control(value, true);
}

static Error motor_enable(const char* value, WebUI::AuthenticationLevel auth_level, Channel& out) {
    return motor_control(value, false);
}

static Error motors_init(const char* value, WebUI::AuthenticationLevel auth_level, Channel& out) {
    config->_axes->config_motors();
    return Error::Ok;
}

static Error macros_run(const char* value, WebUI::AuthenticationLevel auth_level, Channel& out) {
    if (value) {
        log_info("Running macro " << *value);
        size_t macro_num = (*value) - '0';
        if (!runMacroClaimed(macro_num)) {
            log_error("Macro can only be used in idle state");
            return Error::IdleError;
        }
        return Error::Ok;
    }
    log_error("$Macros/Run requires a macro number argument");
    return Error::InvalidStatement;
}

// The $XR command checker (true refuses it with error 8, IdleError). XModem is
// the only file transfer over USB, telnet or websocket; like the v1 SD upload
// it is refused while a job runs (owner decision 2026-10-02). The Idle moments
// inside a job are excluded by the line's own slot claim (a Change/File claim
// taken at dispatch, spec 2.4), so the checker reads the machine state only.
static bool xmodemReceiveRefused() {
    // A $XR line read from a job's own file takes the job-file route (no claim of its own), so
    // the slot is not enough: refuse while a job owns it.
    return !UploadRefusalRules::uploadAllowed(sys.state) || JobRec::instance().slotInfo().owner == JobRec::SlotOwner::Job;
}

// Spec 6.2 (R3-2): while polling is paused, no card-detect edge is
// seen, so this is a blind period. Its end belongs to the polling task
// (Task 22 fix round 1): this task never polls the pins itself, which
// would race the resumed poller and could run CardDetectPin's mount or
// unmount on two cores at once. Leaving the scope, on every path a throw
// included, first arms the handoff (detect_blind stays raised), then
// resumes polling; the poller's next unpaused pass polls the pins once
// and only then ends the blind period (Protocol.cpp polling_loop).
//
// L1 (spec 4.5): the pause takes effect only once the poller has acknowledged
// it (pollingParked), so a pass already under way cannot still read the
// transfer's channel (a receiver's CAN taken as Ctrl-X) or touch its queue
// while XModem drains it. The wait is bounded; a pass is far shorter. When
// the transfer ends, the channel's ingress goes back to line start: the bytes
// classified before it belong to no line.
struct XmodemPause {
    MediaGen::BlindHandoff blind;  // blindEnter() here
    Channel&               channel;
    explicit XmodemPause(Channel& ch) : channel(ch) {
        pollingParked = false;  // before the pause, so a stale acknowledgment cannot count
        pollingPaused = true;
        for (TickType_t waited = 0; !pollingParked.load() && waited < pdMS_TO_TICKS(100); ++waited) {
            vTaskDelay(1);
        }
        if (!pollingParked.load()) {
            // Debug only: a broadcast warning would go out on the transfer's channel.
            log_debug("XModem: input polling did not park within 100 ms");
        }
    }
    ~XmodemPause() {
        blind.handOff();  // before polling resumes
        channel.resetIngress();
        pollingPaused = false;
    }
};

static Error xmodem_receive(const char* value, WebUI::AuthenticationLevel auth_level, Channel& out) {
    if (!value || !*value) {
        value = "uploaded";
    }
    // The transfer holds the slot through the $XR line's own dispatch claim
    // (Change/File), which spans this whole call: no job is admitted meanwhile.
    // The file is owned by outfile, declared after the scope, so on every way
    // out, a throw included, the file is closed before the scope is released.
    // A small owner rather than std::unique_ptr: unique_ptr::reset's
    // unqualified swap is ambiguous with the Arduino core's swap for
    // FileStream* (an xtensa GCC 8 build error).
    struct OwnedFile {
        FileStream* f = nullptr;
        ~OwnedFile() { close(); }
        void close() {
            delete f;
            f = nullptr;
        }
        FileStream* operator->() const { return f; }
    };
    // Spec 8.3 (Task 30): the file's own mutation reservation, held from before
    // the open until the file is closed and, on a failure, removed. Its release
    // drops the path's upload-cache entry.
    std::optional<fsmut::WriteScope> scope;
    OwnedFile                        outfile;
    try {
        const std::string canonical = canonicalPath(value, "");
        if (FileStreamRules::isReservedScratchName(canonical.c_str())) {
            delay_ms(1000);   // Delay for FluidTerm to handle command echoing
            out.write(0x04);  // Cancel xmodem transfer with EOT
            log_info("XModem refused: " << canonical << " names a reserved scratch file");
            return Error::InvalidValue;  // ".part" names are firmware scratch (Task 6 fix round 1)
        }
        scope.emplace(canonical.c_str());
        if (!scope->ok()) {
            delay_ms(1000);   // Delay for FluidTerm to handle command echoing
            out.write(0x04);  // Cancel xmodem transfer with EOT
            log_info("XModem refused: " << canonical << " is pinned for a job or reservations full");
            return Error::IdleError;  // this site's busy refusal, as above
        }
        outfile.f = new FileStream(value, "w", *scope);
    } catch (...) {
        delay_ms(1000);   // Delay for FluidTerm to handle command echoing
        out.write(0x04);  // Cancel xmodem transfer with EOT
        log_info("Cannot open " << value);
        return Error::UploadFailed;
    }
    int size;
    {
        XmodemPause pause(out);
        xmodem_bytes_received = 0;
        bool oldCr    = out.setCr(false);

        // Activate busy screen for xmodem transfer
        if (config && config->_oled) {
            config->_oled->setBusy(BusyReason::FileUpload);
        }

        // Quiesce the output pipeline before the byte-exact XModem transfer .
        // A just-completed `$h` leaves a burst of broadcast log/status output that
        // output_loop is still flushing; flushing it (and its per-broadcast OLED
        // I2C render) concurrently with the transfer races on the shared USB channel
        // and crashes the firmware ("crash on Studio upload"). pollingPaused above
        // stops new autoreports; drain_messages() then waits until output_loop has
        // emptied the queue. The fixed delay_ms(1000) alone was not enough against a
        // homing-sized backlog.
        drain_messages();
        delay_ms(1000);  // Delay for FluidTerm to handle command echoing
        size = xmodemReceive(&out, outfile.f);

        // Clear busy screen
        if (config && config->_oled) {
            config->_oled->clearBusy(BusyReason::FileUpload);
        }

        out.setCr(oldCr);
    }
    if (size >= 0) {
        log_info("Received " << size << " bytes to file " << outfile->path());
    } else {
        log_info("Reception failed or was canceled");
    }
    std::filesystem::path fname = outfile->fpath();
    outfile.close();

    if (size < 0) {
        // Upload failed (wire error, cancel, or SD write failure): remove the
        // partial/corrupt file so it cannot be listed, run, or flagged
        // "recent". A truncated on-SD copy reported as a good upload was the
        // err-26 "no axis words" root cause .
        // Under the transfer's own scope: never refused (spec 8.3).
        std::error_code ec;
        if (scope->covers(fname)) {
            scope->remove(ec);
        } else {
            fsmut::remove(fname, ec);
        }
        return Error::UploadFailed;
    }

    HashFS::rehash_file(fname);

    // Incrementally refresh the SD file menu if the file was written to SD,
    // unifying with the WiFi/HTTP upload path (avoids the full-rescan freeze).
    if (strncmp(value, "/sd/", 4) == 0) {
        sd_files_added(value);
        // Mirror the WiFi/HTTP path: flag the uploaded file as the recent
        // (new-upload) file, unless it is a config (.yaml).
        if (config && config->_oled) {
            std::string vpath = value;
            if (!(vpath.size() > 4 && vpath.substr(vpath.size() - 4) == "yaml")) {
                char recent_file_path[LIST_NAME_MAX_PATH];
                strncpy(recent_file_path, vpath.erase(0, 3).c_str(), LIST_NAME_MAX_PATH);
                recent_file_path[LIST_NAME_MAX_PATH - 1] = '\0';
                config->_oled->_menu->set_recent_file(recent_file_path, true);
            }
        }
    }

    return Error::Ok;
}

static Error xmodem_send(const char* value, WebUI::AuthenticationLevel auth_level, Channel& out) {
    if (!value || !*value) {
        value = "config.yaml";
    }
    // Before any open; "" is FileStream's default file system.
    if (LocalOnlyRules::refuseCardRead(out.isLocal(), canonicalPath(value, "").c_str())) {
        log_error_to(out, "Card files can be read only over USB.");
        return Error::AuthenticationFailed;
    }
    FileStream* infile;
    try {
        infile = new FileStream(value, "r");
    } catch (...) {
        log_info("Cannot open " << value);
        return Error::DownloadFailed;
    }
    bool oldCr = out.setCr(false);
    log_info("Sending " << value << " via XModem");
    int size;
    {
        // Spec 4.5: polling stays paused for the whole transfer, so the
        // receiver's CAN (0x18) is never taken as Ctrl-X.
        XmodemPause pause(out);
        size = xmodemTransmit(&out, infile);
    }
    out.setCr(oldCr);
    delete infile;
    if (size >= 0) {
        log_info("Sent " << size << " bytes");
    } else {
        log_info("Sending failed or was canceled");
    }
    return size < 0 ? Error::DownloadFailed : Error::Ok;
}

static Error dump_config(const char* value, WebUI::AuthenticationLevel auth_level, Channel& out) {
    // $CD=<file> writes a file (LittleFS unless /sd/): refused outside
    // Idle/Alarm (NVS gating design 2026-10-01, D3), so a job file line never
    // writes flash mid-cycle. $CD alone prints and runs in any state.
    if (!UploadRefusalRules::configDumpAllowed(value != nullptr, sys.state)) {
        return Error::IdleError;
    }
    if (value && FileStreamRules::isReservedScratchName(canonicalPath(value, "").c_str())) {
        return Error::InvalidValue;  // ".part" names are firmware scratch (Task 6 fix round 1)
    }
    std::optional<fsmut::WriteScope> scope;  // declared first: released after the file is deleted
    Channel*                         ss;
    if (value) {
        // Use a file on the local file system unless there is an explicit prefix like /sd/
        std::error_code ec;

        // Spec 8.3 (Task 30): the written file is reserved until it is closed
        // (scope outlives `delete ss` below); its release drops the cache entry.
        scope.emplace(canonicalPath(value, "").c_str());
        if (!scope->ok()) {
            log_to(out, "Busy");  // the file is pinned for a job or reservations are full
            return Error::AnotherInterfaceBusy;
        }
        try {
            //            ss = new FileStream(std::string(value), "", "w");
            ss = new FileStream(value, "w", *scope, "");
        } catch (Error err) { return err; }
    } else {
        ss = &out;
    }
    try {
        Configuration::Generator generator(*ss);
        config->group(generator);
    } catch (std::exception& ex) { log_info("Config dump error: " << ex.what()); }
    if (value) {
        drain_messages();
        delete ss;
    }
    return Error::Ok;
}

static Error fakeMaxSpindleSpeed(const char* value, WebUI::AuthenticationLevel auth_level, Channel& out) {
    if (!value) {
        log_to(out, "$30=", spindle->maxSpeed())
    }
    return Error::Ok;
}

static Error fakeLaserMode(const char* value, WebUI::AuthenticationLevel auth_level, Channel& out) {
    if (!value) {
        log_to(out, "$32=", (spindle->isRateAdjusted() ? "1" : "0"));
    }
    return Error::Ok;
}

static Error showChannelInfo(const char* value, WebUI::AuthenticationLevel auth_level, Channel& out) {
    allChannels.listChannels(out);
    return Error::Ok;
}

static Error showStartupLog(const char* value, WebUI::AuthenticationLevel auth_level, Channel& out) {
    startupLog.dump(out);
    return Error::Ok;
}

static Error showGPIOs(const char* value, WebUI::AuthenticationLevel auth_level, Channel& out) {
    gpio_dump(out);
    return Error::Ok;
}

// Developer command $OD / $OLED/Dump: streams the OLED framebuffer as hex rows
// framed by OLEDDUMP-BEGIN/END markers. Dispatched by name from
// do_command_or_setting() rather than registered as a UserCommand, so it holds no
// RAM until invoked. The frame is copied until the copy matches the live buffer,
// so a redraw in progress on another task is not captured half-drawn. Not
// motion-safe: the copy loop and output block the protocol loop.
static Error dump_oled(Channel& out) {
    if (!config->_oled || !config->_oled->is_active() || !config->_oled->_oled) {
        log_error_to(out, "No active OLED display");
        return Error::InvalidStatement;
    }
    OLEDDisplay*   display = config->_oled->_oled;
    const uint16_t width   = display->width();
    const uint16_t height  = display->height();
    const size_t   size    = oleddump::bufferSize(width, height);

    if (oleddump::rowHexLength(width) > oleddump::kMaxRowHex) {
        log_error_to(out, "OLED geometry too wide to dump");
        return Error::InvalidStatement;
    }

    // The single frame copy exists only while the command runs and is freed on
    // return. Stability is checked against the live buffer, so no second copy.
    std::unique_ptr<uint8_t[]> frame(new (std::nothrow) uint8_t[size]);
    if (!frame) {
        log_error_to(out, "Not enough memory to dump OLED");
        return Error::AnotherInterfaceBusy;
    }

    const int kMaxAttempts = 20;  // 5 ms apart: about 100 ms
    bool      stable       = false;
    memcpy(frame.get(), display->buffer, size);
    for (int attempt = 0; attempt < kMaxAttempts && !stable; ++attempt) {
        delay_ms(5);
        stable = memcmp(frame.get(), display->buffer, size) == 0;
        if (!stable) {
            memcpy(frame.get(), display->buffer, size);
        }
    }
    if (!stable) {
        log_error_to(out, "OLED frame did not settle");
        return Error::AnotherInterfaceBusy;
    }

    char fw[64];
    snprintf(fw, sizeof(fw), "%s", git_info);
    for (char* c = fw; *c; ++c) {
        if (*c == ' ') {
            *c = '_';
        }
    }

    char line[128];
    snprintf(line, sizeof(line), "OLEDDUMP-BEGIN w=%u h=%u rows=%u fw=%s ms=%lu", static_cast<unsigned>(width),
             static_cast<unsigned>(height), static_cast<unsigned>(height), fw, static_cast<unsigned long>(millis()));
    log_to(out, "", line);

    char hex[oleddump::kMaxRowHex + 1];
    for (uint16_t y = 0; y < height; ++y) {
        oleddump::rowToHex(frame.get(), width, height, y, hex, sizeof(hex));
        log_to(out, "", hex);
    }

    snprintf(line, sizeof(line), "OLEDDUMP-END rows=%u", static_cast<unsigned>(height));
    log_to(out, "", line);
    return Error::Ok;
}

// $Sync=<nonce> (design 2): a fence for any line channel. [SYNC:<nonce>] then ok, the same with
// verbose errors on or off; a bad nonce is error:81 (or its text) with no line. No side effects.
static Error sync_command(const char* value, WebUI::AuthenticationLevel, Channel& out) {
    char        line[SyncRules::kLineCap];
    const Error e = SyncRules::reply(value, line, sizeof(line));
    if (e == Error::Ok) {
        try {
            send_line(out, new std::string(line), /*droppable=*/false);  // heap: the queue keeps the pointer
        } catch (...) {
            // Out of memory: no line; the bare ok tells the client to send a new nonce.
        }
    }
    return e;
}

static Error setReportInterval(const char* value, WebUI::AuthenticationLevel auth_level, Channel& out) {
    if (!value) {
        uint32_t actual = out.getReportInterval();
        if (actual) {
            log_info("Channel auto report interval is " << actual << " ms");
        } else {
            log_info("Channel auto reporting is off");
        }
        return Error::Ok;
    }
    char*    endptr;
    uint32_t intValue = strtol(value, &endptr, 10);
    uint32_t actual;

    if (endptr == value || *endptr != '\0') {
        return Error::BadNumberFormat;
    }

    actual = out.setReportInterval(intValue);
#if 1
    if (actual) {
        log_info("Channel auto report interval set to " << actual << " ms");
    } else {
        log_info("Channel auto reporting turned off");
    }
#endif

    // Send a full status report immediately so the client has all the data
    report_wco_counter = 0;
    report_ovr_counter = 0;

    return Error::Ok;
}

// A task's stack high-water mark in bytes (the least free stack it has had), or
// -1 when there is no such task. The IDF counts StackType_t units; scaled anyway.
static int taskStackFree(TaskHandle_t h) {
    return h ? static_cast<int>(uxTaskGetStackHighWaterMark(h) * sizeof(StackType_t)) : -1;
}

// $Heap output. The first line keeps its original text and field order so the
// bench parsers (regex "Heap free: (\d+) min: (\d+)") keep working; fields are
// only appended to it:
//   Heap free: <bytes> min: <bytes> maxblk: <bytes> http_oom: <n> log_drop: <n>
//     maxblk = largest free internal 8-bit block (what one allocation can get)
//     http_oom = HTTP requests dropped, or uploads failed, on a caught
//     out-of-memory since boot 
//     log_drop = log lines dropped because building one ran out of memory
//     (Logging.h LOG_CONTAIN,  F6)
//   Stack free: loop=<b> poller=<b> fnc_wifi=<b> output=<b>
//     each a task's stack high-water mark in bytes, -1 = task not found.
//     loop is the Arduino loopTask (it runs protocol_main_loop).
// Read-only and cheap: two heap queries and a handful of task-list lookups.
static Error showHeap(const char* value, WebUI::AuthenticationLevel auth_level, Channel& out) {
    log_info("Heap free: " << xPortGetFreeHeapSize() << " min: " << heapLowWater
                           << " maxblk: " << static_cast<unsigned int>(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT))
                           << " http_oom: " << g_http_oom << " log_drop: " << g_log_dropped.load());
    log_info("Stack free: loop=" << taskStackFree(xTaskGetHandle("loopTask")) << " poller=" << taskStackFree(pollingTask)
                                 << " fnc_wifi=" << taskStackFree(wifiTask) << " output=" << taskStackFree(xTaskGetHandle("output")));
    return Error::Ok;
}

// Commands use the same syntax as Settings, but instead of setting or
// displaying a persistent value, a command causes some action to occur.
// That action could be anything, from displaying a run-time parameter
// to performing some system state change.  Each command is responsible
// for decoding its own value string, if it needs one.
void make_user_commands() {
    new UserCommand("GD", "GPIO/Dump", showGPIOs, anyState);

    Pairing::registerCommands();

    new UserCommand("CI", "Channel/Info", showChannelInfo, anyState);
    new UserCommand("XR", "Xmodem/Receive", xmodem_receive, xmodemReceiveRefused);
    new UserCommand("XS", "Xmodem/Send", xmodem_send, notIdleOrAlarm);
    new UserCommand("CD", "Config/Dump", dump_config, anyState);
    new UserCommand("", "Help", show_help, anyState);
    new UserCommand("T", "State", showState, anyState);
    new UserCommand("J", "Jog", doJog, notIdleOrJog);

    new UserCommand("$", "GrblSettings/List", report_normal_settings, cycleOrHold);
    new UserCommand("L", "GrblNames/List", list_grbl_names, cycleOrHold);
    new UserCommand("Limits", "Limits/Show", show_limits, cycleOrHold);
    new UserCommand("S", "Settings/List", list_settings, cycleOrHold);
    new UserCommand("SC", "Settings/ListChanged", list_changed_settings, cycleOrHold);
    new UserCommand("CMD", "Commands/List", list_commands, cycleOrHold);
    new UserCommand("A", "Alarms/List", listAlarms, anyState);
    new UserCommand("E", "Errors/List", listErrors, anyState);
    new UserCommand("G", "GCode/Modes", report_gcode, anyState);
    new UserCommand("C", "GCode/Check", toggle_check_mode, anyState);
    new UserCommand("X", "Alarm/Disable", disable_alarm_lock, anyState);
    // Local-only: the shared refusal (access_refused) gives the same text and
    // AuthenticationFailed; eraseNVS keeps its own check behind it.
    (new UserCommand("NVX", "Settings/Erase", Setting::eraseNVS, notIdleOrAlarm, WA))->setLocalOnly();
    new UserCommand("V", "Settings/Stats", Setting::report_nvs_stats, notIdleOrAlarm);
    new UserCommand("#", "GCode/Offsets", report_ngc, notIdleOrAlarm);
    new UserCommand("H", "Home", home_all, notIdleOrAlarm);
    new UserCommand("MD", "Motor/Disable", motor_disable, notIdleOrAlarm);
    new UserCommand("ME", "Motor/Enable", motor_enable, notIdleOrAlarm);
    new UserCommand("MI", "Motors/Init", motors_init, notIdleOrAlarm);

    new UserCommand("RM", "Macros/Run", macros_run, notIdleOrAlarm);

    new UserCommand("HX", "Home/X", home_x, notIdleOrAlarm);
    new UserCommand("HY", "Home/Y", home_y, notIdleOrAlarm);
    new UserCommand("HZ", "Home/Z", home_z, notIdleOrAlarm);
    new UserCommand("HA", "Home/A", home_a, notIdleOrAlarm);
    new UserCommand("HB", "Home/B", home_b, notIdleOrAlarm);
    new UserCommand("HC", "Home/C", home_c, notIdleOrAlarm);

    new UserCommand("SLP", "System/Sleep", go_to_sleep, notIdleOrAlarm);
    //  $I (Build/Info) is read-only and is how hosts (e.g. Bantam Studio)
    // identify the device. It must answer during a job — not error:8 — or the
    // host cannot connect to a plotting machine. Matches the other read-only
    // info commands ($GD/$CI/$CD/$T/$A/$E), which use anyState.
    new UserCommand("I", "Build/Info", get_report_build_info, anyState);
    new UserCommand("N", "GCode/StartupLines", report_startup_lines, notIdleOrAlarm);
    new UserCommand("RST", "Settings/Restore", restore_settings, notIdleOrAlarm, WA);

    new UserCommand("Heap", "Heap/Show", showHeap, anyState);
    new UserCommand("SS", "Startup/Show", showStartupLog, anyState);

    new UserCommand("RI", "Report/Interval", setReportInterval, anyState);
    // $Sync=<nonce> (design 2): every channel and every build; Exempt in SlotClassRules (no claim).
    new UserCommand(nullptr, "Sync", sync_command, anyState);
    // $Job/Start (spec 4.1): local-only (ruling 15: a network channel or a macro is refused), and
    // Exempt in SlotClassRules, so the dispatch takes no claim: its rows take the prep claim.
    (new UserCommand(nullptr, "Job/Start", UsbJobs::start, anyState))->setLocalOnly();
    // $Job/Status (spec 4.2): GET /api/v2/job's bytes on one [JOB:...] line; local-only as $Job/Start.
    (new UserCommand(nullptr, "Job/Status", UsbJobs::status, anyState))->setLocalOnly();
#ifdef ENABLE_WIFI
    // $Api/Info (spec 7.2): GET /api/v2/info's full form with the identity, on one [INFO:...] line;
    // local-only as $Job/*. Its fields are Wi-Fi glue (WebUI::ApiV2::fillInfo), so a build without
    // Wi-Fi answers it as older firmware does (PR 8 ruling 8).
    (new UserCommand(nullptr, "Api/Info", UsbInfo::info, anyState))->setLocalOnly();
#endif

    new UserCommand("30", "FakeMaxSpindleSpeed", fakeMaxSpindleSpeed, notIdleOrAlarm);
    new UserCommand("32", "FakeLaserMode", fakeLaserMode, notIdleOrAlarm);
};

// normalize_key puts a key string into canonical form -
// without whitespace.
// start points to a null-terminated string.
// Returns the first substring that does not contain whitespace.
// Case is unchanged because comparisons are case-insensitive.
char* normalize_key(char* start) {
    char c;

    // In the usual case, this loop will exit on the very first test,
    // because the first character is likely to be non-white.
    // Null ('\0') is not considered to be a space character.
    while (isspace(c = *start) && c != '\0') {
        ++start;
    }

    // start now points to either a printable character or end of string
    if (c == '\0') {
        return start;
    }

    // Having found the beginning of the printable string,
    // we now scan forward until we find a space character.
    char* end;
    for (end = start; (c = *end) != '\0' && !isspace(c); end++) {}

    // end now points to either a whitespace character or end of string
    // In either case it is okay to place a null there
    *end = '\0';

    return start;
}

SlotContext SlotContext::forChannel(Channel& ch) {
    SlotContext              ctx;
    const JobRec::Admission* adm = ch.jobAdmission();
    if (adm && JobRec::instance().slotOwnedByJob(*adm)) {
        ctx.jobFileLine = true;  // the running job's own file: its Job claim covers the line
    } else if (const JobRec::SlotClaim* macro = ch.isMacroInput() ? MacroSlot::held() : nullptr) {
        ctx.held = macro;  // a macro's line runs under the macro's one claim
    } else {
        ctx.who = JobRec::SlotWho::ofChannel(&ch, ch.slotGen());
    }
    return ctx;
}

SlotContext SlotContext::forRequest() {
    SlotContext ctx;
    ctx.who = JobRec::SlotWho::of(JobRec::SlotOwner::Request);
    return ctx;
}

SlotContext SlotContext::under(const JobRec::SlotClaim& c) {
    SlotContext ctx;
    ctx.held = &c;
    return ctx;
}

namespace {
    // The claim one dispatched line runs under (spec 2.2): none (Read, Exempt, a job file's
    // line), the caller's held claim, or its own, taken here. Its own claim is done when this
    // goes out of scope, as the line returns; the protocol loop frees the slot once quiet.
    class LineClaim {
    public:
        LineClaim(const SlotClass::Decision& d, const SlotContext& ctx) {
            JobRec::Machine& m = JobRec::instance();
            switch (SlotClass::route({ d.cls, ctx.jobFileLine, ctx.held != nullptr })) {
                case SlotClass::Route::NoClaim:
                    _own.emplace(JobRec::SlotClaim::none(m));
                    _use = &*_own;
                    break;
                case SlotClass::Route::UseHeld:
                    if (SlotClass::relabelToPrep(d.cls, m.slotInfo().label)) {
                        m.relabelSlot(ctx.held->id(), JobRec::SlotLabel::Prep);  // K1
                    }
                    _use = ctx.held;
                    break;
                case SlotClass::Route::Claim:
                    _own.emplace(JobRec::SlotClaim::forLine(m, ctx.who, d.label));
                    _use     = &*_own;
                    _refused = !_own->held();
                    break;
            }
        }
        bool                     refused() const { return _refused; }
        const JobRec::SlotClaim& claim() const { return *_use; }

    private:
        std::optional<JobRec::SlotClaim> _own;
        const JobRec::SlotClaim*         _use     = nullptr;
        bool                             _refused = false;
    };
}

// This is the handler for all forms of settings commands,
// $..= and [..], with and without a value.
Error do_command_or_setting(const char* key, char* value, WebUI::AuthenticationLevel auth_level, Channel& out, const SlotContext& ctx) {
    // If value is NULL, it means that there was no value string, i.e.
    // $key without =, or [key] with nothing following.
    // If value is not NULL, but the string is empty, that is the form
    // $key= with nothing following the = .  It is important to distinguish
    // those cases so that you can say "$N0=" to clear a startup line.

    // The operation slot first (spec 2.2): the line's class decides whether it claims, and a
    // refused claim is error:8 before any setting or command runs.
    Command* cp = nullptr;
    for (Command* c : Command::List) {
        if ((strcasecmp(c->getName(), key) == 0) || (c->getGrblName() && strcasecmp(c->getGrblName(), key) == 0)) {
            cp = c;
            break;
        }
    }
    const bool          isOledDump = !value && (strcasecmp(key, "OD") == 0 || strcasecmp(key, "OLED/Dump") == 0);
    SlotClass::Decision decision   = cp           ? cp->slotDecision(value != nullptr)
                                     : isOledDump ? SlotClass::ofCommand(SlotClass::find("OLED/Dump"), false)
                                                  : SlotClass::ofKey(value != nullptr);
    LineClaim           line(decision, ctx);
    if (line.refused()) {
        return Error::IdleError;
    }

    // planner_blocks and stepping/segments size rings allocated once at boot;
    // the planner and stepper wrap indices with the live value, so changing it
    // without reallocating overflows the heap arrays. Reject the write before
    // RuntimeSetting assigns it: the stepper ISR reads _segments, so assigning
    // and rolling back is not safe. Reads still work.
    if (value && is_boot_only_config_key(key)) {
        // Reply to the requester only: a broadcast [MSG:ERR] becomes a Critical OLED
        // popup that would swallow the next physical Pause press.
        log_error_to(out, key << " can only be changed in the config file (restart required)");
        return Error::ConfigurationInvalid;
    }

    // First search the yaml settings by name. If found, set a new
    // value if one is given, otherwise display the current value
    try {
        Configuration::RuntimeSetting rts(key, value, out);
        config->group(rts);

        if (rts.isHandled_) {
            if (value) {
                // Validate only if something changed, not for display
                try {
                    Configuration::Validator validator;
                    config->validate();
                    config->group(validator);
                } catch (std::exception& ex) {
                    log_error("Validation error: " << ex.what());
                    return Error::ConfigurationInvalid;
                }

                Configuration::AfterParse afterParseHandler;
                config->afterParse();
                config->group(afterParseHandler);
            }
            return Error::Ok;
        }
    } catch (const Configuration::ParseException& ex) {
        log_error("Configuration parse error at line " << ex.LineNumber() << ": " << ex.What());
        return Error::ConfigurationInvalid;
    } catch (const AssertionFailed& ex) {
        log_error("Configuration change failed: " << ex.what());
        return Error::ConfigurationInvalid;
    }

    // Next search the settings list by text name. If found, set a new
    // value if one is given, otherwise display the current value
    for (Setting* s : Setting::List) {
        if (strcasecmp(s->getName(), key) == 0) {
            // One decode feeds both the guard and the set, so the guard sees
            // exactly the string that is stored.
            std::string decoded;
            if (value) {
                decoded = uriDecode(value);
            }
            if (access_refused(s, false, value ? decoded.c_str() : nullptr, auth_level, out)) {
                return Error::AuthenticationFailed;
            }
            if (value) {
                return s->setStringValue(&decoded[0]);
            } else {
                show_setting(s->getName(), s->getStringValue(), NULL, out);
                return Error::Ok;
            }
        }
    }

    // Then search the setting list by compatible name.  If found, set a new
    // value if one is given, otherwise display the current value in compatible mode
    for (Setting* s : Setting::List) {
        if (s->getGrblName() && strcasecmp(s->getGrblName(), key) == 0) {
            // One decode feeds both the guard and the set, so the guard sees
            // exactly the string that is stored.
            std::string decoded;
            if (value) {
                decoded = uriDecode(value);
            }
            if (access_refused(s, false, value ? decoded.c_str() : nullptr, auth_level, out)) {
                return Error::AuthenticationFailed;
            }
            if (value) {
                return s->setStringValue(&decoded[0]);
            } else {
                show_setting(s->getGrblName(), s->getCompatibleValue(), NULL, out);
                return Error::Ok;
            }
        }
    }
    // If we did not find a setting, look for a command.  Commands
    // handle values internally; you cannot determine whether to set
    // or display solely based on the presence of a value.
    if (cp) {  // found before the claim, above
        if (access_refused(cp, true, value, auth_level, out)) {
            return Error::AuthenticationFailed;
        }
        // $RM off the protocol task (an HTTP request: [ESP] over /command, or [ESP401]P=Macros/Run
        // under the request's claim) would start a macro on wifi_task, and MacroSlot's one static
        // claim belongs to the protocol task: refused as busy, with MacroSlot untouched. USB/UART
        // $RM, the channel trigger and the macro pins are unchanged.
        if (!protocol_on_protocol_task() && strcasecmp(cp->getName(), "Macros/Run") == 0) {
            log_error("Macro cannot be started from a web request");
            return Error::IdleError;
        }
        return cp->action(value, auth_level, out, line.claim());
    }

    // Developer-only command, dispatched by name so it holds no RAM until invoked.
    if (isOledDump) {
        return dump_oled(out);
    }

    // If we did not find an exact match and there is no value,
    // indicating a display operation, we allow partial matches
    // and display every possibility.  This only applies to the
    // text form of the name, not to the nnn and ESPnnn forms.
    Error retval = Error::InvalidStatement;
    if (!value) {
        bool found = false;
        for (Setting* s : Setting::List) {
            auto test = s->getName();
            // The C++ standard regular expression library supports many more
            // regular expression forms than the simple one in Regex.cpp, but
            // consumes a lot of FLASH.  The extra capability is rarely useful
            // especially now that there are only a few NVS settings.
            if (regexMatch(key, test, false)) {
                const char* displayValue = auth_failed(s, value, auth_level) ? "<Authentication required>" : s->getStringValue();
                show_setting(test, displayValue, NULL, out);
                found = true;
            }
        }
        if (found) {
            return Error::Ok;
        }
    }
    return Error::InvalidStatement;
}

Error settings_execute_line(char* line, Channel& out, WebUI::AuthenticationLevel auth_level, const SlotContext& ctx) {
    remove_password(line, auth_level);

    char* value;
    if (*line++ == '[') {  // [ESPxxx] form
        value = strchr(line, ']');
        if (!value) {
            // Missing ] is an error in this form
            return Error::InvalidStatement;
        }
        // ']' was found; replace it with null and set value to the rest of the line.
        *value++ = '\0';
        // If the rest of the line is empty, replace value with NULL.
        if (*value == '\0') {
            value = NULL;
        }
    } else {
        // $xxx form
        value = strchr(line, '=');
        if (value) {
            // $xxx=yyy form.
            *value++ = '\0';
        }
    }

    char* key = normalize_key(line);

    // At this point there are three possibilities for value
    // NULL - $xxx without =
    // NULL - [ESPxxx] with nothing after ]
    // empty string - $xxx= with nothing after
    // non-empty string - [ESPxxx]yyy or $xxx=yyy
    return do_command_or_setting(key, value, auth_level, out, ctx);
}

void settings_execute_startup() {
    Error status_code;
    for (int i = 0; i < config->_macros->n_startup_lines; i++) {
        auto str = config->_macros->startup_line(i);
        if (str.length()) {
            // We have to copy this to a mutable array because
            // gc_execute_line modifies the line while parsing.
            char gcline[256];
            strncpy(gcline, str.c_str(), 255);
            status_code = gc_execute_line(gcline);
            // Uart0 << ">" << gcline << ":";
            if (status_code != Error::Ok) {
                log_error("Startup line: " << errorString(status_code));
            }
        }
    }
}

Error execute_line(char* line, Channel& channel, WebUI::AuthenticationLevel auth_level) {
    // Empty or comment line. For syncing purposes.
    if (line[0] == 0) {
        return Error::Ok;
    }
    const SlotContext ctx = SlotContext::forChannel(channel);
    // User '$' or WebUI '[ESPxxx]' command
    if (line[0] == '$' || line[0] == '[') {
        return settings_execute_line(line, channel, auth_level, ctx);
    }
    // Everything else is gcode. Block if in alarm or jog mode.
    if (sys.state == State::Alarm || sys.state == State::ConfigAlarm || sys.state == State::Jog) {
        return Error::SystemGcLock;
    }
    // A G-code line claims the slot (spec 2.2); a refusal is error:8.
    LineClaim claim(SlotClass::ofGcodeLine(), ctx);
    if (claim.refused()) {
        return Error::IdleError;
    }
    Error result = gc_execute_line(line);
    if (result != Error::Ok) {
        log_debug_to(channel, "Bad GCode: " << line);
    }
    return result;
}
