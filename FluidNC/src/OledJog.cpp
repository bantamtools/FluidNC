// Copyright (c) 2026 Bantam Tools
// Use of this source code is governed by a GPLv3 license (see LICENSE).
#include "OledJog.h"

#include <cstring>

int oled_jog_label_axis(const char* label, const char* axis_names, int num_axes) {
    if (label == nullptr || axis_names == nullptr) {
        return -1;
    }
    // Exactly "Jog L": the prefix, then one axis letter.
    if (strlen(label) != 5 || strncmp(label, "Jog ", 4) != 0) {
        return -1;
    }
    const char letter = label[4];
    for (int i = 0; i < num_axes && axis_names[i] != '\0'; i++) {
        if (axis_names[i] == letter) {
            return i;
        }
    }
    return -1;
}

bool oled_jog_should_exit(bool jog_active, bool menu_present, bool on_jogging_menu, bool file_job_running) {
    return jog_active && (!menu_present || !on_jogging_menu || file_job_running);
}

bool oled_jog_may_deliver(bool scrolling, bool on_jogging_menu, bool file_job_running) {
    return scrolling && on_jogging_menu && !file_job_running;
}
