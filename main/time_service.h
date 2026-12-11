/* SPDX-License-Identifier: Apache-2.0 */
#pragma once
#include <stdbool.h>

/// 空闲时启动有界后台对时；主循环独占 PMU 与 NVS 的交接。
/// Start bounded background sync while idle; the main loop alone hands time to PMU/NVS.
void app_time_service_poll(bool idle);

/// 首次配网成功后请求后台在线对时；不等待网络、不启动离线连接。
/// Request an online background sync after setup connects; never wait or start an offline connection.
void app_time_service_request_online_sync(void);
/// 请求/交接未完成时允许引导缩短界面空闲等待，其余资源门禁保持。
/// Let setup shorten UI-idle admission while a request/handoff is pending; preserve resource guards.
bool app_time_service_online_sync_pending(void);

/// 长深睡唤醒或尚未学到 PMU 频偏时请求空闲后尽早短连已存 WiFi 校时。
/// Request an early idle offline sync after long deep sleep or before PMU drift is learned.
void app_time_service_request_offline_sync(void);
