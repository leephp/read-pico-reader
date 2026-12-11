#!/usr/bin/env python3
# SPDX-License-Identifier: LicenseRef-Kiikoread-Personal-Study-1.0
"""中文：主机侧负载感知电量估算、充电电压平滑递增、低电直通与深睡衔接回归测试。
English: Host regression tests for load-aware battery SOC gauge, charging estimation, and boot seeding.
"""
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]

UNIT = r'''
#include "pico_soc_filter.h"
#include "battery_gauge.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

int main(void) {
    /* 1. OCV lookup table monotonicity and realistic Li-Po knee. */
    assert(pico_ocv_to_permille(4200) == 1000);
    assert(pico_ocv_to_permille(3795) == 520);
    assert(pico_ocv_to_permille(3650) == 140);
    assert(pico_ocv_to_permille(3150) == 0);
    for (uint16_t mv = 3150; mv < 4200; mv += 10) {
        assert(pico_ocv_to_permille(mv + 10) >= pico_ocv_to_permille(mv));
    }

    /* 2. Charging with frozen PMU raw_soc (real CW32 behavior): rises smoothly via mv, caps at 99% until full. */
    pico_soc_filter_t s;
    memset(&s, 0, sizeof(s));
    pico_soc_gauge_seed(&s, 350, 3735, false, 0);
    /* Plug in at t=1000: mv jumps from polarization to 3840 -> v_est=3730 -> ~334‰, must NOT jump up! */
    assert(pico_soc_gauge_update(&s, 350, 3840, true, false, false, 1000) == 350);
    /* Charge progresses: mv rises to 4050 (v_est=3940 -> ~767‰), PMU raw stays frozen at 350! */
    uint32_t t = 2000;
    for (; t <= 60000; t += 1000) {
        (void)pico_soc_gauge_update(&s, 350, 4050, true, false, false, t);
    }
    assert(s.shown > 390 && s.shown <= 770);
    /* Continue charging at 4180mV (CV phase) -> climbs toward 990‰, never hits 1000 until full==true! */
    for (unsigned step = 0; step < 900; ++step) {
        t += 1000;
        (void)pico_soc_gauge_update(&s, 350, 4180, true, false, false, t);
    }
    assert(s.shown >= 950 && s.shown <= 990);
    /* PMU confirms FULL_INFERRED -> promotes immediately to 1000‰! */
    assert(pico_soc_gauge_update(&s, 1000, 4200, true, true, false, t + 1000) == 1000);

    /* 3. Discharging under heavy Wi-Fi load sag: must NOT drop into sag pit or lock low! */
    memset(&s, 0, sizeof(s));
    pico_soc_gauge_seed(&s, 700, 3890, false, 0);
    s.load_mask = PICO_SOC_LOAD_WIFI;
    for (uint32_t ms = 1000; ms <= 60000; ms += 1000) {
        /* Wi-Fi drags battery voltage down by 130 mV (3890 -> 3760 = 420‰) and PMU raw locks at 420. */
        assert(pico_soc_gauge_update(&s, 420, 3760, false, false, false, ms) == 700);
    }
    /* Wi-Fi turns off at 61s; during 20s recovery cooldown voltage recovers back to 3885mV. */
    s.load_mask = 0;
    for (uint32_t ms = 61000; ms <= 80000; ms += 1000) {
        assert(pico_soc_gauge_update(&s, 420, 3860, false, false, false, ms) == 700);
    }
    /* After recovery cooldown, rested mv=3885 -> ~693‰; must converge smoothly near 693, NOT PMU's locked 420! */
    for (uint32_t ms = 81000; ms <= 150000; ms += 1000) {
        (void)pico_soc_gauge_update(&s, 420, 3885, false, false, false, ms);
    }
    assert(s.shown >= 690 && s.shown <= 700);

    /* 4. Low voltage safety bypasses smoothing immediately even mid-discharge. */
    assert(pico_soc_gauge_update(&s, 180, 3420, false, false, false, 151000) <= 100);
    assert(pico_soc_gauge_update(&s, 80, 3380, false, false, true, 152000) <= 80);

    /* 5. Deep-sleep boot seed continuity. */
    battery_gauge_record_t rec = {
        .magic = BATTERY_GAUGE_MAGIC,
        .version = BATTERY_GAUGE_VERSION,
        .soc_permille = 640,
        .mv = 3850,
        .was_powered = 0,
        .saved_utc = 1800000000ULL,
    };
    /* Small OCV rebound while resting (+20‰) does not show phantom gain. */
    assert(battery_gauge_compute_boot_seed(&rec, 3865, 500, false, false, false, 1800001800ULL) == 640);
    /* Charged while powered off (+200‰ jump) adopts fresh boot_ocv immediately! */
    assert(battery_gauge_compute_boot_seed(&rec, 4070, 910, false, false, false, 1800007200ULL) == 910);
    /* Short sleep minor drop blends smoothly (640 -> 610 -> 630). */
    uint16_t blended = battery_gauge_compute_boot_seed(&rec, 3835, 600, false, false, false, 1800001200ULL);
    assert(blended > 610 && blended < 640);
    /* Low battery at boot bypasses saved record immediately! */
    assert(battery_gauge_compute_boot_seed(&rec, 3400, 90, false, false, true, 1800001200ULL) <= 90);

    puts("PASS: host battery gauge tracks charging progress with frozen PMU SOC, rejects Wi-Fi IR sag, smooths mid-range discharge, bypasses low voltage immediately, and seeds cleanly across deep sleep");
    return 0;
}
'''

with tempfile.TemporaryDirectory(prefix="kiiko-batt-test-") as folder:
    p = Path(folder)
    c = p / "test.c"
    b = p / "test"
    c.write_text(UNIT)
    subprocess.run(
        [
            "cc", "-std=c11", "-Wall", "-Wextra", "-Werror",
            "-g", "-fsanitize=address,undefined",
            "-I" + str(ROOT / "main"),
            "-I" + str(ROOT / "components/read_pico_pmu/include"),
            str(c),
            str(ROOT / "components/read_pico_pmu/pico_soc_filter.c"),
            str(ROOT / "main/battery_gauge.c"),
            "-o", str(b),
        ],
        check=True,
    )
    subprocess.run([str(b)], check=True)
