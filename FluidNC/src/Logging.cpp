// Copyright (c) 2021 -  Stefan de Bruijn
// Use of this source code is governed by a GPLv3 license that can be found in the LICENSE file.

#include "Config.h"
#include "LogLine.h"
#include "Protocol.h"
#include "Serial.h"
#include "SettingsDefinitions.h"

bool atMsgLevel(MsgLevel level) {
    return message_level == nullptr || message_level->get() >= level;
}

// Logging never throws (, R1d; LogLine.h): out of memory, a line is
// truncated or not sent at all, rather than aborting the board.
LogStream::LogStream(Channel& channel, const char* name) : _channel(channel) {
    _line = LogLine::make<std::string>();
    if (_line) {
        print(name);
    }
}
LogStream::LogStream(const char* name) : LogStream(allChannels, name) {}

size_t LogStream::write(uint8_t c) {
    return LogLine::put(_line, (char)c, _truncated) ? 1 : 0;
}

LogStream::~LogStream() {
    if (!_line) {
        return;
    }
    LogLine::finish(_line, _truncated);
    send_line(_channel, _line);
}
