// SPDX-License-Identifier: BSD-3-Clause
#pragma once

#include "navi33_p7_load.h"
#include <cassert>
#include <initializer_list>

// Every stage has its own executable and independent expected constants. Exercise
// both the adapter from prior PSP responses and each individual gate field.
template<class Input, class Error>
static void checkFirmwareLoad(uint32_t type, uint32_t prior, uint32_t bytes, uint32_t capacity) {
    namespace fw = rn_navi33::p7_fw;
    constexpr unsigned n = Input::step;
    // Numeric gate_error values are part of the published diagnostic schema.
    constexpr unsigned fenceErrors[] = {7, 8, 8, 9, 10, 11, 12, 13, 15, 16};
    constexpr unsigned fenceError = n < 15 ? fenceErrors[n - 5] : 17;
    static_assert(static_cast<unsigned>(Error::PreviousFenceMismatch) == fenceError);
    static_assert(static_cast<unsigned>(Error::InvalidStageAddress) == fenceError + 12);
    assert(n == prior + 2);
    fw::Staging staging{};
    staging.identityVerified = staging.pspRingReady = true;
    staging.observedSdmaMajor = 6;
    staging.observedGcMajor = 11;
    staging.observedGcRevision = staging.observedSdmaRevision = 2;
    staging.stageOwnerRetained = staging.stageMapped = staging.stagePteVerified = true;
    staging.stageBytes = capacity;
    staging.stageGpuVa = 0x7fff00103000ull;
    staging.gartStart = 0x7fff00000000ull;
    staging.gartEnd = staging.gartStart + (1ull << 29) - 1;
    const fw::Image image{{true, true, true, n <= 6 ? 6u : 11u, 0, 2, 1}, nullptr, bytes, bytes};
    fw::StepStatus steps[25]{};
    for (unsigned i = 4; i < n; ++i) {
        auto &step = steps[i];
        step.accepted = step.fenceOk = step.responseValid = true;
        step.fenceExpected = step.fenceObserved = i - 1;
    }
    auto prepare = [&](uint32_t requested, bool optIn, bool mayLoad, bool expanded, bool quarantine) {
        return fw::prepare<Input>(staging, steps, image, requested, optIn, mayLoad, expanded, quarantine);
    };
    const auto ready = prepare(n + 2, true, n == 5, n >= 13, false);
    const auto result = inspect(ready);
    assert(result.error == Error::Ok && result.mayLoad);
    assert(result.words[0] == 0x00103000u && result.words[1] == 0x00007fffu);
    assert(result.words[2] == bytes && result.words[3] == type);

    auto rejects = [](const Input &in, Error reason) {
        const auto r = inspect(in);
        assert(!r.mayLoad && r.error == reason);
        for (auto word : r.words) assert(word == 0);
    };
    auto rejectField = [&](auto field, auto value, Error why) {
        Input in = ready;
        in.*field = value;
        rejects(in, why);
    };
    auto prerequisite = [&](unsigned index, auto field, Error why) {
        rejectField(field, false, why);
        const auto saved = steps[index];
        steps[index].accepted = false;
        rejects(prepare(n + 2, true, true, true, false), why);
        if (index == n - 1) {
            // A missing predecessor also has bad fences and no valid response.
            steps[index] = {};
            rejects(prepare(n + 2, true, true, true, false), why);
        }
        steps[index] = saved;
    };
    rejects(prepare(n + 1, true, true, true, false), Error::Disabled);
    rejects(prepare(n + 2, false, true, true, false), Error::NoExplicitOptIn);
    rejectField(&Input::identityVerified, false, Error::IdentityUnverified);
    if constexpr (n <= 6) {
        rejectField(&Input::observedSdmaMajor, 5, Error::SdmaIpMismatch);
        rejectField(&Input::observedSdmaMinor, 1, Error::SdmaIpMismatch);
        rejectField(&Input::observedSdmaRevision, 3, Error::SdmaIpMismatch);
    } else {
        rejectField(&Input::observedGcMajor, 12, Error::GcIpMismatch);
        rejectField(&Input::observedGcMinor, 1, Error::GcIpMismatch);
        rejectField(&Input::observedGcRevision, 3, Error::GcIpMismatch);
    }
    rejectField(&Input::pspRingReady, false, Error::NoPspRing);
    prerequisite(4, &Input::tmrAccepted, Error::TmrNotAccepted);
    if constexpr (n == 5) rejects(prepare(7, true, false, true, false), Error::TmrNotAccepted);
    if constexpr (n == 6) prerequisite(5, &Input::th0Accepted, Error::Th0NotAccepted);
    if constexpr (n >= 7) {
        prerequisite(5, &Input::sdmaBothAccepted, Error::SdmaNotAccepted);
        prerequisite(6, &Input::sdmaBothAccepted, Error::SdmaNotAccepted);
    }
    if constexpr (n >= 8) prerequisite(7, &Input::pfpAccepted, Error::PfpNotAccepted);
    if constexpr (n >= 9) prerequisite(8, &Input::p0Accepted, Error::P0NotAccepted);
    if constexpr (n >= 10) prerequisite(9, &Input::p1Accepted, Error::P1NotAccepted);
    if constexpr (n >= 11) prerequisite(10, &Input::meAccepted, Error::MeNotAccepted);
    if constexpr (n >= 12) prerequisite(11, &Input::meP0Accepted, Error::MeP0NotAccepted);
    if constexpr (n >= 13) prerequisite(12, &Input::meP1Accepted, Error::MeP1NotAccepted);
    if constexpr (n >= 14) prerequisite(13, &Input::mecAccepted, Error::MecNotAccepted);
    if constexpr (n == 15) prerequisite(14, &Input::mecP0Accepted, Error::MecP0NotAccepted);
    if constexpr (n == 16) prerequisite(15, &Input::mecP1Accepted, Error::MecP1NotAccepted);
    if constexpr (n == 17) prerequisite(16, &Input::mecP2Accepted, Error::MecP2NotAccepted);
    if constexpr (n == 18) prerequisite(17, &Input::mecP3Accepted, Error::MecP3NotAccepted);
    if constexpr (n == 19) prerequisite(18, &Input::rlcGAccepted, Error::RlcGNotAccepted);
    if constexpr (n == 20) prerequisite(19, &Input::imuIAccepted, Error::ImuINotAccepted);
    if constexpr (n >= 21) prerequisite(n - 1, &Input::priorStageAccepted, Error::PriorStageNotAccepted);
    if constexpr (n >= 13) {
        rejects(prepare(n + 2, true, true, false, false), Error::NoStageExpansion);
        rejectField(&Input::stageExpansionVerified, false, Error::NoStageExpansion);
    }
    for (auto fence : {prior - 1, prior - 2, prior + 1}) {
        rejectField(&Input::previousFenceExpected, fence, Error::PreviousFenceMismatch);
        rejectField(&Input::previousFenceObserved, fence, Error::PreviousFenceMismatch);
    }
    rejects(prepare(n + 2, true, true, true, true), Error::TransportUnhealthy);
    auto &prev = steps[n - 1];
    const auto healthy = prev;
    for (auto fault : {&fw::StepStatus::responseValid, &fw::StepStatus::fenceOk, &fw::StepStatus::quarantined}) {
        prev.*fault = !(prev.*fault);
        rejects(prepare(n + 2, true, true, true, false), Error::TransportUnhealthy);
        prev = healthy;
    }
    prev.transportError = 1;
    rejects(prepare(n + 2, true, true, true, false), Error::TransportUnhealthy);
    prev = healthy;
    rejectField(&Input::transportHealthy, false, Error::TransportUnhealthy);
    rejectField(&Input::stageOwnerRetained, false, Error::NoStagingOwner);
    rejectField(&Input::stageMapped, false, Error::NoStageMapping);
    rejectField(&Input::stagePteVerified, false, Error::StagePteUnverified);
    rejectField(&Input::firmwarePresent, false, Error::FirmwareMissing);
    rejectField(&Input::firmwareMetadataVerified, false, Error::FirmwareMetadataUnverified);
    rejectField(&Input::firmwareSourceVerified, false, Error::FirmwareSourceUnverified);
    rejectField(&Input::firmwareIpMajor, 10, Error::FirmwareTargetMismatch);
    rejectField(&Input::firmwareIpMinor, 1, Error::FirmwareTargetMismatch);
    rejectField(&Input::firmwareIpRevision, 3, Error::FirmwareTargetMismatch);
    // RLC, IMU and MES track presence per payload, even with a shared source.
    const uint8_t data[4]{};
    const auto empty = n < 18 ? fw::image(image.source, data, 0) : fw::payload(image.source, data, 0);
    assert(empty.data == data && empty.size == sizeof(data) && !empty.bytes);
    rejects(fw::prepare<Input>(staging, steps, empty, n + 2, true, true, true, false),
            n < 18 ? Error::EmptyFirmware : Error::FirmwareMissing);
    for (auto size : {0u, 8193u, 90977u, bytes + 1, capacity + 1})
        rejectField(&Input::firmwareBytes, size, Error::EmptyFirmware);
    rejectField(&Input::firmwareBytes, 1ull << 32, Error::EmptyFirmware);
    for (auto size : {0u, 4096u, 8192u, 65536u, 131072u, 262144u})
        if (size < bytes) rejectField(&Input::stageBytes, size, Error::StageTooSmall);
    rejectField(&Input::stageBytes, (1u << 20) + 1, Error::StageTooLarge);
    rejectField(&Input::stageBytes, (1u << 20) + 4096, Error::StageTooLarge);
    rejectField(&Input::stageGpuVa, 0, Error::InvalidStageAddress);
    rejectField(&Input::stageGpuVa, ready.stageGpuVa + 1, Error::InvalidStageAddress);
    rejectField(&Input::gartEnd, ready.stageGpuVa + 4096, Error::InvalidStageAddress);
    rejectField(&Input::gartStart, ready.stageGpuVa + 4096, Error::InvalidStageAddress);
    Input exact = ready;
    exact.gartEnd = ready.stageGpuVa + capacity - 1;
    assert(inspect(exact).mayLoad);
    --exact.gartEnd;
    rejects(exact, Error::InvalidStageAddress);

    // A full 1 MiB fits exactly at the top of the inclusive GART range.
    exact.stageBytes = exact.firmwareBytes = 1u << 20;
    exact.gartStart = exact.stageGpuVa = UINT64_MAX - exact.stageBytes + 1;
    exact.gartEnd = UINT64_MAX;
    const auto top = inspect(exact);
    assert(top.mayLoad && top.words[0] == 0xfff00000u && top.words[1] == UINT32_MAX);
    exact.stageGpuVa += 4096;
    rejects(exact, Error::InvalidStageAddress);

    uint32_t response[] = {0, 0, 123, 456};
    fw::Submission tx{};
    tx.fenceOk = true;
    tx.fenceExpected = tx.fenceObserved = prior + 1;
    tx.finish(response, prior + 1);
    assert(!tx.accepted && tx.status == UINT32_MAX && !tx.fwAddrLo && !tx.fwAddrHi);
    tx.responseValid = true;
    tx.finish(response, prior + 2);
    assert(!tx.accepted);
    tx.finish(response, prior + 1);
    assert(tx.accepted && tx.fwAddrLo == 123 && tx.fwAddrHi == 456);
    // A retry without a valid response must not inherit the last completion.
    tx.responseValid = false;
    tx.finish(response, prior + 1);
    assert(!tx.accepted && tx.status == UINT32_MAX && !tx.fwAddrLo && !tx.fwAddrHi);
    tx.responseValid = true;
    tx.fenceOk = false;
    tx.finish(response, prior + 1);
    assert(!tx.accepted);
    tx.fenceOk = true;
    --tx.fenceObserved;
    tx.finish(response, prior + 1);
    assert(!tx.accepted);
    ++tx.fenceObserved;
    response[0] = 42;
    tx.finish(response, prior + 1);
    assert(!tx.accepted && tx.status == 42 && tx.fwAddrLo == 123 && tx.fwAddrHi == 456);
}
