// Copyright (c) 2026 Bantam Tools
// Use of this source code is governed by a GPLv3 license (see LICENSE).
#pragma once

// The pure text of the pairing menu items: device row labels, the forget
// prompt, the popup message for a failed change, and the screen
// model of "Pair new device" (the window countdown, the six-digit code with
// Confirm and Reject, and the outcome). Header only so the host tests can
// include it. No display or Service dependencies.
#include "CodeFlow.h"
#include "PairStore.h"
#include "PairWire.h"

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace Pairing {
namespace MenuText {

// The user-visible message for a failed Tx; nullptr for Ok.
inline const char* txMessage(Tx t) {
    switch (t) {
        case Tx::Ok:
            return nullptr;
        case Tx::Refused:
            return "Pairing changes are only allowed while the machine is idle.";
        case Tx::StorageError:
            return "Pairing storage error; try again.";
        case Tx::NotFound:
            return "That device is already forgotten.";
        case Tx::Full:
        case Tx::BadInput:
            break;
    }
    return "Pairing error; try again.";
}

// At most maxChars characters of s (never splitting a UTF-8 sequence), with
// "..." appended when something was cut.
inline std::string truncateChars(const std::string& s, size_t maxChars) {
    size_t chars = 0;
    size_t i     = 0;
    while (i < s.size()) {
        if ((static_cast<unsigned char>(s[i]) & 0xC0) != 0x80) {  // start of a character
            if (chars == maxChars) {
                return s.substr(0, i) + "...";
            }
            ++chars;
        }
        ++i;
    }
    return s;
}

// A device's row in the Paired devices list: its name, or the start of its
// id when it has none. Control characters become spaces.
inline std::string deviceLabel(const std::string& name, const std::string& clientId) {
    std::string out = name;
    for (char& ch : out) {
        if (static_cast<unsigned char>(ch) < 0x20 || ch == 0x7F) {
            ch = ' ';
        }
    }
    if (out.find_first_not_of(' ') == std::string::npos) {
        return "Device " + clientId.substr(0, 4);
    }
    return truncateChars(out, 20);
}

// The header of the forget confirm. The device's label (deviceLabel, up to
// 20 characters) gets a row of its own under it, so the name is not cut to
// fit the header .
inline constexpr const char* kForgetTitle = "Forget device?";

// The Settings status row that names the access mode, in Studio's words
// : Locked while enforcing (only paired devices), Open otherwise. The
// row does nothing when pressed.
inline const char* accessLabel(bool enforcing) {
    return enforcing ? "Access: Locked" : "Access: Open";
}

// The Wi-Fi Status row that shows the plotter ID: the first 8 hex digits of
// the kid as "ID xxxx xxxx", matching the Plotter ID that Studio shows
// . Empty when the kid is too short (no usable device key).
inline std::string plotterIdLabel(const std::string& kid) {
    if (kid.size() < 8) {
        return std::string();
    }
    return "ID " + kid.substr(0, 4) + " " + kid.substr(4, 4);
}

// ---- "Pair new device" (OLED) ----

// What a row of the pair screen does when pressed. The menu acts on a row by
// its role, found by position: the client name is user text and may equal
// any label.
enum class PairRowRole : uint8_t { Inert, Back, Confirm, Reject, CancelPairing, Ok };

// The Back row's text: the bytes of BACK_LABEL (List.h, which this pure
// header cannot include), so the pair screen matches every other submenu.
inline constexpr const char* kPairBackText = "\xE2\x97\x80 Back";

struct ScreenRow {
    std::string text;
    PairRowRole role;
};

struct Screen {
    std::string            title;
    std::vector<ScreenRow> rows;
    size_t                 defaultRow = 0;
};

// The most recent session's result, kept by the menu from
// CodeFlow::takeOutcome until the user presses OK.
struct Outcome {
    bool                 present = false;
    CodeState            state   = CodeState::Started;
    PairWire::FailReason reason  = PairWire::FailReason::None;
    std::string          clientName;
};

// Minutes and zero-padded seconds: 114 is "1:54", 9 is "0:09".
inline std::string mmss(uint32_t seconds) {
    std::string    out = std::to_string(seconds / 60);
    const unsigned s   = seconds % 60;
    out += ':';
    out += static_cast<char>('0' + s / 10);
    out += static_cast<char>('0' + s % 10);
    return out;
}

namespace detail {

inline void setRow(Screen& out, size_t i, const char* text, PairRowRole role) {
    out.rows[i].text.assign(text);
    out.rows[i].role = role;
}

inline void setRow(Screen& out, size_t i, const std::string& text, PairRowRole role) {
    out.rows[i].text.assign(text);
    out.rows[i].role = role;
}

// "Time left m:ss" into an existing string, reusing its capacity.
inline void setTimeLeft(Screen& out, size_t i, uint32_t seconds) {
    std::string& t = out.rows[i].text;
    t.assign("Time left ");
    t += mmss(seconds);
    out.rows[i].role = PairRowRole::Inert;
}

inline void outcomeScreen(const Outcome& o, Screen& out) {
    const PairRowRole Inert = PairRowRole::Inert, Ok = PairRowRole::Ok;
    switch (o.state) {
        case CodeState::Stored:
            out.title.assign("Paired");
            out.rows.resize(2);
            setRow(out, 0, deviceLabel(o.clientName, ""), Inert);
            setRow(out, 1, "OK", Ok);
            out.defaultRow = 1;
            return;
        case CodeState::Rejected:
            out.title.assign("Pairing rejected");
            break;
        case CodeState::Expired:
            out.title.assign("Pairing timed out");
            break;
        case CodeState::Cancelled:
            out.title.assign("Pairing canceled");
            break;
        case CodeState::Failed:
            if (o.reason == PairWire::FailReason::Full) {
                out.title.assign("Too many devices");
                out.rows.resize(2);
                setRow(out, 0, "Forget one first.", Inert);
                setRow(out, 1, "OK", Ok);
                out.defaultRow = 1;
                return;
            }
            out.rows.resize(2);
            if (o.reason == PairWire::FailReason::NotIdle) {
                out.title.assign("Machine busy");
                setRow(out, 0, "Pair when idle.", Inert);
            } else {  // Storage (and a reason that should not occur)
                out.title.assign("Storage error");
                setRow(out, 0, "Try again.", Inert);
            }
            setRow(out, 1, "OK", Ok);
            out.defaultRow = 1;
            return;
        default:  // not terminal: pairScreen does not call this
            break;
    }
    out.rows.resize(1);
    setRow(out, 0, "OK", Ok);
    out.defaultRow = 0;
}

}  // namespace detail

// The pair screen for a view of the code flow and the kept outcome, written
// into `out`. Reuses out's strings and rows, so a countdown tick with the
// same roles allocates nothing once the screen has been built.
inline void pairScreen(const CodeFlow::View& v, const Outcome& o, Screen& out) {
    using detail::setRow;
    using detail::setTimeLeft;
    const PairRowRole Inert = PairRowRole::Inert;

    if (o.present && isTerminal(o.state)) {
        detail::outcomeScreen(o, out);
        return;
    }
    if (v.live && v.state == CodeState::Keyed) {
        out.title.assign("Code ");
        if (v.sas.size() == 6) {
            out.title.append(v.sas, 0, 3);
            out.title += ' ';
            out.title.append(v.sas, 3, 3);
        } else {
            out.title += v.sas;
        }
        out.rows.resize(4);
        setRow(out, 0, deviceLabel(v.clientName, ""), Inert);
        setTimeLeft(out, 1, v.stateLeftS);
        setRow(out, 2, "Reject", PairRowRole::Reject);
        setRow(out, 3, "Confirm", PairRowRole::Confirm);
        out.defaultRow = 2;
        return;
    }
    if (v.live && v.state == CodeState::Confirmed) {
        out.title.assign("Confirmed");
        out.rows.resize(3);
        setRow(out, 0, "Waiting for device", Inert);
        setTimeLeft(out, 1, v.stateLeftS);
        setRow(out, 2, "Cancel pairing", PairRowRole::CancelPairing);
        // The countdown (Inert): a second press right after Confirm must not
        // cancel the session it just confirmed.
        out.defaultRow = 1;
        return;
    }
    if ((v.live && v.state == CodeState::Started) || v.windowOpen) {
        out.title.assign("Pair new device");
        out.rows.resize(5);
        setRow(out, 0, kPairBackText, PairRowRole::Back);
        setTimeLeft(out, 1, v.windowLeftS);
        setRow(out, 2, "Finish pairing in", Inert);
        setRow(out, 3, "Studio or the app", Inert);
        setRow(out, 4, "Cancel pairing", PairRowRole::CancelPairing);
        // The countdown (Inert): a stray press neither leaves the open window
        // unattended (Back) nor cancels it.
        out.defaultRow = 1;
        return;
    }
    out.title.assign("Pairing closed");
    out.rows.resize(1);
    setRow(out, 0, "OK", PairRowRole::Ok);
    out.defaultRow = 0;
}

// Whether the pair screen keeps the screensaver off: only while it shows a
// live window or session (a countdown or a code). A result screen, or
// "Pairing closed", lets the saver run.
inline bool pairKeepsAwake(const CodeFlow::View& v, const Outcome& o) {
    if (o.present && isTerminal(o.state)) {
        return false;
    }
    return v.live || v.windowOpen;
}

inline Screen pairScreen(const CodeFlow::View& v, const Outcome& o) {
    Screen s;
    pairScreen(v, o, s);
    return s;
}

}  // namespace MenuText
}  // namespace Pairing
