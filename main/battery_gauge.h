/* SPDX-License-Identifier: LicenseRef-Kiikoread-Personal-Study-1.0
 * 中文：主机侧电量跨深睡持久化与开机空载 OCV 衔接。
 * English: Host-side battery SOC persistence across deep sleep and clean boot OCV seeding.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define BATTERY_GAUGE_MAGIC 0x4B424154U
#define BATTERY_GAUGE_VERSION 2U

typedef struct {
    uint32_t magic;
    uint16_t version;
    uint16_t soc_permille;
    uint16_t mv;
    uint8_t was_powered;
    uint8_t reserved;
    uint16_t chg_offset_mv;
    uint16_t reserved2;
    uint64_t saved_utc;
} battery_gauge_record_t;

/// 纯逻辑：综合上次深睡前记录与本次开机空载电压，计算初始千分比（0..1000）。
/// Pure logic: combine persisted pre-sleep record with clean boot voltage to compute initial SOC.
uint16_t battery_gauge_compute_boot_seed(const battery_gauge_record_t *rec,
                                         uint16_t boot_mv, uint16_t raw_soc,
                                         bool powered, bool full, bool low,
                                         uint64_t now_utc);

#ifdef ESP_PLATFORM
/// 开机硬件与 PMU 就绪后（首帧刷屏与 WiFi 之前）调用，用空载电压衔接电量估算器。
/// Call right after read_pico_init() (before splash/WiFi) to seed the host SOC gauge.
void app_battery_gauge_restore(void);

/// 深睡/关机/重启前调用，持久化当前稳定电量，仅在变化明显时写入 NVS。
/// Call before deep sleep/power-off/restart to persist stabilized SOC with wear-conscious writes.
void app_battery_gauge_save(void);
#endif

#ifdef __cplusplus
}
#endif
