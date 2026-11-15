# Navi 33 framebuffer implementation plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Give the RX 7600 (Navi 33) an IOFramebuffer of our own, so that the display of the machine is ours and not the `IONDRVFramebuffer` of the system.

**Architecture:** IOKit gives a provider one client per match category, and the framebuffer of the system (`IONDRVSupport`) takes the `IOFramebuffer` category on a display controller with a probe score of 20000 (docs/TEST_MACHINES.md). A second personality with the same category and a score of 30000 takes the slot instead, and the stock framebuffer is never created. The new personality is a small class of its own (`RedNaviFbSlot`) that does nothing but mark the PCI device; the probe (`RedNaviProbe`) reads that marker and only then publishes the properties `RedNaviFB` matches on (`fb-modes`, `fb-current-mode`, `fb-refresh` and, last, `rednavi-fb-ready`). The geometry and the timing of the head are the ones checkpoint 0.0.113 already publishes from the registers of the display engine.

**Tech Stack:** C++17 kernel extensions (MacKernelSDK), IOKit personalities, Python-free host tests in `tests/host/`.

## Global Constraints

- Code, comments, docs and commit messages are in English, in plain prose.
- The kext version number is an independent counter and goes up by one only when the kext source changes.
- `rednavi_navi33_fb=1` is the only switch that turns this on: without it the class returns NULL from `probe()` and the behaviour of the machine is exactly what it is today.
- The UAPI stays at 14. `AUTOLOAD_RLC` stays off by default; build with `NAVI33_RLC_AUTOLOAD_UNSAFE=1`.
- Never run `make clean`.
- The probe may only publish the framebuffer when the slot of the card is ours: otherwise the framebuffer of the system would be there as well and the desktop would go to the wrong one.
- The mode list of the framebuffer kext is four 32-bit words per mode: width, height, refresh, probe index. The probe and the framebuffer kext must agree on this, so the layout lives in one header that both read.

---

### Task 1: The rules of the framebuffer, in one header

**Files:**
- Create: `RedNavi/navi33_fb.h`
- Create: `tests/host/navi33_fb_test.cpp`
- Modify: `Makefile` (the `test` target)

**Interfaces:**
- Consumes: nothing.
- Produces: `rn_navi33::fb::Mode` (four `uint32_t`: `w`, `h`, `refresh`, `probeIndex`), `rn_navi33::fb::PublishReason` (`kPublishOk`, `kPublishNotNavi33`, `kPublishNotAsked`, `kPublishNoSlot`, `kPublishNoGeometry`) and `rn_navi33::fb::decide(bool navi33Card, bool asked, bool slotTaken, bool geometryKnown)`.

- [ ] **Step 1: Write the failing test**

```cpp
// tests/host/navi33_fb_test.cpp
#include "navi33_fb.h"
#include <cstdio>

static int failures = 0;
static void check(bool ok, const char *what) {
    if (!ok) { std::printf("FAIL %s\n", what); failures++; }
}

int main() {
    using rn_navi33::fb::*;
    check(sizeof(Mode) == 16, "a mode is sixteen bytes");
    check(decide(true, true, true, true) == kPublishOk, "everything in place publishes");
    check(decide(false, true, true, true) == kPublishNotNavi33, "another card does not publish");
    check(decide(true, false, true, true) == kPublishNotAsked, "without the switch nothing is published");
    check(decide(true, true, false, true) == kPublishNoSlot, "without the slot nothing is published");
    check(decide(true, true, true, false) == kPublishNoGeometry, "without the geometry nothing is published");
    if (failures) { std::printf("%d failures\n", failures); return 1; }
    std::printf("navi33_fb_test: ok\n");
    return 0;
}
```

- [ ] **Step 2: Run the test to verify it fails**

Run: `c++ -std=c++17 -Wall -Wextra -Werror -pedantic -IRedNavi tests/host/navi33_fb_test.cpp -o build/navi33_fb_test`
Expected: FAIL, `navi33_fb.h: No such file or directory`.

- [ ] **Step 3: Write the header**

```cpp
// RedNavi/navi33_fb.h
#ifndef RN_NAVI33_FB_H
#define RN_NAVI33_FB_H

#include <stdint.h>

namespace rn_navi33 {
namespace fb {

// One mode of the mode list, as the framebuffer kext reads it: the size of the picture, its refresh rate in
// hertz, and the index of the mode in the list of the probe (that index is what a mode change asks for).
struct Mode {
    uint32_t w;
    uint32_t h;
    uint32_t refresh;
    uint32_t probeIndex;
};
static_assert(sizeof(Mode) == 16, "the mode list is read as sixteen bytes per mode");

// Why the framebuffer of the card is or is not published.
enum PublishReason : uint32_t {
    kPublishOk = 0,          // it is published
    kPublishNotNavi33 = 1,   // this is not the card the project is about
    kPublishNotAsked = 2,    // the operator did not ask for it (boot-arg rednavi_navi33_fb=1)
    kPublishNoSlot = 3,      // the framebuffer slot of the card is not ours: the framebuffer of the system would be there as well
    kPublishNoGeometry = 4,  // the geometry of the scanout is not known yet
};

// Whether the framebuffer of this card may be published, and why not when it may not.
inline PublishReason decide(bool navi33Card, bool asked, bool slotTaken, bool geometryKnown) {
    if (!navi33Card) return kPublishNotNavi33;
    if (!asked) return kPublishNotAsked;
    if (!slotTaken) return kPublishNoSlot;
    if (!geometryKnown) return kPublishNoGeometry;
    return kPublishOk;
}

} // namespace fb
} // namespace rn_navi33

#endif
```

- [ ] **Step 4: Run the test to verify it passes**

Run: `c++ -std=c++17 -Wall -Wextra -Werror -pedantic -IRedNavi tests/host/navi33_fb_test.cpp -o build/navi33_fb_test && ./build/navi33_fb_test`
Expected: `navi33_fb_test: ok`.

- [ ] **Step 5: Add the test to the Makefile**

In the `test` target, after the `navi33_facts_test` rule:

```make
	$(HOST_CXX) -std=c++17 -Wall -Wextra -Werror -pedantic -IRedNavi tests/host/navi33_fb_test.cpp -o build/navi33_fb_test
	./build/navi33_fb_test
```

- [ ] **Step 6: Commit**

```bash
git add RedNavi/navi33_fb.h tests/host/navi33_fb_test.cpp Makefile
git commit -m "Put the rules of the Navi 33 framebuffer in one header"
```

---

### Task 2: The class that takes the framebuffer slot

**Files:**
- Modify: `RedNavi/kern_probe.cpp` (new class after `OSDefineMetaClassAndStructors(RedNaviProbe, IOService)`, line 1053)
- Modify: `RedNaviP4/Info.plist.in` (a second personality)

**Interfaces:**
- Consumes: nothing from task 1.
- Produces: the class `RedNaviFbSlot` and the property `rednavi-fb-slot` (an `OSBoolean`) on the PCI device, and the platform function `rednavi-fb-ready` on the probe.

- [ ] **Step 1: Add the class to the probe source**

```cpp
// The framebuffer slot of a card (checkpoint 0.0.117). IOKit gives a provider one client per match category,
// and the framebuffer of the system takes the IOFramebuffer category on a display controller with a probe score
// of 20000. A driver that asks for the same category with a higher score takes the slot instead, and the
// framebuffer of the system is never created (docs/TEST_MACHINES.md). This class does nothing else: it marks
// the PCI device, so that the probe knows the slot is ours before it publishes the properties the framebuffer
// kext matches on. Without the boot-arg rednavi_navi33_fb=1 it does not attach at all.
class RedNaviFbSlot : public IOService {
    OSDeclareDefaultStructors(RedNaviFbSlot)

public:
    IOService *probe(IOService *provider) APPLE_KEXT_OVERRIDE;
    bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(RedNaviFbSlot, IOService)

IOService *RedNaviFbSlot::probe(IOService *provider) {
    uint32_t arg = 0;
    if (!PE_parse_boot_argn("rednavi_navi33_fb", &arg, sizeof(arg)) || arg != 1) {
        IOLog("RedNavi: the framebuffer slot is left to the system (boot-arg rednavi_navi33_fb=1 takes it)\n");
        return nullptr;
    }
    IOPCIDevice *pci = OSDynamicCast(IOPCIDevice, provider);
    if (!pci) return nullptr;
    if (pci->configRead16(kIOPCIConfigVendorID) != 0x1002u ||
        pci->configRead16(kIOPCIConfigDeviceID) != 0x7480u) {
        IOLog("RedNavi: the framebuffer slot is left to the system (this is not the card of this project)\n");
        return nullptr;
    }
    return this;
}

bool RedNaviFbSlot::start(IOService *provider) {
    if (provider) provider->setProperty("rednavi-fb-slot", kOSBooleanTrue);
    IOLog("RedNavi: the framebuffer slot of this card is ours\n");
    // The probe publishes the properties of the framebuffer when it has read the geometry of the scanout.
    // If it has read it already, ask it to publish now; if not, it will do that on its own.
    if (provider) {
        OSIterator *kids = provider->getChildIterator(gIOServicePlane);
        OSObject *o;
        while (kids && (o = kids->getNextObject())) {
            IOService *child = OSDynamicCast(IOService, o);
            if (child && child->metaCast("RedNaviProbe")) {
                child->callPlatformFunction("rednavi-fb-ready", false, nullptr, nullptr, nullptr, nullptr);
                break;
            }
        }
        if (kids) kids->release();
    }
    return IOService::start(provider);
}
```

- [ ] **Step 2: Add the personality**

In `RedNaviP4/Info.plist.in`, inside `IOKitPersonalities`:

```xml
	<key>RedNaviFbSlot</key>
	<dict>
		<key>CFBundleIdentifier</key>
		<string>org.rednavi.Navi33P4</string>
		<key>IOClass</key>
		<string>RedNaviFbSlot</string>
		<key>IOProviderClass</key>
		<string>IOPCIDevice</string>
		<key>IOPCIPrimaryMatch</key>
		<string>0x74801002</string>
		<key>IOMatchCategory</key>
		<string>IOFramebuffer</string>
		<key>IOProbeScore</key>
		<integer>30000</integer>
	</dict>
```

- [ ] **Step 3: Build and check for unresolved symbols**

Run: `make NAVI33_RLC_AUTOLOAD_UNSAFE=1 navi33-p4`
Expected: `built build/Release/RedNaviNavi33P4.kext`, and the `nm -u` check in the Makefile passes.

- [ ] **Step 4: Commit**

```bash
git add RedNavi/kern_probe.cpp RedNaviP4/Info.plist.in
git commit -m "Take the framebuffer slot of the Navi 33"
```

---

### Task 3: The probe publishes the framebuffer of the card

**Files:**
- Modify: `RedNavi/kern_probe.cpp` (the declaration in the class, the definition after `publishScanoutGeometry`, the call in `publishScanoutGeometry`, and `callPlatformFunction`)

**Interfaces:**
- Consumes: `rn_navi33::fb::decide` and `rn_navi33::fb::Mode` from task 1, and the property `rednavi-fb-slot` from task 2.
- Produces: the properties `fb-modes`, `fb-current-mode`, `fb-refresh` and `rednavi-fb-ready` on the probe.

- [ ] **Step 1: Declare the method in the class**

Next to `void publishScanoutGeometry();` (line 689):

```cpp
    void publishNavi33Framebuffer();     // the properties the framebuffer kext matches on (checkpoint 0.0.117)
```

- [ ] **Step 2: Write the method**

After `publishScanoutGeometry()` (line 5371):

```cpp
// The properties the framebuffer kext matches on (checkpoint 0.0.117). This card has one mode: the one the
// pipe is lit for, which was read from the registers of the display engine. The framebuffer is published only
// when the framebuffer slot of the card is ours (the marker is set by the class that took the slot): without
// it the framebuffer of the system would be there as well, and the desktop would go to the wrong one.
void RedNaviProbe::publishNavi33Framebuffer() {
    uint32_t asked = 0;
    const bool isAsked = PE_parse_boot_argn("rednavi_navi33_fb", &asked, sizeof(asked)) && asked == 1;
    IOService *pciDevice = getProvider();
    const bool slotTaken = pciDevice && pciDevice->getProperty("rednavi-fb-slot") != nullptr;
    const bool geometryKnown = liveSurface.valid && liveTiming.valid;
    const rn_navi33::fb::PublishReason reason =
        rn_navi33::fb::decide(navi33Card, isAsked, slotTaken, geometryKnown);
    if (reason != rn_navi33::fb::kPublishOk) {
        IOLog("RedNavi: the framebuffer of this card is not published (reason %u)\n", static_cast<uint32_t>(reason));
        return;
    }
    const rn_navi33::fb::Mode list[1] = {{liveSurface.width, liveSurface.height, liveTiming.refreshHz, 0}};
    OSData *d = OSData::withBytes(list, sizeof(list));
    if (d) { setProperty("fb-modes", d); d->release(); }
    setProperty("fb-current-mode", static_cast<uint64_t>(0), 32);
    setProperty("fb-refresh", liveTiming.refreshHz, 32);
    fbReady = true;
    setProperty("rednavi-fb-ready", kOSBooleanTrue);
    IOLog("RedNavi: the framebuffer of this card is ours: %ux%u at %u Hz\n",
          liveSurface.width, liveSurface.height, liveTiming.refreshHz);
}
```

- [ ] **Step 3: Call it when the geometry is published**

At the end of `publishScanoutGeometry()`, after the `IOLog` of the geometry:

```cpp
    publishNavi33Framebuffer();
```

- [ ] **Step 4: Answer the platform function of the slot**

In `callPlatformFunction` (line 2652), before the mode change:

```cpp
    if (name && name->isEqualTo("rednavi-fb-ready")) { publishNavi33Framebuffer(); return kIOReturnSuccess; }
```

- [ ] **Step 5: Add the include**

Next to the other local includes (line 113): `#include "navi33_fb.h"`.

- [ ] **Step 6: Build and check for unresolved symbols**

Run: `make NAVI33_RLC_AUTOLOAD_UNSAFE=1 navi33-p4`
Expected: `built build/Release/RedNaviNavi33P4.kext`.

- [ ] **Step 7: Commit**

```bash
git add RedNavi/kern_probe.cpp
git commit -m "Publish the framebuffer of the Navi 33 when the slot is ours"
```

---

### Task 4: The framebuffer kext on this card

**Files:**
- Modify: `RedNaviFB/kern_fb.cpp` (the mode list type, the removal of the stock framebuffer)
- Modify: `Makefile` (the include path and the dependency of the framebuffer object)

**Interfaces:**
- Consumes: `rn_navi33::fb::Mode` from task 1 and the property `rednavi-fb-slot` from task 2.
- Produces: the framebuffer of the card, with one mode, the live geometry and the live timing.

- [ ] **Step 1: Use the shared mode type**

In `RedNaviFB/kern_fb.cpp`, replace the local mode structure:

```cpp
    struct ModeEntry { uint32_t w, h, refresh, probeIndex; };
    ModeEntry modes[kRNFbMaxModes] {};
```

with

```cpp
    using rn_navi33::fb::Mode;
    Mode modes[kRNFbMaxModes] {};
```

and add `#include "navi33_fb.h"` next to the other includes. The rest of the class keeps the name `ModeEntry` out of the way by using `Mode` in the three places it appears (`modes[]`, `getInformationForDisplayMode`, `getPixelInformation`).

- [ ] **Step 2: Leave the stock framebuffer alone when the slot is ours**

In `removeBootFramebuffer`, right after the `kill` boot-arg is read:

```cpp
        // The framebuffer slot of this card is ours (checkpoint 0.0.117): the framebuffer of the system was
        // never created, and there is nothing to remove.
        IOService *pci = probe ? probe->getProvider() : nullptr;
        if (pci && pci->getProperty("rednavi-fb-slot")) {
            setProperty("boot-fb-removal", "the framebuffer slot of this card is ours, nothing to remove");
            return 0;
        }
```

- [ ] **Step 3: Give the compiler the path to the header**

In the Makefile, add `-IRedNavi` to `CXXFLAGS`, and make the framebuffer object depend on the header:

```make
$(OUT)/fb_kern_fb.o: RedNaviFB/kern_fb.cpp RedNavi/navi33_fb.h
```

- [ ] **Step 4: Build and check for unresolved symbols**

Run: `make NAVI33_RLC_AUTOLOAD_UNSAFE=1`
Expected: `built build/Release/RedNaviFB.kext`, and `nm -u build/Release/RedNaviFB.kext/Contents/MacOS/RedNaviFB` lists no `RedNavi`/`rn_`/`kRN` symbol.

- [ ] **Step 5: Commit**

```bash
git add RedNaviFB/kern_fb.cpp Makefile
git commit -m "Let the framebuffer kext read the mode list of the shared header"
```

---

### Task 5: The version of the two kexts and the whole build

**Files:**
- Modify: `RedNaviP4/Info.plist.in` (`CFBundleVersion` 0.0.109 to 0.0.110)
- Modify: `RedNaviFB/Info.plist.in` (`CFBundleVersion` 0.0.1 to 0.0.2)
- Modify: `RedNaviFB/kern_info.c` (the kmod version 0.0.1 to 0.0.2)

**Interfaces:**
- Consumes: everything above.
- Produces: the two kexts to install.

- [ ] **Step 1: Bump the versions**

- [ ] **Step 2: Build everything and run the host tests**

Run: `make NAVI33_RLC_AUTOLOAD_UNSAFE=1 && make test`
Expected: every kext builds, every host test passes, including `navi33_fb_test: ok`.

- [ ] **Step 3: Commit**

```bash
git add RedNaviP4/Info.plist.in RedNaviFB/Info.plist.in RedNaviFB/kern_info.c
git commit -m "The version of the two kexts of this rung"
```

---

### Task 6: The machine (only after the user says so)

**Files:**
- Modify: `/Volumes/HACKINTOSH/EFI/OC/config.plist` (the boot-args)
- Modify: `/Library/Extensions/` (the two kexts)

**Interfaces:**
- Consumes: the two kexts of task 5.
- Produces: a boot in which the display of the machine is ours.

- [ ] **Step 1: Put the kexts in place**

The probe kext is injected by OpenCore (`EFI/OC/Kexts/RedNaviNavi33P4.kext`); the framebuffer kext goes into the auxiliary kernel collection (`/Library/Extensions/RedNaviFB.kext`, signed, then `kmutil load -p`).

- [ ] **Step 2: Add the switch to the boot-args**

`rednavi_navi33_fb=1` at the end of the boot-args line, with the rest of the line unchanged.

- [ ] **Step 3: Reboot (only with the user's agreement)**

- [ ] **Step 4: Read the evidence**

```
ioreg -rn RedNaviProbe -l -x | tr ',' '\n' | grep -E '"fb-|rednavi-fb'
ioreg -c IOFramebuffer -x | grep -E 'AMDRedNaviFB|IONDRVFramebuffer'
```

Expected: the probe publishes `rednavi-fb-ready`, the framebuffer of the system is gone, and `AMDRedNaviFB` is the display of index 0.

- [ ] **Step 5: Write the log and the documentation**

`docs/logs/navi33/117-navi33-framebuffer.txt`, a section in `docs/NAVI33_NATIVE_BOOT_LADDER.md`, a paragraph in `docs/ROADMAP.md` and a note in `docs/M6_DISPLAY_ACCEL.md`.