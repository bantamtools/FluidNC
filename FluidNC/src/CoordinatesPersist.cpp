// Copyright (c) 2026 Bantam Tools
// Use of this source code is governed by a GPLv3 license (see LICENSE).

// Coordinates::load, the boot read of a saved work offset, and
// Coordinates::set, the work-offset NVS write that G10 L2/L20, G28.1, G30.1
// and a G38 probe offset make from inside a running job (NVS gating design
// 2026-10-01, C1, rows L1-L3). Split out of Settings.cpp so env:pausesim runs
// them against the real Stepper, Planner and GCode; the NVS calls themselves
// are the coords_read_blob and coords_persist_blob seams.
#include "Config.h"        // FORCE_BUFFER_SYNC_DURING_NVS_WRITE
#include "Protocol.h"      // protocol_buffer_synchronize
#include "Settings.h"
#include "Logging.h"
#include "NutsBolts.h"  // bitnum_is_true

#include <cstring>

CoordsRead Coordinates::load(esp_err_t* readErr) {
    memset(_currentValue, 0, sizeof(_currentValue));
    _storedValid = false;
    float     stored[MAX_N_AXIS] = {};
    size_t    len                = sizeof(stored);
    esp_err_t err                = coords_read_blob(_name, stored, &len);
    if (readErr) {
        *readErr = err;
    }
    if (err == ESP_ERR_NVS_NOT_FOUND) {
        _unread = false;
        return CoordsRead::Missing;
    }
    if (err == ESP_ERR_NVS_INVALID_LENGTH || (err == ESP_OK && len != sizeof(stored))) {
        // nvs_get_blob reports the stored size in both cases.
        log_warn("Coordinates " << _name << ": stored offset is " << len << " bytes, expected " << sizeof(stored) << "; using zeros");
        _unread = false;
        return CoordsRead::WrongSize;
    }
    if (err != ESP_OK) {
        _unread = true;
        return CoordsRead::Error;  // logged by the caller
    }
    _unread = false;
    memcpy(_currentValue, stored, sizeof(_currentValue));
    memcpy(_storedValue, stored, sizeof(_storedValue));
    _storedValid = true;
    return CoordsRead::Ok;
}

void coords_load_at_boot(Coordinates* const* list, size_t n) {
    size_t      unreadable = 0;
    const char* first      = nullptr;
    esp_err_t   firstErr   = ESP_OK;
    for (size_t i = 0; i < n; i++) {
        esp_err_t err = ESP_OK;
        switch (list[i]->load(&err)) {
            case CoordsRead::Ok:
                break;
            case CoordsRead::Missing:
            case CoordsRead::WrongSize:
                list[i]->setDefault();
                break;
            case CoordsRead::Error:
                if (unreadable++ == 0) {
                    first    = list[i]->getName();
                    firstErr = err;
                }
                break;
        }
    }
    if (unreadable) {
        log_warn(unreadable << " stored coordinate offset(s) unreadable (first " << first << ", error " << firstErr
                            << "); using zeros this session, stored values left in place");
    }
}

bool coords_reset_all(Coordinates* const* list, size_t n) {
    bool all = true;
    for (size_t i = 0; i < n; i++) {
        all = list[i]->setDefault() && all;
    }
    return all;
}

bool Coordinates::set(float* value, size_t axes) {
    if (_unread) {
        // The boot could not read this system, so RAM started from zeros
        // (final fix wave A7). Read it again before writing: the axes the
        // caller did not name keep their stored values.
        float     stored[MAX_N_AXIS] = {};
        size_t    len                = sizeof(stored);
        esp_err_t err                = coords_read_blob(_name, stored, &len);
        if (err == ESP_OK && len == sizeof(stored)) {
            for (size_t i = 0; i < MAX_N_AXIS; i++) {
                if (!bitnum_is_true(axes, i)) {
                    value[i] = stored[i];
                }
            }
            memcpy(_storedValue, stored, sizeof(_storedValue));
            _storedValid = true;
            _unread      = false;
        } else if (err == ESP_OK || err == ESP_ERR_NVS_NOT_FOUND || err == ESP_ERR_NVS_INVALID_LENGTH) {
            _unread = false;  // nothing usable stored: the value is written as given
        } else {
            // Still unreadable: the value applies in RAM only, and nothing
            // is written over the stored offset.
            memcpy(_currentValue, value, sizeof(_currentValue));
            if (!_saveFailureLogged) {
                _saveFailureLogged = true;
                log_error("Coordinates " << _name << ": offset applied for this session; persistence unconfirmed, the stored offset could not be read (error "
                                         << err << ")");
            }
            return false;
        }
    }
    // The value takes effect from RAM (gc_state.coord_system and get()).
    memcpy(_currentValue, value, sizeof(_currentValue));
    // Skip the write if NVS already holds this value (flash wear reduction).
    if (_storedValid && memcmp(_storedValue, value, sizeof(_storedValue)) == 0) {
        return true;
    }
    // The write stays synchronous. The planner drains first so the page erase
    // a write can trigger (~40 ms with the flash cache off) falls on a stopped
    // machine.
    if (FORCE_BUFFER_SYNC_DURING_NVS_WRITE) {
        protocol_buffer_synchronize();
    }
    esp_err_t err = coords_persist_blob(_name, _currentValue, MAX_N_AXIS);
    if (err != ESP_OK) {
        // What NVS now holds is unknown, so the next save writes again.
        _storedValid = false;
        if (!_saveFailureLogged) {
            _saveFailureLogged = true;
            log_error("Coordinates " << _name << ": offset applied for this session; persistence unconfirmed (error " << err << ")");
        }
        return false;
    }
    memcpy(_storedValue, _currentValue, sizeof(_storedValue));
    _storedValid       = true;
    _saveFailureLogged = false;
    return true;
}
