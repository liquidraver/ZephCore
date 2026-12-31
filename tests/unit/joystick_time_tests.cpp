#include "test.h"
#include <helpers/NodePrefs.h>
#include <helpers/ui-joystick/joystick_defs.h>

namespace {

int saves;
void mesh_save_prefs() { ++saves; }

struct JoystickUITask {
    NodePrefs prefs{};
    bool back = false;
    NodePrefs *getPrefs() { return &prefs; }
    void gotoSystemScreen() { back = true; }
};

struct SystemTimeScreen {
    JoystickUITask *_task;
    int16_t _edit_minutes = 0;
    bool _editing = false;
    bool handleInput(char c);
};

#include "joystick_time.inc"

}

TEST(joystick_timezone_edit, "UNIT-JOY-007", "Time zone preview stays local until OK; cancel and unchanged edits do not save") {
    JoystickUITask task;
    SystemTimeScreen screen{&task};
    saves = 0;
    CHECK(screen.handleInput(KEY_ENTER));
    CHECK(screen.handleInput(KEY_UP));
    CHECK(screen.handleInput(KEY_RIGHT));
    CHECK(screen._edit_minutes == 75 && task.prefs.tz_offset == 0 && saves == 0);
    CHECK(screen.handleInput(KEY_CANCEL));
    CHECK(!screen._editing && task.prefs.tz_offset == 0 && saves == 0);
    CHECK(screen.handleInput(KEY_ENTER));
    CHECK(screen.handleInput(KEY_LEFT));
    CHECK(screen.handleInput(KEY_ENTER));
    CHECK(task.prefs.tz_offset == -0.25f && saves == 1);
    CHECK(screen.handleInput(KEY_ENTER));
    CHECK(screen.handleInput(KEY_ENTER));
    CHECK(saves == 1);
    CHECK(screen.handleInput(KEY_LEFT) && task.back);
}

TEST(joystick_timezone_limits, "UNIT-JOY-008", "Time zone editing clamps to UTC-12 and UTC+14, preserving quarter hours") {
    JoystickUITask task;
    SystemTimeScreen screen{&task};
    saves = 0;
    task.prefs.tz_offset = 13.75f;
    CHECK(screen.handleInput(KEY_ENTER));
    CHECK(screen.handleInput(KEY_UP));
    CHECK(screen.handleInput(KEY_RIGHT));
    CHECK(screen._edit_minutes == TZ_OFFSET_MAX * 60);
    CHECK(screen.handleInput(KEY_ENTER));
    CHECK(task.prefs.tz_offset == 14.0f);
    CHECK(saves == 1);
    task.prefs.tz_offset = -11.75f;
    CHECK(screen.handleInput(KEY_ENTER));
    CHECK(screen.handleInput(KEY_DOWN));
    CHECK(screen.handleInput(KEY_LEFT));
    CHECK(screen._edit_minutes == TZ_OFFSET_MIN * 60);
    CHECK(screen.handleInput(KEY_ENTER));
    CHECK(task.prefs.tz_offset == -12.0f && saves == 2);
}
