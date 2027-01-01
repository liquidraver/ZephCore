// CompanionSerial over MultiSerialInterface (app/CompanionSerial.h, LLD 08): a reply goes to the client that
// asked; every other connected client gets a copy where it fits and never holds anybody up.
#include "test.h"

#include <app/CompanionSerial.h>
#include <helpers/MultiSerialInterface.h>

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <deque>
#include <vector>

namespace {
using Frame = std::vector<uint8_t>;

// One transport: takes `room` more frames, then refuses until it is given room again.
struct Client : BaseSerialInterface {
    bool enabled = false, connected = true;
    size_t room = SIZE_MAX;
    std::vector<Frame> got;            // frames written to this client
    std::deque<Frame> commands;        // frames this client sent

    void enable() override { enabled = true; }
    void disable() override { enabled = false; }
    bool isEnabled() const override { return enabled; }
    bool isConnected() const override { return connected; }
    bool isWriteBusy() const override { return room == 0; }
    size_t writeFrame(const uint8_t src[], size_t len) override {
        if (room == 0) return 0;
        if (room != SIZE_MAX) room--;
        got.emplace_back(src, src + len);
        return len;
    }
    size_t checkRecvFrame(uint8_t dest[]) override {
        if (commands.empty()) return 0;
        const Frame f = commands.front();
        commands.pop_front();
        std::memcpy(dest, f.data(), f.size());
        return f.size();
    }
    size_t times(const Frame& f) const { return size_t(std::count(got.begin(), got.end(), f)); }
};

struct Companion {
    Client ble, usb;
    MultiSerialInterface multi;
    CompanionSerial serial{multi};
    uint8_t buf[MAX_FRAME_SIZE] = {};

    Companion() {
        multi.addInterface(InterfaceType::Bluetooth, &ble);
        multi.addInterface(InterfaceType::USB, &usb);
        serial.enable();
    }
    size_t write(const Frame& f) { return serial.writeFrame(f.data(), f.size()); }
    // `c` sends a one-byte command; true if the main loop reads exactly that.
    bool command(Client& c, uint8_t code) {
        c.commands.push_back({code});
        return serial.checkRecvFrame(buf) == 1 && buf[0] == code;
    }
};

const Frame REPLY_A = {0x10, 'a'};
const Frame REPLY_B = {0x10, 'b'};
const Frame PUSH = {0x83, 7};
}  // namespace

TEST(companion_serial_stalled_other_client, "UNIT-CSER-001",
     "A client that stops reading delays nobody: the asking client gets each reply once, its next command is read, pushes reach it and the contact dump follows it") {
    Companion c;
    c.usb.room = 0;                                    // a program holding the USB port open without reading
    CHECK(c.command(c.ble, 0x0A));
    CHECK(c.write(REPLY_A) == REPLY_A.size());
    CHECK(!c.serial.holding());
    for (int i = 0; i < 20; ++i) c.serial.retry();
    CHECK(c.ble.times(REPLY_A) == 1);
    CHECK(c.usb.got.empty());
    CHECK(!c.serial.isWriteBusy());
    CHECK(c.command(c.ble, 0x0A));
    CHECK(c.write(REPLY_B) == REPLY_B.size());
    CHECK(c.ble.times(REPLY_B) == 1);
    c.write(PUSH);
    CHECK(c.ble.times(PUSH) == 1);
    CHECK(c.usb.got.empty());
}

TEST(companion_serial_reply_held_for_asker, "UNIT-CSER-002",
     "A reply the asking client cannot take is held for it, blocks further writes and command reads, and reaches it once it has room; the other client got one copy") {
    Companion c;
    CHECK(c.command(c.ble, 0x0A));
    c.ble.room = 0;
    CHECK(c.serial.isWriteBusy());
    CHECK(c.write(REPLY_A) == REPLY_A.size());
    CHECK(c.serial.holding());
    CHECK(c.usb.times(REPLY_A) == 1);
    CHECK(c.ble.got.empty());
    CHECK(c.write(REPLY_B) == 0);
    CHECK(c.write(PUSH) == 0);
    c.ble.commands.push_back({0x0A});
    c.usb.commands.push_back({0x0A});
    CHECK(c.serial.checkRecvFrame(c.buf) == 0);
    c.serial.retry();
    CHECK(c.serial.holding());
    CHECK(c.ble.got.empty());
    c.ble.room = SIZE_MAX;
    c.serial.retry();
    c.serial.retry();
    CHECK(!c.serial.holding());
    CHECK(c.ble.times(REPLY_A) == 1);
    CHECK(c.usb.times(REPLY_A) == 1);
    CHECK(c.serial.checkRecvFrame(c.buf) == 1);
}

TEST(companion_serial_asker_disconnects, "UNIT-CSER-003",
     "A held reply is dropped when its client disconnects, without another copy to the rest; with no client connected a reply is refused, not held") {
    Companion c;
    CHECK(c.command(c.usb, 0x0A));
    c.usb.room = 0;
    CHECK(c.write(REPLY_A) == REPLY_A.size());
    CHECK(c.serial.holding());
    CHECK(c.ble.times(REPLY_A) == 1);
    c.usb.connected = false;
    c.serial.retry();
    CHECK(!c.serial.holding());
    CHECK(c.ble.times(REPLY_A) == 1);
    CHECK(c.usb.got.empty());
    c.ble.connected = false;
    CHECK(c.write(REPLY_B) == 0);
    CHECK(!c.serial.holding());
}

TEST(companion_serial_dump_keeps_owner, "UNIT-CSER-004",
     "A multi-frame reply stays with its client when another sends a command in between: delivery and pacing follow the owner") {
    Companion c;
    CHECK(c.command(c.ble, 0x04));
    BaseSerialInterface *owner = c.serial.source();
    CHECK(c.command(c.usb, 0x14));                     // another client asks something mid-dump
    c.serial.answer(owner);
    c.ble.room = 0;
    CHECK(c.serial.isWriteBusy());                     // paced by the owner, not by the free client
    CHECK(c.write(REPLY_A) == REPLY_A.size());
    CHECK(c.serial.holding());
    c.serial.answerSource();
    c.ble.room = SIZE_MAX;
    c.serial.retry();
    CHECK(c.ble.times(REPLY_A) == 1);
    CHECK(c.write(REPLY_B) == REPLY_B.size());         // ordinary replies go to the last asker again
    CHECK(c.usb.times(REPLY_B) == 1);
}
