"""Host source checks of the Navi 33 watchdog and DMA quarantine gates."""
from pathlib import Path
import unittest


ROOT = Path(__file__).resolve().parents[2]
KERN = ROOT / "RedNavi/kern_probe.cpp"
POLICY = ROOT / "RedNavi/rn_queue_hang_policy.h"


class QueueHangGateSourceTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.source = KERN.read_text(encoding="utf-8")

    def case(self, start, end):
        head = self.source.index(start)
        return self.source[head:self.source.index(end, head)]

    def test_policy_header_is_included(self):
        self.assertIn('#include "rn_queue_hang_policy.h"', self.source)

    def test_wait_seq_consults_the_policy(self):
        block = self.case("case RN_UC_WAIT_SEQ:", "case RN_UC_PRESENT:")
        self.assertIn("rn_queue_hang::inspect", block)
        self.assertIn("watchdogTimedOut && !o->reached ? kIOReturnTimeout", block)

    def test_wait_seq_resets_only_where_the_policy_allows_it(self):
        block = self.case("case RN_UC_WAIT_SEQ:", "case RN_UC_PRESENT:")
        hang = block[block.index("if (!hangChecked && elapsedMs >= gpuOwner->hangMs"):]
        branch = hang[hang.index("Action::ReportTimeout"):hang.index("uint32_t info[4]")]
        self.assertIn("dmaStalled = true;", branch)
        self.assertIn("break;", branch)
        self.assertNotIn("rn_navi33_mes_reset(", block)
        self.assertNotIn("markWorkLost", block)

    def test_busy_close_retains_maps_and_blocks_vmid_eviction(self):
        close = self.case("void freeAll(bool gpuIdle)", "uint32_t fenceNow()")
        self.assertLess(close.index("(gpuIdle || !gpuOwner->navi33Card)"), close.index("unmapSlot(i)"))
        self.assertIn("vmFree(releaseSlot, !gpuIdle)", close)
        release = self.case("bool RedNaviProbe::navi33VmGive", "bool RedNaviProbe::registerClientLocked")
        self.assertLess(release.index("if (!forceTaint"), release.index("rn_navi33_vm_bind("))
        self.assertIn("navi33VmMux.taintHwVmid", release)
        self.assertIn("navi33VmPoolPages.quarantine", release)
        bind = self.case("RedNaviProbe::VmBindStatus RedNaviProbe::navi33VmBindForSubmit", "bool RedNaviProbe::navi33VmMap")
        self.assertIn("return c && c->gpuIdleLocked();", bind)

    def test_client_close_drains_active_waits(self):
        block = self.case("IOReturn clientClose()", "IOReturn clientMemoryForType(")
        self.assertIn("closing = true;", block)
        self.assertIn("IOLockWakeup(lock, &waitEvent, false);", block)
        self.assertIn("while (activeWaits > 0) IOLockSleep(lock, &activeWaits, THREAD_UNINT);", block)
        self.assertIn("gpuIdleLocked()", block)
        self.assertLess(block.index("while (activeWaits > 0)"), block.index("gpuIdleLocked()"))
        self.assertLess(block.index("gpuIdleLocked()"), block.index("freeAll(gpuIdle);"))

    def test_closed_navi33_producer_needs_a_real_fence_to_signal(self):
        close = self.case("void freeAll(bool gpuIdle)", "uint32_t fenceNow()")
        self.assertLess(close.index("retireSharedWork();"), close.index("unregisterClientLocked("))
        retire = self.case("void retireSharedWork()", "void dropSharedSyncRef(")
        self.assertIn("s.binSignaled = reached(s.binSeq);", retire)
        self.assertIn("reached(pending.seq)", retire)
        foreign = self.case("bool RedNaviProbe::foreignReached", "void RedNaviProbe::releaseAllSharedSurfaces")
        self.assertIn("return !navi33Card;", foreign)

    def test_explicit_navi33_reset_requires_a_drained_compute_queue(self):
        block = self.case("case RN_UC_QUEUE_RESET:", "case RN_UC_DIAG:")
        reset = block.index("rn_navi33_mes_reset(")
        for guard in ("!admin", "RN_UC_RESET_UNSUPPORTED", "navi33UnconfirmedDmaOnClose",
                      "client->reached(client->seqSubmitted)", "if (!drained)"):
            self.assertLess(block.index(guard), reset)
        self.assertLess(reset, block.index("resetQueue("))
        self.assertIn("else if (reset.step != 0) gpuOwner->navi33MesResetFailed = true;", block)

    def test_shared_surface_lab_gates_both_operations_and_unpublishes_quarantined_bos(self):
        for start, end, operation in (
            ("case RN_UC_SHARED_SURFACE:", "case RN_UC_SMU_TELEMETRY:", "handleSharedSurface("),
            ("if ((in.address & RN_SHARED_SURFACE_HOST_TAG)", "if (!gpuOwner->navi33Card || !gpuOwner->navi33HostImportEnabled",
             "importNavi33SharedSurfaceBo("),
        ):
            block = self.case(start, end)
            self.assertLess(block.index("!gpuOwner->navi33SharedSurfaceLabEnabled"), block.index(operation))
            self.assertLess(block.index("!admin"), block.index(operation))
        quarantine = self.case("void RedNaviProbe::quarantineBoLocked", "void RedNaviProbe::destroyBoLocked")
        self.assertIn("sharedSurfaces.dropSlot(", quarantine)
        importer = self.case("int RedNaviProbe::importNavi33SharedSurfaceBo", "IOReturn RedNaviProbe::exportBo")
        self.assertIn("bos[idx].quarantined", importer)

    def test_shared_surface_v2_enforces_backing_proof_grants_and_owner_teardown(self):
        surf = self.case("case RN_UC_SHARED_SURFACE:", "case RN_UC_SMU_TELEMETRY:")
        v2_call = surf.index("handleSharedSurfaceV2(")
        for guard in ("!gpuOwner->navi33SharedSurfaceEnabled", "current_task() != importTask",
                      "resolveSharedSurfaceBackingProof("):
            self.assertLess(surf.index(guard), v2_call)

        imp = self.case("if ((in.address & RN_SHARED_SURFACE_HOST_TAG)",
                        "if (!gpuOwner->navi33Card || !gpuOwner->navi33HostImportEnabled")
        grant_call = imp.index("importNavi33SharedSurfaceGrant(")
        for guard in ("current_task() != importTask", "GrantTable::isGrantToken",
                      "!gpuOwner->navi33SharedSurfaceEnabled", "sharedGrants->lookup("):
            self.assertLess(imp.index(guard), grant_call)
        self.assertIn("sharedGrants->revokeByToken(", imp)

        caps = self.case("case RN_UC_CAPS:", "case RN_UC_BO_EXPORT:")
        self.assertIn("RN_CAP_SHARED_SURFACE", caps)
        self.assertIn("navi33SharedSurfaceEnabled", caps)

        grant_impl = self.case("int RedNaviProbe::importNavi33SharedSurfaceGrant",
                               "IOReturn RedNaviProbe::handleSharedSurface(")
        self.assertIn("bos[idx].quarantined", grant_impl)
        self.assertIn("idx != expectedBoIdx", grant_impl)

        close = self.case("void freeAll(bool gpuIdle)", "uint32_t fenceNow()")
        self.assertIn("sharedGrants->clear()", close)
        self.assertIn("releaseSharedSurfacesForOwner(ownerTag)", close)

    def test_privileged_selectors_enforce_display_and_admin_authority(self):
        bo_create = self.case("case RN_UC_BO_CREATE:", "case RN_UC_BO_IMPORT_HOST:")
        self.assertLess(bo_create.index("scanoutAccessPermitted(this)"), bo_create.index("createScanoutBo("))

        present = self.case("case RN_UC_PRESENT:", "case RN_UC_DCN_ACQUIRE:")
        self.assertLess(present.index("scanoutAccessPermitted(this)"), present.index("gpuOwner->present("))

        vram_peek = self.case("case RN_UC_VRAM_PEEK:", "case RN_UC_BO_WAIT:")
        self.assertLess(vram_peek.index("mayUseAdminDiagnostic(admin)"), vram_peek.index("vramRead("))

        fb_override = self.case("case RN_UC_FB_OVERRIDE:", "case RN_UC_QUEUE_RESET:")
        self.assertLess(fb_override.index("mayUseAdminDiagnostic(admin)"), fb_override.index("attr-override"))

        diag = self.case("case RN_UC_DIAG:", "case RN_UC_DCN_LAB:")
        self.assertIn("req->flags & ~RN_UC_DIAG_CLEAR_FAULT", diag)
        self.assertLess(diag.index("mayUseAdminDiagnostic(admin)"), diag.index("rn_vm_clear_fault("))

        va_unmap = self.case("case RN_UC_VA_UNMAP:", "case RN_UC_INFO_QUERY:")
        # Removing a mapping waits for every submitted sequence to retire, which covers the stalled-DMA case too.
        self.assertLess(va_unmap.index("waitForMappingRetirementLocked()"), va_unmap.index("unmapSlot("))

    def test_syncobj_wait_hooks_hang_snapshot_and_policy_gated_reset(self):
        wait = self.case("case RN_UC_SYNCOBJ_WAIT:", "case RN_UC_SYNCOBJ_RESET:")
        self.assertIn("checkSyncobjWaitHang(", wait)
        self.assertIn("syncStall.reset();", wait)

        helper = self.case("IOReturn checkSyncobjWaitHang(", "void wakeWaiters()")
        self.assertIn("logGpuHangSnapshot(", helper)
        self.assertIn("rn_queue_hang::inspect", helper)
        branch = helper[helper.index("Action::ReportTimeout"):helper.index("uint32_t info[4]")]
        self.assertIn("dmaStalled = true;", branch)
        self.assertIn("publishNavi33QueueStall(", branch)
        self.assertIn("resetNavi33Ring(", helper)

        mtl = (ROOT / "RedNaviMTL/compute.m").read_text(encoding="utf-8")
        report_start = mtl.index("static void rn_hang_report(")
        report_end = mtl.index("static rn_vk_image *rn_display_vram_get", report_start)
        report = mtl[report_start:report_end]
        self.assertIn('"/private/var/tmp"', report)
        self.assertIn("os_log_fault(", report)
        self.assertIn("rn_hang_summary(", report)

    def test_policy_header_has_no_driver_dependency(self):
        text = POLICY.read_text(encoding="utf-8")
        for forbidden in ("IOKit", "IOService", "kern_probe", "gfx11.h"):
            self.assertNotIn(forbidden, text, msg=forbidden)


if __name__ == "__main__":
    unittest.main()
