// Copyright (c) 2011-2016 Sungeun K. Jeon for Gnea Research LLC
// Copyright (c) 2009-2011 Simen Svale Skogsrud
// Copyright (c) 2018 -	Bart Dring
// Use of this source code is governed by a GPLv3 license that can be found in the LICENSE file.

#pragma once

/*
  Stepper.h - stepper motor driver: executes motion plans of planner.c using the stepper motors
*/

#include "EnumItem.h"
#include "SpindleDatatypes.h"
#include "GCode.h"
#include "Planner.h"

#include <cstdint>

#ifdef PAUSESIM
// Host simulator only (env:pausesim): lets a test read the segment-prep state.
// Definition lives in StepperPrivate.h; forward-declared here so the accessor
// below needs no extra include. Compiled out of firmware.
struct st_prep_t;
#endif

namespace Stepper {
    void init();

    bool pulse_func();

    // Enable steppers, but cycle does not start unless called by motion control or realtime command.
    void wake_up();

    // Stops stepping and disables stepper (not ISR-safe)
    void go_idle();

    // Stops stepping (ISR-safe)
    void stop_stepping();

    // Reset the stepper subsystem variables
    void reset();

    // Changes the run state of the step segment buffer to execute the special parking motion.
    void parking_setup_buffer();

    // Restores the step segment buffer to the normal run state after a parking motion.
    void parking_restore_buffer();

    // Reloads step segment buffer. Called continuously by realtime execution system.
    void prep_buffer();

    // Called by planner_recalculate() when the executing block is updated by the new plan.
    bool update_plan_block_parameters();

    // Called by realtime status reporting if realtime rate reporting is enabled in config.h.
    float get_realtime_rate();

    extern uint32_t isr_count;

#ifdef PAUSESIM
    // Host simulator only: read-only view of the file-static segment prep state.
    const st_prep_t& debug_prep();
    // Host simulator only: no segment executing and none buffered. A NULL
    // exec_segment alone is not idle: prepped segments wait in the ring until
    // the ISR pops them. The coordinate-write recorder reads it.
    bool debug_is_idle();
    // Host simulator only: segments published to the ISR with n_step == 0.
    extern uint32_t debug_zero_step_segments;
#endif
}
