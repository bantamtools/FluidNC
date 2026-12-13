// Copyright (c) 2022 -  Mitch Bradley
// Use of this source code is governed by a GPLv3 license that can be found in the LICENSE file.

#include "Macros.h"
#include "src/Serial.h"                 // Cmd
#include "src/System.h"                 // sys
#include "src/Machine/MachineConfig.h"  // config
#include "src/JobRecord.h"              // JobRec::instance
#include "src/Protocol.h"               // protocol_on_protocol_task

static MacroSlot::Queued queueMacro(size_t n) {
    return config->_macros->run_macro(n);
}

bool runMacroClaimed(size_t n) {
    if (!protocol_on_protocol_task()) {
        return false;  // F5: MacroSlot's one claim belongs to the protocol task
    }
    return MacroSlot::start(JobRec::instance(),
                            JobRec::SlotWho::ofChannel(&WebUI::inputBuffer, WebUI::inputBuffer.slotGen()),
                            sys.state == State::Idle,
                            queueMacro,
                            n);
}

static void runMacroEvent(int num) {
    log_debug("Macro " << num);
    if (!runMacroClaimed(num)) {
        log_error("Macro can only be used in idle state");
    }
}

void MacroEvent::run(void* arg) {
    if (!protocol_on_protocol_task()) {
        // F5: pumped off the protocol task (an HTTP SD checksum's realtime pass on wifi_task).
        // MacroSlot is the protocol task's; the protocol task's event pump runs it next.
        MacroSlot::defer(_num);
        return;
    }
    runMacroEvent(_num);
}

// F5: the macro events deferred off the protocol task, each run once, on the protocol task
// (protocol_handle_events).
void run_deferred_macros() {
    const uint32_t mask = MacroSlot::takeDeferred();
    for (size_t n = 0; n < MacroSlot::kDeferBits; ++n) {
        if (mask & (uint32_t(1) << n)) {
            runMacroEvent(int(n));
        }
    }
}

MacroEvent macro0Event { 0 };
MacroEvent macro1Event { 1 };
MacroEvent macro2Event { 2 };
MacroEvent macro3Event { 3 };

// clang-format off
std::map<std::string, Cmd> overrideCodes = {
    { "fr", Cmd::FeedOvrReset },
    { "f>", Cmd::FeedOvrCoarsePlus },
    { "f<", Cmd::FeedOvrCoarseMinus },
    { "f+", Cmd::FeedOvrFinePlus },
    { "f-", Cmd::FeedOvrFineMinus },
    { "rr", Cmd::RapidOvrReset },
    { "rm", Cmd::RapidOvrMedium },
    { "rl", Cmd::RapidOvrLow },
    { "rx", Cmd::RapidOvrExtraLow },
    { "sr", Cmd::SpindleOvrReset },
    { "s>", Cmd::SpindleOvrCoarsePlus },
    { "s<", Cmd::SpindleOvrCoarseMinus },
    { "s+", Cmd::SpindleOvrFinePlus },
    { "s-", Cmd::SpindleOvrFineMinus },
    { "ss", Cmd::SpindleOvrStop },
    { "ft", Cmd::CoolantFloodOvrToggle },
    { "mt", Cmd::CoolantMistOvrToggle },
};
// clang-format on

Cmd findOverride(std::string name) {
    auto it = overrideCodes.find(name);
    return it == overrideCodes.end() ? Cmd::None : it->second;
}

static bool knownOverride(const std::string& code) {
    return findOverride(code) != Cmd::None;
}

MacroSlot::Queued Macros::run_macro(size_t index) {
    using MacroSlot::Queued;
    if (index >= n_macros) {
        return Queued::Nothing;
    }
    auto macro = _macro[index];
    if (macro == "") {
        return Queued::Nothing;
    }

    // Every escape is checked before anything is pushed: a partial line would strand the claim.
    const MacroSlot::Escape escapes = MacroSlot::checkEscapes(macro, knownOverride);
    if (escapes != MacroSlot::Escape::Ok) {
        if (escapes == MacroSlot::Escape::Short) {
            log_error("Missing characters after # realtime escape in macro");
        } else {
            log_error("Bad #xx realtime escape in macro");
        }
        return Queued::Nothing;
    }

    char c;
    for (int i = 0; i < macro.length(); i++) {
        c = macro[i];
        switch (c) {
            case '&':
                // & is a proxy for newlines in macros, because you cannot
                // enter a newline directly in a config file string value.
                WebUI::inputBuffer.push('\n');
                break;
            case '#': {
                // Checked above: two known characters follow.
                std::string s(macro.c_str() + i + 1, 2);
                WebUI::inputBuffer.push(static_cast<uint8_t>(findOverride(s)));
                i += 2;  // past the 3-character escape with the loop's ++; the same step as checkEscapes
                break;
            }
            default:
                WebUI::inputBuffer.push(c);
                break;
        }
    }
    WebUI::inputBuffer.push('\n');
    return Queued::Line;
}
