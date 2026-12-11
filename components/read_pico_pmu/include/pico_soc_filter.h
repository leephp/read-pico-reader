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
} pico_soc_filter_t;

/// 单节锂电池静置开路电压（mV）到千分比 SOC（0..1000）查表插值。
/// Single-cell Li-Po rested OCV (mV) to permille SOC (0..1000) interpolation.
uint16_t pico_ocv_to_permille(uint16_t mv);

/// 保留旧接口：输入有效的原始千分比；插拔后短暂观察，高段按时间收敛，低压/低电量立即采用原值。
/// Legacy API: feed valid raw permille; upper-SOC plateau/rate limit with immediate low-voltage bypass.
uint16_t pico_soc_filter_update(pico_soc_filter_t *state, uint16_t raw, uint16_t mv,
                                bool powered, bool full, bool low, uint32_t now_ms);

/// 开机从持久化/空载电压注入初始状态，避免深睡唤醒后清零跳变。
/// Seed the host gauge at boot from persisted state / clean boot OCV.
void pico_soc_gauge_seed(pico_soc_filter_t *state, uint16_t shown, uint16_t mv,
                         bool powered, uint32_t now_ms);

/// 增强主机侧电量估算：负载抑制防砸坑、OCV 重算、充电电压平滑递增、全段限速与低压直通。
/// Enhanced host SOC gauge: load-sag rejection, OCV mapping, charging progress estimation,
/// full-range rate limiting, and immediate low-voltage safety bypass.
uint16_t pico_soc_gauge_update(pico_soc_filter_t *state, uint16_t raw, uint16_t mv,
                               bool powered, bool full, bool low, uint32_t now_ms);
