// Copyright (c) 2026 Bantam Tools
// Use of this source code is governed by a GPLv3 license (see LICENSE).
#include "UploadRefusalRules.h"

namespace UploadRefusalRules {
namespace {

bool idleOrAlarm(State s) {
    return s == State::Idle || s == State::Alarm || s == State::ConfigAlarm;
}

}  // namespace

bool configDumpAllowed(bool toFile, State s) {
    return !toFile || idleOrAlarm(s);
}

bool backgroundWriteAllowed(State s) {
    return idleOrAlarm(s);
}

bool pairingWriteAllowed(State s, bool plannerEmpty) {
    return backgroundWriteAllowed(s) && plannerEmpty;
}

bool sdListingBusy(bool isGet, bool hasAction, State s, bool jobLive) {
    return isGet && !hasAction && (jobLive || !backgroundWriteAllowed(s));
}

bool uploadAllowed(State s) {
    return backgroundWriteAllowed(s);
}

UploadStep uploadStep(State s) {
    return uploadAllowed(s) ? UploadStep::Run : UploadStep::Refuse;
}

bool dropConnectionOnUploadFailure(bool refusedBusy) {
    return !refusedBusy;
}

int uploadFailureEarlyStatus(bool replyFollowsBody) {
    return replyFollowsBody ? kNoEarlyReply : 500;
}

bool reportUploadFailure(bool requestIsGet) {
    return !requestIsGet;
}

}  // namespace UploadRefusalRules
