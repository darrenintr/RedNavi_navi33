// SPDX-License-Identifier: BSD-3-Clause
#ifndef REDNAVI_NAVI33_NATIVE_COMPUTE_DMA_H
#define REDNAVI_NAVI33_NATIVE_COMPUTE_DMA_H

#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODMACommand.h>
#include "gfx11.h"
#include "rn_dma_pages.h"

// Actual retained system-memory backing for the native MES queues and one
// compute dispatch. The PSP allocations occupy GART pages 0..324; this owner
// uses 512..691 and never clears or repoints the earlier mappings.
class RNNativeComputeDma {
public:
    static constexpr uint64_t kBytes = 0xb4000ull;
    static constexpr uint32_t kPages = kBytes / 4096u;
    static constexpr uint32_t kFirstGartPage = 512u;
    // The buffer the GPU writes its result into. It has a page of its own,
    // right after the workspace, and a user process maps it and reads what
    // the GPU left there: the way a Mesa backend reads a buffer back.
    static constexpr uint32_t kOutBytes = 4096u;
    static constexpr uint32_t kOutPage = kFirstGartPage + kPages;
    IOBufferMemoryDescriptor *buffer {nullptr};
    IODMACommand *command {nullptr};
    uint64_t pages[kPages] {};
    uint64_t gpuBase {0};
    uint32_t mappingError {0};
    uint32_t badPte {0xffffffffu};
    int mmhubFlush {-1};
    bool prepared {false};
    bool exposed {false};
    bool mapped {false};

    // The user-visible output buffer: its own allocation, its own DMA
    // mapping, one GART page.
    IOBufferMemoryDescriptor *outBuffer {nullptr};
    IODMACommand *outCommand {nullptr};
    uint64_t outBus {0};
    uint64_t outGpuVa {0};
    void *outCpu {nullptr};
    uint32_t outMappingError {0};
    uint32_t outBadPte {0xffffffffu};
    bool outReady {false};

    RNNativeComputeDma() = default;
    RNNativeComputeDma(const RNNativeComputeDma &) = delete;
    RNNativeComputeDma &operator=(const RNNativeComputeDma &) = delete;
    ~RNNativeComputeDma() { release(); }

    void release() {
        // Once any PTE is published, a failed invalidation or queue start
        // can leave GPU references. Retain both mappings until reboot.
        if (exposed) return;
        if (command) {
            command->clearMemoryDescriptor();
            command->release();
            command = nullptr;
        }
        if (buffer) { buffer->release(); buffer = nullptr; }
        if (outCommand) {
            outCommand->clearMemoryDescriptor();
            outCommand->release();
            outCommand = nullptr;
        }
        if (outBuffer) { outBuffer->release(); outBuffer = nullptr; }
        outCpu = nullptr;
        prepared = false;
    }

    // One host allocation with its DMA mapping: the memory descriptor, the
    // command and the bus address of every page. The same specification the
    // proven host buffer path uses: the length comes from the memory
    // descriptor, the address width is the GMC11 DMA width (not the GPU
    // virtual address width).
    static bool allocDma(IOBufferMemoryDescriptor *&buffer, IODMACommand *&command,
                          uint64_t *bus, uint64_t bytes, uint32_t pages,
                          uint32_t *error) {
        buffer = IOBufferMemoryDescriptor::inTaskWithOptions(
            kernel_task, kIODirectionInOut, bytes, 4096);
        if (!buffer || !buffer->getBytesNoCopy()) {
            if (buffer) { buffer->release(); buffer = nullptr; }
            return false;
        }
        memset(buffer->getBytesNoCopy(), 0, bytes);
        command = IODMACommand::withSpecification(kIODMACommandOutputHost64,
            rn_dma::kGmc11DmaAddressBits, 0, IODMACommand::kMapped,
            0, 4096, nullptr, nullptr);
        if (!command || command->setMemoryDescriptor(buffer) != kIOReturnSuccess) {
            if (command) { command->release(); command = nullptr; }
            buffer->release();
            buffer = nullptr;
            return false;
        }
        const auto result = rn_dma::collectPages<IODMACommand::Segment64>(
            bus, pages, bytes,
            [command](uint64_t *offset, IODMACommand::Segment64 *segments,
                      uint32_t *count) {
                UInt64 dmaOffset = *offset;
                UInt32 dmaCount = *count;
                const IOReturn rc = command->genIOVMSegments(
                    &dmaOffset, segments, &dmaCount);
                *offset = dmaOffset;
                *count = dmaCount;
                return rc == kIOReturnSuccess;
            });
        *error = static_cast<uint32_t>(result.error);
        if (!result.ok() || result.pageCount != pages || result.bytes != bytes) {
            command->clearMemoryDescriptor();
            command->release();
            command = nullptr;
            buffer->release();
            buffer = nullptr;
            return false;
        }
        return true;
    }

    bool prepare() {
        if (prepared) return true;
        if (exposed) return false;
        release();
        if (!allocDma(buffer, command, pages, kBytes, kPages, &mappingError)) {
            return false;
        }
        // The output buffer is prepared with the workspace: both are mapped
        // before the invalidation that follows, so the hub sees both.
        uint64_t outPages[1] = {0};
        if (!allocDma(outBuffer, outCommand, outPages, kOutBytes, 1u,
                      &outMappingError)) {
            release();
            return false;
        }
        outBus = outPages[0];
        outCpu = outBuffer->getBytesNoCopy();
        prepared = true;
        return true;
    }

    bool mapGart(rn_device *device, const rn_gmc &gmc) {
        if (!device || !prepared || exposed || gmc.gart_end < gmc.gart_start)
            return false;
        const uint64_t offset = static_cast<uint64_t>(kFirstGartPage) * 4096u;
        if (gmc.gart_end - gmc.gart_start < offset + kBytes - 1u) return false;
        gpuBase = gmc.gart_start + offset;
        exposed = true;
        for (uint32_t page = 0; page < kPages; ++page)
            rn_gart_map_page(device, &gmc, kFirstGartPage + page, pages[page]);
        for (uint32_t page = 0; page < kPages; ++page) {
            if (rn_gart_read_pte(device, &gmc, kFirstGartPage + page) !=
                rn_system_pte(pages[page])) {
                badPte = page;
                return false;
            }
        }
        // The output buffer gets the page right after the workspace, in the
        // same window and the same page table.
        const uint64_t outOffset = static_cast<uint64_t>(kOutPage) * 4096u;
        if (gmc.gart_end - gmc.gart_start < outOffset + kOutBytes - 1u) {
            outBadPte = kOutPage;
            return false;
        }
        outGpuVa = gmc.gart_start + outOffset;
        rn_gart_map_page(device, &gmc, kOutPage, outBus);
        if (rn_gart_read_pte(device, &gmc, kOutPage) != rn_system_pte(outBus)) {
            outBadPte = kOutPage;
            return false;
        }
        outReady = true;
        // GC/GFXHUB is brought up later, after observed RLC boot completion.
        mmhubFlush = rn_mmhub_gart_flush(device);
        mapped = mmhubFlush == 0;
        return mapped;
    }

    rn_mes::Workspace workspace() const {
        if (!mapped || !buffer) return {};
        return rn_mes::Workspace::host(rn_mes::GpuVa(gpuBase),
                                      buffer->getBytesNoCopy(), kBytes);
    }
};
#endif
