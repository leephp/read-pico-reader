/* SPDX-License-Identifier: LicenseRef-Kiikoread-Personal-Study-1.0
 * 中文：Pico 主机侧电量估算与高段稳定器；保留 PMU 原始字段与硬件低压保护，
 *      新增负载感知 OCV 曲线、充电电压进度估算与深睡衔接种子。
 * English: Pico host-side SOC estimator and upper-SOC stabilizer; retains raw PMU
 * fields and hardware low-voltage safety while adding load-aware OCV mapping,
 * charging voltage estimation, and deep-sleep seed continuity.
 */
#pragma once
#include <stdbool.h>
#include <stdint.h>

#define PICO_SOC_LOAD_WIFI (1U << 0)
#define PICO_SOC_LOAD_BLE  (1U << 1)

#define PICO_SOC_CHG_OFFSET_DEFAULT_MV 180U
#define PICO_SOC_CHG_OFFSET_MIN_MV     60U
#define PICO_SOC_CHG_OFFSET_MAX_MV     360U
#define PICO_SOC_ACTIVE_LOAD_COMP_MV   50U

typedef struct {
    uint16_t samples[5], shown;
    uint32_t sampled_ms, changed_ms, budget_ms;
    uint8_t count, next;
    bool valid, powered;
    /* Extended host-side gauge state (zero-initialized safely). */
    uint16_t mv_samples[5];
    uint8_t mv_count, mv_next;
    uint32_t load_mask;
    uint32_t load_clear_ms;
    uint32_t cv_accum_ms;
    bool was_heavy;
    bool seeded;
    /* Dynamic charging polarization calibration, sample dedup, CV plateau, and PMU sample scheduling. */
    uint16_t last_mv_val;
    uint32_t last_mv_push_ms;
    uint16_t pre_charge_mv;
    uint16_t chg_offset_mv;
    uint16_t chg_peak_mv;
    uint32_t chg_peak_ms;
    uint32_t sample_due_ms;
    bool pre_charge_valid;
    bool chg_offset_cal;
    bool sample_pending;
} pico_soc_filter_t;

/// 单节锂电池静置开路电压（mV）到千分比 SOC（0..1000）查表插值。
/// Single-cell Li-Po rested OCV (mV) to permille SOC (0..1000) interpolation.
uint16_t pico_ocv_to_permille(uint16_t mv);

/// 千分比 SOC（0..1000）到单节锂电池静置开路电压（mV）反查插值。
/// Inverse lookup: permille SOC (0..1000) to rested Li-Po OCV (mV).
uint16_t pico_permille_to_ocv(uint16_t permille);

/// 按当前极化偏置估算恒流段每 1‰ 所需的最短毫秒数（物理充电速率上限）。
/// Minimum ms per permille in CC charging based on calibrated polarization offset.
uint32_t pico_soc_cc_step_ms(uint16_t offset_mv);

/// 按恒压衰减模型推进给定毫秒数后的千分比 SOC（上限 990‰）。
/// Advance SOC through piecewise-exponential CV taper for elapsed_ms (capped at 990‰).
uint16_t pico_soc_cv_advance(uint16_t start_permille, uint32_t elapsed_ms);

/// 保留旧接口：输入有效的原始千分比；插拔后短暂观察，高段按时间收敛，低压/低电量立即采用原值。
/// Legacy API: feed valid raw permille; upper-SOC plateau/rate limit with immediate low-voltage bypass.
uint16_t pico_soc_filter_update(pico_soc_filter_t *state, uint16_t raw, uint16_t mv,
                                bool powered, bool full, bool low, uint32_t now_ms);

/// 开机从持久化/空载电压注入初始状态，避免深睡唤醒后清零跳变。
/// Seed the host gauge at boot from persisted state / clean boot OCV.
void pico_soc_gauge_seed(pico_soc_filter_t *state, uint16_t shown, uint16_t mv,
                         bool powered, uint32_t now_ms);

/// 注入上次学习的充电极化偏置（mV）；非法值忽略。
/// Restore persisted charging polarization offset (mV); out-of-range values are ignored.
void pico_soc_gauge_set_chg_offset(pico_soc_filter_t *state, uint16_t offset_mv);

/// 读取当前有效的充电极化偏置（mV），未标定时返回 0。
/// Read the active calibrated charging polarization offset (mV), or 0 if uncalibrated.
uint16_t pico_soc_gauge_get_chg_offset(const pico_soc_filter_t *state);

/// 检查插拔后是否到达触发 PMU 主动采样的时刻；触发时自动清除挂起位。
/// Return true once when a post-plug/unplug active PMU battery sample is due.
bool pico_soc_gauge_take_sample_request(pico_soc_filter_t *state, uint32_t now_ms);

/// 增强主机侧电量估算：动态充电极化标定、物理速率限幅、负载抑制、OCV 重算与低压直通。
/// Enhanced host SOC gauge: dynamic charging polarization calibration, physical rate cap,
/// load-sag rejection, OCV mapping, and immediate low-voltage safety bypass.
uint16_t pico_soc_gauge_update(pico_soc_filter_t *state, uint16_t raw, uint16_t mv,
                               bool powered, bool full, bool low, uint32_t now_ms);
