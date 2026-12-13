// Copyright (c) 2021 -  Stefan de Bruijn
// Copyright (c) 2021 -  Mitch Bradley
// Use of this source code is governed by a GPLv3 license that can be found in the LICENSE file.

#pragma once

#include "src/Configuration/Configurable.h"
#include "src/WebUI/InputBuffer.h"  // WebUI::inputBuffer
#include "src/UartChannel.h"
#include "src/Event.h"
#include "src/MacroSlot.h"  // MacroSlot::Queued
#include <algorithm>

class MacroEvent : public Event {
    int _num;

public:
    MacroEvent(int num) : _num(num) {}
    void run(void*) override;
};

extern MacroEvent macro0Event;
extern MacroEvent macro1Event;
extern MacroEvent macro2Event;
extern MacroEvent macro3Event;

// Runs macro n under one operation slot claim (spec 2.4.1): false, with nothing queued, unless
// the machine is Idle and the slot is free. Every macro trigger goes through this.
// Off the protocol task it refuses (false) and touches nothing (F5).
bool runMacroClaimed(size_t n);

// F5: runs each macro event deferred off the protocol task; called by protocol_handle_events on
// the protocol task only.
void run_deferred_macros();

namespace Machine {
    class Macros : public Configuration::Configurable {
    public:
        static const int n_startup_lines = 2;
        static const int n_macros        = 4;

    private:
        std::string _startup_line[n_startup_lines];
        std::string _macro[n_macros];

    public:
        Macros() = default;

        // Queues the macro's lines on WebUI::inputBuffer: Line. Nothing, with nothing pushed,
        // for a bad index, an empty macro, or a bad or short #xx escape anywhere in it.
        MacroSlot::Queued run_macro(size_t index);

        std::string startup_line(size_t index) {
            if (index >= n_startup_lines) {
                return "";
            }
            auto s = _startup_line[index];
            if (s == "") {
                return s;
            }
            // & is a proxy for newlines in startup lines, because you cannot
            // enter a newline directly in a config file string value.
            std::replace(s.begin(), s.end(), '&', '\n');
            return s + "\n";
        }

        // Configuration helpers:

        // TODO: We could validate the startup lines

        void group(Configuration::HandlerBase& handler) override {
            handler.item("startup_line0", _startup_line[0]);
            handler.item("startup_line1", _startup_line[1]);
            handler.item("macro0", _macro[0]);
            handler.item("macro1", _macro[1]);
            handler.item("macro2", _macro[2]);
            handler.item("macro3", _macro[3]);
        }

        ~Macros() {}
    };
}
