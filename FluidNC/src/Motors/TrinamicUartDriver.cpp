// Copyright (c) 2020 -	Bart Dring
// Copyright (c) 2020 -	The Ant Team
// Use of this source code is governed by a GPLv3 license that can be found in the LICENSE file.

/*
    This is used for Trinamic UART controlled stepper motor drivers.

    TMC2209 Datasheet
    https://www.trinamic.com/fileadmin/assets/Products/ICs_Documents/TMC2209_Datasheet_V103.pdf
*/

#include "TrinamicUartDriver.h"
#include "TrinamicUartNum.h"

#include "../Machine/MachineConfig.h"
#include "../Uart.h"

#include <TMCStepper.h>  // https://github.com/teemuatlut/TMCStepper
#include <atomic>

namespace MotorDrivers {

    // AfterParse runs once the whole YAML layer is parsed, so a uartN section that
    // appears after the motors is already in config->_uarts. A failed Assert lands
    // in ConfigAlarm and hardware init is skipped, so init() never indexes
    // _uarts[] out of bounds and config_motor() never runs with a null stepper.
    void TrinamicUartDriver::afterParse() {
        StandardStepper::validate();
        Assert(_uart_num != -1, "TrinamicUartDriver must set uart_num: ");
        auto check = TrinamicUartNum::check(_uart_num, config->_uarts, MAX_N_UARTS);
        Assert(check != TrinamicUartNum::Check::OutOfRange, "uart_num must be 1..%d; %d is out of range", MAX_N_UARTS - 1, _uart_num);
        Assert(check != TrinamicUartNum::Check::MissingSection, "uart_num: %d has no uart%d section", _uart_num, _uart_num);
    }

    void TrinamicUartDriver::init() {
        _uart = config->_uarts[_uart_num];
        if (!_uart) {
            log_error("TMC2208: Missing uart" << _uart_num << "section");
            return;
        }
    }

    /*
        This is the startup message showing the basic definition. 
    */
    void TrinamicUartDriver::config_message() {  //TODO: The RX/TX pin could be added to the msg.
        log_info("    " << name() << " UART" << _uart_num << " Addr:" << _addr << " Step:" << _step_pin.name() << " Dir:" << _dir_pin.name()
                        << " Disable:" << _disable_pin.name() << " R:" << _r_sense);
    }

    uint8_t TrinamicUartDriver::toffValue() {
        if (_disabled) {
            return _toff_disable;
        }
        return _mode == TrinamicMode::StealthChop ? _toff_stealthchop : _toff_coolstep;
    }

}
