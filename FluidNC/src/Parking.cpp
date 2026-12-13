// Copyright (c) 2022 - Mitch Bradley
// Use of this source code is governed by a GPLv3 license that can be found in the LICENSE file.

#include "Parking.h"
#include "System.h"                 // sys
#include "Stepper.h"                // Stepper::
#include "Machine/MachineConfig.h"  // config
#include "Spindles/Spindle.h"       // spindle
#ifdef PAUSESIM
#    include "../hostsim/host_protocol.h"  // hostsim::g_phase (host simulator only)
#endif

// Plans and executes the single special motion case for parking. Independent of main planner buffer.
// NOTE: Uses the always free planner ring buffer head to store motion parameters for execution.
void Parking::moveto(float* target) {
    //  Skip parking motion only for the M0/M1 program hold itself, not for a
    // user feedhold that lands while M0 is still draining the buffer.
    if (sys.programHold) {
        return;
    }
    if (sys.abort) {
        return;  // Block during abort.
    }
    log_debug("MOVE: target position =\t[ " << target[0] << " " << target[1] << " " << target[2] << " ]");

    if (plan_buffer_line(target, &plan_data)) {
        sys.parkingInProgress = true;  // Mark parking in progress
        sys.step_control.executeSysMotion = true;
        sys.step_control.endMotion        = false;  // Allow parking motion to execute, if feed hold is active.
        Stepper::parking_setup_buffer();            // Setup step segment buffer for special parking motion case
        Stepper::prep_buffer();
        Stepper::wake_up();
        do {
            protocol_exec_rt_system();
            if (sys.abort) {
                sys.parkingInProgress = false;  // Clear flag on abort
                return;
            }
        } while (sys.step_control.executeSysMotion);
        Stepper::parking_restore_buffer();  // Restore step segment buffer to normal run state.
        sys.parkingInProgress = false;  // Clear flag when parking motion completes
    } else {
        sys.parkingInProgress = false;  // Clear flag if planning not executed
        
        // Check if planning returned false because no motion was needed
        float delta_x = target[0] - get_mpos()[0];
        float delta_y = target[1] - get_mpos()[1]; 
        float delta_z = target[2] - get_mpos()[2];
        
        if (abs(delta_x) < 0.001 && abs(delta_y) < 0.001 && abs(delta_z) < 0.001) {
        } else {
        }
        
        sys.step_control.executeSysMotion = false;
        protocol_exec_rt_system();
    }
}

bool Parking::can_park() {
    if (!_enable) {
        return false;
    }
    if (spindle->isRateAdjusted()) {
        // No parking in Laser mode
        return false;
    }
    if (bitnum_is_false(Machine::Axes::homingMask, _axis)) {
        // No parking without homing
        return false;
    }
    if (!config->_enableParkingOverrideControl) {
        // _enableParkingOverrideControl adds M56 whereby you can
        // disable parking via GCode.  If that feature is not present,
        // parking is enabled subject to the preceding tests.
        return true;
    }
    // If the M56 feature is present, M56 controls the value
    // of sys.override_ctrl, thus letting you disable parking
    // by saying M56 P0
    return sys.override_ctrl == Override::ParkingMotion;
}

void Parking::setup() {
    // Initialize parking local variables
    retract_waypoint = _pullout;
    memset(&plan_data, 0, sizeof(plan_line_data_t));
    plan_data.motion                = {};
    plan_data.motion.systemMotion   = 1;
    plan_data.motion.noFeedOverride = 1;
    plan_data.line_number           = PARKING_MOTION_LINE_NUMBER;
    plan_data.is_jog                = false;
    block                           = plan_get_current_block();

    if (block) {
        saved_coolant       = block->coolant;
        saved_spindle       = block->spindle;
        saved_spindle_speed = block->spindle_speed;
    } else {
        saved_coolant       = gc_state.modal.coolant;
        saved_spindle       = gc_state.modal.spindle;
        saved_spindle_speed = gc_state.spindle_speed;
    }
}

void Parking::set_target() {
    copyAxes(parking_target, get_mpos());
}

void Parking::park(bool restart) {
    // Clear any stale deferred pause request
    sys.deferredPauseRequest = false;

#ifdef DEBUG_PARK_DIAG
    logState("park-entry");  //  diagnostic (dev builds only)
#endif

    log_debug("PARK: INITIAL position =\t[ " << get_mpos()[0] << " " << get_mpos()[1] << " " << get_mpos()[2] << " ]");

    if (!restart) {
        // Get current position and store restore location and spindle retract waypoint.
        copyAxes(restore_target, parking_target);
        // (HC-09) Absolute, not +=: after an unpark() in the same suspend the
        // waypoint already holds restore + pullout, not the bare pullout.
        retract_waypoint = restore_target[_axis] + _pullout;
        retract_waypoint = MIN(retract_waypoint, _target_mpos);
    }

    if (can_park() && parking_target[_axis] < _target_mpos) {
        // Retract spindle by pullout distance. Ensure retraction motion moves away from
        // the workpiece and waypoint motion doesn't exceed the parking target location.
        if (parking_target[_axis] < retract_waypoint) {
            log_debug("Parking pullout");
            parking_target[_axis]   = retract_waypoint;
            plan_data.feed_rate     = _pullout_rate;
            plan_data.coolant       = saved_coolant;
            plan_data.spindle       = saved_spindle;
            plan_data.spindle_speed = saved_spindle_speed;
#ifdef PAUSESIM
            const hostsim::Phase saved_phase = hostsim::g_phase;  // nests inside M0Hold
            hostsim::g_phase                 = hostsim::Phase::Retract;
#endif
            moveto(parking_target);
#ifdef PAUSESIM
            hostsim::g_phase = saved_phase;
#endif
        }

        // NOTE: Clear accessory state after retract and after an aborted restore motion.
        plan_data.spindle               = SpindleState::Disable;
        plan_data.coolant               = {};
        plan_data.motion                = {};
        plan_data.motion.systemMotion   = 1;
        plan_data.motion.noFeedOverride = 1;
        plan_data.spindle_speed         = 0.0;

        log_debug("Spin down");
        spindle->spinDown();
        report_ovr_counter = 0;  // Set to report change immediately

        // Execute fast parking retract motion to parking target location.
        if (parking_target[_axis] < _target_mpos) {
            parking_target[_axis] = _target_mpos;
            plan_data.feed_rate   = _rate;
#ifdef PAUSESIM
            const hostsim::Phase saved_phase = hostsim::g_phase;  // nests inside M0Hold
            hostsim::g_phase                 = hostsim::Phase::Retract;
#endif
            moveto(parking_target);  //NOTE: This breaks immediate parking
#ifdef PAUSESIM
            hostsim::g_phase = saved_phase;
#endif
        }
    } else {
        log_debug("Spin down only");
#ifdef DEBUG_PARK_DIAG
        logState("park-no-retract");  //  retract skipped — capture why (dev builds only)
#endif
        // Parking motion not possible. Just disable the spindle and coolant.
        // NOTE: Laser mode does not start a parking motion to ensure the laser stops immediately.
        spindle->spinDown();
        config->_coolant->off();
        report_ovr_counter = 0;  // Set to report changes immediately
    }

    log_debug("PARK: parking target =\t[ " << parking_target[0] << " " << parking_target[1] << " " << parking_target[2] << " ]");
    log_debug("PARK: restore target =\t[ " << restore_target[0] << " " << restore_target[1] << " " << restore_target[2] << " ]");
}
void Parking::unpark(bool restart) {

    log_debug("UNPARK: restore target =\t[ " << restore_target[0] << " " << restore_target[1] << " " << restore_target[2] << " ]");

    // Execute fast restore motion to the pull-out position. Parking requires homing enabled.
    // NOTE: State is will remain DOOR, until the de-energizing and retract is complete.
    if (can_park()) {
        // Recalculate correct retract position
        if (!restart) {
            retract_waypoint = restore_target[_axis] + _pullout;
            retract_waypoint = MIN(retract_waypoint, _target_mpos);
        }

        // Check if we need to move to pull-out position (only if we're above it)
        if (get_mpos()[_axis] > retract_waypoint) {
            log_debug("Parking return to pullout position");
            parking_target[_axis] = retract_waypoint;
            plan_data.feed_rate   = _rate;
#ifdef PAUSESIM
            const hostsim::Phase saved_phase = hostsim::g_phase;  // nests inside M0Hold
            hostsim::g_phase                 = hostsim::Phase::Unpark;
#endif
            moveto(parking_target);
#ifdef PAUSESIM
            hostsim::g_phase = saved_phase;
#endif
        }
    }

    // Delayed Tasks: Restart spindle and coolant, delay to power-up, then resume cycle.
    if (gc_state.modal.spindle != SpindleState::Disable) {
        // Block if safety door re-opened during prior restore actions.
        if (!restart) {
            if (spindle->isRateAdjusted()) {
                // When in laser mode, defer turn on until cycle starts
                sys.step_control.updateSpindleSpeed = true;
            } else {
                log_debug("Spin up");
                restore_spindle();
                report_ovr_counter = 0;  // Set to report change immediately
            }
        }
    }
    if (gc_state.modal.coolant.Flood || gc_state.modal.coolant.Mist) {
        // Block if safety door re-opened during prior restore actions.
        if (!restart) {
            restore_coolant();
            report_ovr_counter = 0;  // Set to report change immediately
        }
    }

    // Execute slow plunge motion from pull-out position to resume position.
    if (can_park()) {
        // Block if safety door re-opened during prior restore actions.
        if (!restart) {
            log_debug("Parking restore original state");
            // Whether or not a retraction happened, returning to the original
            // position should be valid, whether it moves or not.
            plan_data.feed_rate     = _pullout_rate;
            plan_data.spindle       = saved_spindle;
            plan_data.coolant       = saved_coolant;
            plan_data.spindle_speed = saved_spindle_speed;
#ifdef PAUSESIM
            const hostsim::Phase saved_phase = hostsim::g_phase;  // nests inside M0Hold
            hostsim::g_phase                 = hostsim::Phase::Unpark;
#endif
            moveto(restore_target);
#ifdef PAUSESIM
            hostsim::g_phase = saved_phase;
#endif
        }
    }
}

void Parking::restore_spindle() {
    spindle->setState(saved_spindle, saved_spindle_speed);
}

void Parking::restore_coolant() {
    config->_coolant->set_state(saved_coolant);
}

void Parking::group(Configuration::HandlerBase& handler) {
    handler.item("enable", _enable);
    handler.item("axis", _axis, axisType);
    handler.item("target_mpos_mm", _target_mpos);
    handler.item("rate_mm_per_min", _rate);
    handler.item("pullout_distance_mm", _pullout, 0, 3e38);
    handler.item("pullout_rate_mm_per_min", _pullout_rate);
    handler.item("park_on_feedhold", _park_on_feedhold);
}

void Parking::afterParse() {
    // Capture the config-authority parking target so a job-boundary restore
    // can wipe any (Park Height:) comment override . Re-runs on config
    // reload, so an intentional config change becomes the new baseline.
    _targetMposConfig = _target_mpos;
}

void Parking::restoreJobDefault() {
    // Wipe any (Park Height:) g-code comment override back to the config value,
    // so a prior job's park height cannot leak into the next job's user-feedhold
    // retract ( D2b). Mirrors Axes::restoreJobDefaults() for acceleration.
    if (_target_mpos != _targetMposConfig) {
        _target_mpos = _targetMposConfig;
        log_info("Parking target_mpos restored to config default " << _targetMposConfig);
    }
}

#ifdef DEBUG_PARK_DIAG
void Parking::logState(const char* tag) {
    //  Dev-only pause/park diagnostic — compiled out of production
    // firmware (DEBUG_PARK_DIAG is defined only in the wifi_s3_debug env, not in
    // public wifi_s3). It shows WHY a retract did or did not happen: C2
    // (target_mpos wrong) shows in the guard values; C3 (knob path never reaches
    // park) shows by which tags appear. log_warn (not log_info) because the
    // runtime message level filters INFO/DBG and would drop it.
    log_warn("PARK-DIAG " << tag << " enable=" << _enable << " park_on_feedhold=" << _park_on_feedhold
                          << " axis=" << _axis << " target_mpos=" << _target_mpos
                          << " target_cfg=" << _targetMposConfig << " mpos=" << get_mpos()[_axis]
                          << " can_park=" << can_park() << " guard(mpos<target)=" << (get_mpos()[_axis] < _target_mpos));
}
#endif  // DEBUG_PARK_DIAG
