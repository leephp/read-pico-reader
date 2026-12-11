/* SPDX-License-Identifier: LicenseRef-Kiikoread-Personal-Study-1.0
 * 中文：PMU LSI 频偏自学习与深睡时钟补偿实现。
 * English: Self-learning PMU LSI drift calibration and deep-sleep clock compensation.
 */
#include "clock_calibration.h"
#include <string.h>

static bool record_valid(const clock_cal_record_t *rec) {
    return rec && rec->magic == CLOCK_CAL_MAGIC && rec->version == CLOCK_CAL_VERSION &&
           rec->pmu_boot_id != 0 &&
           rec->anchor_real_sec >= CLOCK_CAL_VALID_MIN &&
           rec->anchor_real_sec <= CLOCK_CAL_VALID_MAX &&
           rec->anchor_pmu_sec >= CLOCK_CAL_VALID_MIN &&
           rec->anchor_pmu_sec <= CLOCK_CAL_VALID_MAX &&
           rec->drift_ppm >= -CLOCK_CAL_MAX_DRIFT_PPM &&
           rec->drift_ppm <= CLOCK_CAL_MAX_DRIFT_PPM;
}

bool clock_cal_compute_boot(const clock_cal_record_t *rec, uint32_t pmu_boot_id,
                            uint64_t pmu_unix_sec, uint64_t *out_sec,
                            uint64_t *out_dt_pmu, bool *want_sync) {
    if (out_sec) *out_sec = pmu_unix_sec;
    if (out_dt_pmu) *out_dt_pmu = 0;
    if (want_sync) *want_sync = false;
    if (!record_valid(rec) || pmu_boot_id == 0 || rec->pmu_boot_id != pmu_boot_id) return false;
    if (pmu_unix_sec < CLOCK_CAL_VALID_MIN || pmu_unix_sec > CLOCK_CAL_VALID_MAX) return false;
    if (pmu_unix_sec < rec->anchor_pmu_sec) return false;

    const uint64_t dt_pmu = pmu_unix_sec - rec->anchor_pmu_sec;
    if (dt_pmu > CLOCK_CAL_MAX_SPAN_SEC) return false;
    if (rec->cum_pmu_sec > CLOCK_CAL_MAX_SPAN_SEC ||
        rec->cum_awake_sec > CLOCK_CAL_MAX_SPAN_SEC) return false;

    const uint64_t total_pmu = rec->cum_pmu_sec + dt_pmu;
    if (total_pmu > CLOCK_CAL_MAX_SPAN_SEC) return false;
    if (out_dt_pmu) *out_dt_pmu = dt_pmu;

    if (want_sync) {
        if ((rec->samples == 0 && rec->anchor_from_ntp && total_pmu >= CLOCK_CAL_MIN_LEARN_SEC) ||
            dt_pmu >= CLOCK_CAL_LONG_SLEEP_SEC) {
            *want_sync = true;
        }
    }

    if (rec->samples == 0 || rec->drift_ppm == 0 || total_pmu == 0) return false;

    const int64_t scaled = (int64_t)total_pmu * (int64_t)rec->drift_ppm;
    const int64_t adj = (scaled + (scaled >= 0 ? 500000LL : -500000LL)) / 1000000LL;
    const int64_t corrected = (int64_t)rec->anchor_real_sec + (int64_t)rec->cum_awake_sec +
                              (int64_t)total_pmu + adj;
    if (corrected < (int64_t)CLOCK_CAL_VALID_MIN || corrected > (int64_t)CLOCK_CAL_VALID_MAX) {
        return false;
    }
    if (out_sec) *out_sec = (uint64_t)corrected;
    return true;
}

bool clock_cal_learn_ntp(clock_cal_record_t *rec, uint32_t pmu_boot_id,
                         uint64_t ntp_utc_sec, uint64_t pmu_now_sec,
                         bool boot_tracked, uint64_t boot_dt_pmu,
                         uint64_t awake_sec) {
    if (!rec || ntp_utc_sec < CLOCK_CAL_VALID_MIN || ntp_utc_sec > CLOCK_CAL_VALID_MAX) {
        return false;
    }
    bool learned = false;
    if (record_valid(rec) && rec->anchor_from_ntp && pmu_boot_id != 0 &&
        rec->pmu_boot_id == pmu_boot_id && ntp_utc_sec > rec->anchor_real_sec) {
        uint64_t total_pmu = 0;
        uint64_t total_awake = 0;
        if (boot_tracked) {
            total_pmu = rec->cum_pmu_sec + boot_dt_pmu;
            total_awake = rec->cum_awake_sec + awake_sec;
        } else if (pmu_now_sec >= CLOCK_CAL_VALID_MIN && pmu_now_sec <= CLOCK_CAL_VALID_MAX &&
                   pmu_now_sec > rec->anchor_pmu_sec) {
            total_pmu = pmu_now_sec - rec->anchor_pmu_sec;
            total_awake = 0;
        }
        const uint64_t total_real = ntp_utc_sec - rec->anchor_real_sec;
        if (total_pmu >= CLOCK_CAL_MIN_LEARN_SEC && total_pmu <= CLOCK_CAL_MAX_SPAN_SEC &&
            total_real > total_awake) {
            const uint64_t real_pmu = total_real - total_awake;
            const int64_t err_sec = (int64_t)real_pmu - (int64_t)total_pmu;
            const int64_t obs_ppm = (err_sec * 1000000LL) / (int64_t)total_pmu;
            if (obs_ppm >= -CLOCK_CAL_MAX_DRIFT_PPM && obs_ppm <= CLOCK_CAL_MAX_DRIFT_PPM) {
                if (rec->samples == 0) {
                    rec->drift_ppm = (int32_t)obs_ppm;
                } else if (rec->samples == 1) {
                    rec->drift_ppm = (int32_t)((rec->drift_ppm + obs_ppm) / 2);
                } else if (rec->samples == 2) {
                    rec->drift_ppm = (int32_t)((rec->drift_ppm * 2 + obs_ppm) / 3);
                } else {
                    rec->drift_ppm = (int32_t)((rec->drift_ppm * 3 + obs_ppm) / 4);
                }
                if (rec->samples < 65535U) rec->samples++;
                learned = true;
            }
        }
    }

    const uint16_t keep_samples = record_valid(rec) ? rec->samples : 0;
    const int32_t keep_ppm = record_valid(rec) ? rec->drift_ppm : 0;
    memset(rec, 0, sizeof(*rec));
    rec->magic = CLOCK_CAL_MAGIC;
    rec->version = CLOCK_CAL_VERSION;
    rec->samples = keep_samples;
    rec->drift_ppm = keep_ppm;
    rec->pmu_boot_id = pmu_boot_id;
    rec->anchor_real_sec = ntp_utc_sec;
    rec->anchor_pmu_sec = ntp_utc_sec;
    rec->anchor_from_ntp = 1;
    return learned;
}

void clock_cal_prepare_sleep(clock_cal_record_t *rec, uint32_t pmu_boot_id,
                             uint64_t s3_now_sec, bool ntp_synced_this_boot,
                             bool boot_tracked, uint64_t boot_dt_pmu,
                             uint64_t awake_sec) {
    if (!rec || s3_now_sec < CLOCK_CAL_VALID_MIN || s3_now_sec > CLOCK_CAL_VALID_MAX) return;
    const bool valid = record_valid(rec);
    const uint16_t keep_samples = valid ? rec->samples : 0;
    const int32_t keep_ppm = valid ? rec->drift_ppm : 0;

    if (!ntp_synced_this_boot && boot_tracked && valid && rec->anchor_from_ntp &&
        pmu_boot_id != 0 && rec->pmu_boot_id == pmu_boot_id &&
        rec->cum_pmu_sec + boot_dt_pmu <= CLOCK_CAL_MAX_SPAN_SEC &&
        rec->cum_awake_sec + awake_sec <= CLOCK_CAL_MAX_SPAN_SEC) {
        rec->cum_pmu_sec += boot_dt_pmu;
        rec->cum_awake_sec += awake_sec;
        rec->anchor_pmu_sec = s3_now_sec;
        return;
    }

    const bool keep_ntp_truth = ntp_synced_this_boot ||
        (!boot_tracked && valid && rec->anchor_from_ntp && pmu_boot_id != 0 &&
         rec->pmu_boot_id == pmu_boot_id);

    memset(rec, 0, sizeof(*rec));
    rec->magic = CLOCK_CAL_MAGIC;
    rec->version = CLOCK_CAL_VERSION;
    rec->samples = keep_samples;
    rec->drift_ppm = keep_ppm;
    rec->pmu_boot_id = pmu_boot_id;
    rec->anchor_real_sec = s3_now_sec;
    rec->anchor_pmu_sec = s3_now_sec;
    rec->anchor_from_ntp = keep_ntp_truth ? 1 : 0;
}

void clock_cal_on_manual_set(clock_cal_record_t *rec, uint32_t pmu_boot_id,
                             uint64_t manual_utc_sec) {
    if (!rec || manual_utc_sec < CLOCK_CAL_VALID_MIN || manual_utc_sec > CLOCK_CAL_VALID_MAX) return;
    const bool valid = record_valid(rec);
    const uint16_t keep_samples = valid ? rec->samples : 0;
    const int32_t keep_ppm = valid ? rec->drift_ppm : 0;
    memset(rec, 0, sizeof(*rec));
    rec->magic = CLOCK_CAL_MAGIC;
    rec->version = CLOCK_CAL_VERSION;
    rec->samples = keep_samples;
    rec->drift_ppm = keep_ppm;
    rec->pmu_boot_id = pmu_boot_id;
    rec->anchor_real_sec = manual_utc_sec;
    rec->anchor_pmu_sec = manual_utc_sec;
    rec->anchor_from_ntp = 0;
}

#ifdef ESP_PLATFORM
#include <sys/time.h>
#include "esp_log.h"
#include "esp_timer.h"
#include "nvs.h"
#include "read_pico_pmu.h"
#include "read_pico_pmu_protocol.h"
#include "time_service.h"

static const char *TAG = "clkcal";
static clock_cal_record_t s_rec;
static bool s_loaded;
static bool s_boot_tracked;
static bool s_ntp_synced_this_boot;
static uint64_t s_boot_dt_pmu;
static int64_t s_boot_mono_us;

static void load_record(void) {
    if (s_loaded) return;
    s_loaded = true;
    memset(&s_rec, 0, sizeof(s_rec));
    nvs_handle_t h;
    if (nvs_open("kiiko_clkcal", NVS_READONLY, &h) != ESP_OK) return;
    size_t len = sizeof(s_rec);
    clock_cal_record_t tmp = {0};
    if (nvs_get_blob(h, "state", &tmp, &len) == ESP_OK && len == sizeof(tmp) && record_valid(&tmp)) {
        s_rec = tmp;
    }
    nvs_close(h);
}

static void save_record(void) {
    nvs_handle_t h;
    if (nvs_open("kiiko_clkcal", NVS_READWRITE, &h) != ESP_OK) return;
    if (nvs_set_blob(h, "state", &s_rec, sizeof(s_rec)) == ESP_OK) (void)nvs_commit(h);
    nvs_close(h);
}

static uint64_t current_awake_sec(void) {
    const int64_t now_us = esp_timer_get_time();
    if (now_us <= s_boot_mono_us) return 0;
    return (uint64_t)((now_us - s_boot_mono_us + 500000LL) / 1000000LL);
}

bool app_clock_cal_on_boot(bool restored_from_pmu) {
    load_record();
    s_boot_tracked = false;
    s_ntp_synced_this_boot = false;
    s_boot_dt_pmu = 0;
    s_boot_mono_us = esp_timer_get_time();
    if (!restored_from_pmu) return false;
    const pmu_snapshot_t *pmu = read_pico_pmu_get();
    if (!pmu || !pmu->time_ok || !pmu->time_synced || !pmu->boot_id) return false;

    uint64_t corrected = pmu->unix_sec;
    uint64_t dt_pmu = 0;
    bool want_sync = false;
    const bool applied = clock_cal_compute_boot(&s_rec, pmu->boot_id, pmu->unix_sec,
                                                &corrected, &dt_pmu, &want_sync);
    if (record_valid(&s_rec) && s_rec.pmu_boot_id == pmu->boot_id &&
        pmu->unix_sec >= s_rec.anchor_pmu_sec && dt_pmu <= CLOCK_CAL_MAX_SPAN_SEC) {
        s_boot_tracked = true;
        s_boot_dt_pmu = dt_pmu;
    }
    if (applied && corrected != pmu->unix_sec) {
        struct timeval tv = {.tv_sec = (time_t)corrected, .tv_usec = pmu->unix_millis * 1000};
        if (settimeofday(&tv, NULL) == 0) {
            ESP_LOGI(TAG, "compensated PMU drift: dt=%llu s ppm=%ld adj=%lld s (samples=%u)",
                     (unsigned long long)dt_pmu, (long)s_rec.drift_ppm,
                     (long long)((int64_t)corrected - (int64_t)pmu->unix_sec),
                     (unsigned)s_rec.samples);
        }
    }
    if (want_sync) {
        app_time_service_request_offline_sync();
    }
    return applied;
}

void app_clock_cal_on_ntp_sync(uint64_t ntp_utc_sec) {
    load_record();
    uint32_t boot_id = 0;
    uint64_t pmu_now = 0;
    const pmu_snapshot_t *pmu = read_pico_pmu_get();
    if (pmu && pmu->present) {
        boot_id = pmu->boot_id;
        if (!s_boot_tracked && read_pico_pmu_cmd(PMU_CMD_TIME_GET, NULL, 0) == ESP_OK) {
            pmu = read_pico_pmu_get();
            if (pmu && pmu->time_ok && pmu->time_synced) pmu_now = pmu->unix_sec;
        }
    }
    const bool learned = clock_cal_learn_ntp(&s_rec, boot_id, ntp_utc_sec, pmu_now,
                                             s_boot_tracked, s_boot_dt_pmu, current_awake_sec());
    s_boot_tracked = false;
    s_boot_dt_pmu = 0;
    s_ntp_synced_this_boot = true;
    save_record();
    if (learned) {
        ESP_LOGI(TAG, "learned PMU LSI drift: ppm=%ld samples=%u",
                 (long)s_rec.drift_ppm, (unsigned)s_rec.samples);
    }
}

void app_clock_cal_before_sleep(uint64_t s3_now_sec) {
    load_record();
    const pmu_snapshot_t *pmu = read_pico_pmu_get();
    const uint32_t boot_id = (pmu && pmu->present) ? pmu->boot_id : 0;
    if (!boot_id) return;
    clock_cal_record_t before = s_rec;
    clock_cal_prepare_sleep(&s_rec, boot_id, s3_now_sec, s_ntp_synced_this_boot,
                            s_boot_tracked, s_boot_dt_pmu, current_awake_sec());
    if (memcmp(&before, &s_rec, sizeof(s_rec)) != 0) save_record();
}

void app_clock_cal_on_manual_time(uint64_t manual_utc_sec) {
    load_record();
    const pmu_snapshot_t *pmu = read_pico_pmu_get();
    const uint32_t boot_id = (pmu && pmu->present) ? pmu->boot_id : 0;
    clock_cal_on_manual_set(&s_rec, boot_id, manual_utc_sec);
    s_boot_tracked = false;
    s_boot_dt_pmu = 0;
    s_ntp_synced_this_boot = false;
    save_record();
}
#endif
