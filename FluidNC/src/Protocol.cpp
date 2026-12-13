// Copyright (c) 2011-2016 Sungeun K. Jeon for Gnea Research LLC
// Copyright (c) 2009-2011 Simen Svale Skogsrud
// Copyright (c) 2018 -	Bart Dring
// Use of this source code is governed by a GPLv3 license that can be found in the LICENSE file.

/*
  Protocol.cpp - execution state machine
*/

#include "Protocol.h"
#include "OutputQueueRules.h"  // the enqueue wait/drop policy (host-tested)
#include "HoldController.h"  // the feed-hold / park / resume state machine (moved out of this file)
#include <new>  // std::bad_alloc (PR 4 gate, R5)
#include "Serial.h"  // ( Stage 1) allChannels.drainTxRings(), g_net_tx_dirty/g_net_tx_dropped
#include "JobRecord.h"  // d3 hooks J1-J20
#include "MacroSlot.h"  // a macro's claim: lineReturned, abandon (spec 2.4.1)
#include "ApiV2Rules.h"  // runQueuedControl: the dequeue half of an API control (spec 5.3)
#include "ApiUnlockHandshake.h"  // the API start's unlock on this task (audit 2026-12-13 )
#include "HomeBeforeRun.h"   // pure home-before-run decision (unit-tested)
#include "GCode.h"           //  emit_pause_instruction_clear / reemit_pause_instruction
#include "CompletionMark.h"  // : strip-on-start helper
#include "TimeReached.h"     // : wrap-safe long-press threshold
#include "Config.h"
#include "Error.h"
#include "Event.h"
#include "Menu.h"

#include "Flashing.h"
#include "Logging.h"
#include "HeapWarnLimiter.h"  //  R1e: the "Low memory" warning rate
#include "Driver/localfs.h"  // : localfs_damaged
#include <esp_heap_caps.h>  //  largest-free-block in the low-memory trace
#include <atomic>           // ( SF-3) activeChannel cross-core UAF guard
#include "Machine/MachineConfig.h"
#include "Machine/Homing.h"
#include "Machine/Macros.h"  // run_deferred_macros (F5)
#include "Report.h"         // report_feedback_message
#include "Limits.h"         // limits_get_state, soft_limit
#include "Planner.h"        // plan_get_current_block
#include "MotionControl.h"  // PARKING_MOTION_LINE_NUMBER
#include "Settings.h"       // settings_execute_startup
#include "SettingsDefinitions.h"  // : completion_marking
#include "Machine/LimitPin.h"
#include "MediaGen.h"              // the XModem blind-period handoff (spec 6.2); execute's media check (spec 8.4)
#include "FluidPath.h"             // execute's size stat (spec 8.4)
#include "MediaLock.h"             // the open under the media lock (spec 2.7 step 4, 9.6)
#include "StartFw.h"               // the rollback's put-back at release (spec 9.4)
#include "StartPrep.h"             // StartPrep::putBack
#include "Driver/fluidnc_gpio.h"  // poll_gpios
#include "System.h"
#include "WebUI/RSSReader.h"
#include "WebUI/ApiV2.h"  // noteSdMutation, the fsmut invalidate hook
#include "FsMutate.h"     // fsmut::install
#include "WebUI/WifiConfig.h"
#include "SSD1306_I2C.h"  // synchronous OLED flush before reboot
#include "SDFiles/SDFileTable.h"  // sd_table().mutex() — arena lock for the run-file path
#include "SDFiles/SDBrowser.h"    // SDBrowser::activate
#ifdef ENABLE_WIFI
#    include <WiFi.h>
#    include "WebUI/WSChannel.h"  // WSChannels::serviceAuthChange (pairing, spec 4.7)
#endif
#include "WifiReconnectRecord.h"
#include "Pairing/PairMenuText.h"   // pairing menu messages
#include "Pairing/PairingService.h"  // list/forget/forgetAll/allowOpen/resetForFactory
#include "Pairing/FlowBook.h"        // the code flow behind "Pair new device"
#include "Pairing/ScopedSuspend.h"   // with_poller_suspended: arena lock, then the suspension

#include <filesystem>
#include <functional>
#include <string>
#include <cstring>  // strcmp
#include <optional> // menu_claim
#include <mutex>    // std::unique_lock — arena lock across activate -> path copy-out

// External function for config recovery
extern void copyRecoveryConfigAndRestart();

volatile ExecAlarm rtAlarm;  // Global realtime executor bitflag variable for setting various alarms.

std::map<ExecAlarm, const char*> AlarmNames = {
    { ExecAlarm::None, "None" },
    { ExecAlarm::HardLimit, "Hard Limit" },
    { ExecAlarm::SoftLimit, "Soft Limit" },
    { ExecAlarm::AbortCycle, "Abort Cycle" },
    { ExecAlarm::ProbeFailInitial, "Probe Fail Initial" },
    { ExecAlarm::ProbeFailContact, "Probe Fail Contact" },
    { ExecAlarm::HomingFailReset, "Homing Fail Reset" },
    { ExecAlarm::HomingFailDoor, "Homing Fail Door" },
    { ExecAlarm::HomingFailPulloff, "Homing Fail Pulloff" },
    { ExecAlarm::HomingFailApproach, "Homing Fail Approach" },
    { ExecAlarm::SpindleControl, "Spindle Control" },
    { ExecAlarm::ControlPin, "Control Pin Initially On" },
    { ExecAlarm::HomingAmbiguousSwitch, "Ambiguous Switch" },
};

volatile bool rtReset;

static volatile bool rtSafetyDoor;

volatile bool runLimitLoop;  // Interface to show_limits()

static char line[LINE_BUFFER_SIZE];     // Line to be executed. Zero-terminated.
static char comment[LINE_BUFFER_SIZE];  // Line to be executed. Zero-terminated.
// static uint8_t line_flags           = 0;
// static uint8_t char_counter         = 0;
// static uint8_t comment_char_counter = 0;

volatile bool rcServoZCal = false;
float rcServoZOriginalPos = -99999.0f;

void clearRcServoCalibration() {
    rcServoZCal = false;
    rcServoZOriginalPos = -99999.0f;
}

// Forward declarations for the polling-task / main-loop handshake globals
// defined later in this file. protocol_reset() clears them so a line that
// was grabbed by the polling task but not yet dispatched does not survive
// the reset boundary.
extern std::atomic<Channel*> activeChannel;
extern char                  activeLine[];

// The overflow result of the line in activeLine, taken from its channel when the
// polling task publishes the line, so a later flushRx() of that channel cannot
// erase it before the protocol task dispatches the line. Stored before
// activeChannel is published; read by the protocol task after it loads
// activeChannel.
static std::atomic<bool> activeLineOverflow { false };

void protocol_reset() {
    probeState             = ProbeState::Off;
    soft_limit             = false;
    rtReset                = false;
    rtSafetyDoor           = false;
    spindle_stop_ovr.value = 0;

    // Drop any line the polling task had stashed for the main loop but
    // had not yet been dispatched. After reset, gc_init() zeros gc_state
    // (including feed_rate); without this clear, the next iteration of
    // protocol_main_loop would dispatch the stale line against a freshly
    // zeroed parser and raise Error 22 (Gcode undefined feed rate) for any
    // G1/G2/G3 line that relies on the prior modal feed rate. The pointer
    // may also reference a channel that is in the kill queue and about to
    // be deleted; clearing here prevents a downstream dereference.
    activeChannel.store(nullptr);
    activeLine[0] = '\0';
    activeLineOverflow.store(false);
    // Reset before open (spec 5.5, PD9), on every reset, job or not: the cause
    // is latched first (an alarm raised by the reset path itself, such as
    // HomingFailReset, after protocol_do_alarm last ran), then the reset
    // cancels an Accepted or Homing record and retires every admission handle,
    // so a launch queued before the reset never opens a file. A homing reset
    // ends here as cancelled (spec 7): Homing::fail(HomingFailReset) ran first,
    // but onHomingFailed ignores that cause, so this onAlarm is J19a. onAlarm is
    // a no-op on a record that is already terminal. onAlarm then onReset, both
    // RAM only: neither makes a store call, so nothing waits on the suspended poller.
    // onReset also clears the launch phase (K4), so a launch queued before the reset (Ready or
    // AwaitingHome) never homes or opens; its removed mark stays for the rollback at release.
    if (rtAlarm != ExecAlarm::None) {
        JobRec::instance().onAlarm((int32_t)rtAlarm, false);
    }
    JobRec::instance().onReset();

    // Do not clear rtAlarm because it might have been set during configuration
    // rtAlarm = ExecAlarm::None;
}

// Final review, I1: a popup on a launch path is best effort. popup_msg allocates (its
// std::string argument is built here, inside the try), and out of memory there must
// not unwind a launch that already holds an admission.
static void popup_best_effort(const char* msg, int dly) noexcept {
    try {
        if (config->_oled) {
            config->_oled->popup_msg(msg, dly);
        }
    } catch (...) {}
}

// The unwind guard's clear (JobLaunch::UnwindGuard): the launch for `a`, in any phase, goes to
// None, so a throw between the take and the open leaves no launch waiting.
static void drop_launch_noexcept(const JobRec::Admission& a) noexcept {
    JobRec::instance().dropLaunch(a);
}

// The SD-relative form of a canonical SD path ("/sd/a.nc" -> "/a.nc"); any other path as is.
static const char* sd_shown(const char* path) {
    if (std::strncmp(path, "/sd/", 4) == 0) {
        return path + 3;
    }
    return path;
}

// The path a launch's log lines and the OLED show: SD-relative for an SD launch ("/sd/a.nc" ->
// "/a.nc", the form Studio matches), else the canonical path.
static const char* launch_shown(const JobRec::LaunchSpec& spec) {
    return spec.fs == JobRec::LaunchFs::Sd ? sd_shown(spec.path) : spec.path;
}

JobLaunch::Result protocol_execute_job_file(const JobRec::LaunchTicket& t, bool after_homing, Error& openErr) {
    openErr = Error::Ok;
    // Ruling 9: every launch opens with allChannels and LEVEL_ADMIN (InputFile never reads
    // either; the requesting channel may be gone by now). The path is the launch's canonical one
    // ("/sd/...", "/littlefs/..."), a fixed buffer in the caller's static ticket: no allocation.
    const JobRec::Admission& a    = t.handle;
    const char*              full = t.spec.path;
    const char*              fs   = t.spec.fs == JobRec::LaunchFs::Sd ? "sd" : "";
    InputFile*               infile = nullptr;
    // Spec 2.7 step 4, 9.6: an SD launch runs check, open and sameCard under MediaLock
    // (JobLaunch::execute takes it). Lock order: this task never reaches here inside
    // with_poller_suspended or between stop_polling and start_polling.
    // Plan finding 2: the last FluidPath reference's destructor redraws the OLED menu
    // (print_current_menu, which takes the SD arena lock), and nothing under MediaLock may
    // take the arena lock. So sdRef, declared before execute and emplaced by check first
    // thing for every SD launch, holds a reference across the whole locked section: the
    // stat's FluidPath, a failed `new InputFile`'s and discard()'s are never the last one.
    // sdRef dies after execute has released the lock. A failed mount leaves it empty (no
    // reference taken); check then fails the launch with no stat and no open (review fix 1).
    const bool               onSd = t.spec.fs == JobRec::LaunchFs::Sd;
    std::optional<FluidPath> sdRef;
    std::string              openWhat;  // a failed open's filesystem error, logged after the lock
    // Spec 8.4: what execute re-checks before the open, read here on this task outside the
    // record's critical section. An SD start, under the media lock: the card generation
    // (JobLaunch::sdCheck), and for an API start (needSize) the size of the file open()
    // opens. Review fix 1: with no SD reference (the sdRef mount failed, or bad_alloc) no
    // stat or open runs: a mount they made later would leave their FluidPath as the last
    // reference, destroyed under the lock. The check reports kNoMediaGen (a Mismatch, J4/J5)
    // and the failure is the card's (error:60, "microSD card not detected"). The generation
    // is read after the sdRef mount, and again after the stat (PR 4 gate, R3): a media change
    // during the stat reports a generation no admission holds, so a size read from a swapped
    // card can never pass. A LocalFS start (an API start only reaches here) compares no SD
    // generation (spec 9.6). The stat uses the same name and fs, and the same throwing
    // FluidPath construction FileStream uses. A plain read: no fsmut wrapper and no
    // reservation. Nothing escapes: any throw (no card, bad_alloc) leaves the size unknown,
    // a Mismatch for an API start, and so the existing open failure.
    auto statSize = [&](bool& known, uint32_t& size) {
        known = false;
        size  = 0;
        if (full[0] == '\0') {
            return;
        }
        try {
            FluidPath       fp { full, fs };
            std::error_code ec;
            auto            n = stdfs::file_size(fp, ec);
            if (!ec && n <= UINT32_MAX) {
                known = true;
                size  = static_cast<uint32_t>(n);
            }
        } catch (...) {
            known = false;
        }
    };
    auto check = [&](bool needSize) -> JobRec::ExecCheck {
        bool     known = false;
        uint32_t size  = 0;
        if (!onSd) {
            const uint32_t gen = MediaGen::current();  // unused by beginExecute: no has_media
            if (needSize) {
                statSize(known, size);
            }
            return JobRec::ExecCheck { gen, known, size };
        }
        // The throwing form inside a try: a failed mount or bad_alloc leaves sdRef empty
        // (no reference taken) and escapes nothing.
        try {
            sdRef.emplace("/sd", "sd");
        } catch (...) {}
        if (!sdRef) {
            openErr = Error::FsFailedMount;
            return JobLaunch::sdCheck(false, false, false, 0, 0, false, 0);
        }
        const bool     blind_before = MediaGen::blind();
        const uint32_t before       = MediaGen::current();
        if (needSize) {
            statSize(known, size);
        }
        const bool blind_after = MediaGen::blind();
        return JobLaunch::sdCheck(true, blind_before, blind_after, before, MediaGen::current(), known, size);
    };
    // Spec 9.6, 11 item 3: after the open, still under the lock, the card must be the one
    // the start admitted and the card detect not blind; otherwise execute discards the file.
    auto sameCard = [](uint32_t gen) -> bool { return JobLaunch::cardUnchanged(MediaGen::current(), MediaGen::blind(), gen); };
    auto       open   = [&]() -> bool {
        if (full[0] == '\0') {
            openErr = Error::InvalidValue;
            return false;
        }
        try {
            infile = new InputFile(fs, full, WebUI::AuthenticationLevel::LEVEL_ADMIN, allChannels, a);
            return true;
        } catch (const std::filesystem::filesystem_error& e) {
            openErr = Error::FsFailedMount;
            // Logged after execute, outside the media lock (an SD open runs under it).
            try {
                openWhat = e.what();
            } catch (...) {}  // I1: the copy allocates; out of memory it must not escape the open
        } catch (Error err) {
            openErr = err;
        } catch (...) {
            // Final review, I1: bad_alloc from new InputFile (or anything else the
            // constructor throws) is the same failed open (J4/J5), reported with no
            // log line, which would allocate. Uncaught it would end the protocol task.
            openErr = Error::FsFailedOpenFile;
        }
        return false;
    };
    // F11: J3 refused the open. The file was never started or registered, so
    // deleting it fires no job, OLED, log or position side effect (~InputFile).
    auto discard = [&]() {
        delete infile;
        infile = nullptr;
    };
    JobLaunch::Result r = JobLaunch::execute(JobRec::instance(), a, after_homing, MediaLock::mutex(), check, sameCard, open, discard);
    sdRef.reset();  // after the lock: this may be the last SD reference (menu redraw)
    if (!openWhat.empty()) {
        try {
            log_error("Cannot open file: " << full << " (" << openWhat << ")");
        } catch (...) {}  // I1: the log allocates; out of memory it must not escape the launch
    }
    if (r == JobLaunch::Result::OpenFailed && openErr == Error::Ok) {
        // Spec 8.4: the re-check ended the record before any open was tried, or the
        // card changed during the open. Reported as the failed open it stands for.
        openErr = Error::FsFailedOpenFile;
    }
    if (r == JobLaunch::Result::Opened) {
        // Started and registered only after J3, so the poller never reads a
        // file execute may still discard.
        try {
            infile->startJob();
            allChannels.registration(infile);
        } catch (...) {
            // (Task 22b) startJob or registration threw (std::system_error from
            // a lock, bad_alloc from push_back). J3 already ran, so the record
            // is Running and teardownPending() is set. Leaking the unregistered
            // file would refuse every launch and upload until reboot, and
            // rethrowing would end the protocol task. Instead: end the record
            // (J8, as a read failure), then delete the file. registration did
            // not complete (push_back is all-or-nothing and the guard unlocks),
            // so the poller never saw it. ~InputFile closes the file and then
            // ends the teardown (onFileClosed). The explicit onFileClosed(a)
            // after it is a no-op once the destructor has run it; it stays as
            // a backstop. It matches only this admission, so it cannot end a newer
            // job's teardown. Reported as a failed open: every caller already
            // logs or replies for OpenFailed, so nothing is logged here (a log
            // line allocates, and could throw again).
            // J8 is not identity-checked (it ends whatever live record is
            // Running), which is safe here: this launch's J3 made the record
            // Running just above on this task, and no other launch can be
            // admitted while it is non-terminal and teardownPending() is set,
            // so the only Running record this can end is this launch's own.
            // If a reset or cancel already moved it on, J8 is a no-op.
            JobRec::instance().onReadError((int32_t)Error::FsFailedOpenFile);  // d3 J8
            // PR3 review fix 3: the normal destructor runs the OLED post-run
            // menu (an allocating copy), logs and syncs position before it
            // closes; under continued OOM that throws out of the noexcept
            // destructor and ends the task. Abandoned, it only clears the
            // OLED latch, closes and ends the teardown.
            infile->abandonLaunch();
            delete infile;
            infile = nullptr;
            JobRec::instance().onFileClosed(a);
            openErr = Error::FsFailedOpenFile;
            return JobLaunch::Result::OpenFailed;
        }
    }
    return r;
}

// The open-failure popup of a launch, as the menu launchers showed it before the open moved here.
static void launch_open_failed_popup(Error openErr) noexcept {
    popup_best_effort(openErr == Error::FsFailedMount ? "microSD card not\ndetected" : "Cannot open\nSD file", 3000);
}

// The launch that waited for homing opens here, on the protocol task (final review F2): homing's
// end only published it (OpenAfterHome). A bare $H, or a launch a reset or a cancel already
// dropped, opens nothing. An alarm or a door since homing ended: the run ends as a failed open
// after homing (J5), and nothing opens outside Idle.
static void protocol_open_after_homing() {
    static JobRec::LaunchTicket s_launch;  // a static: never a 280-byte local on this task
    const JobRec::LaunchTake    take = JobRec::instance().takeOpenAfterHome(sys.state == State::Idle, s_launch);
    if (take == JobRec::LaunchTake::Abandoned) {
        // takeOpenAfterHome ended the record (J5). Studio matches this line: keep its text.
        log_error("Cannot open SD file after homing: " << launch_shown(s_launch.spec) << " (" << errorString(Error::IdleError) << ")");
        popup_best_effort("Could not open\nfile after homing", 3000);
        return;
    }
    if (take != JobRec::LaunchTake::Open) {
        return;  // None, or Dropped
    }
    // Final review, I1: an unwind before the open below drops the launch and ends this
    // admission (J5).
    JobLaunch::UnwindGuard unwind(JobRec::instance(), s_launch.handle, drop_launch_noexcept);
    const char*            shown = launch_shown(s_launch.spec);
    if (config->_oled) {
        config->_oled->clear_popup();  // dismiss "Homing before file run…"
    }
    // Studio matches this line and the failure below (BT_SVG LineClassifier.cpp): keep their text.
    log_info("Running file after homing: " << shown);
    if (s_launch.spec.fs == JobRec::LaunchFs::Sd && config->_oled && config->_oled->_menu) {
        config->_oled->_menu->set_completed_file(s_launch.spec.path);  // canonical; Menu logs it SD-relative
    }
    Error openErr = Error::Ok;
    switch (protocol_execute_job_file(s_launch, true, openErr)) {
        case JobLaunch::Result::Opened:
        case JobLaunch::Result::Stale:  // a reset or a newer admission retired it: report nothing
            break;
        case JobLaunch::Result::OpenFailed:  // d3 J5, made by execute
            log_error("Cannot open SD file after homing: " << shown << " (" << errorString(openErr) << ")");
            popup_best_effort("Could not open\nfile after homing", 3000);
            break;
    }
}

// Spec 2.7 step 4: the protocol task launches every job, at the top of a pass, after the release.
// A launcher (a line, a menu press, the API) only installs the job and its launch (step 3); here
// the Ready launch is taken, then homed first (an SD launch on an unhomed machine) or opened. A
// launch whose homing ended (OpenAfterHome) opens here too.
// The ticket is a static (Global Constraints: about 280 bytes, never a local on this task).
static void protocol_launch_ready() {
    if (!JobRec::instance().launchReadyHint()) {
        return;
    }
    // Final review F1: a reset raised (mc_reset) but not yet serviced launches nothing. Draining
    // events can raise rtReset after this pass's reset check; protocol_exec_rt_system services it
    // on this pass (onReset then drops the launch) before the next pass gets here.
    if (rtReset || sys.abort) {
        return;
    }
    protocol_open_after_homing();
    static JobRec::LaunchTicket s_launch;
    const bool                  homed         = config->_axes->_homed;
    const bool                  canHome       = config->_kinematics->canHome(0);
    const bool                  hasRealCycles = config->_axes->hasRealHomingCycles();
    const bool                  eggbot        = config->getMachineType() == Machine::MachineType::EggBot;
    const bool                  wantHome      = protocol_should_home_before_run(homed, canHome, hasRealCycles, eggbot);
    const JobRec::LaunchTake    take          = JobRec::instance().takeLaunch(wantHome, sys.state == State::Idle, s_launch);
    if (take == JobRec::LaunchTake::Abandoned) {
        // Ruling 18: an alarm or a door between the install and this pass. takeLaunch ended the
        // record (J4, open_failed); nothing homes or opens outside Idle.
        log_warn("File run abandoned: machine not idle: " << launch_shown(s_launch.spec));
        return;
    }
    if (take != JobRec::LaunchTake::Home && take != JobRec::LaunchTake::Open) {
        return;  // None, or Dropped (a reset or a cancel retired it first)
    }
    // Finding 3c: from the take to the open, an unwind (bad_alloc from a log line or a popup)
    // drops the launch and ends the admission (J4, or J5 once homing started), so no Accepted
    // record is left with an AwaitingHome phase.
    JobLaunch::UnwindGuard unwind(JobRec::instance(), s_launch.handle, drop_launch_noexcept);
    const char*            shown = launch_shown(s_launch.spec);
    if (take == JobRec::LaunchTake::Home) {
        // Studio matches this line (BT_SVG LineClassifier.cpp): keep its text.
        log_info("Unhomed - homing before file run: " << shown);
        popup_best_effort("Homing before file run...", 0);
        // d3 J2, for this launch only (ruling 14). False: an apiCancel on wifi_task (J15a) dropped
        // the launch after the take and ended its record, so nothing homes.
        if (!JobRec::instance().onHomingStarted(s_launch.handle)) {
            if (config->_oled) {
                config->_oled->clear_popup();  // dismiss "Homing before file run..."
            }
            return;
        }
        Machine::Homing::run_cycles(Machine::Homing::AllCycles);
        // run_cycles can return without starting a cycle and without calling Homing::done or
        // Homing::fail (no cycle defined for the homing axes, for one). Nothing would then open
        // the file or end its record, and a record left in Homing refuses every later start and
        // upload on an Idle machine (K11). If the machine is not homing and the launch still waits
        // for homing, the run ends here as a failed open. (A homing that already finished inside
        // run_cycles has published the launch, OpenAfterHome, so this leaves it alone.)
        if (sys.state != State::Homing && JobRec::instance().dropAwaitingHome(s_launch.handle)) {
            JobRec::instance().onOpenAfterHomingFailed(s_launch.handle);
            log_warn("Homing did not start; file run abandoned: " << shown);
            popup_best_effort("Cannot home.\nFile not run.", 3000);
        }
        return;
    }
    // Ruling 10: every SD open notes the OLED's completed file first (canonical; logged SD-relative).
    if (s_launch.spec.fs == JobRec::LaunchFs::Sd && config->_oled && config->_oled->_menu) {
        config->_oled->_menu->set_completed_file(s_launch.spec.path);  // canonical; Menu logs it SD-relative
    }
    Error openErr = Error::Ok;
    switch (protocol_execute_job_file(s_launch, false, openErr)) {
        case JobLaunch::Result::Opened:
        case JobLaunch::Result::Stale:  // a reset or a newer admission retired it: report nothing
            break;
        case JobLaunch::Result::OpenFailed:  // d3 J4, made by execute
            log_error("Cannot open SD file: " << shown << " (" << errorString(openErr) << ")");
            launch_open_failed_popup(openErr);
            break;
    }
}

// Homing::done: publish the launch that waited for homing (AwaitingHome -> OpenAfterHome, checked
// by handle and record under the record lock). Nothing opens or registers here: Homing::done can
// run on wifi_task (a /command [ESP222] pumps realtime events). The protocol loop opens it.
void protocol_on_homing_done() {
    JobRec::instance().onHomingDone();
}

void protocol_on_homing_failed() {
    // d3 J6/J19; Homing::fail set rtAlarm just before. When it ends the job's record it also
    // drops the job's AwaitingHome launch (ruling 13), and only then is there a popup to show.
    if (JobRec::instance().onHomingFailed((int32_t)rtAlarm)) {
        if (config->_oled) {
            config->_oled->clear_popup();
        }
        popup_best_effort("Homing before file\nrun unsuccessful", 3000);
    }
}

static int32_t idleEndTime = 0;


/*
  PRIMARY LOOP:
*/
static void request_safety_door() {
    rtSafetyDoor = true;
}

TaskHandle_t outputTask = nullptr;

// ( Stage 2) The dedicated low-priority core-0 WiFi task: runs wifi_config.handle()
// (WS/HTTP/telnet/rss) + the TX-ring drain, off the real-time tasks, so a blocking
// socket op can never freeze input/OLED/USB/motion. nullptr until start_polling().
// At GLOBAL scope (WifiConfig.cpp externs ::wifiTask for the teardown task-check).
TaskHandle_t wifiTask = nullptr;

xQueueHandle message_queue;

struct LogMessage {
    Channel* channel;
    void*    line;
    bool     isString;
};

// Count of messages dropped because the output queue stayed full past the
// bounded enqueue wait. Nonzero means a channel was not draining (e.g. the host
// stopped reading); the data is discarded rather than wedging the producer.
// Incremented from every task that logs, so atomic; reported by [ESP420]
// (output_messages_dropped()).
static std::atomic<uint32_t> messages_dropped { 0 };

uint32_t output_messages_dropped() {
    return messages_dropped.load(std::memory_order_relaxed);
}

//  Full-mute diagnostics. Query-only via [ESP420]; cheap (a few millis()
// reads per delivered line). These let a field or bench observer tell whether the
// core-0 comms tasks are still advancing, and WHICH channel write is slow, at the
// moment all transports go silent — the discriminator between a software stall and
// a USB-Serial-JTAG peripheral drop.
volatile uint32_t g_output_hb        = 0;   // ++ per output_loop iteration (drainer liveness)
volatile uint32_t g_poll_hb          = 0;   // ++ per polling_loop iteration (poller liveness)
volatile uint32_t g_wifi_hb          = 0;   // ( Stage 2) ++ per wifi_task iteration — proves the
                                            // wifi_task is NOT starved (the P-B priority check) and is
                                            // the task allowed to block on a socket.
volatile uint32_t g_last_deliver_ms  = 0;   // millis() when the last deliver_message returned
volatile uint32_t g_max_write_ms     = 0;   // worst single channel write since boot
volatile uint32_t g_write_stalls     = 0;   // channel writes that took >= FULLMUTE_STALL_MS
char              g_stuck_channel[24] = "";  // name of the channel of the most recent slow write
volatile uint32_t g_usb_tx_drops     = 0;   // USB writes that returned short (HWCDC tx timeout)
volatile uint32_t g_usb_last_tx_ms   = 0;   // millis() of the last full-length USB write
//  attribution probes added after the spec scrutiny: localize the polling
// freeze to a specific call, and name the slow broadcast LEAF (the aggregate
// "all" name cannot — AllChannels is itself Channel("all")).
volatile uint8_t  g_poll_phase        = 0;  // which polling_loop call is active; frozen g_poll_hb => stuck here
char              g_poll_chan[24]      = "";// ( r3) channel whose pollLine the poller is in (pphase 41/42)
volatile uint32_t g_bcast_slow_ms     = 0;  // worst single per-leaf broadcast write
char              g_bcast_slow_leaf[24] = "";// name of the slowest broadcast leaf (USB/WS/OLED/...)
volatile uint32_t g_bcast_slow_count  = 0;  // per-leaf broadcast writes >= the leaf threshold
volatile uint8_t  g_wifi_svc          = 0;  // ( r4) WiFi service the wifi_task is in (1=unused 2=web 3=telnet 4=rss)
volatile uint8_t  g_out_netwrite      = 0;  // ( r4) output_loop parked in a network leaf write (1=ws 2=telnet)
static const uint32_t FULLMUTE_STALL_MS = 50;

// Deliver one queued message to its channel, reclaiming a heap string payload.
static void deliver_message(const LogMessage& msg) {
    if (msg.channel) {
        //  time the actual channel write so a wedge can be attributed to a
        // specific channel (USB vs WS vs OLED) rather than guessed.
        uint32_t t0 = millis();
        if (msg.isString) {
            std::string* s = static_cast<std::string*>(msg.line);
            if (s) {
                msg.channel->println(s->c_str());
            }
            delete s;
        } else {
            const char* cp = static_cast<const char*>(msg.line);
            if (cp) {
                msg.channel->println(cp);
            }
        }
        uint32_t dt = millis() - t0;
        if (dt > g_max_write_ms) {
            g_max_write_ms = dt;
        }
        if (dt >= FULLMUTE_STALL_MS) {
            ++g_write_stalls;
            strncpy(g_stuck_channel, msg.channel->name(), sizeof(g_stuck_channel) - 1);
            g_stuck_channel[sizeof(g_stuck_channel) - 1] = '\0';
        }
        g_last_deliver_ms = millis();
        // Release the reference taken in enqueue_message AFTER the last use of
        // msg.channel above. While this is nonzero the kill-drain defers
        // freeing the channel, so a delivery in progress keeps the channel
        // alive for its whole duration.
        msg.channel->pendingOutDec();
    } else if (msg.isString) {
        delete static_cast<std::string*>(msg.line);
    }
}

// "ok" and "error:N" are the gcode-protocol acknowledgements a sender blocks on
// before sending the next line; everything else (status reports, [MSG:...]
// logs) is informational and may be dropped under back-pressure.
static inline bool is_ack_line(const char* s) {
    return s && ((s[0] == 'o' && s[1] == 'k' && s[2] == '\0') || strncmp(s, "error:", 6) == 0);
}

// Enqueue a message for the output task with a BOUNDED wait and a drop policy.
// The historical code spun forever in xQueueSend when the 10-deep queue was
// full, so a single blocked/slow channel write back-pressured and wedged every
// task that logged or acked -- including the protocol task . Now no
// caller ever blocks indefinitely:
//   - The output task is the SOLE drainer; it must never wait on its own
//     queue, because the space it would wait for can only be freed by itself.
//     A message it generates while delivering another (e.g. a log emitted
//     from a channel's parse path) is enqueued with zero wait and delivered
//     on a later iteration of its top-level loop; it is dropped only when
//     the queue is already full.
//   - Acks get a short bounded wait, then drop; informational lines drop
//     immediately when the queue is full.
// The FreeRTOS side of OutputQueue::enqueue (OutputQueueRules.h, where the
// wait and drop policy lives and is host-tested).
struct RtosOutputPort {
    bool send(const LogMessage& msg, uint32_t waitMs) {
        const BaseType_t sent = xQueueSend(message_queue, &msg, pdMS_TO_TICKS(waitMs));
        return sent == pdTRUE;
    }
    void discard(LogMessage& msg) {
        if (msg.channel) {
            msg.channel->pendingOutDec();
        }
        if (msg.isString) {
            delete static_cast<std::string*>(msg.line);
        }
    }
};

// `hold` is the addressed channel's reply hold (Channel::replyHold()), which
// keeps a host-parsed reply from dropping (OutputQueueRules.h enqueueLine), or
// nullptr when the caller set the droppability explicitly.
static bool enqueue_message(LogMessage& msg, bool droppable, OutputQueue::ReplyHold* hold) {
    // Count this queued reference to the channel up front; deliver_message
    // releases it after delivery, and the drop path (discard) releases it too.
    // The kill-drain in AllChannels::pollLine() will not free the channel
    // while the count is nonzero.
    if (msg.channel) {
        msg.channel->pendingOutInc();
    }
    // Never block the sole drainer, even for an ack.
    const TaskHandle_t self      = xTaskGetCurrentTaskHandle();
    const bool         onDrainer = outputTask && self == outputTask;
    RtosOutputPort     port;
    return OutputQueue::enqueueLine(port, msg, droppable, hold, self, onDrainer, messages_dropped);
}

const void* reply_hold_owner() {
    const State st          = sys.state;
    const bool  idleOrAlarm = st == State::Idle || st == State::Alarm || st == State::ConfigAlarm;
    return OutputQueue::replyHoldOwner(idleOrAlarm, xTaskGetCurrentTaskHandle());
}

void drain_messages() {
    //  FIX 1 — drain-side bound, the analog of the / enqueue bound.
    // The producer side can no longer block indefinitely; this drain wait could,
    // and it runs on the CORE-1 main loop (ProcessSettings.cpp callers). If the
    // sole core-0 drainer is wedged or a channel write is parking, this spin would
    // never return and would freeze core 1 too (ack path goes silent) — exactly the
    // cascade that turns a stalled channel into a full-device mute. Give the drainer
    // a generous window to empty normally, then proceed regardless so core 1 can
    // never be held hostage by the output path. Hitting the deadline is itself a
    // strong signal the drainer is stuck.
    const uint32_t deadline = millis() + 2000;
    while (uxQueueMessagesWaiting(message_queue)) {
        if ((int32_t)(deadline - millis()) <= 0) {
            log_warn("drain_messages: deadline hit, " << uxQueueMessagesWaiting(message_queue)
                     << " msgs undrained (output drainer stalled?) stuck=" << g_stuck_channel);
            break;
        }
        vTaskDelay(1);  // Let the output task finish sending data
    }
}

// This overload is used primarily with fixed string
// values.  It sends a pointer to the string whose
// memory does not need to be reclaimed later.
// This is the most efficient form, but it only works
// with fixed messages.
void send_line(Channel& channel, const char* line) {
    if (outputTask) {
        LogMessage msg { &channel, (void*)line, false };
        enqueue_message(msg, !is_ack_line(line), &channel.replyHold());
    } else {
        channel.println(line);
    }
}

// This overload is used primarily with log_*() where
// a std::string is dynamically allocated with "new",
// and then extended to construct the message.  Its
// pointer is sent to the output task, which sends
// the message to the output channel and then "delete"s
// the pointer to reclaim the memory.
// This form has intermediate efficiency, as the string
// is allocated once and freed once.
void send_line(Channel& channel, const std::string* line) {
    if (outputTask) {
        LogMessage msg { &channel, (void*)line, true };
        enqueue_message(msg, !is_ack_line(line->c_str()), &channel.replyHold());
    } else {
        channel.println(line->c_str());
        delete line;
    }
}

// This overload is used for many miscellaneous messages
// where the std::string is allocated in a code block and
// then extended with various information.  This send_line()
// copies that string to a newly allocated one and sends that
// via the std::string* version of send_line().  The original
// string is freed by the caller sometime after send_line()
// returns, while the new string is freed by the output task
// after the message is forwared to the output channel.
// This is the least efficient form, requiring two strings
// to be allocated and freed, with an intermediate copy.
// It is used only rarely.
void send_line(Channel& channel, const std::string& line) {
    if (outputTask) {
        send_line(channel, new std::string(line));
    } else {
        channel.println(line.c_str());
    }
}

//  Explicit-droppability variants of the three send_line() overloads
// above. Identical bodies except they pass the caller's `droppable` straight to
// enqueue_message() instead of computing !is_ack_line(). See Protocol.h for the
// best-effort (NOT guaranteed) delivery contract.
void send_line(Channel& channel, const char* line, bool droppable) {
    if (outputTask) {
        LogMessage msg { &channel, (void*)line, false };
        enqueue_message(msg, droppable, nullptr);
    } else {
        channel.println(line);
    }
}
void send_line(Channel& channel, const std::string* line, bool droppable) {
    if (outputTask) {
        LogMessage msg { &channel, (void*)line, true };
        enqueue_message(msg, droppable, nullptr);
    } else {
        channel.println(line->c_str());
        delete line;
    }
}
void send_line(Channel& channel, const std::string& line, bool droppable) {
    if (outputTask) {
        send_line(channel, new std::string(line), droppable);
    } else {
        channel.println(line.c_str());
    }
}

//  Idle-gated, state-change-only status heartbeat (backstop). Runs ONLY
// from output_loop (core 0) when the message queue is empty, so it can never
// delay motion or other messages. It self-heals a silently-dropped Part-1 edge:
// Part-1 transition emits do NOT touch g_last_emitted_token — ONLY this backstop
// updates it — so after a dropped Part-1 edge the cached token still differs and
// the next idle pass re-emits. report_realtime_status is void and drops are
// silent (enqueue wait=0), which is exactly why Part-1 cannot own this cache.
// NOTE: this heals only the CURRENT state, never a transient sub-250ms flap
// (A->B->A): Part-1 emits each edge directly, and a flap that returns to the
// cached token needs no re-emit — so an unhealed intermediate edge is expected,
// not a missed-edge bug.
static const char* g_last_emitted_token     = nullptr;
static uint32_t    g_last_state_heartbeat_ms = 0;
static constexpr uint32_t STATE_HEARTBEAT_MS = 250;  // mirrors host idle $RI=250

static void maybe_emit_state_heartbeat() {
    const char* tok = state_name();  // stable string literal per state+substate
    if (g_last_emitted_token != nullptr && strcmp(tok, g_last_emitted_token) == 0) {
        return;  // token unchanged since our last emit — nothing to self-heal
    }
    // Jog is invisible to the backstop: entering Jog emits nothing, and leaving
    // it emits only if the new state differs from the last state actually
    // reported, so an alarm raised during a jog still reports. Jog reports are
    // withheld because their volume disturbs the OLED during encoder jogging.
    static bool inJog = false;
    if (sys.state == State::Jog) {
        inJog = true;
        return;
    }
    if (inJog) {
        inJog = false;
        if (g_last_emitted_token != nullptr && strcmp(tok, g_last_emitted_token) == 0) {
            return;
        }
    }
    uint32_t now = millis();
    if (now - g_last_state_heartbeat_ms < STATE_HEARTBEAT_MS) {
        return;  // rate-limit to at most one backstop emit per interval
    }
    report_realtime_status(allChannels);  // best-effort, droppable (enqueue wait=0)
    g_last_emitted_token      = tok;
    g_last_state_heartbeat_ms = now;
}

//  Hold-state pause-instruction re-emit backstop — the real robustness
// mechanism (delivery is best-effort, not guaranteed; §4.2). While the machine is
// paused (State::Hold) with a cached instruction, periodically re-emit
// [MSG:INSTR:<text>] on the status-heartbeat cadence. This self-heals a SET
// dropped at the pause edge (WiFi TxRing<512> overflow) or a mid-pause (re)connect
// on an open link where the host holds $Report/Interval=0 and never polls `?`.
// reemit_pause_instruction() self-gates on a non-empty cache and Studio's setter
// is idempotent, so redundant re-emits are harmless. Runs ONLY from output_loop's
// queue-empty branch, like the state heartbeat, so it never delays motion/output
// (enqueue wait=0 here — fine for a repeating backstop).
static uint32_t g_last_instr_heartbeat_ms = 0;
static void maybe_reemit_pause_instruction() {
    if (sys.state != State::Hold) {
        return;
    }
    uint32_t now = millis();
    if (now - g_last_instr_heartbeat_ms < STATE_HEARTBEAT_MS) {
        return;  // rate-limit to the status-heartbeat cadence
    }
    g_last_instr_heartbeat_ms = now;
    reemit_pause_instruction();  // self-gated on a non-empty cache
}

void output_loop(void* unused) {
#ifdef DEBUG_MEMORY_WATERMARKS
    uint32_t start_time = millis();
#endif
    while (true) {
        ++g_output_hb;  //  drainer liveness: frozen here == output task wedged
        LogMessage message;
        if (xQueueReceive(message_queue, &message, 0)) {
            deliver_message(message);
        } else {
            //  Queue empty == drainer idle: safe, motion-free moment to
            // opportunistically self-heal a missed state edge.
            maybe_emit_state_heartbeat();
            maybe_reemit_pause_instruction();  //  Hold-state instruction backstop
        }
        // ( Stage 2) The network TX-ring drain MOVED to the wifi_task — output_loop
        // does ZERO socket I/O now (deliver_message -> AllChannels::write -> WS/telnet
        // write() is a non-blocking ring push). So output_loop can never `ost=B` on a
        // socket. The wifi_task drains the rings (and may block there, harmlessly).
        vTaskDelay(0);
#ifdef DEBUG_MEMORY_WATERMARKS
        if (millis() - start_time >= DEBUG_MEMORY_WM_TIME_MS) {
            log_warn("output_loop watermark -> " << uxTaskGetStackHighWaterMark(NULL));
            start_time = millis();
        }
#endif
    }
}

// ( Stage 2) THE DECOUPLE. The dedicated low-priority core-0 WiFi task runs every
// blocking-capable network op off the real-time tasks:
//   - wifi_config.handle()  = WS server loop()/RX, HTTP handleClient/file-serve,
//     telnet accept/disconnect, rss, captive-portal DNS, periodic reconnect.
//   - drainTxRings()        = the actual sendBIN / WiFiClient::write socket sends.
// A ~10 s socket block HERE is harmless: the poller (input+OLED) and output_loop (USB
// delivery) touch only in-memory queues, and at equal priority (P-B) a blocked wifi_task
// yields -> poller/output/motion run full-speed. The wifi_task is the ONLY task allowed
// to BLOCK on a socket. It also OWNS the WiFi-service lifecycle (lifecycleService()).
// Core-0 Task-WDT is disabled, so this loop must always yield: it does (socket waits +
// the unconditional vTaskDelay at the bottom).
void wifi_task(void* unused) {
#ifdef DEBUG_MEMORY_WATERMARKS
    uint32_t start_time = millis();
#endif
    for (;;) {
        ++g_wifi_hb;  //  liveness: frozen here == wifi_task wedged; advancing == not starved
        // Execute any deferred WiFi-off at a SAFE point (NOT inside handle()), so a
        // server delete never races a webServer.handle()/handleClient on this task.
        WebUI::wifi_config.lifecycleService();
        if (WebUI::wifi_config.isOn()) {
#ifdef ENABLE_WIFI
            // Pairing (spec 4.7): an onAuthChange listener only raised a flag;
            // the sockets it revokes are closed here, on the task that owns
            // them, before this pass serves any socket.
            //
            // The sweep allocates (the socket list, the mDNS TXT records). At
            // the heap floor a bad_alloc must not escape and abort wifi_task:
            // nothing reboots as a fix. The flag is raised again so the next
            // pass retries; logged once per failing streak. Input from the
            // sockets it would close is already stopped (WSChannel::pollLine).
            static bool s_authSweepFailed = false;
            try {
                WebUI::WSChannels::serviceAuthChange();
                WebUI::ApiV2::servicePairTxt();
                s_authSweepFailed = false;
            } catch (std::bad_alloc&) {
                WebUI::WSChannels::noteAuthChange();
                if (!s_authSweepFailed) {
                    s_authSweepFailed = true;
                    try {
                        log_warn("Pairing: low memory, closing revoked sockets is retried");
                    } catch (...) {}
                }
            }
#endif
            WebUI::wifi_config.handle();
            // Drain the per-channel TX rings (lifted verbatim from Stage-1 output_loop;
            // dirty-gated so an idle pass is one atomic load). The socket sends here may
            // block — harmless on this task.
            if (g_net_tx_dirty.exchange(false, std::memory_order_acq_rel)) {
                if (allChannels.drainTxRings()) {
                    g_net_tx_dirty.store(true, std::memory_order_release);
                }
            }
        }
        vTaskDelay(1);  // always yield; bounds WS/HTTP service latency (WiFi is lowest tier)
#ifdef DEBUG_MEMORY_WATERMARKS
        if (millis() - start_time >= DEBUG_MEMORY_WM_TIME_MS) {
            log_warn("wifi_task watermark -> " << uxTaskGetStackHighWaterMark(NULL));
            start_time = millis();
        }
#endif
    }
}

// ( SF-3) Atomic: shared across the core-0 polling task (sets it) and the
// core-1 main loop (uses then clears it). The kill-drain in Serial.cpp pollLine()
// must NOT free a channel while it is the active one, else core-1's deref of a
// freed channel crashes (LoadProhibited at protocol_main_loop / ->ack()).
std::atomic<Channel*> activeChannel { nullptr };  // Channel associated with the input line

TaskHandle_t pollingTask = nullptr;

char activeLine[Channel::maxLine];

std::atomic<bool> pollingPaused { false };
std::atomic<bool> pollingParked { false };

void polling_loop(void* unused) {
#ifdef DEBUG_MEMORY_WATERMARKS
    uint32_t start_time = millis();
#endif
    // Poll the input sources waiting for a complete line to arrive
    for (; true; /*feedLoopWDT(), */ vTaskDelay(0)) {
        ++g_poll_hb;  //  poller liveness: frozen here == polling task wedged

        // Polling is paused when xmodem is using a channel for binary upload.
        // Acknowledge first (XmodemPause waits for it): from here until polling
        // resumes, this task reads no channel input.
        if (pollingPaused) {  // atomic load
            pollingParked.store(true);
            // Keep display alive during xmodem transfers.
            // INVARIANT ( F2): the poller is the only task that flushes
            // the OLED or draws the busy overlay, paused or not; the protocol
            // loop does neither.
            if (config->_oled) {
                g_poll_phase = 11;  //  paused: updateBusyScreen
                config->_oled->updateBusyScreen();
                g_poll_phase = 12;  //  paused: processDisplayRefresh (OLED I2C)
                config->_oled->processDisplayRefresh();
            }
            g_poll_phase = 13;      //  paused: vTaskDelay
            vTaskDelay(100);
            continue;
        }

        // Spec 6.2, Task 22 fix round 1: a blind period XModem handed off
        // ends here, on the first unpaused pass: the pins are polled once, so
        // a card-detect edge missed while paused is handled on this task (the
        // only one that handles them, as on main), and only then does
        // detect_blind drop and the generation bump.
        MediaGen::consumePendingBlindExits([] { poll_gpios(); });

        // Read ultrasonic sensor
        // protocol_read_ultrasonic(); // DISABLED 2025-08-29 --WHO.

        // Busy overlay, then display refresh if needed.  F2: this task
        // is the only OLED flusher (outside boot and the reboot paths;
        // tests/OledOwnershipTest.cpp pins every flush site) and it draws the
        // overlay, so the overlay's draw and the flush never race each other.
        // Other tasks draw without I2C: the output task the job screen (the
        // OLED channel's status reports), core 1 through refresh_display.
        // processDisplayRefresh() sends at most one bounded page per pass
        // ( D), so the job screen and its 1 Hz timer keep updating during
        // motion without a long I2C hold.
        if (config->_oled) {
            g_poll_phase = 14;      //  updateBusyScreen / cleanupAfterBusy (draw only, no I2C)
            config->_oled->updateBusyScreen();
            if (!config->_oled->isBusy()) {
                config->_oled->cleanupAfterBusy();
            }
            g_poll_phase = 2;       //  processDisplayRefresh (OLED I2C)
            config->_oled->processDisplayRefresh();
        }

        if (activeChannel.load()) {
            // Poll for realtime characters when waiting for the primary loop
            // (in another thread) to pick up the line.
            g_poll_phase = 3;       //  pollChannels() realtime-only (line held)
            pollChannels();
            // While a file job holds activeChannel, pollChannels(null) is throttled (Serial.cpp
            // counter) and skips allChannels.pollLine, so the OLED channel's OWN 250 ms autoReport
            // -- which carries the SD: progress that drives the plot/progress screen -- never fires.
            // The screen then freezes for the whole job and only recovers when external channel
            // input forces a non-throttled poll. Fire the OLED's autoReport directly here; it
            // self-limits to its 250 ms report interval (~4 emits/sec) and touches neither motion
            // (core 1) nor the wifi_task/TX-ring path.
            if (config->_oled) {
                config->_oled->autoReport();
            }
            continue;
        }

        // Polling without an argument both checks for realtime characters and
        // returns a line-oriented command if one is ready.
        g_poll_phase = 4;           //  pollChannels(activeLine) — input read
        Channel* lineChannel = pollChannels(activeLine);
        if (lineChannel) {
            // The line's own refusal travels with it (L1): taken now, before the
            // line is published, not by the protocol task after a flushRx.
            activeLineOverflow.store(lineChannel->takeLineOverflow());
        }
        activeChannel.store(lineChannel);
        g_poll_phase = 0;           //  idle top of loop
#ifdef DEBUG_MEMORY_WATERMARKS
        if (millis() - start_time >= DEBUG_MEMORY_WM_TIME_MS) {
            log_warn("polling_loop watermark -> " << uxTaskGetStackHighWaterMark(NULL));
            start_time = millis();
        }
#endif
    }
}

// #define CORE0_WDT
#ifdef CORE0_WDT

// Shared variable to indicate task status
volatile uint32_t core0_task_heartbeat = 0; // Increment this every second from the main task.

void core1_watchdog_task(void* pvParameters) {
    uint32_t last_heartbeat = core0_task_heartbeat;
    const TickType_t xDelay = pdMS_TO_TICKS(5000);

    for (;;) {
        vTaskDelay(xDelay);

        if (core0_task_heartbeat == last_heartbeat) {
            // No heartbeat update, task on core 0 might be stuck
            // ESP_LOGE(TAG, "Core 0 task unresponsive! Taking corrective action.");
            // Take corrective action, e.g., reset the system
            // esp_restart();
            // config->_oled->refresh_display();
            log_warn("Timeout detected in core1_watchdog_task")
            // if(config->_control->enter_locked()){
            //     log_warn("    Enter Locked in Timeout");
            // } else {
            //     log_warn("    Enter Unlocked in Timeout");
            // }
        } else {
            // Heartbeat updated, task is alive
            last_heartbeat = core0_task_heartbeat;
            log_debug("Core1 Watchdog, from core: " << xPortGetCoreID());
            log_debug("\t" << config->_oled->_state);
        }
    }
}

void do_heartbeat() {
    static int64_t last_heartbeat = 0;
    int64_t heartbeat_difference;
    int64_t current_time = esp_timer_get_time();
    static int hb_10ms_timer = 0;
    static int hb_100ms_timer = 0;
    static int hb_1sec_timer = 0;
    static int64_t n_heartbeats = 0;
    

    if (last_heartbeat == 0) {
        last_heartbeat = current_time;
        return; // Skip processing on the first call
    }

    heartbeat_difference = current_time - last_heartbeat;
    
    // Process elapsed time in increments of 10ms (10,000 microseconds)
    while (heartbeat_difference >= 10000) { // 10ms intervals
        heartbeat_difference -= 10000;
        last_heartbeat += 10000;
        hb_10ms_timer++;

        // Every 100ms
        if (hb_10ms_timer >= 10) {
            hb_10ms_timer = 0;
            hb_100ms_timer++;

            // Every 1 second
            if (hb_100ms_timer >= 10) {
                hb_100ms_timer = 0;
                hb_1sec_timer++;
                core0_task_heartbeat++; // Increment for core1 WDT
                // config->_oled->refresh_display(); // Force screen refresh every second?

                // Every 10 seconds
                if (hb_1sec_timer >= 10) {
                    hb_1sec_timer = 0;
                    n_heartbeats++;

                    // Trigger heartbeat action here
                    log_debug("Heartbeat from core " << xPortGetCoreID() << ": " << std::to_string(n_heartbeats));
                }
            }
        }
    }
}
#endif

void with_poller_suspended(const std::function<void()>& fn) {
    std::recursive_mutex&  arena = config->_oled->_menu->sd_table().mutex();
    // A null handle would suspend the calling task itself while it holds the arena lock.
    Pairing::ScopedSuspend guard(
        arena,
        [] {
            if (pollingTask) {
                vTaskSuspend(pollingTask);
            }
        },
        [] {
            if (pollingTask) {
                vTaskResume(pollingTask);
            }
        });
    fn();
}

void stop_polling() {
    if (pollingTask) {
        // The suspension outlives this call (start_polling resumes it), so no
        // ScopedSuspend; but the arena lock is still held across the
        // suspension, so the poller is not left suspended holding it while
        // the reset path runs.
        if (config && config->_oled && config->_oled->_menu) {
            std::lock_guard<std::recursive_mutex> arena(config->_oled->_menu->sd_table().mutex());
            vTaskSuspend(pollingTask);
        } else {
            vTaskSuspend(pollingTask);
        }
    }
}

// Use this to spinup various support tasks.
// For example, polling, logging and WDT monitoring
#ifdef DEBUG_HEAP_INSTRUMENTATION
//  Liveness heartbeat INDEPENDENT of the comms loop. Runs at HIGH priority on
// core 1 so it preempts a wedged core-0 comms task AND a wedged core-1 main loop, and
// writes a snapshot DIRECT to USB-CDC (bypassing the message_queue / output_loop). On
// a bench repro this is the discriminator: if these [HB] lines keep arriving while
// out=/poll= are frozen, the CPU is alive and a core-0 comms task is wedged; if they
// stop too, the CPU hung or the USB-Serial-JTAG peripheral dropped. DIAGNOSTIC ONLY —
// compiled out of production; it streams to USB once per second.
// ( round 2) one-char FreeRTOS task state, for the [HB]/[FROZEN] probes.
static char rtos_state_ch(eTaskState s) {
    switch (s) {
        case eRunning:   return 'R';  // on-CPU now
        case eReady:     return 'r';  // runnable, not scheduled
        case eBlocked:   return 'B';  // parked on a lock/queue/sem/recv  <-- key signal
        case eSuspended: return 'S';
        case eDeleted:   return 'D';
        default:         return '?';
    }
}

// ( round 2) When the poller is frozen, dump the state of the suspect tasks
// DIRECT to USB. This is the decisive probe the fresh-eyes review asked for: it
// shows whether pollingTask is BLOCKED (on the lwIP/TCPIP core mutex or a socket
// recv — the HTTP/WiFi-servicing hypothesis) vs RUNNING (a spin), AND whether
// tcpip_thread / the wifi tasks (the candidate lock holders) are themselves wedged.
// uxTaskGetSystemState is not linkable here (configUSE_TRACE_FACILITY off), so we
// look tasks up by name with xTaskGetHandle + eTaskGetState.
static void dump_one_task(const char* label, TaskHandle_t h) {
    char line[64];
    int  m = h ? snprintf(line, sizeof(line), "[TASK] %-14s st=%c\r\n", label, rtos_state_ch(eTaskGetState(h)))
               : snprintf(line, sizeof(line), "[TASK] %-14s (not found)\r\n", label);
    if (m > 0) {
        Serial.write((const uint8_t*)line, (size_t)m);
    }
}
static void dump_task_table_direct() {
    dump_one_task("poller", pollingTask);
    dump_one_task("output", outputTask);
    dump_one_task("tcpip_thread", xTaskGetHandle("tcpip_thread"));
    dump_one_task("wifi", xTaskGetHandle("wifi"));  // ESP-IDF WiFi driver task
    dump_one_task("fnc_wifi", wifiTask);            // ( Stage 2) our decouple task (unique name)
    dump_one_task("sys_evt", xTaskGetHandle("sys_evt"));
    dump_one_task("loopTask", xTaskGetHandle("loopTask"));
    dump_one_task("ipc0", xTaskGetHandle("ipc0"));
    dump_one_task("ipc1", xTaskGetHandle("ipc1"));
}

static void liveness_hb_task(void* unused) {
    uint32_t seq        = 0;
    uint32_t last_poll  = 0;
    int      frozen_for = 0;  // consecutive ~1s beats with g_poll_hb unchanged
    for (;;) {
        uint32_t now = millis();
        // poll-freeze edge detection
        if (g_poll_hb == last_poll) {
            ++frozen_for;
        } else {
            frozen_for = 0;
        }
        last_poll = g_poll_hb;

        eTaskState        pst = pollingTask ? eTaskGetState(pollingTask) : eDeleted;
        eTaskState        ost = outputTask ? eTaskGetState(outputTask) : eDeleted;
        multi_heap_info_t hi;
        heap_caps_get_info(&hi, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);

        eTaskState wst = wifiTask ? eTaskGetState(wifiTask) : eDeleted;
        char buf[384];  // ( review F6) headroom so max-width %u counters never truncate trailing fields
        int  n = snprintf(buf, sizeof(buf),
                          "[HB] seq=%u out=%u poll=%u wifi=%u wst=%c pphase=%u pchan=%s svc=%u onw=%u pst=%c ost=%c dlv_age=%d maxwr=%u "
                          "stalls=%u stuck=%s bcast=%s/%u heap=%u maxalloc=%u fblk=%u usb_drops=%u usb_age=%d txdrop=%u\r\n",
                          (unsigned)++seq, (unsigned)g_output_hb, (unsigned)g_poll_hb, (unsigned)g_wifi_hb,
                          rtos_state_ch(wst), (unsigned)g_poll_phase,
                          g_poll_chan, (unsigned)g_wifi_svc, (unsigned)g_out_netwrite,
                          rtos_state_ch(pst), rtos_state_ch(ost), (int)(now - g_last_deliver_ms),
                          (unsigned)g_max_write_ms, (unsigned)g_write_stalls, g_stuck_channel, g_bcast_slow_leaf,
                          (unsigned)g_bcast_slow_ms, (unsigned)hi.total_free_bytes,
                          (unsigned)hi.largest_free_block, (unsigned)hi.free_blocks, (unsigned)g_usb_tx_drops,
                          (int)(now - g_usb_last_tx_ms), (unsigned)g_net_tx_dropped.load(std::memory_order_relaxed));
        if (n > 0) {
            size_t wlen = ((size_t)n < sizeof(buf)) ? (size_t)n : sizeof(buf) - 1;  // clamp: snprintf returns would-be len
            Serial.write((const uint8_t*)buf, wlen);  // direct: bypasses output_loop
        }
        // Dump the full task table ONCE at the freeze edge (~2s frozen), to name
        // the wedged task / lock holder without spamming.
        if (frozen_for == 2) {
            const char* m = "[FROZEN] poller stalled >=2s -- task table:\r\n";
            Serial.write((const uint8_t*)m, strlen(m));
            dump_task_table_direct();
        }
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
}
#endif

void start_polling() {
    if (pollingTask) {
        vTaskResume(pollingTask);
    } else {
        // log_debug("Start Polling Task");
        xTaskCreatePinnedToCore(polling_loop,      // task
                                "poller",          // name for task
                                6144,              // size of task stack
                                0,                 // parameters
                                1,                 // priority
                                &pollingTask,      // task handle
                                SUPPORT_TASK_CORE  // core
        );
        xTaskCreatePinnedToCore(output_loop,  // task
                                "output",     // name for task
                                4096,
                                // 16000,              // size of task stack
                                0,                 // parameters
                                1,                 // priority
                                &outputTask,       // task handle
                                SUPPORT_TASK_CORE  // core
        );
        // ( Stage 2) The decouple task. PRIORITY 1 — SAME as poller/output (P-B):
        // poller/output idle via vTaskDelay(0) busy-spins, so a strictly-lower-prio
        // wifi_task would be STARVED (vTaskDelay(0) never yields down a priority) =
        // functional WiFi mute. Equal prio + time-slicing round-robins CPU here; a
        // blocked wifi socket op yields, so the real-time tasks run full-speed. Core 0
        // (network locality; motion is isolated on core 1). Created AFTER the poller/
        // output and AFTER boot wifi_config.begin() (Main.cpp) so the servers exist.
        // Stack 6144 = the proven shared-poller depth for the same handle() path.
        BaseType_t wifiCreated = xTaskCreatePinnedToCore(wifi_task,         // task
                                                         "fnc_wifi",        // name (NOT "wifi" — collides with the ESP-IDF driver task)
                                                         6144,              // stack
                                                         0,                 // parameters
                                                         1,                 // priority (P-B: == poller/output)
                                                         &wifiTask,         // task handle (::wifiTask)
                                                         SUPPORT_TASK_CORE  // core 0
        );
        // ( Stage 2b, review F5) If the wifi_task can't be created (OOM at boot),
        // wifiTask stays null -> WiFi services never run (no decouple task) and a runtime
        // WiFi-off would take requestEnd()'s direct-end() branch on core-1. That direct
        // end() is bounded-safe (no wifi_task == no task blocking a socket), but log it so
        // a boot-time failure is visible rather than silent.
        if (wifiCreated != pdPASS) {
            wifiTask = nullptr;
            log_error("wifi_task create FAILED (low heap?) — WiFi services will not run");
        }
#ifdef DEBUG_HEAP_INSTRUMENTATION
        //  high-prio liveness heartbeat on core 1 (opposite the core-0 comms
        // tasks) so it survives a core-0 wedge; diagnostic-only.
        xTaskCreatePinnedToCore(liveness_hb_task, "hb", 3072, nullptr, 5, nullptr, 1 /* core 1 */);
#endif
#ifdef CORE0_WDT
        xTaskCreatePinnedToCore(core1_watchdog_task,    // Task
                                "WatchdogTask",         // Name
                                2048,                   // Stack Size
                                NULL,                   // Parameters
                                1,                      // Priority
                                nullptr,                // Task Handle (nullptr)
                                SUPPORT_TASK_CORE     // Which core to run on
        );
#endif
    }
}

// True when a startup line is configured, so a machine with none never takes a Startup claim.
static bool has_startup_lines() {
    for (int i = 0; i < config->_macros->n_startup_lines; i++) {
        if (config->_macros->startup_line(i).length()) {
            return true;
        }
    }
    return false;
}

// Frees the operation slot once its claim is done and the machine is quiet (spec 2.3). A free
// that installs the deferred Startup claim runs the startup lines under it here.
//
// The rollback (spec 9.4): a job that ended before its first line, whose start removed the file's
// completion mark, gets the mark back before its slot is freed. `allowRollback` is false only at
// loop entry (ruling 3): the poller may still be suspended holding MediaLock there (stop_polling),
// so no put-back may run; releaseSlotCandidate answers Held while a rollback is pending, so such a
// slot is not freed there either, and the first in-loop pass rolls it back.
static void protocol_release_slot(bool allowRollback) {
    JobRec::Machine& m = JobRec::instance();
    // F3: the candidate first (its owner already done), then the sample, then the revalidating
    // free. An owner on another task posts its event before it sets done, so a done set after
    // the candidate waits for the next pass's sample instead of riding this one.
    const JobRec::SlotCandidate c = m.slotReleaseCandidate();
    if (c.id == 0) {
        return;
    }
    JobRec::SlotQuiet q {
        plan_get_current_block() == nullptr,
        event_queue == nullptr || uxQueueMessagesWaiting(event_queue) == 0,
        sys.state,
    };
    if (allowRollback && m.rollbackPending(c)) {
        // Taken only on a quiet sample, and revalidated against the candidate under the record
        // lock (takeRollback), once. The put-back renames under MediaLock (never inside a poller
        // suspension: this is the loop body), only on the card the start stripped it on. Then this
        // pass returns: the rename takes milliseconds, so the slot is freed on the next pass with
        // a fresh quiet sample (finding 3b), never on this one's.
        StartPrep::Work& w = StartFw::loopWork();  // the protocol-task scratch, never a local on its stack
        if (q.plannerEmpty && q.eventsEmpty && JobRec::slotStateQuiet(q.state) && m.takeRollback(c, w.spec)) {
            StartFw::PortCtx ctx;  // before the lock (taken inside putBack): any SD reference outlives it
            StartPrep::Ports p = StartFw::ports();
            p.ctx              = &ctx;
            if (!StartPrep::putBack(w, MediaLock::mutex(), p)) {
                StartFw::logPutBackFailed(w.spec);  // ruling 2: a card change or an existing marked sibling
            }
        }
        return;
    }
    uint32_t startupId = 0;
    if (m.releaseSlotCandidate(c, q, startupId) == JobRec::SlotRelease::FreedForStartup) {
        JobRec::SlotClaim startup = JobRec::SlotClaim::adopt(m, startupId);
        settings_execute_startup();
    }
}

// The finish (spec 9.5, 2.3, K6): a file job whose end of file was latched ends once the
// machine has run out its moves (Idle, drained), or in a quiet Alarm (K6, ruling 6). Runs
// immediately before each in-loop protocol_release_slot(true), never at loop entry, so the job's
// slot is still held while its ✓ is written, and never inside a poller suspension (spec 9.6).
// takeFinish copies the job's end out of the record's critical section; the ✓ rename then runs
// under the media lock on the card the job started on (StartFw::mark, Codex C5). At the finish
// only, an older ✓ copy of the file is replaced by the newly plotted one (ruling 8). A mark lost
// to a card change is not retried (ruling 4). The release in the same pass frees the slot on its
// own fresh sample.
static void protocol_finish_job() {
    // A reset (Ctrl-X: mc_reset sets rtReset from a drained event) or an alarm raised but not yet
    // serviced is handled first, on the next pass (codex-verify #2): the finish never decides
    // ahead of it. rtAlarm is cleared only after sys.state is Alarm.
    if (rtReset || rtAlarm != ExecAlarm::None) {
        return;
    }
    if (!JobRec::slotStateQuiet(sys.state) || plan_get_current_block() != nullptr) {
        return;
    }
    static JobRec::FinishTicket s_finish;  // about 285 bytes: never a local on the protocol task's stack
    JobRec::SlotQuiet           q {
        plan_get_current_block() == nullptr,
        event_queue == nullptr || uxQueueMessagesWaiting(event_queue) == 0,
        sys.state,
    };
    switch (JobRec::instance().takeFinish(q, CompletionMark::completion_marking_enabled(), s_finish)) {
        case JobRec::FinishTake::Finished:
            break;
        case JobRec::FinishTake::AlarmEnded:
            if (s_finish.spec.path[0] != '\0') {
                log_info("File job ended in alarm: " << launch_shown(s_finish.spec));
            } else {
                log_info("File job ended in alarm");  // no launch of its own: no name
            }
            return;
        case JobRec::FinishTake::None:
            return;
    }
    if (!s_finish.mark) {
        return;
    }
    StartPrep::Work& w = StartFw::loopWork();  // the one protocol-task scratch, never a local on its stack
    w.spec             = s_finish.spec;
    const StartPrep::MarkStep step = StartFw::mark(w, MarkKind::Done, StartPrep::Overwrite::SupersededDone);
    if (step == StartPrep::MarkStep::Renamed || step == StartPrep::MarkStep::Replaced) {
        // The name the mark produced, canonical ("/sd/✓a.nc"); Menu logs it SD-relative.
        if (config->_oled && config->_oled->_menu) {
            config->_oled->_menu->set_completed_file(w.other);
        }
    }
    if (step != StartPrep::MarkStep::Renamed) {
        StartFw::logMarkStep(w.spec, w.other, step);
    }
}

static void check_startup_state() {
#ifdef ENABLE_WIFI
    // ( HC-28) A cancel from a settled unsynchronised hold raises no alarm,
    // so nothing else turns auto-reconnect back on after motion turned it off.
    // Restore it only if motion turned it off: when it was already off (WiFi
    // off, or a failed STA join at boot) it must stay off, because the
    // library's event-driven reconnect (WiFiGeneric.cpp STA_DISCONNECTED) does
    // not check the WiFi mode and would restart STA. Plain flag set, no driver
    // call; the wifi_task's periodic retry (STA mode only) does the reconnect.
    if (wifi_reconnect_record.take_restore()) {
        WiFi.setAutoReconnect(true);
    }
#endif
    // Check for and report alarm state after a reset, error, or an initial power up.
    // NOTE: Sleep mode disables the stepper drivers and position can't be guaranteed.
    // Re-initialize the sleep state as an ALARM mode to ensure user homes or acknowledges.
    if (sys.state == State::ConfigAlarm) {
        report_error_message(Message::ConfigAlarmLock);
        // Add popup for recovery
        if (config && config->_oled) {
            if (localfs_damaged) {
                // : the local filesystem was left intact, not formatted.
                config->_oled->popup_msg("Local storage damaged.\nSettings kept.\nSee the serial log.", 0);
            } else {
                config->_oled->popup_msg(
                    "Config file error.\nPress button to load recovery config and restart.",
                    0
                );
            }
        }
    } else {
        // Perform some machine checks to make sure everything is good to go.
        if (config->_start->_checkLimits && config->_axes->hasHardLimits()) {
            if (limits_get_state()) {
                sys.state = State::Alarm;  // Ensure alarm state is active.
                report_error_message(Message::CheckLimits);
            }
        }
        if (config->_control->startup_check()) {
            rtAlarm = ExecAlarm::ControlPin;
        } else if (sys.state == State::Alarm || sys.state == State::Sleep) {
            report_feedback_message(Message::AlarmLock);
            sys.state = State::Alarm;  // Ensure alarm state is set.
        } else {
            // All systems go!
            sys.state = State::Idle;
            // Execute startup script, under a Startup claim (spec 2.3, K5). With the slot held
            // (an upload that outlived the reset) the lines wait, and protocol_release_slot
            // runs them when that operation ends.
            if (has_startup_lines()) {
                JobRec::Machine& m  = JobRec::instance();
                uint32_t         id = m.beginStartupLines();
                if (id) {
                    JobRec::SlotClaim startup = JobRec::SlotClaim::adopt(m, id);
                    settings_execute_startup();
                } else {
                    log_info("Startup lines wait for the current operation");
                }
            }
        }
    }
}

const uint32_t heapWarnThreshold = 15000;

uint32_t heapLowWater = UINT_MAX;
uint32_t g_http_oom   = 0;
static HeapWarnLimiter heapWarnLimiter;

// The fsmut hooks (spec 8.3, Task 30). reserve, release and conflicts take
// JobRec's critical section and are installed in every build, since every build
// has SD writers and installs pins (menu and USB launches). invalidate is the
// upload cache's (ApiV2, under its portMUX; the epoch moves with an atomic add),
// so it is null without WiFi, where there is no cache. FsMutate calls them one
// after another, so the two sections never nest.
static int  fsReserve(const char* a, const char* b, bool recursive) {
    return JobRec::instance().reserveMutation(JobRec::MutationPaths { a, b, recursive });
}
static void fsRelease(int handle) {
    JobRec::instance().releaseMutation(handle);
}
static bool fsConflicts(const char* a, const char* b, bool recursive) {
    return JobRec::instance().mutationWouldConflict(JobRec::MutationPaths { a, b, recursive });
}
static bool fsExtendToAncestors(int handle) {
    return JobRec::instance().extendMutationToAncestors(handle);
}
#ifdef ENABLE_WIFI
static const fsmut::Hooks kFsHooks { fsReserve, fsRelease, WebUI::ApiV2::noteSdMutation, fsConflicts, fsExtendToAncestors };
#else
static const fsmut::Hooks kFsHooks { fsReserve, fsRelease, nullptr, fsConflicts, fsExtendToAncestors };
#endif

// JobRec's boot, then the fsmut hooks: from here every SD mutation and
// write-open reserves its paths against the job pin (and, with WiFi,
// invalidates the upload cache). Installed after boot, so the reservations use
// JobRec's critical section, and before start_polling creates the polling and
// fnc_wifi tasks. Until now no pin and no cache entry can exist, so the
// pass-through before it is exact.
static void jobRecBoot() {
    JobRec::boot();
    fsmut::install(&kFsHooks);
}

// "Pair new device" menu edits from the protocol task (presses and the
// auto-show). Lock order in Menu.h. With the polling task running: the pair
// lock (waits out a tick in progress; the tick only try-locks it, so it never
// waits on us), then `pre`, which may read the flow through withBook (_flows,
// taken and released). Then the SD arena lock, still with the poller
// running, so the poller is never suspended holding it (the menu draw takes
// it). Only then is the poller suspended for the menu edit and draw, and
// nothing in `fn` calls the Service.
static void pair_menu_edit(Menu* menu, const std::function<void()>& pre, const std::function<void()>& fn) {
    std::lock_guard<std::mutex> pairLock(menu->pair_lock());
    if (pre) {
        pre();
    }
    with_poller_suspended(fn);
}

// Spec section 4: a session that keys while the pair screen is not current
// (the user pressed Back, or never came back) must still have its code
// shown. The Service publishes CodeFlow::keyedSeq lock-free after every
// withBook; a change opens the pair screen (without touching the window)
// once the machine can show it: Idle, no file job, the operation slot free,
// no line waiting on a channel, a usable display, no popup or busy
// screen, not jogging. A change that cannot be shown within
// a Keyed period (kKeyedMs) is dropped: that session has ended by then.
// Runs on the protocol task, which owns menu navigation.
static void protocol_pair_autoshow() {
    static bool     primed  = false;
    static uint32_t seen    = 0;
    static bool     pending = false;
    static uint64_t since   = 0;

    OLED* oled = config->_oled;
    if (oled == nullptr || !oled->isUsable() || oled->_menu == nullptr) {
        return;
    }
    const uint32_t seq = Pairing::service().keyedSeq();
    if (!primed) {
        primed = true;
        seen   = seq;
    }
    if (seq != seen) {
        seen    = seq;
        pending = true;
        since   = Pairing::nowMs();
    }
    if (!pending) {
        return;
    }
    if (Pairing::nowMs() - since >= Pairing::kKeyedMs) {
        pending = false;
        return;
    }
    Menu* menu = oled->_menu;
    // Plotting comes first: also hold off while the operation slot is held
    // (a job between lines can read Idle; so can a pairing write or an upload) and while a channel has a line
    // waiting for dispatch (a host streaming G-code).
    if (sys.state != State::Idle || oled->is_file_job_running() || oled->showing_popup() || oled->isBusy() ||
        oled->get_jog_state() != JogState::Idle || menu->is_jogging_menu() || JobRec::instance().slotHeld() ||
        activeChannel.load() != nullptr) {
        return;  // still pending
    }
    pending = false;
    if (menu->is_pair_window_menu()) {
        return;  // the tick shows the code
    }
    oled->saver_wake();
    pair_menu_edit(menu, [menu] { menu->pair_read(); }, [menu] { menu->open_pair_window_menu(); });
}

void protocol_main_loop() {
    static const bool jobRecBooted = (jobRecBoot(), true); (void)jobRecBooted;  // d3 J20: once per power-on; this loop is re-entered after every reset (Main.cpp loop())
    log_debug("Running task from core:" << xPortGetCoreID());
    // The reset that re-entered this loop flushed inputBuffer (Main.cpp), so a macro's remaining
    // lines never come: drop its claim. A startup deferral from before the reset is stale (K5):
    // drop it, so this free installs no Startup claim and check_startup_state runs the lines.
    // Then free the slot if the machine is quiet. Never a rollback here (ruling 3): the poller may
    // still be suspended holding MediaLock; a slot whose mark is to be put back stays held until
    // the first pass of the loop.
    MacroSlot::abandon();
    JobRec::instance().discardStartupPending();
    protocol_release_slot(false);
    check_startup_state();
    start_polling();

#ifdef DEBUG_MEMORY_WATERMARKS
    uint32_t start_time = millis();
#endif

    // ---------------------------------------------------------------------------------
    // Primary loop! Upon a system abort, this exits back to main() to reset the system.
    // This is also where the system idles while waiting for something to do.
    // ---------------------------------------------------------------------------------

    for (;; vTaskDelay(0)) {
#ifdef CORE0_WDT
        do_heartbeat();
#endif
        // Free a finished operation before dispatch, so a line waiting at loop entry (Studio's
        // $X after a stop) never meets the claim of a job a reset already ended. Then launch an
        // installed job (spec 2.7 step 4): home first, or open it, here and nowhere else.
        protocol_finish_job();
        protocol_release_slot(true);
        protocol_launch_ready();

        // ( SF-3) Snapshot the atomic once. The kill-drain (Serial.cpp
        // pollLine) defers freeing a channel while it is the active one, so this
        // pointer stays valid through the dispatch below; clearing it at the end
        // (store nullptr) releases it so the drain can free it on a later pass.
        Channel* ch = activeChannel.load();
        if (ch) {
            // The input polling task has collected a line of input
#ifdef DEBUG_REPORT_ECHO_RAW_LINE_RECEIVED
            report_echo_line_received(activeLine, allChannels);
#endif

            // Detect external gcode activity for busy screen
            // Ping only for non-query gcode from external channels
            if (config->_oled &&
                activeLine[0] != '$' && activeLine[0] != '?' &&
                activeLine[0] != '[' && activeLine[0] != '\0' &&
                strcmp(ch->name(), "file") != 0) {
                config->_oled->busyPing();
            }

            Error status_code =
                activeLineOverflow.load() ? Error::Overflow : execute_line(activeLine, *ch, WebUI::AuthenticationLevel::LEVEL_GUEST);

            // Tell the channel that the line has been processed.
            ch->ack(status_code);

            // A macro's claim ends with its last line. inputIdle() is race-free only here, while
            // the poller reads realtime bytes only for the active line.
            if (ch->isMacroInput()) {
                MacroSlot::lineReturned(ch->inputIdle());
            }

            // Tell the input polling task that the line has been processed,
            // so it can give us another one when available
            activeChannel.store(nullptr);
        }

        // Auto-cycle start any queued moves.
        protocol_auto_cycle_start();
        protocol_execute_realtime();  // Runtime command check point.

        //  F2: the busy overlay is evaluated, drawn and flushed on the
        // core-0 poller (polling_loop), which is the only task that draws or
        // flushes the OLED. The protocol loop does no OLED I2C: a synchronous
        // overlay flush here blocked it ~16 ms on the bus during motion
        // (L9 where=oled).

        if (sys.abort) {
            stop_polling();
            return;  // Bail to main() program loop to reset system.
        }

        protocol_finish_job();
        protocol_release_slot(true);  // the line this pass ran, now that realtime work has run

        // check to see if we should disable the stepper drivers
        // If idleEndTime is 0, no disable is pending.

        // "(ticks() - EndTime) > 0" is a twos-complement arithmetic trick
        // for avoiding problems when the number space wraps around from
        // negative to positive or vice-versa.  It always works if EndTime
        // is set to "timer() + N" where N is less than half the number
        // space.  Using "timer() > EndTime" fails across the positive to
        // negative transition using signed comparison, and across the
        // negative to positive transition using unsigned.

        if (idleEndTime && (getCpuTicks() - idleEndTime) > 0) {
            idleEndTime = 0;  //
            config->_axes->set_disable(true);
        }

        protocol_pair_autoshow();
        uint32_t newHeapSize = xPortGetFreeHeapSize();
        if (newHeapSize < heapLowWater) {
            heapLowWater = newHeapSize;
            // At most one warning per 1 KB of further drop and per 500 ms
            // (, R1e; HeapWarnLimiter.h): a burst of warnings was itself
            // eating the last of the heap.
            if (heapWarnLimiter.shouldWarn(heapLowWater, heapWarnThreshold, millis())) {
#ifdef DEBUG_HEAP_INSTRUMENTATION
                log_warn("Low memory: " << heapLowWater << " bytes, largest-internal: "
                         << heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT) << " bytes");
#else
                log_warn("Low memory: " << heapLowWater << " bytes");
#endif
            }
        }

#ifdef DEBUG_MEMORY_WATERMARKS
        if (millis() - start_time >= DEBUG_MEMORY_WM_TIME_MS) {
            log_warn("loop_task watermark -> " << uxTaskGetStackHighWaterMark(NULL));
            start_time = millis();
        }
#endif
    }
    return; /* Never reached */
}

// Block until all buffered steps are executed or in a cycle state. Works with feed hold
// during a synchronize call, if it should happen. Also, waits for clean cycle end.
void protocol_buffer_synchronize() {
    do {
        // Restart motion if there are blocks in the planner queue
        protocol_auto_cycle_start();
        protocol_execute_realtime();  // Check and execute run-time commands
        if (sys.abort) {
            return;  // Check for system abort
        }
    } while (plan_get_current_block() || (sys.state == State::Cycle));
}

// Auto-cycle start triggers when there is a motion ready to execute and if the main program is not
// actively parsing commands.
// NOTE: This function is called from the main loop, buffer sync, and mc_move_motors() only and executes
// when one of these conditions exist respectively: There are no more blocks sent (i.e. streaming
// is finished, single commands), a command that needs to wait for the motions in the buffer to
// execute calls a buffer sync, or the planner buffer is full and ready to go.
void protocol_auto_cycle_start() {
    // log_info("Protocol auto cycle start");
    if (plan_get_current_block() != NULL && sys.state != State::Cycle &&
        sys.state != State::Hold) {             // Check if there are any blocks in the buffer.
        protocol_send_event(&cycleStartEvent);  // If so, execute them
    }
}

// This function is the general interface to the real-time command execution system. It is called
// from various check points in the main program, primarily where there may be a while loop waiting
// for a buffer to clear space or any point where the execution time from the last check point may
// be more than a fraction of a second. This is a way to execute realtime commands asynchronously
// (aka multitasking) with g-code parsing and planning functions. This function also serves
// as an interface for the interrupts to set the system realtime flags, where only the main program
// handles them, removing the need to define more computationally-expensive volatile variables. This
// also provides a controlled way to execute certain tasks without having two or more instances of
// the same task, such as the planner recalculating the buffer upon a feedhold or overrides.
// NOTE: The sys_rt_exec_state.bit variable flags are set by any process, step or serial interrupts, pinouts,
// limit switches, or the main program.
void protocol_execute_realtime() {
    protocol_exec_rt_system();
    if (sys.suspend.value) {
        protocol_exec_rt_suspend();
    }
}

static void alarm_msg(ExecAlarm alarm_code) {
    log_to(allChannels, "ALARM:", static_cast<int>(alarm_code));
    delay_ms(500);  // Force delay to ensure message clears serial write buffer.
}

// Executes run-time commands, when required. This function is the primary state
// machine that controls the various real-time features.
// NOTE: Do not alter this unless you know exactly what you are doing!
static void protocol_do_alarm() {
    if (rtAlarm == ExecAlarm::None) {
        return;
    }

    // Clear RC servo calibration state on any alarm
    clearRcServoCalibration();
    log_info("RC servo calibration cleared due to alarm");

    if (spindle->_off_on_alarm) {
        spindle->stop();
    }
    // d3 J17a/J19a (its J19a drops the launch); no InputFile-registered query exists, so false.
    // Noted BEFORE the state changes: serviced from wifi_task's realtime pump, the protocol
    // loop's takeFinish could otherwise see a quiet Alarm with pending_alarm still none and end
    // the job cancelled (J18) instead of failed (J17).
    JobRec::instance().onAlarm((int32_t)rtAlarm, false);
    sys.state = State::Alarm;  // Set system alarm state
    //  Push the Alarm edge on core 1 before the hard/soft-limit blocking
    // loop at :685 (whose comment says it deliberately keeps servicing "reset and
    // status reports"). Best-effort/droppable; the blocking loop's repeated
    // protocol_handle_events() keeps the channel serviced if momentarily full.
    report_realtime_status(allChannels);
#ifdef ENABLE_WIFI
    WiFi.setAutoReconnect(true);
    wifi_reconnect_record.reenabled();
    if (WiFi.status() != WL_CONNECTED) {
        WiFi.reconnect();
    }
#endif
    alarm_msg(rtAlarm);
    if (rtAlarm == ExecAlarm::HardLimit || rtAlarm == ExecAlarm::SoftLimit) {
        if(rtAlarm == ExecAlarm::SoftLimit){
          report_error_message(Message::SoftLimitLock);
        } else {
          report_error_message(Message::CriticalEvent);
        }
        
        protocol_disable_steppers();
        rtReset = false;  // Disable any existing reset
        do {
            protocol_handle_events();
            // Block everything except reset and status reports until user issues reset or power
            // cycles. Hard limits typically occur while unattended or not paying attention. Gives
            // the user and a GUI time to do what is needed before resetting, like killing the
            // incoming stream. The same could be said about soft limits. While the position is not
            // lost, continued streaming could cause a serious crash if by chance it gets executed.
        } while (!rtReset);
    }
    rtAlarm = ExecAlarm::None;
}

static void protocol_do_motion_cancel() {
    // log_debug("protocol_do_motion_cancel " << state_name());
    // Execute and flag a motion cancel with deceleration and return to idle. Used primarily by probing cycle
    // to halt and cancel the remainder of the motion.

    // MOTION_CANCEL only occurs during a CYCLE, but a HOLD and SAFETY_DOOR may have been initiated
    // beforehand. Motion cancel affects only a single planner block motion, while jog cancel
    // will handle and clear multiple planner block motions.
    switch (sys.state) {
        case State::Alarm:
        case State::ConfigAlarm:
        case State::CheckMode:
            return;  // Do not set motionCancel

        case State::Idle:
            protocol_hold_complete();
            break;

        case State::Cycle:
            protocol_start_holding();
            break;

        case State::Jog:
            protocol_start_holding();
            protocol_cancel_jogging();
            // When jogging, we do not set motionCancel, hence return not break
            return;

        case State::Homing:
            // XXX maybe motion cancel should stop homing
        case State::Sleep:
        case State::Hold:
        case State::SafetyDoor:
            break;
    }
    sys.suspend.bit.motionCancel = true;
}

static void protocol_do_safety_door() {
    // log_debug("protocol_do_safety_door " << int(sys.state));
    // Execute a safety door stop with a feed hold and disable spindle/coolant.
    // NOTE: Safety door differs from feed holds by stopping everything no matter state, disables powered
    // devices (spindle/coolant), and blocks resuming until switch is re-engaged.

    report_feedback_message(Message::SafetyDoorAjar);
    switch (sys.state) {
        case State::ConfigAlarm:
            return;
        case State::Alarm:
        case State::CheckMode:
        case State::Sleep:
            rtSafetyDoor = false;
            return;  // Do not change the state to SafetyDoor

        case State::Hold:
            break;
        case State::Homing:
            Machine::Homing::fail(ExecAlarm::HomingFailDoor);
            break;
        case State::SafetyDoor:
            if (!sys.suspend.bit.jogCancel && sys.suspend.bit.initiateRestore) {  // Actively restoring
                // Set hold and reset appropriate control flags to restart parking sequence.
                if (sys.step_control.executeSysMotion) {
                    Stepper::update_plan_block_parameters();  // Notify stepper module to recompute for hold deceleration.
                    sys.step_control                  = {};
                    sys.step_control.executeHold      = true;
                    sys.step_control.executeSysMotion = true;
                    sys.suspend.bit.holdComplete      = false;
                }  // else NO_MOTION is active.

                sys.suspend.bit.retractComplete = false;
                sys.suspend.bit.initiateRestore = false;
                sys.suspend.bit.restoreComplete = false;
                sys.suspend.bit.restartRetract  = true;
            }
            break;
        case State::Idle:
            protocol_hold_complete();
            break;
        case State::Cycle:
            protocol_start_holding();
            break;
        case State::Jog:
            protocol_start_holding();
            protocol_cancel_jogging();
            break;
    }
    if (!sys.suspend.bit.jogCancel) {
        // If jogging, leave the safety door event pending until the jog cancel completes
        rtSafetyDoor = false;
        sys.state    = State::SafetyDoor;
        // Ruling 12: opening the door is the operator joining the hold, whether it starts one or
        // lands on an existing hold (an API pause included). A hold settled by the API stops
        // being API-resumable, and one still settling will not become so: after the door
        // closes, only the operator's cycle start restarts the job.
        JobRec::instance().onOperatorHoldRequested();
    }
    // NOTE: This flag doesn't change when the door closes, unlike sys.state. Ensures any parking motions
    // are executed if the door switch closes and the state returns to HOLD.
    sys.suspend.bit.safetyDoorAjar = true;
}

static void protocol_do_sleep() {
    // log_debug("protocol_do_sleep " << state_name());
    switch (sys.state) {
        case State::ConfigAlarm:
        case State::Alarm:
            sys.suspend.bit.retractComplete = true;
            sys.suspend.bit.holdComplete    = true;
            break;

        case State::Idle:
            protocol_hold_complete();
            break;

        case State::Cycle:
        case State::Jog:
            protocol_start_holding();
            // Unlike other hold events, sleep does not set jogCancel
            break;

        case State::CheckMode:
        case State::Sleep:
        case State::Hold:
        case State::Homing:
        case State::SafetyDoor:
            break;
    }
    sys.state = State::Sleep;
}

void protocol_cancel_disable_steppers() {
    // Cancel any pending stepper disable.
    idleEndTime = 0;
}

void protocol_initiate_homing_cycle() {
    // log_debug("protocol_initiate_homing_cycle " << state_name());
    sys.step_control                  = {};    // Restore step control to normal operation
    sys.suspend.value                 = 0;     // Break suspend state.
    sys.step_control.executeSysMotion = true;  // Set to execute homing motion and clear existing flags.
    Stepper::prep_buffer();                    // Initialize step segment buffer before beginning cycle.
    Stepper::wake_up();
}

void protocol_disable_steppers() {
    if (sys.state == State::Homing) {
        // Leave steppers enabled while homing
        config->_axes->set_disable(false);
        return;
    }
    if (sys.state == State::Sleep || rtAlarm != ExecAlarm::None) {
        // Disable steppers immediately in sleep or alarm state
        config->_axes->set_disable(true);
        return;
    }
    if (config->_stepping->_idleMsecs == 255) {
        // Leave steppers enabled if configured for "stay enabled"
        config->_axes->set_disable(false);
        return;
    }
    // Otherwise, schedule stepper disable in a few milliseconds
    // unless a disable time has already been scheduled
    if (idleEndTime == 0) {
        idleEndTime = usToEndTicks(config->_stepping->_idleMsecs * 1000);
        // idleEndTime 0 means that a stepper disable is not scheduled. so if we happen to
        // land on 0 as an end time, just push it back by one microsecond to get off 0.
        if (idleEndTime == 0) {
            idleEndTime = 1;
        }
    }
}

void protocol_do_cycle_stop() {
    // log_debug("protocol_do_cycle_stop " << state_name());
    const bool leavingJog = (sys.state == State::Jog);
    protocol_disable_steppers();

    switch (sys.state) {
        case State::Hold:
        case State::SafetyDoor:
        case State::Sleep:
            if (hold_cycle_stop()) {  // HoldController.cpp
                break;
            }
            // Fall through
        case State::ConfigAlarm:
        case State::Alarm:
        case State::CheckMode:
        case State::Idle:
        case State::Cycle:
        case State::Jog:
            // Motion complete. Includes CYCLE/JOG/HOMING states and jog cancel/motion cancel/soft limit events.
            // NOTE: Motion and jog cancel both immediately return to idle after the hold completes.
            if (sys.suspend.bit.jogCancel) {  // For jog cancel, flush buffers and sync positions.
                sys.step_control = {};
                plan_reset();
                Stepper::reset();
                gc_sync_position();
                plan_sync_position();
            }
            if (sys.suspend.bit.safetyDoorAjar) {  // Only occurs when safety door opens during jog.
                sys.suspend.bit.jogCancel    = false;
                sys.suspend.bit.holdComplete = true;
                sys.state                    = State::SafetyDoor;
            } else {
                sys.suspend.value = 0;
                sys.state         = State::Idle;
#ifdef ENABLE_WIFI
                WiFi.setAutoReconnect(true);
                wifi_reconnect_record.reenabled();
                if (WiFi.status() != WL_CONNECTED) {
                    WiFi.reconnect();
                }
#endif
                // Jog-end edges are deliberately not broadcast; see the note on
                // Jog transitions in protocol_do_initiate_cycle().
                if (!leavingJog) {
                    report_realtime_status(allChannels);  //  push job-complete -> Idle edge
                }
            }
            break;
        case State::Homing:
            Machine::Homing::cycleStop();
            break;
    }

    // log_debug("End Cycle Stop");
    config->_oled->refresh_display(); // AIDAN
}

static void update_velocities() {
    report_ovr_counter = 0;  // Set to report change immediately
    plan_update_velocity_profile_parameters();
    plan_cycle_reinitialize();
}

// This is the final phase of the shutdown activity that is initiated by mc_reset().
// The stuff herein is not necessarily safe to do in an ISR.
static void protocol_do_late_reset() {
    // Kill spindle and coolant.
    spindle->stop();
    report_ovr_counter = 0;  // Set to report change immediately
    config->_coolant->stop();

    protocol_disable_steppers();
    config->_stepping->reset();

    // turn off all User I/O immediately
    config->_userOutputs->all_off();

    // Restore per-axis config defaults on abort/alarm/soft-reset so an in-job
    // g-code comment override (Media* soft limits, (Accel) acceleration) does
    // not leak into the next attempt.
    config->_axes->restoreJobDefaults();
    // Same for the (Park Height:) override . GCode.cpp restores it at
    // M2/M30 only, so a cancelled job left its park height in force for any
    // later feedhold that ran before another file's install block reset it.
    config->_parking->restoreJobDefault();

    // do we need to stop a running file job?
    allChannels.stopJob();
}

void protocol_exec_rt_system() {
    protocol_do_alarm();  // If there is a hard or soft limit, this will block until rtReset is set

    if (rtReset) {
        rtReset = false;
        if (sys.state == State::Homing) {
            Machine::Homing::fail(ExecAlarm::HomingFailReset);
        }
        protocol_do_late_reset();
        // Trigger system abort.
        sys.abort = true;  // Only place this is set true.
        return;            // Nothing else to do but exit.
    }

    if (rtSafetyDoor) {
        protocol_do_safety_door();
    }

    protocol_handle_events();

    // Reload step segment buffer
    switch (sys.state) {
        case State::ConfigAlarm:
        case State::Alarm:
        case State::CheckMode:
        case State::Idle:
        case State::Sleep:
            break;
        case State::Cycle:
        case State::Hold:
        case State::SafetyDoor:
        case State::Homing:
        case State::Jog:
            Stepper::prep_buffer();
            break;
    }
}

void protocol_manage_spindle() {
    // Feed hold manager. Controls spindle stop override states.
    // NOTE: Hold ensured as completed by condition check at the beginning of suspend routine.
    if (spindle_stop_ovr.value) {
        // Handles beginning of spindle stop
        if (spindle_stop_ovr.bit.initiate) {
            if (gc_state.modal.spindle != SpindleState::Disable) {
                spindle->spinDown();
                report_ovr_counter           = 0;  // Set to report change immediately
                spindle_stop_ovr.value       = 0;
                spindle_stop_ovr.bit.enabled = true;  // Set stop override state to enabled, if de-energized.
            } else {
                spindle_stop_ovr.value = 0;  // Clear stop override state
            }
            // Handles restoring of spindle state
        } else if (spindle_stop_ovr.bit.restore || spindle_stop_ovr.bit.restoreCycle) {
            if (gc_state.modal.spindle != SpindleState::Disable) {
                report_feedback_message(Message::SpindleRestore);
                if (spindle->isRateAdjusted()) {
                    // When in laser mode, defer turn on until cycle starts
                    sys.step_control.updateSpindleSpeed = true;
                } else {
                    config->_parking->restore_spindle();
                    report_ovr_counter = 0;  // Set to report change immediately
                }
            }
            if (spindle_stop_ovr.bit.restoreCycle) {
                protocol_send_event(&cycleStartEvent);  // Resume program.
            }
            spindle_stop_ovr.value = 0;  // Clear stop override state
        }
    } else {
        // Handles spindle state during hold. NOTE: Spindle speed overrides may be altered during hold state.
        // NOTE: sys.step_control.updateSpindleSpeed is automatically reset upon resume in step generator.
        if (sys.step_control.updateSpindleSpeed) {
            config->_parking->restore_spindle();
            sys.step_control.updateSpindleSpeed = false;
        }
    }
}

static void protocol_do_feed_override(void* incrementvp) {
    int increment = int(incrementvp);
    int percent;
    if (increment == FeedOverride::Default) {
        percent = FeedOverride::Default;
    } else {
        percent = sys.f_override + increment;
        if (percent > FeedOverride::Max) {
            percent = FeedOverride::Max;
        } else if (percent < FeedOverride::Min) {
            percent = FeedOverride::Min;
        }
    }
    if (percent != sys.f_override) {
        sys.f_override = percent;
        update_velocities();
    }
}

static void protocol_do_rapid_override(void* percentvp) {
    int percent = int(percentvp);
    if (percent != sys.r_override) {
        sys.r_override = percent;
        update_velocities();
    }
}

static void protocol_do_spindle_override(void* incrementvp) {
    int percent;
    int increment = int(incrementvp);
    if (increment == SpindleSpeedOverride::Default) {
        percent = SpindleSpeedOverride::Default;
    } else {
        percent = sys.spindle_speed_ovr + increment;
        if (percent > SpindleSpeedOverride::Max) {
            percent = SpindleSpeedOverride::Max;
        } else if (percent < SpindleSpeedOverride::Min) {
            percent = SpindleSpeedOverride::Min;
        }
    }
    if (percent != sys.spindle_speed_ovr) {
        sys.spindle_speed_ovr               = percent;
        sys.step_control.updateSpindleSpeed = true;
        report_ovr_counter                  = 0;  // Set to report change immediately

        // If spindle is on, tell it the RPM has been overridden
        // When moving, the override is handled by the stepping code
        if (gc_state.modal.spindle != SpindleState::Disable && !inMotionState()) {
            spindle->setState(gc_state.modal.spindle, gc_state.spindle_speed);
            report_ovr_counter = 0;  // Set to report change immediately
        }
    }
}

static void protocol_do_accessory_override(void* type) {
    switch (int(type)) {
        case AccessoryOverride::SpindleStopOvr:
            // Spindle stop override allowed only while in HOLD state.
            if (sys.state == State::Hold) {
                if (spindle_stop_ovr.value == 0) {
                    spindle_stop_ovr.bit.initiate = true;
                } else if (spindle_stop_ovr.bit.enabled) {
                    spindle_stop_ovr.bit.restore = true;
                }
                report_ovr_counter = 0;  // Set to report change immediately
            }
            break;
        case AccessoryOverride::FloodToggle:
            // NOTE: Since coolant state always performs a planner sync whenever it changes, the current
            // run state can be determined by checking the parser state.
            if (config->_coolant->hasFlood() && (sys.state == State::Idle || sys.state == State::Cycle || sys.state == State::Hold)) {
                gc_state.modal.coolant.Flood = !gc_state.modal.coolant.Flood;
                config->_coolant->set_state(gc_state.modal.coolant);
                report_ovr_counter = 0;  // Set to report change immediately
            }
            break;
        case AccessoryOverride::MistToggle:
            if (config->_coolant->hasMist() && (sys.state == State::Idle || sys.state == State::Cycle || sys.state == State::Hold)) {
                gc_state.modal.coolant.Mist = !gc_state.modal.coolant.Mist;
                config->_coolant->set_state(gc_state.modal.coolant);
                report_ovr_counter = 0;  // Set to report change immediately
            }
            break;
        default:
            break;
    }
}

static void protocol_do_limit(void* arg) {
    Machine::LimitPin* limit = (Machine::LimitPin*)arg;
    if (sys.state == State::Homing) {
        Machine::Homing::limitReached();
        return;
    }
    //log_debug("Limit switch tripped for " << config->_axes->axisName(limit->_axis) << " motor " << limit->_motorNum);
    if (sys.state == State::Cycle || sys.state == State::Jog) {
        if (limit->isHard() && rtAlarm == ExecAlarm::None) {
            log_debug("Hard limits");
            mc_reset();                      // Initiate system kill.
            rtAlarm = ExecAlarm::HardLimit;  // Indicate hard limit critical event
        }
        return;
    }
}

static void protocol_do_card_detect(void* arg) {

    // Do nothing, use update() in CardDetectPin instead
}

// A menu start (spec 5.1): the selected file, Run Latest, Run Again, Run Next, under the
// launcher's prep claim, which the admission converts to the job (spec 2.7). `request` is the
// path the menu holds: card-relative (MenuPath::Card, the SD table's form, qualified with the
// literal "/sd" mount, never through canonicalPath: codex-verify #3), or Run Again's remembered
// canonical path (MenuPath::Canonical). The machine must be Idle first (finding 4: the busy popup).
// Then StartFw::startMenu (spec 2.7 step 2, F4): under the media lock the card, the  strip (a
// bare request falls back to its completion-marked copy) and the file's stat, each refusal
// before any record or homing; then the admission (step 3, Origin::Menu), which re-reads the
// machine state. A refused admission (not Idle, a job admitted or active, an upload holding the
// card, spec 5.6, or what step 2 prepared changed since: a reset, the card, a blind period, a
// pending reboot) is the busy popup, with the removed mark put back by StartPrep. Every other
// refusal shows its menu popup (StartPrep::menuPopup). Installed: the protocol loop homes first
// if needed, else opens it (step 4), noting the completed file (ruling 10). True when installed.
// Runs on the protocol task with no poller suspension and no SD arena lock held (spec 9.6).
// expectGen: the card generation the selection was made on (Run Next's short press), so a card
// swapped since refuses busy (StartPrep, ruling 7); kNoMediaGen for a start with no such proof.
static bool start_menu_file(const char*              request,
                            const JobRec::SlotClaim& claim,
                            uint32_t                 expectGen = JobRec::kNoMediaGen,
                            StartFw::MenuPath        form      = StartFw::MenuPath::Card) {
    const char* shown = request != nullptr ? request : "";
    if (form == StartFw::MenuPath::Canonical) {
        shown = sd_shown(shown);  // the log's SD-relative form
    }
    if (sys.state != State::Idle) {
        config->_oled->popup_msg("Machine busy", 3000);
        log_info("Cannot run " << shown << ": machine busy");
        return false;
    }
    JobRec::AdmitResult r       = JobRec::AdmitResult::NoSlot;  // set by the install
    auto                install = [&](const JobRec::LaunchSpec& spec, const char* recordPath) -> bool {
        JobRec::Admission a;
        r = JobRec::instance().admit(claim, JobRec::Origin::Menu, recordPath, sys.state == State::Idle, a, spec);  // d3 J1
        return r == JobRec::AdmitResult::Admitted;
    };
    const StartPrep::Outcome o = StartFw::startMenu(claim, request, form, expectGen, install);
    if (o == StartPrep::Outcome::Installed) {
        log_info("Menu start: " << shown);
        return true;
    }
    switch (o) {
        case StartPrep::Outcome::InstallRefused:
            if (r == JobRec::AdmitResult::MutationReserved) {
                log_info("Cannot run " << shown << ": the file is being changed");  // then the busy popup
            } else {
                log_info("Cannot run " << shown << ": machine busy");
            }
            break;
        case StartPrep::Outcome::Busy:
            log_info("Cannot run " << shown << ": machine busy");
            break;
        case StartPrep::Outcome::StripRefused:
        case StartPrep::Outcome::StripFailed:
            // The mark could not be removed: do not plot under a completed name.
            log_error("CompletionMark: cannot prepare file to run: " << shown);
            break;
        default:
            log_info("Cannot run " << shown << ": " << errorString(StartPrep::lineError(o)));
            break;
    }
    // The too-long popup stays up until dismissed, as the SD browser's always has.
    config->_oled->popup_msg(StartPrep::menuPopup(o), o == StartPrep::Outcome::TooLong ? 0 : 3000);  // non-null: not Installed
    return false;
}

// A menu action that changes the machine takes the slot for its whole branch (spec 2.4, owner menu,
// no renewal). Refused (the slot held by a job, a request, a line...): the busy popup is up and
// the caller does nothing.
static bool menu_claim(std::optional<JobRec::SlotClaim>& c, JobRec::SlotLabel label = JobRec::SlotLabel::Menu) {
    c.emplace(JobRec::instance(), JobRec::SlotWho::of(JobRec::SlotOwner::Menu), label);
    if (c->held()) {
        return true;
    }
    config->_oled->popup_msg("Machine busy", 3000);
    return false;
}

// The menu pairing changes (Pair new device and the three confirms) call menu_claim with the
// pairing label. The pair-screen rows (Confirm, Reject, Cancel, OK, Back) edit the flow book only
// and do not claim.
// Pairing menu (Settings > Pair new device / Paired devices / Forget all
// devices / Allow open network access, and their confirms and the pair
// screen). Returns true when the press was handled here. Runs on the protocol task; a Service change blocks for its NVS write,
// which is fine because writes are refused while a job runs. The menu edits
// and popup run with the polling task suspended, like the Wi-Fi toggle, and
// the Service call itself runs with it resumed.

static bool protocol_pairing_press() {
    Menu* menu = config->_oled->_menu;

    // Arena lock before the suspension: the poller may be drawing a row
    // under it, and the edit redraws synchronously (with_poller_suspended).
    auto menuEdit = [](const std::function<void()>& fn) { with_poller_suspended(fn); };
    auto finish = [&](Pairing::Tx t, const char* okMsg) {
        const char* msg = Pairing::MenuText::txMessage(t);
        config->_oled->popup_msg(msg ? msg : okMsg);
    };
    // "Pair new device" edits: see pair_menu_edit.
    auto pairEdit = [&](const std::function<void()>& pre, const std::function<void()>& fn) { pair_menu_edit(menu, pre, fn); };

    // The pair screen first, before anything reads a row: the tick may be
    // rebuilding its rows on the polling task, so the selected row is read
    // under the pair lock, by position (the client name is user text).
    if (menu->is_pair_window_menu()) {
        // The role and the id of the session whose screen is shown, read
        // together: Confirm and Reject act only on that session, so a press
        // on a screen up to one tick stale never reaches a session whose
        // code was not shown (CodeFlow::confirm(now, id)).
        int              role;
        Pairing::Nonce16 shown;
        {
            std::lock_guard<std::mutex> pairLock(menu->pair_lock());
            role  = menu->pair_selected_role();
            shown = menu->pair_shown_session();
        }
        using Role = Pairing::MenuText::PairRowRole;
        auto readFlow = [&] { menu->pair_read(); };
        switch (role) {
            case static_cast<int>(Role::Back):
                // The window stays open.
                pairEdit(nullptr, [&] { menu->exit_submenu(); });
                break;
            case static_cast<int>(Role::Confirm): {
                const uint64_t now = Pairing::nowMs();
                Pairing::service().withBook([&](Pairing::FlowBook& b) { b.code.confirm(now, shown); });  // a mismatch does nothing
                pairEdit(readFlow, [&] { menu->pair_show(); });
                break;
            }
            case static_cast<int>(Role::Reject): {
                const uint64_t now = Pairing::nowMs();
                Pairing::service().withBook([&](Pairing::FlowBook& b) { b.code.reject(now, shown); });
                pairEdit(readFlow, [&] { menu->pair_show(); });
                break;
            }
            case static_cast<int>(Role::CancelPairing):
                // _writer, then _flows: no lock of ours is held.
                Pairing::service().cancelCodeWindow();
                pairEdit([&] { menu->clear_pair_outcome(); }, [&] { menu->close_pair_window_menu(); });
                break;
            case static_cast<int>(Role::Ok):
                // Back to the window screen while there is something to show
                // (the window is open, a session is live, or another outcome
                // is pending), else to Settings.
                pairEdit(
                    [&] {
                        menu->clear_pair_outcome();
                        menu->pair_read();
                    },
                    [&] {
                        if (menu->pair_has_screen()) {
                            menu->pair_show();
                        } else {
                            menu->close_pair_window_menu();
                        }
                    });
                break;
            default:  // Inert rows, or no row
                break;
        }
        return true;
    }

    const char* name = menu->get_selected()->display_name;

    if (menu->is_settings_menu()) {
        if (strcmp(name, kPairNewDeviceLabel) == 0) {
            std::optional<JobRec::SlotClaim> claim;
            if (!menu_claim(claim, JobRec::SlotLabel::Pairing)) {
                return true;
            }
            if (!Pairing::service().writeAllowedNow()) {
                menuEdit([&] { config->_oled->popup_msg(Pairing::MenuText::txMessage(Pairing::Tx::Refused)); });
                return true;
            }
            // Opens the window, or restarts it (deadline and quota) when it
            // is open; a live session is untouched (ruling 8). A pending
            // outcome from an earlier window is dropped: the user asked for
            // a new pairing.
            const uint64_t now = Pairing::nowMs();
            Pairing::service().withBook([&](Pairing::FlowBook& b) {
                b.code.openWindow(now);
                Pairing::CodeState            st;
                Pairing::PairWire::FailReason r;
                std::string                   ignored;
                try {
                    b.code.takeOutcome(st, r, ignored);
                } catch (...) {
                    // Short of heap: the outcome is shown instead; OK clears it.
                }
            });
            pairEdit(
                [&] {
                    menu->clear_pair_outcome();
                    menu->pair_read();
                },
                [&] { menu->open_pair_window_menu(); });
        } else if (strcmp(name, kPairedDevicesLabel) == 0) {
            menuEdit([&] { menu->open_paired_menu(); });
        } else if (strcmp(name, kForgetAllLabel) == 0) {
            menuEdit([&] { menu->open_pair_confirm(PairAction::ForgetAll); });
        } else if (strcmp(name, kAllowOpenLabel) == 0) {
            menuEdit([&] { menu->open_pair_confirm(PairAction::AllowOpen); });
        } else if (strncmp(name, "Access: ", 8) == 0) {
            // : the access mode status row does nothing.
        } else {
            return false;
        }
        return true;
    }
    if (menu->is_paired_menu()) {
        // Rows are chosen by position: a device's name is user text and may
        // equal any label.
        const int idx = menu->paired_selected_index();
        if (idx >= 0) {
            menuEdit([&] { menu->open_pair_confirm(PairAction::ForgetOne, idx); });
        } else if (strcmp(name, BACK_LABEL) == 0) {
            menuEdit([&] { menu->exit_submenu(); });
        }  // else: the "No paired devices" row does nothing
        return true;
    }
    if (menu->is_pair_confirm_menu()) {
        // Rows are chosen by position: the forget confirm lists the device's
        // name, which is user text and may equal any label .
        const PairAction     action = menu->pair_action();
        const PairConfirmRow row    = menu->pair_confirm_selected_row();
        if (row == PairConfirmRow::Cancel) {
            menuEdit([&] { menu->close_pair_confirm(); });
        } else if (row != PairConfirmRow::Action) {
            // the text rows do nothing
        } else if (strcmp(name, kPairForgetConfirmLabel) == 0 && action == PairAction::ForgetOne) {
            std::optional<JobRec::SlotClaim> claim;
            if (!menu_claim(claim, JobRec::SlotLabel::Pairing)) {
                return true;
            }
            Pairing::Tx t = Pairing::service().forget(menu->pair_target(), *claim);
            menuEdit([&] {
                menu->close_pair_confirm();
                finish(t, "Device forgotten");
            });
        } else if (strcmp(name, kPairForgetAllConfirm) == 0 && action == PairAction::ForgetAll) {
            std::optional<JobRec::SlotClaim> claim;
            if (!menu_claim(claim, JobRec::SlotLabel::Pairing)) {
                return true;
            }
            Pairing::Tx t = Pairing::service().forgetAll(*claim);
            menuEdit([&] {
                menu->close_pair_confirm();
                finish(t, "All devices forgotten");
            });
        } else if (strcmp(name, kPairAllowOpenConfirm) == 0 && action == PairAction::AllowOpen) {
            std::optional<JobRec::SlotClaim> claim;
            if (!menu_claim(claim, JobRec::SlotLabel::Pairing)) {
                return true;
            }
            Pairing::Tx t = Pairing::service().allowOpen(*claim);
            menuEdit([&] {
                menu->close_pair_confirm();
                finish(t, "Open network access allowed");
            });
        }
        return true;
    }
    return false;
}

static void protocol_do_enter() {
    log_info("Button press detected");

    // Drop any pending encoder rotation accumulated by mechanical
    // wobble at click time — otherwise the polling task's next
    // show_menu() pass consumes the phantom pulse and briefly
    // shifts the cursor before any action handler's own rendering
    // takes over (visible as a "menu flash" before WiFi-toggle
    // popups). Same reasoning as the _enc_diff clear already in
    // refresh_display(menu_only=true) per , just applied here
    // at click-detection time so it covers all action handlers.
    if (config && config->_oled) {
        config->_oled->drop_pending_encoder();
    }

    if (config && config->_oled && config->_oled->saver_swallow_input()) {
        return;
    }

    // Check if parking is in progress
    if (sys.parkingInProgress) {
        log_info("Button dismissed during parking operation");
        if (sys.state == State::Cycle) {
            sys.deferredPauseRequest = true;
            JobRec::instance().onOperatorHoldRequested();  // ruling 12: the button's hold is the operator's
            log_info("Pause request deferred until after parking completes");
        }
        return;  // Dismiss button press
    }

    // BusyScreen: ignore button presses while busy
    if (config->_oled && config->_oled->isBusy()) {
        return;
    }

    // Bail if enter button locked out (prevents duplicates)
    if (config->_control->enter_locked()) {
        log_info("Enter Locked, exiting protocol");
        return;
    }

    // A foreground popup is dismissed by a click from ANY state, before the
    // state-specific routing below (feed-hold / resume). ConfigAlarm is excluded:
    // its click triggers recovery (handled in the switch), not a plain dismissal.
    if (sys.state != State::ConfigAlarm && config && config->_oled &&
        config->_oled->showing_popup()) {
        config->_oled->clear_popup();
        return;  // consume this click; a second press performs the state action
    }

    if (sys.state == State::Cycle) {
        
        // Normal user pause - no M0 pending
        config->_control->lock_enter();  // Prevent duplicate feedhold events
        sys.pauseRequested = true;        // Set flag for immediate feedback
        // Ruling 12, as the realtime '!' and the feed-hold pin: latched before the send, which a
        // full event queue drops.
        JobRec::instance().onOperatorHoldRequested();
        protocol_send_event(&feedHoldEvent, true); // True -> Exhaust queue, do not decelerate
        log_info("Pause requested during cycle");
        return;
    }
    
    if (sys.state == State::Hold && !sys.suspend.bit.holdComplete) {
        // Hold:1 (still decelerating) - ignore button
        log_info("Button pressed during deceleration - ignored");
        return;
    }
    
    if (sys.state == State::Hold && sys.suspend.bit.holdComplete) {
        // Hold:0 - machine stopped, safe to block
        // If we're here, button was definitely released after pause (edge-triggered)
        log_info("Button pressed in Hold:0 - checking for long press");
        
        // Check if parking is in progress - CRITICAL FIX
        if (sys.parkingInProgress) {
            log_info("Button dismissed during parking operation (Hold:0 state)");
            sys.deferredPauseRequest = true;
            // Ruling 12: the re-park this defers settles the record paused (J12); the operator
            // asked for it, so it is not API-resumable.
            JobRec::instance().onOperatorHoldRequested();
            log_info("Resume request deferred until after parking completes");
            return;  // Dismiss button press
        }
        
        uint32_t threshold = millis() + config->_control->_long_press_ms;
        
        // Block while button held (safe - machine is stopped)
        while (config->_control->enter_pressed() && !time_reached(millis(), threshold)) {
            delay_ms(10);
        }
        
        if (time_reached(millis(), threshold)) {
            // Long press - Cancel
            log_info("Cancel requested during hold");
            protocol_send_event(&resetEvent);
        } else {
            // Short press - Resume
            log_info("Resume requested during hold");
            config->_control->lock_enter();
            protocol_send_event(&cycleStartEvent);
            protocol_execute_realtime();
            if (config->_control->enter_locked()) {
                config->_control->unlock_enter();
            }
        }
        return;
    }
    
    // Handle other states with existing switch statement
    switch (sys.state) {
        case State::ConfigAlarm:
            // Handle recovery config loading
            if (config && config->_oled && config->_oled->showing_popup()) {
                std::optional<JobRec::SlotClaim> claim;
                if (!menu_claim(claim)) {
                    break;
                }
                copyRecoveryConfigAndRestart();
                // Function will either restart or show error popup
            }
            break;

        // Button press does nothing in these states
        case State::CheckMode:
        case State::Jog:
        case State::Homing:
        case State::Sleep:
        case State::SafetyDoor:
            break;

        // Clear alarm when in ALARM state
        case State::Alarm:
            config->_control->lock_enter();
            // log_debug("Alarm State in do_enter");
            sys.state = State::Idle;
            
            protocol_send_event(&resetEvent);
            if (config->_control->enter_locked()) {
                config->_control->unlock_enter();
            }
            // config->_oled->refresh_display();

            break;

        // Run selected operation when IDLE
        case State::Idle:
            // log_debug("Idle State in do_enter");

            // Be sure display is enabled
            if (config->_oled) {

                // Double-check to make sure we are not currently in the middle of running a file.
                // This shouldn't normally happen, but we've seen the system state flash to "IDLE" in
                //  between Run and Hold when transitioning to and from a paused state.
                // We don't want to be trying to do anything with menu entries during file run, so bail.
                if (config->_oled->is_file_job_running()) {
                    log_debug("do_enter saw Idle state with file running - bailing.");
                    break;
                }

                // Pairing items come first: device names are user text, so they
                // must never reach the name-based dispatch below.
                if (protocol_pairing_press()) {
                    break;
                }

                if (config->_oled->_menu->sd_browse_active()) {
                    sdfiles::EntryId outFile = sdfiles::kInvalidEntry;
                    // Hold the arena lock from id-resolution (activate) THROUGH the
                    // copyName/fullPath copy-out below, so a concurrent poller mutation
                    // cannot invalidate outFile between resolve and read. Released in each
                    // branch before the heavy work (flash / run / popup / I2C).
                    std::unique_lock<std::recursive_mutex> arenaLock(
                        config->_oled->_menu->sd_table().mutex());
                    sdfiles::SDBrowser::Activation act =
                        config->_oled->_menu->sd_browser().activate(
                            config->_oled->_menu->sd_table(), outFile);
                    if (act == sdfiles::SDBrowser::Activation::ExitedToMain) {
                        arenaLock.unlock();
                        config->_oled->_menu->set_sd_browse_active(false);
                        config->_oled->_menu->exit_submenu();
                    } else if (act == sdfiles::SDBrowser::Activation::EnteredDir ||
                               act == sdfiles::SDBrowser::Activation::ExitedToParent) {
                        arenaLock.unlock();
                        config->_oled->refresh_display();
                    } else if (act == sdfiles::SDBrowser::Activation::SelectedFile) {
                        sdfiles::FileClass cls = config->_oled->_menu->sd_browser().classFilter();
                        if (cls == sdfiles::FileClass::Firmware || cls == sdfiles::FileClass::Config) {
                            // Pass the full path, like the G-code branch below: the picker
                            // browses into folders, and a bare name would open (or fail to
                            // open) a same-named file at the card root instead .
                            char pathbuf[LIST_NAME_MAX_PATH];
                            bool path_ok = config->_oled->_menu->sd_table().fullPath(
                                outFile, pathbuf, sizeof(pathbuf), /*includeMark=*/true);
                            arenaLock.unlock();
                            const bool fw = cls == sdfiles::FileClass::Firmware;
                            std::optional<JobRec::SlotClaim> claim;
                            if (!path_ok) {
                                config->_oled->popup_msg("Path too long", 3000);
                            } else if (menu_claim(claim)) {
                                log_info((fw ? "Firmware" : "Config") << " selected: " << pathbuf);
                                config->_oled->popup_msg(fw ? "Updating Firmware\nPlotter will restart..."
                                                            : "Updating Config File\nPlotter will restart...",
                                                         0);
                                // Returns only on failure (success restarts the device).
                                // Replace the persistent progress popup with the reason.
                                Flashing::Failure f = fw ? Flashing::update_firmware_from_sdcard(pathbuf)
                                                         : Flashing::update_config_from_sdcard(pathbuf);
                                // Popups fit three lines: title plus a reason of at most two.
                                // A failure that changed the device (a truncated config.yaml)
                                // stays up until dismissed rather than timing out.
                                config->_oled->popup_msg(std::string("Update failed\n") + f.reason,
                                                         f.persistent ? 0 : 4000);
                            }
                        } else {
                            char pathbuf[LIST_NAME_MAX_PATH];
                            bool path_ok = config->_oled->_menu->sd_table().fullPath(
                                outFile, pathbuf, sizeof(pathbuf), /*includeMark=*/true);
                            // The arena lock goes before the start: the start takes the media
                            // lock, and nothing under it takes the arena lock (spec 9.6).
                            arenaLock.unlock();
                            // Spec 2.7 step 1: the start's prep claim, before step 2.
                            JobRec::SlotClaim claim(JobRec::instance(), JobRec::SlotWho::of(JobRec::SlotOwner::Menu),
                                                    JobRec::SlotLabel::Prep);
                            if (!path_ok) {
                                config->_oled->popup_msg("Path too long to run", 0);
                            } else if (!claim.held()) {
                                config->_oled->popup_msg("Machine busy", 3000);
                            } else {
                                start_menu_file(pathbuf, claim);
                            }
                        }
                    }
                    // act == None: nothing to do.
                } else if (strcmp(config->_oled->_menu->get_selected()->display_name, "Home") == 0) {
                    std::optional<JobRec::SlotClaim> claim;
                    if (!menu_claim(claim)) {
                        break;
                    }
                    if (config->getMachineType() == Machine::MachineType::EggBot) { // motor power toggle for EggBot only
                        // Clear calibration state when toggling motor lock
                        clearRcServoCalibration();

                        bool currently_disabled = config->_axes->motors_are_disabled();
                        config->_axes->set_disable(!currently_disabled);
                        config->_oled->refresh_display();
                    } else { // all other machines do homing cycle
                        Machine::Homing::run_cycles(Machine::Homing::AllCycles);
                        
                        // Wait for homing to complete
                        do {
                            protocol_execute_realtime();
                        } while (sys.state == State::Homing);
                        
                        // Execute startup scripts after homing, matching $H behavior
                        settings_execute_startup();
                    }

                // Jog command (Jog X, Jog Y, Jog Z - single letter after "Jog ")
                } else if (strlen(config->_oled->_menu->get_selected()->display_name) == 5 &&
                          strstr(config->_oled->_menu->get_selected()->display_name, "Jog ")) {

                    // Check if machine needs homing
                    if (!config->_axes->_homed && config->_axes->hasRealHomingCycles()) {
                        // Show homing choice menu (acts as modal popup over jogging menu)
                        config->_oled->_menu->go_to_homing_choice_menu();
                        
                    } else {

                        char axis = (strrchr(config->_oled->_menu->get_selected()->display_name, ' ') + 1)[0];

                        // Enter jogging mode if not active
                        if (config->_oled->get_jog_state() == JogState::Idle) {
                            config->_oled->set_jog_state(JogState::Scrolling);

                        // Exit jogging mode if press 
                        } else {
                            config->_oled->set_jog_state(JogState::Idle);
                        }
                    }

                // Factory Reset command
                } else if (strcmp(config->_oled->_menu->get_selected()->display_name, "Confirm Factory Reset") == 0) {
                    //config->_oled->popup_msg("Factory Reset Test!");
                    // Pairing is cleared first: a new device key (a new kid) is
                    // drawn and saved to both pairing slots with no devices,
                    // enforcing. On any non-Ok result stop here and let the user
                    // try again: either nothing was reset, or (a failed mirror
                    // write, StorageError) pairing alone was reset and the
                    // settings were not; repeating the reset finishes it.
                    // ($RST and $NVX never come here.)
                    // The menu claim is taken here and held through the
                    // pairing reset, settings_restore and the restart, and never
                    // released on success (the chip restarts): no job is admitted
                    // and no upload starts while settings are erased. A refused
                    // or failed reset leaves this scope (break), which releases it.
                    std::optional<JobRec::SlotClaim> claim;
                    if (!menu_claim(claim)) {
                        break;
                    }
                    {
                        Pairing::Tx pt = Pairing::service().resetForFactory(*claim);
                        if (pt != Pairing::Tx::Ok) {
                            config->_oled->popup_msg(Pairing::MenuText::txMessage(pt));
                            break;
                        }
                    }
                    // Restore settings to defaults
                    // A coordinate offset not persisted is logged (settings_restore);
                    // the restart goes ahead, and that offset may return after it.
                    (void)settings_restore(SettingsRestore::Wifi | SettingsRestore::Defaults | SettingsRestore::StartupLines | SettingsRestore::Parameters, true);  // the confirmed OLED menu is local

                    // Restart when done
                    ESP.restart();
                    while (1) {}
                } else if (strcmp(config->_oled->_menu->get_selected()->display_name, "Cancel Factory Reset") == 0) {
                    // Just treat this like a back button
                    config->_oled->_menu->exit_submenu();

                // Handle homing choice menu
                } else if (config->_oled->_menu->is_homing_choice_menu()) {
                    
                    if (strcmp(config->_oled->_menu->get_selected()->display_name, BACK_LABEL) == 0) {
                        // Return to jogging menu (parent set during menu initialization)
                        config->_oled->_menu->exit_submenu();
                        // Force clean redraw of jogging menu
                        config->_oled->clear();
                        config->_oled->refresh_display();
                        
                    } else if (strcmp(config->_oled->_menu->get_selected()->display_name, "Run Homing") == 0) {
                        std::optional<JobRec::SlotClaim> claim;
                        if (!menu_claim(claim)) {
                            break;
                        }
                        // Display "Homing..." message
                        config->_oled->popup_msg("Homing...", 0);
                        
                        // Start homing and block until complete
                        Machine::Homing::run_cycles(Machine::Homing::AllCycles);
                        do {
                            protocol_execute_realtime();
                        } while (sys.state == State::Homing);
                        
                        // Clear message and return to jogging menu
                        config->_oled->clear_popup();
                        config->_oled->_menu->exit_submenu();
                        // Force clean redraw of jogging menu
                        config->_oled->clear();
                        config->_oled->refresh_display();
                    }
                
                // Wifi commands
                } else if (strcmp(config->_oled->_menu->get_selected()->display_name, kWifiOnLabel) == 0) {
                    std::optional<JobRec::SlotClaim> claim;
                    if (!menu_claim(claim)) {
                        break;
                    }
                    // Only reachable when config->_wifiMode == -1 (user control)
                    // Persist the restored mode and reboot. In-session
                    // wifi_config.begin() exercises the bring-up leak path
                    // documented in ; rebooting brings WiFi up with a
                    // fresh heap.
                    const char* restoreMode = "STA>AP";  // default
                    switch (WebUI::wifi_on_mode->get()) {
                        case 1: restoreMode = "STA"; break;
                        case 2: restoreMode = "AP"; break;
                        case 3: restoreMode = "STA>AP"; break;
                    }
                    WebUI::wifi_mode->setStringValue((char*)restoreMode);
                    // Suspend the polling task before touching the OLED.
                    // The polling task runs on a different core
                    // (SUPPORT_TASK_CORE) and may concurrently call
                    // performDisplayUpdate() — without locks on the
                    // buffer or the I²C bus, two simultaneous I²C
                    // transmissions would interleave and garble the
                    // OLED. Suspending here gives the protocol task
                    // exclusive ownership of the buffer write + flush
                    // for the brief reboot window. No vTaskResume —
                    // we're rebooting, the task table is discarded. The
                    // arena lock is taken first (with_poller_suspended), so
                    // the poller is never suspended holding it.
                    with_poller_suspended([] {
                        config->_oled->popup_msg("Restarting to enable Wi-Fi", 0);
                        // Force the OLED buffer to the screen synchronously
                        // before reboot. SSD1306_I2C::display() only sets a
                        // dirty flag; the actual I²C push happens later in
                        // performDisplayUpdate(), called from the (now
                        // suspended) polling task. Flush here ourselves.
                        {
                            SSD1306_I2C* ssd1306 = static_cast<SSD1306_I2C*>(config->_oled->_oled);
                            if (ssd1306) {
                                ssd1306->flushNow();
                            }
                        }
                        ESP.restart();
                        while (1) {}
                    });
                } else if (strcmp(config->_oled->_menu->get_selected()->display_name, kWifiOffLabel) == 0) {
                    std::optional<JobRec::SlotClaim> claim;
                    if (!menu_claim(claim)) {
                        break;
                    }
                    // Save current mode for restore-on-toggle, if different
                    {
                        int8_t activeMode = (config->_wifiMode >= 0) ? config->_wifiMode : WebUI::wifi_mode->get();
                        if (activeMode != WebUI::wifi_on_mode->get()) {
                            const char* modeStr = "STA>AP";  // default
                            switch (activeMode) {
                                case 1: modeStr = "STA"; break;
                                case 2: modeStr = "AP"; break;
                                case 3: modeStr = "STA>AP"; break;
                            }
                            WebUI::wifi_on_mode->setStringValue((char*)modeStr);
                        }
                    }
                    // ( Stage 2) Fire-and-forget: the wifi_task tears down the
                    // servers at a safe point. NEVER block core-1 (this handler) on a
                    // parked WiFi socket op. The menu rebuild below is still guarded.
                    WebUI::wifi_config.requestEnd();

                    // Suspend the polling task while we modify menu data
                    // and write the popup buffer. The polling task runs on
                    // a different core (SUPPORT_TASK_CORE) and can race
                    // with rebuild_settings_menu (reading the doubly-linked
                    // list mid-modification) and popup_msg (writing the
                    // OLED buffer concurrently with show_menu). Same race
                    // protection the reboot branches use; paired with
                    // resume since we're not rebooting. The arena lock is
                    // taken before the suspension (with_poller_suspended).
                    with_poller_suspended([] {
                        if (config->_wifiMode == -1) {
                            // User control: persist to NVS
                            WebUI::wifi_mode->setStringValue((char*)"Off");
                        }
                        if (config->_oled && config->_oled->_menu) {
                            config->_oled->_menu->rebuild_settings_menu();
                        }
                        // popup_msg shown after rebuild so it returns to the updated menu
                        if (config->_wifiMode == -1) {
                            config->_oled->popup_msg("Wi-Fi off");
                        } else {
                            config->_oled->popup_msg("Wi-Fi off until restart");
                        }
                    });
                } else if (strcmp(config->_oled->_menu->get_selected()->display_name, kWifiRebootLabel) == 0) {
                    std::optional<JobRec::SlotClaim> claim;
                    if (!menu_claim(claim)) {
                        break;
                    }
                    // Suspend the polling task and flush synchronously
                    // (see comment in the kWifiOnLabel branch above).
                    with_poller_suspended([] {
                        config->_oled->popup_msg("Now Rebooting...", 0);
                        {
                            SSD1306_I2C* ssd1306 = static_cast<SSD1306_I2C*>(config->_oled->_oled);
                            if (ssd1306) {
                                ssd1306->flushNow();
                            }
                        }
                        ESP.restart();
                        while (1) {}
                    });
                // : completed-file marking toggle. Two labels, one per state.
                // Update the just-clicked entry's display_name in place rather than
                // calling rebuild_settings_menu() — the rebuild path resets selection
                // to position 0 and doesn't trigger an OLED redraw, so the displayed
                // menu stays stale until the encoder turn forces a refresh, at which
                // point it visibly jumps to the top of the list.
                } else if (strcmp(config->_oled->_menu->get_selected()->display_name,
                                  "\xE2\x9C\x93" " Completed files: ON") == 0) {
                    std::optional<JobRec::SlotClaim> claim;
                    if (!menu_claim(claim)) {
                        break;
                    }
                    completion_marking->setStringValue((char*)"OFF");
                    ListNodeType* sel = config->_oled->_menu->get_selected();
                    free(sel->display_name);
                    sel->display_name = strdup("\xE2\x9C\x93" " Completed files: OFF");
                    config->_oled->refresh_display(true);  // menu-only redraw
                } else if (strcmp(config->_oled->_menu->get_selected()->display_name,
                                  "\xE2\x9C\x93" " Completed files: OFF") == 0) {
                    std::optional<JobRec::SlotClaim> claim;
                    if (!menu_claim(claim)) {
                        break;
                    }
                    completion_marking->setStringValue((char*)"ON");
                    ListNodeType* sel = config->_oled->_menu->get_selected();
                    free(sel->display_name);
                    sel->display_name = strdup("\xE2\x9C\x93" " Completed files: ON");
                    config->_oled->refresh_display(true);  // menu-only redraw
                // : app control toggle. Same in-place relabel as the
                // completed-files toggle above.
                } else if (strcmp(config->_oled->_menu->get_selected()->display_name, kAppControlOnLabel) == 0) {
                    std::optional<JobRec::SlotClaim> claim;
                    if (!menu_claim(claim)) {
                        break;
                    }
                    api_v2_enable->setStringValue((char*)"ON");
                    ListNodeType* sel = config->_oled->_menu->get_selected();
                    // Replace the label only once the new one exists: a null
                    // display_name would crash the next strcmp against it.
                    if (char* label = strdup(kAppControlOffLabel)) {
                        free(sel->display_name);
                        sel->display_name = label;
                    }
                    config->_oled->refresh_display(true);  // menu-only redraw
                } else if (strcmp(config->_oled->_menu->get_selected()->display_name, kAppControlOffLabel) == 0) {
                    std::optional<JobRec::SlotClaim> claim;
                    if (!menu_claim(claim)) {
                        break;
                    }
                    api_v2_enable->setStringValue((char*)"OFF");
                    ListNodeType* sel = config->_oled->_menu->get_selected();
                    if (char* label = strdup(kAppControlOnLabel)) {
                        free(sel->display_name);
                        sel->display_name = label;
                    }
                    config->_oled->refresh_display(true);  // menu-only redraw
                } else if (config->_oled->_menu->selected_screensaver_index() >= 0) {
                    std::optional<JobRec::SlotClaim> claim;
                    if (!menu_claim(claim)) {
                        break;
                    }
                    config->_oled->_menu->set_screensaver_timeout_index(config->_oled->_menu->selected_screensaver_index());
                // : Next File Ordering submenu taps. Each option
                // appears under one of two display_name labels (chosen
                // "✓ Foo" vs. unchosen "   Foo" with 3-space pad);
                // the dispatch matches both forms. 3-space pad chosen
                // to x-align with the chosen form's left edge on the
                // OLED's proportional font. Strcmp targets must match
                // the labels in Menu.cpp exactly or the dispatch
                // fails to fire.
                } else if (strcmp(config->_oled->_menu->get_selected()->display_name, "   Oldest") == 0
                        || strcmp(config->_oled->_menu->get_selected()->display_name, "\xE2\x9C\x93 Oldest") == 0) {
                    std::optional<JobRec::SlotClaim> claim;
                    if (!menu_claim(claim)) {
                        break;
                    }
                    config->_oled->_menu->set_next_file_ordering_index(0);
                } else if (strcmp(config->_oled->_menu->get_selected()->display_name, "   Newest") == 0
                        || strcmp(config->_oled->_menu->get_selected()->display_name, "\xE2\x9C\x93 Newest") == 0) {
                    std::optional<JobRec::SlotClaim> claim;
                    if (!menu_claim(claim)) {
                        break;
                    }
                    config->_oled->_menu->set_next_file_ordering_index(1);
                } else if (strcmp(config->_oled->_menu->get_selected()->display_name, "   A \xE2\x86\x92 Z") == 0
                        || strcmp(config->_oled->_menu->get_selected()->display_name, "\xE2\x9C\x93 A \xE2\x86\x92 Z") == 0) {
                    std::optional<JobRec::SlotClaim> claim;
                    if (!menu_claim(claim)) {
                        break;
                    }
                    config->_oled->_menu->set_next_file_ordering_index(2);
                } else if (strcmp(config->_oled->_menu->get_selected()->display_name, "   Z \xE2\x86\x92 A") == 0
                        || strcmp(config->_oled->_menu->get_selected()->display_name, "\xE2\x9C\x93 Z \xE2\x86\x92 A") == 0) {
                    std::optional<JobRec::SlotClaim> claim;
                    if (!menu_claim(claim)) {
                        break;
                    }
                    config->_oled->_menu->set_next_file_ordering_index(3);
                // temp testing
                } else if (strcmp(config->_oled->_menu->get_selected()->display_name, "TEST") == 0) {

                    // draw some stuff on the right side of the menu area
                    //  note this kind of drawing would normally be done within OLED.cpp, not here.
                //    config->_oled->_oled->setColor(BLACK);
                //    config->_oled->_oled->fillRect(64, 15, 64, 64);
                //    config->_oled->_oled->setColor(WHITE);
                //    config->_oled->_oled->fillRect(68, 19, 56, 56);
                //    config->_oled->_oled->setColor(BLACK);
                //    config->_oled->_oled->fillRect(72, 23, 48, 48);
                //    config->_oled->_oled->setColor(WHITE);
                //    config->_oled->_oled->fillRect(76, 27, 40, 40);
                //    config->_oled->_oled->display();

                //    config->_oled->_oled->setColor(BLACK);
                //    config->_oled->_oled->fillRect(64, 15, 64, 64);
                //    config->_oled->_oled->setColor(WHITE);
                //    config->_oled->_oled->drawXbm(68, 18, 24, 24, settings_icon_bits);
                //    config->_oled->_oled->display();

                    config->_oled->show_home_layout();

                } else if (strcmp(config->_oled->_menu->get_selected()->display_name, "TEST2") == 0) {
                    config->_oled->popup_msg("Blah blahdee bla blah foobar quxbaazloremipsumdolorsitamat.", 0);

                } else if (strcmp(config->_oled->_menu->get_selected()->display_name, "Run Latest") == 0) {
                    // run most recent (mod date or just uploaded) gcode file; auto-homes if unhomed.
                    // : the start strips the completion prefix on re-run if present.
                    // Copy the std::string locally — get_recent_file_path() returns by value.
                    {
                        // Spec 2.7 step 1: the start's prep claim, before step 2.
                        JobRec::SlotClaim claim(JobRec::instance(), JobRec::SlotWho::of(JobRec::SlotOwner::Menu),
                                                JobRec::SlotLabel::Prep);
                        if (!claim.held()) {
                            config->_oled->popup_msg("Machine busy", 3000);
                            return;
                        }
                        std::string source_path = config->_oled->_menu->get_recent_file_path();
                        log_info("Passing path to InputFile from Run Latest: " << source_path);
                        start_menu_file(source_path.c_str(), claim);
                    }

                } else if (strcmp(config->_oled->_menu->get_selected()->display_name, "Run Again") == 0) {
                    // run gcode file that was just run, must be homed
                    if (config->_oled->_menu->get_completed_file_path().empty()) {
                        config->_oled->popup_msg("Previously run file not found");
                        log_info("Run Again file path was empty");
                    } else {
                        // Spec 2.7 step 1: the start's prep claim, before step 2.
                        JobRec::SlotClaim claim(JobRec::instance(), JobRec::SlotWho::of(JobRec::SlotOwner::Menu),
                                                JobRec::SlotLabel::Prep);
                        if (!claim.held()) {
                            config->_oled->popup_msg("Machine busy", 3000);
                            return;
                        }
                        // The protocol loop homes first if unhomed (spec 2.7 step 4). The remembered
                        // path is canonical ("/sd/..."), started as is (codex-verify #3).
                        std::string source_path = config->_oled->_menu->get_completed_file_path();
                        start_menu_file(source_path.c_str(), claim, JobRec::kNoMediaGen, StartFw::MenuPath::Canonical);
                    }

                } else if (strcmp(config->_oled->_menu->get_selected()->display_name,
                                  "Run Next (HOLD to skip)") == 0) {
                    // Ruling 4: a blind period the poller has not yet ended (a scan after an RSS
                    // download, a rename or a card edge) is waited out first, up to 500 ms in 10 ms
                    // polls; still blind after that, blind0 refuses the skip and the start below.
                    // Block-polling is safe here: the machine is idle on the postrun screen.
                    MediaGen::waitUntilSighted([] { delay_ms(10); }, 50);
                    // Ruling 12, K3: the card the next file is chosen on, read before it is chosen
                    // (compute_postrun_state reads the menu's table). A swap between choosing and
                    // the hold-skip's rename skips the rename.
                    const uint32_t gen0   = MediaGen::current();
                    const bool     blind0 = MediaGen::blind();
                    Menu::PostrunState st = config->_oled->_menu->compute_postrun_state();
                    if (!st.show_run_next || st.next_path.empty()) {
                        log_info("Run Next: no next file");
                    } else {
                        // Distinguish short press (launch) from long press (skip).
                        // Block-poll is safe here: the machine is idle on the postrun screen.
                        uint32_t threshold = millis() + config->_control->_long_press_ms;
                        while (config->_control->enter_pressed() && !time_reached(millis(), threshold)) {
                            delay_ms(10);
                        }
                        bool is_hold = time_reached(millis(), threshold);

                        if (is_hold) {
                            std::optional<JobRec::SlotClaim> claim;
                            if (!menu_claim(claim)) {
                                return;
                            }
                            // HOLD: skip the upcoming file by marking it skipped (✗, spec 9.1)
                            // without plotting it, through the one guarded mark rename
                            // (StartFw::mark): under the media lock and only on the card it was
                            // chosen on (gen0, spec 9.6); a blind choice refuses it. Never a
                            // clobber (ruling 2, Overwrite::Never): an existing ✗ copy refuses the
                            // skip. Run Next offers only unmarked files. The menu sync runs after
                            // the lock, inside the mark. Then a brief toast naming the skipped
                            // file, and the cooperative popup auto-clear restores the postrun
                            // screen.
                            std::string skip_path = st.next_path;
                            std::string skip_name = st.next_name;
                            // The one protocol-task scratch, never a local on its stack. The path is
                            // card-relative (SDFileTable::launchPath): qualified with the literal
                            // "/sd" mount, never through canonicalPath (codex-verify #3).
                            StartPrep::Work& s_skip = StartFw::loopWork();
                            const bool       canon =
                                StartPrep::cardPath(skip_path.c_str(), s_skip.spec.path, sizeof s_skip.spec.path);
                            s_skip.spec.fs        = JobRec::LaunchFs::Sd;
                            s_skip.spec.removed   = MarkKind::None;
                            s_skip.spec.media_gen = gen0;
                            StartPrep::MarkStep step = StartPrep::MarkStep::CardChanged;
                            if (!blind0 && canon) {
                                step = StartFw::mark(s_skip, MarkKind::Skipped);
                            }
                            if (step == StartPrep::MarkStep::Renamed) {
                                std::string toast = "Skipping (marking \xE2\x9C\x97):\n" + skip_name;
                                // Full-screen wipe (preserve_header=false) so the postrun top
                                // line ("Run Next (HOLD to skip)") doesn't linger above the
                                // centered toast. 3s so the skipped filename is readable.
                                config->_oled->popup_msg(toast, 3000, /*preserve_header=*/false);
                                // If skipping exhausted all remaining next files, drop the
                                // "Run Next" entry so the screen returns to the two-icon layout.
                                if (!config->_oled->_menu->compute_postrun_state().show_run_next) {
                                    config->_oled->_menu->rebuild_postrun_menu();
                                }
                            } else {
                                // Not skipped (the card changed, a blind period, an existing
                                // skipped copy, a failed rename, a path that does not fit):
                                // Run Next does not advance.
                                log_warn("Run Next: could not skip " << skip_path);
                                if (!blind0 && canon) {
                                    // A mark was attempted: log why it did not happen.
                                    StartFw::logMarkStep(s_skip.spec, s_skip.other, step);
                                }
                                // An existing skipped copy (Exists) is named as such.
                                const char* why = step == StartPrep::MarkStep::Exists ? "Already skipped:\n" : "Could not skip:\n";
                                config->_oled->popup_msg(why + skip_name, 3000, false);
                            }
                        } else {
                            // Short press: launch the next file under the start's prep claim
                            // (spec 2.7 step 1). It marks nothing (ruling 11). The protocol loop
                            // homes first if unhomed. Final review F3: only on the card the next
                            // file was chosen on (gen0; a swap during the press refuses busy), and
                            // never a choice made while card detection was blind.
                            if (blind0) {
                                log_info("Run Next: card changing; not started");
                                config->_oled->popup_msg("Machine busy", 3000);
                                return;
                            }
                            JobRec::SlotClaim claim(JobRec::instance(), JobRec::SlotWho::of(JobRec::SlotOwner::Menu),
                                                    JobRec::SlotLabel::Prep);
                            if (!claim.held()) {
                                config->_oled->popup_msg("Machine busy", 3000);
                                return;
                            }
                            std::string next_path = st.next_path;  // copy before launch
                            start_menu_file(next_path.c_str(), claim, gen0);
                        }
                    }

                } else if (strcmp(config->_oled->_menu->get_selected()->display_name, "Z Calibration Position") == 0) {
                    std::optional<JobRec::SlotClaim> claim;
                    if (!menu_claim(claim)) {
                        break;
                    }
                    // RC servo Z calibration for EggBot and WaterColorBot
                    // Note: This executes in State::Idle, so motion is already complete
                    if (rcServoZCal) {
                        // Exiting calibration - restore original position using machine coordinates
                        if (rcServoZOriginalPos > -99000.0f) {
                            char cmd[64];
                            snprintf(cmd, sizeof(cmd), "G53 G1 Z%.3f F1000", rcServoZOriginalPos);
                            gc_execute_line(cmd);
                            log_info("RC servo calibration exited, returning to Z" << rcServoZOriginalPos);
                        }
                        // Reset calibration state
                        clearRcServoCalibration();
                    } else {
                        // Entering calibration - save current Z position (machine coordinates)
                        // System is in State::Idle so position is stable
                        float* mpos = get_mpos();
                        rcServoZOriginalPos = mpos[Z_AXIS];  // Save machine Z position (replaces NAN)
                        log_info("RC servo calibration entered, saved position Z" << rcServoZOriginalPos);

                        // Move to calibration position based on machine type
                        if (config->getMachineType() == Machine::MachineType::EggBot) {
                            gc_execute_line((char*)"G1 Z8.75 F1000");
                        } else if (config->getMachineType() == Machine::MachineType::WaterColorBot) {
                            gc_execute_line((char*)"G1 Z6 F1000");
                        }
                        rcServoZCal = true;
                    }

                } else if (strcmp(config->_oled->_menu->get_selected()->display_name, "Draw Bounds") == 0) {
                    config->_oled->popup_msg("Feature in development");

                } else if (strcmp(config->_oled->_menu->get_selected()->display_name, "Update Firmware") == 0){ // Enter FW Menu from Settings menu
                    // Flashing::update_firmware_from_sdcard();
                    log_info("Is Settings Menu: " << config->_oled->_menu->is_settings_menu());
                    ListNodeType *selected_entry = config->_oled->_menu->get_selected();
                    if (selected_entry->child != NULL) {
                        log_info("Entering Firmware Menu");
                        config->_oled->_menu->enter_submenu();
                    } 
                } else if (strcmp(config->_oled->_menu->get_selected()->display_name, "Update Config File") == 0){ // Enter Config Menu from Settings menu
                    log_info("Is Settings Menu: " << config->_oled->_menu->is_settings_menu());
                    ListNodeType *selected_entry = config->_oled->_menu->get_selected();
                    if (selected_entry->child != NULL) {
                        log_info("Entering Config Menu");
                        config->_oled->_menu->enter_submenu();
                    } 
                } else if (strcmp(config->_oled->_menu->get_selected()->display_name, "Back To Run") == 0) {
                    // back button specifically from post-run menu, go back to run menu
                    config->_oled->_menu->return_to_run_menu();
                // Back button
                } else if (strcmp(config->_oled->_menu->get_selected()->display_name, BACK_LABEL) == 0) {
                    // Postrun menu Back resumes the SD arena browser at the pre-run directory
                    if (config->_oled->_menu->is_postrun_menu()) {
                        log_info("Postrun Back button - resuming arena browse");
                        config->_oled->_menu->resume_sd_browse();
                    } else {
                        config->_oled->_menu->exit_submenu();
                    }
                // Download file command if RSS menu
                } else if (config->_oled->_menu->is_rss_menu()) {
#ifdef ENABLE_WIFI
                    std::optional<JobRec::SlotClaim> claim;
                    if (!menu_claim(claim)) {
                        break;
                    }
                    WebUI::rssReader.download_file(config->_oled->_menu->get_selected()->path, config->_oled->_menu->get_selected()->display_name);
#endif
                // Catches remaining selections, including the main-menu "Browse Files" entry.
                } else {
                    config->_oled->_menu->enter_submenu();
                }
            }
            break;

        default: break;
    }
}

static int32_t pauseEndTime = 0;
static bool pauseActive = false;

// Reads the ultrasonic sensor and TODO
void protocol_read_ultrasonic() {

    // Bail if ultrasonic sensor not configured
    if (!config->_ultrasonic) return;

    // Process states if sensor active
    if (config->_ultrasonic->is_active()) {

        switch (sys.state) {

            // Ultrasonic sensor does nothing in these states
            case State::ConfigAlarm:
            case State::CheckMode:
            case State::Jog:
            case State::Homing:
            case State::Sleep:
            case State::SafetyDoor:
            case State::Alarm:
            case State::Idle:
                break;

            // Feedhold during a cycle if we're within the pause distance and start timer
            case State::Cycle:

                if (config->_ultrasonic->within_pause_distance()) {
                    protocol_send_event(&feedHoldEvent, false);
                    pauseActive = true;
                }
                break;

            // Resume from feedhold after a pause
            case State::Hold:

                // Once in HOLD, schedule pause for specified time unless already scheduled
                if (pauseActive && pauseEndTime == 0) {
                    pauseEndTime = usToEndTicks(config->_ultrasonic->get_pause_time_ms() * 1000);
                    // pauseEndTime 0 means that a resume is not scheduled. so if we happen to
                    // land on 0 as an end time, just push it back by one microsecond to get off 0.
                    if (pauseEndTime == 0) {
                        pauseEndTime = 1;
                    }

                // Check to see if we should resume from feedhold
                // If pauseEndTime is 0, no pause is pending.
                } else if (pauseActive && pauseEndTime && (getCpuTicks() - pauseEndTime) > 0) {
                    pauseEndTime = 0;

                    // Still have an object in the way, restart the timer
                    if (config->_ultrasonic->within_pause_distance()) {
                        pauseEndTime = usToEndTicks(config->_ultrasonic->get_pause_time_ms() * 1000);
                        // pauseEndTime 0 means that a resume is not scheduled. so if we happen to
                        // land on 0 as an end time, just push it back by one microsecond to get off 0.
                        if (pauseEndTime == 0) {
                            pauseEndTime = 1;
                        }
                        
                    // Otherwise, resume motion
                    } else {
                        pauseActive = false;
                        protocol_send_event(&cycleStartEvent);
                    }
                }
                break;

            default: break;
        }
    }
}

ArgEvent feedOverrideEvent { protocol_do_feed_override };
ArgEvent rapidOverrideEvent { protocol_do_rapid_override };
ArgEvent spindleOverrideEvent { protocol_do_spindle_override };
ArgEvent accessoryOverrideEvent { protocol_do_accessory_override };
ArgEvent limitEvent { protocol_do_limit };
ArgEvent cardDetectEvent { protocol_do_card_detect};

ArgEvent reportStatusEvent { (void (*)(void*))report_realtime_status };

NoArgEvent safetyDoorEvent { request_safety_door };
ArgEvent feedHoldEvent { protocol_do_feedhold };
NoArgEvent cycleStartEvent { protocol_do_cycle_start };
NoArgEvent cycleStopEvent { protocol_do_cycle_stop };
NoArgEvent motionCancelEvent { protocol_do_motion_cancel };
NoArgEvent sleepEvent { protocol_do_sleep };
NoArgEvent debugEvent { report_realtime_debug };
NoArgEvent enterEvent { protocol_do_enter };

// Only mc_reset() is permitted to set rtReset.
NoArgEvent resetEvent { mc_reset };

// The task protocol_main_loop runs on (third review, F1). protocol_init records
// it: it is called from setup() on the Arduino loopTask, the task loop() and so
// protocol_main_loop run on, and it creates event_queue, so no event can be
// dequeued anywhere before the handle is known. Written once, before
// start_polling creates the tasks that pump events off this task.
static TaskHandle_t protocolTask = nullptr;

// True on the protocol task. Unknown (null) counts as on it: nothing can be
// queued before protocol_init, and a handler that ran in place there would be
// exactly the behaviour before F1, never a control parked with no drain.
static bool onProtocolTask() {
    return protocolTask == nullptr || xTaskGetCurrentTaskHandle() == protocolTask;
}

bool protocol_on_protocol_task() {
    return onProtocolTask();
}

// The machine side of a dequeued API control (spec 5.3). The record side
// (apiCancel, apiPauseRequested before the hold) already ran inside
// runQueuedControl, against the record as it is now; anything no longer
// eligible (a resume into an M0, a token of an earlier job, a claim a reset
// released, a handle whose slot a newer claim holds) has effect None. The
// machine actions are the functions the realtime events run, called in place:
// this runs on the protocol task only (dispatchQueuedControl).
static void protocol_api_control_effect(ApiV2Rules::ControlEffect e) {
    using ApiV2Rules::ControlEffect;
    switch (e) {
        case ControlEffect::ClearPendingRun:
            // Nothing to do here: apiCancel's J15a ended the Accepted record and dropped its launch
            // in the same critical section (ruling 13), so the protocol loop opens nothing for it.
            break;
        case ControlEffect::Reset:
            // The realtime Ctrl-X path (resetEvent runs mc_reset), the one H1
            // captured on HW85. J16/J19a finish the record there. mc_reset only
            // raises rtReset; the reset runs later on this task, and its
            // protocol_reset -> onReset clears the control-effect gate, which
            // runQueuedControl leaves set after this act (third review, F2).
            mc_reset();
            break;
        case ControlEffect::FeedHold:
            // A decelerating hold now (sync=false), as M0 and
            // the soft limit request it. The realtime '!' uses sync=true, which
            // settles only after every queued planner block has run (H1
            // reconcile notes section 4).
            protocol_do_feedhold(reinterpret_cast<void*>(static_cast<intptr_t>(false)));
            break;
        case ControlEffect::CycleStart:
            // As the realtime cycle start (J14 follows), but only when it resumes now. A resume
            // that would be deferred (parking retract, spindle-stop override) is dropped: the
            // deferred start would run later, after an operator could have joined the hold.
            if (!protocol_api_cycle_start()) {
                log_info("API resume dropped: the hold is still parking or restoring");
            }
            break;
        case ControlEffect::None:
            break;
    }
}

// The apiControlEvent handler. Second review, B2: runQueuedControl holds the
// control-effect gate (no admission) from the identity-checked mutation until
// the act has returned, re-checks the token and state under the guard just
// before calling it, and clears the gate on every way out, a throw included,
// except after a Reset effect: mc_reset only raises rtReset, so that gate stands
// until the reset's onReset clears it (third review, F2).
// No lock is held across the act. Third review, F1: the event queue is also
// pumped from other tasks; there dispatchQueuedControl only marks the claim
// deferred and returns, and protocol_handle_events runs it on this task.
static void protocol_do_api_control(void* arg) {
    ApiV2Rules::dispatchQueuedControl(
        JobRec::instance(), static_cast<int>(reinterpret_cast<intptr_t>(arg)), onProtocolTask(), protocol_api_control_effect);
}
ArgEvent apiControlEvent { protocol_do_api_control };

// The API start's unlock (the unlock rule, ledger M50), on this task: the start on wifi_task
// opened the request, posted apiUnlockEvent and waits for it (ApiUnlockHandshake.h). The claim
// comes first: a request the start already abandoned, or a stale one, does nothing. Then the
// start's decision is re-checked as it is now: still Alarm, and the most recent record still the
// one the start decided on, eligible, with the unlock armed (read under the record lock). A reset
// or an alarm since disarms it (onReset, onAlarm). The start holds its operation slot claim for
// the whole wait; nothing here takes the slot. The record copy is static: about 300 bytes, never
// a local on this task's stack.
static void protocol_service_api_unlock(uint32_t seq) {
    ApiUnlock::Handshake& h     = ApiUnlock::instance();
    uint32_t              asked = 0;
    if (!h.claim(seq, asked)) {
        return;
    }
    static JobRec::Record s_rec;
    bool                  eligible = false;
    const bool            have     = ApiV2Rules::snapshotStartRecord(JobRec::instance(), s_rec, eligible);
    bool                  unlocked = false;
    if (ApiUnlock::shouldUnlock(sys.state == State::Alarm, have, eligible, s_rec.seq, asked)) {
        unlocked = alarm_unlock() == Error::Ok && sys.state == State::Idle;
    }
    h.finish(seq, unlocked);
}

// The apiUnlockEvent handler. arg = the request's sequence number. The event queue is also
// pumped from other tasks (see protocol_do_api_control): there the request is only deferred,
// and protocol_handle_events serves it on this task, before anything dequeued after it.
static void protocol_do_api_unlock(void* arg) {
    const uint32_t seq = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(arg));
    if (!onProtocolTask()) {
        ApiUnlock::instance().defer(seq);
        return;
    }
    protocol_service_api_unlock(seq);
}
ArgEvent apiUnlockEvent { protocol_do_api_unlock };

// The problem is that report_realtime_status needs a channel argument
// Event statusReportEvent { protocol_do_status_report(XXX) };

xQueueHandle event_queue;

void protocol_init() {
    protocolTask  = xTaskGetCurrentTaskHandle();  // F1: setup() runs on loopTask, as protocol_main_loop
    event_queue   = xQueueCreate(10, sizeof(EventItem));
    message_queue = xQueueCreate(10, sizeof(LogMessage));
    g_last_emitted_token      = nullptr;  //  no stale token across reset
    g_last_state_heartbeat_ms = 0;
}

void IRAM_ATTR protocol_send_event_from_ISR(Event* evt, void* arg) {
    EventItem item { evt, arg };
    xQueueSendFromISR(event_queue, &item, NULL);
}
void protocol_send_event(Event* evt, void* arg) {
    EventItem item { evt, arg };
    xQueueSend(event_queue, &item, 0);
}
bool protocol_send_event_checked(Event* evt, void* arg) {
    EventItem item { evt, arg };
    return xQueueSend(event_queue, &item, 0) == pdTRUE;
}
void protocol_handle_events() {
    // F1: the API controls a pump on another task deferred, oldest first, before
    // anything dequeued after them. Every protocol-task pass reaches this: the
    // main loop's protocol_execute_realtime, and every loop on this task that
    // pumps it (buffer sync, dwell, hold, homing, the hard-limit alarm wait).
    // Off this task nothing is drained: the pump there only defers.
    if (JobRec::instance().hasDeferredControls() && onProtocolTask()) {
        ApiV2Rules::drainDeferredControls(JobRec::instance(), protocol_api_control_effect);
    }
    // F5: a macro trigger a pump on another task deferred runs here, on this task only.
    if (onProtocolTask()) {
        run_deferred_macros();
    }
    // The API start's unlock a pump on another task deferred (protocol_do_api_unlock): on this
    // task only, before anything dequeued after it.
    if (onProtocolTask()) {
        if (const uint32_t seq = ApiUnlock::instance().takeDeferred()) {
            protocol_service_api_unlock(seq);
        }
    }
    EventItem item;
    while (xQueueReceive(event_queue, &item, 0)) {
        //log_debug("event");
        item.event->run(item.arg);
    }
}
