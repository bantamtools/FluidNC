// Copyright (c) 2026 Bantam Tools
// Use of this source code is governed by a GPLv3 license (see LICENSE).
#include "PairPersist.h"

#include "Bts1.h"
#include "PairCrypto.h"

#include <cstring>
#include <utility>

namespace Pairing {

namespace {
constexpr uint8_t kRecordVersion = 1;

// The older layout's keys, read once and then erased (PairPersist.h).
const char* const kLegacyMode   = "mode";
const char* const kLegacyGen    = "gen";
const char* const kLegacyDevkey = "devkey";
const char* const kLegacyRecs[MaxRecords] = { "rec0", "rec1", "rec2", "rec3", "rec4", "rec5", "rec6", "rec7" };

// Zeroes a byte vector that held a key, on every path.
struct WipeBytes {
    std::vector<uint8_t>& v;
    ~WipeBytes() { PairCrypto::secureZero(v.data(), v.size()); }
};
}

std::vector<uint8_t> encodeRecord(const Record& r) {
    std::vector<uint8_t> out;
    out.reserve(Persist::kRecordMaxLen);
    uint8_t id[8];
    if (!Bts1::fromHex(r.clientId, id, sizeof(id)) || r.name.size() > 32 || r.installId.empty() || r.installId.size() > 36) {
        return out;  // empty: not encodable
    }
    out.push_back(kRecordVersion);
    out.push_back(8);
    out.insert(out.end(), id, id + 8);
    out.push_back(32);
    out.insert(out.end(), r.key.begin(), r.key.end());
    out.push_back(static_cast<uint8_t>(r.name.size()));
    out.insert(out.end(), r.name.begin(), r.name.end());
    out.push_back(static_cast<uint8_t>(r.installId.size()));
    out.insert(out.end(), r.installId.begin(), r.installId.end());
    return out;
}

bool decodeRecord(const uint8_t* data, size_t len, Record& out) {
    size_t pos = 0;
    // One length-prefixed field; false when it runs past the end or its
    // length is outside [minLen, maxLen].
    auto field = [&](size_t minLen, size_t maxLen, const uint8_t*& p, size_t& n) {
        if (pos >= len) {
            return false;
        }
        n = data[pos++];
        if (n < minLen || n > maxLen || len - pos < n) {
            return false;
        }
        p = data + pos;
        pos += n;
        return true;
    };
    if (len < 1 || len > Persist::kRecordMaxLen || data[pos++] != kRecordVersion) {
        return false;
    }
    const uint8_t *id, *key, *name, *inst;
    size_t         idN, keyN, nameN, instN;
    if (!field(8, 8, id, idN) || !field(32, 32, key, keyN) || !field(0, 32, name, nameN) || !field(1, 36, inst, instN) ||
        pos != len) {
        return false;
    }
    out.clientId = Bts1::toHex(id, idN);
    memcpy(out.key.data(), key, keyN);
    out.name.assign(reinterpret_cast<const char*>(name), nameN);
    out.installId.assign(reinterpret_cast<const char*>(inst), instN);
    return true;
}

namespace Persist {

const char* const kNamespace   = "bt_pair";
const char* const kSlotKeys[2] = { "store_a", "store_b" };
const char* const kDeferKey    = "mig_deferred";

uint32_t crc32(const uint8_t* p, size_t n) {
    uint32_t c = 0xFFFFFFFFu;
    for (size_t i = 0; i < n; ++i) {
        c ^= p[i];
        for (int b = 0; b < 8; ++b) {
            c = (c >> 1) ^ (0xEDB88320u & (0u - (c & 1u)));
        }
    }
    return c ^ 0xFFFFFFFFu;
}

void Image::wipe() {
    PairCrypto::secureZero(devPriv.data(), devPriv.size());
    for (Record& r : recs) {
        PairCrypto::secureZero(r.key.data(), r.key.size());
    }
}

Image& Image::operator=(const Image& o) {
    if (this != &o) {
        wipe();  // the records the copy frees or overwrites hold keys
        seq     = o.seq;
        mode    = o.mode;
        gen     = o.gen;
        devPriv = o.devPriv;
        recs    = o.recs;
    }
    return *this;
}

Secret::~Secret() {
    PairCrypto::secureZero(bytes.data(), bytes.size());
}

namespace {
void putU32(std::vector<uint8_t>& out, uint32_t v) {
    for (int i = 0; i < 4; ++i) {
        out.push_back(static_cast<uint8_t>(v >> (8 * i)));
    }
}
uint32_t getU32le(const uint8_t* p) {
    uint32_t v = 0;
    for (int i = 0; i < 4; ++i) {
        v |= static_cast<uint32_t>(p[i]) << (8 * i);
    }
    return v;
}
}  // namespace

bool encodeImage(const Image& img, std::vector<uint8_t>& out) {
    PairCrypto::secureZero(out.data(), out.size());
    out.clear();
    if (img.recs.size() > MaxRecords) {
        return false;
    }
    if (out.capacity() < kMaxStoreLen) {
        out.reserve(kMaxStoreLen);  // empty here: nothing is left behind
    }
    out.push_back(kStoreFormat);
    putU32(out, img.seq);
    out.push_back(static_cast<uint8_t>(img.mode == Mode::Open ? 0 : 1));
    putU32(out, img.gen);
    out.insert(out.end(), img.devPriv.begin(), img.devPriv.end());
    out.push_back(static_cast<uint8_t>(img.recs.size()));
    for (const Record& r : img.recs) {
        std::vector<uint8_t> one = encodeRecord(r);
        WipeBytes            wipeOne { one };
        if (one.empty() || one.size() > kRecordMaxLen) {
            PairCrypto::secureZero(out.data(), out.size());
            out.clear();
            return false;
        }
        out.push_back(static_cast<uint8_t>(one.size()));
        out.insert(out.end(), one.begin(), one.end());
    }
    putU32(out, crc32(out.data(), out.size()));
    return true;
}

bool decodeImage(const uint8_t* data, size_t len, Image& out) {
    if (data == nullptr || len < kStoreHeader + 4 || len > kMaxStoreLen) {
        return false;
    }
    const size_t body = len - 4;
    if (crc32(data, body) != getU32le(data + body)) {
        return false;
    }
    if (data[0] != kStoreFormat || data[5] > 1 || data[kStoreHeader - 1] > MaxRecords) {
        return false;
    }
    Image img;
    img.seq  = getU32le(data + 1);
    img.mode = data[5] == 0 ? Mode::Open : Mode::Enforcing;
    img.gen  = getU32le(data + 6);
    memcpy(img.devPriv.data(), data + 10, img.devPriv.size());
    const size_t n = data[kStoreHeader - 1];
    img.recs.reserve(MaxRecords);  // no reallocation leaves a key behind
    size_t pos = kStoreHeader;
    for (size_t i = 0; i < n; ++i) {
        if (pos >= body) {
            return false;
        }
        const size_t l = data[pos++];
        if (l == 0 || l > kRecordMaxLen || body - pos < l) {
            return false;
        }
        Record     r;
        const bool ok = decodeRecord(data + pos, l, r);
        if (ok) {
            img.recs.push_back(r);
        }
        PairCrypto::secureZero(r.key.data(), r.key.size());
        if (!ok) {
            return false;
        }
        pos += l;
    }
    if (pos != body) {
        return false;
    }
    out = img;
    return true;
}

namespace {

bool present(Nvs::R r) {
    return r == Nvs::R::Ok || r == Nvs::R::TooLong;
}

// Probes every key of the older layout: `found` when any is there, `error`
// when any probe answered something other than found or NotFound.
void probeLegacy(Nvs& h, bool& found, bool& error) {
    auto note = [&](Nvs::R r) {
        if (present(r)) {
            found = true;
        } else if (r != Nvs::R::NotFound) {
            error = true;
        }
    };
    uint8_t  m;
    uint32_t g;
    size_t   len = 0;
    note(h.getU8(kLegacyMode, m));
    note(h.getU32(kLegacyGen, g));
    note(h.getBlob(kLegacyDevkey, nullptr, len));
    for (const char* k : kLegacyRecs) {
        len = 0;
        note(h.getBlob(k, nullptr, len));
    }
}

// The older multi-key layout, read the way the pre-blob firmware read it: a
// missing key takes its default (mode enforcing, gen 0, no key), a record
// that is too long or does not decode is skipped (and counted), and any other
// read error makes the whole namespace Invalid.
void readLegacy(Nvs& h, BootRead& r) {
    bool readable  = true;
    bool readError = false;  // not a decode failure: a read error makes the boot read-only
    r.source       = BootRead::Source::Legacy;

    uint8_t m = 1;
    Nvs::R  g = h.getU8(kLegacyMode, m);
    if (g == Nvs::R::Ok) {
        r.image.mode = m == static_cast<uint8_t>(Mode::Open) ? Mode::Open : Mode::Enforcing;
    } else if (g != Nvs::R::NotFound) {
        readable  = false;
        readError = true;
    }

    g = h.getU32(kLegacyGen, r.image.gen);
    if (g == Nvs::R::NotFound) {
        r.image.gen = 0;
    } else if (g != Nvs::R::Ok) {
        readable  = false;
        readError = true;
    }

    size_t klen = r.image.devPriv.size();
    g           = h.getBlob(kLegacyDevkey, r.image.devPriv.data(), klen);
    if (g == Nvs::R::Ok && klen == r.image.devPriv.size()) {
        r.keyFound = true;
    } else if (g != Nvs::R::NotFound) {
        readable = false;  // includes a blob of the wrong length
        readError |= g != Nvs::R::Ok && g != Nvs::R::TooLong;
    }

    r.image.recs.reserve(MaxRecords);
    for (size_t i = 0; i < MaxRecords && readable; ++i) {
        uint8_t buf[kRecordMaxLen];
        size_t  blen = sizeof(buf);
        g            = h.getBlob(kLegacyRecs[i], buf, blen);
        if (g == Nvs::R::NotFound) {
            continue;
        }
        if (g == Nvs::R::TooLong) {
            ++r.skippedRecords;
            continue;
        }
        if (g != Nvs::R::Ok) {
            readable  = false;
            readError = true;
            break;
        }
        Record     rec;
        const bool ok = decodeRecord(buf, blen, rec);
        PairCrypto::secureZero(buf, sizeof(buf));
        if (ok) {
            r.image.recs.push_back(rec);
        } else {
            ++r.skippedRecords;
        }
        PairCrypto::secureZero(rec.key.data(), rec.key.size());
    }
    if (!readable) {
        r.source = BootRead::Source::Invalid;
    }
    if (readError) {
        r.slots.readOnly = true;  // as for a slot read error (final fix wave A2)
    }
}

// Best effort: a slot is already committed when this runs.
void eraseLegacyKeys(Nvs& h) {
    h.eraseKey(kLegacyMode);
    h.eraseKey(kLegacyGen);
    h.eraseKey(kLegacyDevkey);
    for (const char* k : kLegacyRecs) {
        h.eraseKey(k);
    }
    h.eraseKey(kDeferKey);
    h.commit();
}

}  // namespace

bool sameState(const Image& a, const Image& b) {
    if (a.mode != b.mode || a.gen != b.gen || a.devPriv != b.devPriv || a.recs.size() != b.recs.size()) {
        return false;
    }
    for (size_t i = 0; i < a.recs.size(); ++i) {
        const Record& x = a.recs[i];
        const Record& y = b.recs[i];
        if (x.clientId != y.clientId || x.key != y.key || x.name != y.name || x.installId != y.installId) {
            return false;
        }
    }
    return true;
}

BootRead readAtBoot(NvsOpener& opener) {
    BootRead r;
    Secret   buf;
    buf.bytes.resize(kMaxStoreLen);  // within the reserved capacity
    const Nvs::R opened = opener.withHandle(false, [&](Nvs& h) {
        bool  probeError = false;  // a non-slot probe gave a read error
        Image best;
        Image first;  // the first valid slot, to compare with the second
        int   valid = 0;
        for (int i = 0; i < 2; ++i) {
            size_t       len = buf.bytes.size();
            const Nvs::R g   = h.getBlob(kSlotKeys[i], buf.bytes.data(), len);
            if (g == Nvs::R::NotFound) {
                continue;
            }
            Image img;
            if (g == Nvs::R::Ok && decodeImage(buf.bytes.data(), len, img)) {
                if (++valid == 1) {
                    first = img;
                } else {
                    r.slotsDiverge = !sameState(first, img);  // both valid: same state?
                }
                // The higher seq wins; store_a on a tie, which no save makes.
                if (r.slots.current < 0 || img.seq > r.slots.seq) {
                    r.slots.current = i;
                    r.slots.seq     = img.seq;
                    best            = img;
                }
                continue;
            }
            ++r.skippedSlots;
            if (g != Nvs::R::Ok && g != Nvs::R::TooLong) {
                r.slots.readOnly = true;  // its seq is unknown: never guess which slot is newest
            }
        }
        uint8_t      d;
        const Nvs::R dr = h.getU8(kDeferKey, d);
        r.deferred      = dr == Nvs::R::Ok;
        probeError      = !present(dr) && dr != Nvs::R::NotFound;
        bool legacy     = false;
        probeLegacy(h, legacy, probeError);
        r.legacyPresent = legacy || present(dr);

        if (r.slots.current >= 0) {
            r.source   = BootRead::Source::Store;
            r.keyFound = true;
            r.image    = best;
        } else if (r.slots.readOnly || probeError) {
            r.source         = BootRead::Source::Invalid;  // a read error: fail closed
            r.slots.readOnly = true;  // and, as for a slot read error, refuse saves until the next boot (A2)
        } else if (legacy) {
            readLegacy(h, r);  // no valid slot: the migration never completed
        } else {
            // Slots failing their checks, or an existing namespace with no
            // recognized key: fail closed. Only an absent namespace is fresh.
            r.source = BootRead::Source::Invalid;
        }
    });
    if (opened == Nvs::R::NotFound) {
        r.source = BootRead::Source::Fresh;
    } else if (opened != Nvs::R::Ok) {
        r.source         = BootRead::Source::Invalid;
        r.slots.readOnly = true;
    }
    if (r.source == BootRead::Source::Fresh || r.source == BootRead::Source::Invalid) {
        r.image.wipe();
        r.image                = Image();
        r.keyFound             = false;
        const bool readOnly    = r.slots.readOnly;
        r.slots                = Slots();
        r.slots.readOnly       = readOnly;
    }
    return r;
}

namespace {

// One write: the slot that does not hold the current copy, seq one above it.
// The other slot is not touched. On Ok `slots` moves to the slot written.
Saved writeOne(NvsOpener& opener, Slots& slots, const std::function<void(uint32_t seq, std::vector<uint8_t>&)>& encode, SaveNotes* notes) {
    const uint32_t seq    = slots.seq + 1;
    const int      target = slots.current == 0 ? 1 : 0;  // never the slot holding the current copy
    Secret         s;
    encode(seq, s.bytes);  // before any open: a throw here touches nothing
    if (s.bytes.empty()) {
        return Saved::Failed;
    }
    Saved        res    = Saved::Failed;
    const Nvs::R opened = opener.withHandle(true, [&](Nvs& h) {
        Nvs::R w = h.setBlob(kSlotKeys[target], s.bytes.data(), s.bytes.size());
        if (w == Nvs::R::RemoveFailed) {
            // The new value is published; only erasing the key's earlier
            // version failed. Count it as saved, so RAM, `slots` and the next
            // boot agree and the next save does not reuse this target and seq.
            if (notes != nullptr) {
                notes->removeFailed = true;
            }
            w = Nvs::R::Ok;
        }
        // On ESP-IDF 4.4.6 nvs_commit is a no-op and a set that returned Ok is
        // already durable; a commit failure is still reported as a failure.
        // Either way the other slot holds a complete copy.
        if (w == Nvs::R::Ok) {
            w = h.commit();
        }
        if (w == Nvs::R::Ok) {
            res = Saved::Ok;
        } else if (w == Nvs::R::NoSpace) {
            res = Saved::NoSpace;
        }
    });
    if (opened != Nvs::R::Ok) {
        return Saved::Failed;
    }
    if (res == Saved::Ok) {
        slots.current = target;
        slots.seq     = seq;
    }
    return res;
}

}  // namespace

Saved save(NvsOpener&                                                      opener,
           Slots&                                                          slots,
           const std::function<void(uint32_t seq, std::vector<uint8_t>&)>& encode,
           bool                                                            eraseLegacy,
           SaveNotes*                                                      notes,
           bool                                                            force) {
    if (slots.readOnly && !force) {
        return Saved::Failed;  // the boot could not read a slot: which one is newest is unknown
    }
    const Saved primary = writeOne(opener, slots, encode, notes);
    if (primary != Saved::Ok) {
        return primary;
    }
    // The mirror: the same state again, to the other slot (now not current),
    // so both slots hold it. The primary is already durable, so nothing may
    // escape from here: an exception (its encode allocates) is a failed
    // mirror.
    Saved mirror = Saved::Failed;
    try {
        mirror = writeOne(opener, slots, encode, notes);
    } catch (...) {
    }
    if (eraseLegacy && mirror == Saved::Ok) {
        // Best effort, once both slots hold the state (final fix wave A3): the
        // older keys and the marker. After a failed mirror they stay, as a
        // second copy, until a boot finds both slots valid and equal.
        opener.withHandle(true, [](Nvs& h) { eraseLegacyKeys(h); });
    }
    if (mirror != Saved::Ok) {
        return Saved::Partial;
    }
    slots.readOnly = false;  // both slots now hold this state (the factory reset's recovery)
    return Saved::Ok;
}

bool saved(Saved r) {
    return r == Saved::Ok || r == Saved::Partial;
}

BootResult boot(NvsOpener& opener, bool wifiStaCredentialsExist, const KeyOps& keys, bool allowWrite) {
    BootResult res;
    BootRead   r       = readAtBoot(opener);
    res.source         = r.source;
    res.skippedRecords = r.skippedRecords;
    res.skippedSlots   = r.skippedSlots;
    res.repairPending  = r.slotsDiverge;  // derived from storage; no write here
    res.slots          = r.slots;
    bool valid         = r.source == BootRead::Source::Store || r.source == BootRead::Source::Legacy;
    if (valid) {
        res.image = r.image;
    }
    r.image.wipe();

    if (valid && r.keyFound) {
        if (keys.derive && keys.derive(res.image.devPriv, res.devPub)) {
            res.keyReady = true;
        } else {
            // A malformed stored key fails closed, like an invalid blob. The
            // slot state is kept, so the next save goes to the other slot with
            // a higher seq and wins over the slot holding the bad key.
            valid      = false;
            res.source = BootRead::Source::Invalid;
        }
    }
    if (!valid) {
        res.image.wipe();
        res.image = Image();
    }
    if (res.source == BootRead::Source::Invalid) {
        // No usable stored state was loaded (final fix wave A2): a command
        // that changes nothing must not write this empty state over the
        // stored devices. A real change still saves, as on main.
        res.repairPending = false;
    }
    if (!res.keyReady) {
        res.keyReady = keys.generate && keys.generate(res.image.devPriv, res.devPub);
        if (!res.keyReady) {
            PairCrypto::secureZero(res.image.devPriv.data(), res.image.devPriv.size());
            res.devPub.fill(0);
        }
    }
    const bool existed = res.source != BootRead::Source::Fresh;
    res.image.mode     = bootMode(existed, valid, valid && res.image.mode == Mode::Open, wifiStaCredentialsExist, res.keyReady);
    if (res.slots.readOnly) {
        // The newest state is unknown (the unreadable slot may be newer), so
        // never open; the slot that was read keeps its devices and key.
        res.image.mode = Mode::Enforcing;
    }
    res.deferred       = res.source == BootRead::Source::Legacy && r.deferred;

    if (!allowWrite || res.slots.readOnly) {
        return res;
    }
    const bool legacy = res.source == BootRead::Source::Legacy;
    if (res.keyReady && (res.source == BootRead::Source::Fresh || (legacy && !r.deferred))) {
        Image& img    = res.image;
        res.migration = save(
            opener,
            res.slots,
            [&img](uint32_t seq, std::vector<uint8_t>& out) {
                img.seq = seq;
                encodeImage(img, out);
            },
            legacy);
        res.wrote         = saved(res.migration);
        res.repairPending = res.migration != Saved::Ok;  // both slots written only on Ok
        if (legacy && res.migration == Saved::NoSpace) {
            // Keep running from the older keys, and stop trying at boot: the
            // next pairing change saves a slot (PairPersist.h).
            res.deferred      = true;
            bool         set  = false;
            const Nvs::R open = opener.withHandle(true, [&set](Nvs& h) {
                const Nvs::R w = h.setU8(kDeferKey, 1);
                set            = (w == Nvs::R::Ok || w == Nvs::R::RemoveFailed) && h.commit() == Nvs::R::Ok;
            });
            // Not written (the partition is that full): logged, and the next
            // boot tries the migration again.
            res.markerFailed = open != Nvs::R::Ok || !set;
        }
    } else if (res.source == BootRead::Source::Store && r.legacyPresent && !r.slotsDiverge) {
        // Only once both slots are valid and equal (final fix wave A3): with
        // one valid slot the older keys are the second copy.
        opener.withHandle(true, [](Nvs& h) { eraseLegacyKeys(h); });
    }
    return res;
}

}  // namespace Persist
}  // namespace Pairing
