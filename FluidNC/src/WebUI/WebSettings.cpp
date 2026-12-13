// Copyright (c) 2020 Mitch Bradley
// Copyright (c) 2014 Luc Lebosse. All rights reserved.
// Use of this source code is governed by a GPLv3 license that can be found in the LICENSE file.

/*
  WebSettings.cpp - Settings and Commands for the interface
  to ESP3D_WebUI.  Code snippets extracted from commands.cpp in the
  old WebUI interface code are presented via the Settings class.
*/

#include "WebSettings.h"

#include "../Settings.h"
#include "../Machine/MachineConfig.h"
#include "../Machine/Homing.h"
#include "../OLED.h"
#include "../Configuration/JsonGenerator.h"
#include "../Uart.h"       // Uart0.baud
#include "../Report.h"     // git_info
#include "../Menu.h"       // git_info_short
#include "../InputFile.h"  // InputFile
#include "../CompletionMark.h"  // : strip-on-start helper
#include "../SDMenuEvents.h"    // sd_files_added/_removed/_renamed
#include "../FsMutate.h"        // SD mutation wrappers and the mutation reservation (spec 8.3)
#include "../LocalOnlyRules.h"  // refuseCardRead, refuseRename
#include "Driver/localfs.h"      // canonicalPath: copyFile's write scope
#include "../SDFiles/SDCacheListing.h"   // serializeMenuCache()
#include <mutex>                         // std::lock_guard, std::recursive_mutex
#include <string>                        // std::string

#include "Commands.h"  // COMMANDS::restart_MCU();
#include "WifiConfig.h"
#include "../Protocol.h"  //  protocol_set_pending_file
#include "../JobRecord.h"  // d3 J1/J4 hooks
#include "../PendingFileRun.h"  // clearIf: the launch guard's unwind (final review, I1)
#include "../UploadRefusalRules.h"  // backgroundWriteAllowed
#include "../System.h"            // sys

#include "src/HashFS.h"
#include "src/SHA256Hex.h"  // ESP222 SD/Checksum: streaming SHA-256 of an uploaded file

#include <cstring>
#include <new>  // std::bad_alloc: the pin path of a run (PR 4 gate, R5)
#include <filesystem>
#include <sstream>
#include <iomanip>
#include <esp_system.h>     //  esp_reset_reason — surface reboot cause
#include <esp_heap_caps.h>  //  heap_caps_get_largest_free_block

namespace WebUI {

    static std::string LeftJustify(const char* s, size_t width) {
        std::string ret(s);

        for (size_t l = ret.length(); width > l; width--) {
            ret += ' ';
        }
        return ret;
    }

    typedef struct {
        char* key;
        char* value;
    } keyval_t;

    static keyval_t params[10];
    bool            split_params(char* parameter) {
        int i = 0;
        for (char* s = parameter; *s; s++) {
            if (*s == '=') {
                params[i].value = s + 1;
                *s              = '\0';
                // Search backward looking for the start of the key,
                // either just after a space or at the beginning of the strin
                if (s == parameter) {
                    return false;
                }
                for (char* k = s - 1; k >= parameter; --k) {
                    if (*k == '\0') {
                        // If we find a NUL - i.e. the end of the previous key -
                        // before finding a space, the string is malformed.
                        return false;
                    }
                    if (*k == ' ') {
                        *k              = '\0';
                        params[i++].key = k + 1;
                        break;
                    }
                    if (k == parameter) {
                        params[i++].key = k;
                    }
                }
            }
        }
        params[i].key = NULL;
        return true;
    }

    char  nullstr[1] = { '\0' };
    char* get_param(const char* key, bool allowSpaces) {
        for (keyval_t* p = params; p->key; p++) {
            if (!strcasecmp(key, p->key)) {
                if (!allowSpaces) {
                    for (char* s = p->value; *s; s++) {
                        if (*s == ' ') {
                            *s = '\0';
                            break;
                        }
                    }
                }
                return p->value;
            }
        }
        return nullstr;
    }
}

Error WebCommand::action(char* value, WebUI::AuthenticationLevel auth_level, Channel& out) {
    if (_cmdChecker && _cmdChecker()) {
        return Error::AnotherInterfaceBusy;
    }
    char empty = '\0';
    if (!value) {
        value = &empty;
    }
    return _action(value, auth_level, out);
};

namespace WebUI {

    static Error getHomed(char* parameter, AuthenticationLevel auth_level, Channel& out) {  // ESP903
        LogStream s(out, "");
        s << (int)config->_axes->_homed;
        return Error::Ok;
    }

#ifdef ENABLE_WIFI
    // Used by js
    static Error listRssFeed(char* parameter, AuthenticationLevel auth_level, Channel& out) {  // ESP902
        JSONencoder j(true, &out);
        j.begin();
        j.begin_array("rss");
        j.setCategory("feed");

        ListNodeType *entry = rssReader.get_rss_feed();

        while(entry) {
        
            if (strcmp(entry->display_name, BACK_LABEL) != 0) {  // Skip back button
                j.begin_object();
                j.member("title", entry->display_name);
                j.member("link", entry->path);
                j.member("updated", entry->updated);
                j.end_object();
            }

            entry = entry->next;
        }

        j.end_array();
        j.end();

        return Error::Ok;
    }

    static Error syncRssFeed(char* parameter, AuthenticationLevel auth_level, Channel& out) {  // ESP901
        rssReader.sync();
        return Error::Ok;
    }

    static Error getRssLastUpdateTime(char* parameter, AuthenticationLevel auth_level, Channel& out) {  // ESP900
        LogStream s(out, "");
        s << (int)rssReader.get_last_update_time();
        return Error::Ok;
    }
#endif

    // Used by js/connectdlg.js
    static Error showFwInfo(char* parameter, AuthenticationLevel auth_level, Channel& out) {  // ESP800
        LogStream s(out, "FW version: Bantam Tools Serama Firmware v");
        s << git_info_short;
        // TODO: change grbl-embedded to FluidNC after fixing WebUI
        s << " # FW target:grbl-embedded  # FW HW:";

        // std::error_code ec;
        // FluidPath { "/sd", ec };
        // s << (ec ? "No SD" : "Direct SD");

        // We do not check the SD presence here because if the SD card is out,
        // WebUI will switch to M20 for SD access, which is wrong for FluidNC
        s << "Direct SD";

        s << "  # primary sd:/sd # secondary sd:none ";

        s << " # authentication:";
#ifdef ENABLE_AUTHENTICATION
        s << "yes";
#else
        s << "no";
#endif
        s << wifi_config.webInfo();

        //to save time in decoding `?`
        s << " # axis:" << config->_axes->_numberAxis;
        s << " # proto:2";  // d3 spec 4.2: maximum /api version
        return Error::Ok;
    }

    static Error localFSSize(char* parameter, AuthenticationLevel auth_level, Channel& out) {  // ESP720
        std::error_code ec;

        auto space = stdfs::space(FluidPath { "", localfsName, ec }, ec);
        if (ec) {
            log_to(out, "Error ", ec.message());
            return Error::FsFailedMount;
        }
        auto totalBytes = space.capacity;
        auto freeBytes  = space.available;
        auto usedBytes  = totalBytes - freeBytes;

        log_to(out, parameter, "LocalFS  Total:" << formatBytes(localfs_size()) << " Used:" << formatBytes(usedBytes));
        return Error::Ok;
    }

    // A LocalFS (SoC flash) write must not run while a job runs. These
    // commands also need Idle or Alarm (their WebCommand checker).
    static bool localFsBusy(Channel& out) {
        if (UploadRefusalRules::backgroundWriteAllowed(sys.state, JobRec::instance().hasNonTerminal())) {
            return false;
        }
        log_to(out, "Busy: a job is running");
        return true;
    }

    static Error formatLocalFS(char* parameter, AuthenticationLevel auth_level, Channel& out) {  // ESP710
        if (localFsBusy(out)) {
            return Error::AnotherInterfaceBusy;
        }
        if (localfs_format(parameter)) {
            return Error::FsFailedFormat;
        }
        log_info("Local filesystem formatted to " << localfsName);
        return Error::Ok;
    }

#ifdef ENABLE_AUTHENTICATION
    static Error setUserPassword(char* parameter, AuthenticationLevel auth_level, Channel& out) {  // ESP555
        if (*parameter == '\0') {
            user_password->setDefault();
            return Error::Ok;
        }
        if (user_password->setStringValue(parameter) != Error::Ok) {
            log_to(out, "Invalid Password");
            return Error::InvalidValue;
        }
        return Error::Ok;
    }
#endif

    static Error restart(char* parameter, AuthenticationLevel auth_level, Channel& out) {
        log_info("Restarting");
        COMMANDS::restart_MCU();
        return Error::Ok;
    }

    // used by js/restartdlg.js
    static Error setSystemMode(char* parameter, AuthenticationLevel auth_level, Channel& out) {  // ESP444
        parameter = trim(parameter);
        if (strcasecmp(parameter, "RESTART") != 0) {
            log_to(out, "Parameter must be RESTART");
            return Error::InvalidValue;
        }
        return restart(parameter, auth_level, out);
    }

    // Used by js/statusdlg.js
    static Error showSysStats(char* parameter, AuthenticationLevel auth_level, Channel& out) {  // ESP420
        // Host-parsed (Studio's version read; bench scripts read the dropped
        // count) and ~40 lines, longer than the output queue (BT_SVG ).
        OutputQueue::ReplyHold::Scope hold(out.replyHold(), reply_hold_owner());
        log_to(out, "Chip ID: ", (uint16_t)(ESP.getEfuseMac() >> 32));
        log_to(out, "CPU Cores: ", ESP.getChipCores());
        log_to(out, "CPU Frequency: ", ESP.getCpuFreqMHz() << "Mhz");
        std::ostringstream msg;
        msg << std::fixed << std::setprecision(1) << temperatureRead() << "°C";
        log_to(out, "CPU Temperature: ", msg.str());
        log_to(out, "Free memory: ", formatBytes(ESP.getFreeHeap()));
        log_to(out, "SDK: ", ESP.getSdkVersion());
        log_to(out, "Flash Size: ", formatBytes(ESP.getFlashChipSize()));
        //  Surface the heap floor + reboot cause so they survive a
        // reboot and are queryable over any channel ([ESP420]). The boot
        // esp_reset_reason log is emitted before telnet is up, and the heap
        // watermark resets on a reboot; this reads them from the live boot session.
        log_to(out, "Min free memory: ", formatBytes(ESP.getMinFreeHeap()));
        log_to(out, "Largest free block: ",
               formatBytes(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT)));
        const char* rr;
        switch (esp_reset_reason()) {
            case ESP_RST_POWERON:  rr = "POWERON"; break;
            case ESP_RST_SW:       rr = "SW (esp_restart)"; break;
            case ESP_RST_PANIC:    rr = "PANIC (exception/abort)"; break;
            case ESP_RST_INT_WDT:  rr = "INT_WDT"; break;
            case ESP_RST_TASK_WDT: rr = "TASK_WDT"; break;
            case ESP_RST_WDT:      rr = "WDT"; break;
            case ESP_RST_BROWNOUT: rr = "BROWNOUT"; break;
            default:               rr = "OTHER"; break;
        }
        log_to(out, "Reset reason: ", rr);

        //  Full-mute diagnostics: liveness of the two core-0 comms tasks, which
        // channel write stalled, and USB TX health. At the moment all transports go
        // silent, frozen out_hb/poll_hb means a core-0 task wedged; advancing counters
        // with a large "USB last tx age" means the CPU is alive but the USB-Serial-JTAG
        // peripheral dropped (the brick that needs a peripheral re-init, not a stall fix).
        log_to(out, "Comms out_hb: ", g_output_hb);
        log_to(out, "Comms poll_hb: ", g_poll_hb);
        log_to(out, "Last deliver age ms: ", (int32_t)(millis() - g_last_deliver_ms));
        log_to(out, "Max channel write ms: ", g_max_write_ms);
        log_to(out, "Write stalls: ", g_write_stalls);
        log_to(out, "Last stall channel: ", g_stuck_channel);
        log_to(out, "USB tx drops: ", g_usb_tx_drops);
        log_to(out, "USB last tx age ms: ", (int32_t)(millis() - g_usb_last_tx_ms));
        log_to(out, "Poll phase: ", g_poll_phase);          //  which polling_loop call is active when frozen
        log_to(out, "Slow broadcast leaf: ", g_bcast_slow_leaf);
        log_to(out, "Slow broadcast ms: ", g_bcast_slow_ms);
        log_to(out, "Output lines dropped: ", output_messages_dropped());  // full output queue (OutputQueueRules.h)

        // Round baudRate to nearest 100 because ESP32 can say e.g. 115201
        //        log_to(out, "Baud rate: ", ((Uart0.baud / 100) * 100));

        WiFiConfig::showWifiStats(out);

        std::string info = bt_config.info();
        if (info.length()) {
            log_to(out, info);
        }
        log_to(out, "FW version: Bantam Tools Serama Firmware v", git_info);
        return Error::Ok;
    }

    static Error setWebSetting(char* parameter, AuthenticationLevel auth_level, Channel& out) {  // ESP401
        // The string is of the form "P=name T=type V=value
        // We do not need the "T=" (type) parameter because the
        // Setting objects know their own type.  We do not use
        // split_params because if fails if the value string
        // contains '='
        if (strncmp(parameter, "P=", strlen("P="))) {
            return Error::InvalidValue;
        }
        char* spos = &parameter[2];
        char* scan;
        for (scan = spos; *scan != ' ' && *scan != '\0'; ++scan) {}
        if (*scan == '\0') {
            return Error::InvalidValue;
        }
        // *scan is ' ' so we have found the end of the spos string
        *scan++ = '\0';

        if (strncmp(scan, "T=", strlen("T="))) {
            return Error::InvalidValue;
        }
        // Find the end of the T=type string
        for (scan += strlen("T="); *scan != ' ' && *scan != '\0'; ++scan) {}
        if (strncmp(scan, " V=", strlen(" V="))) {
            return Error::InvalidValue;
        }
        char* sval = scan + strlen(" V=");

        Error ret = do_command_or_setting(spos, sval, auth_level, out);
        return ret;
    }

    // Used by js/setting.js
    static Error listSettings(char* parameter, AuthenticationLevel auth_level, Channel& out) {  // ESP400
        JSONencoder j(true, &out);
        j.begin();
        j.begin_array("EEPROM");

        // NVS settings
        j.setCategory("nvs");
        for (Setting* js : Setting::List) {
            js->addWebui(&j);
        }

        // Configuration tree
        j.setCategory("tree");
        Configuration::JsonGenerator gen(j);
        config->group(gen);

        j.end_array();
        j.end();

        return Error::Ok;
    }

    static Error openFile(const char* fs, char* parameter, AuthenticationLevel auth_level, Channel& out, InputFile*& theFile) {
        if (*parameter == '\0') {
            log_to(out, "Missing file name!");
            return Error::InvalidValue;
        }
        std::string path(parameter);
        if (path[0] != '/') {
            path = "/" + path;
        }
        // Before any open: a network channel cannot read card contents (ESP221).
        if (LocalOnlyRules::refuseCardRead(out.isLocal(), canonicalPath(path.c_str(), fs).c_str())) {
            log_error_to(out, "Card files can be read only over USB.");
            return Error::AuthenticationFailed;
        }

        try {
            theFile = new InputFile(fs, path.c_str(), auth_level, out);
        } catch (const std::filesystem::filesystem_error&) {
            log_to(out, "SD card not present or failed to mount");
            return Error::FsFailedMount;
        } catch (Error err) { return err; }
        return Error::Ok;
    }

    static Error showFile(const char* fs, char* parameter, AuthenticationLevel auth_level, Channel& out) {  // ESP221
        if (notIdleOrAlarm()) {
            return Error::IdleError;
        }
        InputFile* theFile;
        Error      err;
        if ((err = openFile(fs, parameter, auth_level, out, theFile)) != Error::Ok) {
            return err;
        }
        char  fileLine[255];
        Error res;
        while ((res = theFile->readLine(fileLine, 255)) == Error::Ok) {
            // We cannot use the 2-argument form of log_to() here because
            // fileLine can be overwritten by readLine before the output
            // task has a chance to forward the line to the output channel.
            // The 3-argument form works because it copies the line to a
            // temporary string.
            log_to(out, "", fileLine);
        }
        if (res != Error::Eof) {
            log_to(out, errorString(res));
        }
        delete theFile;
        return Error::Ok;
    }

    static Error showSDFile(char* parameter, AuthenticationLevel auth_level, Channel& out) {  // ESP221
        return showFile("sd", parameter, auth_level, out);
    }
    static Error showLocalFile(char* parameter, AuthenticationLevel auth_level, Channel& out) {  // ESP701
        return showFile("", parameter, auth_level, out);
    }

    // ESP222 — stream-hash an SD file with SHA-256 so the host can verify an
    // uploaded G-code file. Emits exactly one parseable line:
    //   "[CHECKSUM:/sd/<file>|SHA256:<64 UPPERCASE hex>]"  on success, or
    //   "[CHECKSUM:ERR:<REASON>]"                          on error.
    // The success line's ']' is appended by LogStream (3-arg log_to streams the
    // body in); the ERR lines include ']' explicitly because the bare 2-arg
    // log_to does NOT auto-append it (verified on-device). The host's USB
    // terminator regex requires the ']', so an unterminated ERR line would
    // otherwise time out instead of failing fast.
    // Idle-gated by the WebCommand framework: the default cmdChecker
    // (notIdleOrAlarm, see Settings.h) rejects a non-Idle/Alarm controller with
    // error:120 (AnotherInterfaceBusy) BEFORE this handler runs, so a hash never
    // races a plot reading the SD VFS (max_files=1). The host fails that busy
    // reply CLOSED (it's an "error:" line and the connected firmware satisfies
    // the host's version gate). This handler therefore only runs when Idle/Alarm.
    // Cooperatively yields every ~32 KB so a long hash does not starve status/
    // realtime servicing (there is no armed task watchdog on this build).
    //
    // Protocol note: every outcome OF THIS HANDLER (success OR error) emits a
    // [CHECKSUM:...] line and returns Error::Ok, so the wire is "[CHECKSUM:...]\nok"
    // and the host parses success and ERR through one path. An ERR line carries no
    // "|SHA256:" so the host fails the verify CLOSED. (Old firmware that lacks
    // this command returns "error:N", which the host fails OPEN via its
    // firmware-version gate.)
    static Error checksumSDFile(char* parameter, AuthenticationLevel auth_level, Channel& out) {  // ESP222
        // The host frames this reply on its one [CHECKSUM:...] line (BT_SVG ).
        OutputQueue::ReplyHold::Scope hold(out.replyHold(), reply_hold_owner());
        if (!parameter || *parameter == '\0') {
            log_to(out, "[CHECKSUM:ERR:MISSING_PATH]");
            return Error::Ok;
        }
        std::string path(parameter);
        if (path[0] != '/') {
            path = "/" + path;
        }

        Sha256Ctx ctx;
        sha256_init(ctx);
        try {
            FileStream in { path.c_str(), "r", "sd" };
            uint8_t    buf[512];
            size_t     len;
            uint32_t   chunks = 0;
            while ((len = in.read(buf, sizeof(buf))) > 0) {
                sha256_update(ctx, buf, len);
                if ((++chunks & 0x3F) == 0) {
                    protocol_execute_realtime();  // keep status / ? / abort alive
                    if (sys.abort) {
                        log_to(out, "[CHECKSUM:ERR:ABORTED]");
                        return Error::Ok;
                    }
                    delay_ms(0);  // yield so the output task can drain
                }
            }
            // A short read before EOF (SD glitch / bad sector) leaves
            // position < size; fread cannot distinguish that from EOF, so verify
            // completeness explicitly rather than emit a hash of a truncated file
            // as success (which would otherwise read as a normal content mismatch).
            if (in.position() != in.size()) {
                log_to(out, "[CHECKSUM:ERR:READ]");
                return Error::Ok;
            }
        } catch (const std::filesystem::filesystem_error&) {
            log_to(out, "[CHECKSUM:ERR:NO_SD]");
            return Error::Ok;
        } catch (const Error&) {
            log_to(out, "[CHECKSUM:ERR:NO_FILE]");
            return Error::Ok;
        }

        uint8_t digest[32];
        sha256_final(ctx, digest);
        std::string hex = sha256ToHexUpper(digest);
        // 3-arg log_to copies to a temp string (path/hex can outlive the call).
        log_to(out, "[CHECKSUM:", path.c_str() << "|SHA256:" << hex.c_str());
        return Error::Ok;
    }

    // ESP223 — report a stored SD file's byte size so the host can verify an
    // upload completed (catches truncation cheaply, on any firmware that has
    // this command). Same one-line, uniform-Error::Ok protocol as ESP222:
    //   "[SIZE:/sd/<file>|BYTES:<n>]"             on success, or
    //   "[SIZE:ERR:{MISSING_PATH|NO_SD|NO_FILE}]" on error.
    // FileStream::size() is cached at open (no read). The success line's ']' is
    // appended by the 3-arg log_to; the ERR lines include ']' explicitly (the
    // 2-arg log_to does not auto-append). Idle-gated by the framework cmdChecker,
    // like ESP222.
    static Error sizeSDFile(char* parameter, AuthenticationLevel auth_level, Channel& out) {  // ESP223
        // The host frames this reply on its one [SIZE:...] line (BT_SVG ).
        OutputQueue::ReplyHold::Scope hold(out.replyHold(), reply_hold_owner());
        if (!parameter || *parameter == '\0') {
            log_to(out, "[SIZE:ERR:MISSING_PATH]");
            return Error::Ok;
        }
        std::string path(parameter);
        if (path[0] != '/') {
            path = "/" + path;
        }
        try {
            FileStream in { path.c_str(), "r", "sd" };
            std::string bytes = std::to_string(in.size());  // LogStream << wants a string, not an int
            log_to(out, "[SIZE:", path.c_str() << "|BYTES:" << bytes.c_str());
        } catch (const std::filesystem::filesystem_error&) {
            log_to(out, "[SIZE:ERR:NO_SD]");
            return Error::Ok;
        } catch (const Error&) {
            log_to(out, "[SIZE:ERR:NO_FILE]");
            return Error::Ok;
        }
        return Error::Ok;
    }

    // The checks every file run makes before admission, and the  strip.
    // Sets path_to_open (the stripped path, or `parameter`) on Error::Ok.
    static Error prepareRun(const char* fs, char* parameter, Channel& out, std::string& stripped_storage, const char*& path_to_open) {
        if (sys.state == State::Alarm || sys.state == State::ConfigAlarm) {
            log_to(out, "Alarm");
            return Error::IdleError;
        }
        if (sys.state != State::Idle) {
            log_to(out, "Busy");
            return Error::IdleError;
        }

        // A run needs a file name. An empty one used to reach admission: the
        // job record was created, and on an unhomed machine the homing-before-run
        // then finished with nothing to open and nothing to end the record, so
        // every later start and upload was refused until a reset.
        if (parameter == nullptr || parameter[0] == '\0') {
            log_to(out, "Missing file name!");
            return Error::InvalidValue;
        }

        // : strip completion prefix at action layer (SD only).
        path_to_open = parameter;
        if (strcmp(fs, "sd") == 0) {
            path_to_open = CompletionMark::resolve_with_strip(
                parameter, stripped_storage);
            // nullptr means a required unmark-at-start failed on an existing
            // file. Abort rather than plot under a ✓ name, which could leave a
            // false completion mark after a crash.
            if (path_to_open == nullptr) {
                log_to(out, "Cannot prepare file to run");
                return Error::FsFailedRenameFile;
            }
        }
        return Error::Ok;
    }

    // execute(handle) for an admitted run (spec 5.1): home first if needed
    // (SD only), else open now through JobLaunch::execute.
    static Error runAdmitted(const char* fs, const char* path_to_open,
                             AuthenticationLevel auth_level, Channel& out, const JobRec::Admission& a) {
        // Auto-home before running if unhomed. Restricted to fs=="sd"
        // because the deterministic post-homing open
        // (protocol_run_pending_file_after_homing) hardcodes the SD
        // filesystem when reopening the stashed path — a LocalFS path
        // stashed via PendingFileRun would reopen against SD, finding the
        // wrong file. LocalFS callers take the immediate-open path.
        if (strcmp(fs, "sd") == 0 && protocol_home_before_run_if_needed(path_to_open, a)) {
            return Error::Ok;
        }

        // Immediate-open path — homed, can't home, EggBot, or LocalFS.
        Error openErr;
        switch (protocol_execute_job_file(fs, path_to_open, auth_level, out, a, false, openErr)) {
            case JobLaunch::Result::Opened:
            case JobLaunch::Result::Stale:  // a reset or a newer admission retired it: report nothing
                return Error::Ok;
            case JobLaunch::Result::OpenFailed:  // d3 J4, made by execute
                break;
        }
        if (openErr == Error::InvalidValue) {
            log_to(out, "Missing file name!");
        } else if (openErr == Error::FsFailedMount) {
            log_to(out, "SD card not present or failed to mount");
        }
        return openErr;
    }

    // $SD/Run, [ESP220] and LocalFS [ESP700]: admit (Origin::Legacy), then execute.
    Error runFile(const char* fs, char* parameter,
                         AuthenticationLevel auth_level, Channel& out) {
        std::string stripped_storage;
        const char* path_to_open = nullptr;
        Error       err          = prepareRun(fs, parameter, out, stripped_storage, path_to_open);
        if (err != Error::Ok) {
            return err;
        }
        JobRec::Admission a;
        // The machine state is read at the admit call. A refusal (not Idle, a
        // job admitted or active, or an upload holding the card, spec 5.6) is
        // the same Busy reply as above.
        // Spec 8.3: the file stays pinned until execute opens it (an SD file only; LocalFS
        // pins nothing). A writer holding a reservation on it refuses the run as Busy.
        // The pin path is freed before the run (PR 4 gate, R5), and out of memory while
        // building it refuses the run with the same Busy error, before any admission;
        // the handler only sets a flag, and the refusal cannot throw (a literal line,
        // queued as a pointer with no heap, inside a try that swallows any exception).
        JobRec::AdmitResult r;
        {
            std::string pin;
            bool        oom = false;
            try {
                pin = protocol_job_pin_path(fs, path_to_open);
            } catch (const std::bad_alloc&) {
                oom = true;
            }
            if (oom) {
                try {
                    send_line(out, "[MSG:WARN: Cannot run: out of memory]", true);
                } catch (...) {}
                CompletionMark::restore_after_refused_start(stripped_storage);  // 
                return Error::IdleError;
            }
            r = JobRec::instance().admit(JobRec::Origin::Legacy, path_to_open, sys.state == State::Idle, a, JobRec::kNoMediaGen, pin.c_str());  // d3 J1
        }
        if (r != JobRec::AdmitResult::Admitted) {
            if (r == JobRec::AdmitResult::UploadReserved) {
                log_info("Cannot run " << path_to_open << ": an upload is in progress");
            } else if (r == JobRec::AdmitResult::MutationReserved) {
                log_info("Cannot run " << path_to_open << ": the file is being changed");
            }
            CompletionMark::restore_after_refused_start(stripped_storage);  // 
            log_to(out, "Busy");
            return Error::IdleError;
        }
        // Final review, I1: from here to the open, an unwind ends this admission (J4, or J5
        // once homing started) and clears the post-homing run it armed.
        JobLaunch::UnwindGuard unwind(JobRec::instance(), a, PendingFileRun::clearIf);
        return runAdmitted(fs, path_to_open, auth_level, out, a);
    }

    // The API start (ApiV2 handleStart): apiAccept already admitted the job,
    // so this executes its handle and never re-admits (spec 5.1).
    Error runFile(const char* fs, char* parameter,
                  AuthenticationLevel auth_level, Channel& out, const JobRec::Admission& admitted) {
        // Final review, I1: apiAccept already admitted it; any unwind before the open (the
        // strip, a log line, the pending-run path) ends the admission. Only to the open: a
        // throw in the reply after runFile returned leaves a launched job alone.
        JobLaunch::UnwindGuard unwind(JobRec::instance(), admitted, PendingFileRun::clearIf);
        std::string stripped_storage;
        const char* path_to_open = nullptr;
        Error       err          = prepareRun(fs, parameter, out, stripped_storage, path_to_open);
        if (err != Error::Ok) {
            return err;
        }
        return runAdmitted(fs, path_to_open, auth_level, out, admitted);
    }

    static Error runSDFile(char* parameter, AuthenticationLevel auth_level, Channel& out) {  // ESP220
        return runFile("sd", parameter, auth_level, out);
    }

    // Used by js/controls.js
    static Error runLocalFile(char* parameter, AuthenticationLevel auth_level, Channel& out) {  // ESP700
        return runFile("", parameter, auth_level, out);
    }

    static Error deleteObject(const char* fs, char* name, Channel& out) {
        std::error_code ec;

        FluidPath fpath { name, fs, ec };
        if (ec) {
            log_to(out, "No SD");
            return Error::FsFailedMount;
        }
        auto isDir = stdfs::is_directory(fpath, ec);
        if (ec) {
            log_to(out, "Delete failed: ", ec.message());
            return Error::FsFileNotFound;
        }
        if (isDir) {
            fsmut::remove_all(fpath, ec);
            if (fsmut::refused(ec)) {
                log_to(out, "Busy");  // spec 8.3: a file beneath it is pinned for a job, or reservations are full
                return Error::AnotherInterfaceBusy;
            }
            if (ec) {
                log_to(out, "Delete Directory failed: ", ec.message());
                return Error::FsFailedDelDir;
            }
        } else {
            fsmut::remove(fpath, ec);
            if (fsmut::refused(ec)) {
                log_to(out, "Busy");  // spec 8.3: the file is pinned for a job or reservations are full
                return Error::AnotherInterfaceBusy;
            }
            if (ec) {
                log_to(out, "Delete File failed: ", ec.message());
                return Error::FsFailedDelFile;
            }
        }
        HashFS::delete_file(fpath);

        // Incremental SD menu refresh . Helper no-ops on
        // /localfs/ paths; updates the cache for /sd/ deletes.
        sd_files_removed(fpath.c_str(), isDir);

        return Error::Ok;
    }

    static Error deleteSDObject(char* parameter, AuthenticationLevel auth_level, Channel& out) {  // ESP215
        return deleteObject(sdName, parameter, out);
    }

    static Error deleteLocalFile(char* parameter, AuthenticationLevel auth_level, Channel& out) {
        if (localFsBusy(out)) {
            return Error::AnotherInterfaceBusy;
        }
        return deleteObject(localfsName, parameter, out);
    }

    static Error listFilesystem(const char* fs, const char* value, WebUI::AuthenticationLevel auth_level, Channel& out) {
        // A host frames $SD/List on its closing "[/sd/ Free:...]" line, and a
        // listing is easily longer than the output queue (BT_SVG ).
        // No total time budget here: the time goes mostly to reading the card,
        // and a large card may take long to list. A host that stops reading is
        // bounded by the per-line give-up below (one 250 ms wait).
        OutputQueue::ReplyHold::Scope hold(out.replyHold(), reply_hold_owner());
        std::error_code               ec;

        FluidPath fpath { value, fs, ec };
        if (ec) {
            log_to(out, "No SD card");
            return Error::FsFailedMount;
        }

        auto iter = stdfs::recursive_directory_iterator { fpath, ec };
        if (ec) {
            log_to(out, "Error: ", ec.message());
            return Error::FsFailedMount;
        }
        //  Skip hidden / OS-metadata entries and do NOT recurse into
        // hidden directories. Mounting the SD on a Mac pollutes the card with
        // .Spotlight-V100 (hundreds of index files, some >500 KB), .fseventsd,
        // .Trashes and ._* AppleDouble files. Recursing them turned $sd/list
        // into a multi-second, hundreds-of-line operation that floods the
        // 10-deep output queue and starves status/ack responses — the host
        // then sees the controller go mute (USB or WiFi), with the WDT disabled
        // so it never self-recovers. None of these are user g-code. We iterate
        // `iter` directly (NOT a range-for, whose hidden iterator copy has its
        // own _M_pending so disable_recursion_pending() would be a no-op).
        const auto endIter = stdfs::recursive_directory_iterator {};
        int        skipped = 0;
        while (iter != endIter) {
            const auto&       dir_entry = *iter;
            const std::string fn        = dir_entry.path().filename().string();
            const bool        hidden    = !fn.empty() && fn[0] == '.';
            // Nothing here may throw: this runs on the protocol task (USB) or the
            // Wi-Fi task (telnet, web command) with no handler above it, and an
            // exception ends in abort(). An entry that cannot be stat'ed (a name
            // FatFs cannot convert reads back as "?", stat fails with EINVAL) is
            // left out of the listing.
            std::error_code entryEc;
            if (hidden) {
                iter.disable_recursion_pending();  // don't descend into it
            } else {
                const bool isDir = dir_entry.is_directory(entryEc);
                uintmax_t  size  = 0;
                if (!entryEc && !isDir) {
                    size = dir_entry.file_size(entryEc);
                }
                if (entryEc) {
                    ++skipped;
                    iter.disable_recursion_pending();
                } else if (isDir) {
                    log_to(out, "[DIR:", std::string(iter.depth(), ' ').c_str() << dir_entry.path().filename());
                } else {
                    log_to(out, "[FILE: ", std::string(iter.depth(), ' ').c_str() << dir_entry.path().filename() << "|SIZE:" << size);
                }
            }
            if (hold.gaveUp()) {
                return Error::MessageFailed;  // a held line was dropped: the reply is cut
            }
            std::error_code stepEc;
            iter.increment(stepEc);
            if (stepEc) {
                log_to(out, "Error: ", stepEc.message());
                break;
            }
        }
        if (skipped) {
            log_to(out, "[MSG:WARN: ", skipped << " entries could not be read and are not listed");
        }
        auto space = stdfs::space(fpath, ec);
        if (ec) {
            log_to(out, "Error ", ec.value() << " " << ec.message());
            return Error::FsFailedMount;
        }

        auto totalBytes = space.capacity;
        auto freeBytes  = space.available;
        auto usedBytes  = totalBytes - freeBytes;
        log_to(out,
               "[",
               fpath.c_str() << " Free:" << formatBytes(freeBytes) << " Used:" << formatBytes(usedBytes)
                             << " Total:" << formatBytes(totalBytes));
        return Error::Ok;
    }

    static Error listSDFiles(char* parameter, AuthenticationLevel auth_level, Channel& out) {  // ESP210
        return listFilesystem(sdName, parameter, auth_level, out);
    }

    static Error listMenuCache(char* parameter, AuthenticationLevel auth_level, Channel& out) {
        // (BT_SVG ) The host frames this reply on its SDCACHE-END footer and
        // checks the entry count, so no line may be lost. The listing is far
        // longer than the 10-slot output queue; as droppable lines, a burst lost
        // its tail (on the bench, 0 of 10 41-file listings arrived whole). The
        // hold makes each line wait for queue space instead; once a line still
        // cannot be queued (host not reading), the hold ends and the listing
        // stops, so a stalled host costs one bounded wait, not one per line.
        // An error ends a cut listing: with no footer, the host fails it at
        // once instead of waiting out its timeout.
        OutputQueue::ReplyHold::Scope hold(out.replyHold(), reply_hold_owner());

        // The 3-arg log_to form copies the line (no async use-after-free);
        // lines start with S/F/D, never '['.
        if (!(config && config->_oled && config->_oled->_menu)) {
            // No arena on this build/hardware: well-formed empty listing.
            struct ChannelSink : public sdfiles::ListingSink {
                Channel& _out;
                explicit ChannelSink(Channel& o) : _out(o) {}
                void line(const char* text) override { log_to(_out, "", text); }
            } sink(out);
            sdfiles::serializeEmptyMenuCache(sink);
            return Error::Ok;
        }

        // Paced lines take as long as the host takes to read them, so the arena
        // lock (which the OLED menu and the SD scan also take) is held only to
        // fill each window, never while a line waits, as in /sdmenu.
        constexpr size_t WINDOW = 512;
        std::string      chunk;
        try {
            chunk.reserve(sdfiles::kListingWindowCapacity(WINDOW));
        } catch (const std::bad_alloc&) {
            log_error_to(out, "Cannot list the SD card: out of memory");
            return Error::FsFailedBusy;
        }
        // A host that reads, but only as fast as the USB write timeout lets
        // lines through, never makes a held line give up, so the listing also
        // has a time budget, checked before every line: 7 s, under Studio's
        // 10 s listing timeout, so the error reaches the host before it gives
        // up. A whole listing of a full arena takes a few seconds.
        struct HeldSink : public sdfiles::StreamSink {
            Channel&                             _out;
            const OutputQueue::ReplyHold::Scope& _hold;
            const uint32_t                       _started = millis();
            HeldSink(Channel& o, const OutputQueue::ReplyHold::Scope& h) : _out(o), _hold(h) {}
            bool line(const char* text) override {
                if (OutputQueue::replyOverBudget(_started, millis())) {
                    return false;
                }
                log_to(_out, "", text);
                return !_hold.gaveUp();  // a held line was dropped: the reply is cut
            }
        } sink(out, hold);

        switch (sdfiles::streamMenuCache(config->_oled->_menu->sd_table(), WINDOW, chunk, sink)) {
            case sdfiles::StreamResult::Done:
                return Error::Ok;
            case sdfiles::StreamResult::Changed:
                // The lines already sent belong to another state of the table:
                // no footer, and an error the host fails on at once.
                log_info_to(out, "The SD list changed while it was being listed; list it again");
                return Error::FsFailedBusy;
            case sdfiles::StreamResult::Stopped:
                return Error::MessageFailed;  // the host stopped reading, or out of time
        }
        return Error::MessageFailed;  // not reached: every StreamResult is handled above (-Wswitch)
    }

    static Error listLocalFiles(char* parameter, AuthenticationLevel auth_level, Channel& out) {  // No ESP command
        return listFilesystem(localfsName, parameter, auth_level, out);
    }

    static Error renameObject(const char* fs, char* parameter, AuthenticationLevel auth_level, Channel& out) {
        auto opath = strchr(parameter, '>');
        if (opath == nullptr) {  // No "old>new" separator (also an empty parameter)
            return Error::InvalidValue;
        }
        const char* ipath = parameter;
        *opath++          = '\0';
        // Before any open or rename: no network move between card and flash.
        if (LocalOnlyRules::refuseRename(out.isLocal(), canonicalPath(ipath, fs).c_str(), canonicalPath(opath, fs).c_str())) {
            log_error_to(out, "Card files can be read only over USB.");
            return Error::AuthenticationFailed;
        }
        try {
            FluidPath       inPath { ipath, fs };
            FluidPath       outPath { opath, fs };
            std::error_code ec;
            fsmut::rename(inPath, outPath, ec);  // spec 8.3: both endpoints reserved
            if (fsmut::refused(ec)) {
                log_to(out, "Busy");  // an endpoint is pinned for a job or reservations are full
                return Error::AnotherInterfaceBusy;
            }
            if (ec) {
                log_error_to(out, "Cannot rename " << ipath << " to " << opath << ": " << ec.message());
                return Error::FsFailedRenameFile;
            }
            // Incremental SD menu refresh . Helper
            // no-ops on /localfs/ paths; for /sd/ does
            // remove(old) + remove(new) + add(new) on the cache,
            // or falls back to full rescan for directory rename.
            sd_files_renamed(inPath.c_str(), outPath.c_str());
        } catch (const std::filesystem::filesystem_error&) {
            // FluidPath throws this when the SD card is inaccessible. Nothing
            // above this command catches it.
            log_error_to(out, "Cannot rename " << ipath << " to " << opath);
            return Error::FsFailedRenameFile;
        } catch (const Error err) {
            log_error_to(out, "Cannot rename " << ipath << " to " << opath);
            return Error::FsFailedRenameFile;
        }
        return Error::Ok;
    }
    static Error renameSDObject(char* parameter, AuthenticationLevel auth_level, Channel& out) {
        return renameObject(sdName, parameter, auth_level, out);
    }
    static Error renameLocalObject(char* parameter, AuthenticationLevel auth_level, Channel& out) {
        if (localFsBusy(out)) {
            return Error::AnotherInterfaceBusy;
        }
        return renameObject(localfsName, parameter, auth_level, out);
    }

    static Error copyFile(const char* ipath, const char* opath, Channel& out) {  // No ESP command
        std::filesystem::path filepath;
        try {
            // PR 4 gate R1: the target is reserved from before the open until the
            // output stream is closed (declared first, released last), so no job
            // is admitted to it and no other writer touches it mid-copy.
            fsmut::WriteScope scope(canonicalPath(opath, "").c_str());
            if (!scope.ok()) {
                log_to(out, "Busy");  // spec 8.3: the target is pinned for a job, being changed, or reservations are full
                return Error::AnotherInterfaceBusy;
            }
            FileStream outFile { opath, "w", scope, "" };
            FileStream inFile { ipath, "r" };
            uint8_t    buf[512];
            size_t     len;
            bool       wrote = true;
            while ((len = inFile.read(buf, 512)) > 0) {
                wrote = wrote && outFile.write(buf, len) == len;
            }
            // A removed card or a read error ends the loop like EOF does; a
            // truncated copy is a failure, not a success (T14 review).
            if (inFile.readFailed() || !wrote) {
                log_error_to(out, "Cannot copy " << ipath << " to " << opath);
                return inFile.readFailed() ? Error::FsFailedRead : Error::FsFailedCreateFile;
            }
            filepath = outFile.fpath();
        } catch (const Error err) {
            if (err == Error::AnotherInterfaceBusy) {  // spec 8.3: the target is pinned for a job (FileStream)
                log_to(out, "Busy");
                return err;
            }
            log_error("Cannot create file " << opath);
            return Error::FsFailedCreateFile;
        }
        // Rehash after outFile goes out of scope
        HashFS::rehash_file(filepath);
        return Error::Ok;
    }
    static Error copyDir(const char* iDir, const char* oDir, Channel& out) {  // No ESP command
        std::error_code ec;

        {  // Block to manage scope of outDir
            FluidPath outDir { oDir, "", ec };
            if (ec) {
                log_error_to(out, "Cannot mount /sd");
                return Error::FsFailedMount;
            }

            if (outDir.hasTail()) {
                fsmut::create_directory(outDir, ec);
                if (fsmut::refused(ec)) {
                    log_to(out, "Busy");
                    return Error::AnotherInterfaceBusy;
                }
                if (ec) {
                    log_error_to(out, "Cannot create " << oDir);
                    return Error::FsFailedOpenDir;
                }
            }
        }

        FluidPath fpath { iDir, "", ec };
        if (ec) {
            log_error_to(out, "Cannot open " << iDir);
            return Error::FsFailedMount;
        }

        auto iter = stdfs::directory_iterator { fpath, ec };
        if (ec) {
            log_error_to(out, fpath << " " << ec.message());
            return Error::FsFailedMount;
        }
        Error err = Error::Ok;
        for (auto const& dir_entry : iter) {
            if (dir_entry.is_directory()) {
                log_error("Not handling localfs subdirectories");
            } else {
                std::string opath(oDir);
                opath += "/";
                opath += dir_entry.path().filename().c_str();
                std::string ipath(iDir);
                ipath += "/";
                ipath += dir_entry.path().filename().c_str();
                log_info_to(out, ipath << " -> " << opath);
                auto err1 = copyFile(ipath.c_str(), opath.c_str(), out);
                if (err1 != Error::Ok) {
                    err = err1;
                }
            }
        }
        return err;
    }
    static Error showLocalFSHashes(char* parameter, WebUI::AuthenticationLevel auth_level, Channel& out) {
        for (const auto& [name, hash] : HashFS::localFsHashes) {
            log_info_to(out, name << ": " << hash);
        }
        return Error::Ok;
    }

    static Error backupLocalFS(char* parameter, AuthenticationLevel auth_level, Channel& out) {  // No ESP command
        return copyDir("/localfs", "/sd/localfs", out);
    }
    static Error restoreLocalFS(char* parameter, AuthenticationLevel auth_level, Channel& out) {  // No ESP command
        if (localFsBusy(out)) {
            return Error::AnotherInterfaceBusy;
        }
        return copyDir("/sd/localfs", "/localfs", out);
    }
    static Error migrateLocalFS(char* parameter, AuthenticationLevel auth_level, Channel& out) {  // No ESP command
        if (localFsBusy(out)) {
            return Error::AnotherInterfaceBusy;
        }
        const char* newfs = parameter && *parameter ? parameter : "littlefs";
        if (strcmp(newfs, localfsName) == 0) {
            log_error("localfs format is already " << newfs);
            return Error::InvalidValue;
        }
        log_info("Backing up local filesystem contents to SD");
        Error err = copyDir("/localfs", "/sd/localfs", out);
        if (err != Error::Ok) {
            return err;
        }
        log_info("Reformatting local filesystem to " << newfs);
        if (localfs_format(newfs)) {
            return Error::FsFailedFormat;
        }
        log_info("Restoring local filesystem contents");
        return copyDir("/sd/localfs", "/localfs", out);
    }

    // Used by js/files.js
    static Error showSDStatus(char* parameter, AuthenticationLevel auth_level, Channel& out) {  // ESP200
        std::error_code ec;

        FluidPath path { "", "/sd", ec };
        if (ec) {
            log_to(out, "No SD card");
            return Error::FsFailedMount;
        }
        log_to(out, "SD card detected");
        return Error::Ok;
    }

    static Error setRadioState(char* parameter, AuthenticationLevel auth_level, Channel& out) {  // ESP115
        parameter = trim(parameter);
        if (*parameter == '\0') {
            // Display the radio state
            bool on = wifi_config.isOn() || bt_config.isOn();
            log_to(out, on ? "ON" : "OFF");
            return Error::Ok;
        }
        int8_t on = -1;
        if (strcasecmp(parameter, "ON") == 0) {
            on = 1;
        } else if (strcasecmp(parameter, "OFF") == 0) {
            on = 0;
        }
        if (on == -1) {
            log_to(out, "only ON or OFF mode supported!");
            return Error::InvalidValue;
        }

        // YAML pins WiFi off: =ON is provably useless (boot would
        // reassert Off after the reboot). Refuse with a clear message
        // rather than waste a reboot. Other YAML-pinned cases proceed
        // normally — they have useful effects (recovery from spurious
        // off, in-session OFF for temporary memory pressure).
        if (on == 1 && config->_wifiMode == 0) {
            log_to(out, "WiFi mode is pinned off by machine config; edit YAML to enable.");
            return Error::InvalidValue;
        }

        // Idempotent: re-issuing the current radio state is a no-op.
        // "Is the radio on?" matches the status-display path above
        // (line 642): isOn() OR isOn().
        bool radio_on = wifi_config.isOn() || bt_config.isOn();
        if ((on == 1 && radio_on) || (on == 0 && !radio_on)) {
            log_to(out, on ? "Radio already on" : "Radio already off");
            return Error::Ok;
        }

        if (on) {
            // ON: persist wifi_mode from wifi_on_mode (in user-control
            // mode), then reboot. Boot brings WiFi up with a fresh
            // heap, sidestepping the bring-up leak in . BT comes
            // up at boot per its own persisted setting.
            if (config->_wifiMode == -1) {
                const char* restoreMode = "STA>AP";  // default
                switch (wifi_on_mode->get()) {
                    case 1: restoreMode = "STA"; break;
                    case 2: restoreMode = "AP"; break;
                    case 3: restoreMode = "STA>AP"; break;
                }
                wifi_mode->setStringValue((char*)restoreMode);
            }
            log_to(out, "Restarting to enable WiFi");
            COMMANDS::restart_MCU();
            return Error::Ok;
        }

        // OFF: in-session teardown + persist user intent. Mirrors the
        // OLED "Turn WiFi OFF" handler at Protocol.cpp.
        //
        // Save active mode to wifi_on_mode unconditionally (even when
        // YAML pins the mode) — wifi_on_mode is the only NVS record
        // of the live mode and is needed by any future ON path.
        {
            int8_t activeMode = (config->_wifiMode >= 0) ? config->_wifiMode : wifi_mode->get();
            if (activeMode != wifi_on_mode->get()) {
                const char* modeStr = "STA>AP";  // default
                switch (activeMode) {
                    case 1: modeStr = "STA"; break;
                    case 2: modeStr = "AP"; break;
                    case 3: modeStr = "STA>AP"; break;
                }
                wifi_on_mode->setStringValue((char*)modeStr);
            }
        }
        // ( Stage 2) This handler runs on the wifi_task (HTTP /command) or core-1
        // ($ESP/$Wifi/Mode=Off from USB/telnet) — never the poller. Fire-and-forget the
        // teardown: the wifi_task deletes the servers at a safe point (NEVER block core-1
        // on a parked WiFi socket op; NEVER let the wifi_task delete the server it is
        // running inside handle()).
        wifi_config.requestEnd();
        bt_config.end();
        if (config->_wifiMode == -1) {
            // User control: persist OFF to NVS so it survives reboots.
            // Skip when YAML pins the mode — boot would override.
            wifi_mode->setStringValue((char*)"Off");
        }

        // Refresh the OLED settings menu so the toggle label reflects the new state.
        // ( Stage 2 / B3 + Stage 2b / F3) rebuild_settings_menu() rewrites the
        // doubly-linked menu list the poller renders, so it needs the poller suspended.
        // This handler runs on the wifi_task (HTTP /command) OR core-1 ($Wifi from
        // USB/telnet). On core-1 we suspend+rebuild+resume (the poller is a different
        // task; serialized with the OLED handler since both are core-1). On the
        // wifi_task we SKIP it: a cross-task vTaskSuspend(pollingTask) here would race
        // the OLED handler's own suspend (vTaskSuspend is not nest-counted -> one
        // resume frees the poller mid-rebuild = menu corruption). The label refreshes
        // on the next OLED interaction; a Web-initiated change doesn't need the OLED
        // updated synchronously. (WiFi-ON always reboots, which refreshes everything.)
        if (config && config->_oled && config->_oled->_menu && pollingTask &&
            xTaskGetCurrentTaskHandle() != wifiTask) {
            // Arena lock before the suspension (with_poller_suspended): the
            // poller may hold it mid-draw.
            with_poller_suspended([] { config->_oled->_menu->rebuild_settings_menu(); });
        }

        log_to(out, config->_wifiMode == -1 ? "WiFi off" : "WiFi off until restart");
        return Error::Ok;
    }

    static Error showWebHelp(char* parameter, AuthenticationLevel auth_level, Channel& out) {  // ESP0
        log_to(out, "Persistent web settings - $name to show, $name=value to set");
        log_to(out, "ESPname FullName         Description");
        log_to(out, "------- --------         -----------");
        ;
        for (Setting* setting : Setting::List) {
            if (setting->getType() == WEBSET) {
                log_to(out,
                       "",
                       LeftJustify(setting->getGrblName() ? setting->getGrblName() : "", 8)
                           << LeftJustify(setting->getName(), 25 - 8) << setting->getDescription());
            }
        }
        log_to(out, "");
        log_to(out, "Other web commands: $name to show, $name=value to set");
        log_to(out, "ESPname FullName         Values");
        log_to(out, "------- --------         ------");

        for (Command* cp : Command::List) {
            if (cp->getType() == WEBCMD) {
                LogStream s(out, "");
                s << LeftJustify(cp->getGrblName() ? cp->getGrblName() : "", 8) << LeftJustify(cp->getName(), 25 - 8);
                if (cp->getDescription()) {
                    s << cp->getDescription();
                }
            }
        }
        return Error::Ok;
    }

    void make_authentication_settings() {
#ifdef ENABLE_AUTHENTICATION
        new WebCommand("password", WEBCMD, WA, "ESP555", "WebUI/SetUserPassword", setUserPassword);
        user_password  = new StringSetting("User password",
                                          WEBSET,
                                          WA,
                                          NULL,
                                          "WebUI/UserPassword",
                                          DEFAULT_USER_PWD,
                                          MIN_LOCAL_PASSWORD_LENGTH,
                                          MAX_LOCAL_PASSWORD_LENGTH,
                                          &COMMANDS::isLocalPasswordValid);
        admin_password = new StringSetting("Admin password",
                                           WEBSET,
                                           WA,
                                           NULL,
                                           "WebUI/AdminPassword",
                                           DEFAULT_ADMIN_PWD,
                                           MIN_LOCAL_PASSWORD_LENGTH,
                                           MAX_LOCAL_PASSWORD_LENGTH,
                                           &COMMANDS::isLocalPasswordValid);
#endif
    }

    void make_web_settings() {
        make_authentication_settings();
        // If authentication enabled, display_settings skips or displays <Authentication Required>
        // RU - need user or admin password to read
        // WU - need user or admin password to set
        // WA - need admin password to set
        new WebCommand(NULL, WEBCMD, WG, "ESP800", "Firmware/Info", showFwInfo, anyState);
        new WebCommand(NULL, WEBCMD, WU, "ESP420", "System/Stats", showSysStats, anyState);
        new WebCommand("RESTART", WEBCMD, WA, "ESP444", "System/Control", setSystemMode);
        new WebCommand("RESTART", WEBCMD, WA, NULL, "Bye", restart);

        new WebCommand(NULL, WEBCMD, WU, "ESP720", "LocalFS/Size", localFSSize);
        new WebCommand("FORMAT", WEBCMD, WA, "ESP710", "LocalFS/Format", formatLocalFS);
        new WebCommand("path", WEBCMD, WU, "ESP701", "LocalFS/Show", showLocalFile);
        new WebCommand("path", WEBCMD, WU, "ESP700", "LocalFS/Run", runLocalFile);
        new WebCommand("path", WEBCMD, WU, NULL, "LocalFS/List", listLocalFiles);
#if 0
        new WebCommand("path", WEBCMD, WU, NULL, "LocalFS/ListJSON", listLocalFilesJSON);
#endif
        new WebCommand("path", WEBCMD, WU, NULL, "LocalFS/Delete", deleteLocalFile);
        new WebCommand("path", WEBCMD, WU, NULL, "LocalFS/Rename", renameLocalObject);
        new WebCommand("path", WEBCMD, WU, NULL, "LocalFS/Backup", backupLocalFS);
        (new WebCommand("path", WEBCMD, WU, NULL, "LocalFS/Restore", restoreLocalFS))->setLocalOnly();
        (new WebCommand("path", WEBCMD, WU, NULL, "LocalFS/Migrate", migrateLocalFS))->setLocalOnly();
        new WebCommand(NULL, WEBCMD, WU, NULL, "LocalFS/Hashes", showLocalFSHashes);

        new WebCommand("path", WEBCMD, WU, "ESP221", "SD/Show", showSDFile);
        new WebCommand("path", WEBCMD, WU, "ESP222", "SD/Checksum", checksumSDFile);
        new WebCommand("path", WEBCMD, WU, "ESP223", "SD/Size", sizeSDFile);
        new WebCommand("path", WEBCMD, WU, "ESP220", "SD/Run", runSDFile);
        new WebCommand("file_or_directory_path", WEBCMD, WU, "ESP215", "SD/Delete", deleteSDObject);
        new WebCommand("path", WEBCMD, WU, NULL, "SD/Rename", renameSDObject);
        new WebCommand(NULL, WEBCMD, WU, "ESP210", "SD/List", listSDFiles);
        new WebCommand(NULL, WEBCMD, WU, NULL, "SD/ListMenu", listMenuCache);
        new WebCommand(NULL, WEBCMD, WU, "ESP200", "SD/Status", showSDStatus);

        new WebCommand("ON|OFF", WEBCMD, WA, "ESP115", "Radio/State", setRadioState);

        new WebCommand("P=position T=type V=value", WEBCMD, WA, "ESP401", "WebUI/Set", setWebSetting);
        new WebCommand(NULL, WEBCMD, WU, "ESP400", "WebUI/List", listSettings, anyState);
        new WebCommand(NULL, WEBCMD, WG, "ESP0", "WebUI/Help", showWebHelp, anyState);
        new WebCommand(NULL, WEBCMD, WG, "ESP", "WebUI/Help", showWebHelp, anyState);

#ifdef ENABLE_WIFI
        new WebCommand(NULL, WEBCMD, WA, "ESP900", "RSS/getLastUpdateTime", getRssLastUpdateTime);
        new WebCommand(NULL, WEBCMD, WA, "ESP901", "RSS/syncRssFeed", syncRssFeed);
        new WebCommand(NULL, WEBCMD, WA, "ESP902", "RSS/listRssFeed", listRssFeed);
#endif
        new WebCommand(NULL, WEBCMD, WA, "ESP903", "Homed", getHomed);
    }
}
