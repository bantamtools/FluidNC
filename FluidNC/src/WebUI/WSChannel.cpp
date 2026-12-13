// Copyright (c) 2022 Mitch Bradley
// Use of this source code is governed by a GPLv3 license that can be found in the LICENSE file.

#include "src/LineIngress.h"
#include "WSChannel.h"
#include "WifiConfig.h"     //  WiFiConfig::staTxSuspect()
#include <esp_heap_caps.h>  //  heap attribution at the WS-drop instant
#include <new>              // ( Stage 1) std::nothrow for channel allocation
#include <memory>           // (finding 9) the channel is owned until its open commits
#include "../GCode.h"       //  reemit_pause_instruction()

#ifdef ENABLE_WIFI
#    include "WebServer.h"
#    include "ApiV2.h"  // ApiV2::refreshPairingTxt
#    include <WebSocketsServer.h>
#    include <WiFi.h>

#    include "../Serial.h"  // is_realtime_command, g_net_tx_dirty/g_net_tx_dropped
#    include "../Pairing/PairingService.h"
#    include "../Pairing/WsRules.h"
#    include "../Pairing/RevokeRules.h"

#    include <vector>

// ( r4) [HB] attribution: set while parked in a network socket send (1=ws).
// Defined in Protocol.cpp; declared here to avoid pulling in all of Protocol.h.
extern volatile uint8_t g_out_netwrite;

namespace WebUI {
    class WSChannels;

    WSChannel::WSChannel(WebSocketsServer* server, uint8_t clientNum) : Channel("websocket"), _server(server), _clientNum(clientNum) {
        _queueFromOutside = true;
    }

    // Pairing (spec 4.7): a socket opened in open mode (no bound client) stops
    // running input the moment the machine enforces, not when the wifi task
    // next runs dropUnauthorized. Its pending realtime byte is dropped too, so
    // no realtime command from an unbound socket runs while enforcing.
    // _clientId is set once before registration, so the poller may read it.
    bool WSChannel::inputStopped() const {
        return !Pairing::RevokeRules::inputMayRun(Pairing::service().enforcing(), _clientId);
    }

    // Complete lines already pushed onto _queue in open mode are dropped
    // rather than run.
    Channel* WSChannel::pollLine(char* line) {
        if (inputStopped()) {
            _rtchar.store(-1, std::memory_order_release);
            flushRx();
            return nullptr;
        }
        return Channel::pollLine(line);
    }

    int WSChannel::read() {
        if (_dead) {
            return -1;
        }
        if (inputStopped()) {
            _rtchar.store(-1, std::memory_order_release);
            return -1;
        }
        // ( Stage-0/B4) atomic read-and-clear. Once pushRT runs on the wifi_task
        // (WS server) and read() on the poller, a plain int would tear/lose a realtime
        // byte (WebUI feedhold/reset). exchange returns -1 when none is pending.
        return _rtchar.exchange(-1, std::memory_order_acq_rel);
    }

    WSChannel::operator bool() const { return true; }

    size_t WSChannel::write(uint8_t c) { return write(&c, 1); }

    size_t WSChannel::write(const uint8_t* buffer, size_t size) {
        //  While STA is down the socket is half-open (no FIN/RST). Gate
        // before enqueueing so we don't fill the ring with undeliverable lines
        // (mirrors today's drop) — no free, no container access.
        if (buffer == NULL || _dead || WiFiConfig::staTxSuspect() || !size) {
            return 0;
        }

        bool complete_line = buffer[size - 1] == '\n';

        const uint8_t* out;
        size_t         outlen;
        if (_output_line.length() == 0 && complete_line) {
            // Avoid the overhead of std::string if the
            // input is a complete line and nothing is pending.
            out    = buffer;
            outlen = size;
        } else {
            // Otherwise collect input until we have a line.
            // ( review A1) This runs on output_loop (core 0). At the  heap
            // floor _output_line.append() can throw std::bad_alloc, which is uncaught
            // up through deliver_message -> output_loop -> std::terminate -> reboot
            // (the no-reboot rule). Contain it: drop the partial line + reap the
            // channel (mirrors the F1 fix in push()). WiFi is the lowest tier.
            try {
                _output_line.append((char*)buffer, size);
            } catch (...) {
                _output_line.clear();
                _dead.store(true, std::memory_order_release);
                return size;
            }
            if (!complete_line) {
                return size;  // still accumulating; nothing to enqueue yet
            }

            out    = (uint8_t*)_output_line.c_str();
            outlen = _output_line.length();
        }
        // ( Phase-2 Stage 1) Append the complete line to the TX ring instead
        // of doing the blocking sendBIN here. The drain (output_loop now,
        // wifi_task after Stage 2) performs the actual socket send. One record ==
        // one sendBIN frame, so framing is preserved exactly. Drop-on-full is the
        // lowest-tier safety valve (WiFi protects plotting/OLED/USB by dropping).
        if (_tx.push(out, (uint32_t)outlen)) {
            g_net_tx_dirty.store(true, std::memory_order_release);
        } else {
            g_net_tx_dropped.fetch_add(1, std::memory_order_relaxed);
        }
        // Clear the accumulation buffer on BOTH the enqueued and dropped paths.
        // This reset is the tail of the old write(); dropping it would grow
        // _output_line without bound — a -class heap leak.
        if (_output_line.length()) {
            _output_line = "";
        }

        return size;
    }

    // ( Phase-2 Stage 1) Drain the TX ring -> sendBIN. Runs on the single
    // output consumer task (output_loop now; wifi_task after Stage 2). Peek/commit:
    // the record is advanced past ONLY after a successful send, so a back-pressured
    // socket leaves it queued in FIFO order rather than losing it. Touching _server
    // here is exactly today's broadcast behavior (output_loop, not the poller).
    bool WSChannel::drainTx(uint8_t* buf, size_t cap, bool& committedAny) {
        int      drained = 0;
        uint32_t n;
        while (drained < TX_DRAIN_MAX_RECORDS) {
            if (!_tx.peek(buf, (uint32_t)cap, n)) {
                return false;  // ring empty
            }
            if (_dead || WiFiConfig::staTxSuspect()) {
                return true;  // not deliverable now; leave queued (not committed)
            }
            int stat = _server->canSend(_clientNum);
            if (stat < 0) {
                _dead.store(true, std::memory_order_release);
                log_debug("WebSocket is dead; closing");
                return false;
            }
            if (stat == 0) {
                return true;  // transient back-pressure: leave queued, retry next pass
            }
            g_out_netwrite = 1;  //  [HB] attribution: parked in a WS socket send
            bool ok        = _server->sendBIN(_clientNum, buf, n);
            g_out_netwrite = 0;
            if (!ok) {
#ifdef DEBUG_HEAP_INSTRUMENTATION
                // canSend said writable but the send still failed -> genuinely dead.
                log_info("WS-DROP sendBIN cn=" << (int)_clientNum
                         << " canSend=" << _server->canSend(_clientNum)
                         << " freeInternal=" << heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT)
                         << " largestInternal=" << heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
#endif
                _dead.store(true, std::memory_order_release);
                log_debug("WebSocket is unresponsive; closing");
                return false;
            }
            _tx.commit(n);
            committedAny = true;
            ++drained;
        }
        return true;  // bound hit; more may remain
    }

    void WSChannel::pushRT(char ch) { _rtchar.store((uint8_t)ch, std::memory_order_release); }

    bool WSChannel::push(const uint8_t* data, size_t length) {
        if (_dead) {
            return false;
        }
        // ( Stage 2 / M4) Runs on the wifi_task (handleEvent). Lock _queue vs the
        // poller's pollLine front/pop/size (deque-realloc race). A frame is bounded by its
        // `length` (a BIN frame is not guaranteed NUL-terminated); an overlong or
        // NUL-bearing frame is refused whole (L1): nothing of it is queued but one NUL
        // marker byte. No accepted frame holds a NUL, so the marker is unambiguous;
        // when the poller pops it (Channel::pollLine) it discards the partial line and
        // completes an empty line that carries error:11, one per refused frame, in
        // order behind the lines queued before it. Nothing here touches the channel's
        // line state from this task. A queued frame is at most 512 bytes, so the
        // core-0 portMUX critical section stays bounded.
        //
        // ( Stage 2, review F1) _queue.push() allocates a deque chunk and can throw
        // std::bad_alloc at the  OOM floor. lockInput()=portENTER_CRITICAL is NOT
        // RAII — an escaping throw would leak the spinlock with core-0 interrupts
        // disabled (HARD HANG) and is uncaught upstream (handleEvent only catches
        // out_of_range) -> abort/reboot. Both are the no-wedge/no-reboot spine. Contain
        // it: always portEXIT_CRITICAL, mark the channel dead, drop the frame.
        const bool refused = !wsFrameAcceptable(data, length);
        lockInput();
        try {
            if (refused) {
                _queue.push('\0');  // refused-frame marker (LineIngress, IngressKind::Refused)
            } else {
                for (size_t n = 0; n < length; ++n) {
                    _queue.push((char)data[n]);
                }
            }
        } catch (...) {
            unlockInput();
            _dead.store(true, std::memory_order_release);
            return false;
        }
        unlockInput();
        return true;
    }

    bool WSChannel::push(std::string& s) { return push((uint8_t*)s.c_str(), s.length()); }

    bool WSChannel::sendTXT(std::string& s) {
        //  sendTXT runs on the WIFI_TASK via WSChannels::sendPing (webServer.handle,
        // moved off the poller in Stage 2). canSend() below returns >0 on a half-open
        // socket (no FIN/RST), so without this gate it enters the ~5s blocking
        // arduinoWebSockets write. That now only parks the wifi_task (harmless to the
        // real-time tiers), but the gate is still worth keeping: it avoids a pointless
        // ~5s wifi_task stall + re-filling the link while STA is down (heap protection).
        if (_dead || WiFiConfig::staTxSuspect()) {
            return false;
        }
        // (/ SF-6 + SF-1) Gate on canSend like write() already does
        // (WSChannel.cpp:59). HW-confirmed root cause of : at the low-heap
        // floor under upload+plot load, lwIP TX-pbuf exhaustion makes the socket
        // transiently NOT writable (canSend==0, largest-free-block ~2.3K). The
        // old code skipped the guard and let arduinoWebSockets' 5 s blocking
        // write fail, then KILLED the channel (internal tracker). Now: a not-writable
        // socket SKIPS this droppable frame (status/PING) and is NOT killed, and
        // we never enter the 5 s blocking write on the core-0 poller. Only a
        // genuinely disconnected socket (canSend<0) reaps the channel. The host
        // re-polls and the heartbeat re-emits on the next state edge once heap
        // recovers — so a heap dip no longer drops the link.
        //
        // (HC-24) canSend() and the server's sendTXT() can each fire WStype_DISCONNECTED
        // synchronously for this client (arduinoWebSockets clientIsConnected() ->
        // clientDisconnect()). That runs WSChannels::removeChannel(num), which queues this
        // channel for deletion, and the poller may free it before we resume. So cache the
        // client number, and after each callback-capable call confirm the map still maps
        // it to this channel (a pointer compare, never a dereference) before touching
        // `this` again. A -1 from canSend() with the channel still live is a select()
        // error with no callback: the channel must still be reaped below.
        const uint8_t num  = _clientNum;
        int           stat = _server->canSend(num);
        if (!WSChannels::isLive(num, this)) {
            return false;  // DISCONNECTED ran inside canSend(); `this` may be freed
        }
        if (stat < 0) {
            _dead = true;
            log_debug("WebSocket is dead; closing");
            WSChannels::removeChannel(this);
            return false;
        }
        if (stat == 0) {
            return false;  // transient back-pressure — skip, do NOT kill
        }
        bool ok = _server->sendTXT(num, s.c_str());
        if (!WSChannels::isLive(num, this)) {
            return false;  // DISCONNECTED ran inside sendTXT(); `this` may be freed
        }
        if (!ok) {
#ifdef DEBUG_HEAP_INSTRUMENTATION
            // canSend said writable but the write still failed -> genuinely dead.
            // (/ attribution, debug-gated) capture heap state at this
            // (now-rare) drop. (HC-24) This canSend() can also fire DISCONNECTED, so
            // log only locals and re-check liveness before touching `this`.
            int cs = _server->canSend(num);
            log_info("WS-DROP sendTXT cn=" << (int)num << " canSend=" << cs
                     << " freeInternal=" << heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT)
                     << " largestInternal=" << heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
            if (!WSChannels::isLive(num, this)) {
                return false;
            }
#endif
            _dead = true;
            log_debug("WebSocket is unresponsive; closing");
            WSChannels::removeChannel(this);
            return false;
        }
        return true;
    }

    void WSChannel::autoReport() {
        // ( Stage-0/B2) autoReport runs on the POLLER. Do NOT touch _server here:
        // once the WS server loop (which can disconnect/free _clients[num]->tcp) moves
        // to the wifi_task, _server->canSend() from the poller is a cross-task UAF.
        // Gate only on local atomic flags; the write-side decides deliverability and
        // drops if the socket can't take it.
        if (_dead || WiFiConfig::staTxSuspect()) {
            return;
        }
        Channel::autoReport();
    }

    WSChannel::~WSChannel() {}

    // (HC-24) Every insert/erase of _wsChannels must run on the wifi_task (WS server
    // loop() callbacks, HTTP handlers, sendPing, and Web_Server::end() via
    // WiFiConfig::lifecycleService(); boot-time end() runs before the wifi_task exists).
    // WSChannel::sendTXT's isLive() re-check is only sound under that rule: if any code
    // ever mutates or reads this map from another task, it becomes a data race.
    std::map<uint8_t, WSChannel*> WSChannels::_wsChannels;
    std::list<WSChannel*>         WSChannels::_webWsChannels;

    WSChannel* WSChannels::_lastWSChannel = nullptr;
    std::atomic<bool> WSChannels::_authChanged { false };

    void WSChannels::noteAuthChange() { _authChanged.store(true, std::memory_order_release); }

    void WSChannels::serviceAuthChange() {
        // The listener raises the flag after the transaction committed (mode
        // mirror and store already updated), so the reads below see the new
        // state. A change that lands while this runs raises it again and the
        // next poll sweeps again.
        if (_authChanged.exchange(false, std::memory_order_acq_rel)) {
            dropUnauthorized();
            ApiV2::refreshPairingTxt();  // mDNS mode/kid follow the change without a restart
        }
    }

    void WSChannels::dropUnauthorized() {
        Pairing::Service& svc = Pairing::service();

        // The PAGEID-less fallback is withheld while the sweep runs, before
        // its first allocation: should the sweep throw (bad_alloc; wifi_task
        // retries it on its next pass), a socket it meant to close must not
        // take PAGEID-less commands meanwhile. The candidate is held as a
        // pointer and only compared, never dereferenced.
        const WSChannel* candidate = _lastWSChannel;
        _lastWSChannel             = channelOf(
            Pairing::RevokeRules::fallbackAfterChange(svc.enforcing(), false, lastWSChannelNum(), {}));

        std::vector<Pairing::RevokeRules::Socket> sockets;
        sockets.reserve(_wsChannels.size());
        for (auto& p : _wsChannels) {
            sockets.push_back({ p.first, p.second->clientId() });
        }
        const std::vector<uint8_t> close = Pairing::RevokeRules::socketsToClose(
            svc.enforcing(), sockets, [&svc](const std::string& id) { return svc.hasClient(id); });

        // The decision was made on a snapshot of the client numbers; the map
        // is looked up afresh for each, never iterated while it changes.
        // disconnect() is the path a refused open takes: the library's
        // clientDisconnect runs synchronously and delivers DISCONNECTED
        // re-entrantly, where removeChannel(num) unregisters the channel and
        // kills it (its queued input goes with it). Should the library not
        // deliver it (the client was already not connected), the channel is
        // removed here so it stops receiving broadcasts either way.
        for (uint8_t num : close) {
            auto it = _wsChannels.find(num);
            if (it == _wsChannels.end()) {
                continue;
            }
            WSChannel*        ch  = it->second;
            WebSocketsServer* srv = ch->server();
            log_info("WebSocket " << num << " closed: " << (ch->clientId().empty() ? "not signed" : "device no longer paired"));
            srv->disconnect(num);
            if (isLive(num, ch)) {
                removeChannel(num);
            }
        }

        // The open-mode PAGEID-less fallback, given the sockets that are
        // left: an already-connected Studio keeps the socket it uses
        // (finding 3: clearing it stranded every later PAGEID-less command).
        // A fallback that closed is not replaced, and while enforcing there
        // is none.
        std::optional<uint8_t>                    current;
        std::vector<Pairing::RevokeRules::Socket> surviving;
        surviving.reserve(_wsChannels.size());
        for (auto& p : _wsChannels) {
            if (p.second == candidate) {
                current = p.first;
            }
            surviving.push_back({ p.first, p.second->clientId() });
        }
        _lastWSChannel = channelOf(Pairing::RevokeRules::fallbackAfterChange(svc.enforcing(), true, current, surviving));
    }

    std::optional<uint8_t> WSChannels::lastWSChannelNum() {
        for (auto& p : _wsChannels) {
            if (p.second == _lastWSChannel) {
                return p.first;
            }
        }
        return std::nullopt;
    }

    WSChannel* WSChannels::channelOf(std::optional<uint8_t> num) {
        auto it = num ? _wsChannels.find(*num) : _wsChannels.end();
        return it != _wsChannels.end() ? it->second : nullptr;
    }

    WSChannel* WSChannels::getWSChannel(int pageid, const std::string& requestClientId) {
        // RevokeRules::routeCommand decides. While enforcing: an explicit
        // PAGEID only (no fallback to the last socket), in range, on a socket
        // opened by the client that signed this request. In open mode: the
        // PAGEID's socket, or with no PAGEID (an old WebUI or Studio) the most
        // recently used socket while it is still registered. The fallback is
        // held as a pointer, so a slot reused by a new client never inherits it.
        Pairing::RevokeRules::Route r = Pairing::RevokeRules::routeCommand(
            Pairing::service().enforcing(), pageid, requestClientId, lastWSChannelNum(), [](uint8_t num) -> const std::string* {
                auto it = _wsChannels.find(num);
                return it == _wsChannels.end() ? nullptr : &it->second->clientId();
            });
        _lastWSChannel = channelOf(r.fallback);
        return channelOf(r.socket);
    }

    // (HC-24) True if client `num` is still registered to `channel`. Compares pointers
    // only and never dereferences either, so it is safe to call with a `channel` that
    // may already have been freed. wifi_task only (see _wsChannels above).
    bool WSChannels::isLive(uint8_t num, const WSChannel* channel) {
        auto it = _wsChannels.find(num);
        return it != _wsChannels.end() && it->second == channel;
    }

    // find(), not at(): an empty slot (a refused open's DISCONNECTED, or the
    // retire at the start of every open) returns without building an
    // out_of_range, so this path never allocates.
    void WSChannels::removeChannel(uint8_t num) {
        auto it = _wsChannels.find(num);
        if (it == _wsChannels.end()) {
            return;
        }
        WSChannel* wsChannel = it->second;
        if (_lastWSChannel == wsChannel) {
            _lastWSChannel = nullptr;  // no freed address left to match a later channel
        }
        wsChannel->markDead();  // ( Stage 1) an in-flight drain skips the socket op
        _webWsChannels.remove(wsChannel);
        allChannels.kill(wsChannel);
        _wsChannels.erase(it);
    }

    // Both overloads clear the PAGEID-less fallback only when it is the
    // channel being removed: a failed setup's teardown (sendTXT) must not
    // strand another live connection's fallback (Codex r1).
    void WSChannels::removeChannel(WSChannel* channel) {
        if (_lastWSChannel == channel) {
            _lastWSChannel = nullptr;
        }
        channel->markDead();  // ( Stage 1) an in-flight drain skips the socket op
        _webWsChannels.remove(channel);
        allChannels.kill(channel);
        for (auto it = _wsChannels.cbegin(); it != _wsChannels.cend();) {
            if (it->second == channel) {
                it = _wsChannels.erase(it);
            } else {
                ++it;
            }
        }
    }

    // Tears down every tracked WSChannel by routing it through the normal
    // removeChannel path.  Called from Web_Server::end() before the backing
    // WebSocketsServer is deleted, so no WSChannel is left registered with
    // allChannels holding a dangling _server pointer.
    void WSChannels::removeAllChannels() {
        std::list<WSChannel*> toRemove;
        for (auto& pair : _wsChannels) {
            toRemove.push_back(pair.second);
        }
        for (WSChannel* channel : toRemove) {
            removeChannel(channel);
        }
    }

    bool WSChannels::runGCode(int pageid, std::string cmd, const std::string& requestClientId) {
        bool has_error = false;

        WSChannel* wsChannel = getWSChannel(pageid, requestClientId);
        if (wsChannel) {
            // It is very tempting to let wsChannel->push() handle the realtime
            // character sequences so we don't have to do it here.  That does not work
            // because we need to know whether to add a newline.  We should not add newline
            // on a realtime sequence, but we must add one (if not already present)
            // on a text command.
            if (cmd.length() == 3 && cmd[0] == 0xc2 && is_realtime_command(cmd[1]) && cmd[2] == '\0') {
                // Handles old WebUIs that send a null after high-bit-set realtime chars
                wsChannel->pushRT(cmd[1]);
            } else if (cmd.length() == 2 && cmd[0] == 0xc2 && is_realtime_command(cmd[1])) {
                // Handles old WebUIs that send a null after high-bit-set realtime chars
                wsChannel->pushRT(cmd[1]);
            } else if (cmd.length() == 1 && is_realtime_command(cmd[0])) {
                wsChannel->pushRT(cmd[0]);
            } else {
                if (cmd.length() && cmd[cmd.length() - 1] != '\n') {
                    cmd += '\n';
                }
                has_error = !wsChannel->push(cmd);
            }
        } else {
            has_error = true;
        }
        return has_error;
    }

    bool WSChannels::sendError(int pageid, std::string err, const std::string& requestClientId) {
        WSChannel* wsChannel = getWSChannel(pageid, requestClientId);
        if (wsChannel) {
            return !wsChannel->sendTXT(err);
        }
        return true;
    }
    void WSChannels::sendPing() {
        // Snapshot the list before iterating.  sendTXT() calls removeChannel()
        // on send failure, which in turn calls _webWsChannels.remove() -- if
        // that ran on the list we were iterating, it would invalidate the
        // current iterator and the next loop step would be undefined.
        std::list<WSChannel*> snapshot = _webWsChannels;
        for (WSChannel* wsChannel : snapshot) {
            std::string s("PING:");
            s += std::to_string(wsChannel->id());
            // sendBIN would be okay too because the string contains only
            // ASCII characters, no UTF-8 extended characters.
            wsChannel->sendTXT(s);
        }
    }

    namespace {
        // While enforcing, a refused open or frame is dropped silently; this
        // logs at most one line per interval with the count since the last one.
        void logRefusal(const char* what, uint32_t& count, uint32_t& lastMs) {
            ++count;
            uint32_t now = millis();
            if (lastMs == 0 || now - lastMs >= 5000) {
                log_info("WebSocket " << what << " refused while enforcing (" << count << ")");
                count  = 0;
                lastMs = now ? now : 1;
            }
        }
        uint32_t s_openRefused = 0, s_openRefusedMs = 0;
        uint32_t s_frameRefused = 0, s_frameRefusedMs = 0;

        // The signed open (Global Constraints): parse /?bts1=<id>.<ctr>.<mac>,
        // verify the MAC over the five-line open message, then consume the
        // counter shared with HTTP. The MAC callback is pure HMAC.
        Pairing::WsRules::OpenOutcome verifyOpen(const std::string& uri) {
            Pairing::Service& svc = Pairing::service();
            return Pairing::WsRules::decideOpen(
                uri, svc.kid(), svc.bootIdHex(), [&svc](const std::string& id, uint64_t ctr, const Pairing::HttpRules::MacFn& mac, uint64_t* last) {
                    return svc.authenticate(id, ctr, mac, last);
                });
        }
    }  // namespace

    void WSChannels::handleEvent(WebSocketsServer* server, uint8_t num, uint8_t type, uint8_t* payload, size_t length) {
        switch (type) {
            case WStype_DISCONNECTED:
                log_debug("WebSocket disconnect " << num);
                WSChannels::removeChannel(num);
                break;
            case WStype_CONNECTED: {
                // While enforcing, the open must carry a valid signature, checked
                // before anything is allocated, registered or sent. A refused
                // client is disconnected here: disconnect() runs the library's
                // clientDisconnect synchronously (status NOT_CONNECTED, socket
                // dropped, DISCONNECTED delivered re-entrantly, where
                // removeChannel(num) finds no slot). The slot stays empty, so
                // even a frame delivered afterwards finds no channel below.
                //
                // Low memory (finding 9): the URI's length is checked before it
                // is copied, and everything the open needs (the URI, the bound
                // client id, the channel) is allocated before anything is
                // registered. A unique_ptr owns the channel until commitOpen has
                // put it in the socket map and registered it; a throw before then
                // undoes the steps already done and frees the channel, so a
                // failed open leaves no partial registration. It then takes the
                // "no channel" path below.
                //
                // A channel still in this slot missed its DISCONNECTED (the
                // library reuses a slot only once its client is gone). It is
                // retired first, before anything is allocated, so even an open
                // that fails cannot leave this slot's frames and PAGEID-less
                // requests resolving to the old channel. An empty slot takes
                // removeChannel's allocation-free path.
                removeChannel(num);
                bool enforcing = Pairing::service().enforcing();
                bool fits      = Pairing::WsRules::openUriFits(length);
                if (enforcing && !fits) {
                    logRefusal("open", s_openRefused, s_openRefusedMs);  // too long to be a signed open
                    server->disconnect(num);
                    break;
                }
                WSChannel*  wsChannel = nullptr;
                bool        sendIds   = false;
                std::string uri;            // empty strings: no allocation
                std::string boundClientId;  // kept for the log after publication
                try {
                    if (fits) {
                        uri.assign((char*)payload, length);
                    }
                    if (enforcing) {
                        Pairing::WsRules::OpenOutcome o = verifyOpen(uri);
                        if (!o.allow) {
                            logRefusal("open", s_openRefused, s_openRefusedMs);
                            server->disconnect(num);
                            break;
                        }
                        boundClientId = std::move(o.clientId);
                        sendIds       = true;  // Studio relies on CURRENT_ID/ACTIVE_ID
                    } else {
                        // Unsigned in open mode; a signed-shape open (Studio
                        // opens the same way in either mode) gets the ID lines
                        // like "/", its signature not checked. A URI too long
                        // to copy is neither.
                        sendIds = Pairing::WsRules::openModeSendsIds(uri);
                    }
                    // ( Stage 1, M-5) nothrow: the channel embeds a 512 B TX
                    // ring, so `new` needs a larger contiguous block. At the 
                    // heap floor that can fail; degrade to "no channel" (below)
                    // rather than let bad_alloc escape this callback.
                    std::unique_ptr<WSChannel> owned(new (std::nothrow) WSChannel(server, num));
                    if (owned) {
                        owned->setClientId(boundClientId);
                        WSChannel* ch = owned.get();
                        Pairing::WsRules::commitOpen([ch, num] { _wsChannels[num] = ch; },
                                                     [ch, sendIds] {
                                                         if (sendIds) {
                                                             _webWsChannels.push_front(ch);
                                                         }
                                                     },
                                                     [ch] { allChannels.registration(ch); },
                                                     [ch] { _webWsChannels.remove(ch); },
                                                     [num] { _wsChannels.erase(num); });
                        wsChannel = owned.release();
                    }
                } catch (const std::bad_alloc&) {}  // nothing registered; the channel, if any, was freed
                if (!wsChannel) {
                    if (enforcing) {
                        // The open's counter is spent and no channel can take
                        // this client's frames: close it so it reopens.
                        server->disconnect(num);
                    }
                    log_error("Creating WebSocket channel failed");
                    break;
                }

                try {
                    // remoteIP() can deliver DISCONNECTED synchronously, so it
                    // runs only now that the channel is published: a peer that
                    // drops here removes it the normal way (removeChannel(num)).
                    IPAddress ip = server->remoteIP(num);
                    // Never the bts1 token: the path before '?' only, in both modes.
                    log_debug("WebSocket " << num << " from " << ip << " path " << Pairing::WsRules::loggablePath(uri)
                                           << (enforcing ? " client " : "") << boundClientId);
                    if (sendIds && isLive(num, wsChannel)) {
                        std::string s("CURRENT_ID:");
                        s += std::to_string(num);
                        // send message to client
                        wsChannel->sendTXT(s);
                        // (HC-24) The send above can fire DISCONNECTED and free the
                        // channel. Use the local num (== id()) and skip only the second
                        // send if the channel is gone; the pause re-emit below still runs.
                        if (isLive(num, wsChannel)) {
                            s = "ACTIVE_ID:";
                            s += std::to_string(num);
                            wsChannel->sendTXT(s);
                        }
                    }
                    //  WiFi reconnect recovery: a fresh WS channel means a
                    // (re)connecting host. If we are paused with a cached
                    // instruction, re-emit it (to allChannels, now including this
                    // just-registered channel; idempotent on Studio). Self-gated,
                    // so a connect while not paused is a no-op. USB has no analog
                    // and instead answers the `?`/`$I` probe (Serial.cpp /
                    // ProcessSettings.cpp).
                    reemit_pause_instruction();
                    // The PAGEID-less fallback moves to the new channel only
                    // once its setup is done and it is still live, so a late
                    // failure (closed below) or a peer that dropped during setup
                    // leaves the previous fallback in place.
                    if (isLive(num, wsChannel)) {
                        _lastWSChannel = wsChannel;
                    }
                } catch (const std::bad_alloc&) {
                    // Registered, but its ID lines or the pause re-emit were not
                    // sent: close it the way the pairing sweep does, so the
                    // client reopens rather than sit on a half-set-up socket.
                    // `wsChannel` is only compared, never dereferenced.
                    if (isLive(num, wsChannel)) {
                        server->disconnect(num);
                        if (isLive(num, wsChannel)) {
                            removeChannel(num);
                        }
                    }
                }
            } break;
            case WStype_TEXT:
            case WStype_BIN:
                // While enforcing a socket may send only '?' and one complete
                // $Report/Interval line (WsRules::acceptFrame); anything else is
                // dropped before it reaches the channel's queue. Because every
                // accepted frame is a whole line (or the single realtime '?'),
                // lines a signed HTTP request routes onto this channel can never
                // merge with a partial line from the socket.
                //
                // A socket with no bound client was opened in open mode; its
                // channel may hold a partial line staged then, so while
                // enforcing it gets no frame at all (acceptFrameFrom).
                {
                    auto it = _wsChannels.find(num);
                    if (it == _wsChannels.end()) {
                        break;  // no channel: a refused open, or allocation failed
                    }
                    if (Pairing::service().enforcing() &&
                        !Pairing::WsRules::acceptFrameFrom(it->second->clientId(), type == WStype_BIN, payload, length)) {
                        logRefusal("frame", s_frameRefused, s_frameRefusedMs);
                        break;
                    }
                    it->second->push(payload, length);
                }
                break;
            default:
                break;
        }
    }
}
#endif
