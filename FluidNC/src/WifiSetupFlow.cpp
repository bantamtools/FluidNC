// Copyright (c) 2026 Bantam Tools
// Use of this source code is governed by a GPLv3 license that can be found in the
// LICENSE file.

#include "WifiSetupFlow.h"
#include "UploadRefusalRules.h"

namespace WifiSetupFlow {

const char* const kBusyText = "wifi_setup.txt not applied: machine busy. Reinsert the card when idle.";

Outcome apply(JobRec::Machine& m, const Ports& p) {
    JobRec::SlotClaim claim(m, JobRec::SlotWho::of(JobRec::SlotOwner::Card), JobRec::SlotLabel::WifiSetup);
    // Spec 2.2 rule 7: under its own claim the flow keeps the machine-state check. Outside Idle,
    // Alarm or ConfigAlarm (CheckMode, a safety door) every setter would fail, yet the file would
    // be deleted and a restart requested. Read with the claim held, so no other owner moves it.
    if (!claim.held() || !UploadRefusalRules::backgroundWriteAllowed(p.machineState(p.ctx))) {
        p.message(p.ctx, kBusyText);
        return Outcome::RefusedBusy;
    }
    p.writeSettings(p.ctx);
    p.deleteFile(p.ctx);
    if (!p.restartNeeded(p.ctx)) {
        return Outcome::AppliedNoRestart;  // the claim goes done on scope exit
    }
    // The claim stays held across the reboot wait: it is not released before rebootOnClick.
    p.rebootOnClick(p.ctx);
    return Outcome::Restarting;  // only a fake returns
}

}  // namespace WifiSetupFlow
