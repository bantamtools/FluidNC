// Copyright (c) 2021 -  Stefan de Bruijn
// Copyright (c) 2021 -  Mitch Bradley
// Use of this source code is governed by a GPLv3 license that can be found in the LICENSE file.

#pragma once

#include "../Configuration/Configurable.h"
#include "Axis.h"
#include "../EnumItem.h"

#include <atomic>
#include <cstdint>

namespace MotorDrivers {
    class MotorDriver;
}

namespace Machine {
    class Axes : public Configuration::Configurable {
        bool _switchedStepper = false;

        // Requested-disable bit per axis (bit N = axis N), written by both
        // set_disable() overloads. It records what was last REQUESTED, not
        // measured driver power. Starts all-disabled (safe default).
        // A 32-bit atomic so the IRAM_ATTR setters never call a libatomic
        // helper; read by the OLED on the polling task.
        std::atomic<uint32_t> _disabledAxes { 0xFFFFFFFFu };
        static_assert(std::atomic<uint32_t>::is_always_lock_free, "_disabledAxes must be lock-free");

        // Drives one axis's motor drivers without touching _disabledAxes.
        void set_axis_drivers_disable(int axis, bool disable);

    public:
        static constexpr const char* _names = "XYZABC";

        Axes();

        // Bitmasks to collect information about axes that have limits and homing
        static MotorMask posLimitMask;
        static MotorMask negLimitMask;
        static MotorMask homingMask;
        static MotorMask limitMask;
        static MotorMask motorMask;

        inline char axisName(int index) { return index < MAX_N_AXIS ? _names[index] : '?'; }  // returns axis letter

        static inline size_t    motor_bit(size_t axis, size_t motor) { return motor ? axis + 16 : axis; }
        static inline AxisMask  motors_to_axes(MotorMask motors) { return (motors & 0xffff) | (motors >> 16); }
        static inline MotorMask axes_to_motors(AxisMask axes) { return axes | (axes << 16); }

        Pin _sharedStepperDisable;
        Pin _sharedStepperReset;

        bool _homed = false;

        int   _numberAxis = 0;
        Axis* _axis[MAX_N_AXIS];

        // Some small helpers to find the axis index and axis motor number for a given motor. This
        // is helpful for some motors that need this info, as well as debug information.
        size_t findAxisIndex(const MotorDrivers::MotorDriver* const motor) const;
        size_t findAxisMotor(const MotorDrivers::MotorDriver* const motor) const;

        inline bool hasHardLimits() const {
            for (int axis = 0; axis < _numberAxis; ++axis) {
                auto a = _axis[axis];

                for (int motor = 0; motor < Axis::MAX_MOTORS_PER_AXIS; ++motor) {
                    auto m = a->_motors[motor];
                    if (m && m->_hardLimits) {
                        return true;
                    }
                }
            }
            return false;
        }

        void init();

        // These are used during homing cycles.
        // The return value is a bitmask of axes that can home
        MotorMask set_homing_mode(AxisMask homing_mask, bool isHoming);

        void set_disable(int axis, bool disable);
        void set_disable(bool disable);
        void step(uint8_t step_mask, uint8_t dir_mask);
        void unstep();
        void config_motors();
        void set_unhomed(){ _homed = false; };
        bool hasRealHomingCycles() const;

        std::string maskToNames(AxisMask mask);
        bool        namesToMask(const char* names, AxisMask& mask);

        std::string motorMaskToNames(MotorMask mask);

        // Motor state query: true when every axis that has a real motor was
        // last requested disabled (globally or per axis via $MD=<axes>).
        // Axes without a real motor (placeholders) are ignored; a mixed state
        // reports false. Before Motor::init() fills motorMask this is true.
        bool motors_are_disabled() const {
            uint32_t real = motors_to_axes(motorMask) & ((1u << _numberAxis) - 1);
            return (_disabledAxes.load(std::memory_order_relaxed) & real) == real;
        }

        // Configuration helpers:
        void group(Configuration::HandlerBase& handler) override;
        void afterParse() override;

        // Soft-limit configuration entry points called by gcode comment parser
        // (Media{X,Y}{Min,Max,Off} family). Values are in machine coords (G53);
        // writes go to the dedicated _softMin / _softMax fields on each Axis.
        // See internal tracker.
        void setSoftLimitMin(int axis, float value);
        void setSoftLimitMax(int axis, float value);
        void disableSoftLimits(int axis);

        // Reset every axis to its config-defined state, wiping any in-job
        // g-code comment overrides (Media* soft limits and (Accel) acceleration).
        // Called at M2/M30 and at mc_reset's late-reset hook so overrides do not
        // leak into the next job.
        void restoreJobDefaults();

        ~Axes();
    };
}
extern EnumItem axisType[];
