// ============================================================================
// GVRETServer.cpp — GVRET network server for SavvyCAN (see GVRETServer.h)
// ============================================================================

#include "GVRETServer.h"
#include "Config.h"
#include <string.h>

// GVRET command bytes (SavvyCAN gvretserial.cpp)
#define GV_START            0xF1
#define GV_FRAME            0x00
#define GV_TIME_SYNC        0x01
#define GV_SET_DIG_OUT      0x04
#define GV_SETUP_CANBUS     0x05
#define GV_GET_CANBUS       0x06
#define GV_GET_DEVINFO      0x07
#define GV_SET_SWCAN        0x08
#define GV_KEEPALIVE        0x09
#define GV_SET_SYSTYPE      0x0A
#define GV_GET_NUMBUSES     0x0C
#define GV_GET_EXTBUSES     0x0D
#define GV_SET_EXTBUSES     0x0E
#define GV_FD_FRAME         0x14
#define GV_GET_FD           0x16

#define GV_BUILD_NUM        333     // GVRET build that supports time sync

static inline void put32(uint8_t* p, uint32_t v) {
    p[0] = (uint8_t)(v);
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

// ---------------------------------------------------------------------------
// begin / stop — post a request; update() does the work on the network task
// ---------------------------------------------------------------------------
void GVRETServer::begin() { _wantRunning = true; }
void GVRETServer::stop()  { _wantRunning = false; }

void GVRETServer::_start() {
    _server.begin();
    _server.setNoDelay(true);
    portENTER_CRITICAL(&_mux);
    _head = _tail = 0;
    portEXIT_CRITICAL(&_mux);
    _dropped      = 0;
    _lastAnnounce = 0;
    _running      = true;
    Serial.printf("[GVRET] TCP :%d (SavvyCAN), UDP announce :%d, TX %s\n",
                  GVRET_PORT, GVRET_UDP_PORT, GVRET_ALLOW_TX ? "enabled" : "disabled");
}

void GVRETServer::_stop() {
    _clientCount = 0;   // pushFrame stops queueing first
    for (int i = 0; i < GVRET_MAX_CLIENTS; i++) {
        if (_clients[i].connected()) _clients[i].stop();
        _parsers[i]  = Parser();
        _slotUsed[i] = false;
    }
    _server.end();
    _udp.stop();
    _running = false;
    Serial.println("[GVRET] Server stopped");
}

// ---------------------------------------------------------------------------
// update — networkTask (core 0) only
// ---------------------------------------------------------------------------
void GVRETServer::update() {
    if (_wantRunning && !_running) _start();
    if (!_wantRunning && _running) _stop();
    if (!_running) return;

    // Drop dead connections
    int live = 0;
    for (int i = 0; i < GVRET_MAX_CLIENTS; i++) {
        if (_clients[i].connected()) { live++; continue; }
        if (_slotUsed[i]) {
            _slotUsed[i] = false;
            _clients[i].stop();
            Serial.printf("[GVRET] Client %d disconnected\n", i);
        }
    }
    _clientCount = live;

    _acceptClients();

    // Parse inbound commands
    for (int i = 0; i < GVRET_MAX_CLIENTS; i++) {
        while (_clients[i].connected() && _clients[i].available() > 0) {
            int b = _clients[i].read();
            if (b < 0) break;
            _handleByte(i, (uint8_t)b);
        }
    }

    uint32_t now = millis();
    if (now - _lastAnnounce >= GVRET_ANNOUNCE_MS) {
        _lastAnnounce = now;
        _announce();
    }

    _drainRing();
}

// ---------------------------------------------------------------------------
// _acceptClients
// ---------------------------------------------------------------------------
void GVRETServer::_acceptClients() {
    if (!_server.hasClient()) return;

    for (int i = 0; i < GVRET_MAX_CLIENTS; i++) {
        if (!_clients[i].connected()) {
            _clients[i] = _server.available();
            _clients[i].setNoDelay(true);
            _parsers[i] = Parser();
            _slotUsed[i] = true;
            _clientCount = _clientCount + 1;
            Serial.printf("[GVRET] Client %d connected from %s\n",
                          i, _clients[i].remoteIP().toString().c_str());
            return;
        }
    }

    WiFiClient rejected = _server.available();
    rejected.stop();
    Serial.println("[GVRET] Max clients reached — connection rejected");
}

// ---------------------------------------------------------------------------
// _announce — UDP broadcast so SavvyCAN lists this device (payload ignored)
// ---------------------------------------------------------------------------
void GVRETServer::_announce() {
    static const char ident[] = "ZombieVerter-Display";
    wifi_mode_t mode = WiFi.getMode();

    if (mode & WIFI_AP) {
        _udp.beginPacket(WiFi.softAPBroadcastIP(), GVRET_UDP_PORT);
        _udp.write((const uint8_t*)ident, sizeof(ident) - 1);
        _udp.endPacket();
    }
    if ((mode & WIFI_STA) && WiFi.status() == WL_CONNECTED) {
        _udp.beginPacket(WiFi.broadcastIP(), GVRET_UDP_PORT);
        _udp.write((const uint8_t*)ident, sizeof(ident) - 1);
        _udp.endPacket();
    }
}

// ---------------------------------------------------------------------------
// Inbound parser — one byte at a time, per client
// ---------------------------------------------------------------------------
void GVRETServer::_handleByte(int idx, uint8_t b) {
    Parser& p = _parsers[idx];
    switch (p.state) {
        case RX_IDLE:
            if (b == GV_START) p.state = RX_CMD;   // E7 binary-mode bytes land here too
            break;
        case RX_CMD:
            _dispatch(idx, b);
            break;
        case RX_SKIP:
            if (--p.skip <= 0) p.state = RX_IDLE;
            break;
        case RX_FRAME:
            _frameByte(idx, b);
            break;
    }
}

void GVRETServer::_dispatch(int idx, uint8_t cmd) {
    Parser& p = _parsers[idx];
    p.state = RX_IDLE;

    switch (cmd) {
        case GV_FRAME:
        case GV_FD_FRAME:
            p.state = RX_FRAME;
            p.cmd   = cmd;
            p.step  = 0;
            p.id    = 0;
            break;

        case GV_TIME_SYNC: {
            uint8_t r[6] = { GV_START, GV_TIME_SYNC };
            put32(r + 2, micros());
            _reply(idx, r, sizeof(r));
            break;
        }

        case GV_GET_CANBUS: {
            // en byte: bit0 = enabled, high nibble = listen-only
            uint8_t r[12] = { GV_START, GV_GET_CANBUS };
            r[2] = GVRET_ALLOW_TX ? 0x01 : 0x11;
            put32(r + 3, CAN_BAUDRATE);
            r[7] = 0x00;                 // CAN1 absent
            put32(r + 8, 0);
            _reply(idx, r, sizeof(r));
            Serial.printf("[GVRET] Client %d: bus params sent — Connected\n", idx);
            break;
        }

        case GV_GET_DEVINFO: {
            uint8_t r[8] = { GV_START, GV_GET_DEVINFO,
                             (uint8_t)(GV_BUILD_NUM & 0xFF), (uint8_t)(GV_BUILD_NUM >> 8),
                             0x00,   // eeprom version
                             0x00,   // file type
                             0x00,   // auto-log
                             0x00 }; // single-wire CAN
            _reply(idx, r, sizeof(r));
            break;
        }

        case GV_KEEPALIVE: {
            static const uint8_t r[4] = { GV_START, GV_KEEPALIVE, 0xDE, 0xAD };
            _reply(idx, r, sizeof(r));
            break;
        }

        case GV_GET_NUMBUSES: {
            uint8_t r[3] = { GV_START, GV_GET_NUMBUSES, 1 };
            _reply(idx, r, sizeof(r));
            break;
        }

        case GV_GET_EXTBUSES: {
            uint8_t r[17] = { GV_START, GV_GET_EXTBUSES };   // 15 x 0: no SWCAN / LIN
            _reply(idx, r, sizeof(r));
            break;
        }

        // Settings we can't change: consume the payload so we stay in sync
        case GV_SET_DIG_OUT:  p.state = RX_SKIP; p.skip = 2;  break;
        case GV_SETUP_CANBUS: p.state = RX_SKIP; p.skip = 9;  break;
        case GV_SET_SWCAN:    p.state = RX_SKIP; p.skip = 1;  break;
        case GV_SET_SYSTYPE:  p.state = RX_SKIP; p.skip = 1;  break;
        case GV_SET_EXTBUSES: p.state = RX_SKIP; p.skip = 13; break;

        case GV_GET_FD:       // no reply: SavvyCAN treats us as classic CAN only
        default:              // unknown: wait for the next F1
            break;
    }
}

// Outbound frame from SavvyCAN: id[4] bus[1] len[1] data[len] trailing[1]
void GVRETServer::_frameByte(int idx, uint8_t b) {
    Parser& p = _parsers[idx];

    if (p.step < 4) {
        p.id |= (uint32_t)b << (8 * p.step);
    } else if (p.step == 4) {
        p.bus = b;
    } else if (p.step == 5) {
        if (p.cmd == GV_FRAME) {
            p.len = b & 0x0F;
            if (p.len > 8) { p.state = RX_IDLE; return; }    // not a valid classic frame
        } else {
            p.len = b & 0x7F;
            if (p.len > 64) { p.state = RX_IDLE; return; }
        }
    } else if (p.step < 6 + p.len) {
        int i = p.step - 6;
        if (i < 8) p.data[i] = b;
    } else {
        // trailing byte — frame complete
        p.state = RX_IDLE;
        if (p.cmd == GV_FRAME) _transmit(p);
        return;
    }
    p.step++;
}

void GVRETServer::_transmit(const Parser& p) {
#if GVRET_ALLOW_TX
    if (p.bus != 0) return;                  // only CAN0 exists

    twai_message_t msg = {};
    bool ext = (p.id & 0x80000000UL) != 0;
    msg.identifier       = p.id & (ext ? 0x1FFFFFFFUL : 0x7FFUL);
    msg.extd             = ext ? 1 : 0;
    msg.data_length_code = p.len;
    memcpy(msg.data, p.data, p.len);

    // Non-blocking: never stall the network task on a full TX queue
    esp_err_t rc = twai_transmit(&msg, 0);
    #if DEBUG_SERIAL
    Serial.printf("[GVRET] TX 0x%03lX dlc=%u %s\n", (unsigned long)msg.identifier,
                  p.len, rc == ESP_OK ? "ok" : esp_err_to_name(rc));
    #else
    (void)rc;
    #endif
#else
    (void)p;
#endif
}

void GVRETServer::_reply(int idx, const uint8_t* buf, size_t len) {
    if (_clients[idx].connected()) _clients[idx].write(buf, len);
}

// ---------------------------------------------------------------------------
// pushFrame — any task (called from loop() on core 1)
// ---------------------------------------------------------------------------
void GVRETServer::pushFrame(uint32_t id, bool extended, const uint8_t* data, uint8_t dlc) {
    if (!_running || _clientCount == 0) return;
    if (dlc > 8) dlc = 8;

    portENTER_CRITICAL(&_mux);
    int next = (_head + 1) % GVRET_RING_SIZE;
    if (next != _tail) {
        QFrame& f = _ring[_head];
        f.id  = id;
        f.ts  = (uint32_t)micros();
        f.dlc = dlc;
        f.ext = extended ? 1 : 0;
        memcpy(f.data, data, dlc);
        _head = next;
    } else {
        _dropped = _dropped + 1;
    }
    portEXIT_CRITICAL(&_mux);
}

// ---------------------------------------------------------------------------
// _drainRing — encode queued frames and send to every client (core 0 only)
// ---------------------------------------------------------------------------
void GVRETServer::_drainRing() {
    static const size_t MAX_FRAME = 2 + 4 + 4 + 1 + 8 + 1;   // 20 bytes
    static uint8_t out[512];   // static: keep it off the 4 KB networkTask stack

    for (;;) {
        size_t n = 0;

        portENTER_CRITICAL(&_mux);
        while (_tail != _head && n + MAX_FRAME <= sizeof(out)) {
            const QFrame& f = _ring[_tail];
            uint32_t wireId = f.ext ? (f.id | 0x80000000UL) : f.id;
            out[n++] = GV_START;
            out[n++] = GV_FRAME;
            put32(out + n, f.ts);   n += 4;
            put32(out + n, wireId); n += 4;
            out[n++] = f.dlc & 0x0F;                 // bus 0 in high nibble
            memcpy(out + n, f.data, f.dlc); n += f.dlc;
            out[n++] = 0x00;
            _tail = (_tail + 1) % GVRET_RING_SIZE;
        }
        portEXIT_CRITICAL(&_mux);

        if (n == 0) break;
        for (int i = 0; i < GVRET_MAX_CLIENTS; i++) {
            if (_clients[i].connected()) _clients[i].write(out, n);
        }
    }

    uint32_t dropped = _dropped;
    if (dropped) {
        _dropped = 0;
        #if DEBUG_SERIAL
        Serial.printf("[GVRET] %lu frames dropped (ring full)\n", (unsigned long)dropped);
        #endif
    }
}
