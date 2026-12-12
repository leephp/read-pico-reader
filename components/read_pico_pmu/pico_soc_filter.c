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

typedef struct {
    uint16_t mv;
    uint16_t permille;
} pico_ocv_point_t;

static const pico_ocv_point_t k_ocv_table[] = {
    {4190, 1000}, {4130, 960}, {4070, 910}, {4010, 850},
    {3950, 780},  {3890, 700}, {3840, 620}, {3795, 520},
    {3760, 420},  {3725, 320}, {3690, 220}, {3650, 140},
    {3580, 70},   {3480, 30},  {3350, 10},  {3150, 0},
};

uint16_t pico_ocv_to_permille(uint16_t mv) {
    const unsigned n = (unsigned)(sizeof(k_ocv_table) / sizeof(k_ocv_table[0]));
    if (mv >= k_ocv_table[0].mv) return 1000;
    if (mv <= k_ocv_table[n - 1].mv) return 0;
    for (unsigned i = 0; i + 1 < n; ++i) {
        if (mv >= k_ocv_table[i + 1].mv) {
            const uint32_t dv = k_ocv_table[i].mv - k_ocv_table[i + 1].mv;
            const uint32_t ds = k_ocv_table[i].permille - k_ocv_table[i + 1].permille;
            const uint32_t off = mv - k_ocv_table[i + 1].mv;
            return (uint16_t)(k_ocv_table[i + 1].permille + (off * ds + dv / 2) / dv);
        }
    }
    return 0;
}

uint16_t pico_permille_to_ocv(uint16_t permille) {
    const unsigned n = (unsigned)(sizeof(k_ocv_table) / sizeof(k_ocv_table[0]));
    if (permille >= k_ocv_table[0].permille) return k_ocv_table[0].mv;
    if (permille <= k_ocv_table[n - 1].permille) return k_ocv_table[n - 1].mv;
    for (unsigned i = 0; i + 1 < n; ++i) {
        if (permille >= k_ocv_table[i + 1].permille) {
            const uint32_t ds = k_ocv_table[i].permille - k_ocv_table[i + 1].permille;
            const uint32_t dv = k_ocv_table[i].mv - k_ocv_table[i + 1].mv;
            const uint32_t off = permille - k_ocv_table[i + 1].permille;
            return (uint16_t)(k_ocv_table[i + 1].mv + (off * dv + ds / 2) / ds);
        }
    }
    return k_ocv_table[n - 1].mv;
}

static bool mv_valid(uint16_t mv) {
    return mv >= 2700 && mv <= 4400;
}

static bool offset_valid(uint16_t offset_mv) {
    return offset_mv >= PICO_SOC_CHG_OFFSET_MIN_MV &&
           offset_mv <= PICO_SOC_CHG_OFFSET_MAX_MV;
}

static uint16_t active_chg_offset(uint16_t offset_mv) {
    return offset_valid(offset_mv) ? offset_mv : (uint16_t)PICO_SOC_CHG_OFFSET_DEFAULT_MV;
}

uint32_t pico_soc_cc_step_ms(uint16_t offset_mv) {
    const uint16_t eff = active_chg_offset(offset_mv);
    /* 2050 mAh Li-Po physical CC ceiling: ~1.5%/min (fast >=1.2A), ~1.1%/min (mid), ~0.8%/min (USB 0.5A). */
    if (eff >= 160U) return 4000U;
    if (eff >= 100U) return 5500U;
    return 7500U;
}

static uint32_t cv_step_ms_for(uint16_t soc) {
    if (soc < 850U) return 8000U;
    if (soc < 930U) return 12000U;
    if (soc < 970U) return 18000U;
    return 25000U;
}

uint16_t pico_soc_cv_advance(uint16_t start_permille, uint32_t elapsed_ms) {
    if (start_permille >= 990U || elapsed_ms == 0U) {
        return start_permille > 1000U ? 1000U : start_permille;
    }
    static const struct {
        uint16_t limit;
        uint32_t step_ms;
    } bands[] = {
        {850U, 8000U},
        {930U, 12000U},
        {970U, 18000U},
        {990U, 25000U},
    };
    uint16_t soc = start_permille;
    uint32_t rem_ms = elapsed_ms;
    for (unsigned i = 0; i < (unsigned)(sizeof(bands) / sizeof(bands[0])) && soc < 990U; ++i) {
        if (soc >= bands[i].limit) continue;
        const uint32_t span = (uint32_t)(bands[i].limit - soc);
        const uint32_t steps = rem_ms / bands[i].step_ms;
        if (steps == 0U) break;
        if (steps >= span) {
            soc = bands[i].limit;
            rem_ms -= span * bands[i].step_ms;
        } else {
            soc = (uint16_t)(soc + steps);
            break;
        }
    }
    return soc > 990U ? 990U : soc;
}

static uint16_t active_discharge_ocv_permille(uint16_t mv) {
    /* Compensate ESP32-S3 awake active IR drop (~50 mV) without touching low-voltage safety (<=3450 mV). */
    if (!mv_valid(mv)) return 0;
    if (mv <= 3450U) return pico_ocv_to_permille(mv);
    const uint16_t comp = (uint16_t)(mv + PICO_SOC_ACTIVE_LOAD_COMP_MV);
    return pico_ocv_to_permille(comp);
}

static uint16_t charging_voltage_permille(uint16_t mv, uint16_t offset_mv) {
    if (!mv_valid(mv)) return 0;
    const uint16_t offset = active_chg_offset(offset_mv);
    const uint16_t est_mv = mv > offset ? (uint16_t)(mv - offset) : mv;
    const uint16_t soc = pico_ocv_to_permille(est_mv);
    return soc > 950U ? 950U : soc;
}

static uint16_t push_mv_sample(pico_soc_filter_t *s, uint16_t mv, uint32_t now) {
    if (!mv_valid(mv)) {
        return s->mv_count > 0 ? median_u16(s->mv_samples, s->mv_count) : 0;
    }
    /* Deduplicate cached 30s CW32 ADC samples while accepting genuine voltage updates immediately. */
    const bool fresh = (s->mv_count == 0) || (mv != s->last_mv_val) ||
                       ((uint32_t)(now - s->last_mv_push_ms) >= 15000U);
    if (fresh) {
        s->mv_samples[s->mv_next] = mv;
        s->mv_next = (uint8_t)((s->mv_next + 1U) % 5U);
        if (s->mv_count < 5U) ++s->mv_count;
        s->last_mv_val = mv;
        s->last_mv_push_ms = now;
    }
    return median_u16(s->mv_samples, s->mv_count);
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
        s->last_mv_val = mv;
        s->last_mv_push_ms = now_ms;
    }
    if (!powered) {
        s->pre_charge_mv = mv_valid(mv) ? mv : pico_permille_to_ocv(shown);
        s->pre_charge_valid = true;
    }
}

void pico_soc_gauge_set_chg_offset(pico_soc_filter_t *s, uint16_t offset_mv) {
    if (!s || !offset_valid(offset_mv)) return;
    s->chg_offset_mv = offset_mv;
}

uint16_t pico_soc_gauge_get_chg_offset(const pico_soc_filter_t *s) {
    if (!s || !offset_valid(s->chg_offset_mv)) return 0;
    return s->chg_offset_mv;
}

bool pico_soc_gauge_take_sample_request(pico_soc_filter_t *s, uint32_t now_ms) {
    if (!s || !s->sample_pending) return false;
    if ((int32_t)(now_ms - s->sample_due_ms) < 0) return false;
    s->sample_pending = false;
    return true;
}

static void reset_mv_window(pico_soc_filter_t *s, uint16_t mv, uint32_t now) {
    s->mv_count = 0;
    s->mv_next = 0;
    s->last_mv_val = 0;
    s->last_mv_push_ms = now;
    if (mv_valid(mv)) {
        s->mv_samples[0] = mv;
        s->mv_count = 1;
        s->mv_next = 1;
        s->last_mv_val = mv;
        s->last_mv_push_ms = now;
    }
}

uint16_t pico_soc_gauge_update(pico_soc_filter_t *s, uint16_t raw, uint16_t mv,
                               bool powered, bool full, bool low, uint32_t now) {
    if (!s || raw > 1000) return raw;
    if (!s->valid) {
        uint32_t keep_load = s->load_mask;
        uint16_t keep_offset = s->chg_offset_mv;
        memset(s, 0, sizeof(*s));
        s->shown = raw;
        s->sampled_ms = now;
        s->changed_ms = now;
        s->powered = powered;
        s->valid = true;
        s->load_mask = keep_load;
        s->chg_offset_mv = keep_offset;
        reset_mv_window(s, mv, now);
        if (!powered) {
            s->pre_charge_mv = mv_valid(mv) ? mv : pico_permille_to_ocv(raw);
            s->pre_charge_valid = true;
        }
        return s->shown;
    }

    const uint32_t gap = (uint32_t)(now - s->sampled_ms);
    if (gap > 60000U) {
        /* Rebase smoothly after long light-sleep / poll gaps without losing load mask or calibration. */
        const bool was_powered = s->powered;
        s->sampled_ms = now;
        s->count = s->next = 0;
        s->budget_ms = 0;
        s->cv_accum_ms = 0;
        s->was_heavy = false;
        s->sample_pending = false;
        if (full && raw >= 995U) {
            s->shown = 1000U;
            s->powered = powered;
            reset_mv_window(s, mv, now);
            return 1000U;
        }
        if (powered) {
            const uint16_t eff_off = active_chg_offset(s->chg_offset_mv);
            const uint32_t step_ms = pico_soc_cc_step_ms(eff_off);
            const uint32_t max_gain = gap / step_ms;
            const uint16_t max_soc = (s->shown + max_gain > 990U) ? 990U : (uint16_t)(s->shown + max_gain);
            if (mv_valid(mv)) {
                uint16_t next_shown = s->shown;
                const uint16_t chg_target = charging_voltage_permille(mv, eff_off);
                if (chg_target > next_shown) {
                    next_shown = chg_target < max_soc ? chg_target : max_soc;
                }
                if (was_powered && mv >= 4100U && next_shown < 990U) {
                    const uint32_t cc_used_ms = (uint32_t)(next_shown - s->shown) * step_ms;
                    const uint32_t cv_ms = gap > cc_used_ms ? (gap - cc_used_ms) : 0U;
                    if (cv_ms > 0U) {
                        const uint16_t cv_soc = pico_soc_cv_advance(next_shown, cv_ms);
                        if (cv_soc > next_shown) next_shown = cv_soc;
                    }
                }
                s->shown = next_shown;
                s->chg_peak_mv = mv;
                s->chg_peak_ms = now;
            }
            reset_mv_window(s, mv, now);
            s->powered = true;
            if (!was_powered) {
                s->changed_ms = now;
                s->chg_offset_cal = false;
                s->pre_charge_valid = false;
            }
            return s->shown;
        }
        if (mv_valid(mv) && !low) {
            uint16_t ocv = active_discharge_ocv_permille(mv);
            if (ocv < s->shown || ocv > s->shown + 120U) s->shown = ocv;
            reset_mv_window(s, mv, now);
            s->pre_charge_mv = mv;
            s->pre_charge_valid = true;
        } else {
            s->shown = raw;
            reset_mv_window(s, 0, now);
            s->pre_charge_valid = false;
        }
        s->powered = false;
        s->changed_ms = now;
        return s->shown;
    }

    if (s->powered != powered) {
        s->powered = powered;
        s->changed_ms = now;
        s->count = s->next = 0;
        s->budget_ms = 0;
        s->cv_accum_ms = 0;
        s->chg_peak_mv = 0;
        s->chg_peak_ms = now;
        reset_mv_window(s, 0, now);
        if (powered) {
            /* Request fresh ADC sample ~4s after plug-in once LY4566-420 charge current stabilizes. */
            s->sample_pending = true;
            s->sample_due_ms = now + 4000U;
            /* Only calibrate CC polarization when plugging in below CV (<80% & <3980 mV). */
            if (s->pre_charge_valid && s->shown < 800U && s->pre_charge_mv < 3980U) {
                s->chg_offset_cal = false;
            } else {
                s->chg_offset_cal = true;
            }
        } else {
            /* Unplugged: invalidate rested baseline until 30s relaxation completes; sample at 25s. */
            s->pre_charge_valid = false;
            s->sample_pending = true;
            s->sample_due_ms = now + 25000U;
        }
    }

    /* Full charge only via PMU confirmation; low battery bypasses smoothing immediately. */
    if (full && raw >= 995U) {
        s->shown = 1000U;
        s->sampled_ms = now;
        s->count = s->next = 0;
        s->budget_ms = 0;
        s->cv_accum_ms = 0;
        reset_mv_window(s, mv, now);
        return 1000U;
    }
    if (!powered && (low || raw <= 150U || (mv_valid(mv) && mv <= 3450U))) {
        uint16_t safe = raw;
        if (mv_valid(mv)) {
            uint16_t ocv = pico_ocv_to_permille(mv);
            if (ocv < safe) safe = ocv;
        }
        s->shown = safe;
        s->sampled_ms = now;
        s->count = s->next = 0;
        s->budget_ms = 0;
        reset_mv_window(s, mv, now);
        return safe;
    }

    const uint32_t elapsed = (uint32_t)(now - s->sampled_ms);
    if (elapsed < 1000U) return s->shown;
    s->sampled_ms = now;

    s->samples[s->next] = raw;
    s->next = (uint8_t)((s->next + 1U) % 5U);
    if (s->count < 5U) ++s->count;
    const uint16_t raw_med = median_u16(s->samples, s->count);

    if (powered) {
        s->was_heavy = false;
        /* Dynamically measure real plug-in polarization V_post - V_pre once a fresh post-plug voltage arrives. */
        if (!s->chg_offset_cal && s->pre_charge_valid && mv_valid(mv)) {
            const uint32_t since_plug = (uint32_t)(now - s->changed_ms);
            const bool jumped = (since_plug >= 3000U && mv > (uint16_t)(s->pre_charge_mv + 20U));
            const bool timed_out = (since_plug >= 35000U);
            if (jumped || timed_out) {
                uint16_t v_ref = s->pre_charge_mv > 3450U
                    ? (uint16_t)(s->pre_charge_mv + PICO_SOC_ACTIVE_LOAD_COMP_MV)
                    : s->pre_charge_mv;
                const uint16_t expected_ocv = pico_permille_to_ocv(s->shown);
                if (expected_ocv > 100U && v_ref < (uint16_t)(expected_ocv - 100U)) {
                    v_ref = expected_ocv;
                }
                uint16_t delta = mv > v_ref ? (uint16_t)(mv - v_ref) : 0U;
                if (delta < PICO_SOC_CHG_OFFSET_MIN_MV) delta = PICO_SOC_CHG_OFFSET_MIN_MV;
                if (delta > PICO_SOC_CHG_OFFSET_MAX_MV) delta = PICO_SOC_CHG_OFFSET_MAX_MV;
                s->chg_offset_mv = delta;
                s->chg_offset_cal = true;
                s->chg_peak_mv = mv;
                s->chg_peak_ms = now;
                reset_mv_window(s, mv, now);
            }
        }
        const uint16_t mv_med = push_mv_sample(s, mv, now);
        if (mv_med != 0) {
            if (s->chg_peak_mv == 0 || mv_med > (uint16_t)(s->chg_peak_mv + 8U)) {
                s->chg_peak_mv = mv_med;
                s->chg_peak_ms = now;
            }
        }

        /* Track small genuine PMU raw SOC increments; reject huge unverified CW32 rebase jumps. */
        if (raw > s->shown && (uint16_t)(raw - s->shown) <= 40U) {
            uint16_t next_soc = s->count >= 3U ? raw_med : raw;
            if (next_soc > s->shown) {
                s->shown = (!full && next_soc > 990U && raw < 995U) ? 990U : next_soc;
            }
            s->budget_ms = 0;
            return s->shown;
        }

        /* Real Pico hardware freezes PMU raw SOC during charging: estimate progress via calibrated mv + physical rate cap. */
        const bool cal_ready = !s->pre_charge_valid || s->chg_offset_cal;
        if (mv_med != 0 && cal_ready && (uint32_t)(now - s->changed_ms) >= 5000U) {
            const uint16_t eff_off = active_chg_offset(s->chg_offset_mv);
            const uint32_t cc_step_ms = pico_soc_cc_step_ms(eff_off);
            const uint32_t dt_step = elapsed > 10000U ? 10000U : elapsed;
            const uint16_t chg_target = charging_voltage_permille(mv_med, eff_off);
            const bool cv_plateau = (mv_med >= 4160U) ||
                                    (mv_med >= 4090U && s->chg_peak_mv != 0 &&
                                     (uint32_t)(now - s->chg_peak_ms) >= 120000U);
            if (chg_target > s->shown && s->shown < 990U) {
                const uint16_t cap = chg_target > 990U ? 990U : chg_target;
                s->budget_ms += dt_step;
                const uint16_t step = (uint16_t)(s->budget_ms / cc_step_ms);
                s->budget_ms %= cc_step_ms;
                if (step > 0U) {
                    const uint16_t diff = (uint16_t)(cap - s->shown);
                    s->shown = (uint16_t)(s->shown + (diff < step ? diff : step));
                }
                s->cv_accum_ms = 0;
            } else if (cv_plateau && s->shown < 990U) {
                /* CV taper: current decays exponentially on the voltage plateau; advance smoothly up to 99%. */
                s->cv_accum_ms += dt_step;
                while (s->shown < 990U) {
                    const uint32_t cv_step = cv_step_ms_for(s->shown);
                    if (s->cv_accum_ms < cv_step) break;
                    s->cv_accum_ms -= cv_step;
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
    if (s->load_mask != 0U) {
        s->was_heavy = true;
        s->load_clear_ms = now;
        s->budget_ms = 0;
        reset_mv_window(s, 0, now);
        return s->shown;
    }
    if (s->was_heavy) {
        if ((uint32_t)(now - s->load_clear_ms) < 20000U) {
            s->budget_ms = 0;
            reset_mv_window(s, 0, now);
            return s->shown;
        }
        s->was_heavy = false;
    }

    /* Hold through post-unplug relaxation window; skip early unrelaxed voltages (<20s). */
    const uint32_t since_unplug = (uint32_t)(now - s->changed_ms);
    if (since_unplug < 20000U) {
        s->budget_ms = 0;
        return s->shown;
    }
    const uint16_t mv_med = push_mv_sample(s, mv, now);
    if (since_unplug < 30000U) {
        s->budget_ms = 0;
        return s->shown;
    }
    if (mv_med != 0) {
        s->pre_charge_mv = mv_med;
        s->pre_charge_valid = true;
    }
    if (mv_med != 0 && s->mv_count < 2U) {
        s->budget_ms = 0;
        return s->shown;
    }
    if (mv_med == 0 && s->count < 3U) {
        s->budget_ms = 0;
        return s->shown;
    }

    const uint16_t target = mv_med != 0 ? active_discharge_ocv_permille(mv_med) : raw_med;
    if (target > s->shown) {
        /* Stay monotonically non-increasing while unplugged unless there is a large genuine recovery
         * (e.g., recovering from an unseeded pre-boot heavy load or warming up from cold). */
        if (target - s->shown > 120U) {
            s->budget_ms += elapsed > 2000U ? 2000U : elapsed;
            uint16_t step = (uint16_t)(s->budget_ms / 2000U);
            s->budget_ms %= 2000U;
            if (step > 0U) {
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

    /* Physically bounded discharge rate: 1‰/20s (~0.3%/min) in normal range, 1‰/10s if >10% above target,
     * 1‰/4s below 20%; real low voltage (<=3450 mV) bypasses immediately above. */
    const uint16_t delta_down = (uint16_t)(s->shown - target);
    const uint32_t per_permille_ms = (s->shown < 200U) ? 4000U
                                   : (delta_down >= 100U ? 10000U : 20000U);
    s->budget_ms += elapsed > 10000U ? 10000U : elapsed;
    uint16_t step = (uint16_t)(s->budget_ms / per_permille_ms);
    s->budget_ms %= per_permille_ms;
    if (step > 0U) {
        s->shown = (uint16_t)(s->shown - (delta_down < step ? delta_down : step));
    }
    return s->shown;
}
