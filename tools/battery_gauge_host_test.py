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
    /* 1. OCV lookup table monotonicity, inverse round-trip, and realistic Li-Po knee. */
    assert(pico_ocv_to_permille(4200) == 1000);
    assert(pico_ocv_to_permille(3795) == 520);
    assert(pico_ocv_to_permille(3650) == 140);
    assert(pico_ocv_to_permille(3150) == 0);
    for (uint16_t mv = 3150; mv < 4200; mv += 10) {
        assert(pico_ocv_to_permille(mv + 10) >= pico_ocv_to_permille(mv));
    }
    for (uint16_t soc = 0; soc <= 1000; soc += 50) {
        uint16_t mv = pico_permille_to_ocv(soc);
        uint16_t back = pico_ocv_to_permille(mv);
        uint16_t diff = back >= soc ? (uint16_t)(back - soc) : (uint16_t)(soc - back);
        assert(diff <= 10);
    }

    /* 2. Fast-charger dynamic polarization calibration (240 mV above unloaded OCV), stale pre-plug
     *    rejection, active PMU sample scheduling, physical CC rate limit, and CV taper. */
    pico_soc_filter_t s;
    memset(&s, 0, sizeof(s));
    /* Awake raw mv=3685 (+50 mV active load comp -> 3735 mV OCV = 350‰). */
    pico_soc_gauge_seed(&s, 350, 3685, false, 0);
    /* Plug in at t=1000 while PMU still returns stale pre-plug 3685 mV for 4 seconds. */
    assert(pico_soc_gauge_update(&s, 350, 3685, true, false, false, 1000) == 350);
    assert(!pico_soc_gauge_take_sample_request(&s, 4000));
    /* At t=5000 (+4s after plug-in), active PMU battery sample request triggers once. */
    assert(pico_soc_gauge_take_sample_request(&s, 5000));
    assert(!pico_soc_gauge_take_sample_request(&s, 6000));
    /* Still stale at t=2000..4000 -> must NOT calibrate yet or jump! */
    for (uint32_t t = 2000; t <= 4000; t += 1000) {
        assert(pico_soc_gauge_update(&s, 350, 3685, true, false, false, t) == 350);
    }
    assert(!s.chg_offset_cal);
    /* Fresh post-plug sample arrives at t=5000: mv=3975 mV (3975 - (3685+50) = 240 mV!). */
    assert(pico_soc_gauge_update(&s, 350, 3975, true, false, false, 5000) == 350);
    assert(s.chg_offset_cal);
    assert(pico_soc_gauge_get_chg_offset(&s) == 240);
    /* Even after 60s at 3975 mV, calibrated target is 350‰ -> ZERO fake plug-in jump! */
    uint32_t t = 6000;
    for (; t <= 65000; t += 1000) {
        assert(pico_soc_gauge_update(&s, 350, 3975, true, false, false, t) == 350);
    }
    /* CC progress: mv climbs to 4150 mV (est OCV = 3910 mV -> ~727‰), PMU raw stays frozen at 350.
     * Over 600s (10 min) at max 1.5%/min (4s/‰), gain is physically bounded to <= 150‰! */
    for (unsigned sec = 0; sec < 600; ++sec) {
        t += 1000;
        (void)pico_soc_gauge_update(&s, 350, 4150, true, false, false, t);
    }
    assert(s.shown >= 490 && s.shown <= 510);
    /* Continue 16 more min at 4150 mV -> reaches ~727‰ (matching OCV 3910 mV). */
    for (unsigned sec = 0; sec < 960; ++sec) {
        t += 1000;
        (void)pico_soc_gauge_update(&s, 350, 4150, true, false, false, t);
    }
    assert(s.shown >= 720 && s.shown <= 735);
    /* Enter CV plateau (4185 mV): tapers realistically over 45 min toward 990‰, never hits 1000 until full! */
    for (unsigned sec = 0; sec < 2700; ++sec) {
        t += 1000;
        (void)pico_soc_gauge_update(&s, 350, 4185, true, false, false, t);
    }
    assert(s.shown >= 940 && s.shown <= 990);
    /* PMU confirms FULL_INFERRED -> promotes immediately to 1000‰! */
    assert(pico_soc_gauge_update(&s, 1000, 4200, true, true, false, t + 1000) == 1000);

    /* 3. Slow PC USB charger (0.5A, +70 mV polarization): must NOT stall under a fixed 110 mV offset! */
    memset(&s, 0, sizeof(s));
    pico_soc_gauge_seed(&s, 400, 3703, false, 0);
    assert(pico_soc_gauge_update(&s, 400, 3823, true, false, false, 1000) == 400);
    for (t = 2000; t <= 5000; t += 1000) {
        assert(pico_soc_gauge_update(&s, 400, 3823, true, false, false, t) == 400);
    }
    assert(s.chg_offset_cal && pico_soc_gauge_get_chg_offset(&s) == 70);
    /* Voltage rises slowly to 3920 mV (est OCV = 3850 mV -> ~636‰). Under slow USB rate (7.5s/‰ = 0.8%/min),
     * 10 min yields ~80‰ gain (400 -> ~480‰). */
    for (unsigned sec = 0; sec < 600; ++sec) {
        t += 1000;
        (void)pico_soc_gauge_update(&s, 400, 3920, true, false, false, t);
    }
    assert(s.shown >= 470 && s.shown <= 490);

    /* 3b. High-SOC plug-in (>=80% / >=3980 mV) must NOT pollute persisted CC offset, and
     *     adaptive CV plateau works even when ADC tops out at 4100 mV! */
    memset(&s, 0, sizeof(s));
    pico_soc_gauge_seed(&s, 920, 4060, false, 0);
    pico_soc_gauge_set_chg_offset(&s, 200);
    /* Plug in at 92%: mv only rises 4060 -> 4100 (+40 mV); must keep learned 200 mV, NOT overwrite to 60! */
    for (t = 1000; t <= 20000; t += 1000) {
        (void)pico_soc_gauge_update(&s, 920, 4100, true, false, false, t);
    }
    assert(pico_soc_gauge_get_chg_offset(&s) == 200);
    /* Stays flat at 4100 mV for >2 min -> adaptive CV plateau engages and advances smoothly toward 990‰! */
    for (unsigned sec = 0; sec < 600; ++sec) {
        t += 1000;
        (void)pico_soc_gauge_update(&s, 920, 4100, true, false, false, t);
    }
    assert(s.shown > 930 && s.shown <= 990);

    /* 3c. Post-unplug at 100% with real awake voltage 4085 mV: must NOT plunge 1% every 10s! */
    memset(&s, 0, sizeof(s));
    pico_soc_gauge_seed(&s, 1000, 4100, true, 0);
    /* Unplug at t=1000; awake voltage settles to 4085 mV (+50 comp = 4135 mV -> ~963‰). */
    assert(pico_soc_gauge_update(&s, 960, 4085, false, false, false, 1000) == 1000);
    /* Over the first 90s unplugged (30s hold + 60s), drops at most 3‰ (stays >= 997‰ = 100%), NOT 92%! */
    for (t = 2000; t <= 91000; t += 1000) {
        (void)pico_soc_gauge_update(&s, 960, 4085, false, false, false, t);
    }
    assert(s.shown >= 995 && s.shown <= 1000);

    /* 4. Brief unplug (<30s) + replug with spurious CW32 raw rebase jump: keeps calibrated offset and rejects jump! */
    memset(&s, 0, sizeof(s));
    pico_soc_gauge_seed(&s, 500, 3738, false, 0);
    for (t = 1000; t <= 6000; t += 1000) {
        (void)pico_soc_gauge_update(&s, 500, 4008, true, false, false, t);
    }
    assert(pico_soc_gauge_get_chg_offset(&s) == 220);
    /* Unplug for 5s -> triggers 25s post-unplug sample timer, does NOT refresh pre_charge_mv yet. */
    assert(pico_soc_gauge_update(&s, 500, 3960, false, false, false, 7000) == 500);
    assert(pico_soc_gauge_take_sample_request(&s, 32000));
    /* Replug at t=12000 with CW32 having rebased raw to inflated 820‰ -> must NOT teleport to 820! */
    assert(pico_soc_gauge_update(&s, 820, 4008, true, false, false, 12000) == 500);
    assert(pico_soc_gauge_get_chg_offset(&s) == 220);
    for (t = 13000; t <= 22000; t += 1000) {
        uint16_t v = pico_soc_gauge_update(&s, 820, 4008, true, false, false, t);
        assert(v >= 500 && v <= 510);
    }

    /* 5. Light-sleep gap (>60s) while charging: advances smoothly for both CC and CV sleep gaps. */
    memset(&s, 0, sizeof(s));
    pico_soc_gauge_seed(&s, 500, 3988, true, 0);
    pico_soc_gauge_set_chg_offset(&s, 200);
    /* 10-minute light sleep in CC: mv rose to 4120 (est 3920 -> 740‰); max gain = 600s/4s = 150‰ -> 650‰. */
    uint16_t after_cc_sleep = pico_soc_gauge_update(&s, 500, 4120, true, false, false, 600000);
    assert(after_cc_sleep == 650);
    /* Another 20-minute light sleep into CV (mv=4190): CC to 827‰ takes ~708s, remaining ~492s CV climbs past 870‰. */
    uint16_t after_cv_sleep = pico_soc_gauge_update(&s, 500, 4190, true, false, false, 1800000);
    assert(after_cv_sleep > 850 && after_cv_sleep <= 930);

    /* 6. Discharging under heavy Wi-Fi load sag: must NOT drop into sag pit or lock low! */
    memset(&s, 0, sizeof(s));
    pico_soc_gauge_seed(&s, 700, 3840, false, 0);
    s.load_mask = PICO_SOC_LOAD_WIFI;
    for (uint32_t ms = 1000; ms <= 60000; ms += 1000) {
        assert(pico_soc_gauge_update(&s, 420, 3710, false, false, false, ms) == 700);
    }
    s.load_mask = 0;
    for (uint32_t ms = 61000; ms <= 80000; ms += 1000) {
        assert(pico_soc_gauge_update(&s, 420, 3810, false, false, false, ms) == 700);
    }
    /* Recovered awake voltage 3835 mV (+50 comp = 3885 mV -> ~693‰); smoothly converges near 693, NOT PMU 420! */
    for (uint32_t ms = 81000; ms <= 300000; ms += 1000) {
        (void)pico_soc_gauge_update(&s, 420, 3835, false, false, false, ms);
    }
    assert(s.shown >= 690 && s.shown <= 700);

    /* 7. Low voltage safety bypasses smoothing and load compensation immediately even mid-discharge. */
    assert(pico_soc_gauge_update(&s, 180, 3420, false, false, false, 301000) <= 100);
    assert(pico_soc_gauge_update(&s, 80, 3380, false, false, true, 302000) <= 80);

    /* 8. Deep-sleep boot seed continuity (both discharge and time-bounded charging + v1/v2 compat). */
    battery_gauge_record_t rec = {
        .magic = BATTERY_GAUGE_MAGIC,
        .version = BATTERY_GAUGE_VERSION,
        .soc_permille = 640,
        .mv = 3800,
        .was_powered = 0,
        .chg_offset_mv = 200,
        .saved_utc = 1800000000ULL,
    };
    /* Small OCV rebound while resting (+20‰; awake 3815 + 50 = 3865 -> 660‰) does not show phantom gain. */
    assert(battery_gauge_compute_boot_seed(&rec, 3815, 500, false, false, false, 1800001800ULL) == 640);
    /* Charged while powered off (+270‰ jump; awake 4020 + 50 = 4070 -> 910‰) adopts fresh boot_ocv immediately! */
    assert(battery_gauge_compute_boot_seed(&rec, 4020, 910, false, false, false, 1800007200ULL) == 910);
    /* Short sleep minor drop blends smoothly (awake 3785 + 50 = 3835 -> 609‰; blends 640 -> ~630). */
    uint16_t blended = battery_gauge_compute_boot_seed(&rec, 3785, 600, false, false, false, 1800001200ULL);
    assert(blended > 610 && blended < 640);
    /* Low battery at boot bypasses saved record and load comp immediately! */
    assert(battery_gauge_compute_boot_seed(&rec, 3400, 90, false, false, true, 1800001200ULL) <= 90);
    /* Stale off=50 (<60 min) in NVS is ignored cleanly and falls back to 180 mV default. */
    pico_soc_filter_t off_check;
    memset(&off_check, 0, sizeof(off_check));
    pico_soc_gauge_set_chg_offset(&off_check, 50);
    assert(pico_soc_gauge_get_chg_offset(&off_check) == 0);

    /* Charging boot after only 60s on fast charger (mv jumped to 4050 mV): physically capped! */
    battery_gauge_record_t chg_short = {
        .magic = BATTERY_GAUGE_MAGIC,
        .version = 1U, /* Verify v1 NVS backward compatibility too! */
        .soc_permille = 350,
        .mv = 3685,
        .was_powered = 0,
        .saved_utc = 1800000000ULL,
    };
    uint16_t short_seed = battery_gauge_compute_boot_seed(&chg_short, 4050, 350, true, false, false, 1800000060ULL);
    assert(short_seed >= 350 && short_seed <= 380);

    /* Charging boot after 60 min deep sleep already on charger in CV (4100 mV, !full): climbs into 90s! */
    battery_gauge_record_t chg_long = {
        .magic = BATTERY_GAUGE_MAGIC,
        .version = BATTERY_GAUGE_VERSION,
        .soc_permille = 350,
        .mv = 3950,
        .was_powered = 1,
        .chg_offset_mv = 200,
        .saved_utc = 1800000000ULL,
    };
    uint16_t long_seed = battery_gauge_compute_boot_seed(&chg_long, 4100, 350, true, false, false, 1800003600ULL);
    assert(long_seed >= 900 && long_seed <= 990);

    puts("PASS: host battery gauge dynamically calibrates plug-in polarization, enforces physical CC/CV charge rates, handles light/deep sleep charging, rejects sag/rebase glitches, and preserves low-voltage safety");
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
