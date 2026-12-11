#!/usr/bin/env python3
# SPDX-License-Identifier: LicenseRef-Kiikoread-Personal-Study-1.0
"""中文：PMU LSI 频偏自学习、深睡补偿与多轮离线不叠加误差回归测试。
English: Host regression tests for PMU LSI drift learning and deep-sleep clock compensation.
"""
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]

UNIT = r'''
#include "clock_calibration.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int64_t iabs64(int64_t v) { return v < 0 ? -v : v; }

int main(void) {
    clock_cal_record_t rec;
    memset(&rec, 0, sizeof(rec));
    const uint32_t boot_id = 0x12345678U;
    const uint64_t t0 = 1800000000ULL;

    /* 1. Initial NTP sync sets truth anchor without yet having drift samples. */
    assert(!clock_cal_learn_ntp(&rec, boot_id, t0, 0, false, 0, 0));
    assert(rec.samples == 0 && rec.drift_ppm == 0 && rec.anchor_from_ntp == 1);

    /* 2. Prepare sleep after 10 min awake (crystal-accurate S3 time). */
    const uint64_t t_sleep1 = t0 + 600ULL;
    clock_cal_prepare_sleep(&rec, boot_id, t_sleep1, true, false, 0, 600ULL);
    assert(rec.anchor_from_ntp == 1 && rec.anchor_real_sec == t_sleep1 && rec.anchor_pmu_sec == t_sleep1);

    /* 3. Deep sleep 8 hours (28800s real). PMU LSI runs 1.5% slow -> advances 28368s. */
    const uint64_t real_sleep1 = 28800ULL;
    const uint64_t pmu_sleep1 = 28368ULL; /* 28800 * 0.985 */
    uint64_t out_sec = 0, dt_pmu = 0;
    bool want_sync = false;
    assert(!clock_cal_compute_boot(&rec, boot_id, t_sleep1 + pmu_sleep1, &out_sec, &dt_pmu, &want_sync));
    assert(dt_pmu == pmu_sleep1 && want_sync); /* uncalibrated + long sleep requests sync */

    /* 4. Wake and get NTP 60s later -> learns exact +15228 ppm drift! */
    const uint64_t t_ntp1 = t_sleep1 + real_sleep1 + 60ULL;
    assert(clock_cal_learn_ntp(&rec, boot_id, t_ntp1, 0, true, dt_pmu, 60ULL));
    assert(rec.samples == 1);
    assert(iabs64((int64_t)rec.drift_ppm - 15228LL) <= 50LL);

    /* 5. Multi-sleep offline test: Sleep 6h -> wake (no NTP) -> awake 10m -> Sleep 6h -> wake. */
    clock_cal_prepare_sleep(&rec, boot_id, t_ntp1, true, false, 0, 0);
    const uint64_t real_s2 = 21600ULL;
    const uint64_t pmu_s2 = 21276ULL; /* 21600 * 0.985 */
    assert(clock_cal_compute_boot(&rec, boot_id, t_ntp1 + pmu_s2, &out_sec, &dt_pmu, &want_sync));
    assert(iabs64((int64_t)out_sec - (int64_t)(t_ntp1 + real_s2)) <= 2LL);
    assert(want_sync); /* 6h >= 2h long sleep */

    /* Go back to deep sleep after 600s awake WITHOUT getting NTP: anchor must accumulate cleanly! */
    const uint64_t s3_before_s3 = out_sec + 600ULL;
    clock_cal_prepare_sleep(&rec, boot_id, s3_before_s3, false, true, dt_pmu, 600ULL);
    assert(rec.anchor_from_ntp == 1 && rec.anchor_real_sec == t_ntp1);
    assert(rec.cum_pmu_sec == pmu_s2 && rec.cum_awake_sec == 600ULL);

    /* Second offline deep sleep 6h -> wake: total real = t_ntp1 + 21600 + 600 + 21600 */
    const uint64_t pmu_s3 = 21276ULL;
    assert(clock_cal_compute_boot(&rec, boot_id, s3_before_s3 + pmu_s3, &out_sec, &dt_pmu, &want_sync));
    const uint64_t true_wake3 = t_ntp1 + real_s2 + 600ULL + real_s2;
    assert(iabs64((int64_t)out_sec - (int64_t)true_wake3) <= 2LL);

    /* NTP finally succeeds 30s later -> refines drift_ppm cleanly across both sleeps! */
    assert(clock_cal_learn_ntp(&rec, boot_id, true_wake3 + 30ULL, 0, true, dt_pmu, 30ULL));
    assert(rec.samples == 2);
    assert(iabs64((int64_t)rec.drift_ppm - 15228LL) <= 50LL);

    /* 6. Continuous awake learning (no deep sleep, PMU queried directly). */
    const uint64_t t_ntp2 = true_wake3 + 30ULL;
    const uint64_t t_ntp3 = t_ntp2 + 3600ULL;
    const uint64_t pmu_cont = t_ntp2 + 3546ULL; /* 3600 * 0.985 */
    assert(clock_cal_learn_ntp(&rec, boot_id, t_ntp3, pmu_cont, false, 0, 0));
    assert(rec.samples == 3);
    assert(iabs64((int64_t)rec.drift_ppm - 15228LL) <= 50LL);

    /* 7. Manual time edit preserves learned drift_ppm but disables learning on that anchor. */
    const uint64_t t_manual = t_ntp3 + 5000ULL;
    clock_cal_on_manual_set(&rec, boot_id, t_manual);
    assert(rec.samples == 3 && rec.anchor_from_ntp == 0);
    /* Manual anchor still compensates future sleeps using learned drift_ppm! */
    assert(clock_cal_compute_boot(&rec, boot_id, t_manual + 9850ULL, &out_sec, &dt_pmu, &want_sync));
    assert(iabs64((int64_t)out_sec - (int64_t)(t_manual + 10000ULL)) <= 2LL);
    /* But NTP after manual edit must NOT corrupt learned drift_ppm! */
    const int32_t saved_ppm = rec.drift_ppm;
    assert(!clock_cal_learn_ntp(&rec, boot_id, t_manual + 15000ULL, 0, true, dt_pmu, 10ULL));
    assert(rec.drift_ppm == saved_ppm && rec.samples == 3 && rec.anchor_from_ntp == 1);

    /* 8. Boot ID change (PMU reset) safely ignores stale anchor. */
    assert(!clock_cal_compute_boot(&rec, boot_id + 1U, t_manual + 20000ULL, &out_sec, &dt_pmu, &want_sync));
    assert(out_sec == t_manual + 20000ULL);

    /* 9. Out-of-bounds drift (>5%) is rejected. */
    assert(!clock_cal_learn_ntp(&rec, boot_id, t_manual + 15000ULL + 7200ULL,
                                t_manual + 15000ULL + 5000ULL, false, 0, 0));
    assert(rec.drift_ppm == saved_ppm);

    puts("PASS: clock calibration learns PMU LSI drift, compensates single/multi deep sleep without compounding, supports awake learning, guards manual edits, boot_id changes and outlier drift");
    return 0;
}
'''

with tempfile.TemporaryDirectory(prefix="kiiko-clkcal-test-") as folder:
    p = Path(folder)
    c = p / "test.c"
    b = p / "test"
    c.write_text(UNIT)
    subprocess.run(
        [
            "cc", "-std=c11", "-Wall", "-Wextra", "-Werror",
            "-g", "-fsanitize=address,undefined",
            "-I" + str(ROOT / "main"),
            str(c), str(ROOT / "main/clock_calibration.c"),
            "-o", str(b),
        ],
        check=True,
    )
    subprocess.run([str(b)], check=True)
