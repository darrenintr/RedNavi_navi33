// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors

// Read-only CLI reader and admin-only GFXCLK soft-range tool for Navi 33 SMU 13.0.7.
// Uses RN_UC_TYPE_CONTROL so no GPU VMID or GART fence page is consumed.

#include <IOKit/IOKitLib.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "rn_uapi.h"

static void printUsage(const char *argv0) {
    printf("Usage: %s [--pptable] [--refresh] [--watch <seconds>]\n"
           "          [--set-gfx-max <MHz>] [--set-gfx-range <min> <max>] [--reset-gfx]\n"
           "          [--gov-on] [--gov-on-range <floor> <ceil>] [--gov-off]\n",
           argv0);
}

static void printTelemetry(const struct rn_uc_smu_telemetry *t, int showTables) {
    printf("SMU ver=0x%08x driver_if=0x%02x (%s) metrics_cnt=%u valid=0x%x rc=(%d,%d,%d)\n",
           t->smu_version, t->driver_if_version,
           (t->valid_mask & RN_SMU_TEL_IF_VER_OK) ? "ok" : "mismatch",
           t->metrics_counter, t->valid_mask,
           t->metrics_rc, t->pptable_rc, t->overdrive_rc);

    if (t->valid_mask & RN_SMU_TEL_METRICS) {
        const uint32_t gfxoffOn = (t->running_features_lo >> 19) & 1u;
        const uint32_t fanCtrlOn = (t->running_features_lo >> 30) & 1u;
        const uint32_t dpmGfxOn = (t->running_features_lo >> 1) & 1u;
        const uint32_t dpmUclkOn = (t->running_features_lo >> 3) & 1u;
        printf("  Temp(C): edge=%u hotspot=%u mem=%u vrgfx=%u vrsoc=%u vrmem=(%u,%u) intake=%u\n",
               t->temp_edge_c, t->temp_hotspot_c, t->temp_mem_c,
               t->temp_vrgfx_c, t->temp_vrsoc_c, t->temp_vrmem0_c, t->temp_vrmem1_c,
               t->temp_fan_intake_c);
        printf("  Fan:     rpm=%u pwm=%u%% | Power(W): socket=%u board=%u | Volt(mV): gfx=%u soc=%u mem=%u\n",
               t->avg_fan_rpm, t->avg_fan_pwm_pct,
               t->avg_socket_power_w, t->avg_board_power_w,
               t->avg_vddgfx_mv, t->avg_vddsoc_mv, t->avg_vmemp_mv);
        printf("  Clocks:  gfx=%u (avg target=%u pre=%u post=%u) soc=%u uclk=%u (pre=%u post=%u) fclk=%u vclk0=%u dclk0=%u MHz\n",
               t->curr_gfxclk_mhz, t->avg_gfxclk_target_mhz, t->avg_gfxclk_pre_ds_mhz, t->avg_gfxclk_post_ds_mhz,
               t->curr_socclk_mhz, t->curr_uclk_mhz, t->avg_uclk_pre_ds_mhz, t->avg_uclk_post_ds_mhz,
               t->curr_fclk_mhz, t->curr_vclk0_mhz, t->curr_dclk0_mhz);
        printf("  Util:    gfx=%u%% uclk=%u%% vcn=(%u%%,%u%%) | PCIe Gen%u x%u | Throttlers=0x%08x\n",
               t->gfx_activity_pct, t->uclk_activity_pct, t->vcn0_activity_pct, t->vcn1_activity_pct,
               t->pcie_rate, t->pcie_width, t->throttler_mask);
        printf("  Feat:    lo=0x%08x hi=0x%08x (dpm_gfx=%u dpm_uclk=%u gfxoff=%u fan_ctrl=%u)\n",
               t->running_features_lo, t->running_features_hi,
               dpmGfxOn, dpmUclkOn, gfxoffOn, fanCtrlOn);
    }

    if (t->valid_mask & RN_SMU_TEL_DPM) {
        printf("  DPM:     gfx=%u..%u(%u) soc=%u..%u(%u) uclk=%u..%u(%u) fclk=%u..%u(%u) MHz | active_gfx_soft=%u..%u MHz",
               t->dpm_gfx_min_mhz, t->dpm_gfx_max_mhz, t->dpm_gfx_count,
               t->dpm_soc_min_mhz, t->dpm_soc_max_mhz, t->dpm_soc_count,
               t->dpm_uclk_min_mhz, t->dpm_uclk_max_mhz, t->dpm_uclk_count,
               t->dpm_fclk_min_mhz, t->dpm_fclk_max_mhz, t->dpm_fclk_count,
               t->active_gfxclk_soft_min_mhz, t->active_gfxclk_soft_max_mhz);
        if (t->gov_enabled) {
            printf(" | gov=ON(t=%u busy=%u%% tgt=%uMHz chg=%u)\n",
                   t->gov_tier, t->gov_busy_pct, t->gov_target_mhz, t->gov_transitions);
        } else {
            printf(" | gov=OFF\n");
        }
    }

    if (showTables && (t->valid_mask & RN_SMU_TEL_PPTABLE)) {
        printf("  PPTable: fmt_rev=%u tbl_rev=%u fmt_id=0x%x size=0x%x sku_ver=0x%08x ppt_ac=%uW sw_shut=%uC hw_ctf=%uC\n",
               t->pp_format_rev, t->pp_table_rev, t->pp_format_id, t->pp_table_size,
               t->pp_sku_version, t->pp_ppt_limit_ac_w, t->pp_sw_shutdown_temp_c, t->pp_hw_ctf_limit_c);
        printf("           limits=(edge:%uC hotspot:%uC mem:%uC) zero_rpm=%u pwm_min=%u%% rpm_max=%u acoustic=(%u/%u)\n",
               t->pp_temp_limit_edge_c, t->pp_temp_limit_hotspot_c, t->pp_temp_limit_mem_c,
               t->pp_fan_zero_rpm_en, t->pp_fan_pwm_min, t->pp_fan_max_rpm,
               t->pp_acoustic_target_rpm, t->pp_acoustic_limit_rpm);
        printf("           fan_edge=(stop:%uC start:%uC target:%uC) fan_hotspot=(stop:%uC start:%uC target:%uC)\n",
               t->pp_fan_stop_temp_edge_c, t->pp_fan_start_temp_edge_c, t->pp_fan_target_temp_edge_c,
               t->pp_fan_stop_temp_hotspot_c, t->pp_fan_start_temp_hotspot_c, t->pp_fan_target_temp_hotspot_c);
    }

    if (showTables && (t->valid_mask & RN_SMU_TEL_OVERDRIVE)) {
        printf("  ODTable: mask=0x%08x mode=%u zero_rpm=%u stop_temp=%uC target_temp=%uC max_op=%uC min_pwm=%u%% acoustic=(%u/%u)\n",
               t->od_feature_mask, t->od_fan_mode, t->od_fan_zero_rpm_en, t->od_fan_zero_rpm_stop_temp_c,
               t->od_fan_target_temp_c, t->od_max_op_temp_c, t->od_fan_min_pwm,
               t->od_acoustic_target_rpm, t->od_acoustic_limit_rpm);
        printf("           curve=[(temp:%uC pwm:%u%%), (%uC,%u%%), (%uC,%u%%), (%uC,%u%%), (%uC,%u%%), (%uC,%u%%)]\n",
               t->od_fan_temp_points[0], t->od_fan_pwm_points[0],
               t->od_fan_temp_points[1], t->od_fan_pwm_points[1],
               t->od_fan_temp_points[2], t->od_fan_pwm_points[2],
               t->od_fan_temp_points[3], t->od_fan_pwm_points[3],
               t->od_fan_temp_points[4], t->od_fan_pwm_points[4],
               t->od_fan_temp_points[5], t->od_fan_pwm_points[5]);
    }
}

int main(int argc, char **argv) {
    int showTables = 0;
    uint32_t baseFlags = 0u;
    int watchSec = 0;
    int doSetGfx = 0;
    uint32_t setFlags = RN_SMU_DPM_SET_GFX_RANGE;
    uint32_t setMinMhz = 0u;
    uint32_t setMaxMhz = 0u;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--pptable") == 0) {
            showTables = 1;
        } else if (strcmp(argv[i], "--refresh") == 0) {
            baseFlags |= RN_SMU_TELEMETRY_REFRESH_TABLES;
            showTables = 1;
        } else if (strcmp(argv[i], "--watch") == 0 && i + 1 < argc) {
            watchSec = atoi(argv[++i]);
            if (watchSec < 1) watchSec = 1;
        } else if (strcmp(argv[i], "--set-gfx-max") == 0 && i + 1 < argc) {
            doSetGfx = 1;
            setFlags = RN_SMU_DPM_SET_GFX_RANGE;
            setMinMhz = 0u;
            setMaxMhz = (uint32_t)strtoul(argv[++i], NULL, 10);
        } else if (strcmp(argv[i], "--set-gfx-range") == 0 && i + 2 < argc) {
            doSetGfx = 1;
            setFlags = RN_SMU_DPM_SET_GFX_RANGE;
            setMinMhz = (uint32_t)strtoul(argv[++i], NULL, 10);
            setMaxMhz = (uint32_t)strtoul(argv[++i], NULL, 10);
        } else if (strcmp(argv[i], "--reset-gfx") == 0) {
            doSetGfx = 1;
            setFlags = RN_SMU_DPM_SET_GFX_RANGE;
            setMinMhz = 0u;
            setMaxMhz = 0u;
        } else if (strcmp(argv[i], "--gov-on") == 0) {
            doSetGfx = 1;
            setFlags = RN_SMU_DPM_SET_GOV_ENABLE;
            setMinMhz = 0u;
            setMaxMhz = 0u;
        } else if (strcmp(argv[i], "--gov-on-range") == 0 && i + 2 < argc) {
            doSetGfx = 1;
            setFlags = RN_SMU_DPM_SET_GOV_ENABLE;
            setMinMhz = (uint32_t)strtoul(argv[++i], NULL, 10);
            setMaxMhz = (uint32_t)strtoul(argv[++i], NULL, 10);
        } else if (strcmp(argv[i], "--gov-off") == 0) {
            doSetGfx = 1;
            setFlags = RN_SMU_DPM_SET_GOV_DISABLE;
            setMinMhz = 0u;
            setMaxMhz = 0u;
        } else if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            printUsage(argv[0]);
            return 0;
        } else {
            printUsage(argv[0]);
            return 2;
        }
    }

    io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault,
                                                    IOServiceMatching("RedNaviProbe"));
    if (!svc) {
        fprintf(stderr, "RedNaviProbe service not found\n");
        return 1;
    }

    io_connect_t conn = MACH_PORT_NULL;
    kern_return_t kr = IOServiceOpen(svc, mach_task_self(), RN_UC_TYPE_CONTROL, &conn);
    IOObjectRelease(svc);
    if (kr != KERN_SUCCESS) {
        fprintf(stderr, "IOServiceOpen(RN_UC_TYPE_CONTROL) failed: 0x%x (run with sudo or rednavi_uc_anyone=1)\n", kr);
        return 1;
    }

    struct rn_uc_caps caps;
    memset(&caps, 0, sizeof(caps));
    size_t capsSize = sizeof(caps);
    kr = IOConnectCallStructMethod(conn, RN_UC_CAPS, NULL, 0, &caps, &capsSize);
    if (kr != KERN_SUCCESS) {
        fprintf(stderr, "RN_UC_CAPS failed: 0x%x\n", kr);
        IOServiceClose(conn);
        return 1;
    }
    if ((caps.caps & RN_CAP_SMU_TELEMETRY) == 0u) {
        fprintf(stderr, "RN_CAP_SMU_TELEMETRY not active on this kext/boot (caps=0x%x)\n", caps.caps);
        IOServiceClose(conn);
        return 1;
    }

    if (doSetGfx) {
        if ((caps.caps & RN_CAP_SMU_DPM_SET) == 0u) {
            fprintf(stderr, "RN_CAP_SMU_DPM_SET not active on this kext/boot (caps=0x%x)\n", caps.caps);
            IOServiceClose(conn);
            return 1;
        }
        struct rn_uc_smu_dpm_set_req dreq;
        memset(&dreq, 0, sizeof(dreq));
        dreq.flags = setFlags;
        dreq.min_mhz = setMinMhz;
        dreq.max_mhz = setMaxMhz;

        struct rn_uc_smu_dpm_set_resp dresp;
        memset(&dresp, 0, sizeof(dresp));
        size_t drespSize = sizeof(dresp);
        kr = IOConnectCallStructMethod(conn, RN_UC_SMU_DPM_SET, &dreq, sizeof(dreq), &dresp, &drespSize);
        const char *modeLabel = (setFlags == RN_SMU_DPM_SET_GOV_ENABLE) ? "gov-on"
                              : (setFlags == RN_SMU_DPM_SET_GOV_DISABLE) ? "gov-off"
                              : "gfx";
        printf("DPM SET %s req=(%u..%u) -> kr=0x%x applied=(%u..%u) hw=(%u..%u) rc=(%d,%d) quarantined=%u\n",
               modeLabel, setMinMhz, setMaxMhz, kr,
               dresp.applied_min_mhz, dresp.applied_max_mhz,
               dresp.hw_min_mhz, dresp.hw_max_mhz,
               dresp.soft_min_rc, dresp.soft_max_rc, dresp.quarantined);
        if (kr != KERN_SUCCESS) {
            if (kr == kIOReturnNotPrivileged) {
                fprintf(stderr, "RN_UC_SMU_DPM_SET requires root privileges (run with sudo)\n");
            }
            IOServiceClose(conn);
            return 1;
        }
    }

    int iter = 0;
    do {
        struct rn_uc_smu_telemetry_req req;
        memset(&req, 0, sizeof(req));
        req.flags = (iter == 0) ? baseFlags : 0u;

        struct rn_uc_smu_telemetry tel;
        memset(&tel, 0, sizeof(tel));
        size_t outSize = sizeof(tel);
        kr = IOConnectCallStructMethod(conn, RN_UC_SMU_TELEMETRY, &req, sizeof(req), &tel, &outSize);
        if (kr != KERN_SUCCESS) {
            fprintf(stderr, "RN_UC_SMU_TELEMETRY failed: 0x%x (valid_mask=0x%x)\n", kr, tel.valid_mask);
            IOServiceClose(conn);
            return 1;
        }
        printTelemetry(&tel, showTables && iter == 0);
        if (watchSec > 0) {
            fflush(stdout);
            sleep((unsigned int)watchSec);
        }
        iter++;
    } while (watchSec > 0);

    IOServiceClose(conn);
    return 0;
}
