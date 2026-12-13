// Copyright (c) 2026 Bantam Tools
// Use of this source code is governed by a GPLv3 license (see LICENSE).

// Pairing persistence, the device key and the boot-time load. Device only:
// the whole body is guarded so it compiles to nothing off the ESP32.
//
// NVS namespace "bt_pair": two alternating blob slots, "store_a" and
// "store_b", each holding the mode, the generation, the device key and every
// record. A save writes the slot not holding the current copy and never
// touches the other (layout, slot choice and the one-time migration from the
// older multi-key layout: PairPersist.h). The pure parts are host-tested in
// tests/PairPersistTest.cpp; this file supplies the NVS handle and mbedTLS.
//
// Fail closed: an unreadable namespace or a blob that fails any check boots
// enforcing with no devices (bootMode), and so does a machine with no valid
// device key. The one exception is the migration rule: on the first boot of
// pairing firmware (namespace absent) with a non-empty Sta/SSID and a device
// key, the machine starts open.
//
// Flash writes: at boot only to write the first slot, to migrate the older
// layout (or mark it deferred when the partition is full), or to erase older
// keys left beside a valid slot; otherwise only
// through a Service transaction (add, forget, forgetAll, allowOpen) or the
// factory reset, refused unless the machine is idle (no job, no upload,
// PROTOCOL.md 11.1).

#if defined(ESP32) && ESP32

#    include "PairingService.h"

#    include "Bts1.h"
#    include "GuardedTx.h"
#    include "PairCrypto.h"
#    include "PairPersist.h"
#    include "SecureRandom.h"
#    include "../JobRecord.h"
#    include "../Logging.h"
#    include "../Planner.h"  // plan_get_current_block
#    include "../System.h"  // sys.state
#    include "../UploadRefusalRules.h"
#    include "../WebUI/WifiConfig.h"  // WebUI::wifi_sta_ssid (ENABLE_WIFI)

#    include <esp_random.h>
#    include <esp_timer.h>
#    include <mbedtls/bignum.h>
#    include <mbedtls/ecp.h>
#    include <mbedtls/platform_util.h>  // mbedtls_platform_zeroize
#    include <nvs.h>

#    include <cstdio>
#    include <cstring>

namespace Pairing {

uint64_t nowMs() noexcept {
    return static_cast<uint64_t>(esp_timer_get_time()) / 1000;
}

namespace {

using Persist::kNamespace;

Persist::Nvs::R fromEsp(esp_err_t e) {
    switch (e) {
        case ESP_OK:
            return Persist::Nvs::R::Ok;
        case ESP_ERR_NVS_NOT_FOUND:
            return Persist::Nvs::R::NotFound;
        case ESP_ERR_NVS_INVALID_LENGTH:
            return Persist::Nvs::R::TooLong;
        case ESP_ERR_NVS_NOT_ENOUGH_SPACE:
            return Persist::Nvs::R::NoSpace;
        case ESP_ERR_NVS_REMOVE_FAILED:
            return Persist::Nvs::R::RemoveFailed;
        default:
            return Persist::Nvs::R::Error;
    }
}

// One open bt_pair handle (Persist::Nvs on nvs_*). Owned and closed by
// EspOpener::withHandle.
class EspNvs : public Persist::Nvs {
public:
    explicit EspNvs(nvs_handle_t h) : _h(h) {}
    R getU8(const char* key, uint8_t& v) override { return fromEsp(nvs_get_u8(_h, key, &v)); }
    R getU32(const char* key, uint32_t& v) override { return fromEsp(nvs_get_u32(_h, key, &v)); }
    R getBlob(const char* key, uint8_t* buf, size_t& len) override { return fromEsp(nvs_get_blob(_h, key, buf, &len)); }
    R setU8(const char* key, uint8_t v) override { return fromEsp(nvs_set_u8(_h, key, v)); }
    R setBlob(const char* key, const uint8_t* data, size_t n) override { return fromEsp(nvs_set_blob(_h, key, data, n)); }
    R eraseKey(const char* key) override { return fromEsp(nvs_erase_key(_h, key)); }
    R commit() override { return fromEsp(nvs_commit(_h)); }

private:
    nvs_handle_t _h;
};

// Scope-bound handles: nvs_close runs on every path out, a throw included.
class EspOpener : public Persist::NvsOpener {
public:
    Persist::Nvs::R withHandle(bool write, const std::function<void(Persist::Nvs&)>& fn) override {
        nvs_handle_t    h;
        const esp_err_t err = nvs_open(kNamespace, write ? NVS_READWRITE : NVS_READONLY, &h);
        if (err == ESP_ERR_NVS_NOT_FOUND && !write) {
            return Persist::Nvs::R::NotFound;
        }
        if (err != ESP_OK) {
            log_warn("Pairing: cannot open " << kNamespace << " (" << esp_err_to_name(err) << ")");
            return Persist::Nvs::R::Error;
        }
        struct Close {
            nvs_handle_t h;
            ~Close() { nvs_close(h); }
        } close { h };
        EspNvs port(h);
        fn(port);
        return Persist::Nvs::R::Ok;
    }
};

// mbedTLS RNG callback backed by the hardware RNG.
int espRng(void*, unsigned char* out, size_t len) {
    while (len > 0) {
        uint32_t r = esp_random();
        size_t   n = len < sizeof(r) ? len : sizeof(r);
        memcpy(out, &r, n);
        out += n;
        len -= n;
    }
    return 0;
}

// mbedTLS RNG callback for key generation: each draw goes through the shared
// helper, which switches the ADC entropy source on when the radio is off.
int secureRng(void*, unsigned char* out, size_t len) {
    fillSecureRandom(out, len);
    return 0;
}

// Public key from a stored private scalar. The scalar is read little-endian
// (mbedtls_mpi_read_binary_le) and must already be a clamped Curve25519
// scalar (mbedtls_ecp_check_privkey); the public key is the RFC 7748 32-byte
// little-endian u-coordinate (mbedtls_ecp_point_write_binary writes X
// little-endian for Montgomery curves).
bool derivePublic(const std::array<uint8_t, 32>& priv, std::array<uint8_t, 32>& pub) {
    mbedtls_ecp_group grp;
    mbedtls_mpi       d;
    mbedtls_ecp_point Q;
    mbedtls_ecp_group_init(&grp);
    mbedtls_mpi_init(&d);
    mbedtls_ecp_point_init(&Q);
    size_t olen = 0;
    bool   ok   = mbedtls_ecp_group_load(&grp, MBEDTLS_ECP_DP_CURVE25519) == 0 &&
              mbedtls_mpi_read_binary_le(&d, priv.data(), priv.size()) == 0 && mbedtls_ecp_check_privkey(&grp, &d) == 0 &&
              mbedtls_ecp_mul(&grp, &Q, &d, &grp.G, espRng, nullptr) == 0 &&
              mbedtls_ecp_point_write_binary(&grp, &Q, MBEDTLS_ECP_PF_UNCOMPRESSED, &olen, pub.data(), pub.size()) == 0 &&
              olen == pub.size();
    mbedtls_ecp_point_free(&Q);
    mbedtls_mpi_free(&d);
    mbedtls_ecp_group_free(&grp);
    return ok;
}

// A fresh X25519 key. Draws go through fillSecureRandom, because this runs
// before the radio starts, when esp_random() alone is not guaranteed to be
// true random.
bool generateKey(std::array<uint8_t, 32>& priv, std::array<uint8_t, 32>& pub) {
    mbedtls_ecp_group grp;
    mbedtls_mpi       d;
    mbedtls_ecp_point Q;
    mbedtls_ecp_group_init(&grp);
    mbedtls_mpi_init(&d);
    mbedtls_ecp_point_init(&Q);
    bool ok = mbedtls_ecp_group_load(&grp, MBEDTLS_ECP_DP_CURVE25519) == 0 &&
              mbedtls_ecp_gen_keypair(&grp, &d, &Q, secureRng, nullptr) == 0 &&
              mbedtls_mpi_write_binary_le(&d, priv.data(), priv.size()) == 0;
    mbedtls_ecp_point_free(&Q);
    mbedtls_mpi_free(&d);
    mbedtls_ecp_group_free(&grp);
    // Derive the public key the same way boot does, so the kid computed now
    // is the kid every later boot computes from the stored scalar.
    return ok && derivePublic(priv, pub);
}

// The kid the ports hand to the routes: PairCrypto::kidOf, shared with the
// fixtures, which is always 16 lowercase hex characters (host builds assert
// it). Should it ever not be, the kid stays empty, like a missing key, so
// CodeFlow::stored never sees a longer one.
std::string checkedKid(const std::array<uint8_t, 32>& pub) {
    std::string kid = PairCrypto::kidOf(pub);
    if (!PairCrypto::isKid(kid)) {
        kid.clear();
    }
    return kid;
}

bool staCredentialsExist() {
#    ifdef ENABLE_WIFI
    return WebUI::wifi_sta_ssid != nullptr && WebUI::wifi_sta_ssid->get()[0] != '\0';
#    else
    return false;
#    endif
}

}  // namespace

void Service::begin() {
    if (_begun) {
        return;
    }
    _begun = true;

    // begin() runs before the protocol loop, so no job can be running and no
    // write gate applies; a non-zero JobRec boot_id means that assumption no
    // longer holds, and every boot-time write is skipped.
    const bool allowWrite = JobRec::instance().bootId() == 0;
    if (!allowWrite) {
        log_warn("Pairing: begin() after the protocol loop started; boot-time writes skipped");
    }
    EspOpener           opener;
    Persist::BootResult b   = Persist::boot(opener, staCredentialsExist(), Persist::KeyOps { derivePublic, generateKey }, allowWrite);
    const std::string   kid = b.keyReady ? checkedKid(b.devPub) : std::string();

    switch (b.source) {
        case Persist::BootRead::Source::Invalid:
            log_warn("Pairing: " << kNamespace << " is unreadable, empty, or its device key is invalid; enforcing with no devices");
            break;
        case Persist::BootRead::Source::Legacy:
            if (b.skippedRecords > 0) {
                log_warn("Pairing: " << b.skippedRecords << " stored device record(s) too long or not decoding, skipped");
            }
            if (b.wrote) {
                log_info("Pairing: migrated " << kNamespace << " to the slot layout");
            } else if (b.markerFailed) {
                log_warn("Pairing: no NVS space to migrate " << kNamespace
                                                              << ", and its deferral marker could not be written; running from the older keys, the next boot retries");
            } else if (b.deferred && b.migration == Persist::Saved::NoSpace) {
                log_warn("Pairing: no NVS space to migrate " << kNamespace
                                                              << "; running from the older keys until the next pairing change");
            } else if (b.deferred) {
                log_info("Pairing: migration deferred; running from the older keys until the next pairing change");
            } else if (allowWrite && b.keyReady) {
                log_warn("Pairing: could not migrate " << kNamespace << "; the older keys are kept and the next boot retries");
            }
            break;
        case Persist::BootRead::Source::Fresh:
            if (!b.wrote && allowWrite && b.keyReady) {
                log_warn("Pairing: cannot write " << kNamespace);
            }
            break;
        case Persist::BootRead::Source::Store:
            break;
    }
    if (b.migration == Persist::Saved::Partial) {
        log_warn("Pairing: the boot-time write reached one " << kNamespace << " slot only; the next pairing change rewrites both");
    }
    if (b.skippedSlots > 0) {
        log_warn("Pairing: " << b.skippedSlots << " " << kNamespace << " slot(s) unreadable or failing their checks, skipped");
    }
    if (b.slots.readOnly) {
        log_warn("Pairing: " << kNamespace
                             << " could not be read; pairing changes are refused until the machine restarts (except Reset Factory Settings)");
    }
    if (kid.empty()) {
        // No usable key: fail closed. The kid stays empty, so no signature
        // can be computed against it, and $Pair/Add and $Pair/Invite refuse.
        log_error("Pairing: no device key; enforcing");
    }
    {
        std::lock_guard<std::mutex> lock(_state);
        _devPriv = kid.empty() ? std::array<uint8_t, 32> {} : b.image.devPriv;
        _devPub  = kid.empty() ? std::array<uint8_t, 32> {} : b.devPub;
        _kid     = kid;
    }
    // bootMode already enforces without a key; checkedKid can only narrow it.
    const Mode mode = kid.empty() ? Mode::Enforcing : b.image.mode;
    _store.load(mode, b.image.gen, std::move(b.image.recs));
    _slots        = b.slots;
    _mirrorStale  = b.repairPending;  // the slots differ (or one is missing): the next command repairs; never after an Invalid boot
    _persistedGen = _store.generation();
    _modeMirror.store(_store.mode());

    log_info("Pairing: mode=" << (enforcing() ? "enforcing" : "open") << " devices=" << _store.records().size() << " kid=" << _kid);
}

std::string Service::kid() const {
    std::lock_guard<std::mutex> lock(_state);
    return _kid;
}

std::string Service::bootIdHex() const {
    // Same value and format as JobRecordEsp.cpp's boot() log line.
    uint64_t id = JobRec::instance().bootId();
    if (id == 0) {
        return std::string();
    }
    char idHex[17];
    snprintf(idHex, sizeof(idHex), "%08lx%08lx", static_cast<unsigned long>(id >> 32), static_cast<unsigned long>(id & 0xffffffffUL));
    return std::string(idHex);
}

Service::Auth Service::authenticate(const std::string&                                           clientId,
                                    uint64_t                                                     ctr,
                                    const std::function<bool(const std::array<uint8_t, 32>& K)>& mac,
                                    uint64_t*                                                    lastCtr) {
    std::lock_guard<std::mutex> lock(_state);
    const Record*               r = _store.find(clientId);
    if (r == nullptr) {
        return Auth::UnknownClient;
    }
    if (!mac || !mac(r->key)) {
        return Auth::BadMac;
    }
    if (!_counters.accept(clientId, ctr)) {
        if (lastCtr != nullptr) {
            *lastCtr = _counters.last(clientId);
        }
        return Auth::StaleCtr;
    }
    return Auth::Ok;
}

Tx Service::add(Record r, const JobRec::SlotClaim& c) {
    const Tx t = transact([&r](PairStore& s) { return toTx(s.add(std::move(r))); }, FlowHooks(), c);
    PairCrypto::secureZero(r.key.data(), r.key.size());
    return t;
}

Tx Service::addFromFlow(Record&& r, const std::function<Tx(FlowBook&)>& precommit, const std::function<void(FlowBook&, Tx)>& settle, const JobRec::SlotClaim& c) {
    // The mutate moves from the caller's `r`, which the caller wipes; the
    // copy inside PairStore::add wipes itself.
    return transact([&r](PairStore& s) { return toTx(s.add(std::move(r))); }, FlowHooks { &precommit, &settle, false }, c);
}

FlowLocks<std::mutex> Service::flowLocks() {
    return FlowLocks<std::mutex> { _writer, _state, _flows, _book, _windowUntil, &nowMs, &_keyedSeq };
}

void Service::withBook(const std::function<void(FlowBook&)>& fn) {
    FlowLocks<std::mutex> L = flowLocks();
    withBookLocked(L, fn);
}

void Service::clearFlows() {
    FlowLocks<std::mutex> L = flowLocks();
    clearFlowsLocked(L);
}

void Service::cancelCodeWindow() {
    FlowLocks<std::mutex> L = flowLocks();
    cancelWindowLocked(L);
}

PairCrypto::Key32 Service::devicePublic() const {
    std::lock_guard<std::mutex> lock(_state);
    return _devPub;
}

// X25519 with the device key (RFC 7748). mbedTLS reads the u-coordinate
// little-endian, clears its top bit and sets Z = 1
// (mbedtls_ecp_point_read_binary, Montgomery branch); mbedtls_ecp_mul then
// rejects the low-order inputs (0, 1, p-1 and the two Curve25519 points of
// order 8, all reduced mod p) through mbedtls_ecp_check_pubkey. The result's
// X is written little-endian by mbedtls_ecp_point_write_binary (X and Z are
// private fields in mbedTLS 3). No lock is held across the multiplication.
bool Service::deviceShared(const PairCrypto::Key32& clientPub, PairCrypto::Key32& shared) const {
    std::array<uint8_t, 32> priv;
    {
        std::lock_guard<std::mutex> lock(_state);
        if (_kid.empty()) {
            return false;  // no usable device key
        }
        priv = _devPriv;
    }
    mbedtls_ecp_group grp;
    mbedtls_mpi       d;
    mbedtls_ecp_point Q, R;
    mbedtls_ecp_group_init(&grp);
    mbedtls_mpi_init(&d);
    mbedtls_ecp_point_init(&Q);
    mbedtls_ecp_point_init(&R);
    size_t olen = 0;
    bool   ok   = mbedtls_ecp_group_load(&grp, MBEDTLS_ECP_DP_CURVE25519) == 0 &&
              mbedtls_mpi_read_binary_le(&d, priv.data(), priv.size()) == 0 &&
              mbedtls_ecp_point_read_binary(&grp, &Q, clientPub.data(), clientPub.size()) == 0 &&
              mbedtls_ecp_mul(&grp, &R, &d, &Q, espRng, nullptr) == 0 &&
              mbedtls_ecp_point_write_binary(&grp, &R, MBEDTLS_ECP_PF_UNCOMPRESSED, &olen, shared.data(), shared.size()) == 0 &&
              olen == shared.size();
    // mbedtls_mpi_free zeroes the limbs before freeing them.
    mbedtls_ecp_point_free(&R);
    mbedtls_ecp_point_free(&Q);
    mbedtls_mpi_free(&d);
    mbedtls_ecp_group_free(&grp);
    mbedtls_platform_zeroize(priv.data(), priv.size());
    if (!ok || PairCrypto::isAllZero(shared)) {
        mbedtls_platform_zeroize(shared.data(), shared.size());
        return false;
    }
    return true;
}

Tx Service::forget(const std::string& clientId, const JobRec::SlotClaim& c) {
    return transact([&clientId](PairStore& s) { return s.forget(clientId) ? Tx::Ok : Tx::NotFound; }, FlowHooks(), c);
}

// Forget all and Allow open clear the flow book when they commit (ruling 11).
Tx Service::forgetAll(const JobRec::SlotClaim& c) {
    return transact(
        [](PairStore& s) {
            s.forgetAll();
            return Tx::Ok;
        },
        FlowHooks { nullptr, nullptr, true },
        c);
}

Tx Service::allowOpen(const JobRec::SlotClaim& c) {
    return transact(
        [](PairStore& s) {
            s.allowOpen();
            return Tx::Ok;
        },
        FlowHooks { nullptr, nullptr, true },
        c);
}

// The factory reset. Same shape as transact(): writer lock, write gate, then
// persist before any RAM change, then commit under _state and fire listeners.
// The new key is drawn and the new store built before the one flash write.
Tx Service::resetForFactory(const JobRec::SlotClaim& claim) {
    std::lock_guard<std::mutex> writer(_writer);
    // The caller's menu claim (GuardedTx.h step 2), taken before the idle
    // check and held by the caller through the write and on to the restart:
    // no job start or upload meanwhile. Not held: something else owns the slot.
    if (!claim.held() || !writeAllowedNow()) {
        log_info("Pairing: factory reset refused while the machine is busy");
        return Tx::Refused;
    }
    std::array<uint8_t, 32> priv {}, pub {};
    struct WipePriv {
        std::array<uint8_t, 32>& k;
        ~WipePriv() { mbedtls_platform_zeroize(k.data(), k.size()); }
    } wipePriv { priv };
    if (!generateKey(priv, pub)) {
        log_error("Pairing: factory reset could not draw a new device key");
        return Tx::StorageError;
    }
    std::string newKid = checkedKid(pub);  // swapped into _kid after the write: no allocation there
    if (newKid.empty()) {
        log_error("Pairing: factory reset drew an unusable device key");
        return Tx::StorageError;
    }
    uint32_t base;
    std::vector<std::function<void()>> listeners;
    {
        std::lock_guard<std::mutex> state(_state);
        base      = _store.generation();
        listeners = _listeners;  // copied before the write: nothing after it allocates
    }
    PairStore next;
    next.load(Mode::Enforcing, base + 1, {});
    CounterTable freshCounters;  // every device is gone; built before the write
    // Two writes (primary, then mirror), neither touching the copy current at
    // that moment. Allowed after a read-only boot too: this is the recovery
    // path, and it leaves both slots holding the reset state. If the primary
    // fails, RAM and the old key stay as they are and the next boot finds the
    // previous state (or, if the write landed anyway, the reset state). If
    // only the mirror fails, the reset is in effect but reported as a
    // storage error (11.1), so the caller does not restore or restart.
    const Persist::Saved saved = persistStore(next, priv, true);
    if (!Persist::saved(saved)) {
        log_warn("Pairing: factory reset not saved; nothing changed");
        return Tx::StorageError;
    }
    // From the write on nothing allocates or throws: swaps and fixed-size copies.
    {
        // End every invite and forget every code session (ruling 11) BEFORE
        // the new key and kid are published below (fix rounds 1 and 2): the
        // routes read the key and the session under separate locks, so
        // erasing first means no route can see the new public key while a
        // session from before the reset still exists, and no key replay
        // pairs the new key with an old nonce. Under _writer, with _flows
        // only (never with _state). Reached on Ok and on a mirror-only
        // failure alike; non-allocating (GuardedTx.h step 7).
        FlowLocks<std::mutex> L = flowLocks();
        eraseBookUnderWriter(L);
    }
    {
        std::lock_guard<std::mutex> state(_state);
        std::swap(_store, next);  // next now holds the old devices; wiped below
        std::swap(_counters, freshCounters);
        _devPriv = priv;
        _devPub  = pub;
        _kid.swap(newKid);  // newKid now holds the old kid
        _persistedGen = _store.generation();
        _modeMirror.store(Mode::Enforcing);
    }
    next.wipeKeys();
    try {
        log_info("Pairing: factory reset; new kid=" << _kid);  // _kid changes only under _writer, held here
    } catch (...) {
        // RAM is fully published; a failed log line changes nothing.
    }
    for (auto& fn : listeners) {
        fn();
    }
    return saved == Persist::Saved::Ok ? Tx::Ok : Tx::StorageError;
}

std::vector<Service::DeviceInfo> Service::list() const {
    std::lock_guard<std::mutex> lock(_state);
    std::vector<DeviceInfo>     out;
    out.reserve(_store.records().size());
    for (const Record& r : _store.records()) {
        out.push_back({ r.clientId, r.name, r.installId });
    }
    return out;
}

Service::Status Service::status() const {
    std::lock_guard<std::mutex> lock(_state);
    return { _store.mode(), _store.records().size(), _store.generation() };
}

bool Service::hasClient(const std::string& clientId) const {
    std::lock_guard<std::mutex> lock(_state);
    return _store.find(clientId) != nullptr;
}

void Service::onAuthChange(std::function<void()> fn) {
    if (fn) {
        std::lock_guard<std::mutex> lock(_state);
        _listeners.push_back(std::move(fn));
    }
}

// Owner decision 2026-11-30: refuse unless idle (UploadRefusalRules::
// pairingWriteAllowed). Plain reads, best effort: motion that starts during or
// after the check is not interlocked (PROTOCOL.md 11.1). The transactions also
// check the caller's slot claim (GuardedTx.h step 2).
bool Service::writeAllowedNow() const {
    // The job half of the rule is the slot claim the callers hold.
    return UploadRefusalRules::pairingWriteAllowed(sys.state, plan_get_current_block() == nullptr);
}

// The NVS-backed body of runGuardedTx (GuardedTx.h holds the order, the
// locks and the settle). Every store copy it holds is wiped when it goes.
struct Service::TxBody {
    Service&                             svc;
    const std::function<Tx(PairStore&)>& mutate;
    const JobRec::SlotClaim&             claim;  // the caller's, held for the whole transaction
    PairStore                            snapshot, next;
    std::vector<std::string>             removed;
    std::vector<std::function<void()>>   listeners;
    std::array<uint8_t, 32>              devPriv {};  // saved with the store
    bool                                 keyReady    = false;
    bool                                 partlySaved = false;  // the primary saved, the mirror failed
    bool                                 repair      = false;  // the last save was Partial: rewrite both slots

    ~TxBody() {
        snapshot.wipeKeys();
        next.wipeKeys();  // the staged store on failure, the replaced one on success
        mbedtls_platform_zeroize(devPriv.data(), devPriv.size());
    }
    // Under _writer (GuardedTx.h step 2).
    ClaimView reserve() { return ClaimView { claim }; }
    bool      writeAllowed() { return svc.writeAllowedNow(); }
    void      noteRefused() { log_info("Pairing: change refused while the machine is busy"); }
    // Under _writer and _state. The listener list is copied here, before the
    // write, so nothing from the write to the settle allocates.
    void prepare() {
        snapshot  = svc._store;
        listeners = svc._listeners;
        devPriv   = svc._devPriv;
        keyReady  = !svc._kid.empty();
        repair    = svc._mirrorStale;  // changes only under _writer, held here
    }
    // Under _writer only: mutate the copy (a mutate failure returns before
    // any write), then persist it; a failed write leaves RAM as is.
    Tx stage() {
        return stageTransaction(
            snapshot,
            0,
            mutate,
            [this](const PairStore& s) {
                if (!keyReady) {
                    log_warn("Pairing: no device key; nothing saved");
                    return false;  // a saved blob always carries a usable key
                }
                // Every save writes both slots (primary, then mirror). A
                // failed mirror still commits RAM (the change is in effect)
                // but reports a storage error (committedTx).
                const Persist::Saved r = svc.persistStore(s, devPriv, false);
                partlySaved            = r == Persist::Saved::Partial;
                return Persist::saved(r);
            },
            next,
            removed,
            // A pending repair (the slots may differ): a command that changes
            // nothing rewrites both slots with the unchanged state, and counts
            // only when both were written.
            repair ? std::function<bool(const PairStore&)>([this](const PairStore& s) {
                if (!keyReady) {
                    return false;
                }
                return svc.persistStore(s, devPriv, false) == Persist::Saved::Ok;
            })
                   : std::function<bool(const PairStore&)>());
    }
    // Under _writer and _state. Allocates nothing: the swap moves pointers,
    // and erasing a counter only frees.
    bool commit() noexcept {
        const bool genMoved = next.generation() != svc._persistedGen;
        std::swap(svc._store, next);
        for (const std::string& id : removed) {
            svc._counters.drop(id);
        }
        svc._persistedGen = svc._store.generation();
        svc._modeMirror.store(svc._store.mode());
        return genMoved;
    }
    void runListeners() {  // after _state, still under _writer
        for (auto& fn : listeners) {
            fn();
        }
    }
    // What the committed change reports (GuardedTx.h): a storage error when
    // only the primary write landed (PROTOCOL.md 11.1).
    Tx committedTx() const noexcept { return partlySaved ? Tx::StorageError : Tx::Ok; }
};

Tx Service::transact(const std::function<Tx(PairStore&)>& mutate, const FlowHooks& hooks, const JobRec::SlotClaim& c) {
    FlowLocks<std::mutex> L = flowLocks();
    TxBody                body { *this, mutate, c };
    return runGuardedTx(L, body, hooks);
}

Persist::Saved Service::persistStore(const PairStore& s, const std::array<uint8_t, 32>& priv, bool force) {
    if (_slots.readOnly && !force) {
        log_warn("Pairing: " << kNamespace
                             << " could not be read at boot; restart the machine before changing pairing (or use Reset Factory Settings)");
        return Persist::Saved::Failed;
    }
    EspOpener          opener;
    Persist::SaveNotes notes;
    const Persist::Saved r = Persist::save(
        opener,
        _slots,
        [&](uint32_t seq, std::vector<uint8_t>& out) {
            Persist::Image img;  // wiped when it goes
            img.seq     = seq;
            img.mode    = s.mode();
            img.gen     = s.generation();
            img.devPriv = priv;
            img.recs    = s.records();
            Persist::encodeImage(img, out);
        },
        false,
        &notes,
        force);
    // Under _writer. A Partial leaves the other slot stale until a later save
    // writes both; until then every change, even one that changes nothing,
    // rewrites both slots (TxBody repair).
    if (r == Persist::Saved::Ok) {
        _mirrorStale = false;
    } else if (r == Persist::Saved::Partial) {
        _mirrorStale = true;
    }
    // A primary that saved: nothing may throw from here to the commit
    // (stageTransaction), so every log line is guarded.
    try {
        if (!Persist::saved(r)) {
            log_warn("Pairing: cannot save " << kNamespace << (r == Persist::Saved::NoSpace ? " (no NVS space)" : "")
                                             << "; the previous copy is untouched");
        }
        if (notes.removeFailed) {
            log_warn("Pairing: saved, but NVS could not erase a slot's earlier version (ESP_ERR_NVS_REMOVE_FAILED)");
        }
        if (r == Persist::Saved::Partial) {
            log_warn("Pairing: the change is in effect, but the copy to the other slot failed; reported as a storage error");
        }
    } catch (...) {
    }
    return r;
}

Service& service() {
    static Service s;
    return s;
}

}  // namespace Pairing

#endif  // defined(ESP32) && ESP32
