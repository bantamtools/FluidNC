#include "Axes.h"

#include <cmath>
#include <limits>

#include "../Motors/MotorDriver.h"
#include "../Motors/NullMotor.h"
#include "../Config.h"
#include "../MotionControl.h"
#include "../Stepper.h"     // stepper_id_t
#include "MachineConfig.h"  // config->
#include "../Limits.h"

EnumItem axisType[] = { { 0, "X" }, { 1, "Y" }, { 2, "Z" }, { 3, "A" }, { 4, "B" }, { 5, "C" }, EnumItem(0) };

namespace Machine {
    MotorMask Axes::posLimitMask = 0;
    MotorMask Axes::negLimitMask = 0;
    MotorMask Axes::homingMask   = 0;
    MotorMask Axes::limitMask    = 0;
    MotorMask Axes::motorMask    = 0;

    Axes::Axes() : _axis() {
        for (int i = 0; i < MAX_N_AXIS; ++i) {
            _axis[i] = nullptr;
        }
    }

    void Axes::init() {
        log_info("Axis count " << config->_axes->_numberAxis);

        if (_sharedStepperDisable.defined()) {
            _sharedStepperDisable.setAttr(Pin::Attr::Output);
            _sharedStepperDisable.report("Shared stepper disable");
        }

        if (_sharedStepperReset.defined()) {
            _sharedStepperReset.setAttr(Pin::Attr::Output | Pin::Attr::InitialOn);
            _sharedStepperReset.on();
            _sharedStepperReset.report("Shared stepper reset");
        }

        // certain motors need features to be turned on. Check them here
        for (size_t axis = X_AXIS; axis < _numberAxis; axis++) {
            auto a = _axis[axis];
            if (a) {
                log_info("Axis " << axisName(axis) << " (" << limitsMinPosition(axis) << "," << limitsMaxPosition(axis) << ")");
                a->init();
            }
        }

        // clear homing flag
        _homed = false;

        config_motors();
    }

    void IRAM_ATTR Axes::set_axis_drivers_disable(int axis, bool disable) {
        for (int motor = 0; motor < Axis::MAX_MOTORS_PER_AXIS; motor++) {
            auto m = _axis[axis]->_motors[motor];
            if (m) {
                m->_driver->set_disable(disable);
            }
        }
    }

    void IRAM_ATTR Axes::set_disable(int axis, bool disable) {
        set_axis_drivers_disable(axis, disable);
        if (disable) {
            _disabledAxes.fetch_or(1u << axis, std::memory_order_relaxed);
        } else {
            _disabledAxes.fetch_and(~(1u << axis), std::memory_order_relaxed);
        }
    }

    void IRAM_ATTR Axes::set_disable(bool disable) {
        // One store, so readers never see a per-axis intermediate state.
        _disabledAxes.store(disable ? 0xFFFFFFFFu : 0u, std::memory_order_relaxed);

        for (int axis = 0; axis < _numberAxis; axis++) {
            set_axis_drivers_disable(axis, disable);
        }

        _sharedStepperDisable.synchronousWrite(disable);
    }

    // Put the motors in the given axes into homing mode, returning a
    // mask of which motors can do homing.
    MotorMask Axes::set_homing_mode(AxisMask axisMask, bool isHoming) {
        MotorMask motorsCanHome = 0;

        for (size_t axis = X_AXIS; axis < _numberAxis; axis++) {
            if (bitnum_is_true(axisMask, axis)) {
                auto a = _axis[axis];
                if (a != nullptr) {
                    for (size_t motor = 0; motor < Axis::MAX_MOTORS_PER_AXIS; motor++) {
                        auto m = _axis[axis]->_motors[motor];
                        if (m) {
                            m->unblock();
                            if (m->_driver->set_homing_mode(isHoming)) {
                                set_bitnum(motorsCanHome, motor_bit(axis, motor));
                            }
                        }
                    }
                }
            }
        }

        return motorsCanHome;
    }

    void IRAM_ATTR Axes::step(uint8_t step_mask, uint8_t dir_mask) {
        auto n_axis = _numberAxis;
        //log_info("motors_set_direction_pins:0x%02X", onMask);

        // Write the direction pins on every step. Caching the last mask and
        // skipping the write when it matches would make that cache a software
        // shadow of the hardware with nothing keeping the two in agreement:
        // init_step_dir_pins() re-establishes the pins without touching such a
        // cache, after which a move whose direction matched the stale value
        // would skip the write and drive the axis the wrong way.
        //
        // The cost is bounded. maxPulsesPerSec() computes the rate ceiling as
        // 1000000 / (2 * pulse_us + dir_delay_us), already assuming the
        // direction delay is paid on every pulse, so writing every step
        // matches the timing model the config validator enforces.
        for (int axis = X_AXIS; axis < n_axis; axis++) {
            bool thisDir = bitnum_is_true(dir_mask, axis);

            for (size_t motor = 0; motor < Axis::MAX_MOTORS_PER_AXIS; motor++) {
                auto m = _axis[axis]->_motors[motor];
                if (m) {
                    m->_driver->set_direction(thisDir);
                }
            }
        }
        config->_stepping->waitDirection();

        // Turn on step pulses for motors that are supposed to step now
        for (size_t axis = X_AXIS; axis < n_axis; axis++) {
            if (bitnum_is_true(step_mask, axis)) {
                bool dir = bitnum_is_true(dir_mask, axis);

                auto a = _axis[axis];
                for (size_t motor = 0; motor < Axis::MAX_MOTORS_PER_AXIS; motor++) {
                    auto m = a->_motors[motor];
                    if (m) {
                        m->step(dir);
                    }
                }
            }
        }
        config->_stepping->startPulseTimer();
    }

    // Turn all stepper pins off
    void IRAM_ATTR Axes::unstep() {
        config->_stepping->waitPulse();
        auto n_axis = _numberAxis;
        for (size_t axis = X_AXIS; axis < n_axis; axis++) {
            for (size_t motor = 0; motor < Axis::MAX_MOTORS_PER_AXIS; motor++) {
                auto m = _axis[axis]->_motors[motor];
                if (m) {
                    m->_driver->unstep();
                }
            }
        }

        config->_stepping->finishPulse();
    }

    void Axes::config_motors() {
        for (int axis = 0; axis < _numberAxis; ++axis) {
            _axis[axis]->config_motors();
        }
    }

    bool Axes::hasRealHomingCycles() const {
        // Check if any axis has real homing (not just set_mpos_only which is cycle -1)
        // AND has real motors (not just null_motor placeholders)
        if (!homingMask) {
            return false;
        }
        for (int axis = 0; axis < _numberAxis; axis++) {
            if (_axis[axis] && _axis[axis]->_homing && _axis[axis]->_homing->_cycle >= 0) {
                // Check if this axis has any real (non-null) motors
                bool hasRealMotor = false;
                for (int motor = 0; motor < Axis::MAX_MOTORS_PER_AXIS; motor++) {
                    if (_axis[axis]->_motors[motor] && _axis[axis]->_motors[motor]->isReal()) {
                        hasRealMotor = true;
                        break;
                    }
                }
                if (hasRealMotor) {
                    return true;
                }
            }
        }
        return false;
    }

    // Some small helpers to find the axis index and axis motor index for a given motor. This
    // is helpful for some motors that need this info, as well as debug information.
    size_t Axes::findAxisIndex(const MotorDrivers::MotorDriver* const driver) const {
        for (int i = 0; i < _numberAxis; ++i) {
            for (int j = 0; j < Axis::MAX_MOTORS_PER_AXIS; ++j) {
                if (_axis[i] != nullptr && _axis[i]->hasMotor(driver)) {
                    return i;
                }
            }
        }

        Assert(false, "Cannot find axis for motor driver.");
        return SIZE_MAX;
    }

    size_t Axes::findAxisMotor(const MotorDrivers::MotorDriver* const driver) const {
        for (int i = 0; i < _numberAxis; ++i) {
            if (_axis[i] != nullptr && _axis[i]->hasMotor(driver)) {
                for (int j = 0; j < Axis::MAX_MOTORS_PER_AXIS; ++j) {
                    auto m = _axis[i]->_motors[j];
                    if (m && m->_driver == driver) {
                        return j;
                    }
                }
            }
        }

        Assert(false, "Cannot find axis for motor. Something wonky is going on here...");
        return SIZE_MAX;
    }

    // Configuration helpers:

    void Axes::group(Configuration::HandlerBase& handler) {
        handler.item("shared_stepper_disable_pin", _sharedStepperDisable);
        handler.item("shared_stepper_reset_pin", _sharedStepperReset);

        // Handle axis names xyzabc.  handler.section is inferred
        // from a template.
        char tmp[3];
        tmp[2] = '\0';

        // During the initial configuration parsing phase, _numberAxis is 0 so
        // we try for all the axes.  Subsequently we use the number of axes
        // that are actually present.
        size_t n_axis = _numberAxis ? _numberAxis : MAX_N_AXIS;
        for (size_t i = 0; i < n_axis; ++i) {
            tmp[0] = tolower(_names[i]);
            tmp[1] = '\0';

            handler.section(tmp, _axis[i], i);
        }
    }

    void Axes::afterParse() {
        // Find the last axis that was declared and set _numberAxis accordingly
        for (size_t i = MAX_N_AXIS; i > 0; --i) {
            if (_axis[i - 1] != nullptr) {
                _numberAxis = i;
                break;
            }
        }
        // Senders might assume 3 axes in reports
        if (_numberAxis < 3) {
            _numberAxis = 3;
        }

        for (size_t i = 0; i < _numberAxis; ++i) {
            if (_axis[i] == nullptr) {
                _axis[i] = new Axis(i);
            }
        }
    }

    std::string Axes::maskToNames(AxisMask mask) {
        std::string retval("");
        auto        n_axis = _numberAxis;
        for (int axis = 0; axis < n_axis; axis++) {
            if (bitnum_is_true(mask, axis)) {
                retval += _names[axis];
            }
        }
        return retval;
    }
    std::string Axes::motorMaskToNames(MotorMask mask) {
        std::string retval("");
        auto        n_axis = _numberAxis;
        for (int axis = 0; axis < n_axis; axis++) {
            if (bitnum_is_true(mask, axis)) {
                retval += " ";
                retval += _names[axis];
            }
        }
        mask >>= 16;
        for (int axis = 0; axis < n_axis; axis++) {
            if (bitnum_is_true(mask, axis)) {
                retval += " ";
                retval += _names[axis];
                retval += "2";
            }
        }
        return retval;
    }

    bool Axes::namesToMask(const char* names, AxisMask& mask) {
        bool retval = true;
        for (int i = 0; i < strlen(names); i++) {
            char        axisName = toupper(names[i]);
            const char* pos      = index(_names, axisName);
            if (!pos) {
                log_error("Invalid axis name " << names[i]);
                retval = false;
            }
            set_bitnum(mask, pos - Machine::Axes::_names);
        }

        return retval;
    }

    void Axes::setSoftLimitMin(int axis, float value) {
        if (axis < 0 || axis >= _numberAxis) return;
        auto a = _axis[axis];
        // value is the user-facing bound; tolerance is applied on read.
        a->_softMin    = value;
        a->_softLimits = !std::isnan(a->_softMin) && !std::isnan(a->_softMax);
        log_info("Media: setSoftLimitMin axis=" << axis << " value=" << value
                 << " active=" << (a->_softLimits ? "yes" : "no"));
    }

    void Axes::setSoftLimitMax(int axis, float value) {
        if (axis < 0 || axis >= _numberAxis) return;
        auto a = _axis[axis];
        // value is the user-facing bound; tolerance is applied on read.
        a->_softMax    = value;
        a->_softLimits = !std::isnan(a->_softMin) && !std::isnan(a->_softMax);
        log_info("Media: setSoftLimitMax axis=" << axis << " value=" << value
                 << " active=" << (a->_softLimits ? "yes" : "no"));
    }

    void Axes::disableSoftLimits(int axis) {
        if (axis < 0 || axis >= _numberAxis) return;
        auto a = _axis[axis];
        a->_softMin    = std::numeric_limits<float>::quiet_NaN();
        a->_softMax    = std::numeric_limits<float>::quiet_NaN();
        a->_softLimits = false;
        log_info("Media: disableSoftLimits axis=" << axis);
    }

    void Axes::restoreJobDefaults() {
        bool any_changed = false;
        for (int axis = 0; axis < _numberAxis; axis++) {
            auto       a      = _axis[axis];
            const auto target = a->computeSoftLimitDefaults();

            // Skip if every field of target already matches.
            // NaN-safe: NaN != NaN by IEEE 754, so for each bound treat
            // (both NaN) as equal in addition to plain `==`.
            if (!(target.enabled == a->_softLimits &&
                  ((std::isnan(target.min) && std::isnan(a->_softMin)) ||
                   target.min == a->_softMin) &&
                  ((std::isnan(target.max) && std::isnan(a->_softMax)) ||
                   target.max == a->_softMax))) {
                a->_softMin    = target.min;
                a->_softMax    = target.max;
                a->_softLimits = target.enabled;
                any_changed    = true;
            }

            // Wipe any (Accel) g-code comment override back to the config value.
            if (a->_acceleration != a->_accelerationConfig) {
                a->_acceleration = a->_accelerationConfig;
                any_changed      = true;
            }
        }
        if (any_changed) {
            log_info("Job defaults restored");
        }
    }

    Axes::~Axes() {
        for (int i = 0; i < MAX_N_AXIS; ++i) {
            if (_axis[i] != nullptr) {
                delete _axis[i];
            }
        }
    }
}
