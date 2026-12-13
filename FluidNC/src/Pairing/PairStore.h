// Copyright (c) 2026 Bantam Tools
// Use of this source code is governed by a GPLv3 license (see LICENSE).
#pragma once

// The paired-device store, the enforcement mode and the per-client counter
// table. Pure and host-tested in tests/PairStoreTest.cpp; no Arduino types.
// Persistence (NVS) is layered on top via load() (PairPersist.h).
#include "PairCrypto.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <string>
#include <vector>

namespace Pairing {

enum class Mode : uint8_t { Open = 0, Enforcing = 1 };

struct Record {
    std::string           clientId;  // 16 lowercase hex characters (8 bytes)
    std::array<uint8_t, 32> key {};
    std::string           name;       // at most 32 UTF-8 bytes
    std::string           installId;  // 1 to 36 ASCII characters
};

constexpr size_t MaxRecords = 8;

// Removes v[i] so that no copy of its key, or of any other record's key, is
// left in the vector's spare capacity: the later records are move-assigned
// down in place (no temporaries), and the vacated tail slot, which holds a
// duplicate of the last key, is zeroed before it is destroyed. (A plain
// vector::erase destroys that duplicate with its key intact.)
template <class V>
void eraseWiped(V& v, size_t i) {
    std::move(v.begin() + i + 1, v.end(), v.begin() + i);
    PairCrypto::secureZero(v.back().key.data(), v.back().key.size());
    v.pop_back();
}

// Key hygiene: every store keeps capacity for MaxRecords (the constructors,
// copy assignment and load ensure it), so add never reallocates and frees a
// buffer that still holds keys. Keys are zeroed before any record is
// dropped (forget, forgetAll, load, assignment, destruction).
class PairStore {
public:
    PairStore();
    PairStore(const PairStore& o);
    PairStore(PairStore&& o) noexcept;
    PairStore& operator=(const PairStore& o);
    PairStore& operator=(PairStore&& o) noexcept;
    ~PairStore();

    enum class AddResult { Added, Replaced, Full, BadInput };

    Mode                       mode() const { return _mode; }
    uint32_t                   generation() const { return _gen; }
    const std::vector<Record>& records() const { return _records; }
    const Record*              find(const std::string& clientId) const;

    // Replaces a record with the same installId; Full at 8 when nothing is
    // replaced. Success moves the mode to Enforcing and bumps the generation.
    // The by-value `r` has its key zeroed on every return.
    AddResult add(Record r);
    // Bump the generation; never change the mode.
    bool forget(const std::string& clientId);
    void forgetAll();
    // The only way back to Open.
    void allowOpen();
    // Restore persisted state; does not bump anything.
    void load(Mode m, uint32_t gen, std::vector<Record> recs);
    // Zeroes every record's key (PairCrypto::secureZero) and changes
    // nothing else. The Service calls it on each store copy it drops.
    void wipeKeys();

private:
    // Grows capacity to MaxRecords (moving the records and zeroing the old
    // buffer's keys) when it is short, e.g. in a moved-from store.
    void ensureCapacity();

    Mode                _mode = Mode::Enforcing;  // fail closed until loaded
    uint32_t            _gen  = 0;
    std::vector<Record> _records;
};

// No valid device key: Enforcing (never open with an empty kid). Otherwise:
// existed and readable: stored mode; existed but unreadable: Enforcing;
// did not exist: Open when Wi-Fi station credentials exist, else Enforcing.
Mode bootMode(bool namespaceExisted, bool namespaceReadable, bool storedMode_isOpen, bool wifiStaCredentialsExist, bool deviceKeyReady);

// One counter per client; accept only strictly increasing values.
class CounterTable {
public:
    bool     accept(const std::string& clientId, uint64_t ctr);
    uint64_t last(const std::string& clientId) const;
    void     drop(const std::string& clientId);

private:
    std::map<std::string, uint64_t> _last;
};

// The result of a Service mutation (PairingService.h).
enum class Tx { Ok, Refused /* job running */, Full, BadInput, NotFound, StorageError };

Tx toTx(PairStore::AddResult r);

// The pure half of a Service transaction (copy, mutate, persist), host-tested
// with an injected persist. Copies `current` into `next`, raises next's
// generation to at least `genFloor` (so a re-initialised namespace never
// reuses a stored gen), applies `mutate`. A mutate result other than Ok is
// returned with persist never called. Otherwise `removed` is computed and
// then persist(next) runs; false gives StorageError. Nothing after a
// successful persist allocates (requirement b of the guarded add). On Ok, `next` is the state to commit and `removed` the
// client ids present in `current` but not in `next` (their counters must go).
// `current` is never modified, so a failure leaves the live store unchanged.
// repair: set (non-empty) when the slots may differ (a partial save). Then a
// mutate that ends without a change (NotFound, Full, BadInput) calls
// repair(current) instead of writing nothing, so both slots are rewritten;
// the mutate's result is returned when repair returns true, StorageError
// when it returns false. A mutate that changes the store goes through
// persist as usual (its save writes both slots).
Tx stageTransaction(const PairStore&                         current,
                    uint32_t                                 genFloor,
                    const std::function<Tx(PairStore&)>&     mutate,
                    const std::function<bool(const PairStore&)>& persist,
                    PairStore&                               next,
                    std::vector<std::string>&                removed,
                    const std::function<bool(const PairStore&)>& repair = {});

}  // namespace Pairing
