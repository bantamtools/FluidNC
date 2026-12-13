// Copyright (c) 2026 Bantam Tools
// Use of this source code is governed by a GPLv3 license (see LICENSE).
#pragma once

// The pairing state in flash: two alternating NVS blob slots, their codec,
// the boot-time read (with the one-time migration from the older multi-key
// layout) and the save. Pure and host-tested in tests/PairPersistTest.cpp
// against a fake NVS; the device implements Nvs and NvsOpener on nvs_*
// (PairingService.cpp).
//
// NVS namespace "bt_pair", keys "store_a" and "store_b" (blobs), format 1:
//   [0]       format = 1
//   [1..4]    seq, u32 little-endian: raised by one on every save
//   [5]       mode: 0 open, 1 enforcing (anything else: the blob is invalid)
//   [6..9]    generation, u32 little-endian
//   [10..41]  the device key, the X25519 private scalar (RFC 7748, little-endian)
//   [42]      n, the number of records, 0..8
//   then n times: one length byte (1..113), then that record (encodeRecord)
//   last 4    CRC-32 (IEEE 802.3, as zlib) of every byte before it, little-endian
// At most kMaxStoreLen bytes. A blob that fails any check is invalid as a
// whole.
//
// Two slots, and no write ever touches the copy that is current at that
// moment (one exception: the factory reset forced after a read-only boot that
// found no valid slot writes store_a first, which may be the unreadable,
// possibly newest, copy; the reset discards that state anyway). Every save makes two writes: the primary, to the slot that does
// not hold the current valid copy (seq one above it), and then the mirror,
// the same state to the other slot (seq one higher again), which by then is
// no longer current. Nothing erases a slot. The boot takes the valid slot
// with the higher seq. Whatever a failed or interrupted write does to the
// slot being written (ESP-IDF 4.4.6 can, on a failed multi-page replacement,
// erase chunks of that key's previous version), the other slot still holds a
// complete state. So after a reported failure of the primary the next boot
// finds the previous state or, if the write did land, the new one. After a
// failed mirror (Partial: the change is in effect, and only one slot holds
// it) the older state stays in the other slot until the next save, and comes
// back only if the newest slot is later lost. A set that returns
// ESP_ERR_NVS_REMOVE_FAILED has already published the new value (only the
// cleanup of the key's earlier version failed), so it counts as saved.
//
// Limits (not handled here; they affect every NVS setting): ESP-IDF 4.4.6's
// page garbage collection does not check its payload reads; a power loss
// while it erases a page can recopy a damaged page; after REMOVE_FAILED two
// indexes of one key can survive a restart, and lookup may then find the
// older; NVS may do its own cleanup even during a read; and the Arduino core
// erases the whole NVS partition when NVS reports no free pages or a new
// version at startup. NVS-layer corruption of that kind is not detected, so
// the machine may then load the older slot, or start as a fresh install if
// the partition was erased.
//
// A boot that cannot open the namespace or gets a read error (not
// NotFound) on a slot does not know which slot is newest. Saves are then
// refused until the next boot (Slots::readOnly), except the factory reset,
// which writes both slots (the recovery path when the error persists), and
// the machine enforces, keeping the devices and key of a valid slot it read.
//
// The older layout ("mode" u8, "gen" u32, "devkey" blob, "rec0".."rec7"
// blobs) is read only while no slot is valid. Migration saves both slots
// (store_a is the primary), and only after both have been written erases the
// older keys, so a failed migration, or one whose mirror failed, leaves them
// all in place as a second copy. A boot erases older keys left beside the
// slots only when both slots are valid and hold the same state. If the primary cannot be written for lack of space, a small marker ("mig_deferred") is saved and later boots run
// from the older keys without trying again; the next pairing change saves a
// slot, and the boot after it erases the older keys and the marker. If even
// the marker cannot be written, the failure is logged and the next boot tries
// the migration again.
//
// A fresh install is only an absent namespace. An existing namespace with no
// recognized key, or a read error on any probed key while no valid slot was
// read, fails closed (enforcing, no devices, a new key in RAM for USB
// recovery). A read error on an older key or the marker (not a record that
// fails to decode) is then treated like a slot read error: saves are refused
// until the next boot, except the factory reset. A valid slot wins over read
// errors on the older keys or the marker. A boot that loaded no usable state
// (Invalid) arms no repair, so only a real pairing change writes.
#include "PairStore.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <vector>

namespace Pairing {

// One paired-device record, version 1 (all lengths one unsigned byte):
//   [0] version = 1; 8 + client_id raw (8 bytes); 32 + K; n (0..32) + name;
//   m (1..36) + install_id. Ends exactly after install_id, at most 113 bytes.
// encodeRecord gives an empty vector for a record it cannot encode.
std::vector<uint8_t> encodeRecord(const Record& r);
bool                 decodeRecord(const uint8_t* data, size_t len, Record& out);

namespace Persist {

using Key32 = std::array<uint8_t, 32>;

constexpr uint8_t kStoreFormat  = 1;
constexpr size_t  kRecordMaxLen = 1 + 1 + 8 + 1 + 32 + 1 + 32 + 1 + 36;  // 113
constexpr size_t  kStoreHeader  = 1 + 4 + 1 + 4 + 32 + 1;                // 43
constexpr size_t  kMaxStoreLen  = kStoreHeader + MaxRecords * (1 + kRecordMaxLen) + 4;

extern const char* const kNamespace;    // "bt_pair"
extern const char* const kSlotKeys[2];  // "store_a", "store_b"
extern const char* const kDeferKey;     // "mig_deferred"

// CRC-32, IEEE 802.3 polynomial, reflected (as zlib's crc32).
uint32_t crc32(const uint8_t* p, size_t n);

// What one blob holds. Zeroes its device key and record keys when it goes.
struct Image {
    uint32_t            seq  = 0;
    Mode                mode = Mode::Enforcing;
    uint32_t            gen  = 0;
    Key32               devPriv {};
    std::vector<Record> recs;

    Image() = default;
    Image(const Image&) = default;
    // Zeroes this image's keys before taking the other's, so no key is left
    // in a record buffer the assignment frees or shrinks.
    Image& operator=(const Image& o);
    ~Image() { wipe(); }
    void wipe();
};

// Bytes that held a key: zeroed when they go. Reserved to kMaxStoreLen, so
// filling never reallocates and leaves no unzeroed copy behind; whoever
// shrinks the vector zeroes the bytes first (encodeImage does).
struct Secret {
    std::vector<uint8_t> bytes;
    Secret() { bytes.reserve(kMaxStoreLen); }
    Secret(const Secret&) = delete;
    Secret& operator=(const Secret&) = delete;
    ~Secret();
};

// False (and `out` empty) when a record does not encode or there are more
// than MaxRecords.
bool encodeImage(const Image& img, std::vector<uint8_t>& out);
// False on any failed check: length, CRC, format, mode, count, a record.
bool decodeImage(const uint8_t* data, size_t len, Image& out);

// Which slot holds the current valid copy, and its seq. current < 0: none.
// Owned by the caller (the Service, under its writer lock) and updated by
// save() only when the write succeeded.
// seq is 32 bits and raised twice per pairing change (primary and mirror),
// so it does not wrap in practice (2e9 changes).
struct Slots {
    int      current  = -1;
    uint32_t seq      = 0;
    bool     readOnly = false;  // the boot could not read a slot: every save is refused
};

// One open handle on bt_pair. Lengths for getBlob: `len` in is the buffer
// size, out is the stored size; a null `buf` asks only for the size.
class Nvs {
public:
    // RemoveFailed: a set published the new value but could not erase the
    // key's earlier version (ESP_ERR_NVS_REMOVE_FAILED).
    enum class R : uint8_t { Ok, NotFound, TooLong, NoSpace, RemoveFailed, Error };
    virtual ~Nvs() = default;
    virtual R getU8(const char* key, uint8_t& v)                      = 0;
    virtual R getU32(const char* key, uint32_t& v)                    = 0;
    virtual R getBlob(const char* key, uint8_t* buf, size_t& len)     = 0;
    virtual R setU8(const char* key, uint8_t v)                       = 0;
    virtual R setBlob(const char* key, const uint8_t* data, size_t n) = 0;
    virtual R eraseKey(const char* key)                               = 0;  // NotFound when absent
    virtual R commit()                                                = 0;
};

// Opens bt_pair, runs fn on the handle and closes it on every path (the
// handle is scope-bound). Returns NotFound when a read-only open finds no
// namespace, Error when the open fails, else Ok (fn ran).
class NvsOpener {
public:
    virtual ~NvsOpener() = default;
    virtual Nvs::R withHandle(bool write, const std::function<void(Nvs&)>& fn) = 0;
};

// What the boot-time read found.
struct BootRead {
    enum class Source : uint8_t {
        Fresh,    // no bt_pair namespace
        Store,    // a valid slot
        Legacy,   // no valid slot; the older keys, readable (some may be absent)
        Invalid,  // anything else: an open or read error, no valid slot, an empty namespace
    };
    Source source         = Source::Fresh;
    bool   keyFound       = false;  // image.devPriv came from flash
    bool   legacyPresent  = false;  // a key of the older layout (or the marker) is still there
    bool   deferred       = false;  // the migration marker is set
    size_t skippedRecords = 0;      // older-layout records skipped (too long, or not decoding)
    size_t skippedSlots   = 0;      // slot keys present but unreadable or failing their checks
    // Not (both slots valid and holding the same pairing state, seq aside):
    // the next pairing command must rewrite both slots (a pending repair),
    // and older keys beside the slots are kept.
    bool   slotsDiverge   = true;
    Slots  slots;                   // the valid slot chosen, if any
    Image  image;
};

// The same pairing state: mode, generation, device key and records (seq aside).
bool sameState(const Image& a, const Image& b);

BootRead readAtBoot(NvsOpener& opener);

// The key operations the boot needs (mbedTLS on the device).
struct KeyOps {
    std::function<bool(const Key32& priv, Key32& pub)> derive;    // false: not a valid key
    std::function<bool(Key32& priv, Key32& pub)>       generate;  // false: no key
};

// Partial: the primary write succeeded (the change is saved and in effect)
// but the mirror failed, so only one slot holds it.
enum class Saved : uint8_t { Ok, Partial, NoSpace, Failed };
bool saved(Saved r);  // Ok or Partial: the primary write is durable

struct BootResult {
    BootRead::Source source = BootRead::Source::Fresh;
    Image            image;             // the state to load into RAM
    Key32            devPub {};
    bool             keyReady       = false;  // a valid device key is in image.devPriv
    bool             wrote          = false;  // a slot was written at this boot
    bool             deferred       = false;  // migration is deferred (marker set, or set now)
    Saved            migration      = Saved::Ok;  // the migration write's result, when one ran
    size_t           skippedRecords = 0;
    size_t           skippedSlots   = 0;
    bool             markerFailed   = false;  // deferral wanted, but the marker could not be written
    // The next pairing command must rewrite both slots first: the slots did
    // not hold the same valid state at boot (a partial or interrupted save,
    // a missing or invalid slot), or this boot's own write ended Partial.
    // Derived from storage; nothing is written at boot for it. Never set
    // after an Invalid boot: no usable stored state was loaded, and a command
    // that changes nothing must not overwrite the stored devices.
    bool             repairPending  = true;
    Slots            slots;
};

// The whole boot: read, choose the device key and the mode, and write when
// needed. A malformed stored key fails closed like an invalid blob. With no
// valid device key the mode is enforcing. Writes only when allowWrite, and
// only: a fresh namespace (both slots), a legacy layout not deferred (saved
// to both slots, the older keys erased after both; on NoSpace the marker is
// set), or older keys or the marker left beside two valid, equal slots
// (erased). Nothing is
// written to an invalid namespace, and no slot is written without a valid
// device key.
BootResult boot(NvsOpener& opener, bool wifiStaCredentialsExist, const KeyOps& keys, bool allowWrite);

// Warnings from a save that still counts as saved.
struct SaveNotes {
    bool removeFailed = false;  // a set reported RemoveFailed (treated as saved)
};

// The one save: two writes, both under one call. Refused (Failed, nothing
// opened) when slots.readOnly, unless `force` (the factory reset, the
// recovery path after a read-only boot).
//  1. The primary: encode(seq, out) fills the bytes first, for seq =
//     slots.seq + 1 (an exception there, or an empty result, touches no
//     flash and opens nothing). Then the slot that does not hold the current
//     copy is set and committed. On failure `slots` is unchanged (the next
//     save targets the same slot again) and that result is returned.
//  2. The mirror: the same state again to the other slot (now not current),
//     seq one higher. Its failure, or an exception, gives Partial.
// `slots` moves with each write that succeeds. When eraseLegacy, the older
// keys and the marker are erased once both writes succeeded (best effort);
// after a Partial they stay. Ok clears slots.readOnly: both slots then hold
// the state.
Saved save(NvsOpener& opener, Slots& slots, const std::function<void(uint32_t seq, std::vector<uint8_t>&)>& encode,
           bool eraseLegacy = false, SaveNotes* notes = nullptr, bool force = false);

}  // namespace Persist
}  // namespace Pairing
