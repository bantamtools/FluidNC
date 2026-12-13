// Copyright (c) 2026 Bantam Tools
// Use of this source code is governed by a GPLv3 license (see LICENSE).
#pragma once

// Which words a bulk reset to defaults may touch, and the checked erase. Pure
// and host-tested in tests/ResetRulesTest.cpp. A remote (non-local) reset
// skips every local-only word, such as App Control, and resets the rest.
namespace Pairing {
namespace ResetRules {

    // False for a reset from a non-local channel of a local-only word.
    bool mayResetToDefault(bool channelIsLocal, bool wordIsLocalOnly);

    // The one selection both production reset loops use (settings_restore and
    // WiFiConfig::reset_settings). `words` holds pointers to objects with
    // isLocalOnly(); `inScope(w)` is the loop's own scope test; `reset(w)`
    // resets one word. Local-only words are skipped for a non-local channel.
    template <class Words, class InScope, class Reset>
    void resetWords(bool channelIsLocal, const Words& words, InScope inScope, Reset reset) {
        for (auto* w : words) {
            if (inScope(w) && mayResetToDefault(channelIsLocal, w->isLocalOnly())) {
                reset(w);
            }
        }
    }

    enum class EraseResult { Ok, Refused, Failed };

    // The settings erase: refused (and erase() not called) from a non-local
    // channel; Failed if erase() or commit() reports failure (commit is not
    // tried after a failed erase). Both return true on success.
    template <class Erase, class Commit>
    EraseResult eraseChecked(bool channelIsLocal, Erase erase, Commit commit) {
        if (!channelIsLocal) {
            return EraseResult::Refused;
        }
        if (!erase() || !commit()) {
            return EraseResult::Failed;
        }
        return EraseResult::Ok;
    }

}  // namespace ResetRules
}  // namespace Pairing
