/* SPDX-License-Identifier: LicenseRef-Kiikoread-Personal-Study-1.0
 * 中文：主机侧电量跨深睡持久化与开机空载 OCV 衔接实现。
 * English: Host-side battery SOC persistence across deep sleep and boot OCV seeding.
 */
#include "battery_gauge.h"
#include "pico_soc_filter.h"
#include <string.h>

static bool record_valid(const battery_gauge_record_t *rec) {
    return rec && rec->magic == BATTERY_GAUGE_MAGIC &&
           rec->version == BATTERY_GAUGE_VERSION &&
           rec->soc_permille <= 1000;
}

static bool mv_valid(uint16_t mv) {
    return mv >= 2700 && mv <= 4400;
}

uint16_t battery_gauge_compute_boot_seed(const battery_gauge_record_t *rec,
                                         uint16_t boot_mv, uint16_t raw_soc,
                                         bool powered, bool full, bool low,
                                         uint64_t now_utc) {
    const uint16_t clamped_raw = raw_soc <= 1000 ? raw_soc : 0;
    if (full && clamped_raw >= 995) return 1000;

    if (!powered && (low || clamped_raw <= 150 || (mv_valid(boot_mv) && boot_mv <= 3450))) {
        uint16_t safe = clamped_raw;
        if (mv_valid(boot_mv)) {
            uint16_t ocv = pico_ocv_to_permille(boot_mv);
            if (ocv < safe) safe = ocv;
        }
        return safe;
    }

    const bool has_rec = record_valid(rec);
    if (!mv_valid(boot_mv)) {
        return has_rec ? rec->soc_permille : clamped_raw;
    }

    if (powered) {
        uint16_t est_mv = boot_mv > 110 ? (uint16_t)(boot_mv - 110) : boot_mv;
        uint16_t chg_ocv = pico_ocv_to_permille(est_mv);
        if (chg_ocv > 960) chg_ocv = 960;
        uint16_t seed = chg_ocv > clamped_raw ? chg_ocv : clamped_raw;
        if (has_rec && rec->soc_permille > seed) seed = rec->soc_permille;
        if (!full && seed > 990 && clamped_raw < 995) seed = 990;
        return seed;
    }

    const uint16_t boot_ocv = pico_ocv_to_permille(boot_mv);
    if (!has_rec) return boot_ocv;

    uint64_t dt = 0;
    if (now_utc >= 1704067200ULL && rec->saved_utc >= 1704067200ULL && now_utc >= rec->saved_utc) {
        dt = now_utc - rec->saved_utc;
    }

    if (rec->was_powered) {
        if (boot_ocv >= rec->soc_permille) return boot_ocv;
        if (dt > 0 && dt < 3600 && (uint16_t)(rec->soc_permille - boot_ocv) <= 80) {
            return (uint16_t)((rec->soc_permille * 2U + boot_ocv + 1U) / 3U);
        }
        return boot_ocv;
    }

    /* Unplugged before and after sleep: accept genuine off-charge gain (>40‰),
     * ignore small OCV rebound (<=40‰), and blend short-sleep minor drops. */
    if (boot_ocv > (uint16_t)(rec->soc_permille + 40U)) return boot_ocv;
    if (boot_ocv >= rec->soc_permille) return rec->soc_permille;
    if (dt > 0 && dt < 3600 && (uint16_t)(rec->soc_permille - boot_ocv) <= 80) {
        return (uint16_t)((rec->soc_permille * 2U + boot_ocv + 1U) / 3U);
    }
    return boot_ocv;
}

#ifdef ESP_PLATFORM
#include <time.h>
#include "esp_log.h"
#include "nvs.h"
#include "read_pico_pmu.h"
#include "read_pico_pmu_protocol.h"

static const char *TAG = "batt";
static battery_gauge_record_t s_saved;
static bool s_has_saved;

static void load_record(void) {
    memset(&s_saved, 0, sizeof(s_saved));
    s_has_saved = false;
    nvs_handle_t h;
    if (nvs_open("kiiko_batt", NVS_READONLY, &h) != ESP_OK) return;
    size_t len = sizeof(s_saved);
    battery_gauge_record_t tmp = {0};
    if (nvs_get_blob(h, "state", &tmp, &len) == ESP_OK && len == sizeof(tmp) && record_valid(&tmp)) {
        s_saved = tmp;
        s_has_saved = true;
    }
    nvs_close(h);
}

void app_battery_gauge_restore(void) {
    load_record();
    const pmu_snapshot_t *p = read_pico_pmu_get();
    if (!p || !p->present) return;
    const bool use_quick = p->quick_ok;
    const bool valid = use_quick ? (p->qb_flags & 3) == 3 :
        (p->status_ok && (p->flags & PMU_STATUS_BATTERY_VALID));
    if (!valid) return;

    const uint16_t raw = use_quick ? p->qb_soc : p->soc_permille;
    const uint16_t mv = use_quick ? p->qb_mv : p->battery_mv;
    const uint8_t charge = use_quick ? p->qb_charge : p->charge_state;
    const bool charging = use_quick ? (p->qb_flags & 4) != 0 :
        (p->flags & PMU_STATUS_CHARGING_ACTIVE) != 0;
    const bool full = charge == PMU_CHARGE_FULL_INFERRED;
    const bool powered = charging || full;
    const bool low = p->status_ok &&
        (p->flags & (PMU_STATUS_BATTERY_LOW | PMU_STATUS_BATTERY_CRITICAL)) != 0;

    time_t now = time(NULL);
    uint64_t utc = (now >= 1704067200 && now <= 4102444799LL) ? (uint64_t)now : 0;
    const uint16_t seed = battery_gauge_compute_boot_seed(
        s_has_saved ? &s_saved : NULL, mv, raw, powered, full, low, utc);
    read_pico_pmu_seed_soc(seed, mv, powered);
    ESP_LOGI(TAG, "boot gauge seeded: mv=%u raw=%u -> seed=%u (saved=%u powered=%d)",
             (unsigned)mv, (unsigned)raw, (unsigned)seed,
             s_has_saved ? (unsigned)s_saved.soc_permille : 0U, powered ? 1 : 0);
}

void app_battery_gauge_save(void) {
    const pmu_snapshot_t *p = read_pico_pmu_get();
    if (!p || !p->present) return;
    const bool use_quick = p->quick_ok;
    const bool valid = use_quick ? (p->qb_flags & 3) == 3 :
        (p->status_ok && (p->flags & PMU_STATUS_BATTERY_VALID));
    if (!valid) return;

    uint16_t soc = use_quick ? p->qb_soc : p->soc_permille;
    if (p->display_soc_valid && p->display_soc_permille <= 1000) soc = p->display_soc_permille;
    if (soc > 1000) return;
    const uint16_t mv = use_quick ? p->qb_mv : p->battery_mv;
    const uint8_t charge = use_quick ? p->qb_charge : p->charge_state;
    const bool charging = use_quick ? (p->qb_flags & 4) != 0 :
        (p->flags & PMU_STATUS_CHARGING_ACTIVE) != 0;
    const uint8_t powered = (charging || charge == PMU_CHARGE_FULL_INFERRED) ? 1 : 0;

    if (s_has_saved && s_saved.was_powered == powered) {
        uint16_t diff = soc >= s_saved.soc_permille ?
            (uint16_t)(soc - s_saved.soc_permille) : (uint16_t)(s_saved.soc_permille - soc);
        if (diff < 5) return;
    }

    time_t now = time(NULL);
    battery_gauge_record_t rec = {
        .magic = BATTERY_GAUGE_MAGIC,
        .version = BATTERY_GAUGE_VERSION,
        .soc_permille = soc,
        .mv = mv,
        .was_powered = powered,
        .reserved = 0,
        .saved_utc = (now >= 1704067200 && now <= 4102444799LL) ? (uint64_t)now : 0,
    };
    nvs_handle_t h;
    if (nvs_open("kiiko_batt", NVS_READWRITE, &h) != ESP_OK) return;
    if (nvs_set_blob(h, "state", &rec, sizeof(rec)) == ESP_OK && nvs_commit(h) == ESP_OK) {
        s_saved = rec;
        s_has_saved = true;
    }
    nvs_close(h);
}
#endif
