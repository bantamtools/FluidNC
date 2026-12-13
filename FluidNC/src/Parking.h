// Copyright (c) 2022 -	Mitch Bradley
// Use of this source code is governed by a GPLv3 license that can be found in the LICENSE file.

#pragma once

#include "Configuration/HandlerBase.h"
#include "Configuration/Configurable.h"

#include "GCode.h"         // CoolantState etc
#include "Planner.h"       // plan_line_data_t
#include "Machine/Axes.h"  // axisType

#include <cstdint>

class Parking : public Configuration::Configurable {
private:
    // Configuration
    bool  _enable           = false;
    float _pullout          = 5.0;
    float _rate             = 800.0;
    float _pullout_rate     = 250.0;
    int   _axis             = 2;  // Default to Z
    bool  _park_on_feedhold = false;

    // Config-authority copy of _target_mpos, captured in afterParse(), so a
    // job-boundary restore can wipe any (Park Height:) g-code comment override.
    // Mirrors Axis::_accelerationConfig .
    float _targetMposConfig = -5.0;

    // local variables
    float parking_target[MAX_N_AXIS];
    float restore_target[MAX_N_AXIS];
    float retract_waypoint;

    CoolantState saved_coolant;
    SpindleState saved_spindle;
    SpindleSpeed saved_spindle_speed;

    plan_line_data_t plan_data;

    plan_block_t* block;

    void moveto(float* target);

    bool can_park();

public:
    Parking() {}

    // Config item pulled to public so we can change it dynamically
    float _target_mpos      = -5.0;

    void setup();       // Called when suspend start
    void set_target();  // Called when motion has stopped after suspend

    void restore_spindle();  // Restores spindle state upon resume
    void restore_coolant();  // Restores coolant state upon resume

    void park(bool restart);
    void unpark(bool restart);

    bool park_on_feedhold() { return _park_on_feedhold; };

#ifdef PAUSESIM
    // Host simulator only: set config fields without the YAML parser, and read
    // the private targets. Compiled out of firmware.
    void hostsim_configure(bool enable, int axis, float target_mpos, float pullout, float rate, bool park_on_feedhold) {
        _enable           = enable;
        _axis             = axis;
        _target_mpos      = target_mpos;
        _targetMposConfig = target_mpos;
        _pullout          = pullout;
        _rate             = rate;
        _pullout_rate     = rate;
        _park_on_feedhold = park_on_feedhold;
    }
    const float* hostsim_restore_target() const { return restore_target; }
    const float* hostsim_parking_target() const { return parking_target; }
    float        hostsim_retract_waypoint() const { return retract_waypoint; }
#endif

    // Configuration handlers.
    void group(Configuration::HandlerBase& handler) override;
    void afterParse() override;   // captures _targetMposConfig 
    void restoreJobDefault();     // resets _target_mpos to _targetMposConfig at job end 
#ifdef DEBUG_PARK_DIAG
    void logState(const char* tag);   //  pause/park diagnostic (dev builds only)
#endif

    ~Parking() = default;
};
