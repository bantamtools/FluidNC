// Copyright (c) 2026 Bantam Tools
// Use of this source code is governed by a GPLv3 license (see LICENSE).
#pragma once

// Pure input rules for the $Pair/* commands. Host-tested in
// tests/PairInputTest.cpp; no Arduino or device types.
#include <cstdint>
#include <string>

namespace Pairing {

// name: at most 32 bytes, none of ',' '[' ']'.
bool validName(const std::string& name);
// install_id: 1 to 36 characters from [A-Za-z0-9-].
bool validInstallId(const std::string& id);
// Splits "<name>,<install_id>" at the LAST comma (the name may not contain
// one, so a comma can only separate), then validates both. False on any
// violation, leaving name and installId unspecified.
bool parseAddArgs(const char* value, std::string& name, std::string& installId);
// $Pair/Add's checks, in order, before anything is drawn or written: the
// arguments (parseAddArgs), then the device key (`kid` must be a valid kid,
// PairCrypto::isKid; empty when the machine has no usable device key).
enum class AddCheck { Usage, KeyNotReady, Ok };
AddCheck checkAdd(const char* value, const std::string& kid, std::string& name, std::string& installId);
// A client id: exactly 16 lowercase hex characters.
bool validClientId(const std::string& id);
// Lowercase hex of `len` bytes.
std::string toHex(const uint8_t* data, size_t len);

}  // namespace Pairing
