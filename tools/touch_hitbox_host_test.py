#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""中文：全链路触控热区、顶角手势让渡、键盘无缝网格与防抖回归测试。
English: End-to-end touch hit-area, top-corner quick-menu yield, seamless keyboard grid, and slop regressions.
"""
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]

# 1) 验证主循环与跟手采样在手指按住时的兜底轮询周期已降至 30ms，静止仍为 500ms。
# 1) Verify held touch fallback poll interval dropped to 30ms while idle remains 500ms.
app_loop_src = (ROOT / 'main/app/app_loop.c').read_text()
assert 'const int64_t touch_interval = s_last_raw.touched ? 30 : 500;' in app_loop_src
reader_cap_src = (ROOT / 'main/app/reader_capture.c').read_text()
assert '(last.touched?30:500)' in reader_cap_src

# 2A) C 主机测试：ui_kit 热区辅助与阅读顶栏无缝热区。
# 2A) C host test: ui_kit hit helpers and seamless reader header rects.
UNIT_HELPERS = r'''
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include "ui_kit.h"
#include "ui_reader_layout.h"

bool ui_rect_hit(EpdRect r, uint16_t x, uint16_t y) {
    return x >= r.x && y >= r.y && x < r.x + r.width && y < r.y + r.height;
}

static bool rect_contains(EpdRect outer, EpdRect inner) {
    return inner.x >= outer.x && inner.y >= outer.y &&
           inner.x + inner.width <= outer.x + outer.width &&
           inner.y + inner.height <= outer.y + outer.height;
}

int main(void) {
    assert(UI_TOUCH_SLOP_PX == 36);
    assert(UI_TOUCH_RELEASE_SLOP_PX == 48);

    // ui_rect_pad 不发生左/上边界负值下溢。
    EpdRect edge = ui_rect_pad((EpdRect){10, 8, 40, 40}, 20, 20);
    assert(edge.x == 0 && edge.y == 0 && edge.width == 70 && edge.height == 68);
    assert(ui_rect_hit_pad((EpdRect){100, 200, 40, 40}, 12, 16, 88, 184));
    assert(!ui_rect_hit_pad((EpdRect){100, 200, 40, 40}, 12, 16, 87, 184));
    assert(ui_rect_hit_pad((EpdRect){100, 200, 40, 40}, 12, 16, 151, 255));
    assert(!ui_rect_hit_pad((EpdRect){100, 200, 40, 40}, 12, 16, 152, 255));

    // ui_nav_back_hit 与 ui_click_feedback 的返回按钮按压反馈区完全一致。
    // 标准 ui_nav_back(fb, 36, 79) 注册反馈框为 {26, 82, 64, 64}，外扩 (26, 18) -> {0, 64, 116, 100}。
    EpdRect fb_box = ui_rect_pad((EpdRect){26, 82, 64, 64}, 26, 18);
    assert(fb_box.x == 0 && fb_box.y == 64 && fb_box.width == 116 && fb_box.height == 100);
    assert(ui_nav_back_hit(36, 79, 0, 64));
    assert(ui_nav_back_hit(36, 79, 115, 163));
    assert(!ui_nav_back_hit(36, 79, 116, 114));
    assert(!ui_nav_back_hit(36, 79, 58, 63));
    assert(!ui_nav_back_hit(36, 79, 58, 164));

    // 阅读顶栏三个按钮：视觉绘制框严格位于热区内，收藏与全屏在 x=586 无缝衔接。
    EpdRect back_h = ui_reader_back_hit_rect();
    EpdRect fav_h = ui_reader_favorite_hit_rect();
    EpdRect full_h = ui_reader_fullscreen_hit_rect();
    assert(rect_contains(back_h, ui_reader_back_control()));
    assert(rect_contains(fav_h, ui_reader_favorite_control()));
    assert(rect_contains(full_h, ui_reader_fullscreen_control()));
    assert(fav_h.x + fav_h.width == full_h.x);
    assert(back_h.y >= 64 && back_h.y + back_h.height < 176);
    assert(full_h.x + full_h.width == UI_LOCK_WIDTH);
    return 0;
}
'''

# 2B) C 主机测试：快捷栏顶角让渡。
# 2B) C host test: quick-menu top-corner yield.
UNIT_QUICK = r'''
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include "ui_quick_menu.h"

int ui_key_hit_test(uint16_t x, uint16_t y) { (void)x; return y > 1216 ? 0 : -1; }

int main(void) {
    ui_quick_menu_t menu;
    ui_quick_menu_reset(&menu);
    ui_quick_action_t action = UI_QUICK_NONE;

    // 左上角 (x < 92) 与右上角 (x >= 592) 在菜单关闭时必须放行，避免吞掉顶角图标点击。
    const uint16_t corner_xs[] = {0, 20, 44, 91, 592, 640, 683};
    for (size_t i = 0; i < sizeof(corner_xs) / sizeof(corner_xs[0]); ++i) {
        cst836u_touch_t t = {.x = corner_xs[i], .y = 20, .count = 1, .touched = true};
        app_ctx_t ctx = {.touch = &t, .now_ms = 100, .pressed = true, .released = false};
        assert(!ui_quick_menu_feed(&menu, &ctx, true, &action));
        assert(action == UI_QUICK_NONE && !menu.open);
    }

    // 顶部中间区域 (92 <= x < 592, y <= 32) 仍可正常下拉展开快捷控制栏。
    const uint16_t center_xs[] = {92, 342, 591};
    for (size_t i = 0; i < sizeof(center_xs) / sizeof(center_xs[0]); ++i) {
        ui_quick_menu_reset(&menu);
        cst836u_touch_t t0 = {.x = center_xs[i], .y = 20, .count = 1, .touched = true};
        app_ctx_t c0 = {.touch = &t0, .now_ms = 0, .pressed = true, .released = false};
        assert(ui_quick_menu_feed(&menu, &c0, true, &action) && action == UI_QUICK_NONE);
        cst836u_touch_t t1 = {.x = center_xs[i], .y = 100, .count = 1, .touched = true};
        app_ctx_t c1 = {.touch = &t1, .now_ms = 120, .pressed = false, .released = false};
        assert(ui_quick_menu_feed(&menu, &c1, true, &action) && action == UI_QUICK_OPEN && menu.open);
    }
    return 0;
}
'''

# 2B) C 主机测试：全键盘与九宫格无缝按键热区（相邻按键间横缝/竖缝无死区）。
# 2B) C host test: seamless QWERTY and T9 keyboard hit grid (zero horizontal/vertical dead gaps).
UNIT_KEYBOARD = r'''
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "ui_keyboard.h"
#include "ui_text_edit.h"

int html_test_fail_after = -1;
void ui_fill_round_rect(uint8_t *fb, EpdRect r, int radius, uint8_t gray) { (void)fb; (void)r; (void)radius; (void)gray; }
void ui_draw_round_rect(uint8_t *fb, EpdRect r, int radius, uint8_t gray) { (void)fb; (void)r; (void)radius; (void)gray; }
void epd_draw_line(int a, int b, int c, int d, uint8_t gray, uint8_t *fb) { (void)a; (void)b; (void)c; (void)d; (void)gray; (void)fb; }
void ui_text_fixed_vc(uint8_t *fb, int x, int y, int px, const char *text, enum EpdFontFlags align, bool inverse) {
    (void)fb; (void)x; (void)y; (void)px; (void)text; (void)align; (void)inverse;
}
int ui_text_fixed_width_px(int px, const char *text) {
    int n = 0;
    for (const unsigned char *p = (const unsigned char *)text; *p; ++p)
        if ((*p & 192) != 128) n += *p >= 128 ? px : px / 2;
    return n;
}
void ui_text_input_composition(uint8_t *fb, const char *text, EpdRect r, int px) { (void)fb; (void)text; (void)r; (void)px; }
bool ui_rect_hit(EpdRect r, uint16_t x, uint16_t y) { return x >= r.x && y >= r.y && x < r.x + r.width && y < r.y + r.height; }
void epd_fill_rect(EpdRect r, uint8_t gray, uint8_t *fb) { (void)r; (void)gray; (void)fb; }
void ui_clear_rect_fast(uint8_t *fb, EpdRect r) { (void)fb; (void)r; }
EpdRect ui_rect_union(EpdRect a, EpdRect b) {
    int x = a.x < b.x ? a.x : b.x, y = a.y < b.y ? a.y : b.y;
    int r = a.x + a.width > b.x + b.width ? a.x + a.width : b.x + b.width;
    int d = a.y + a.height > b.y + b.height ? a.y + a.height : b.y + b.height;
    return (EpdRect){x, y, r - x, d - y};
}
void ui_text_input_draw(uint8_t *fb, const ui_text_edit_t *edit, EpdRect r, int px, bool masked, const char *suffix) {
    (void)fb; (void)edit; (void)r; (void)px; (void)masked; (void)suffix;
}

int main(void) {
    char buf[64] = "";
    ui_text_edit_t edit;
    ui_text_edit_init(&edit, buf, sizeof(buf));
    const int top = 560;

    // 1) 英文全键盘：原先相邻字母键的 8px 横缝 (x=84) 与 10px 竖缝 (y=813) 都不再是死区。
    ui_keyboard_begin(&edit, true);
    assert(ui_keyboard_tap(84, top + 214, top, 10) == UI_KEYBOARD_CHANGED);
    assert(buf[0] == 'q' || buf[0] == 'w');
    buf[0] = 0; ui_text_edit_init(&edit, buf, sizeof(buf));
    assert(ui_keyboard_tap(52, top + 253, top, 20) == UI_KEYBOARD_CHANGED);
    assert(buf[0] != 0);

    // 2) 九宫格中文：相邻九键之间的缝隙 (col1/col2 间隙 x=411, y=774) 与行缝 (x=340, y=813) 都不再是死区。
    buf[0] = 0; ui_text_edit_init(&edit, buf, sizeof(buf));
    ui_keyboard_begin(&edit, false);
    assert(ui_keyboard_tap(411, top + 214, top, 30) == UI_KEYBOARD_CHANGED);
    assert(ui_keyboard_pending());
    assert(ui_keyboard_tap(340, top + 253, top, 40) == UI_KEYBOARD_CHANGED);
    ui_keyboard_end();
    return 0;
}
'''

with tempfile.TemporaryDirectory(prefix='touch-hitbox-') as d:
    p = Path(d)
    src0, exe0 = p / 'helpers.c', p / 'helpers'
    src0.write_text(UNIT_HELPERS)
    subprocess.run([
        'cc', '-std=c11', '-Wall', '-Wextra', '-Werror', '-Wno-unused-function',
        '-fsanitize=address,undefined', '-g',
        '-I' + str(ROOT / 'tools/ui_gesture_stubs'),
        '-I' + str(ROOT / 'main/ui'),
        '-I' + str(ROOT / 'main'),
        str(src0),
        '-o', str(exe0),
    ], check=True)
    subprocess.run([str(exe0)], check=True)

    src1, exe1 = p / 'quick.c', p / 'quick'
    src1.write_text(UNIT_QUICK)
    subprocess.run([
        'cc', '-std=c11', '-Wall', '-Wextra', '-Werror', '-Wno-unused-function',
        '-fsanitize=address,undefined', '-g',
        '-I' + str(ROOT / 'tools/app_loop_stubs'),
        '-I' + str(ROOT / 'main/app'),
        '-I' + str(ROOT / 'main/ui'),
        '-I' + str(ROOT / 'tools/ui_gesture_stubs'),
        str(src1),
        str(ROOT / 'main/ui/ui_quick_menu_input.c'),
        '-o', str(exe1),
    ], check=True)
    subprocess.run([str(exe1)], check=True)

    src2, exe2 = p / 'kb.c', p / 'kb'
    src2.write_text(UNIT_KEYBOARD)
    subprocess.run([
        'cc', '-std=gnu11', '-Wall', '-Wextra', '-Werror', '-Wno-unused-function',
        '-fsanitize=address,undefined', '-g',
        '-I' + str(ROOT / 'tools/ui_gesture_stubs'),
        '-I' + str(ROOT / 'tools/html_text_stubs'),
        '-I' + str(ROOT / 'main/ui'),
        '-I' + str(ROOT / 'main/font'),
        '-I' + str(ROOT / 'components/read_pico_search/include'),
        str(src2),
        str(ROOT / 'main/ui/ui_keyboard.c'),
        str(ROOT / 'main/ui/ui_ime.c'),
        str(ROOT / 'main/ui/ui_text_edit.c'),
        str(ROOT / 'components/read_pico_search/read_pico_search.c'),
        '-o', str(exe2),
    ], check=True)
    subprocess.run([str(exe2)], check=True)

print("PASS: touch_hitbox_host_test (slop 36/48, nav-back alignment, seamless reader header, quick-menu corner yield, seamless keyboard grid, 30ms held poll)")
