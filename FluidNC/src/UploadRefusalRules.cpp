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

bool backgroundWriteAllowed(State s, bool jobNonTerminal) {
    return idleOrAlarm(s) && !jobNonTerminal;
}

bool pairingWriteAllowed(State s, bool jobNonTerminal, bool plannerEmpty) {
    return backgroundWriteAllowed(s, jobNonTerminal) && plannerEmpty;
}

bool uploadAllowed(State s, bool jobNonTerminal) {
    return backgroundWriteAllowed(s, jobNonTerminal);
}

UploadStep uploadStep(State s, bool jobNonTerminal) {
    return uploadAllowed(s, jobNonTerminal) ? UploadStep::Run : UploadStep::Refuse;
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
