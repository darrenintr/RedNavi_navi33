#ifndef REDNAVI_NAVI33_IRQ_OWNER_H
#define REDNAVI_NAVI33_IRQ_OWNER_H
// SPDX-License-Identifier: BSD-3-Clause
//
// Who owns the interrupt of the compute queue on Navi 33.
//
// The card raises the end-of-pipe interrupt of the compute pipe when the
// queue has finished a job. Linux enables it in CP_ME1_PIPE0_INT_CNTL
// (gfx_v11_0_set_compute_eop_interrupt_state), and the entry arrives in the
// interrupt handler ring of the OSSSYS block as the client GRBM_CP with the
// source CP_EOP_INTERRUPT (soc15_ih_clientid.h, irqsrcs_gfx_11_0_0.h).
// Nothing reaches the host until a driver owns that interrupt: the ring is
// programmed and the interrupt is enabled in the pipe.
//
// Owning the interrupt and the delivery of the interrupt are two different
// things. The driver owns the interrupt when the ring of the interrupt
// handler is programmed and the pipe raises the end-of-pipe interrupt: the
// card then writes its entries into host memory that the driver reads. The
// platform delivers the interrupt when macOS gives the card an interrupt
// source. A card that the platform gives no source is still owned by the
// driver, and the wait for a fence ends on the entries the card wrote.
//
// The setup is a state machine: the policy says which step comes next, so
// the driver never decides on its own what it may touch. That ordering is
// the point of this file: an earlier version asked the policy whether the
// driver may own the interrupt before the ring existed, and the policy
// rightly said no, so the owner never came up.
//
// Pure policy: no MMIO, no locks, no allocation, no knowledge of the driver
// types. The kernel only applies what this file decides, and the tests here
// decide it without a card.
#include <stdint.h>

namespace rn_navi33 { namespace irq_owner {

// The client and the source of the end-of-pipe interrupt of the compute
// pipe, as Linux names them.
constexpr uint32_t kGfxClientId = 0x14u;   // SOC21_IH_CLIENTID_GRBM_CP
constexpr uint32_t kEopSourceId = 181u;     // GFX_11_0_0__SRCID__CP_EOP_INTERRUPT

// DCN 3.2.1 display client and OTG0 vertical-blank source IDs on SOC21 / Navi 33:
// - SOC21_IH_CLIENTID_DCN = 0x04 (alias SOC15_IH_CLIENTID_DCE = 0x04, soc15_ih_clientid.h)
// - DCN_1_0__SRCID__OTG0_IHC_V_UPDATE_NO_LOCK_INTERRUPT = 0x57 (87, irqsrcs_dcn_1_0.h)
//   (primary DCN vblank/latch IRQ in Linux amdgpu_dm_crtc.c / irq_service_dcn32.c)
// - DCN_1_0__SRCID__DC_D1_OTG_VSTARTUP = 0x3C (60, irqsrcs_dcn_1_0.h)
//   (alternate OTG0 VSTARTUP vblank IRQ in irq_service_dcn32.c)
constexpr uint32_t kDcnClientId = 0x04u;
constexpr uint32_t kDcnOtg0VUpdateNoLockSourceId = 0x57u;
constexpr uint32_t kDcnOtg0VStartupSourceId = 0x3Cu;

// The entry of the ring is 32 bytes: the client, the source and the ring of
// the interrupt in the first word, the timestamp in the next three, and the
// data of the source in the last four (amdgpu_ih_decode_iv_helper).
constexpr uint32_t kEntryBytes = 32u;

// The bit the platform sets in the type of an interrupt source when the
// interrupt is message-signalled (IOPCIDevice.h, kIOInterruptTypePCIMessaged).
// The value is copied here so that the policy needs no driver header.
constexpr uint32_t kTypeMessaged = 0x00010000u;

// The value that stands for "the platform has no interrupt source here".
constexpr uint32_t kTypeNone = 0xffffffffu;

// Why the owner is where it is.
enum class Reason : uint8_t {
    Ready,              // the driver owns the interrupt and the platform delivers it
    NotNavi33,          // this card is not the Navi 33
    NotOptedIn,         // the boot did not ask for the owner
    NoQueue,            // the MES did not map the compute queue
    NoRingMemory,       // no page of the GART window holds the ring
    NoPlatformSource,   // the driver owns it, the platform delivers no interrupt
    ProgramFailed,      // the hardware could not be programmed
};

// What the driver does next. The driver walks these in the order below.
enum class Action : uint8_t {
    Stop,               // the owner cannot be set up; the reason says why
    MapTheRing,         // the page of the GART window that holds the ring
    LookForASource,     // ask the platform for an interrupt source for the card
    ProgramTheHardware, // the ring of the interrupt handler and the pipe
    Done,               // the driver owns the interrupt
};

// What the driver knows about the setup so far.
struct Input {
    bool navi33Card = false;         // this card is the Navi 33
    bool optIn = false;              // rednavi_navi33_irq=1
    bool queueMapped = false;        // the MES mapped the compute queue
    bool ihRingMapped = false;       // a page of the GART window holds the ring
    bool sourceLookedUp = false;     // the platform has been asked for a source
    bool sourceAttached = false;     // the source is attached to the card
    bool hardwareProgrammed = false; // the ring and the pipe are programmed
};

// The next step of the setup.
inline Action nextAction(const Input &i) {
    if (!i.navi33Card || !i.optIn || !i.queueMapped) return Action::Stop;
    if (!i.ihRingMapped) return Action::MapTheRing;
    if (!i.sourceLookedUp) return Action::LookForASource;
    if (!i.hardwareProgrammed) return Action::ProgramTheHardware;
    return Action::Done;
}

// The driver owns the interrupt of the queue: the ring of the interrupt
// handler is programmed and the pipe raises the end-of-pipe interrupt.
inline bool owns(const Input &i) {
    return i.navi33Card && i.optIn && i.queueMapped && i.ihRingMapped && i.hardwareProgrammed;
}

// Why the owner is where it is.
inline Reason reasonFor(const Input &i) {
    if (!i.navi33Card) return Reason::NotNavi33;
    if (!i.optIn) return Reason::NotOptedIn;
    if (!i.queueMapped) return Reason::NoQueue;
    if (!i.ihRingMapped) return Reason::NoRingMemory;
    if (!i.hardwareProgrammed) return Reason::ProgramFailed;
    if (!i.sourceAttached) return Reason::NoPlatformSource;
    return Reason::Ready;
}

// What the platform offers for the card.
enum class Delivery : uint8_t {
    None,        // the platform has no interrupt source for this card
    Messaged,    // a message-signalled interrupt
    Legacy,      // a pin of the card
};

inline Delivery delivery(uint32_t type, bool valid) {
    if (!valid) return Delivery::None;
    if (type & kTypeMessaged) return Delivery::Messaged;
    return Delivery::Legacy;
}

// The source the driver should attach to: the message-signalled one when the
// platform offers it, the first pin otherwise, and none when the platform
// gives the card no interrupt source at all.
inline int chooseSource(const uint32_t *types, int count) {
    int legacy = -1;
    for (int i = 0; i < count; i++) {
        if (types[i] == kTypeNone) continue;
        if (types[i] & kTypeMessaged) return i;
        if (legacy < 0) legacy = i;
    }
    return legacy;
}

// How a wait for a fence is served. With the owner up, the card raises the
// interrupt when the work is done and that ends the wait; the fence word is
// only read to confirm it, and as a fallback for an interrupt that never
// comes.
enum class WaitMode : uint8_t {
    Poll,        // the fence word is read every pollIntervalMs
    Interrupt,   // the hardware interrupt wakes the wait
};

struct WaitPlan {
    WaitMode mode = WaitMode::Poll;
    uint32_t pollIntervalMs = 1;   // the fallback, for a lost interrupt
    bool watchRing = false;        // the entries the card wrote end the wait
    bool watchPlatform = false;    // the interrupt the platform delivered ends the wait
};

inline WaitPlan waitPlan(bool ownerUp, bool platformDelivers) {
    WaitPlan p{};
    if (ownerUp) {
        p.mode = WaitMode::Interrupt;
        p.pollIntervalMs = 10;
        p.watchRing = true;
        p.watchPlatform = platformDelivers;
    }
    return p;
}

// The interrupt selection of the RELEASE_MEM that writes the fence of a job.
//
// Linux asks for the interrupt whenever it emits a driver fence
// (amdgpu_fence.c: flags | AMDGPU_FENCE_FLAG_INT), and
// gfx_v11_0_ring_emit_fence puts that into the packet as INT_SEL 2, "send
// interrupt after write confirm" (cp_pm4_table_data_gfx11.json). The card
// then raises the end-of-pipe interrupt of the pipe, and the entry lands in
// the ring of the interrupt handler.
constexpr uint32_t kIntSelNone = 0u;
constexpr uint32_t kIntSelSendInterruptAfterWriteConfirm = 2u;

// What the fence of a job asks for: nothing without the owner, the interrupt
// with it. A boot that did not ask for the owner keeps the old packet.
inline uint32_t releaseMemIntSel(bool ownerUp) {
    return ownerUp ? kIntSelSendInterruptAfterWriteConfirm : kIntSelNone;
}

// What an entry of the ring carries.
enum class Source : uint8_t {
    Unknown,
    EopInterrupt,
    DcnOtg0VUpdateNoLock,
    DcnOtg0VStartup,
};

inline Source classify(uint32_t clientId, uint32_t sourceId) {
    if (clientId == kGfxClientId && sourceId == kEopSourceId)
        return Source::EopInterrupt;
    if (clientId == kDcnClientId && sourceId == kDcnOtg0VUpdateNoLockSourceId)
        return Source::DcnOtg0VUpdateNoLock;
    if (clientId == kDcnClientId && sourceId == kDcnOtg0VStartupSourceId)
        return Source::DcnOtg0VStartup;
    return Source::Unknown;
}

}}  // namespace rn_navi33::irq_owner
#endif
