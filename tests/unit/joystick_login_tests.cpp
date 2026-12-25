// A repeater login from the joystick screen: the screen's password entry and the
// companion's answer matching, with the real functions cut out at configure time.
#include "test.h"
#include <helpers/ContactInfo.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/util.h>

#include <cstdint>
#include <cstring>

#define ADMIN_PASSWORD_MAX 16
#define ADMIN_TIMEOUT_MS 12000
#define KEY_ENTER 0x0D
#define KEY_CANCEL 0x1B
#define KEY_HOME 0x07
#define MSG_SEND_FAILED 0
#define MSG_SEND_SENT_DIRECT 2
#define MAX_FRAME_SIZE 176
#define PUSH_CODE_LOGIN_SUCCESS 0x85
#define PUSH_CODE_LOGIN_FAIL 0x86
#define PUSH_CODE_STATUS_RESPONSE 0x87
#define PUSH_CODE_TELEMETRY_RESPONSE 0x8B
#define PUSH_CODE_BINARY_RESPONSE 0x8C
#define RESP_SERVER_LOGIN_OK 0
#ifndef K_MSEC
#define K_MSEC(ms) (ms)
#endif
#ifndef K_NO_WAIT
#define K_NO_WAIT 0
#endif

namespace {

enum { UI_JOYSTICK_LOGIN_RESULT, UI_JOYSTICK_REQ_RESPONSE };
struct ui_joystick_login_data { bool success; uint8_t permissions; uint32_t server_time; };
struct ui_joystick_req_response_data { int8_t snr, snr_remote; const uint8_t *data; uint8_t len; };
int logins_ok;
void ui_notify_joystick_event(int type, const uint8_t *, const void *d) {
    if (type == UI_JOYSTICK_LOGIN_RESULT) logins_ok += static_cast<const ui_joystick_login_data *>(d)->success;
}
void ui_signal_tx() {}
uint32_t k_uptime_get_32() { return 1000; }
struct Timer {};
template <typename T> void k_timer_stop(T *) {}
template <typename T, typename A, typename B> void k_timer_start(T *, A, B) {}

struct BaseChatMesh {
    ContactInfo repeater{};
    int result = MSG_SEND_SENT_DIRECT;
    ContactInfo *lookupContactByPubKey(const uint8_t *key, int len) { return memcmp(key, repeater.id.pub_key, len) == 0 ? &repeater : nullptr; }
    int sendLogin(const ContactInfo &, const char *, uint32_t &est) { est = 500; return result; }
};
struct Radio { float getLastSNR() const { return 0; } };
struct CompanionMesh : BaseChatMesh {
    uint32_t _pending_login = 0, _pending_status = 0, _pending_telemetry = 0, _pending_req = 0;
    uint32_t _pending_joystick_ping_tag = 0, _pending_joystick_admin_tag = 0;
    Radio radio, *_radio = &radio;
    void setPendingLogin(const uint8_t *pub_key) { memcpy(&_pending_login, pub_key, 4); }
    void startConnection(const ContactInfo &, uint16_t) {}
    void sendPush(uint8_t, const uint8_t *, size_t) {}
    void onContactResponse(const ContactInfo &contact, const uint8_t *data, uint8_t len);
};
struct Task {
    CompanionMesh mesh;
    BaseChatMesh *getMesh() { return &mesh; }
    void showAlert(const char *, int) {}
};
bool handleT9DirectionalInput(char, int &) { return false; }
void resetT9State(int &, int &, uint32_t &) {}
const char *const *getT9KeyLetters(bool) { static const char *const none[16] = {}; return none; }
void appendOrCycleT9Char(char *, int &, size_t, const char *, int, int &, int &, uint32_t &) {}

struct RepeaterAdminScreen {
    enum { STATE_PASSWORD_ENTRY, STATE_LOGGING_IN } _state = STATE_PASSWORD_ENTRY;
    Task task, *_task = &task;
    uint8_t _contact_pubkey[PUB_KEY_SIZE];
    char _password[ADMIN_PASSWORD_MAX] = "b";
    int _pwd_len = 1, _pwd_t9_sel = 11, _pwd_t9_last_key = -1, _pwd_t9_letter_index = 0;  // 11: the "save" key
    uint32_t _pwd_t9_last_press = 0, _last_sent_at = 0, _cmd_timeout_ms = 0;
    bool _pwd_kb_letters = true, _awaiting_tx = false;
    Timer _timeout_timer;
    void goBack() {}
    bool handlePasswordKey(char c);
    RepeaterAdminScreen() {
        memset(_contact_pubkey, 7, sizeof(_contact_pubkey));
        memcpy(task.mesh.repeater.id.pub_key, _contact_pubkey, sizeof(_contact_pubkey));
    }
};

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-parameter"
#include "joystick_admin.inc"
#include "contact_response.inc"
#pragma GCC diagnostic pop

const uint8_t LOGIN_OK[13] = {1, 2, 3, 4, RESP_SERVER_LOGIN_OK, 0, 1, 3};

}  // namespace

TEST(joystick_login_answer, "UNIT-JOY-005", "The answer to a login from the screen reaches the screen") {
    RepeaterAdminScreen s;
    logins_ok = 0;
    CHECK(s.handlePasswordKey(KEY_ENTER) && s._state == RepeaterAdminScreen::STATE_LOGGING_IN);
    s.task.mesh.onContactResponse(s.task.mesh.repeater, LOGIN_OK, sizeof(LOGIN_OK));
    CHECK(logins_ok == 1);
    s.task.mesh.onContactResponse(s.task.mesh.repeater, LOGIN_OK, sizeof(LOGIN_OK));
    CHECK(logins_ok == 1);  // a second one is not a login any more
}

TEST(joystick_login_not_sent, "UNIT-JOY-006", "A login that could not be sent waits for nothing") {
    RepeaterAdminScreen s;
    s.task.mesh.result = MSG_SEND_FAILED;
    CHECK(s.handlePasswordKey(KEY_ENTER) && s._state == RepeaterAdminScreen::STATE_PASSWORD_ENTRY);
    CHECK(s.task.mesh._pending_login == 0);
}
