#pragma once

#include "Settings.h"

extern StringSetting* config_filename;

extern StringSetting* build_info;

extern StringSetting* start_message;

extern IntSetting* status_mask;

extern IntSetting* sd_fallback_cs;

extern EnumSetting* message_level;

extern EnumSetting* completion_marking;  // : prefix completed files with U+2713 on SD
extern EnumSetting* next_file_ordering;  // : ordering for Plot Next
extern EnumSetting* api_v2_enable;       // d3 4.11 (M7): OFF makes every /api/v2 mutation 403 api_disabled
extern EnumSetting* screensaver_timeout;  // OLED screensaver idle timeout
