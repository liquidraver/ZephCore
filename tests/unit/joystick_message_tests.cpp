// helpers/ui-joystick: the message history, the ACKs of a retried message and
// the GPS heading, with the real functions cut out at configure time.
#include "test.h"
#include <helpers/ContactInfo.h>
#include <helpers/ui-joystick/joystick_defs.h>

#include <cmath>
#include <cstring>
#include <string>
#include <vector>

namespace {

struct UnreadScreen {
    struct MsgEntry { uint32_t timestamp; char from[33]; uint8_t path_len; char msg[240]; bool read; bool is_channel; };
    static const int MAX_UNREAD_MSGS = 16;
    MsgEntry _entries[MAX_UNREAD_MSGS] = {};
    int _entry_count = 0, _visible_unread_count = 0, _head_index = MAX_UNREAD_MSGS - 1, _selected = 0;

    void normalizeUnreadState();
    void addPreview(uint8_t path_len, const char *from_name, const char *msg, uint32_t timestamp,
                    bool initially_read = false, bool is_channel = false);
    void markSentEntryStatus(uint32_t ts, const char *contact_name, bool delivered);
    int getContactMsgCount(const char *contact_name) const;
    bool getContactMsgAt(const char *contact_name, int idx, const char *&out_msg, uint32_t &out_ts,
                         uint8_t *out_path = nullptr) const;
};

struct Mesh {
    ContactInfo contact{};
    std::vector<uint32_t> acks;   // expected ACK of each attempt; 0 = the send is refused
    size_t sent = 0;
    ContactInfo *lookupContactByPubKey(const uint8_t *, int) { return &contact; }
    int sendMessage(const ContactInfo &, uint32_t, uint8_t, const char *, uint32_t &ack, uint32_t &timeout) {
        ack = acks.at(sent++); timeout = 1000;
        return ack ? 1 : 0;
    }
};
void ui_signal_tx() {}

struct JoystickUITask {
    static const int MAX_PENDING_SENDS = 4;
    static const uint8_t MAX_SEND_ATTEMPTS = 5;
    struct PendingSend {
        bool active, retry_due, delivered, failed;
        uint8_t recipient_pubkey[PUB_KEY_SIZE];
        uint32_t expected_ack[MAX_SEND_ATTEMPTS];
        uint32_t timestamp;
        char text[8];
        uint8_t attempt;
        uint32_t timeout_ms;
    };
    PendingSend _pending_sends[MAX_PENDING_SENDS] = {};
    Mesh mesh, *_mesh = &mesh;
    int completed = 0;

    static const int JOYSTICK_OFFLINE_QUEUE_SIZE = 2;
    struct ChannelMsgPreview { char channel[33]; char text[240]; uint32_t timestamp; uint8_t path_len; };
    ChannelMsgPreview _ch_previews[JOYSTICK_OFFLINE_QUEUE_SIZE] = {};
    int _ch_preview_head = 0, _ch_preview_count = 0;
    UnreadScreen *_unread = nullptr;
    struct Clock {
        uint32_t getCurrentTime() const { return 100; }
    } clock, *_rtc = &clock;
    struct Display {
        bool isOn() const { return true; }
        void turnOn() {}
    } _display;
    bool _app_connected = false, _wake_on_msg = false;
    int _next_refresh = 0;

    void contactsChanged() {}
    void schedulePendingRetry(int) {}
    void completePendingSend(int i) { _pending_sends[i].active = false; ++completed; }
    void doPendingSend(int slot_idx);
    void processPendingRetries();
    ContactInfo *tryMatchPendingAck(uint32_t ack);
    void newChannelMsg(const char *channel_name, const char *text, uint32_t ts, uint8_t path_len);
};

#include "joystick_messages.inc"
#include "joystick_sends.inc"
#include "joystick_helpers.inc"

std::string origin(const UnreadScreen &s) {
    char out[48];
    formatMessageOrigin(s._entries[s._head_index].path_len, s._entries[s._head_index].from, out, sizeof(out));
    return out;
}

}  // namespace

TEST(joystick_sent_message_stays, "UNIT-JOY-001", "A sent message stays in its contact's chat once it is delivered or has failed") {
    for (const char *name : {"Bob", "Bob: home", "a name of thirty-one characters"}) {
        for (bool delivered : {true, false}) {
            UnreadScreen s;
            s.addPreview(OUT_PATH_SENT, name, "hi", 100, true);
            CHECK(s.getContactMsgCount(name) == 1 && s._visible_unread_count == 0);
            s.markSentEntryStatus(100, name, delivered);
            const char *msg = nullptr; uint32_t ts = 0; uint8_t path = 0;
            CHECK(s.getContactMsgCount(name) == 1);
            CHECK(s.getContactMsgAt(name, 0, msg, ts, &path));
            CHECK(std::string(msg) == "hi" && ts == 100);
            CHECK(path == (delivered ? OUT_PATH_SENT_HEARD : OUT_PATH_SENT_UNHEARD));
            CHECK(origin(s) == std::string(delivered ? "(>>+) " : "(>>X) ") + name + ":");
        }
    }
}

TEST(joystick_sent_message_right_one, "UNIT-JOY-002", "The outcome goes to the message it belongs to, not to a received one or another contact's") {
    UnreadScreen s;
    s.addPreview(OUT_PATH_SENT, "Bob", "first", 100, true);
    s.addPreview(2, "Bob", "received", 101);
    s.addPreview(OUT_PATH_SENT, "Bob", "second", 101, true);
    s.addPreview(OUT_PATH_SENT, "Bobby", "other", 102, true);
    s.markSentEntryStatus(101, "Bob", true);
    s.markSentEntryStatus(102, "Bob", true);   // Bobby's: untouched
    const char *msg; uint32_t ts; uint8_t path;
    CHECK(s.getContactMsgCount("Bob") == 3);
    CHECK(s.getContactMsgAt("Bob", 0, msg, ts, &path) && path == OUT_PATH_SENT_HEARD);
    CHECK(s.getContactMsgAt("Bob", 1, msg, ts, &path) && path == 2);
    CHECK(s.getContactMsgAt("Bob", 2, msg, ts, &path) && path == OUT_PATH_SENT);
    CHECK(s.getContactMsgAt("Bobby", 0, msg, ts, &path) && path == OUT_PATH_SENT);
    s.addPreview(0x43, "Eve", "3 hops at 2-byte hashes", 103);
    CHECK(origin(s) == "(3) Eve:");
}

TEST(joystick_late_ack, "UNIT-JOY-003", "The ACK of an earlier attempt delivers the message; an unsent attempt matches nothing") {
    JoystickUITask t;
    t.mesh.acks = {11, 0, 33};
    t._pending_sends[1].active = true;
    t.doPendingSend(1);
    for (int i = 0; i < 2; ++i) { t._pending_sends[1].retry_due = true; t.processPendingRetries(); }
    CHECK(t._pending_sends[1].attempt == 2 && t.completed == 0);
    CHECK(t.tryMatchPendingAck(0) == nullptr && t.tryMatchPendingAck(22) == nullptr);
    CHECK(t.tryMatchPendingAck(11) == &t.mesh.contact);
    CHECK(t._pending_sends[1].delivered && t.completed == 1);
    CHECK(t.tryMatchPendingAck(33) == nullptr);   // already delivered
}

TEST(joystick_heading, "UNIT-JOY-004", "The heading average turns the short way round, across north too") {
    auto near = [](float a, float b) { return std::fabs(a - b) < 0.01f; };
    CHECK(near(gpsSmoothHeading(359, 1), 359.7f));
    CHECK(near(gpsSmoothHeading(1, 359), 0.3f));
    CHECK(near(gpsSmoothHeading(350, 20), 0.5f));
    CHECK(near(gpsSmoothHeading(90, 110), 97.0f));
    CHECK(near(gpsSmoothHeading(90, 90), 90.0f));
    for (int h = 0; h < 360; h += 7) for (int b = 0; b < 360; b += 11) {
        float r = gpsSmoothHeading(float(h), float(b));
        CHECK(r >= 0.0f && r < 360.0f);
    }
}

TEST(joystick_unread_channel_names, "UNIT-JOY-007", "Unread uses the channel name and keeps channel messages out of contact history") {
    UnreadScreen s;
    JoystickUITask t;
    t._unread = &s;
    s.addPreview(2, "Public", "direct message", 98);
    t.newChannelMsg("#test", "hashtag message", 99, 2);
    CHECK(origin(s) == "(2) #test:");
    t.newChannelMsg("Public", "channel message", 100, 2);
    CHECK(origin(s) == "(2) Public:");

    const char *msg = nullptr;
    uint32_t ts = 0;
    CHECK(s.getContactMsgCount("Public") == 1);
    CHECK(s.getContactMsgAt("Public", 0, msg, ts));
    CHECK(std::string(msg) == "direct message" && ts == 98);
    CHECK(!s.getContactMsgAt("Public", 1, msg, ts));
}
