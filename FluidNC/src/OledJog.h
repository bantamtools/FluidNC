// Copyright (c) 2026 Bantam Tools
// Use of this source code is governed by a GPLv3 license (see LICENSE).
#pragma once

// Decisions for the OLED knob jog, kept free of display, menu and machine
// state so they can be unit-tested (HC-05). OLED.cpp gathers the inputs.

// Returns the axis index a jog-menu label names, or -1 if the label is not a
// jog label. A jog label is exactly "Jog L", where L is one of the first
// num_axes letters of axis_names (the machine's axis letters in index order).
// Any other label -- "Home", "Settings", "Run Again", the Back entry, an empty
// or null string, or an axis the machine does not have -- returns -1.
int oled_jog_label_axis(const char* label, const char* axis_names, int num_axes);

// True when OLED jog mode must end: it is active, but the jog menu is no
// longer the current menu (or there is no menu), or a file job is running.
bool oled_jog_should_exit(bool jog_active, bool menu_present, bool on_jogging_menu, bool file_job_running);

// True when a jog command the OLED has prepared may still be handed to the
// protocol loop. Only lasting invalidations drop it: jog mode left, the jog
// menu no longer current, or a file job running. Machine state is not
// checked: $J itself accepts Idle and Jog and rejects the rest, and a jog
// prepared at Idle may meet the previous OLED jog still running (Jog) when
// it is delivered.
bool oled_jog_may_deliver(bool scrolling, bool on_jogging_menu, bool file_job_running);
