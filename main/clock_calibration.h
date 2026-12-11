/* SPDX-License-Identifier: LicenseRef-Kiikoread-Personal-Study-1.0
 * 中文：PMU LSI 频偏自学习与深睡时钟补偿；离线按已学频偏校正，联网自动收敛。
 * English: Self-learning PMU LSI drift calibration and deep-sleep clock compensation.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define CLOCK_CAL_MAGIC 0x4B43414CU
#define CLOCK_CAL_VERSION 1U
#define CLOCK_CAL_VALID_MIN 1704067200ULL
#define CLOCK_CAL_VALID_MAX 4102444799ULL
#define CLOCK_CAL_MIN_LEARN_SEC 1800ULL
#define CLOCK_CAL_MAX_SPAN_SEC (30ULL * 86400ULL)
#define CLOCK_CAL_MAX_DRIFT_PPM 50000
#define CLOCK_CAL_LONG_SLEEP_SEC 7200ULL

typedef struct {
    uint32_t magic;
    uint16_t version;
    uint16_t samples;
    int32_t drift_ppm;
    uint32_t pmu_boot_id;
    uint64_t anchor_real_sec;
    uint64_t anchor_pmu_sec;
    uint64_t cum_pmu_sec;
    uint64_t cum_awake_sec;
    uint8_t anchor_from_ntp;
    uint8_t reserved[7];
} clock_cal_record_t;

/// 纯逻辑：计算冷启动/深睡恢复后的补偿时间；若成功补偿返回 true。
/// Pure logic: compute compensated UTC after deep sleep; returns true if compensated.
bool clock_cal_compute_boot(const clock_cal_record_t *rec, uint32_t pmu_boot_id,
                            uint64_t pmu_unix_sec, uint64_t *out_sec,
                            uint64_t *out_dt_pmu, bool *want_sync);

/// 纯逻辑：在真实网络/浏览器对时后学习 PMU LSI 频偏并重置真值锚点。
/// Pure logic: learn PMU LSI drift from real NTP/browser sync and reset truth anchor.
bool clock_cal_learn_ntp(clock_cal_record_t *rec, uint32_t pmu_boot_id,
                         uint64_t ntp_utc_sec, uint64_t pmu_now_sec,
                         bool boot_tracked, uint64_t boot_dt_pmu,
                         uint64_t awake_sec);

/// 纯逻辑：深睡/关机/重启写入 PMU 前保存锚点，多次离线深睡不叠加误差。
/// Pure logic: record sleep anchor before PMU TIME_SYNC without compounding offline drift.
void clock_cal_prepare_sleep(clock_cal_record_t *rec, uint32_t pmu_boot_id,
                             uint64_t s3_now_sec, bool ntp_synced_this_boot,
                             bool boot_tracked, uint64_t boot_dt_pmu,
                             uint64_t awake_sec);

/// 纯逻辑：手动修改时间后仅重置锚点，保留已学习的频偏系数。
/// Pure logic: reset anchor after manual time edit while preserving learned drift_ppm.
void clock_cal_on_manual_set(clock_cal_record_t *rec, uint32_t pmu_boot_id,
                             uint64_t manual_utc_sec);

#ifdef ESP_PLATFORM
/// 冷启动/深睡由 PMU 恢复时间后调用：应用频偏补偿，必要时请求尽早后台校准。
/// Call right after restore_time_from_pmu() on cold/deep boot.
bool app_clock_cal_on_boot(bool restored_from_pmu);

/// 真实网络/浏览器对时成功、即将写入 PMU 前调用：先采样原始 PMU 时间学习频偏。
/// Call on real network/browser sync right before writing TIME_SYNC to PMU.
void app_clock_cal_on_ntp_sync(uint64_t ntp_utc_sec);

/// 深睡/关机/重启写入 PMU 前调用：持久化当前睡眠锚点。
/// Call before PMU TIME_SYNC on power-down/sleep/restart.
void app_clock_cal_before_sleep(uint64_t s3_now_sec);

/// 手动保存时间后调用：保留频偏、清除未完成的学习锚点。
/// Call after manual time edit so it never skews learned drift.
void app_clock_cal_on_manual_time(uint64_t manual_utc_sec);
#endif

#ifdef __cplusplus
}
#endif
