// Copyright (c) 2021 -	Mitch Bradley
// Use of this source code is governed by a GPLv3 license that can be found in the LICENSE file.

// InputFile is used for executing and displaying GCode from a file.
// The file can be located on any supported file system, such as SD card or the local file system.
// InputFile inherits from FileStream, adding the following features:
//  - Reads lines delimited by newline
//  - For reporting the progress of GCode execution, counts the number of lines read and
//    the percentage of the file size that has currently been read.
//  - For reporting status, remembers the I/O channel that started the process of using the file.
// FileStream's Channel member is not that same Channel that FileStream ultimately
// inherits from; rather it is a separate channel that is use for status reporting.

#pragma once

#include "WebUI/Authentication.h"
#include "FileStream.h"  // FileStream and Channel
#include "Error.h"
#include "JobRecord.h"  // JobRec::Admission

#include <cstdint>

class InputFile : public FileStream {
private:
    WebUI::AuthenticationLevel _auth_level;

    // The channel that triggered the use of this file, through which
    // status about the use of this file will be reported.
    Channel& _out;

    uint32_t _line_num;  // the most recent line number read
    bool     _readyNext = true;
    bool     _hadError = false;  // Track if file processing encountered an error
    bool     _ended_midline = false;  // last content line ended at EOF, not on '\n'

    // The admission execute opened this file for (spec 5.1), or Admission{}
    // (gen 0) for a display-only view such as [ESP221]. Every JobRec call in
    // InputFile.cpp is gated on JobLaunch::mayEmit(_job) (PD11).
    const JobRec::Admission _job;

    // startJob() has run: the open side effects (OLED job latch, "Run file
    // opened", parser and comment clears) fired, so ~InputFile fires the close
    // ones. False only for a job file execute discarded before J3 (F11).
    bool _started = false;

    // abandonLaunch() ran: the launch failed after J3 (startJob or
    // registration threw), so ~InputFile does only what cannot throw.
    bool _abandoned = false;

    // Plotting began (spec 9.4, ruling 4) was noted: once, on the first line pollLine hands out or
    // at the end of the file, whichever comes first. From then on the rollback at release puts no
    // completion mark back.
    bool _beganNoted = false;

    // The read-error ending (J8): the only read-failure path.
    void failRead(Error err);

    // Adapts InputFile::read() to assemble_line's nextByte(ctx) contract.
    // A static member can reach read() regardless of its access level.
    static int readByteThunk(void* ctx);

public:
    static std::string _progress;

    // fsname is the default file system on which the file is located, in case the path does not specify
    // path is the full path to the file
    // channel is the I/O channel on which status about the use of this file will be reported
    //
    // Display-only (the [ESP221] file view): makes no JobRec call, ever (PD11).
    // Its OLED and log side effects are those of any open and close.
    InputFile(const char* fsname, const char* path, WebUI::AuthenticationLevel auth_level, Channel& channel);
    // A job, opened by JobLaunch::execute for admission `job` (spec 5.1). The
    // constructor makes no J3: execute calls onFileOpened(job) after it, and
    // discards the file if that fails (F11). ~InputFile ends the job's teardown
    // with onFileClosed(job) (spec 5.6).
    // The constructor opens the file only: the launcher calls startJob() once
    // J3 accepted it. A file discarded unstarted closes with no side effects.
    InputFile(const char* fsname, const char* path, WebUI::AuthenticationLevel auth_level, Channel& channel,
              const JobRec::Admission& job);

    // A job file (opened for an admission), not a display-only view.
    bool isJobFile() const { return _job.gen != 0; }
    // The operation slot (spec 2.2): a job file's lines run under its Job claim.
    const JobRec::Admission* jobAdmission() const override { return isJobFile() ? &_job : nullptr; }

    // The open side effects of a job (OLED job latch, "Run file opened", parser
    // and comment clears). Idempotent; the display-only constructor calls it.
    void startJob();

    // PR3 review fix 3: marks a job whose launch failed after J3 (startJob or
    // registration threw, likely out of memory). Its destructor then clears
    // the OLED job latch (no allocation), closes the file and makes the gated
    // onFileClosed(_job), and nothing else: no OLED menu, log, motion sync or
    // position work, each of which can allocate and throw out of the
    // destructor. The launcher calls it just before deleting the file.
    void abandonLaunch() noexcept { _abandoned = true; }

    InputFile(const InputFile&) = delete;
    InputFile& operator=(const InputFile&) = delete;

    // readLine() differs from pollLine() in the Channel API as follows:

    // pollLine() is used with character-oriented input Channels whose
    // data is provided by an external source whose timing is unknown.
    // You might get a character now or you might get one sometime
    // in the indefinite future, or perhaps never.

    // readLine() is used with file storage devices.  When you ask for
    // data, you either get it "immediately" or you get a response
    // saying you will never get it (error or end-of-file).

    Error readLine(char* line, int len);

    // These are used for feedback about the progress of the operation
    uint32_t getLineNumber() { return _line_num; }
    float    percent_complete();

    // This tells where to send the feedback
    Channel& getChannel() { return _out; }

    WebUI::AuthenticationLevel getAuthLevel() { return _auth_level; }

    // Channel methods
    // A job file is a read-only broadcast leaf: drop log output instead of writing it
    // to the FILE* (an fwrite there sets the sticky error flag; ).
    size_t   write(uint8_t c) override { return 0; }
    size_t   write(const uint8_t* buffer, size_t length) override { return 0; }
    void     ack(Error status) override;
    Channel* pollLine(char* line) override;
    void     stopJob() override;

    ~InputFile();
};
