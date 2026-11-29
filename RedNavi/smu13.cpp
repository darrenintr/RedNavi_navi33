// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors

#include "smu13.h"

#include <linux/delay.h>
#include <linux/errno.h>
#include <linux/ktime.h>

namespace {

// Conservatively serializes even different GPUs in this Kext image.
// No lifecycle reset; external drivers and firmware do not participate.
static DEFINE_MUTEX(gSmuHostCoordinator);

// Waits for the response register to become non-zero. Returns 0 on timeout.
u32 pollResponse(struct rn_device *adev, unsigned long timeout_us) {
    ktime_t start = ktime_get();
    for (;;) {
        u32 r = RREG32_SOC15(RN_MP1, 0, mmMP1_SMN_C2PMSG_90);
        if (r) return r;
        const s64 elapsedUs = ktime_us_delta(ktime_get(), start);
        if (elapsedUs >= (s64)timeout_us) return 0;
        if (elapsedUs < 2000) udelay(2);
        else msleep(1);
    }
}

// The full SMU transaction holds a sleeping mutex. Do not use the
// MMIO-index spinlock for firmware polling (pollResponse can sleep).
// The mutex only serializes cooperating RedNavi host clients.
struct ScopedSmuMessageLock {
    struct mutex *lock;
    explicit ScopedSmuMessageLock(struct mutex *m) : lock(m) {
        mutex_lock(lock);
    }
    ~ScopedSmuMessageLock() { mutex_unlock(lock); }
    ScopedSmuMessageLock(const ScopedSmuMessageLock &) = delete;
    ScopedSmuMessageLock &operator=(const ScopedSmuMessageLock &) = delete;
};

int decode(u32 resp) {
    switch (resp) {
    case PPSMC_Result_OK: return 0;
    case PPSMC_Result_Failed: return -EREMOTEIO;
    case PPSMC_Result_UnknownCmd: return -EOPNOTSUPP;
    case PPSMC_Result_CmdRejectedPrereq: return -EAGAIN;
    case PPSMC_Result_CmdRejectedBusy: return -EBUSY;
    default: return -EREMOTEIO;
    }
}

}

extern "C" struct mutex *rn_smu_host_coordinator(void) {
    return &gSmuHostCoordinator;
}

extern "C" int rn_smu13_get_version_once(
    struct rn_device *adev, struct rn_smu13_version_state *state,
    struct rn_smu13_version_result *result) {
    if (!adev || !state || !result || !adev->rmmio) return -EINVAL;
    const u32 base = adev->reg_offset[RN_MP1_HWIP][0][0];
    if (!base || ((u64)base + mmMP1_SMN_C2PMSG_90 + 1u) * 4u >
                 adev->rmmio_size) return -EINVAL;
    ScopedSmuMessageLock imageGuard(rn_smu_host_coordinator());
    ScopedSmuMessageLock deviceGuard(rn_smu_message_mutex(adev));
    *result = {};
    result->version = 0xffffffffu;
    if (state->consumed) return -EBUSY;
    state->consumed = true;
    const ktime_t started = ktime_get();
    constexpr s64 timeoutUs = 50000;
    result->response_before = RREG32_SOC15(RN_MP1, 0, mmMP1_SMN_C2PMSG_90);
    if (result->response_before == 0xffffffffu) return -EIO;

    // Linux's SMU_FW_INIT first message skips the old-response wait. This
    // entry is used only immediately after acknowledged PMFW upload, never
    // as recovery of an existing timed-out transaction.
    WREG32_SOC15(RN_MP1, 0, mmMP1_SMN_C2PMSG_90, 0);
    result->response_clear_written = true;
    result->response_after_clear =
        RREG32_SOC15(RN_MP1, 0, mmMP1_SMN_C2PMSG_90);
    if (result->response_after_clear != 0u) return -EIO;
    WREG32_SOC15(RN_MP1, 0, mmMP1_SMN_C2PMSG_82, 0);
    result->parameter_clear_written = true;
    if (RREG32_SOC15(RN_MP1, 0, mmMP1_SMN_C2PMSG_82) != 0u) return -EIO;
    if (ktime_us_delta(ktime_get(), started) >= timeoutUs) {
        result->timed_out = true;
        return -ETIMEDOUT;
    }
    WREG32_SOC15(RN_MP1, 0, mmMP1_SMN_C2PMSG_66, PPSMC_MSG_GetSmuVersion);
    result->command_sent = true;
    for (u32 i = 0; i < 2000u; ++i) {
        result->elapsed_ns = (u64)ktime_us_delta(ktime_get(), started) * 1000u;
        if (result->elapsed_ns >= (u64)timeoutUs * 1000u) break;
        result->response = RREG32_SOC15(RN_MP1, 0, mmMP1_SMN_C2PMSG_90);
        ++result->polls;
        if (result->response) {
            const int rc = decode(result->response);
            if (rc) return rc;
            result->version = RREG32_SOC15(RN_MP1, 0, mmMP1_SMN_C2PMSG_82);
            if (result->version == 0u || result->version == 0xffffffffu) return -EIO;
            result->verified = true;
            return 0;
        }
        udelay(25);
    }
    result->elapsed_ns = (u64)ktime_us_delta(ktime_get(), started) * 1000u;
    result->timed_out = true;
    // Leave the real mailbox untouched. A delayed reply must not be turned
    // into permission for a retry by writing a synthetic success response.
    return -ETIMEDOUT;
}

extern "C" int rn_smu13_send(struct rn_device *adev, u32 msg, u32 arg, u32 *out, u32 *resp, unsigned long timeout_us) {
    if (!adev) return -EINVAL;
    // Lock order: image coordinator, then per-device SMU mutex.
    ScopedSmuMessageLock imageGuard(rn_smu_host_coordinator());
    ScopedSmuMessageLock guard(rn_smu_message_mutex(adev));
    // The previous message has to be finished before the response register can be reused.
    u32 r = pollResponse(adev, timeout_us);
    if (!r) { if (resp) *resp = 0; return -ETIMEDOUT; }

    WREG32_SOC15(RN_MP1, 0, mmMP1_SMN_C2PMSG_90, 0);
    WREG32_SOC15(RN_MP1, 0, mmMP1_SMN_C2PMSG_82, arg);
    WREG32_SOC15(RN_MP1, 0, mmMP1_SMN_C2PMSG_66, msg);

    r = pollResponse(adev, timeout_us);
    if (resp) *resp = r;
    if (!r) return -ETIMEDOUT;
    int rc = decode(r);
    if (rc == 0 && out) *out = RREG32_SOC15(RN_MP1, 0, mmMP1_SMN_C2PMSG_82);
    return rc;
}
