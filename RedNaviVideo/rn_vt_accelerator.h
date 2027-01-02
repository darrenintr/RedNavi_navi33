// SPDX-License-Identifier: BSD-3-Clause
#pragma once
#include <IOKit/IOKitLib.h>
#include <stdbool.h>
#include <stdint.h>

static inline bool rn_vt_pci_value(io_registry_entry_t pci, CFStringRef key, uint32_t expected) {
    CFTypeRef value = IORegistryEntryCreateCFProperty(pci, key, kCFAllocatorDefault, 0);
    if (!value) return false;
    bool valid = CFGetTypeID(value) == CFDataGetTypeID() && CFDataGetLength(value) == sizeof(uint32_t);
    uint32_t raw = 0;
    if (valid) CFDataGetBytes(value, CFRangeMake(0, sizeof(raw)), (UInt8 *)&raw);
    CFRelease(value);
    return valid && CFSwapInt32LittleToHost(raw) == expected;
}

// RADV opens RedNaviProbe, whereas Metal reports the RedNaviAccel2 entry.
// Advertise a GPU ID only when both services identify the same PCI device.
static inline io_service_t rn_vt_unique_service(const char *name) {
    io_iterator_t it = IO_OBJECT_NULL;
    if (IOServiceGetMatchingServices(kIOMainPortDefault, IOServiceMatching(name), &it) != KERN_SUCCESS)
        return IO_OBJECT_NULL;
    io_service_t first = IOIteratorNext(it);
    io_service_t extra = IOIteratorNext(it);
    if (extra || !IOIteratorIsValid(it)) {
        if (extra) IOObjectRelease(extra);
        if (first) IOObjectRelease(first);
        first = IO_OBJECT_NULL;
    }
    IOObjectRelease(it);
    return first;
}

static inline uint64_t rn_vt_paired_accelerator(bool requireRX7600) {
    io_service_t probe = rn_vt_unique_service("RedNaviProbe"), gpu = rn_vt_unique_service("RedNaviAccel2");
    io_registry_entry_t a = IO_OBJECT_NULL, b = IO_OBJECT_NULL;
    uint64_t rid = 0;
    if (probe && gpu &&
        IORegistryEntryGetParentEntry(probe, kIOServicePlane, &a) == KERN_SUCCESS &&
        IORegistryEntryGetParentEntry(gpu, kIOServicePlane, &b) == KERN_SUCCESS &&
        IOObjectIsEqualTo(a, b) && IOObjectConformsTo(a, "IOPCIDevice") &&
        (!requireRX7600 || (rn_vt_pci_value(a, CFSTR("vendor-id"), 0x1002) &&
                            rn_vt_pci_value(a, CFSTR("device-id"), 0x7480)))) {
        if (IORegistryEntryGetRegistryEntryID(gpu, &rid) != KERN_SUCCESS) rid = 0;
    }
    if (a) IOObjectRelease(a);
    if (b) IOObjectRelease(b);
    if (probe) IOObjectRelease(probe);
    if (gpu) IOObjectRelease(gpu);
    return rid;
}
