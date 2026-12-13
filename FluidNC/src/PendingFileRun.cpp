// Copyright (c) 2026 Bantam Tools
// Use of this source code is governed by a GPLv3 license (see LICENSE).
#include "PendingFileRun.h"

namespace PendingFileRun {
static std::string       s_path;
static JobRec::Admission s_adm;

void set(const std::string& path, const JobRec::Admission& a) {
    s_path = path;
    s_adm  = a;
}
bool has() {
    return !s_path.empty();
}
std::string take(JobRec::Admission& a) {
    std::string p = s_path;
    a             = s_adm;
    s_path.clear();
    s_adm = JobRec::Admission {};
    return p;
}
void clear() {
    s_path.clear();
    s_adm = JobRec::Admission {};
}
bool holds(const JobRec::Admission& a) noexcept {
    return a.gen != 0 && s_adm.gen == a.gen && s_adm.seq == a.seq;
}
void clearIf(const JobRec::Admission& a) noexcept {
    if (a.gen != 0 && s_adm.gen == a.gen && s_adm.seq == a.seq) {
        clear();  // std::string::clear and a POD assignment: neither allocates nor throws
    }
}
}
