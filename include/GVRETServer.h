#pragma once
// ============================================================================
// GVRETServer.h
// GVRET-compatible network server — makes the M5Dial appear as a SavvyCAN
// "Network Connection (GVRET)" device.
//
// Wire protocol checked against SavvyCAN's own source
// (connections/gvretserial.cpp, connections/connectionwindow.cpp):
//
//   Discovery: SavvyCAN listens on UDP 17222 and lists the sender IP of any
//     datagram it hears there. We broadcast a short ident once a second.
//
//   TCP :23. On connect SavvyCAN sends, in one burst:
//     E7 E7  F1 0C  F1 06  F1 07  F1 16  F1 01  F1 09
//   then F1 09 every 250 ms. If 10 of those (2.5 s) go unanswered it drops
//   the link. It only goes "Connected" after our reply to F1 06.
//
//   Commands SavvyCAN -> device (F1 <cmd> [payload]):
//     00 send frame       id[4] bus[1] len[1] data[len] 00
//     01 time sync        -                -> F1 01 ts[4]
//     04 set dig outputs  2 bytes
//     05 setup canbus     baud0[4] baud1[4] 00
//     06 get bus params   -                -> F1 06 en0 baud0[4] en1 baud1[4]
//     07 get device info  -                -> F1 07 build[2] eeprom ftype autolog swcan
//     08 set singlewire   1 byte
//     09 keepalive        -                -> F1 09 DE AD
//     0A set system type  1 byte
//     0C get num buses    -                -> F1 0C n
//     0D get ext buses    -                -> F1 0D 15 x 00 (no SWCAN / LIN)
//     0E set ext buses    12 bytes + 00
//     14 send FD frame    id[4] bus[1] len[1] data[len&0x7F] 00  (dropped: no FD)
//     16 get FD settings  -                (no reply = not FD capable)
//
//   Frame device -> SavvyCAN:
//     F1 00 ts[4] id[4] (bus<<4 | dlc) data[dlc] 00
//     id bit 31 set = extended frame. ts = micros(), little-endian.
//
// Threading: pushFrame() is called from loop() on core 1 (CANDataManager).
// update() runs from networkTask on core 0. Frames pass between them through
// a lock-guarded ring; every socket write happens in update(). begin()/stop()
// are called from web handlers (async_tcp task), so they only post a request
// that update() carries out.
// ============================================================================

#include <Arduino.h>
#include <WiFi.h>
#include <WiFiServer.h>
#include <WiFiClient.h>
#include <WiFiUdp.h>
#include "driver/twai.h"

#define GVRET_PORT          23
#define GVRET_UDP_PORT      17222
#define GVRET_MAX_CLIENTS   4
#define GVRET_RING_SIZE     128     // frames buffered between core 1 and core 0
#define GVRET_ANNOUNCE_MS   1000

// Allow SavvyCAN to transmit frames onto the vehicle CAN bus. When false the
// bus is reported as listen-only and frames sent from SavvyCAN are dropped.
#ifndef GVRET_ALLOW_TX
#define GVRET_ALLOW_TX      true
#endif

class GVRETServer {
public:
    static GVRETServer& getInstance() {
        static GVRETServer inst;
        return inst;
    }

    // Safe from any task: posts a start/stop request handled by update().
    void begin();
    void stop();

    // Call from networkTask every iteration — starts/stops the server,
    // accepts clients, parses commands, announces, sends queued frames.
    void update();

    // Queue a received CAN frame for all connected SavvyCAN clients.
    // Safe from any task; never touches a socket.
    void pushFrame(uint32_t id, bool extended, const uint8_t* data, uint8_t dlc);

    bool hasClients() const { return _clientCount > 0; }
    bool isRunning()  const { return _wantRunning; }

private:
    GVRETServer() : _server(GVRET_PORT) {}
    GVRETServer(const GVRETServer&) = delete;
    GVRETServer& operator=(const GVRETServer&) = delete;

    // Per-client inbound parser
    enum RxState : uint8_t { RX_IDLE, RX_CMD, RX_SKIP, RX_FRAME };
    struct Parser {
        RxState  state = RX_IDLE;
        uint8_t  cmd   = 0;       // 0x00 classic or 0x14 FD while in RX_FRAME
        int      step  = 0;
        int      skip  = 0;
        uint32_t id    = 0;
        uint8_t  bus   = 0;
        uint8_t  len   = 0;
        uint8_t  data[8] = {};
    };

    struct QFrame {
        uint32_t id;
        uint32_t ts;
        uint8_t  data[8];
        uint8_t  dlc;
        uint8_t  ext;
    };

    WiFiServer       _server;
    WiFiUDP          _udp;
    WiFiClient       _clients[GVRET_MAX_CLIENTS];
    Parser           _parsers[GVRET_MAX_CLIENTS];
    bool             _slotUsed[GVRET_MAX_CLIENTS] = {};

    volatile bool    _wantRunning = false;
    bool             _running     = false;
    volatile int     _clientCount = 0;
    uint32_t         _lastAnnounce = 0;

    QFrame           _ring[GVRET_RING_SIZE];
    volatile int     _head = 0;
    volatile int     _tail = 0;
    volatile uint32_t _dropped = 0;
    portMUX_TYPE     _mux = portMUX_INITIALIZER_UNLOCKED;

    void _start();
    void _stop();
    void _acceptClients();
    void _announce();
    void _handleByte(int idx, uint8_t b);
    void _dispatch(int idx, uint8_t cmd);
    void _frameByte(int idx, uint8_t b);
    void _transmit(const Parser& p);
    void _reply(int idx, const uint8_t* buf, size_t len);
    void _drainRing();
};
