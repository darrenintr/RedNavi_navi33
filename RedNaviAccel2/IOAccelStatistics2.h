// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors

// IOAccelStatistics2 as a third-party subclass has to see it: parent OSObject, 104 bytes
// (docs/logs/accel_first_load.txt), 48 vtable slots verified from this Mac's
// /System/Library/KernelCollections/SystemKernelExtensions.kc via tools/accel_vtable.py.
// Clean-room declaration from exported symbol names and vtable slot order only.
#pragma once
#include <IOKit/IOService.h>
#include <libkern/c++/OSDictionary.h>

class IOGraphicsAccelerator2;

class IOAccelStatistics2 : public OSObject {
    OSDeclareAbstractStructors(IOAccelStatistics2)
public:
    // 16 bytes of OSObject, then 88 bytes of family members = 104 bytes total.
    uint8_t rn_pad_IOAccelStatistics2[88];
    // IOAccelStatistics2 overrides OSObject::free() (slot 18, exported symbol); declared so
    // a subclass's vtable points at IOAccelStatistics2::free() rather than OSObject::free().
    void free() APPLE_KEXT_OVERRIDE;
    virtual bool init(IOGraphicsAccelerator2*);   // slot 35
    virtual void writePerformanceStats(OSDictionary*, bool);   // slot 36
    virtual void writeInternalStats(OSDictionary*, bool);   // slot 37
    virtual void setupIOReporters();   // slot 38
    virtual void setupChannels();   // slot 39
    virtual IOReturn configureReport(IOReportChannelList*, unsigned int, void*, void*);   // slot 40
    virtual IOReturn updateReport(IOReportChannelList*, unsigned int, void*, void*);   // slot 41
    virtual void _RESERVEDIOAccelStatistics0();   // slot 42
    virtual void _RESERVEDIOAccelStatistics1();   // slot 43
    virtual void _RESERVEDIOAccelStatistics2();   // slot 44
    virtual void _RESERVEDIOAccelStatistics3();   // slot 45
    virtual void _RESERVEDIOAccelStatistics4();   // slot 46
    virtual void _RESERVEDIOAccelStatistics5();   // slot 47
};
static_assert(sizeof(IOAccelStatistics2) == 104, "IOAccelStatistics2 is 104 bytes in the registry");
