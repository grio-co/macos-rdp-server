/* clang -Wall -Wextra -I. tests/test_input_logic.c -o /tmp/t && /tmp/t */
#include "input/InputLogic.h"
#include <assert.h>
#include <stdio.h>

int main(void) {
    assert(il_wheel_rotation(0x078) == 120);
    assert(il_wheel_rotation(0x188) == -120);
    assert(il_wheel_rotation(0x1FF) == -1);
    assert(il_wheel_rotation(0x0FF) == 255);

    double acc = 0; int total = 0;
    for (int i = 0; i < 120; i++) total += il_wheel_accumulate(&acc, 1);
    assert(total == 48);                       /* 120 units == one notch */
    acc = 0;
    assert(il_wheel_accumulate(&acc, 1) == 0); /* tiny delta: no full line */
    assert(il_wheel_accumulate(&acc, -120) == -47); /* 0.4 px carried */
    acc = 0; assert(il_wheel_accumulate(&acc, -120) == -48);

    ILClickTracker t; il_click_init(&t);
    assert(il_click_down(&t, 0, 1.0, 0.5, 100, 100) == 1);
    assert(il_click_down(&t, 0, 1.3, 0.5, 102, 99) == 2);
    assert(il_click_down(&t, 0, 1.6, 0.5, 102, 99) == 3);
    assert(il_click_down(&t, 1, 1.7, 0.5, 102, 99) == 1);   /* other button */
    assert(il_click_down(&t, 1, 1.8, 0.5, 120, 99) == 1);   /* moved far */
    assert(il_click_down(&t, 1, 3.0, 0.5, 120, 99) == 1);   /* too slow */

    {   /* two monitors: 2560x1440 primary, 1920x1080 to its right (HiDPI 200%) */
        ILRect mons[2] = { {0, 0, 2560, 1440}, {2560, 0, 1920, 1080} };
        assert(il_monitor_at(mons, 2, 10, 10) == 0);
        assert(il_monitor_at(mons, 2, 2559, 1439) == 0);
        assert(il_monitor_at(mons, 2, 2560, 0) == 1);
        assert(il_monitor_at(mons, 2, 3000, 1300) == 0 || il_monitor_at(mons, 2, 3000, 1300) == 1);
        assert(il_monitor_at(mons, 2, 4000, 1200) == 1);    /* below #1: nearest */
        double gx, gy;
        ILRect g1 = { 2560, 0, 960, 540 };                 /* points, 2x */
        il_map_into(mons[1], g1, 2560, 0, &gx, &gy);
        assert(gx >= 2560 && gx < 2561 && gy >= 0 && gy < 1);
        il_map_into(mons[1], g1, 4479, 1079, &gx, &gy);
        assert(gx < 2560 + 960 && gx > 2560 + 959 && gy < 540 && gy > 539);
        il_map_into(mons[0], (ILRect){0, 0, 2560, 1440}, 100, 200, &gx, &gy);
        assert(fabs(gx - 100.5) < 1e-9 && fabs(gy - 200.5) < 1e-9);
    }

    {   /* Relative moves: scaled, free between displays, stopped at the outer edge. */
        ILRect d[2] = { {0, 0, 1280, 800}, {1280, 0, 1920, 1080} };
        double x, y;
        il_rel_move(d, 2, 100, 100, 10, -4, 0.5, &x, &y);
        assert(fabs(x - 105) < 1e-9 && fabs(y - 98) < 1e-9);
        il_rel_move(d, 2, 1275, 400, 20, 0, 1.0, &x, &y);       /* crosses to display 2 */
        assert(fabs(x - 1295) < 1e-9 && fabs(y - 400) < 1e-9);
        il_rel_move(d, 2, 5, 5, -50, -50, 1.0, &x, &y);         /* top-left corner */
        assert(x == 0 && y == 0);
        il_rel_move(d, 2, 3190, 1070, 100, 100, 1.0, &x, &y);   /* bottom-right of display 2 */
        assert(fabs(x - 3199.99) < 1e-9 && fabs(y - 1079.99) < 1e-9);
        il_rel_move(d, 2, 600, 790, 0, 40, 1.0, &x, &y);        /* below display 1, no display there */
        assert(fabs(x - 600) < 1e-9 && fabs(y - 799.99) < 1e-9);
        il_rel_move(d, 1, 5000, 5000, 1, 1, 1.0, &x, &y);       /* started off every display */
        assert(fabs(x - 1279.99) < 1e-9 && fabs(y - 799.99) < 1e-9);
        il_rel_move(NULL, 0, 10, 10, 5, 5, 2.0, &x, &y);        /* no displays known: unclamped */
        assert(x == 20 && y == 20);
    }

    assert(il_event_flags(0, false) == 0);
    assert(il_event_flags(IL_DEV_LSHIFT | IL_DEV_RCMD, true) ==
           (IL_DEV_LSHIFT | IL_DEV_RCMD | IL_FLAG_SHIFT | IL_FLAG_COMMAND | IL_FLAG_ALPHASHIFT));
    assert(il_event_flags(IL_DEV_RCTL, false) == (IL_DEV_RCTL | IL_FLAG_CONTROL));
    assert(il_modifier_device_bit(IL_VK_ALT_R) == IL_DEV_RALT && il_modifier_device_bit(0) == 0);
    puts("ok");
    return 0;
}
