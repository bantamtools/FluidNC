// Copyright (c) 2026 Bantam Tools
// Use of this source code is governed by a GPLv3 license (see LICENSE).
#pragma once

// Decision for how InputFile handles reaching end-of-file. Kept as a pure
// function of two inputs so it can be unit-tested away from the file and
// runtime machinery.
//
//   saw_program_end - an M2/M30 program-end marker was parsed before EOF
//   ended_midline   - the final content byte arrived at EOF with no
//                     terminating newline (a truncated last line)
//
// The combined signal "no marker AND ended mid-line" is the reliable
// truncation test: either alone is weak (complete files may lack a trailing
// newline; fragments may lack a marker), but together they indicate a
// truncated file. Both no-marker cases are non-fatal: the file was read and
// every complete line ran. They differ only in completion marking.
struct FileEndOutcome {
    bool        mark_completed;  // completion-mark the file as done on disk
    bool        job_succeeded;   // report the job to the UI as succeeded
    bool        had_error;       // treat as an error for teardown (skip motion sync)
    const char* message;         // OLED notification text, or nullptr for none
};

FileEndOutcome evaluate_file_end(bool saw_program_end, bool ended_midline);

// Final review F4 (spec 9.4, ruling 4): whether a read of the job's file means plotting began.
// True for a line handed out (got_line), or a clean end of file (eof without ended_midline: an
// empty file is marked by its own end). False for a first read that ends mid-line: the partial
// line is not run and its end writes no mark, so the removed mark is still put back at release.
bool plotting_began_at(bool got_line, bool eof, bool ended_midline);
