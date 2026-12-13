// Copyright (c) 2026 Bantam Tools
// Use of this source code is governed by a GPLv3 license (see LICENSE).
#include "PairStore.h"

#include "PairCrypto.h"

#include <algorithm>
#include <utility>

namespace Pairing {

namespace {
bool validClientId(const std::string& s) {
    if (s.size() != 16) {
        return false;
    }
    for (char c : s) {
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) {
            return false;
        }
    }
    return true;
}
bool validInstallId(const std::string& s) {
    if (s.empty() || s.size() > 36) {
        return false;
    }
    for (unsigned char c : s) {
        if (c < 0x20 || c > 0x7e) {
            return false;
        }
    }
    return true;
}
bool validRecord(const Record& r) {
    return validClientId(r.clientId) && validInstallId(r.installId) && r.name.size() <= 32;
}
}

PairStore::PairStore() {
    _records.reserve(MaxRecords);
}

PairStore::PairStore(const PairStore& o) : _mode(o._mode), _gen(o._gen) {
    _records.reserve(MaxRecords);
    _records = o._records;  // within capacity: copies in place
}

PairStore::PairStore(PairStore&& o) noexcept : _mode(o._mode), _gen(o._gen), _records(std::move(o._records)) {}

PairStore& PairStore::operator=(const PairStore& o) {
    if (this != &o) {
        ensureCapacity();
        wipeKeys();             // records past o's size are destroyed below
        _records = o._records;  // within capacity: reuses this buffer
        _mode    = o._mode;
        _gen     = o._gen;
    }
    return *this;
}

PairStore& PairStore::operator=(PairStore&& o) noexcept {
    if (this != &o) {
        wipeKeys();  // this buffer is freed by the move
        _records = std::move(o._records);
        _mode    = o._mode;
        _gen     = o._gen;
    }
    return *this;
}

PairStore::~PairStore() {
    wipeKeys();
}

void PairStore::ensureCapacity() {
    if (_records.capacity() >= MaxRecords) {
        return;
    }
    std::vector<Record> grown;
    grown.reserve(MaxRecords);
    for (Record& r : _records) {
        grown.push_back(std::move(r));  // the key array is copied
    }
    wipeKeys();  // the old buffer's copies
    _records.swap(grown);
}

const Record* PairStore::find(const std::string& clientId) const {
    for (const Record& r : _records) {
        if (r.clientId == clientId) {
            return &r;
        }
    }
    return nullptr;
}

PairStore::AddResult PairStore::add(Record r) {
    // Moving a Record copies its key array, so the parameter keeps K.
    struct WipeKey {
        Record& r;
        ~WipeKey() { PairCrypto::secureZero(r.key.data(), r.key.size()); }
    } wipe { r };
    if (!validRecord(r)) {
        return AddResult::BadInput;
    }
    // A clientId already held by a record with a different installId would
    // leave two records answering to one id.
    for (const Record& x : _records) {
        if (x.clientId == r.clientId && x.installId != r.installId) {
            return AddResult::BadInput;
        }
    }
    ensureCapacity();  // before any change: push_back below never reallocates
    auto it = std::find_if(_records.begin(), _records.end(), [&](const Record& x) { return x.installId == r.installId; });
    AddResult res;
    if (it != _records.end()) {
        *it = std::move(r);
        res = AddResult::Replaced;
    } else {
        if (_records.size() >= MaxRecords) {
            return AddResult::Full;
        }
        _records.push_back(std::move(r));
        res = AddResult::Added;
    }
    _mode = Mode::Enforcing;
    ++_gen;
    return res;
}

bool PairStore::forget(const std::string& clientId) {
    auto it = std::find_if(_records.begin(), _records.end(), [&](const Record& x) { return x.clientId == clientId; });
    if (it == _records.end()) {
        return false;
    }
    eraseWiped(_records, static_cast<size_t>(it - _records.begin()));
    ++_gen;
    return true;
}

void PairStore::forgetAll() {
    wipeKeys();
    _records.clear();
    ++_gen;
}

void PairStore::allowOpen() {
    _mode = Mode::Open;
    ++_gen;
}

void PairStore::load(Mode m, uint32_t gen, std::vector<Record> recs) {
    _mode = m;
    _gen  = gen;
    wipeKeys();
    _records.clear();
    ensureCapacity();
    struct WipeRecs {
        std::vector<Record>& v;
        ~WipeRecs() {
            for (Record& r : v) {
                PairCrypto::secureZero(r.key.data(), r.key.size());  // moved-from copies keep K
            }
        }
    } wipeRecs { recs };
    for (Record& r : recs) {
        if (_records.size() >= MaxRecords) {
            break;
        }
        if (!validRecord(r)) {
            continue;
        }
        bool dup = false;
        for (const Record& x : _records) {
            if (x.clientId == r.clientId || x.installId == r.installId) {
                dup = true;
                break;
            }
        }
        if (!dup) {
            _records.push_back(std::move(r));
        }
    }
}

void PairStore::wipeKeys() {
    for (Record& r : _records) {
        PairCrypto::secureZero(r.key.data(), r.key.size());
    }
}

Tx toTx(PairStore::AddResult r) {
    switch (r) {
        case PairStore::AddResult::Added:
        case PairStore::AddResult::Replaced:
            return Tx::Ok;
        case PairStore::AddResult::Full:
            return Tx::Full;
        default:
            return Tx::BadInput;
    }
}

Tx stageTransaction(const PairStore&                             current,
                    uint32_t                                     genFloor,
                    const std::function<Tx(PairStore&)>&         mutate,
                    const std::function<bool(const PairStore&)>& persist,
                    PairStore&                                   next,
                    std::vector<std::string>&                    removed,
                    const std::function<bool(const PairStore&)>& repair) {
    removed.clear();
    next = current;
    if (next.generation() < genFloor) {
        next.load(next.mode(), genFloor, next.records());
    }
    Tx r = mutate(next);
    if (r != Tx::Ok) {
        if (repair && !repair(current)) {
            return Tx::StorageError;  // the stale slot is still stale
        }
        return r;
    }
    // Everything that allocates happens before the write: after a successful
    // persist the caller commits and settles with nothing left to throw.
    for (const Record& old : current.records()) {
        if (next.find(old.clientId) == nullptr) {
            removed.push_back(old.clientId);
        }
    }
    if (!persist(next)) {
        removed.clear();
        return Tx::StorageError;
    }
    return Tx::Ok;
}

Mode bootMode(bool namespaceExisted, bool namespaceReadable, bool storedMode_isOpen, bool wifiStaCredentialsExist, bool deviceKeyReady) {
    if (!deviceKeyReady) {
        return Mode::Enforcing;
    }
    if (namespaceExisted) {
        return (namespaceReadable && storedMode_isOpen) ? Mode::Open : Mode::Enforcing;
    }
    return wifiStaCredentialsExist ? Mode::Open : Mode::Enforcing;
}

bool CounterTable::accept(const std::string& clientId, uint64_t ctr) {
    uint64_t& l = _last[clientId];
    if (ctr <= l) {
        return false;
    }
    l = ctr;
    return true;
}

uint64_t CounterTable::last(const std::string& clientId) const {
    auto it = _last.find(clientId);
    return it == _last.end() ? 0 : it->second;
}

void CounterTable::drop(const std::string& clientId) {
    _last.erase(clientId);
}

}  // namespace Pairing
