// Copyright (c) 2022 Mitch Bradley
// Use of this source code is governed by a GPLv3 license that can be found in the LICENSE file.

#include "FluidPath.h"
#ifdef USE_SDMMC
#include "Driver/sdmmc.h"
#else
#include "Driver/sdspi.h"
#endif
#include "Config.h"
#include "Error.h"
#include "HashFS.h"
#include "Machine/MachineConfig.h"

std::atomic<int> FluidPath::_refcnt { 0 };

// canonicalPath() is reentrant: FluidPaths are built on the HTTP, protocol
// and polling tasks at once.
FluidPath::FluidPath(const char* name, const char* fs, std::error_code* ecptr) : std::filesystem::path(canonicalPath(name, fs)) {
    auto mount = *(++begin());  // Use the path iterator to get the first component
    _isSD      = mount == "sd";

    if (_isSD) {
        if (_refcnt == 0) {
            std::error_code ec = sd_mount();
            if (ec) {
                if (ecptr) {
                    *ecptr = ec;
                    _isSD  = false;  // no reference was taken, so the destructor must release none
                    return;
                }
                throw stdfs::filesystem_error { "SD card is inaccessible", ec };
            }
        }
        ++_refcnt;
    }
    // log_debug("construct " << _isSD << " " << _refcnt);
}

FluidPath::FluidPath(const FluidPath& o) : path(o), _isSD(o._isSD) {
    if (this != &o && _isSD) {
        ++_refcnt;
    }
    // log_debug("path construct " << _isSD << " " << _refcnt);
}

FluidPath::FluidPath(FluidPath&& o) : path(std::move(o)), _isSD(o._isSD) {
    if (this != &o) {
        // After a move, the other object is dead so we do not want
        // to decrement the refcount on destruction
        o._isSD = false;
    }
    // log_debug(" move construct " << _isSD << " " << _refcnt);
}

FluidPath& FluidPath::operator=(const FluidPath& o) {
    stdfs::path::operator=(o);

    _isSD = o._isSD;
    if (&o != this && _isSD) {
        ++_refcnt;
    }
    // log_debug(" copy assign " << _isSD << " " << _refcnt);
    return *this;
}

FluidPath& FluidPath::operator=(FluidPath&& o) {
    std::swap(_isSD, o._isSD);
    stdfs::path::operator=(std::move(o));
    // log_debug(" move assign " << _isSD << " " << _refcnt);
    return *this;
}

FluidPath::~FluidPath() {
    // log_debug("~ refcnt " << _isSD << " " << _refcnt);
    if (!_isSD) {
        return;
    }
    // Decrement only a positive count, in one step, so two tasks dropping
    // the last references together cannot drive it below zero (T14 review).
    int n = _refcnt.load();
    while (n > 0 && !_refcnt.compare_exchange_weak(n, n - 1)) {}
    if (n == 1 && config && config->_oled) {
        config->_oled->_menu->print_current_menu();
    }
}
