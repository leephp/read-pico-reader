/* SPDX-License-Identifier: LicenseRef-Kiikoread-Personal-Study-1.0
 * 中文：五样本中位数与有界高段下降，并扩展负载感知 OCV 曲线、充电电压估算与全段平滑；
 *      不改 PMU 硬件低压/强制关机保护阈值。
 * English: Five-sample median and bounded upper-range descent, extended with load-aware
 * OCV mapping, charging progress estimation and full-range smoothing without altering
 * PMU hardware low-voltage safety limits.
 */
#include "pico_soc_filter.h"
#include <string.h>

static uint16_t median_u16(const uint16_t *arr, uint8_t count) {
    uint16_t sorted[5];
    memcpy(sorted, arr, count * sizeof(*sorted));
    for (unsigned i = 1; i < count; ++i) {
        uint16_t v = sorted[i];
        unsigned j = i;
        while (j && sorted[j - 1] > v) {
            sorted[j] = sorted[j - 1];
            --j;
        }
        sorted[j] = v;
    }
    return sorted[count / 2];
}

uint16_t pico_ocv_to_permille(uint16_t mv) {
    static const struct {
        uint16_t mv;
        uint16_t permille;
    } table[] = {
        {4190, 1000}, {4130, 960}, {4070, 910}, {4010, 850},
        {3950, 780},  {3890, 700}, {3840, 620}, {3795, 520},
        {3760, 420},  {3725, 320}, {3690, 220}, {3650, 140},
        {3580, 70},   {3480, 30},  {3350, 10},  {3150, 0},
    };
    const unsigned n = (unsigned)(sizeof(table) / sizeof(table[0]));
    if (mv >= table[0].mv) return 1000;
    if (mv <= table[n - 1].mv) return 0;
    for (unsigned i = 0; i + 1 < n; ++i) {
        if (mv >= table[i + 1].mv) {
            const uint32_t dv = table[i].mv - table[i + 1].mv;
            const uint32_t ds = table[i].permille - table[i + 1].permille;
            const uint32_t off = mv - table[i + 1].mv;
            return (uint16_t)(table[i + 1].permille + (off * ds + dv / 2) / dv);
        }
    }
    return 0;
}

static bool mv_valid(uint16_t mv) {
    return mv >= 2700 && mv <= 4400;
}

static uint16_t charging_voltage_permille(uint16_t mv) {
    if (!mv_valid(mv)) return 0;
    /* Deduct CC/CV charging polarization offset: ~110 mV below 4140 mV,
     * tapering smoothly to ~50 mV near 4200 mV as current tapers in CV. */
    uint16_t offset = 110;
    if (mv >= 4200) {
        offset = 50;
    } else if (mv > 4140) {
        offset = (uint16_t)(110U - ((uint32_t)(mv - 4140U) * 60U) / 60U);
    }
    uint16_t est_mv = mv > offset ? (uint16_t)(mv - offset) : mv;
    uint16_t soc = pico_ocv_to_permille(est_mv);
    return soc > 960 ? 960 : soc;
}

uint16_t pico_soc_filter_update(pico_soc_filter_t *s, uint16_t raw, uint16_t mv,
                                bool powered, bool full, bool low, uint32_t now) {
    if (!s || raw > 1000) return raw;
    if (!s->valid || (uint32_t)(now - s->sampled_ms) > 60000) {
        *s = (pico_soc_filter_t){.shown = raw, .sampled_ms = now, .changed_ms = now,
                                 .powered = powered, .valid = true};
    }
    if (s->powered != powered) {
        s->powered = powered;
        s->changed_ms = now;
        s->count = s->next = 0;
        s->budget_ms = 0;
    }
    // 低电或电压异常不延迟；真正充满只认PMU状态，不由高电压猜测。
    // Never delay low/abnormal-voltage samples; full charge requires PMU confirmation, not voltage inference.
    if (low || raw <= 200 || (mv && mv <= 3500) || (full && raw >= 995)) {
        s->shown = raw;
        s->sampled_ms = now;
        s->count = s->next = 0;
        s->budget_ms = 0;
        return raw;
    }
    uint32_t elapsed = now - s->sampled_ms;
    if (elapsed < 1000) return s->shown;
    s->sampled_ms = now;
    s->samples[s->next] = raw;
    s->next = (uint8_t)((s->next + 1) % 5);
    if (s->count < 5) ++s->count;
    uint16_t target = median_u16(s->samples, s->count);
    if (!powered && s->shown >= 850 && raw >= 800 && mv >= 3900 && target > s->shown) {
        s->budget_ms = 0;
        return s->shown;
    }
    bool upper = s->shown >= 850 && raw >= 800 && target >= 800 && s->shown >= target &&
                 s->shown - raw <= 150 && s->shown - target <= 150 && mv >= 3900;
    if (!upper) {
        s->shown = raw;
        s->budget_ms = 0;
        return raw;
    }
    if ((uint32_t)(now - s->changed_ms) < 30000 || s->count < 3) {
        s->budget_ms = 0;
        return s->shown;
    }
    if (target == s->shown) {
        s->budget_ms = 0;
        return s->shown;
    }
    // 只按实际采样间隔积累，不按轮询次数，也不补发深睡/长断线期间的下降。
    // Accumulate by sample time rather than polling count; never replay descent debt after sleep/outage.
    s->budget_ms += elapsed > 2000 ? 2000 : elapsed;
    uint16_t step = (uint16_t)(s->budget_ms / 1000);
    s->budget_ms %= 1000;
    s->shown -= s->shown - target < step ? s->shown - target : step;
    return s->shown;
}

void pico_soc_gauge_seed(pico_soc_filter_t *s, uint16_t shown, uint16_t mv,
                         bool powered, uint32_t now_ms) {
    if (!s || shown > 1000) return;
    uint32_t keep_load = s->load_mask;
    memset(s, 0, sizeof(*s));
    s->shown = shown;
    s->sampled_ms = now_ms;
    s->changed_ms = now_ms;
    s->powered = powered;
    s->valid = true;
    s->seeded = true;
    s->load_mask = keep_load;
    if (mv_valid(mv)) {
        s->mv_samples[0] = mv;
        s->mv_count = 1;
        s->mv_next = 1;
    }
}

uint16_t pico_soc_gauge_update(pico_soc_filter_t *s, uint16_t raw, uint16_t mv,
                               bool powered, bool full, bool low, uint32_t now) {
    if (!s || raw > 1000) return raw;
    if (!s->valid) {
        uint32_t keep_load = s->load_mask;
        memset(s, 0, sizeof(*s));
        s->shown = raw;
        s->sampled_ms = now;
        s->changed_ms = now;
        s->powered = powered;
        s->valid = true;
        s->load_mask = keep_load;
        if (mv_valid(mv)) {
            s->mv_samples[0] = mv;
            s->mv_count = 1;
            s->mv_next = 1;
        }
        return s->shown;
    }

    const uint32_t gap = (uint32_t)(now - s->sampled_ms);
    if (gap > 60000) {
        /* Rebase smoothly after long light-sleep / poll gaps without losing load mask. */
        s->sampled_ms = now;
        s->count = s->next = 0;
        s->mv_count = s->mv_next = 0;
        s->budget_ms = 0;
        s->cv_accum_ms = 0;
        s->was_heavy = false;
        if (full && raw >= 995) {
            s->shown = 1000;
            s->powered = powered;
            return 1000;
        }
        if (mv_valid(mv) && !powered && !low) {
            uint16_t ocv = pico_ocv_to_permille(mv);
            if (ocv < s->shown || ocv > s->shown + 120) s->shown = ocv;
            s->mv_samples[0] = mv;
            s->mv_count = 1;
            s->mv_next = 1;
        } else if (!powered) {
            s->shown = raw;
        }
        s->powered = powered;
        s->changed_ms = now;
        return s->shown;
    }

    if (s->powered != powered) {
        s->powered = powered;
        s->changed_ms = now;
        s->count = s->next = 0;
        s->mv_count = s->mv_next = 0;
        s->budget_ms = 0;
        s->cv_accum_ms = 0;
    }

    /* Full charge only via PMU confirmation; low battery bypasses smoothing immediately. */
    if (full && raw >= 995) {
        s->shown = 1000;
        s->sampled_ms = now;
        s->count = s->next = 0;
        s->mv_count = s->mv_next = 0;
        s->budget_ms = 0;
        s->cv_accum_ms = 0;
        return 1000;
    }
    if (!powered && (low || raw <= 150 || (mv_valid(mv) && mv <= 3450))) {
        uint16_t safe = raw;
        if (mv_valid(mv)) {
            uint16_t ocv = pico_ocv_to_permille(mv);
            if (ocv < safe) safe = ocv;
        }
        s->shown = safe;
        s->sampled_ms = now;
        s->count = s->next = 0;
        s->mv_count = s->mv_next = 0;
        s->budget_ms = 0;
        return safe;
    }

    const uint32_t elapsed = (uint32_t)(now - s->sampled_ms);
    if (elapsed < 1000) return s->shown;
    s->sampled_ms = now;

    s->samples[s->next] = raw;
    s->next = (uint8_t)((s->next + 1) % 5);
    if (s->count < 5) ++s->count;
    const uint16_t raw_med = median_u16(s->samples, s->count);

    uint16_t mv_med = 0;
    if (mv_valid(mv)) {
        s->mv_samples[s->mv_next] = mv;
        s->mv_next = (uint8_t)((s->mv_next + 1) % 5);
        if (s->mv_count < 5) ++s->mv_count;
        mv_med = median_u16(s->mv_samples, s->mv_count);
    }

    if (powered) {
        s->was_heavy = false;
        /* If PMU raw SOC itself advances upward, track immediately without stalling. */
        if (raw > s->shown) {
            uint16_t next_soc = s->count >= 3 ? raw_med : raw;
            if (next_soc > s->shown) {
                s->shown = (!full && next_soc > 990 && raw < 995) ? 990 : next_soc;
            }
            s->budget_ms = 0;
            return s->shown;
        }
        /* Real Pico hardware freezes PMU raw SOC during charging: estimate progress from live mv. */
        if (mv_med != 0 && (uint32_t)(now - s->changed_ms) >= 5000 && s->mv_count >= 3) {
            uint16_t chg_target = charging_voltage_permille(mv_med);
            if (chg_target > s->shown && s->shown < 990) {
                uint16_t cap = chg_target > 990 ? 990 : chg_target;
                s->budget_ms += elapsed > 2000 ? 2000 : elapsed;
                uint16_t step = (uint16_t)(s->budget_ms / 1000);
                s->budget_ms %= 1000;
                if (step > 0) {
                    uint16_t diff = (uint16_t)(cap - s->shown);
                    s->shown = (uint16_t)(s->shown + (diff < step ? diff : step));
                }
                s->cv_accum_ms = 0;
            } else if (mv_med >= 4150 && s->shown < 990) {
                /* CV taper: voltage stays ~4.15-4.20V while current tapers; creep +1‰ / 20s up to 99%. */
                s->cv_accum_ms += elapsed > 5000 ? 5000 : elapsed;
                while (s->cv_accum_ms >= 20000 && s->shown < 990) {
                    s->cv_accum_ms -= 20000;
                    ++s->shown;
                }
                s->budget_ms = 0;
            } else {
                s->budget_ms = 0;
            }
        }
        return s->shown;
    }

    /* Discharging: reject Wi-Fi/BLE IR voltage sag and allow a 20s post-load voltage recovery window. */
    if (s->load_mask != 0) {
        s->was_heavy = true;
        s->load_clear_ms = now;
        s->budget_ms = 0;
        s->mv_count = s->mv_next = 0;
        return s->shown;
    }
    if (s->was_heavy) {
        if ((uint32_t)(now - s->load_clear_ms) < 20000) {
            s->budget_ms = 0;
            s->mv_count = s->mv_next = 0;
            return s->shown;
        }
        s->was_heavy = false;
    }

    /* Hold through post-unplug relaxation window and require >= 3 rested samples. */
    if ((uint32_t)(now - s->changed_ms) < 30000) {
        s->budget_ms = 0;
        return s->shown;
    }
    if (mv_med != 0 && s->mv_count < 3) {
        s->budget_ms = 0;
        return s->shown;
    }
    if (mv_med == 0 && s->count < 3) {
        s->budget_ms = 0;
        return s->shown;
    }

    const uint16_t target = mv_med != 0 ? pico_ocv_to_permille(mv_med) : raw_med;
    if (target > s->shown) {
        /* Stay monotonically non-increasing while unplugged unless there is a large genuine recovery
         * (e.g., recovering from an unseeded pre-boot heavy load or warming up from cold). */
        if (target - s->shown > 120) {
            s->budget_ms += elapsed > 2000 ? 2000 : elapsed;
            uint16_t step = (uint16_t)(s->budget_ms / 2000);
            s->budget_ms %= 2000;
            if (step > 0) {
                uint16_t diff = (uint16_t)(target - s->shown);
                s->shown = (uint16_t)(s->shown + (diff < step ? diff : step));
            }
        } else {
            s->budget_ms = 0;
        }
        return s->shown;
    }
    if (target == s->shown) {
        s->budget_ms = 0;
        return s->shown;
    }

    /* Bounded smooth descent across the full range: 1‰/s at >=85% or <20%, 1‰/3s in flat mid-range. */
    const uint32_t per_permille_ms = (s->shown >= 850 || s->shown < 200) ? 1000U : 3000U;
    s->budget_ms += elapsed > 2000 ? 2000 : elapsed;
    uint16_t step = (uint16_t)(s->budget_ms / per_permille_ms);
    s->budget_ms %= per_permille_ms;
    if (step > 0) {
        uint16_t diff = (uint16_t)(s->shown - target);
        s->shown = (uint16_t)(s->shown - (diff < step ? diff : step));
    }
    return s->shown;
}
