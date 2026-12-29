// adapters/usb/ZephyrCompanionUSB.cpp: who owns the wired session, with the real
// functions cut out at configure time, for a plain UART and for USB CDC (DTR).
#include "test.h"
#include <zephyr/logging/log.h>

#include <cstdint>

namespace {

struct companion_link_cbs {
    void (*on_connected)(void);
    void (*on_disconnected)(void);
};
void zc_pm_block_sleep() {}
bool zephcore_usbd_is_suspended() { return false; }

namespace uart {
bool usb_session_active, usb_session_is_text, usb_link_up;
const companion_link_cbs *s_link;
#define COMPANION_HAS_DTR 0
#include "wired_session.inc"
#undef COMPANION_HAS_DTR
}

namespace cdc {
bool usb_session_active, usb_session_is_text, usb_link_up;
const companion_link_cbs *s_link;
#define COMPANION_HAS_DTR 1
#include "wired_session.inc"
#undef COMPANION_HAS_DTR
}

TEST(uart_app_after_console, "UNIT-WIRED-001", "On a plain UART an app's frame takes over a text console session");
TEST(cdc_session_keeps_its_kind, "UNIT-WIRED-002", "On USB CDC a session keeps its kind until DTR drops");

static void uart_app_after_console() {
    uart::usb_session_begin('v', true);
    CHECK(!uart::zephcore_usb_companion_is_connected());
    uart::usb_session_begin(0x16, false);
    CHECK(uart::zephcore_usb_companion_is_connected());
    // A console line later in the app's session does not take it away.
    uart::usb_session_begin('v', true);
    CHECK(uart::zephcore_usb_companion_is_connected());
}

static void cdc_session_keeps_its_kind() {
    cdc::usb_session_begin('v', true);
    cdc::usb_session_begin(0x16, false);
    CHECK(!cdc::zephcore_usb_companion_is_connected());
}

}
