// Copyright (c) 2026 Bantam Tools
// Use of this source code is governed by a GPLv3 license (see LICENSE).
//
// Media generation counter and detect-blind periods (spec 6.2). The generation
// protects only the v2 upload cache: it bumps on every real mount, every unmount,
// every card-detect edge delivered, and on entry to and exit from every polling
// blind period. A cache entry carries the generation it was verified under and
// never matches after a bump. A blind period is a stretch in which the polling
// task may not see a card-detect edge: a menu scan (sd_populate_files_menu, run
// on every card-detect edge, after an RSS download and on a rename fallback) and
// XModem's paused polling. While one is open (blind()), cache proof is neither
// published nor used, and an SD start refuses busy; a scan between a start's
// install and its open ends the job open_failed.
// Pure C++, atomics only; any task may call.
#pragma once

#include <cstdint>

namespace MediaGen {

    uint32_t current();                                  // monotonic, starts at 1
    void     onMountResult(bool was_mounted, bool now_mounted);  // bumps only on false->true
    void     onUnmount(bool was_mounted);                // bumps only when was_mounted
    void     onCardDetectEdge();                         // bumps
    void     blindEnter();                               // ++detect_blind, bumps
    void     blindExit();                                // bumps, then --detect_blind
    bool     blind();                                    // detect_blind > 0
    void     resetForTest();                             // counter 1, blind 0

    // A blind period whose end belongs to the polling task (Task 22 fix round 1,
    // PR3 review fix 2). Every blind period is one of these: every menu scan
    // (esp32/sdmmc.cpp, esp32/sdspi.cpp) and XModem's paused polling
    // (ProcessSettings.cpp). The edge a blind period may have missed must be
    // processed by the poller, the only task that handles card-detect edges,
    // before the period ends (spec 6.2), so no blind period ends on the task
    // that opened it. The constructor enters the period; handOff() (or, on any
    // other way out, a throw included, the destructor) arms one pending exit,
    // exactly once. The polling task's consumePendingBlindExits() then polls the
    // pins once and ends every period armed before that poll. A period armed
    // during that poll (a scan the poll itself ran on a card-detect edge) stays
    // pending for the next pass, which polls again before ending it.
    void armPendingBlindExit();    // one more blind period for the poller to end
    uint32_t takePendingBlindExits();  // the armed count, reset to 0

    class BlindHandoff {
    public:
        BlindHandoff() { blindEnter(); }
        ~BlindHandoff() { handOff(); }
        void handOff() {
            if (!_armed) {
                _armed = true;
                armPendingBlindExit();
            }
        }
        BlindHandoff(const BlindHandoff&)            = delete;
        BlindHandoff& operator=(const BlindHandoff&) = delete;

    private:
        bool _armed = false;
    };

    // The polling task, on every unpaused pass: when any blind period was handed
    // off, runs poll() once (the pending card-detect processing) and then ends
    // each handed-off period (one blindExit per arm). True when it did.
    template <class Poll>
    bool consumePendingBlindExits(Poll&& poll) {
        uint32_t n = takePendingBlindExits();
        if (n == 0) {
            return false;
        }
        poll();
        while (n-- > 0) {
            blindExit();
        }
        return true;
    }

    // Ruling 4: a press that chooses a file on the card (Run Next's short press and hold-skip)
    // first waits for a blind period whose end the poller has not yet consumed (a scan after an
    // RSS download, a rename or a card edge). True as soon as !blind(). Otherwise calls sleep()
    // and checks again, at most `tries` times; false when detection is still blind after the last
    // sleep. Host-tested with a fake sleep.
    template <class Sleep>
    bool waitUntilSighted(Sleep&& sleep, uint32_t tries) {
        while (blind()) {
            if (tries == 0) {
                return false;
            }
            --tries;
            sleep();
        }
        return true;
    }

}
