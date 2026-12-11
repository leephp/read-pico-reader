#!/usr/bin/env python3
# SPDX-License-Identifier: LicenseRef-Kiikoread-Personal-Study-1.0
"""Verify non-blocking File Manager async flows (probe UX, cache reuse, partial redraws, preemption, bg search, bg copy/cancel/delete/format)."""
from pathlib import Path
import os
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]

UNIT = r'''
#include <assert.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define ESP_PLATFORM 1
#define pdPASS 1
#define pdMS_TO_TICKS(ms) (ms)

/* Intercept FreeRTOS task creation with real detached pthreads */
typedef struct {
    void (*fn)(void *);
    void *arg;
} thread_req_t;

static pthread_t g_ui_thread;
static atomic_uint g_tasks_spawned;
static atomic_uint g_space_cancels;
static atomic_uint g_sd_gen = 1;
static atomic_int g_sd_err;
static atomic_bool g_sd_mounted = true;
static atomic_bool g_sd_space_valid = false;
static atomic_uint g_sd_free_mb = 512;
static atomic_uint g_format_calls;
static atomic_int g_format_err;
static atomic_bool g_hold_listing;
static atomic_bool g_in_listing;
static atomic_uint g_book_forgets;
static char g_books_dir[288];
static char g_fonts_dir[288];
static char g_root_dir[288];

static void *pthread_entry(void *raw) {
    thread_req_t req = *(thread_req_t *)raw;
    free(raw);
    req.fn(req.arg);
    return NULL;
}

typedef int BaseType_t;
BaseType_t xTaskCreate(void (*fn)(void *), const char *name, unsigned stack, void *arg, unsigned prio, void *out) {
    (void)name; (void)stack; (void)prio; (void)out;
    thread_req_t *req = malloc(sizeof(*req));
    if (!req) return 0;
    req->fn = fn;
    req->arg = arg;
    pthread_t t;
    if (pthread_create(&t, NULL, pthread_entry, req) != 0) { free(req); return 0; }
    pthread_detach(t);
    atomic_fetch_add(&g_tasks_spawned, 1u);
    return pdPASS;
}
void vTaskDelay(unsigned ticks) { usleep((ticks ? ticks : 1u) * 500u); }
void vTaskDelete(void *t) { (void)t; }

/* Include real app_files.c with minimal platform stubs */
#include "read_pico_sd.h"
#include "app.h"
#include "book_progress.h"
#include "display.h"
#include "file_tree.h"
#include "ui_kit.h"
#include "ui_text_edit.h"
#include "ui_keyboard.h"

esp_err_t read_pico_sd_start_probe(void) { return atomic_load(&g_sd_err); }
esp_err_t read_pico_sd_get_info(read_pico_sd_info_t *info) {
    memset(info, 0, sizeof(*info));
    esp_err_t err = atomic_load(&g_sd_err);
    info->present = true;
    info->mounted = atomic_load(&g_sd_mounted);
    info->error = err;
    info->capacity_bytes = 32ull * 1024 * 1024 * 1024;
    if (atomic_load(&g_sd_space_valid)) {
        info->space_valid = true;
        info->space_error = ESP_OK;
        info->filesystem_bytes = 16ull * 1024 * 1024 * 1024;
        info->free_bytes = (uint64_t)atomic_load(&g_sd_free_mb) * 1024ull * 1024ull;
    } else {
        info->space_error = ESP_ERR_NOT_FINISHED;
    }
    return err;
}
esp_err_t read_pico_sd_refresh_space(void) { atomic_store(&g_sd_space_valid, true); return ESP_OK; }
esp_err_t read_pico_sd_start_space_refresh(void) { atomic_store(&g_sd_space_valid, true); return ESP_ERR_NOT_FINISHED; }
void read_pico_sd_cancel_space_refresh(void) { atomic_fetch_add(&g_space_cancels, 1u); }
uint32_t read_pico_sd_generation(void) { return atomic_load(&g_sd_gen); }
bool read_pico_sd_io_ready(void) { return atomic_load(&g_sd_mounted); }
bool read_pico_sd_begin_listing(void) {
    atomic_store(&g_in_listing, true);
    while (atomic_load(&g_hold_listing)) usleep(500);
    return atomic_load(&g_sd_mounted);
}
void read_pico_sd_end_listing(void) { atomic_store(&g_in_listing, false); }
esp_err_t read_pico_sd_format(void) {
    assert(!pthread_equal(pthread_self(), g_ui_thread));
    atomic_fetch_add(&g_format_calls, 1u);
    usleep(5000);
    esp_err_t err = atomic_load(&g_format_err);
    if (err == ESP_OK) {
        atomic_store(&g_sd_mounted, true);
        atomic_store(&g_sd_err, ESP_OK);
        atomic_fetch_add(&g_sd_gen, 1u);
    }
    return err;
}

const char *app_settings_books_dir(void) { return g_books_dir; }
const char *app_settings_fonts_dir(void) { return g_fonts_dir; }
const char *app_settings_system_font_path(void) { return ""; }
const char *app_settings_font_path(void) { return ""; }
const char *app_settings_wallpaper_path(void) { return ""; }
const char *app_settings_book_background_path(void) { return ""; }
bool app_settings_set_books_dir(const char *p) { (void)p; return true; }
bool app_settings_set_fonts_dir(const char *p) { (void)p; return true; }
void app_settings_set_system_font_path(const char *p) { (void)p; }
void app_settings_set_font_path(const char *p) { (void)p; }
void app_settings_set_wallpaper_path(const char *p) { (void)p; }
bool app_settings_set_book_background_path(const char *p) { (void)p; return true; }
void app_settings_set_lock_style(uint8_t s) { (void)s; }
bool app_settings_main_fast_refresh(void) { return false; }

bool book_cover_jobs_quiesce(unsigned ms) { (void)ms; return true; }
bool ui_avatar_quiesce(unsigned ms) { (void)ms; return true; }
void book_store_notify_changed(void) {}
void book_added_migrate(const char *a, const char *b) { (void)a; (void)b; }
void book_added_forget(const char *p) { (void)p; }
bool book_progress_load(const char *p, uint32_t s, book_progress_t *o) { (void)p; (void)s; (void)o; return false; }
esp_err_t book_progress_save(const char *p, const book_progress_t *o) { (void)p; (void)o; return ESP_OK; }
bool book_progress_last_path(char *o, size_t n) { (void)o; (void)n; return false; }
esp_err_t book_progress_forget(const char *p) { (void)p; assert(pthread_equal(pthread_self(), g_ui_thread)); atomic_fetch_add(&g_book_forgets, 1u); return ESP_OK; }
esp_err_t book_progress_set_last_path(const char *p) { (void)p; return ESP_OK; }
esp_err_t book_title_clear(const char *p) { (void)p; return ESP_OK; }
bool book_name_from_path(const char *p, char *t, size_t tn, char *a, size_t an) { (void)p; (void)t; (void)tn; (void)a; (void)an; return false; }
int ttf_font_scan(void) { return 0; }
int ttf_text_width_px(int px, const char *s) { (void)px; return (int)strlen(s) * 10; }
bool app_font_activate_system(void) { return true; }
esp_err_t app_font_select_system(const char *p) { (void)p; return ESP_OK; }
bool app_book_request_open(const char *p) { (void)p; return true; }
bool app_book_select_directory(const char *p) { (void)p; return true; }
bool app_image_request_open(const char *p) { (void)p; return true; }
void app_transfer_request_wifi_upload(void) {}
void app_transfer_request_hotspot_start(void) {}
void app_transfer_request_usb_start(void) {}
const app_desc_t app_book = { .title = "book" };
const app_desc_t app_image = { .title = "img" };
const app_desc_t app_transfer = { .title = "xfer" };
const app_desc_t app_cloud_sync = { .title = "cloud" };

/* Minimal UI stubs */
static EpdRect g_last_area_pushed;
static unsigned g_area_pushes;
void ui_clear_page(uint8_t *fb) { (void)fb; }
void ui_nav_status(uint8_t *fb) { (void)fb; }
void ui_nav_back(uint8_t *fb, int x, int y) { (void)fb; (void)x; (void)y; }
void ui_nav_draw(uint8_t *fb, int tab) { (void)fb; (void)tab; }
int ui_nav_hit(uint16_t x, uint16_t y) { (void)x; (void)y; return -1; }
void ui_nav_request(app_ctx_t *ctx, int tab) { (void)ctx; (void)tab; }
void ui_fill_rect_fast(EpdRect r, uint8_t c, uint8_t *fb) { (void)r; (void)c; (void)fb; }
void ui_fill_round_rect(uint8_t *fb, EpdRect r, int rad, uint8_t c) { (void)fb; (void)r; (void)rad; (void)c; }
void ui_draw_control_frame(uint8_t *fb, EpdRect r, int rad, uint8_t c) { (void)fb; (void)r; (void)rad; (void)c; }
void ui_draw_choice_round_rect(uint8_t *fb, EpdRect r, int rad, bool sel) { (void)fb; (void)r; (void)rad; (void)sel; }
void ui_draw_button(uint8_t *fb, EpdRect r, const char *l, bool p) { (void)fb; (void)r; (void)l; (void)p; }
void ui_draw_separator(uint8_t *fb, int y, int x, int w, uint8_t c) { (void)fb; (void)y; (void)x; (void)w; (void)c; }
void ui_hairline(uint8_t *fb, int y, int x, int w, uint8_t c) { (void)fb; (void)y; (void)x; (void)w; (void)c; }
void ui_draw_icon(uint8_t *fb, int x, int y, int px, ui_icon_t icon, uint8_t c) { (void)fb; (void)x; (void)y; (void)px; (void)icon; (void)c; }
void ui_text(uint8_t *fb, int x, int y, int px, const char *s, enum EpdFontFlags a, bool inv) { (void)fb; (void)x; (void)y; (void)px; (void)s; (void)a; (void)inv; }
void ui_text_vc(uint8_t *fb, int x, int y, int px, const char *s, enum EpdFontFlags a, bool inv) { (void)fb; (void)x; (void)y; (void)px; (void)s; (void)a; (void)inv; }
void ui_text_fixed_vc(uint8_t *fb, int x, int y, int px, const char *s, enum EpdFontFlags a, bool inv) { (void)fb; (void)x; (void)y; (void)px; (void)s; (void)a; (void)inv; }
void ui_text_box(uint8_t *fb, EpdRect r, int px, const char *s, enum EpdFontFlags a, bool inv) { (void)fb; (void)r; (void)px; (void)s; (void)a; (void)inv; }
int ui_text_effective_px(int px) { return px; }
void ui_pager_draw_at(uint8_t *fb, const char *l, int p, int n, bool b, int pr, int top) { (void)fb; (void)l; (void)p; (void)n; (void)b; (void)pr; (void)top; }
EpdRect ui_pager_area_at(int top) { return (EpdRect){36, top, 612, 50}; }
int ui_pager_hit_at(int x, int y, int top) { (void)x; (void)y; (void)top; return -1; }
int ui_pager_target(int act, int p, int n) { (void)act; (void)n; return p; }
void ui_text_edit_init(ui_text_edit_t *e, char *b, size_t n) { (void)e; (void)b; (void)n; }
void ui_text_input_draw(uint8_t *fb, const ui_text_edit_t *e, EpdRect r, int px, bool b, const char *ext) { (void)fb; (void)e; (void)r; (void)px; (void)b; (void)ext; }
bool ui_text_input_tap(ui_text_edit_t *e, EpdRect r, int px, bool b, const char *ext, int x, int y) { (void)e; (void)r; (void)px; (void)b; (void)ext; (void)x; (void)y; return false; }
void ui_keyboard_begin(ui_text_edit_t *e, bool n) { (void)e; (void)n; }
void ui_keyboard_end(void) {}
void ui_keyboard_draw(uint8_t *fb, int top) { (void)fb; (void)top; }
bool ui_keyboard_pending(void) { return false; }
bool ui_keyboard_press(int x, int y, int top, int64_t now) { (void)x; (void)y; (void)top; (void)now; return false; }
bool ui_keyboard_release(void) { return false; }
bool ui_keyboard_page(int d) { (void)d; return false; }
ui_keyboard_result_t ui_keyboard_tap(int x, int y, int top, int64_t now) { (void)x; (void)y; (void)top; (void)now; return UI_KEYBOARD_NONE; }
ui_keyboard_result_t ui_keyboard_hold_tick(bool h, int x, int y, int64_t now) { (void)h; (void)x; (void)y; (void)now; return UI_KEYBOARD_NONE; }
ui_keyboard_result_t ui_keyboard_idle_tick(bool t, int64_t now) { (void)t; (void)now; return UI_KEYBOARD_NONE; }
ui_keyboard_update_t ui_keyboard_update(uint8_t *fb, int top, EpdRect f, int px, bool b, const char *ext, bool field) { (void)fb; (void)top; (void)f; (void)px; (void)b; (void)ext; (void)field; return (ui_keyboard_update_t){0}; }
void epd_draw_circle(int x, int y, int r, uint8_t c, uint8_t *fb) { (void)x; (void)y; (void)r; (void)c; (void)fb; }
void epd_fill_circle(int x, int y, int r, uint8_t c, uint8_t *fb) { (void)x; (void)y; (void)r; (void)c; (void)fb; }
const EpdWaveform E0470_WAVEFORM = {0};
const EpdWaveform E0470_FOLLOW_WAVEFORM = {0};
void guard_draw_result(EpdiyHighlevelState *hl, enum EpdDrawError err) { (void)hl; (void)err; }
enum EpdDrawError update_display_area_diff_with(EpdiyHighlevelState *hl, const EpdWaveform *w, enum EpdDrawMode m, EpdRect a) {
    (void)hl; (void)w; (void)m;
    g_last_area_pushed = a;
    ++g_area_pushes;
    return EPD_DRAW_SUCCESS;
}
enum EpdDrawError update_display_area_full_with(EpdiyHighlevelState *hl, const EpdWaveform *w, enum EpdDrawMode m, EpdRect a) {
    return update_display_area_diff_with(hl, w, m, a);
}
bool ui_rect_hit(EpdRect r, uint16_t x, uint16_t y) { return (int)x >= r.x && (int)x < r.x + r.width && (int)y >= r.y && (int)y < r.y + r.height; }
const char *esp_err_to_name(esp_err_t e) { (void)e; return "ERR"; }
int64_t esp_timer_get_time(void) { return 0; }
FILE *sim_fopen(const char *p, const char *m) { return (fopen)(p, m); }
int sim_mkdir(const char *p, mode_t m) { return (mkdir)(p, m); }
DIR *sim_opendir(const char *p) { return (opendir)(p); }
int sim_rename(const char *a, const char *b) { return (rename)(a, b); }
int sim_stat(const char *p, struct stat *s) { return (stat)(p, s); }
int sim_unlink(const char *p) { return (unlink)(p); }

#include "main/apps/app_files.c"

static app_redraw_t spin_until_redraw(app_ctx_t *ctx, unsigned max_ms) {
    for (unsigned i = 0; i < max_ms; ++i) {
        ctx->now_ms += 10;
        app_redraw_t r = app_files.on_tick(ctx);
        if (r != APP_REDRAW_NONE) return r;
        usleep(1000);
    }
    return APP_REDRAW_NONE;
}

int main(int argc, char **argv) {
    assert(argc == 2);
    g_ui_thread = pthread_self();
    snprintf(g_root_dir, sizeof(g_root_dir), "%s", argv[1]);
    snprintf(g_books_dir, sizeof(g_books_dir), "%s/books", argv[1]);
    snprintf(g_fonts_dir, sizeof(g_fonts_dir), "%s/fonts", argv[1]);

    uint8_t fb[16] = {0};
    app_ctx_t ctx = { .fb = fb, .now_ms = 1000 };

    /* 1. Probing UX + non-blocking folder entry while probe is still in progress */
    atomic_store(&g_sd_err, ESP_ERR_NOT_FINISHED);
    atomic_store(&g_sd_mounted, false);
    app_files.on_enter(&ctx);
    assert(s_sd_probing && s_scan_pending && !strcmp(s_sd_notice, "正在读取存储卡…"));
    /* Tapping category 0 (books) while probing enters immediately instead of blocking */
    EpdRect cat0 = ui_files_category_rect(0);
    ui_gesture_event_t tap_cat = { .type = UI_GESTURE_TAP, .x0 = cat0.x + 10, .y0 = cat0.y + 10 };
    assert(app_files.on_gesture(&ctx, &tap_cat) == APP_REDRAW_PAGE);
    assert(s_folder == 0 && !strcmp(s_message, "正在读取存储卡…"));

    /* Probe finishes -> auto-launches directory worker and loads books */
    atomic_store(&g_sd_err, ESP_OK);
    atomic_store(&g_sd_mounted, true);
    assert(app_files.on_tick(&ctx) == APP_REDRAW_PAGE); /* probe completed -> dir_requested */
    assert(spin_until_redraw(&ctx, 1000) == APP_REDRAW_PAGE);
    assert(s_count == 2);

    /* 2. Return to hub -> background counts complete with PARTIAL redraw (APP_REDRAW_AREA) */
    files_return_to_hub();
    assert(s_folder == -1 && s_book_count_dirty);
    app_redraw_t r = spin_until_redraw(&ctx, 1000);
    assert(r == APP_REDRAW_AREA);
    assert(app_files.present(&ctx, r));
    assert(s_counts[0] == 2 && s_counts_valid);
    assert(g_last_area_pushed.y == ui_files_category_rect(0).y);

    /* Space update completes with PARTIAL redraw of ONLY storage card */
    ctx.now_ms += 1000;
    r = app_files.on_tick(&ctx);
    assert(r == APP_REDRAW_AREA);
    assert(app_files.present(&ctx, r));
    assert(g_last_area_pushed.y == storage_card_rect().y && g_last_area_pushed.height == storage_card_rect().height);

    /* 3. Exit & re-enter with unchanged SD generation -> ZERO rescan, ZERO redundant redraw */
    unsigned tasks_before = atomic_load(&g_tasks_spawned);
    app_files.on_exit(&ctx);
    app_files.on_enter(&ctx);
    assert(!s_scan_pending && !s_book_count_dirty && s_counts_valid);
    ctx.now_ms += 100;
    assert(app_files.on_tick(&ctx) == APP_REDRAW_NONE);
    assert(atomic_load(&g_tasks_spawned) == tasks_before);

    /* 4. Preemption: entering folder while count is running cancels count + space immediately */
    s_counts_valid = false;
    s_book_count_dirty = true;
    atomic_store(&g_hold_listing, true);
    assert(app_files.on_tick(&ctx) == APP_REDRAW_NONE);
    while (!atomic_load(&g_in_listing)) usleep(500);
    unsigned cancels_before = atomic_load(&g_space_cancels);
    s_folder = 0;
    scan_folder(0);
    assert(atomic_load(&s_book_count_cancel) && atomic_load(&g_space_cancels) == cancels_before + 1);
    atomic_store(&g_hold_listing, false);
    assert(spin_until_redraw(&ctx, 1000) == APP_REDRAW_PAGE && s_count == 2);

    /* 5. Background search runs off UI thread and delivers sorted results */
    snprintf(s_search_root, sizeof(s_search_root), "%s", g_books_dir);
    snprintf(s_file_query, sizeof(s_file_query), "alpha");
    file_search_start();
    assert(s_bg_search_requested);
    assert(spin_until_redraw(&ctx, 1000) == APP_REDRAW_PAGE);
    assert(s_count == 1 && strstr(s_files[0].path, "alpha.epub"));
    s_file_query[0] = 0;

    /* 6. Background copy + delete (UI-thread callback!) + background format */
    s_selected = s_files[0];
    assert(file_op_start_copy());
    assert(spin_until_redraw(&ctx, 1000) == APP_REDRAW_PAGE);
    assert(strstr(s_message, "已复制："));

    /* Delete the newly copied file in background, verify book_progress_forget ran on UI thread */
    snprintf(s_selected.path, sizeof(s_selected.path), "%s/alpha 副本.epub", g_books_dir);
    s_selected.is_dir = false;
    unsigned forgets_before = atomic_load(&g_book_forgets);
    assert(file_op_start_delete());
    assert(spin_until_redraw(&ctx, 1000) == APP_REDRAW_PAGE);
    assert(strstr(s_message, "文件已删除") && atomic_load(&g_book_forgets) > forgets_before);

    /* Background format executes on worker thread, updates storage card via partial redraw */
    s_folder = -1; s_view = FILE_VIEW_LIST;
    file_op_start_format();
    r = spin_until_redraw(&ctx, 1000);
    assert(r == APP_REDRAW_AREA && atomic_load(&g_format_calls) == 1 && s_scan_pending);

    app_files.on_exit(&ctx);
    usleep(10000);
    puts("PASS: probing UX, non-blocking folder entry, cache reuse, local partial redraws, preemption, bg search, bg copy/delete/format");
    return 0;
}
'''

with tempfile.TemporaryDirectory(prefix="file-async-") as d:
    work = Path(d)
    (work / "card/books").mkdir(parents=True)
    (work / "card/fonts").mkdir(parents=True)
    (work / "card/books/alpha.epub").write_bytes(b"hello epub alpha")
    (work / "card/books/beta.txt").write_bytes(b"hello txt beta")
    (work / "freertos").mkdir()
    (work / "freertos/FreeRTOS.h").write_text("#pragma once\n")
    (work / "freertos/task.h").write_text("#pragma once\n")
    (work / "ui_locale_format.h").write_text('#pragma once\nstatic inline const char *ui_tr(const char *s){return s;}\n')
    (work / "test.c").write_text(UNIT)
    sim = ROOT / "tools/simulator"
    incs = [
        work,
        sim / "shim",
        ROOT / "main",
        ROOT / "main/app",
        ROOT / "main/apps",
        ROOT / "main/ui",
        ROOT / "main/font",
        ROOT / "main/book",
        *list((ROOT / "components").glob("*/include")),
        ROOT / "components/epdiy/src",
    ]
    san = os.environ.get("HOST_TEST_SANITIZERS", "undefined")
    cmd = [
        "cc", "-std=gnu11", "-Wall", "-Wextra", "-Werror",
        "-Wno-unused-function", "-Wno-unused-parameter", "-Wno-sign-compare",
        f"-fsanitize={san}", "-pthread",
        "-include", str(sim / "shim/host.h"),
        "-I" + str(ROOT),
        *[x for p in incs for x in ("-I", str(p))],
        str(work / "test.c"),
        str(ROOT / "main/apps/file_tree.c"),
        str(ROOT / "main/apps/file_search.c"),
        str(ROOT / "components/read_pico_search/read_pico_search.c"),
        "-o", str(work / "test"),
    ]
    subprocess.run(cmd, check=True)
    subprocess.run([str(work / "test"), str(work / "card")], check=True, timeout=15)
