# SPDX-License-Identifier: BSD-3-Clause
# Copyright (c) 2026 Helemen7 and RedNavi contributors

# Builds build/<Config>/RedNavi.kext. Needs macOS + Xcode command-line tools and the
# MacKernelSDK (scripts/bootstrap.sh fetches it).
ifeq ($(DEBUG),1)
CONFIG := Debug
OPT := -O0 -g -DDEBUG
else
CONFIG := Release
OPT := -Os -Wframe-larger-than=2048 -Werror=frame-larger-than
endif

SDK := MacKernelSDK
# RN_OUT_SUFFIX keeps a build for another die (see RN_FW_DIR below) out of build/<Config>: make RN_OUT_SUFFIX=-navi33 ...
RN_OUT_SUFFIX ?=
OUT := build/$(CONFIG)$(RN_OUT_SUFFIX)
# Every kext is signed at build time (ad hoc by default, no Team ID: an ad hoc signature is all the test machines need with SIP and AMFI relaxed), so nothing has to be signed
# again where it is installed. RN_SIGN_ID=<identity> signs with a certificate instead (an Apple Development one gives a Team ID, but changes nothing for loading here).
RN_SIGN_ID ?= -
# iCloud Drive puts Finder attributes back on files of this folder at any moment, and codesign refuses them: strip and sign again until it takes (a copy made with rsync -a has none).
# Signing changes Contents, not the bundle directory that make compares with its inputs.
SIGN = for i in 1 2 3 4 5; do xattr -cr $(1); codesign -f -s "$(RN_SIGN_ID)" --timestamp=none $(1) 2>/dev/null && break; sleep 1; done; codesign --verify $(1) || { echo "cannot sign $(1)"; exit 1; }; if [ -d "$(1)" ]; then touch "$(1)" || exit 1; fi
KEXT := $(OUT)/RedNavi.kext
FBKEXT := $(OUT)/RedNaviFB.kext
ACCELKEXT := $(OUT)/RedNaviAccel.kext
ACCEL2KEXT := $(OUT)/RedNaviAccel2.kext
CXX := clang++
HOST_OS := $(shell uname -s)
HOST_CXX ?= $(if $(filter Linux,$(HOST_OS)),g++,$(CXX))
ARCH := -arch x86_64
CXXFLAGS := $(ARCH) $(OPT) -std=c++17 -fno-rtti -fno-exceptions -fno-builtin -fno-common -mkernel \
	-nostdinc -isystem $(SDK)/Headers -DKERNEL -DKERNEL_PRIVATE -DDRIVER_PRIVATE \
	-DAPPLE -DNeXT -mmacosx-version-min=12.0 -Wall -Icompat/include
# Optional local firmware component (python3 tools/gen_psp_fw_header.py ... RedNavi/psp_fw.h).
# A build for another die takes its generated headers from another directory and goes to its own output directory, so the headers of the first die are never touched:
#   make RN_FW_DIR=/path/to/fw33 RN_FW_ASIC="Navi 33" RN_OUT_SUFFIX=-navi33        (docs/NAVI33_LADDER.md)
RN_FW_DIR ?= RedNavi
RN_FW_ASIC ?= Navi 32
ifneq ($(RN_FW_DIR),RedNavi)
CXXFLAGS += -DRN_PSP_FW_H='"$(abspath $(RN_FW_DIR))/psp_fw.h"' -DRN_SMU_FW_H='"$(abspath $(RN_FW_DIR))/smu_fw.h"' -DRN_GC_FW_H='"$(abspath $(RN_FW_DIR))/gc_fw.h"' -DRN_DMUB_FW_H='"$(abspath $(RN_FW_DIR))/dmub_fw.h"'
endif
CXXFLAGS += -DRN_FW_ASIC='"$(RN_FW_ASIC)"'
# Use the same selection for the probe compiler and the firmware manifest.
define rn_firmware_header
RN_FW_INPUTS += $(1)=$(2)
ifneq ($$(wildcard $(2)),)
RN_FW_ENABLED += $(1)
CXXFLAGS += -D$(1)
endif
endef
$(eval $(call rn_firmware_header,RN_HAVE_PSP_FW,$(RN_FW_DIR)/psp_fw.h))
$(eval $(call rn_firmware_header,RN_HAVE_SMU_FW,$(RN_FW_DIR)/smu_fw.h))
$(eval $(call rn_firmware_header,RN_HAVE_GC_FW,$(RN_FW_DIR)/gc_fw.h))
$(eval $(call rn_firmware_header,RN_HAVE_DMUB_FW,$(RN_FW_DIR)/dmub_fw.h))
# The Navi33 generators use local headers in RedNavi, independent of RN_FW_DIR.
$(eval $(call rn_firmware_header,RN_HAVE_NAVI33_SDMA_FW,RedNavi/navi33_sdma_fw.h))
$(eval $(call rn_firmware_header,RN_HAVE_NAVI33_GC_PFP_FW,RedNavi/navi33_gc_pfp_fw.h))
$(eval $(call rn_firmware_header,RN_HAVE_NAVI33_GC_ME_FW,RedNavi/navi33_gc_me_fw.h))
$(eval $(call rn_firmware_header,RN_HAVE_NAVI33_GC_MEC_FW,RedNavi/navi33_gc_mec_fw.h))
$(eval $(call rn_firmware_header,RN_HAVE_NAVI33_GC_RLC_FW,RedNavi/navi33_gc_rlc_fw.h))
$(eval $(call rn_firmware_header,RN_HAVE_NAVI33_GC_IMU_FW,RedNavi/navi33_gc_imu_fw.h))
$(eval $(call rn_firmware_header,RN_HAVE_NAVI33_MES_FW,RedNavi/navi33_mes_fw.h))
$(eval $(call rn_firmware_header,RN_HAVE_NAVI33_VCN_FW,RedNavi/navi33_vcn_fw.h))
# PSP AUTOLOAD_RLC can START RLC hardware: never build active by default.
ifeq ($(NAVI33_SMU_MAILBOX_UNSAFE),1)
CXXFLAGS += -DRN_ENABLE_NAVI33_SMU_MAILBOX_UNSAFE
RN_FW_MANIFEST_FLAGS += --smu-mailbox
endif
ifeq ($(NAVI33_RLC_AUTOLOAD_UNSAFE),1)
CXXFLAGS += -DRN_ENABLE_NAVI33_RLC_AUTOLOAD_UNSAFE
RN_FW_MANIFEST_FLAGS += --rlc-autoload
endif
RN_FW_MANIFEST := $(OUT)/.firmware-inputs.json
RN_FW_MANIFEST_CMD = python3 tools/rn_kext_firmware_manifest.py --output "$(RN_FW_MANIFEST)" \
	--asic "$(RN_FW_ASIC)" --enabled "$(RN_FW_ENABLED)" $(RN_FW_MANIFEST_FLAGS) $(foreach input,$(RN_FW_INPUTS),"$(input)")
RN_FW_DEPENDENTS = $(OUT)/kern_probe.o $(OUT)/navi33_p4_kern_probe.o $(KEXT) $(P4KEXT)
# Use the compatibility startup objects, not libkmod built for the host SDK.
LDFLAGS := $(ARCH) -Xlinker -kext -nostdlib -L$(SDK)/Library/x86_64 -L$(SDK)/Library/universal -lkmod -lkmodc++ -lcc_kext \
	-Xlinker -object_path_lto -Xlinker /dev/null -mmacosx-version-min=12.0

all: $(KEXT) $(FBKEXT) $(ACCELKEXT) $(ACCEL2KEXT)

.PHONY: force-firmware-inputs
force-firmware-inputs:

# Recheck optional inputs even when a header was removed or selected outside RedNavi.
$(RN_FW_MANIFEST): tools/rn_kext_firmware_manifest.py force-firmware-inputs
	@mkdir -p $(OUT)
	@$(RN_FW_MANIFEST_CMD) $(foreach artifact,$(RN_FW_DEPENDENTS),--newer-than "$(artifact)")

# Every header of the kext: gfx11.h, rn_uapi.h, the generated splash and register headers changed behind a stale object once (a new splash that never reached the build).
$(OUT)/kern_probe.o: RedNavi/kern_probe.cpp $(RN_FW_MANIFEST) $(wildcard RedNavi/*.h compat/include/*/*.h)
	@mkdir -p $(OUT)
	$(CXX) $(CXXFLAGS) -c $< -o $@

$(OUT)/edid.o: RedNavi/edid.cpp RedNavi/edid.h
	@mkdir -p $(OUT)
	$(CXX) $(CXXFLAGS) -c $< -o $@

$(OUT)/mode_regs.o: RedNavi/mode_regs.cpp RedNavi/mode_regs.h RedNavi/edid.h
	@mkdir -p $(OUT)
	$(CXX) $(CXXFLAGS) -c $< -o $@

$(OUT)/asic.o: RedNavi/asic.cpp RedNavi/asic.h
	@mkdir -p $(OUT)
	$(CXX) $(CXXFLAGS) -c $< -o $@

$(OUT)/asic_navi32.o: RedNavi/asic_navi32.cpp RedNavi/asic.h RedNavi/dcn_replay.h RedNavi/linux_info_navi32.h
	@mkdir -p $(OUT)
	$(CXX) $(CXXFLAGS) -c $< -o $@

$(OUT)/asic_navi33.o: RedNavi/asic_navi33.cpp RedNavi/asic.h RedNavi/linux_info_navi33.h
	@mkdir -p $(OUT)
	$(CXX) $(CXXFLAGS) -c $< -o $@

$(OUT)/gfx11.o: RedNavi/gfx11.cpp $(wildcard RedNavi/*.h compat/include/*/*.h)
	@mkdir -p $(OUT)
	$(CXX) $(CXXFLAGS) -c $< -o $@

$(OUT)/vcn4.o: RedNavi/vcn4.cpp RedNavi/vcn4.h RedNavi/navi33_vcn.h $(wildcard compat/include/*/*.h)
	@mkdir -p $(OUT)
	$(CXX) $(CXXFLAGS) -c $< -o $@

$(OUT)/smu13.o: RedNavi/smu13.cpp RedNavi/smu13.h $(wildcard compat/include/*/*.h)
	@mkdir -p $(OUT)
	$(CXX) $(CXXFLAGS) -c $< -o $@

# LinuxKPI-style compat layer (see docs/COMPAT.md). Plain objects linked into RedNavi.kext.
COMPAT_SRC := $(wildcard compat/src/*.cpp)
COMPAT_OBJ := $(patsubst compat/src/%.cpp,$(OUT)/compat_%.o,$(COMPAT_SRC))

$(OUT)/compat_%.o: compat/src/%.cpp $(wildcard compat/include/*/*.h)
	@mkdir -p $(OUT)
	$(CXX) $(CXXFLAGS) -c $< -o $@

$(OUT)/kern_info.o: RedNavi/kern_info.c
	@mkdir -p $(OUT)
	clang $(ARCH) $(OPT) -mkernel -nostdinc -isystem $(SDK)/Headers -DKERNEL -mmacosx-version-min=12.0 -c $< -o $@

$(KEXT): $(OUT)/kern_probe.o $(OUT)/smu13.o $(OUT)/gfx11.o $(OUT)/vcn4.o $(OUT)/edid.o $(OUT)/mode_regs.o $(OUT)/asic.o $(OUT)/asic_navi32.o $(OUT)/asic_navi33.o $(COMPAT_OBJ) $(OUT)/kern_info.o RedNavi/Info.plist.in
	@$(RN_FW_MANIFEST_CMD) --verify
	@mkdir -p $(KEXT)/Contents/MacOS $(KEXT)/Contents/Resources
	$(CXX) $(LDFLAGS) $(OUT)/kern_probe.o $(OUT)/smu13.o $(OUT)/gfx11.o $(OUT)/vcn4.o $(OUT)/edid.o $(OUT)/mode_regs.o $(OUT)/asic.o $(OUT)/asic_navi32.o $(OUT)/asic_navi33.o $(COMPAT_OBJ) $(OUT)/kern_info.o -o $(KEXT)/Contents/MacOS/RedNavi
	@if nm -u $(KEXT)/Contents/MacOS/RedNavi | grep -E "RedNavi|rn_|kRN|^ *_g[A-Z]" | grep -vE "_g(IO|OS)"; then echo "unresolved RedNavi symbols in the kext"; exit 1; fi
	cp RedNavi/Info.plist.in $(KEXT)/Contents/Info.plist
	cp "$(RN_FW_MANIFEST)" "$(KEXT)/Contents/Resources/firmware-inputs.json"
	$(call SIGN,$(KEXT))
	@echo "built $(KEXT)"

# The framebuffer is its own kext: IOGraphicsFamily is not in the boot kernel collection OpenCore injects into.
$(OUT)/fb_kern_fb.o: RedNaviFB/kern_fb.cpp RedNavi/navi33_fb.h RedNavi/navi33_dcn_vbl_irq.h RedNavi/navi33_irq_owner.h RedNavi/rn_dcn_scanout.h RedNavi/rn_fb_interrupts.h RedNavi/edid.h
	@mkdir -p $(OUT)
	$(CXX) $(CXXFLAGS) -IRedNavi -c $< -o $@

$(OUT)/fb_kern_info.o: RedNaviFB/kern_info.c
	@mkdir -p $(OUT)
	clang $(ARCH) $(OPT) -mkernel -nostdinc -isystem $(SDK)/Headers -DKERNEL -mmacosx-version-min=12.0 -c $< -o $@

$(FBKEXT): $(OUT)/fb_kern_fb.o $(OUT)/fb_kern_info.o RedNaviFB/Info.plist.in
	@mkdir -p $(FBKEXT)/Contents/MacOS
	$(CXX) $(LDFLAGS) $(OUT)/fb_kern_fb.o $(OUT)/fb_kern_info.o -o $(FBKEXT)/Contents/MacOS/RedNaviFB
	@if nm -u $(FBKEXT)/Contents/MacOS/RedNaviFB | grep -E "RedNavi|rn_|kRN|^ *_g[A-Z]" | grep -vE "_g(IO|OS)"; then echo "unresolved RedNavi symbols in the framebuffer kext"; exit 1; fi
	cp RedNaviFB/Info.plist.in $(FBKEXT)/Contents/Info.plist
	$(call SIGN,$(FBKEXT))
	@echo "built $(FBKEXT)"

# The accelerator skeleton (M6): also an AuxKC kext, it depends on IOAcceleratorFamily2 (docs/M6_ACCELERATOR_STUDY.md).
$(OUT)/accel_kern_accel.o: RedNaviAccel/kern_accel.cpp
	@mkdir -p $(OUT)
	$(CXX) $(CXXFLAGS) -c $< -o $@

$(OUT)/accel_kern_info.o: RedNaviAccel/kern_info.c
	@mkdir -p $(OUT)
	clang $(ARCH) $(OPT) -mkernel -nostdinc -isystem $(SDK)/Headers -DKERNEL -mmacosx-version-min=12.0 -c $< -o $@

$(ACCELKEXT): $(OUT)/accel_kern_accel.o $(OUT)/accel_kern_info.o RedNaviAccel/Info.plist.in
	@mkdir -p $(ACCELKEXT)/Contents/MacOS
	$(CXX) $(LDFLAGS) $(OUT)/accel_kern_accel.o $(OUT)/accel_kern_info.o -o $(ACCELKEXT)/Contents/MacOS/RedNaviAccel
	@if nm -u $(ACCELKEXT)/Contents/MacOS/RedNaviAccel | grep -E "RedNavi|rn_|kRN|^ *_g[A-Z]" | grep -vE "_g(IO|OS)"; then echo "unresolved RedNavi symbols in the accel kext"; exit 1; fi
	cp RedNaviAccel/Info.plist.in $(ACCELKEXT)/Contents/Info.plist
	$(call SIGN,$(ACCELKEXT))
	@echo "built $(ACCELKEXT)"

# RedNaviAccel2 (M6): the same family dependency, but the family's own start() runs (docs/M6_ACCELERATOR_STUDY.md).
$(OUT)/accel2_kern_accel2.o: RedNaviAccel2/kern_accel2.cpp RedNaviAccel/IOGraphicsAccelerator2.h RedNaviAccel2/stubs.inc RedNavi/rn_accel_perf_stats.h RedNavi/rn_dcn_scanout.h $(wildcard RedNaviAccel2/*.h)
	@mkdir -p $(OUT)
	$(CXX) $(CXXFLAGS) -c $< -o $@

$(OUT)/accel2_kern_info.o: RedNaviAccel2/kern_info.c
	@mkdir -p $(OUT)
	clang $(ARCH) $(OPT) -mkernel -nostdinc -isystem $(SDK)/Headers -DKERNEL -mmacosx-version-min=12.0 -c $< -o $@

$(ACCEL2KEXT): $(OUT)/accel2_kern_accel2.o $(OUT)/accel2_kern_info.o RedNaviAccel2/Info.plist.in
	@mkdir -p $(ACCEL2KEXT)/Contents/MacOS
	$(CXX) $(LDFLAGS) $(OUT)/accel2_kern_accel2.o $(OUT)/accel2_kern_info.o -o $(ACCEL2KEXT)/Contents/MacOS/RedNaviAccel2
	@if nm -u $(ACCEL2KEXT)/Contents/MacOS/RedNaviAccel2 | grep -E "RedNavi|rn_|kRN|^ *_g[A-Z]" | grep -vE "_g(IO|OS)"; then echo "unresolved RedNavi symbols in the accel2 kext"; exit 1; fi
	cp RedNaviAccel2/Info.plist.in $(ACCEL2KEXT)/Contents/Info.plist
	$(call SIGN,$(ACCEL2KEXT))
	@echo "built $(ACCEL2KEXT)"

# Separate diagnostic-only Navi33 metadata observer. Deliberately NOT
# part of 'all' or normal EFI Kext artifacts: never installed or loaded by CI.
DIAGKEXT := $(OUT)/RedNaviNavi33Diag.kext
$(OUT)/navi33_diag.o: RedNaviDiag/kern_diag.cpp
	@mkdir -p $(OUT)
	$(CXX) $(CXXFLAGS) -c $< -o $@

$(OUT)/navi33_diag_info.o: RedNaviDiag/kern_info.c
	@mkdir -p $(OUT)
	clang $(ARCH) $(OPT) -mkernel -nostdinc -isystem $(SDK)/Headers -DKERNEL -mmacosx-version-min=12.0 -c $< -o $@

$(DIAGKEXT): $(OUT)/navi33_diag.o $(OUT)/navi33_diag_info.o RedNaviDiag/Info.plist.in
	@mkdir -p $(DIAGKEXT)/Contents/MacOS
	$(CXX) $(LDFLAGS) $(OUT)/navi33_diag.o $(OUT)/navi33_diag_info.o -o $(DIAGKEXT)/Contents/MacOS/RedNaviNavi33Diag
	@if nm -u $(DIAGKEXT)/Contents/MacOS/RedNaviNavi33Diag | grep -E "RedNavi|rn_|kRN|^ *_g[A-Z]" | grep -vE "_g(IO|OS)"; then echo "unresolved RedNavi symbols in the diag kext"; exit 1; fi
	cp RedNaviDiag/Info.plist.in $(DIAGKEXT)/Contents/Info.plist
	$(call SIGN,$(DIAGKEXT))
	@echo "built $(DIAGKEXT) (compile only; DO NOT LOAD)"

diag: $(DIAGKEXT)

# EXPERIMENTAL: compile the already-integrated RedNavi P4/P5/P6 code in a
# separate bundle and non-framebuffer IOKit match category. Not in 'all',
# not released, not injected by CI. Does NOT enable PSP/MES/Metal.
# Runtime additionally requires rednavi_navi33_unsafe_p4=1 at boot.
P4KEXT := $(OUT)/RedNaviNavi33P4.kext
$(KEXT) $(FBKEXT) $(ACCELKEXT) $(ACCEL2KEXT) $(DIAGKEXT) $(P4KEXT): Makefile
P4_FLAGS := $(OUT)/.navi33-p4-flags
# Keep debug symbols, but optimize the P4 probe in every configuration.
# At -O0 its start() frame alone exceeds the 16 KiB x86_64 kernel stack.
P4_PROBE_FLAGS := -Os -Wframe-larger-than=2048 -Werror=frame-larger-than
ifeq ($(NAVI33_NATIVE_DCN),1)
P4_PROBE_FLAGS += -DRN_ENABLE_NAVI33_NATIVE_DCN
endif
.PHONY: force-navi33-p4-flags
force-navi33-p4-flags:

$(P4_FLAGS): force-navi33-p4-flags
	@mkdir -p $(OUT)
	@printf '%s\n' 'rlc=$(filter 1,$(NAVI33_RLC_AUTOLOAD_UNSAFE))' 'smu=$(filter 1,$(NAVI33_SMU_MAILBOX_UNSAFE))' 'probe=$(P4_PROBE_FLAGS)' > "$@.new"
	@if cmp -s "$@.new" "$@"; then rm "$@.new"; else mv "$@.new" "$@"; fi

$(OUT)/navi33_p4_kern_probe.o: RedNavi/kern_probe.cpp $(RN_FW_MANIFEST) $(P4_FLAGS) $(wildcard RedNavi/*.h compat/include/*/*.h)
	@mkdir -p $(OUT)
	$(CXX) $(CXXFLAGS) $(P4_PROBE_FLAGS) -DRN_ENABLE_NAVI33_UNSAFE_P4 -c $< -o $@

$(OUT)/navi33_p4_kern_info.o: RedNaviP4/kern_info.c
	@mkdir -p $(OUT)
	clang $(ARCH) $(OPT) -mkernel -nostdinc -isystem $(SDK)/Headers -DKERNEL -mmacosx-version-min=12.0 -c $< -o $@

$(P4KEXT): $(OUT)/navi33_p4_kern_probe.o $(OUT)/smu13.o $(OUT)/gfx11.o $(OUT)/vcn4.o $(OUT)/edid.o $(OUT)/mode_regs.o $(OUT)/asic.o $(OUT)/asic_navi32.o $(OUT)/asic_navi33.o $(COMPAT_OBJ) $(OUT)/navi33_p4_kern_info.o RedNaviP4/Info.plist.in
	@$(RN_FW_MANIFEST_CMD) --verify
	@mkdir -p $(P4KEXT)/Contents/MacOS $(P4KEXT)/Contents/Resources
	$(CXX) $(LDFLAGS) $(OUT)/navi33_p4_kern_probe.o $(OUT)/smu13.o $(OUT)/gfx11.o $(OUT)/vcn4.o $(OUT)/edid.o $(OUT)/mode_regs.o $(OUT)/asic.o $(OUT)/asic_navi32.o $(OUT)/asic_navi33.o $(COMPAT_OBJ) $(OUT)/navi33_p4_kern_info.o -o $(P4KEXT)/Contents/MacOS/RedNaviNavi33P4
	@if nm -u $(P4KEXT)/Contents/MacOS/RedNaviNavi33P4 | grep -E "RedNavi|rn_|kRN|^ *_g[A-Z]" | grep -vE "_g(IO|OS)"; then echo "unresolved RedNavi P4 symbols"; exit 1; fi
	cp RedNaviP4/Info.plist.in $(P4KEXT)/Contents/Info.plist
	cp "$(RN_FW_MANIFEST)" "$(P4KEXT)/Contents/Resources/firmware-inputs.json"
	$(call SIGN,$(P4KEXT))
	@echo "built $(P4KEXT) (P4 EXPERIMENTAL; NOT SAFE TO AUTO-INJECT)"
ifneq ($(NAVI33_RLC_AUTOLOAD_UNSAFE),1)
	@echo "WARNING: built WITHOUT NAVI33_RLC_AUTOLOAD_UNSAFE=1 (rlc_autoload_compiled=false); NOT suitable for Metal desktop / useMetal=1"
endif

navi33-p4: $(P4KEXT)

# The Metal plug-in stub (user space, docs/M6_ACCELERATOR_STUDY.md) and the program that makes Metal load it.
MTLBUNDLE := $(OUT)/RedNaviMTLDriver.bundle
# Validation can throw NSInvalidArgumentException. Release strong references while unwinding.
MTL_OBJCFLAGS := -fobjc-arc -fobjc-arc-exceptions
MTL_TEST_FLAGS :=
ifeq ($(RN_MTL_OFFSCREEN_TEST),1)
MTLBUNDLE := $(OUT)/Offscreen/RedNaviMTLDriver.bundle
MTL_TEST_FLAGS := -DRN_MTL_OFFSCREEN_TEST -DRN_VK_CARET_TRACE
endif
# Explicit bench artifact only. No preflight admission exception or release-path writes.
ifeq ($(RN_MTL_CARET_BENCH),1)
ifeq ($(RN_MTL_OFFSCREEN_TEST),1)
$(error Select either the desktop caret bench or the offscreen bundle, not both)
endif
MTLBUNDLE := $(OUT)/CaretBench/RedNaviMTLDriver.bundle
MTL_TEST_FLAGS := -DRN_VK_CARET_TRACE -DRN_MTL_CARET_BENCH
endif
# FSR uses the Metal 4 protocol and a separately staged preflight bundle.
ifeq ($(RN_MTL_FSR314),1)
ifneq ($(RN_MTL_OFFSCREEN_TEST),1)
$(error RN_MTL_FSR314 requires an offscreen build, use make mtl-fsr314)
endif
MTLBUNDLE := build/fsr314/Offscreen/RedNaviMTLDriver.bundle
MTL_TEST_FLAGS += -DRN_MTL_FSR314=1 -IRedNaviFX -mmacosx-version-min=26 -framework MetalFX -lc++ build/fsr314/libRNFSR314.a
$(MTLBUNDLE): build/fsr314/libRNFSR314.a RedNaviFX/RNFSR314Bridge.inc
endif
# The RADV ICD the plug-in opens is built with Mesa (mesa-bridge/README.md), not here. A copy of it goes into the bundle, because the window server may only map
# executable code under /Library/GPUBundles (System/Library/Sandbox/Profiles/com.apple.WindowServer.sb): the shared folder /Library/Application Support is readable
# but not mappable, so the plug-in found no RADV there and the window server got no Metal device at all.
RN_RADV_DYLIB ?= $(OUT)/vk/libvulkan_radeon.dylib
# The AIR to SPIR-V translator and the tools it runs. They are built elsewhere (the translator is a component of its own under the LGPL,
# docs/M6_AIR_TRANSLATOR_LICENCE.md) and are copied into the bundle when they are there: the window server may only map executable code under /Library/GPUBundles.
# Stage the paired in-process translator alongside RADV. RN_AIR_DIR can select a separate staging directory.
RN_AIR_DIR ?= $(OUT)/vk
RN_AIR_PREPARED_HASH := ba36da596ab127676490b170f8fcfdaae905f0b2426f0d7850e8ec21f655fd33
# The ad-hoc signature is reproducible for the same bytes and the same file name (the identifier of an ad-hoc
# signature is the name of the file and the UUID of the library), so this value names the signed copy that ships in
# the bundle; it changes when the file is renamed. The prepared hash above is the gate that matters: the plug-in checks
# the Mach-O UUID of the library it loads, and the UUID of the old translator is refused.
RN_AIR_ADHOC_HASH := e2bea7d552579145871b18d63bfe8b208559e5f02106040a2b8be4271fcee6a8
RN_AIR_FOR_DARREN_HASH := 54a9d15700f47d9fdd35a73bff2623ac22a6fdec3b3a4288fd4d6bb181998000
RN_AIR_ABI_V2_HASH := d9e4d606d3135cdae9ade9e743bdc5e478fc5030d522d17dc00f232fc3e9b867
RN_AIR_ABI_V2_SIGNED_HASH := 4675f3b79044b4944c0d77d94a66aa45ad7a6d452f3972e1adcb393c88af44d6
RN_AIR_NATIVE_VK13_HASH := c5ce5026f43315fbfaf7668edbf8cf18a1eb581581b259c47e5bffc719a617db
RN_AIR_NATIVE_SIM_HASH := 67ea54068526a572f114f866e2d8db55055b9be956393fc59a0e412dfba7d154
RN_AIR_NATIVE_SIM_SIGNED_HASH := 5d69b73171a609dea5815318e574f862d742ab37b392fe61466db262f4112f48
RN_AIR_NATIVE_MEMCPY_HASH := 626c3e3c4fb7773548ffa276e98e925ae28a05bc9ecec7cf3c33fa5933f9b1bc
RN_AIR_NATIVE_MEMCPY_SIGNED_HASH := 4c521b7d938e993e7258473ff740ef6f932748f1afd04069aebde4141223b51e
RN_AIR_NATIVE_ROADMAP_HASH := 52e77f183d383d0cf6e090c6e9bb90bb416129c7bb45e90904ee5038b418b249
RN_AIR_NATIVE_ROADMAP_SIGNED_HASH := 9dc18a205e0ac9e5deb105056d12c8908a05331efb82a3cb09857bcbd7da5c5c
RN_AIR_NATIVE_LAYOUT_HASH := 09769c1a0bb1fa1efb3dff7c7c1b244aa9048846e706225efa64f426fe8c453f
RN_AIR_NATIVE_LAYOUT_SIGNED_HASH := e37d4c54ca2dcb948d1e82ca6a144af21ed57b98a99ff4cef8ba9f8b229526b0
RN_AIR_NATIVE_LINKED_HASH := 9f8fed85114412af7c4bf8772139396da44e03f41e8bc394ba68597213d8c60a
RN_AIR_NATIVE_LINKED_SIGNED_HASH := daf8b2e34809442176c91e5b8eca38dd5a9d629fc05b5c8ccf0456190ccfb4d6
RN_AIR_NATIVE_DYNAMIC_HASH := 037bdf921dce27e08b9fb40e39ba809e5f85454fd730a7eb7d6c57dbdffa77cb
RN_AIR_NATIVE_DYNAMIC_SIGNED_HASH := a3b26905af1132f22c905bf6235b8bd82de08b0677dca5f483e1424a2914e8dc
RN_AIR_NATIVE_METAL3_HASH := 44b279f3a8307422aa9786b9ff7902b289c9405fbadb8e317a6f42d78135056b
RN_AIR_NATIVE_METAL3_SIGNED_HASH := cf1a286a9121e48aee2ae45865b3acd3ce54eb5c5939b5c3aea7f5ecda11c188
RN_AIR_NATIVE_UPSTREAM_HASH := 6e183a7525574c5e05adfe639638714b647cc0bad1c1af0f33c005fddba4fa20
RN_AIR_NATIVE_UPSTREAM_SIGNED_HASH := 38567b6b63662d1824cd852842b45585a66970732d84690879e7bfb7df15081f
RN_AIR_NATIVE_GAME_HASH := 2c0a19f856e0f5785b27be46fc9126983723fec1e89ae22984c97bbb1d114910
RN_AIR_NATIVE_GAME_SIGNED_HASH := 35bf7e705a6da0b206ba2ecd3b36f2c02156991a18d667165dbaae619e279853
# A native source rebuild has a new digest but still supplies the runtime ABI layout.
# Keep it opt-in and separate from RN_AIR_ALLOWED_HASH (legacy, requires libLLVM).
RN_AIR_NATIVE_SOURCE_HASH ?=
RN_AIR_NATIVE_CASE := "$(RN_AIR_NATIVE_VK13_HASH)"|"$(RN_AIR_NATIVE_SIM_HASH)"|"$(RN_AIR_NATIVE_SIM_SIGNED_HASH)"|"$(RN_AIR_NATIVE_MEMCPY_HASH)"|"$(RN_AIR_NATIVE_MEMCPY_SIGNED_HASH)"|"$(RN_AIR_NATIVE_ROADMAP_HASH)"|"$(RN_AIR_NATIVE_ROADMAP_SIGNED_HASH)"|\
  "$(RN_AIR_NATIVE_LAYOUT_HASH)"|"$(RN_AIR_NATIVE_LAYOUT_SIGNED_HASH)"|"$(RN_AIR_NATIVE_LINKED_HASH)"|"$(RN_AIR_NATIVE_LINKED_SIGNED_HASH)"|\
  "$(RN_AIR_NATIVE_DYNAMIC_HASH)"|"$(RN_AIR_NATIVE_DYNAMIC_SIGNED_HASH)"|\
  "$(RN_AIR_NATIVE_METAL3_HASH)"|"$(RN_AIR_NATIVE_METAL3_SIGNED_HASH)"|\
  "$(RN_AIR_NATIVE_UPSTREAM_HASH)"|"$(RN_AIR_NATIVE_UPSTREAM_SIGNED_HASH)"|\
  "$(RN_AIR_NATIVE_GAME_HASH)"|"$(RN_AIR_NATIVE_GAME_SIGNED_HASH)"$(if $(RN_AIR_NATIVE_SOURCE_HASH),|"$(RN_AIR_NATIVE_SOURCE_HASH)")
RN_AIR_ALLOWED_HASH ?=
RN_AIR_LEGACY_FILES := llvm-dis spirv-val libSPIRV-Tools.dylib
RN_AIR_FILES := librn_air2spirv.dylib libLLVM.dylib
RN_FFMPEG_DIR ?= $(if $(wildcard build/ffmpeg-video/include/libavcodec/avcodec.h),$(abspath build/ffmpeg-video),/Users/Shared/rednavi-video/lgpl-shared)
# FFmpeg installs a major-version symlink alongside each unversioned linker name.
RN_FFMPEG_LIBS := $(wildcard $(RN_FFMPEG_DIR)/lib/libavutil.[0-9][0-9].dylib $(RN_FFMPEG_DIR)/lib/libavcodec.[0-9][0-9].dylib)
RN_VK_SHADER_HEADERS := $(wildcard RedNaviMTL/rn_*_spv.h)
MTL_VIDEO_CFLAGS := $(if $(wildcard $(RN_FFMPEG_DIR)/include/libavcodec/avcodec.h),-DRN_HAVE_FFMPEG_HEADERS=1 -I$(RN_FFMPEG_DIR)/include,-DRN_HAVE_FFMPEG_HEADERS=0)
# Legacy translator only: the native Rust translator parses AIR bitcode in-process and needs
# no libLLVM.dylib shim or child tools. Set RN_AIR_LEGACY_LLVM=1 and RN_LLVM_DIR=<llvm-dist>
# only when explicitly packaging a legacy translator that relies on the LLVM C API shim.
RN_AIR_LEGACY_LLVM ?= 0
RN_LLVM_DIR ?=
$(OUT)/vk/libLLVM.dylib: $(if $(RN_LLVM_DIR),$(wildcard $(RN_LLVM_DIR)/lib/*.a))
	@test -n "$(RN_LLVM_DIR)" && test -f "$(RN_LLVM_DIR)/lib/libLLVMBitReader.a" || { echo "RN_LLVM_DIR must point to an LLVM 19 static dist containing lib/libLLVMBitReader.a"; exit 1; }
	@mkdir -p $(OUT)/vk
	printf '%s\n' _LLVMContextCreate _LLVMContextDispose _LLVMCreateMemoryBufferWithMemoryRange _LLVMDisposeMemoryBuffer _LLVMParseBitcodeInContext2 _LLVMPrintModuleToString _LLVMDisposeMessage _LLVMDisposeModule > $(OUT)/vk/llvm_exports.txt
	clang -dynamiclib -arch x86_64 -mmacosx-version-min=13.7 -install_name @rpath/libLLVM.dylib \
	  -Wl,-exported_symbols_list,$(OUT)/vk/llvm_exports.txt \
	  -Wl,-u,_LLVMContextCreate -Wl,-u,_LLVMContextDispose -Wl,-u,_LLVMCreateMemoryBufferWithMemoryRange -Wl,-u,_LLVMDisposeMemoryBuffer -Wl,-u,_LLVMParseBitcodeInContext2 -Wl,-u,_LLVMPrintModuleToString -Wl,-u,_LLVMDisposeMessage -Wl,-u,_LLVMDisposeModule \
	  $(RN_LLVM_DIR)/lib/libLLVMBitReader.a $(RN_LLVM_DIR)/lib/libLLVMBitstreamReader.a $(RN_LLVM_DIR)/lib/libLLVMBinaryFormat.a $(RN_LLVM_DIR)/lib/libLLVMRemarks.a $(RN_LLVM_DIR)/lib/libLLVMCore.a $(RN_LLVM_DIR)/lib/libLLVMTargetParser.a $(RN_LLVM_DIR)/lib/libLLVMSupport.a $(RN_LLVM_DIR)/lib/libLLVMDemangle.a \
	  -lz -lc++ -lSystem -o $@ 2>/dev/null
	@echo "built $@"
ifeq ($(RN_AIR_LEGACY_LLVM),1)
ifeq ($(RN_AIR_DIR),$(OUT)/vk)
ifneq ($(and $(wildcard $(RN_AIR_DIR)/librn_air2spirv.dylib),$(wildcard $(RN_LLVM_DIR)/lib/libLLVMBitReader.a)),)
$(MTLBUNDLE): $(OUT)/vk/libLLVM.dylib
endif
endif
endif
# The licence of the translator travels with it: the library is LGPL-3.0-or-later, and section 4 of that licence asks for the texts to be there (RedNaviMTL/licenses).
ifneq ($(strip $(RN_AIR_NATIVE_SOURCE_HASH)),)
$(MTLBUNDLE): $(RN_AIR_DIR)/librn_air2spirv.dylib tools/rn_air_verify.py
endif
$(OUT)/libvulkan.1.dylib: mesa-bridge/tools/rn_vk_loader_shim.c mesa-bridge/tools/rn_vk_loader_exports.inc
	@mkdir -p $(OUT) $(OUT)/vk
	clang -std=c11 -O2 -Wall -Wextra -Werror -dynamiclib -arch x86_64 -mmacosx-version-min=12.0 -fvisibility=hidden \
		-install_name @rpath/libvulkan.1.dylib -Ibuild/toolchain/vulkan-headers/include \
		mesa-bridge/tools/rn_vk_loader_shim.c -o $@
	$(call SIGN,$@)
	cp $@ $(OUT)/vk/libvulkan.1.dylib
	$(call SIGN,$(OUT)/vk/libvulkan.1.dylib)

.PHONY: vk-loader-shim
vk-loader-shim: $(OUT)/libvulkan.1.dylib

RN_VIDEO_HEADERS := RedNaviVideo/rn_cv_video.h RedNaviVideo/rn_cm_video_format.h \
	RedNaviVideo/rn_video_layout.h RedNaviVideo/rn_video_shared_surface.h RedNaviVideo/rn_video_xfer_profile.h

$(MTLBUNDLE): Makefile $(OUT)/libvulkan.1.dylib $(RN_FFMPEG_LIBS) RedNaviMTL/plugin.m RedNaviMTL/compute.m $(wildcard RedNaviMTL/rn_mtl3*.inc RedNaviMTL/rn_mtl4*.inc RedNaviMTL/rn_vk*.inc) RedNaviMTL/rn_admission.c RedNaviMTL/rn_caps.c RedNaviMTL/metallib.c RedNaviMTL/rn_air.c RedNaviMTL/rn_vk.c RedNaviMTL/rn_vk_selftest.c RedNaviMTL/rn_hang.c RedNaviMTL/rn_vt_bridge.m RedNaviVideo/rn_vk_video.c RedNaviVideo/rn_vk_video.h RedNaviVideo/rn_vk_video_encode.c RedNaviVideo/rn_vk_video_encode.h RedNaviVideo/rn_venc_csc_spv.h $(RN_VIDEO_HEADERS) $(wildcard RedNaviMTL/*.h) RedNavi/rn_uapi.h $(wildcard RedNaviMTL/licenses/*.txt) RedNaviMTL/Info.plist RedNaviMTL/allowlist.txt $(wildcard $(RN_RADV_DYLIB) $(addprefix $(RN_AIR_DIR)/,$(RN_AIR_FILES) $(RN_AIR_LEGACY_FILES)))
	@if [ -f "$(RN_AIR_DIR)/librn_air2spirv.dylib" ]; then \
	  h=$$(/usr/bin/shasum -a 256 "$(RN_AIR_DIR)/librn_air2spirv.dylib" | cut -d' ' -f1); \
	  if [ -n "$(RN_AIR_NATIVE_SOURCE_HASH)" ]; then \
	    test "$$h" = "$(RN_AIR_NATIVE_SOURCE_HASH)" || { echo "native AIR source build digest mismatch"; exit 1; }; \
	    python3 tools/rn_air_verify.py "$(RN_AIR_DIR)/librn_air2spirv.dylib" --require-signed || exit 1; \
	  fi; \
	  case "$$h" in "$(RN_AIR_PREPARED_HASH)"|"$(RN_AIR_ADHOC_HASH)"|"$(RN_AIR_FOR_DARREN_HASH)"|$(RN_AIR_NATIVE_CASE)) ;; \
	    "$(RN_AIR_ABI_V2_HASH)"|"$(RN_AIR_ABI_V2_SIGNED_HASH)"|"$(RN_AIR_ALLOWED_HASH)") \
	      test -f "$(RN_AIR_DIR)/libLLVM.dylib" || { echo "AIR translator needs libLLVM.dylib in $(RN_AIR_DIR)"; exit 1; } ;; \
	    *) echo "AIR translator $$h does not match the paired 64-slot build"; exit 1;; esac; \
	fi
	@mkdir -p $(MTLBUNDLE)/Contents/MacOS
	clang -O3 -bundle -arch x86_64 -mmacosx-version-min=12.0 $(MTL_OBJCFLAGS) $(MTL_TEST_FLAGS) $(MTL_VIDEO_CFLAGS) -I/opt/local/include -Ibuild/toolchain/vulkan-headers/include -IRedNaviVideo -IRedNaviMTL -framework Foundation -framework Metal -framework IOKit RedNaviMTL/plugin.m RedNaviMTL/compute.m RedNaviMTL/rn_admission.c RedNaviMTL/rn_caps.c RedNaviMTL/metallib.c RedNaviMTL/rn_air.c RedNaviMTL/rn_vk.c RedNaviMTL/rn_vk_selftest.c RedNaviMTL/rn_hang.c RedNaviMTL/rn_vt_bridge.m RedNaviVideo/rn_vk_video.c RedNaviVideo/rn_vk_video_encode.c -framework IOSurface -framework ImageIO -framework CoreGraphics -framework VideoToolbox -framework CoreMedia -framework CoreVideo -lcompression -o $(MTLBUNDLE)/Contents/MacOS/RedNaviMTLDriver
	cp RedNaviMTL/Info.plist $(MTLBUNDLE)/Contents/Info.plist
	@if [ "$(RN_MTL_OFFSCREEN_TEST)" = 1 ]; then plutil -replace CFBundleIdentifier -string org.rednavi.RedNaviMTLPreflight $(MTLBUNDLE)/Contents/Info.plist; fi
	@if [ -f $(RN_RADV_DYLIB) ]; then mkdir -p $(MTLBUNDLE)/Contents/Resources/vk; cp $(RN_RADV_DYLIB) $(MTLBUNDLE)/Contents/Resources/vk/libvulkan_radeon.dylib; $(call SIGN,$(MTLBUNDLE)/Contents/Resources/vk/libvulkan_radeon.dylib); else echo "no RADV at $(RN_RADV_DYLIB): the bundle gets no ICD"; fi
	@if [ -f $(OUT)/libvulkan.1.dylib ]; then mkdir -p $(MTLBUNDLE)/Contents/Resources/vk; cp $(OUT)/libvulkan.1.dylib $(MTLBUNDLE)/Contents/Resources/vk/libvulkan.1.dylib; $(call SIGN,$(MTLBUNDLE)/Contents/Resources/vk/libvulkan.1.dylib); fi
	@mkdir -p $(MTLBUNDLE)/Contents/Resources/vk
	@set -e; files="$(RN_AIR_FILES)"; mode="none"; \
	if [ -f "$(RN_AIR_DIR)/librn_air2spirv.dylib" ]; then \
	  h=$$(/usr/bin/shasum -a 256 "$(RN_AIR_DIR)/librn_air2spirv.dylib" | cut -d' ' -f1); \
	  case "$$h" in "$(RN_AIR_PREPARED_HASH)"|"$(RN_AIR_ADHOC_HASH)"|"$(RN_AIR_FOR_DARREN_HASH)") files="$$files $(RN_AIR_LEGACY_FILES)"; mode="legacy";; \
	    $(RN_AIR_NATIVE_CASE)) files="librn_air2spirv.dylib"; mode="native";; \
	    "$(RN_AIR_ABI_V2_HASH)"|"$(RN_AIR_ABI_V2_SIGNED_HASH)") mode="abi_v2";; \
	    *) mode="custom";; esac; \
	fi; \
	for f in $(RN_AIR_FILES) $(RN_AIR_LEGACY_FILES); do rm -f "$(MTLBUNDLE)/Contents/Resources/vk/$$f"; done; \
	for f in $$files; do \
	  if [ -f "$(RN_AIR_DIR)/$$f" ]; then cp "$(RN_AIR_DIR)/$$f" $(MTLBUNDLE)/Contents/Resources/vk/ || exit 1; $(call SIGN,$(MTLBUNDLE)/Contents/Resources/vk/$$f); echo "the bundle has $$f"; fi; \
	done; \
	sh tools/rn_air_manifest.sh "$(RN_AIR_DIR)" "$(MTLBUNDLE)/Contents/Resources/vk" "$$mode" "$(RN_AIR_LEGACY_LLVM)" "$(MTLBUNDLE)/Contents/Resources/vk/air-manifest.txt"
	@rm -f "$(MTLBUNDLE)/Contents/Resources/vk"/libavcodec.[0-9][0-9].dylib "$(MTLBUNDLE)/Contents/Resources/vk"/libavutil.[0-9][0-9].dylib
	@for path in $(RN_FFMPEG_LIBS); do f=$$(basename "$$path"); \
	  if [ -f "$(RN_FFMPEG_DIR)/lib/$$f" ]; then cp -L "$(RN_FFMPEG_DIR)/lib/$$f" "$(MTLBUNDLE)/Contents/Resources/vk/$$f" || exit 1; $(call SIGN,$(MTLBUNDLE)/Contents/Resources/vk/$$f); echo "the bundle has $$f"; fi; \
	done
	@sh tools/rn_ffmpeg_manifest.sh "$(RN_FFMPEG_DIR)" $(if $(wildcard $(RN_FFMPEG_DIR)/include/libavcodec/avcodec.h),1,0) "$(MTLBUNDLE)/Contents/Resources/vk/ffmpeg-manifest.txt"
	@mkdir -p $(MTLBUNDLE)/Contents/Resources/licenses; cp RedNaviMTL/licenses/*.txt $(MTLBUNDLE)/Contents/Resources/licenses/; echo "the bundle has the licence of the translator"
ifeq ($(RN_MTL_FSR314),1)
	cp build/fsr314/FidelityFX-LICENSE.txt $(MTLBUNDLE)/Contents/Resources/licenses/
	plutil -replace RNMetalFXVersion -string 3.1.4 $(MTLBUNDLE)/Contents/Info.plist
endif
	@cp RedNaviMTL/allowlist.txt $(MTLBUNDLE)/Contents/Resources/allowlist.txt
	xattr -cr $(MTLBUNDLE)
	$(call SIGN,$(MTLBUNDLE))
	@echo "built $(MTLBUNDLE)"

VIDEOAPP := $(OUT)/RedNaviVideoHost.app
VIDEOAPPEX := $(VIDEOAPP)/Contents/Extensions/RedNaviVideoDecoderExt.appex
SIGN_ENT = for i in 1 2 3 4 5; do xattr -cr $(1); codesign -f -s "$(RN_SIGN_ID)" --timestamp=none --entitlements $(2) $(1) 2>/dev/null && break; sleep 1; done; codesign --verify $(1) || { echo "cannot sign $(1)"; exit 1; }; if [ -d "$(1)" ]; then touch "$(1)" || exit 1; fi

$(VIDEOAPP): Makefile $(RN_FFMPEG_LIBS) RedNaviVideo/RedNaviVideoHostMain.m RedNaviVideo/RedNaviVideoExtMain.m RedNaviVideo/RedNaviVideoDecoder.m RedNaviVideo/RedNaviVideoDecoder.h RedNaviVideo/rn_vk_video.c RedNaviVideo/rn_vk_video.h $(RN_VIDEO_HEADERS) RedNaviVideo/HostApp-Info.plist RedNaviVideo/Extension-Info.plist RedNaviVideo/entitlements.plist $(wildcard $(RN_RADV_DYLIB))
	@rm -rf $(VIDEOAPP)
	@mkdir -p $(VIDEOAPP)/Contents/MacOS $(VIDEOAPPEX)/Contents/MacOS $(VIDEOAPPEX)/Contents/Resources/vk
	clang -O3 -arch x86_64 -mmacosx-version-min=14.0 -fobjc-arc -Wall -Wextra \
	  -framework Foundation -framework VideoToolbox \
	  RedNaviVideo/RedNaviVideoHostMain.m -o $(VIDEOAPP)/Contents/MacOS/RedNaviVideoHost
	cp RedNaviVideo/HostApp-Info.plist $(VIDEOAPP)/Contents/Info.plist
	clang -O3 -arch x86_64 -mmacosx-version-min=14.0 -fobjc-arc -fapplication-extension -Wall -Wextra $(MTL_VIDEO_CFLAGS) \
	  -Ibuild/toolchain/vulkan-headers/include -IRedNaviVideo \
	  RedNaviVideo/RedNaviVideoExtMain.m RedNaviVideo/RedNaviVideoDecoder.m RedNaviVideo/rn_vk_video.c \
	  -framework Foundation -framework ExtensionFoundation -framework MediaExtension -framework VideoToolbox -framework CoreMedia -framework CoreVideo -framework IOSurface \
	  -o $(VIDEOAPPEX)/Contents/MacOS/RedNaviVideoDecoderExt
	cp RedNaviVideo/Extension-Info.plist $(VIDEOAPPEX)/Contents/Info.plist
	@if [ -f $(RN_RADV_DYLIB) ]; then cp $(RN_RADV_DYLIB) $(VIDEOAPPEX)/Contents/Resources/vk/libvulkan_radeon.dylib; $(call SIGN,$(VIDEOAPPEX)/Contents/Resources/vk/libvulkan_radeon.dylib); else echo "no RADV at $(RN_RADV_DYLIB): the MediaExtension gets no ICD"; fi
	@for path in $(RN_FFMPEG_LIBS); do f=$$(basename "$$path"); \
	  if [ -f "$(RN_FFMPEG_DIR)/lib/$$f" ]; then cp -L "$(RN_FFMPEG_DIR)/lib/$$f" "$(VIDEOAPPEX)/Contents/Resources/vk/$$f" || exit 1; $(call SIGN,$(VIDEOAPPEX)/Contents/Resources/vk/$$f); fi; \
	done
	@sh tools/rn_ffmpeg_manifest.sh "$(RN_FFMPEG_DIR)" $(if $(wildcard $(RN_FFMPEG_DIR)/include/libavcodec/avcodec.h),1,0) "$(VIDEOAPPEX)/Contents/Resources/vk/ffmpeg-manifest.txt"
	$(call SIGN_ENT,$(VIDEOAPPEX),RedNaviVideo/entitlements.plist)
	$(call SIGN,$(VIDEOAPP))
	@echo "built $(VIDEOAPP)"

$(OUT)/mtl_probe: RedNaviMTL/mtl_probe.m
	@mkdir -p $(OUT)
	clang -arch x86_64 -mmacosx-version-min=12.0 -framework Metal -framework Foundation $< -o $@

# A real window presented to the current WindowServer. Run in the GUI session.
.PHONY: test-window-compositor
test-window-compositor: $(OUT)/rn_window_compositor_test
	RN_METAL_COMPUTE=1 /usr/bin/perl -e 'alarm 25; exec @ARGV or die $$!' "$<"

$(OUT)/rn_window_compositor_test: tools/rn_window_compositor_test.m
	@mkdir -p $(OUT)
	clang -O2 -Wall -arch x86_64 -mmacosx-version-min=12 -fobjc-arc -framework Cocoa -framework Metal -framework QuartzCore $< -o $@

$(OUT)/rn_display_rate: tools/rn_display_rate.m
	@mkdir -p $(OUT)
	clang -O1 -Wall -arch x86_64 -mmacosx-version-min=12 -fobjc-arc -framework Cocoa -framework CoreVideo -framework IOKit tools/rn_display_rate.m -o $@

# Direct Vulkan (RADV) against RedNaviMTL on the same card (tools/rn_efficiency_bench.m).
$(OUT)/rn_efficiency_bench: tools/rn_efficiency_bench.m tools/rn_efficiency_bench_spv.h
	@mkdir -p $(OUT)
	clang -O2 -Wall -arch x86_64 -mmacosx-version-min=12.0 -fobjc-arc -Ibuild/toolchain/vulkan-headers/include -Itools -framework Foundation -framework Metal -framework IOKit tools/rn_efficiency_bench.m -o $@

# Host memory only, with the kernel's optimization level and integer stores.
build/rn_scanout_bench: tools/rn_scanout_bench.cpp RedNaviAccel2/scanout_rows.h RedNaviAccel2/scanout_delta.h RedNavi/rn_dcn_scanout.h tools/rn_frame_stats.h
	@mkdir -p build
	$(HOST_CXX) -std=c++17 -Os -fno-builtin -Wall -Wextra -Werror $< -o $@

build/rn_scanout_replay: tools/rn_scanout_replay.cpp RedNaviAccel2/scanout_rows.h RedNaviAccel2/scanout_delta.h RedNavi/rn_dcn_scanout.h RedNavi/rn_dcn_bound_targets.h RedNavi/rn_dcn_render_target.h RedNavi/rn_uapi.h tools/rn_frame_stats.h
	@mkdir -p build
	$(HOST_CXX) -std=c++17 -Os -fno-builtin -Wall -Wextra -Werror $< -o $@

# Standalone recorder and opt-in RX 7600 test. No bundle rebuild or installation.
RN_RECORD_SRC := tools/rn_record_writer.m RedNaviVideo/rn_vk_video_encode.c RedNaviMTL/rn_vk.c
RN_RECORD_DEPS := tools/rn_record_writer.h RedNaviVideo/rn_vk_video.h RedNaviVideo/rn_vk_video_encode.h \
	RedNaviVideo/rn_venc_csc_spv.h $(wildcard RedNaviMTL/*.h RedNaviMTL/rn_vk*.inc)
RN_RECORD_FLAGS := -O2 -Wall -arch x86_64 -mmacosx-version-min=13 -fobjc-arc \
	-Itools -IRedNaviVideo -IRedNaviMTL -Ibuild/toolchain/vulkan-headers/include \
	-framework Foundation -framework AVFoundation -framework CoreMedia -framework CoreVideo -framework ScreenCaptureKit

$(OUT)/rn_record: tools/rn_record.m $(RN_RECORD_SRC) $(RN_RECORD_DEPS)
	@mkdir -p $(OUT)
	clang $(RN_RECORD_FLAGS) -framework CoreGraphics -framework IOKit $(filter %.m %.c,$^) -o $@

$(OUT)/rn_record_test: tests/video/rn_record_test.m $(RN_RECORD_SRC) $(RN_RECORD_DEPS)
	@mkdir -p $(OUT)
	clang $(RN_RECORD_FLAGS) -Wno-deprecated-declarations $(filter %.m %.c,$^) -o $@

.PHONY: test-vcn-record
test-vcn-record: $(OUT)/rn_record_test
	$(OUT)/rn_record_test

# Live animation pacing probe: a real window in the logged-in session (tools/rn_anim_pacing.m).
$(OUT)/rn_anim_pacing: tools/rn_anim_pacing.m tools/rn_frame_stats.h tools/rn_mtl_probe_device.h
	@mkdir -p $(OUT)
	clang -O2 -Wall -arch x86_64 -mmacosx-version-min=12 -fobjc-arc -framework Cocoa -framework CoreVideo -framework IOKit -framework IOSurface -framework Metal -framework QuartzCore tools/rn_anim_pacing.m -o $@

# Card checks for zeroed private textures, upload paths and minimum level of detail.
$(OUT)/rn_mtl_uninit_texture_check $(OUT)/rn_mtl_texture_roundtrip $(OUT)/rn_mtl_min_lod_check: $(OUT)/%: tools/%.m tools/rn_mtl_probe_device.h
	@mkdir -p $(OUT)
	clang -O2 -Wall -arch x86_64 -mmacosx-version-min=12 -fobjc-arc -framework Foundation -framework IOKit -framework Metal $< -o $@

$(OUT)/rn_dcn_lab: tools/rn_dcn_lab.c
	@mkdir -p $(OUT)
	clang -O1 -Wall -arch x86_64 -mmacosx-version-min=12 -IRedNavi -framework IOKit -framework CoreFoundation tools/rn_dcn_lab.c -o $@

$(OUT)/ca_renderer_test: tools/ca_renderer_test.m tools/ca_dynamic_scene.m tools/ca_dynamic_scene.h tools/rn_mtl_perf.h tools/rn_mtl_probe_device.h
	@mkdir -p $(OUT)
	clang -O2 -arch x86_64 -mmacosx-version-min=12.0 -fobjc-arc -framework Cocoa -framework Metal -framework QuartzCore -framework IOKit -framework IOSurface $(filter %.m,$^) -o $@

# Core Image filter graphs (stitched Metal libraries) on the plug-in's device against Core Image's software renderer.
$(OUT)/rn_coreimage_test: tools/rn_coreimage_test.m tools/rn_probe_crash.h
	@mkdir -p $(OUT)
	clang -O2 -Wall -arch x86_64 -mmacosx-version-min=12.0 -fobjc-arc -framework Cocoa -framework Metal -framework CoreImage -framework IOKit $(filter %.m,$^) -o $@

$(OUT)/mtl_init_harness: tools/mtl_init_harness.m tools/rn_mtl_color_planes.m tools/rn_mtl_atlas_bench.m tools/rn_mtl_nocopy_bench.m tools/rn_mtl_residency_bench.m tools/rn_mtl_perf.h mesa-bridge/test/vk_dispatch_spv.h mesa-bridge/test/vk_copy2_spv.h tests/host/metal_hazard_graph.h
	@mkdir -p $(OUT)
	clang -O2 -arch x86_64 -mmacosx-version-min=12.0 -fobjc-arc -framework Foundation -framework Metal -framework IOKit -framework IOSurface -framework CoreVideo -framework CoreMedia -framework AVFoundation $(filter %.m,$^) -o $@

$(OUT)/rn_mtl_color_test: tools/rn_mtl_color_test.c tools/rn_mtl_color_spv.h RedNaviMTL/rn_vk.c RedNaviMTL/rn_vk.h $(RN_VK_SHADER_HEADERS) mesa-bridge/test/vk_draw_spv.h
	@mkdir -p $(OUT)
	clang -O2 -Wall -arch x86_64 -mmacosx-version-min=12.0 -Ibuild/toolchain/vulkan-headers/include -IRedNaviMTL -Imesa-bridge/test $(filter %.c,$^) -o $@

.PHONY: test-metal-color
test-metal-color:
	$(MAKE) RN_MTL_OFFSCREEN_TEST=1 OUT="$(OUT)" "$(OUT)/Offscreen/RedNaviMTLDriver.bundle" "$(OUT)/mtl_init_harness" "$(OUT)/rn_mtl_color_test"
	"$(OUT)/rn_mtl_color_test" "$(abspath $(OUT)/Offscreen/RedNaviMTLDriver.bundle/Contents/Resources/vk)"
	RN_METAL_COMPUTE=1 RN_MTL_COLOR_PLANES=1 RN_VK_DIR="$(abspath $(OUT)/Offscreen/RedNaviMTLDriver.bundle/Contents/Resources/vk)" \
	  "$(OUT)/mtl_init_harness" "$(abspath $(OUT)/Offscreen/RedNaviMTLDriver.bundle)"

.PHONY: test-metal-desktop
test-metal-desktop:
	$(MAKE) RN_MTL_OFFSCREEN_TEST=0 OUT="$(OUT)" "$(OUT)/RedNaviMTLDriver.bundle"
	$(MAKE) RN_MTL_OFFSCREEN_TEST=1 OUT="$(OUT)" "$(OUT)/Offscreen/RedNaviMTLDriver.bundle" "$(OUT)/mtl_init_harness" "$(OUT)/ca_renderer_test" "$(OUT)/rn_mtl_selftest" "$(OUT)/rn_mtl_attachments_test"
	/bin/sh scripts/rn_metal_preflight.sh "$(OUT)"

# The correlated isolated run of the concurrent case (docs/M6_ACCEL_HANDOFF.md, "The takeover of 2026-11-19"): one sequential control and one bounded
# concurrent run, with the tracing of the plug-in and of the bridge on. The tracing lives in the bridge of the RADV patch, so the bundle has to carry the
# ICD built from it; the run refuses an ICD that does not have it.
#   make RN_RADV_DYLIB=<the ICD of the repository> test-metal-isolated
.PHONY: test-metal-isolated
test-metal-isolated:
	$(MAKE) RN_MTL_OFFSCREEN_TEST=1 OUT="$(OUT)" "$(OUT)/Offscreen/RedNaviMTLDriver.bundle" "$(OUT)/mtl_init_harness" "$(OUT)/ca_renderer_test"
	/bin/sh scripts/rn_m6_isolated_run.sh "$(OUT)"

# The Vulkan layer under the Metal plug-in, in a plain process: it needs neither Metal nor the accelerator kext, so it can be
# checked on a machine where the accelerator cannot be deployed (docs/NAVI33_NATIVE_BOOT_LADDER.md, checkpoint 0.0.112).
# The tools of the AIR translator: what a library of the system holds that the translator covers (air_batch), and the translations of a library put into the cache (air_prewarm), so that a
# process that may not run the translator (the window server) can use them.
$(OUT)/air_batch: tools/air_batch.c tools/air_spirv_validate.c tools/air_spirv_validate.h RedNaviMTL/rn_air.c RedNaviMTL/metallib.c RedNaviMTL/rn_vk.c $(wildcard RedNaviMTL/rn_vk*.inc) RedNaviMTL/rn_air.h RedNaviMTL/rn_air_cache.h RedNaviMTL/metallib.h RedNaviMTL/rn_vk.h $(RN_VK_SHADER_HEADERS)
	@mkdir -p $(OUT)
	clang -O1 -Wall -arch x86_64 -mmacosx-version-min=12 -Ibuild/vulkan-headers-install/include -IRedNaviMTL tools/air_batch.c tools/air_spirv_validate.c RedNaviMTL/rn_air.c RedNaviMTL/metallib.c RedNaviMTL/rn_vk.c -ldl -lpthread -o $@

$(OUT)/air_translate_test: tools/air_translate_test.c tools/air_spirv_validate.c tools/air_spirv_validate.h RedNaviMTL/rn_air.c RedNaviMTL/metallib.c RedNaviMTL/rn_vk.c RedNaviMTL/rn_air.h RedNaviMTL/rn_air_cache.h RedNaviMTL/metallib.h RedNaviMTL/rn_vk.h $(RN_VK_SHADER_HEADERS)
	@mkdir -p $(OUT)
	clang -O1 -Wall -arch x86_64 -mmacosx-version-min=12 -Ibuild/vulkan-headers-install/include -IRedNaviMTL tools/air_translate_test.c tools/air_spirv_validate.c RedNaviMTL/rn_air.c RedNaviMTL/metallib.c RedNaviMTL/rn_vk.c -ldl -lpthread -o $@

$(OUT)/air_spirv_validate_selftest: tools/air_spirv_validate_selftest.c tools/air_spirv_validate.c tools/air_spirv_validate.h
	@mkdir -p $(OUT)
	clang -O1 -Wall -Wextra -arch x86_64 -mmacosx-version-min=12 tools/air_spirv_validate_selftest.c tools/air_spirv_validate.c -o $@

.PHONY: test-air-spirv-validator
test-air-spirv-validator: $(OUT)/air_spirv_validate_selftest
	$(OUT)/air_spirv_validate_selftest

$(OUT)/air-cache-fixture-%/librn_air2spirv.dylib: tests/host/air_cache_translator_fixture.c RedNaviMTL/rn_air.h
	@mkdir -p $(@D)
	$(CC) -dynamiclib -Wall -Wextra -IRedNaviMTL -DRN_FIXTURE_MARKER=$* $< -o $@

$(OUT)/air_cache_test: tests/host/air_cache_test.c RedNaviMTL/rn_air.c RedNaviMTL/rn_air.h RedNaviMTL/rn_air_cache.h RedNaviMTL/rn_vk.h
	@mkdir -p $(@D)
	$(CC) -O1 -Wall -IRedNaviMTL tests/host/air_cache_test.c RedNaviMTL/rn_air.c -o $@

.PHONY: test-air-cache
test-air-cache: $(OUT)/air_cache_test $(OUT)/air-cache-fixture-1/librn_air2spirv.dylib $(OUT)/air-cache-fixture-2/librn_air2spirv.dylib $(OUT)/air-cache-fixture-3/librn_air2spirv.dylib $(OUT)/air-cache-fixture-4/librn_air2spirv.dylib
	@set -eu; cache=$$(mktemp -d); trap 'chmod -R u+w "$$cache" 2>/dev/null || true; rm -rf "$$cache"' EXIT; \
	  unset DYLD_LIBRARY_PATH DYLD_FALLBACK_LIBRARY_PATH RN_AIR_TRANSLATOR_DIR RN_AIR_NO_CACHE RN_AIR_CACHE_ONLY RN_AIR_NO_MEMORY_CACHE RN_AIR_TEST_DENY_RESOURCE_TRANSLATION RN_AIR_TEST_DENY_STAGE_TRANSLATION RN_AIR_LOG_SPECIALIZATIONS; \
	  RN_AIR_CACHE_DIR="$$cache/identity" "$<" populate "$(abspath $(OUT)/air-cache-fixture-2)"; \
	  RN_AIR_CACHE_DIR="$$cache/identity" "$<" identity "$(abspath $(OUT)/air-cache-fixture-1)" "$(abspath $(OUT)/air-cache-fixture-2)"; \
	  RN_AIR_CACHE_DIR="$$cache/resources" "$<" resources "$(abspath $(OUT)/air-cache-fixture-1)"; \
	  RN_AIR_CACHE_DIR="$$cache/ro" "$<" populate "$(abspath $(OUT)/air-cache-fixture-1)" 1; \
	  chmod 0555 "$$cache/ro"; \
	  RN_AIR_CACHE_DIR="$$cache/ro" "$<" readonly "$(abspath $(OUT)/air-cache-fixture-1)"; \
	  chmod 0755 "$$cache/ro"; \
	  RN_AIR_CACHE_DIR="$$cache/cacheonly" "$<" populate "$(abspath $(OUT)/air-cache-fixture-1)" 1; \
	  RN_AIR_CACHE_DIR="$$cache/cacheonly" RN_AIR_CACHE_ONLY=1 "$<" cache-only "$(abspath $(OUT)/air-cache-fixture-1)"; \
	  mkdir -p "$$cache/nocache"; \
	  RN_AIR_CACHE_DIR="$$cache/nocache" RN_AIR_NO_CACHE=1 "$<" nocache "$(abspath $(OUT)/air-cache-fixture-1)"; \
	  RN_AIR_CACHE_DIR="$$cache/speclog" "$<" spec-log "$(abspath $(OUT)/air-cache-fixture-1)"; \
	  RN_AIR_CACHE_DIR="$$cache/untrusted" "$<" untrusted-cache "$(abspath $(OUT)/air-cache-fixture-1)"; \
	  RN_AIR_CACHE_DIR="$$cache/identity" "$<" reject-layout "$(abspath $(OUT)/air-cache-fixture-3)"; \
	  RN_AIR_CACHE_DIR="$$cache/identity" "$<" reject-layout "$(abspath $(OUT)/air-cache-fixture-4)"; \
	  RN_AIR_CACHE_DIR="$$cache/identity" "$<" retry "$$cache/missing" "$(abspath $(OUT)/air-cache-fixture-1)"

$(OUT)/air_ll_cache: tools/air_ll_cache.c RedNaviMTL/metallib.c RedNaviMTL/rn_vk.c RedNaviMTL/rn_air_cache.h RedNaviMTL/metallib.h RedNaviMTL/rn_vk.h $(RN_VK_SHADER_HEADERS)
	@mkdir -p $(OUT)
	clang -O1 -Wall -arch x86_64 -mmacosx-version-min=12 -Ibuild/vulkan-headers-install/include -IRedNaviMTL tools/air_ll_cache.c RedNaviMTL/metallib.c RedNaviMTL/rn_vk.c -ldl -lpthread -o $@

RN_AIR_CACHE_DIR ?= /Users/Shared/rednavi-air-cache
RN_AIR_MPS_FRAMEWORKS := /System/Library/Frameworks/MetalPerformanceShaders.framework/Versions/A/Frameworks
RN_AIR_DESKTOP_LIBRARIES := /System/Library/Frameworks/CoreDisplay.framework/Resources/default.metallib \
	/System/Library/PrivateFrameworks/SkyLight.framework/Resources/SkyLightShaders.air64.metallib \
	/System/Library/Frameworks/QuartzCore.framework/Resources/default.metallib \
	$(RN_AIR_MPS_FRAMEWORKS)/MPSImage.framework/Resources/default.metallib \
	$(RN_AIR_MPS_FRAMEWORKS)/MPSCore.framework/Resources/default.metallib

.PHONY: air-text-cache
air-text-cache: $(OUT)/air_ll_cache
	@set -e; for file in $(RN_AIR_DESKTOP_LIBRARIES); do \
	  AIR_SLICE=0 "$<" "$$file" "$(RN_AIR_DIR)" "$(RN_AIR_CACHE_DIR)"; \
	done

$(OUT)/air_prewarm: tools/air_prewarm.c tools/air_spirv_validate.c tools/air_spirv_validate.h RedNaviMTL/rn_air.c RedNaviMTL/metallib.c RedNaviMTL/rn_vk.c RedNaviMTL/rn_air.h RedNaviMTL/rn_air_cache.h RedNaviMTL/metallib.h RedNaviMTL/rn_vk.h $(RN_VK_SHADER_HEADERS)
	@mkdir -p $(OUT)
	clang -O1 -Wall -arch x86_64 -mmacosx-version-min=12 -Ibuild/vulkan-headers-install/include -IRedNaviMTL tools/air_prewarm.c tools/air_spirv_validate.c RedNaviMTL/rn_air.c RedNaviMTL/metallib.c RedNaviMTL/rn_vk.c -ldl -lpthread -o $@

$(OUT)/rn_mtl_selftest: tools/rn_mtl_selftest.c RedNaviMTL/rn_vk.c RedNaviMTL/rn_vk_selftest.c RedNaviMTL/rn_vk.h $(RN_VK_SHADER_HEADERS) mesa-bridge/test/vk_dispatch_spv.h
	@mkdir -p $(OUT)
	clang -O1 -Wall -arch x86_64 -mmacosx-version-min=12 -Ibuild/vulkan-headers-install/include -IRedNaviMTL -Imesa-bridge/test tools/rn_mtl_selftest.c RedNaviMTL/rn_vk.c RedNaviMTL/rn_vk_selftest.c -framework IOSurface -framework CoreFoundation -o $@

$(OUT)/rn_mtl_attachments_test_caret: CPPFLAGS += -DRN_VK_CARET_TRACE
$(OUT)/rn_mtl_attachments_test $(OUT)/rn_mtl_attachments_test_caret: tools/rn_mtl_attachments_test.c tests/host/metal_swiftshader_guard.h tools/rn_mtl_layer_spv.h tools/rn_mtl_color_spv.h RedNaviMTL/rn_vk.c RedNaviMTL/rn_vk.h $(wildcard RedNaviMTL/rn_vk*.inc) $(RN_VK_SHADER_HEADERS) mesa-bridge/test/vk_draw_spv.h
	@mkdir -p $(OUT)
	clang $(CPPFLAGS) -O2 -Wall -arch x86_64 -mmacosx-version-min=12 -Ibuild/toolchain/vulkan-headers/include -IRedNaviMTL -Imesa-bridge/test -Itests/host tools/rn_mtl_attachments_test.c RedNaviMTL/rn_vk.c -o $@

$(OUT)/rn_mtl_heap_test: tools/rn_mtl_heap_test.c RedNaviMTL/rn_vk.c RedNaviMTL/rn_vk.h $(RN_VK_SHADER_HEADERS)
	@mkdir -p $(OUT)
	clang -O2 -Wall -arch x86_64 -mmacosx-version-min=12 -Ibuild/toolchain/vulkan-headers/include -IRedNaviMTL tools/rn_mtl_heap_test.c RedNaviMTL/rn_vk.c -o $@

$(OUT)/rn_smu_metrics: tools/rn_smu_metrics.c RedNavi/rn_uapi.h RedNavi/rn_drm_uapi.h
	@mkdir -p $(OUT)
	clang -O2 -Wall -Wextra -Werror -arch x86_64 -mmacosx-version-min=12 -IRedNavi tools/rn_smu_metrics.c -framework IOKit -framework CoreFoundation -o $@

# Standalone companion. No Metal plug-in build, kext, or installation.
PANEL_APP := $(OUT)/RedNaviPanel.app
PANEL_FLAGS := -target x86_64-apple-macos13 -warnings-as-errors
.PHONY: panel test-panel
panel: $(PANEL_APP)

$(PANEL_APP): $(wildcard RedNaviPanel/*.swift) RedNaviPanel/Info.plist docs/images/logo.png Makefile
	@mkdir -p $@/Contents/MacOS $@/Contents/Resources $(OUT)/RedNavi.iconset
	swiftc $(PANEL_FLAGS) -O RedNaviPanel/*.swift -o $@/Contents/MacOS/RedNaviPanel
	cp RedNaviPanel/Info.plist $@/Contents/
	cp docs/images/logo.png $@/Contents/Resources/RedNavi.png
	@set -e; for size in 16 32 128 256 512; do \
	  sips -z $$size $$size docs/images/logo.png --out "$(OUT)/RedNavi.iconset/icon_$${size}x$${size}.png" >/dev/null; \
	done
	iconutil -c icns $(OUT)/RedNavi.iconset -o $@/Contents/Resources/RedNavi.icns
	@$(call SIGN,$@)

test-panel: build/rn_panel_test
	./build/rn_panel_test

build/rn_panel_test: tests/host/rn_panel_test.swift RedNaviPanel/PanelModel.swift Makefile
	@mkdir -p build
	swiftc -warnings-as-errors $(filter %.swift,$^) -o $@

# Default MetalFX checks use descriptors and fixture objects only.
FX_FLAGS := -Wall -Wextra -Werror -fobjc-arc -fobjc-arc-exceptions -mmacosx-version-min=26 -IRedNaviFX
FX_FRAMEWORKS := -framework Foundation -framework MetalFX -framework Metal
.PHONY: test-metal4fx test-metal4fx-fsr test-metal4fx-legacy
build/RNTemporalScaler.o: RedNaviFX/RNTemporalScaler.m RedNaviFX/RNTemporalScaler.h RedNaviFX/RNFrameInterpolator.h Makefile
	@mkdir -p build
	clang $(FX_FLAGS) -c $< -o $@

test-metal4fx: tests/host/rn_metal4fx_test.mm build/RNTemporalScaler.o
	clang++ -std=c++17 $(FX_FLAGS) $^ $(FX_FRAMEWORKS) -o build/rn_metal4fx_test
	./build/rn_metal4fx_test
	clang $(FX_FLAGS) tests/host/rn_metal4fx_routing_test.m RedNaviFX/RNFXRouting.m \
		build/RNTemporalScaler.o $(FX_FRAMEWORKS) -o build/rn_metal4fx_routing_test
	./build/rn_metal4fx_routing_test

# Optional offline recording against the in-tree Metal 4 encoder, independent of rn-m2v.
test-metal4fx-legacy: tests/host/rn_metal4fx_legacy_test.m build/RNTemporalScaler.o
	$(CC) $(MTL_OBJCFLAGS) $(MTL_VIDEO_CFLAGS) -mmacosx-version-min=26 -IRedNaviFX \
		-Ibuild/toolchain/vulkan-headers/include -IRedNaviVideo -IRedNaviMTL $^ \
		RedNaviMTL/rn_admission.c RedNaviMTL/rn_caps.c RedNaviMTL/metallib.c RedNaviMTL/rn_air.c \
		RedNaviMTL/rn_vk.c RedNaviMTL/rn_hang.c RedNaviMTL/rn_vt_bridge.m \
		RedNaviVideo/rn_vk_video.c RedNaviVideo/rn_vk_video_encode.c $(FX_FRAMEWORKS) -framework IOKit \
		-framework IOSurface -framework CoreGraphics -framework ImageIO -framework VideoToolbox \
		-framework CoreMedia -framework CoreVideo -lcompression -o build/rn_metal4fx_legacy_test
	./build/rn_metal4fx_legacy_test

# Historical FSR 4.1 descriptor test. No DLL is loaded.
test-metal4fx-fsr: tests/host/rn_metal4fx_test.mm build/RNTemporalScaler.o
	@test -f "$(FSR_SDK)/upscalers/include/ffx_upscale.h" || { echo "Set FSR_SDK to SDK 2.4.0 Kits/FidelityFX"; exit 1; }
	clang++ -std=c++17 $(FX_FLAGS) -DRN_TEST_FSR_SDK -fdeclspec -isystem "$(FSR_SDK)" \
		-isystem build/toolchain/vulkan-headers/include $^ $(FX_FRAMEWORKS) -o build/rn_metal4fx_fsr_test
	./build/rn_metal4fx_fsr_test

# Optional source build. No SDK fetch, GPU admission changes or new default dependencies.
FSR314_SDK ?= build/fsr314/amd
FSR314_GLSLANG ?= $(firstword $(wildcard build/toolchain/glslang/bin/glslangValidator build/fsr314/glslangValidator) glslangValidator)
FSR314_FLAGS := -std=c++17 -O2 -fvisibility=hidden -isystem "$(FSR314_SDK)/sdk/include"
.PHONY: mtl-fsr314 test-metal4fx-fsr314 fsr314
mtl-fsr314:
	$(MAKE) RN_MTL_BACKEND=legacy RN_MTL_OFFSCREEN_TEST=1 RN_MTL_FSR314=1 \
		OUT=build/fsr314/driver RN_RADV_DYLIB="$(abspath $(RN_RADV_DYLIB))" \
		build/fsr314/Offscreen/RedNaviMTLDriver.bundle

# Recheck the pinned external sources even when the user changes SDK paths.
fsr314: build/fsr314/libRNFSR314.a
.PHONY: build/fsr314/libRNFSR314.a
build/fsr314/libRNFSR314.a: build/RNTemporalScaler.o
	@for effect in fsr3upscaler frameinterpolation opticalflow; do \
		test -f "$(FSR314_SDK)/sdk/src/components/$$effect/ffx_$$effect.cpp" && \
		test -d "$(FSR314_SDK)/sdk/src/backends/vk/shaders/$$effect" || \
		{ echo "FSR314_SDK needs SDK v1.1.4 sources and Vulkan shaders for $$effect"; exit 1; }; \
	done
	python3 tools/rn_fsr314_shaders.py "$(FSR314_SDK)" "$(FSR314_GLSLANG)" build/fsr314
	@set -e; for file in components/fsr3upscaler/ffx_fsr3upscaler components/opticalflow/ffx_opticalflow \
		components/frameinterpolation/ffx_frameinterpolation shared/ffx_object_management shared/ffx_message; do \
		clang++ $(FSR314_FLAGS) -mmacosx-version-min=26 -I"$(FSR314_SDK)/sdk/src/shared" -include RedNaviFX/RNFSR314Port.hpp \
			-c "$(FSR314_SDK)/sdk/src/$$file.cpp" -o "build/fsr314/$${file##*/}.o"; \
	done
	clang++ $(FSR314_FLAGS) $(FX_FLAGS) -Ibuild/fsr314 -c RedNaviFX/RNFSR314.mm -o build/fsr314/RNFSR314.o
	clang $(FX_FLAGS) -fvisibility=hidden -c RedNaviFX/RNFXRouting.m -o build/fsr314/RNFXRouting.o
	libtool -static -o $@ $< build/fsr314/RNFSR314.o build/fsr314/ffx_fsr3upscaler.o \
		build/fsr314/RNFXRouting.o build/fsr314/ffx_opticalflow.o build/fsr314/ffx_frameinterpolation.o \
		build/fsr314/ffx_object_management.o build/fsr314/ffx_message.o

test-metal4fx-fsr314: tests/host/rn_fsr314_test.m build/fsr314/libRNFSR314.a
	$(CC) $(MTL_OBJCFLAGS) $(MTL_VIDEO_CFLAGS) -mmacosx-version-min=26 -IRedNaviFX -DRN_MTL_FSR314=1 \
		-Ibuild/toolchain/vulkan-headers/include -IRedNaviVideo -IRedNaviMTL $^ \
		RedNaviMTL/rn_admission.c RedNaviMTL/rn_caps.c RedNaviMTL/metallib.c RedNaviMTL/rn_air.c \
		RedNaviMTL/rn_vk.c RedNaviMTL/rn_hang.c RedNaviMTL/rn_vt_bridge.m \
		RedNaviVideo/rn_vk_video.c RedNaviVideo/rn_vk_video_encode.c $(FX_FRAMEWORKS) -framework IOKit \
		-framework IOSurface -framework CoreGraphics -framework ImageIO -framework VideoToolbox \
		-framework CoreMedia -framework CoreVideo -lcompression -lc++ -o build/fsr314/rn_fsr314_test
	python3 -I tools/rn_fx_cpu.py "$(RN_SWIFTSHADER_ICD)" rn_fsr314_test

# Same AMD source library, with the external runtime's Vulkan adapter.
.PHONY: mtl-m2v-fsr314 test-metal4fx-m2v test-panel-fx-launch
build/fsr314/RNFXVulkan.o: RedNaviFX/RNFXVulkan.mm $(wildcard RedNaviFX/*.h) Makefile
	@mkdir -p build/fsr314
	clang++ $(FX_FLAGS) -std=c++17 -O2 -fvisibility=hidden -Ibuild/toolchain/vulkan-headers/include -c $< -o $@

mtl-m2v-fsr314: build/fsr314/RNFXVulkan.o build/fsr314/libRNFSR314.a
	bash tools/rn_m2v_fx.sh "$(RN_M2V_DIR)"

# Optional GUI-session check of the local candidate. No installation or GPU commands.
test-panel-fx-launch: RedNaviPanel/PanelModel.swift tests/host/rn_panel_fx_launch.swift
	@mkdir -p build/fsr314
	swiftc -warnings-as-errors $^ -o build/fsr314/rn_panel_fx_launch
	./build/fsr314/rn_panel_fx_launch

test-metal4fx-m2v: tests/host/rn_fsr314_vulkan_test.m build/fsr314/RNFXVulkan.o build/fsr314/libRNFSR314.a
	clang $(MTL_OBJCFLAGS) -mmacosx-version-min=26 -IRedNaviFX -Ibuild/toolchain/vulkan-headers/include \
		-IRedNaviMTL -IRedNaviVideo $^ RedNaviMTL/rn_vk.c RedNaviMTL/rn_air.c RedNaviMTL/rn_hang.c \
		$(FX_FRAMEWORKS) -framework IOKit -framework IOSurface -lcompression -lc++ -o build/fsr314/rn_fsr314_vulkan_test
	python3 -I tools/rn_fx_cpu.py "$(RN_SWIFTSHADER_ICD)" rn_fsr314_vulkan_test

# Keep external LGPL artifacts separate from the in-tree AIR ABI and test bundles.
RN_M2V_DIR ?= $(abspath ../rn-m2v)
RN_M2V_SIGN ?= 0
RN_M2V_AVAILABLE := $(wildcard $(RN_M2V_DIR)/tools/build-display.sh)
RN_MTL_BACKEND ?= $(if $(MTL_TEST_FLAGS),legacy,$(if $(RN_M2V_AVAILABLE),m2v,legacy))
.PHONY: mtl-legacy mtl-m2v mtl-m2v-signed test-m2v
ifeq ($(RN_MTL_BACKEND),m2v)
mtl: mtl-m2v
else ifeq ($(RN_MTL_BACKEND),legacy)
mtl: mtl-legacy
else
$(error RN_MTL_BACKEND must be m2v or legacy)
endif
mtl-legacy: $(MTLBUNDLE) $(OUT)/mtl_probe $(OUT)/rn_mtl_selftest
	@sh tools/rn_mtl_legacy_output.sh record "$(MTLBUNDLE)"
	@echo "Selected legacy AIR bundle $(MTLBUNDLE)"

test-m2v:
	@test -f "$(RN_M2V_DIR)/tools/check.sh" || { echo "Set RN_M2V_DIR to the external rn-m2v checkout"; exit 1; }
	bash "$(RN_M2V_DIR)/tools/check.sh"

# Explicit RX 7600 bench only. This is never a dependency of test or mtl.
.PHONY: test-scanout-offscreen
test-scanout-offscreen:
	@test -f "$(RN_M2V_DIR)/tools/test-scanout.sh" || { echo "Set RN_M2V_DIR to an adapter with the offscreen target probe"; exit 1; }
	bash "$(RN_M2V_DIR)/tools/test-scanout.sh" "$(CURDIR)" --rx7600

.PHONY: mtl-m2v-p0 test-m2v-p0
test-m2v-p0: test-m2v
	bash "$(RN_M2V_DIR)/tools/test-target-output.sh" "$(CURDIR)"

mtl-m2v-p0: test-m2v-p0
	RN_M2V_DCN_TARGETS=1 bash tools/rn_m2v_build.sh "$(RN_M2V_DIR)" "$(OUT)/m2v-p0" 0

mtl-m2v: test-m2v
	RN_M2V_DCN_TARGETS=0 bash tools/rn_m2v_build.sh "$(RN_M2V_DIR)" "$(OUT)/m2v" "$(RN_M2V_SIGN)"

mtl-m2v-signed:
	$(MAKE) mtl-m2v RN_M2V_SIGN=1

clean:
	rm -rf build

# Host tests for the pure contracts (macOS or Linux, never in the kernel).
# Only host fixtures use these Linux declarations and ELF symbol names.
# Both platforms compile the production shim and check the same exports.
ifeq ($(HOST_OS),Linux)
HOST_VK_HEADERS := -D_GNU_SOURCE -include linux/types.h
HOST_ENCODE_HEADERS := -D_POSIX_C_SOURCE=200809L
HOST_SHIM_FLAGS := -D_GNU_SOURCE -include tests/host/stubs/rn_loader_linux.h -fPIC -shared
HOST_SHIM_NM := nm -D --defined-only
HOST_SHIM_PREFIX :=
else
HOST_SHIM_FLAGS := -dynamiclib
HOST_SHIM_NM := nm -gU
HOST_SHIM_PREFIX := _
endif

.PHONY: test-display-host test-display-sanitize
# Standalone host contracts require no device, firmware or Vulkan SDK.
DISPLAY_OUT ?= build
DISPLAY_SAN := -O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer -fno-sanitize-recover=all
ifeq ($(HOST_OS),Linux)
DISPLAY_SAN += -no-pie
endif
test-display-host:
	@mkdir -p $(DISPLAY_OUT)
	$(CC) -std=c11 -Wall -Wextra -Werror -IRedNavi $(if $(filter Darwin,$(HOST_OS)),,-Itests/host/stubs) tests/host/rn_target_transport_test.c $(DISPLAY_FLAGS) -o $(DISPLAY_OUT)/rn_target_transport_test
	$(DISPLAY_OUT)/rn_target_transport_test
	$(HOST_CXX) -std=c++17 -Wall -Wextra -Werror -pedantic tests/host/scanout_rows_test.cpp $(DISPLAY_FLAGS) -o $(DISPLAY_OUT)/scanout_rows_test
	$(DISPLAY_OUT)/scanout_rows_test
	$(HOST_CXX) -std=c++17 -Wall -Wextra -Werror -pedantic -IRedNavi tests/host/navi33_dcn_scanout_queue_test.cpp $(DISPLAY_FLAGS) -o $(DISPLAY_OUT)/navi33_dcn_scanout_queue_test
	$(DISPLAY_OUT)/navi33_dcn_scanout_queue_test
	$(HOST_CXX) -std=c++17 -Wall -Wextra -Werror -pedantic -IRedNavi tests/host/navi33_render_target_test.cpp $(DISPLAY_FLAGS) -o $(DISPLAY_OUT)/navi33_render_target_test
	$(DISPLAY_OUT)/navi33_render_target_test
	$(HOST_CXX) -std=c++17 -Wall -Wextra -Werror -IRedNavi tests/host/navi33_bound_targets_test.cpp $(if $(filter Linux,$(HOST_OS)),-pthread) $(DISPLAY_FLAGS) -o $(DISPLAY_OUT)/navi33_bound_targets_test
	$(DISPLAY_OUT)/navi33_bound_targets_test
	$(HOST_CXX) -std=c++17 -Wall -Wextra -Werror -IRedNavi tests/host/navi33_target_binding_test.cpp $(DISPLAY_FLAGS) -o $(DISPLAY_OUT)/navi33_target_binding_test
	$(DISPLAY_OUT)/navi33_target_binding_test
	$(HOST_CXX) -std=c++17 -Wall -Wextra -Werror -pedantic -IRedNavi tests/host/navi33_present_pacing_test.cpp $(DISPLAY_FLAGS) -o $(DISPLAY_OUT)/navi33_present_pacing_test
	$(DISPLAY_OUT)/navi33_present_pacing_test
	$(HOST_CXX) -std=c++17 -Wall -Wextra -Werror -pedantic -IRedNavi tests/host/navi33_dcn_display_features_test.cpp $(DISPLAY_FLAGS) -o $(DISPLAY_OUT)/navi33_dcn_display_features_test
	$(DISPLAY_OUT)/navi33_dcn_display_features_test
	python3 -m unittest discover -s tests/host -p rn_verify_navi33_deploy_test.py
	python3 -m unittest discover -s tests/host -p rn_display_replay_test.py

test-display-sanitize:
	$(MAKE) test-display-host DISPLAY_OUT=build/display-sanitize DISPLAY_FLAGS="$(DISPLAY_SAN)"
	$(HOST_CXX) -std=c++17 -Wall -Wextra -Werror -fno-builtin $(DISPLAY_SAN) tools/rn_scanout_replay.cpp -o build/display-sanitize/replay
	build/display-sanitize/replay 24 1 > /dev/null

test: test-display-host
ifeq ($(HOST_OS),Darwin)
	$(MAKE) -C mesa-bridge check-host
	$(MAKE) test-panel
ifeq ($(RN_MTL_BACKEND),m2v)
	$(MAKE) $(if $(wildcard $(RN_M2V_DIR)/tools/test-target-output.sh),test-m2v-p0,test-m2v)
endif
	@if test "$$(sw_vers -productVersion | cut -d. -f1)" -ge 26 && \
	    test -f "$$(xcrun --show-sdk-path)/System/Library/Frameworks/MetalFX.framework/Headers/MTL4FXTemporalScaler.h"; then \
		$(MAKE) test-metal4fx; \
	fi
	$(MAKE) build/rn_surface_writers_test
	./build/rn_surface_writers_test
endif
	$(CC) -std=c11 -Wall -Wextra -Werror -IRedNavi tests/host/rn_uapi_contract_test.c -o build/rn_uapi_contract_test
	./build/rn_uapi_contract_test
	python3 mesa-bridge/refresh_patch.py --check
	$(HOST_CXX) -std=c++17 -Wall -Wextra -Werror -pedantic -IRedNavi tests/host/navi33_probe_admission_test.cpp -o build/navi33_probe_admission_test
	./build/navi33_probe_admission_test
	$(HOST_CXX) -std=c++17 -Wall -Wextra -Werror -pedantic -IRedNavi tests/host/navi33_client_teardown_test.cpp -o build/navi33_client_teardown_test
	./build/navi33_client_teardown_test
	$(HOST_CXX) -std=c++17 -Wall -Wextra -Werror -pedantic -Wno-gnu-anonymous-struct -Wno-nested-anon-types -IRedNavi tests/host/rn_accel2_video_caps_test.cpp -o build/rn_accel2_video_caps_test
	./build/rn_accel2_video_caps_test
	$(HOST_CXX) -std=c++17 -Wall -Wextra -Werror -pedantic -IRedNavi tests/host/navi33_address_spaces_test.cpp -o build/navi33_address_spaces_test
	./build/navi33_address_spaces_test
	$(HOST_CXX) -std=c++17 -Wall -Wextra -Werror -pedantic -IRedNavi tests/host/navi33_m4_asic_test.cpp -o build/navi33_m4_asic_test
	./build/navi33_m4_asic_test
	$(HOST_CXX) -std=c++17 -Wall -Wextra -Werror -pedantic -IRedNavi tests/host/navi33_mmhub302_regs_test.cpp -o build/navi33_mmhub302_regs_test
	./build/navi33_mmhub302_regs_test
	$(HOST_CXX) -std=c++17 -Wall -DRN_HOST_TEST -Icompat/include tests/host/compat_test.cpp tests/host/host_hooks.cpp \
		compat/src/rn_slab.cpp compat/src/rn_firmware.cpp compat/src/rn_reg.cpp -o build/compat_test
	./build/compat_test
	$(HOST_CXX) -std=c++17 -Wall tests/host/edid_test.cpp RedNavi/edid.cpp -o build/edid_test
	./build/edid_test
	$(HOST_CXX) -std=c++17 -Wall tests/host/mode_regs_test.cpp RedNavi/mode_regs.cpp RedNavi/edid.cpp -o build/mode_regs_test
	./build/mode_regs_test
	$(HOST_CXX) -std=c++17 -Wall -Wextra -Werror -pedantic -IRedNavi tests/host/navi33_facts_test.cpp -o build/navi33_facts_test
	./build/navi33_facts_test
	$(HOST_CXX) -std=c++17 -Wall -Wextra -Werror -pedantic -IRedNavi tests/host/navi33_fb_test.cpp -o build/navi33_fb_test
	./build/navi33_fb_test
	$(HOST_CXX) -std=c++17 -Wall -Wextra -Werror -pedantic -IRedNaviAccel2 tests/host/rn_accel2_bringup_test.cpp -o build/rn_accel2_bringup_test
	./build/rn_accel2_bringup_test
	$(HOST_CXX) -std=c++17 -Wall -Wextra -Werror -pedantic -IRedNaviAccel2 tests/host/rn_accel2_metal_gate_test.cpp -o build/rn_accel2_metal_gate_test
	./build/rn_accel2_metal_gate_test
	$(HOST_CXX) -std=c++17 -Wall -Wextra -Werror -pedantic -IRedNavi tests/host/navi33_modeset_test.cpp -o build/navi33_modeset_test
	./build/navi33_modeset_test
	$(HOST_CXX) -std=c++17 -Wall -Wextra -Werror -pedantic -IRedNavi tests/host/navi33_vbios_display_test.cpp -o build/navi33_vbios_display_test
	./build/navi33_vbios_display_test
	$(HOST_CXX) -std=c++17 -Wall -Wextra -Werror -pedantic -IRedNavi tests/host/rn_fb_interrupts_test.cpp -o build/rn_fb_interrupts_test
	./build/rn_fb_interrupts_test
	$(HOST_CXX) -std=c++17 -Wall -Wextra -Werror -pedantic -IRedNaviFB tests/host/rn_fb_attr_policy_test.cpp -o build/rn_fb_attr_policy_test
	./build/rn_fb_attr_policy_test
	$(HOST_CXX) -std=c++17 -Wall -Wextra -Werror -pedantic -IRedNavi tests/host/rn_dcn_lab_test.cpp -o build/rn_dcn_lab_test
	./build/rn_dcn_lab_test
	$(HOST_CXX) -std=c++17 -Wall -Wextra -Werror -pedantic -IRedNavi tests/host/rn_sync_order_test.cpp -o build/rn_sync_order_test
	./build/rn_sync_order_test
	$(HOST_CXX) -std=c++17 -Wall -Wextra -Werror -pedantic -IRedNavi tests/host/rn_gfx_prio_test.cpp -o build/rn_gfx_prio_test
	./build/rn_gfx_prio_test
	cc -std=c11 -Wall -Wextra -Werror -IRedNaviMTL tests/host/rn_shared_direct_test.c -o build/rn_shared_direct_test
	./build/rn_shared_direct_test
	cc -std=c11 -Wall -Wextra -Werror -IRedNaviMTL tests/host/rn_host_import_share_test.c -o build/rn_host_import_share_test
	./build/rn_host_import_share_test
	cc -std=c11 -Wall -Wextra -Werror -IRedNaviMTL tests/host/rn_vm_region_cache_test.c -o build/rn_vm_region_cache_test
	./build/rn_vm_region_cache_test
	cc -std=c11 -Wall -Wextra -Werror -IRedNaviMTL tests/host/rn_surface_rows_test.c -o build/rn_surface_rows_test
	./build/rn_surface_rows_test
	cc -std=c11 -Wall -Wextra -Werror -IRedNaviVideo tests/host/rn_video_shared_surface_test.c -o build/rn_video_shared_surface_test
	./build/rn_video_shared_surface_test
	$(CC) -std=c11 -Wall -Wextra -Werror -IRedNaviMTL tests/host/rn_video_client_test.c -o build/rn_video_client_test
	./build/rn_video_client_test
	$(HOST_CXX) -std=c++17 -Wall -Wextra -Werror -pedantic -IRedNavi tests/host/navi33_p1_test.cpp -o build/navi33_p1_test
	./build/navi33_p1_test
	$(HOST_CXX) -std=c++17 -Wall -Wextra -Werror -pedantic -IRedNavi -Imesa-bridge/include tests/host/navi33_p2_test.cpp -o build/navi33_p2_test
	./build/navi33_p2_test
	$(HOST_CXX) -std=c++17 -Wall -Wextra -Werror -pedantic -IRedNavi tests/host/navi33_runtime_test.cpp -o build/navi33_runtime_test
	./build/navi33_runtime_test
	$(HOST_CXX) -std=c++17 -Wall -Wextra -Werror -pedantic -IRedNavi tests/host/navi33_bootstrap_test.cpp -o build/navi33_bootstrap_test
	./build/navi33_bootstrap_test
	$(HOST_CXX) -std=c++17 -Wall -Wextra -Werror -pedantic -IRedNavi tests/host/navi33_p6_psp_test.cpp -o build/navi33_p6_psp_test
	./build/navi33_p6_psp_test
	$(HOST_CXX) -std=c++17 -Wall -Wextra -Werror -pedantic -IRedNavi tests/host/navi33_p6_psp_boot_plan_test.cpp -o build/navi33_p6_psp_boot_plan_test
	./build/navi33_p6_psp_boot_plan_test
	$(HOST_CXX) -std=c++17 -Wall -Wextra -Werror -pedantic -IRedNavi tests/host/navi33_p6_staging_test.cpp -o build/navi33_p6_staging_test
	./build/navi33_p6_staging_test
	$(HOST_CXX) -std=c++17 -Wall -Wextra -Werror -pedantic -IRedNavi tests/host/navi33_gart_owner_test.cpp -o build/navi33_gart_owner_test
	./build/navi33_gart_owner_test
	$(HOST_CXX) -std=c++17 -Wall -Wextra -Werror -pedantic -IRedNavi tests/host/navi33_fw_pri_dma_owner_test.cpp -o build/navi33_fw_pri_dma_owner_test
	./build/navi33_fw_pri_dma_owner_test
	$(HOST_CXX) -std=c++17 -Wall -Wextra -Werror -pedantic -IRedNavi tests/host/navi33_vram_reservation_test.cpp -o build/navi33_vram_reservation_test
	./build/navi33_vram_reservation_test
	$(HOST_CXX) -std=c++17 -Wall -Wextra -Werror -pedantic -IRedNavi tests/host/navi33_vram_ledger_test.cpp -o build/navi33_vram_ledger_test
	./build/navi33_vram_ledger_test
	$(HOST_CXX) -std=c++17 -Wall -Wextra -Werror -pedantic -IRedNavi tests/host/navi33_allocator_carve_test.cpp -o build/navi33_allocator_carve_test
	./build/navi33_allocator_carve_test
	$(HOST_CXX) -std=c++17 -Wall -Wextra -Werror -pedantic -IRedNavi tests/host/navi33_shared_surface_test.cpp -o build/navi33_shared_surface_test
	./build/navi33_shared_surface_test
	$(HOST_CXX) -std=c++17 -Wall -Wextra -Werror -pedantic -IRedNavi tests/host/navi33_p7_runtime_test.cpp -o build/navi33_p7_runtime_test
	./build/navi33_p7_runtime_test
	$(HOST_CXX) -std=c++17 -Wall -Wextra -Werror -pedantic -IRedNavi tests/host/navi33_p7_postpsp_test.cpp -o build/navi33_p7_postpsp_test
	./build/navi33_p7_postpsp_test
	$(HOST_CXX) -std=c++17 -Wall -Wextra -Werror -pedantic -IRedNavi tests/host/navi33_p7_tmr_plan_test.cpp -o build/navi33_p7_tmr_plan_test
	./build/navi33_p7_tmr_plan_test
	$(HOST_CXX) -std=c++17 -Wall -Wextra -Werror -pedantic -IRedNavi tests/host/navi33_vm_pool_layout_test.cpp -o build/navi33_vm_pool_layout_test
	./build/navi33_vm_pool_layout_test
	$(HOST_CXX) -std=c++17 -Wall -Wextra -Werror -pedantic -IRedNavi tests/host/navi33_p74_setup_tmr_test.cpp -o build/navi33_p74_setup_tmr_test
	./build/navi33_p74_setup_tmr_test
	$(HOST_CXX) -std=c++17 -Wall -Wextra -Werror -pedantic -IRedNavi tests/host/navi33_p75_sdma_test.cpp -o build/navi33_p75_sdma_test
	./build/navi33_p75_sdma_test
	$(HOST_CXX) -std=c++17 -Wall -Wextra -Werror -pedantic -IRedNavi tests/host/navi33_p76_sdma_th1_test.cpp -o build/navi33_p76_sdma_th1_test
	./build/navi33_p76_sdma_th1_test
	$(HOST_CXX) -std=c++17 -Wall -Wextra -Werror -pedantic -IRedNavi tests/host/navi33_p77_gc_pfp_test.cpp -o build/navi33_p77_gc_pfp_test
	./build/navi33_p77_gc_pfp_test
	$(HOST_CXX) -std=c++17 -Wall -Wextra -Werror -pedantic -IRedNavi tests/host/navi33_p78_gc_pfp_p0_test.cpp -o build/navi33_p78_gc_pfp_p0_test
	./build/navi33_p78_gc_pfp_p0_test
	$(HOST_CXX) -std=c++17 -Wall -Wextra -Werror -pedantic -IRedNavi tests/host/navi33_p79_gc_pfp_p1_test.cpp -o build/navi33_p79_gc_pfp_p1_test
	./build/navi33_p79_gc_pfp_p1_test
	$(HOST_CXX) -std=c++17 -Wall -Wextra -Werror -pedantic -IRedNavi tests/host/navi33_p710_gc_me_test.cpp -o build/navi33_p710_gc_me_test
	./build/navi33_p710_gc_me_test
	$(HOST_CXX) -std=c++17 -Wall -Wextra -Werror -pedantic -IRedNavi tests/host/navi33_p711_gc_me_p0_test.cpp -o build/navi33_p711_gc_me_p0_test
	./build/navi33_p711_gc_me_p0_test
	$(HOST_CXX) -std=c++17 -Wall -Wextra -Werror -pedantic -IRedNavi tests/host/navi33_p712_gc_me_p1_test.cpp -o build/navi33_p712_gc_me_p1_test
	./build/navi33_p712_gc_me_p1_test
	$(HOST_CXX) -std=c++17 -Wall -Wextra -Werror -pedantic -IRedNavi tests/host/navi33_p713_stage_expand_test.cpp -o build/navi33_p713_stage_expand_test
	./build/navi33_p713_stage_expand_test
	$(HOST_CXX) -std=c++17 -Wall -Wextra -Werror -pedantic -IRedNavi tests/host/navi33_p713_gc_mec_test.cpp -o build/navi33_p713_gc_mec_test
	./build/navi33_p713_gc_mec_test
	$(HOST_CXX) -std=c++17 -Wall -Wextra -Werror -pedantic -IRedNavi tests/host/navi33_p714_gc_mec_p0_test.cpp -o build/navi33_p714_gc_mec_p0_test
	./build/navi33_p714_gc_mec_p0_test
	$(HOST_CXX) -std=c++17 -Wall -Wextra -Werror -pedantic -IRedNavi tests/host/navi33_p715_gc_mec_p1_test.cpp -o build/navi33_p715_gc_mec_p1_test
	./build/navi33_p715_gc_mec_p1_test
	$(HOST_CXX) -std=c++17 -Wall -Wextra -Werror -pedantic -IRedNavi tests/host/navi33_p716_gc_mec_p2_test.cpp -o build/navi33_p716_gc_mec_p2_test
	./build/navi33_p716_gc_mec_p2_test
	$(HOST_CXX) -std=c++17 -Wall -Wextra -Werror -pedantic -IRedNavi tests/host/navi33_p717_gc_mec_p3_test.cpp -o build/navi33_p717_gc_mec_p3_test
	./build/navi33_p717_gc_mec_p3_test
	$(HOST_CXX) -std=c++17 -Wall -Wextra -Werror -pedantic -IRedNavi tests/host/navi33_p718_rlc_g_test.cpp -o build/navi33_p718_rlc_g_test
	./build/navi33_p718_rlc_g_test
	$(HOST_CXX) -std=c++17 -Wall -Wextra -Werror -pedantic -IRedNavi tests/host/navi33_p719_imu_i_test.cpp -o build/navi33_p719_imu_i_test
	./build/navi33_p719_imu_i_test
	$(HOST_CXX) -std=c++17 -Wall -Wextra -Werror -pedantic -IRedNavi tests/host/navi33_p720_imu_d_test.cpp -o build/navi33_p720_imu_d_test
	./build/navi33_p720_imu_d_test
	$(HOST_CXX) -std=c++17 -Wall -Wextra -Werror -pedantic -IRedNavi tests/host/navi33_p721_mes_sched_code_test.cpp -o build/navi33_p721_mes_sched_code_test
	./build/navi33_p721_mes_sched_code_test
	$(HOST_CXX) -std=c++17 -Wall -Wextra -Werror -pedantic -IRedNavi tests/host/navi33_p722_mes_sched_data_test.cpp -o build/navi33_p722_mes_sched_data_test
	./build/navi33_p722_mes_sched_data_test
	$(HOST_CXX) -std=c++17 -Wall -Wextra -Werror -pedantic -IRedNavi tests/host/navi33_p723_mes_kiq_code_test.cpp -o build/navi33_p723_mes_kiq_code_test
	./build/navi33_p723_mes_kiq_code_test
	$(HOST_CXX) -std=c++17 -Wall -Wextra -Werror -pedantic -IRedNavi tests/host/navi33_p724_mes_kiq_data_test.cpp -o build/navi33_p724_mes_kiq_data_test
	./build/navi33_p724_mes_kiq_data_test
	$(HOST_CXX) -std=c++17 -Wall -Wextra -Werror -pedantic -IRedNavi tests/host/navi33_p725_rlc_autoload_test.cpp -o build/navi33_p725_rlc_autoload_test
	./build/navi33_p725_rlc_autoload_test
	$(HOST_CXX) -std=c++17 -Wall -Wextra -Werror -pedantic -IRedNavi tests/host/navi33_rlc_readonly_preflight_test.cpp -o build/navi33_rlc_readonly_preflight_test
	./build/navi33_rlc_readonly_preflight_test
	$(HOST_CXX) -std=c++17 -Wall -Wextra -Werror -pedantic -IRedNavi tests/host/navi33_smu_mailbox_admission_test.cpp -o build/navi33_smu_mailbox_admission_test
	./build/navi33_smu_mailbox_admission_test
	$(HOST_CXX) -std=c++17 -Wall -Wextra -Werror -pedantic -IRedNavi tests/host/navi33_smu_mailbox_roundtrip_test.cpp -o build/navi33_smu_mailbox_roundtrip_test
	./build/navi33_smu_mailbox_roundtrip_test
	$(HOST_CXX) -std=c++17 -Wall -Wextra -Werror -pedantic -pthread -IRedNavi tests/host/navi33_smu_lifetime_latch_test.cpp -o build/navi33_smu_lifetime_latch_test
	./build/navi33_smu_lifetime_latch_test
	$(HOST_CXX) -std=c++17 -Wall -Wextra -Werror -pedantic -IRedNavi tests/host/navi33_smu_provider_owner_audit_test.cpp -o build/navi33_smu_provider_owner_audit_test
	./build/navi33_smu_provider_owner_audit_test
	$(HOST_CXX) -std=c++17 -Wall -Wextra -Werror -pedantic -IRedNavi tests/host/navi33_late_provider_open_audit_test.cpp -o build/navi33_late_provider_open_audit_test
	./build/navi33_late_provider_open_audit_test
	python3 -m unittest discover -s tests/host -p navi33_late_provider_static_test.py
	$(HOST_CXX) -std=c++17 -Wall -Wextra -Werror -pedantic -IRedNavi tests/host/navi33_xnu_access_evidence_test.cpp -o build/navi33_xnu_access_evidence_test
	./build/navi33_xnu_access_evidence_test
	python3 -m unittest discover -s tests/host -p navi33_xnu_access_review_test.py
	python3 -m unittest discover -s tests/host -p rn_identity_review_test.py
	python3 -m unittest discover -s tests/host -p rn_desktop_admission_audit_test.py
	python3 -m unittest discover -s tests/host -p rn_discord_krisp_test.py
	python3 -m unittest discover -s tests/host -p rn_pr_evidence_test.py
	python3 -m unittest discover -s tests/host -p rn_upstream_intake_test.py
	python3 -m unittest discover -s tests/host -p rn_build_inputs_test.py
	python3 -m unittest discover -s tests/host -p rn_ffmpeg_manifest_test.py
	python3 -m unittest discover -s tests/host -p rn_kext_firmware_manifest_test.py
	python3 -m unittest discover -s tests/host -p rn_m2v_build_test.py
	python3 -m unittest discover -s tests/host -p rn_test_admission_test.py
	python3 -m unittest discover -s tests/host -p navi33_mp1_source_inventory_test.py
	$(HOST_CXX) -std=c++17 -Wall -Wextra -Werror -pedantic -IRedNavi tests/host/navi33_p735_passive_mp1_read_plan_test.cpp -o build/navi33_p735_passive_mp1_read_plan_test
	./build/navi33_p735_passive_mp1_read_plan_test
	python3 -m unittest discover -s tests/host -p navi33_p735_passive_mmio_source_test.py
	$(HOST_CXX) -std=c++17 -Wall -Wextra -Werror -pedantic -pthread -IRedNavi tests/host/navi33_p736_mp1_response_sampler_test.cpp -o build/navi33_p736_mp1_response_sampler_test
	./build/navi33_p736_mp1_response_sampler_test
	python3 -m unittest discover -s tests/host -p navi33_p736_kernel_mmio_audit_test.py
	$(HOST_CXX) -std=c++17 -Wall -Wextra -Werror -pedantic -pthread -IRedNavi tests/host/navi33_p737_passive_triplet_test.cpp -o build/navi33_p737_passive_triplet_test
	./build/navi33_p737_passive_triplet_test
	python3 -m unittest discover -s tests/host -p navi33_p737_kernel_mmio_static_test.py
	python3 -m unittest discover -s tests/host -p navi33_p737_transaction_evidence_test.py
	python3 -m unittest discover -s tests/host -p navi33_p738_ownership_audit_test.py
	python3 -m unittest discover -s tests/host -p navi33_p739_writer_provenance_test.py
	$(HOST_CXX) -std=c++17 -Wall -Wextra -Werror -pthread -DRN_HOST_TEST -Icompat/include -IRedNavi tests/host/navi33_smu_host_mutex_test.cpp RedNavi/smu13.cpp tests/host/host_hooks.cpp -o build/navi33_smu_host_mutex_test
	./build/navi33_smu_host_mutex_test
	python3 -m unittest discover -s tests/host -p navi33_smu_writer_audit_test.py
	$(HOST_CXX) -std=c++17 -Wall -Wextra -Werror -pedantic -IRedNavi tests/host/navi33_smu_dpm_test.cpp -o build/navi33_smu_dpm_test
	./build/navi33_smu_dpm_test
	$(HOST_CXX) -std=c++17 -Wall -Wextra -Werror -pedantic -IRedNavi tests/host/navi33_smu_telemetry_test.cpp -o build/navi33_smu_telemetry_test
	./build/navi33_smu_telemetry_test
	$(HOST_CXX) -std=c++17 -Wall -Wextra -Werror -pedantic -IRedNavi tests/host/navi33_smu_governor_test.cpp -o build/navi33_smu_governor_test
	./build/navi33_smu_governor_test
	$(HOST_CXX) -std=c++17 -Wall -Wextra -Werror -pedantic -IRedNavi tests/host/navi33_gov_activity_test.cpp -o build/navi33_gov_activity_test
	./build/navi33_gov_activity_test
	python3 -m unittest discover -s tests/host -p navi33_owner_snapshot_test.py
	$(HOST_CXX) -std=c++17 -Wall -Wextra -Werror -pedantic -IRedNavi tests/host/navi33_mp1_fwflags_smn_probe_test.cpp -o build/navi33_mp1_fwflags_smn_probe_test
	./build/navi33_mp1_fwflags_smn_probe_test
	$(HOST_CXX) -std=c++17 -Wall -Wextra -Werror -pedantic -IRedNavi tests/host/navi33_gc_queue_bringup_test.cpp -o build/navi33_gc_queue_bringup_test
	./build/navi33_gc_queue_bringup_test
	$(HOST_CXX) -std=c++17 -Wall -Wextra -Werror -pedantic -IRedNavi tests/host/rn_queue_hang_policy_test.cpp -o build/rn_queue_hang_policy_test
	./build/rn_queue_hang_policy_test
	$(HOST_CXX) -std=c++17 -Wall -Wextra -Werror -pedantic -IRedNavi tests/host/rn_client_wait_test.cpp -o build/rn_client_wait_test
	./build/rn_client_wait_test
	python3 -m unittest discover -s tests/host -p navi33_queue_hang_gate_test.py
	$(HOST_CXX) -std=c++17 -Wall -Wextra -Werror -pedantic -IRedNavi tests/host/navi33_p7_pmfw_test.cpp -o build/navi33_p7_pmfw_test
	./build/navi33_p7_pmfw_test
	$(HOST_CXX) -std=c++17 -Wall -Wextra -Werror -pedantic -IRedNavi tests/host/navi33_linux_boot_parity_test.cpp -o build/navi33_linux_boot_parity_test
	./build/navi33_linux_boot_parity_test
	$(HOST_CXX) -std=c++17 -Wall -Wextra -Werror -pedantic -IRedNavi tests/host/dma_pages_test.cpp -o build/dma_pages_test
	./build/dma_pages_test
	$(HOST_CXX) -std=c++17 -Wall -Wextra -Werror -pedantic -IRedNavi tests/host/mes_workspace_test.cpp -o build/mes_workspace_test
	./build/mes_workspace_test
	$(HOST_CXX) -std=c++17 -Wall -Wextra -Werror -pedantic -Wno-gnu-anonymous-struct -Wno-nested-anon-types -IRedNavi tests/host/navi33_vm_invalidate_test.cpp -o build/navi33_vm_invalidate_test
	./build/navi33_vm_invalidate_test
	$(HOST_CXX) -std=c++17 -Wall -Wextra -Werror -pedantic -IRedNavi tests/host/navi33_vm_plan_test.cpp -o build/navi33_vm_plan_test
	./build/navi33_vm_plan_test
	$(HOST_CXX) -std=c++17 -Wall -Wextra -Werror -pedantic -IRedNavi tests/host/navi33_vm_test.cpp -o build/navi33_vm_test
	./build/navi33_vm_test
	$(HOST_CXX) -std=c++17 -Wall -Wextra -Werror -pedantic -IRedNavi tests/host/navi33_vm_mux_test.cpp -o build/navi33_vm_mux_test
	./build/navi33_vm_mux_test
	$(HOST_CXX) -std=c++17 -Wall -Wextra -Werror -pedantic -IRedNavi tests/host/rn_va_ranges_test.cpp -o build/rn_va_ranges_test
	./build/rn_va_ranges_test
	$(HOST_CXX) -std=c++17 -Wall -Wextra -Werror -pedantic -IRedNavi tests/host/rn_submission_lookup_test.cpp -o build/rn_submission_lookup_test
	./build/rn_submission_lookup_test
	$(HOST_CXX) -std=c++17 -Wall -Wextra -Werror -pedantic -IRedNavi tests/host/rn_share_test.cpp -o build/rn_share_test
	./build/rn_share_test
	$(HOST_CXX) -std=c++17 -Wall -Wextra -Werror -pedantic -IRedNavi tests/host/navi33_vram_pool_test.cpp -o build/navi33_vram_pool_test
	./build/navi33_vram_pool_test
	$(HOST_CXX) -std=c++17 -Wall -Wextra -Werror -pedantic -IRedNavi tests/host/navi33_visible_pool_test.cpp -o build/navi33_visible_pool_test
	./build/navi33_visible_pool_test
	python3 tests/host/navi33_vm_gate_test.py
	$(HOST_CXX) -std=c++17 -Wall -Wextra -Werror -pedantic -Wno-gnu-anonymous-struct -Wno-nested-anon-types -IRedNavi tests/host/navi33_dev_info_test.cpp -o build/navi33_dev_info_test
	./build/navi33_dev_info_test
	$(HOST_CXX) -std=c++17 -Wall -Wextra -Werror -DRN_HOST_TEST -Itests/host/stubs -Icompat/include -IRedNavi \
		tests/host/mes_runtime_reject_test.cpp RedNavi/gfx11.cpp -o build/mes_runtime_reject_test
	./build/mes_runtime_reject_test
	$(HOST_CXX) -std=c++17 -Wall -Wextra -Werror -DRN_HOST_TEST -Itests/host/stubs -Icompat/include -IRedNavi \
		tests/host/mes_runtime_submit_test.cpp -o build/mes_runtime_submit_test
	./build/mes_runtime_submit_test
	$(HOST_CXX) -std=c++17 -Wall -Wextra -Werror -DRN_HOST_TEST -Itests/host/stubs -Icompat/include -IRedNavi \
		tests/host/navi33_mes_reset_test.cpp -o build/navi33_mes_reset_test
	./build/navi33_mes_reset_test
	$(HOST_CXX) -std=c++17 -Wall -Wextra -Werror -pedantic -IRedNavi tests/host/navi33_irq_owner_policy_test.cpp -o build/navi33_irq_owner_policy_test
	./build/navi33_irq_owner_policy_test
	$(HOST_CXX) -std=c++17 -Wall -Wextra -Werror -DRN_HOST_TEST -Itests/host/stubs -Icompat/include -IRedNavi \
		tests/host/navi33_irq_owner_test.cpp -o build/navi33_irq_owner_test
	./build/navi33_irq_owner_test
	$(HOST_CXX) -std=c++17 -Wall -Wextra -Werror -pedantic -IRedNavi tests/host/navi33_irq_eop_test.cpp -o build/navi33_irq_eop_test
	./build/navi33_irq_eop_test
	python3 -m unittest discover -s tests/host -p navi33_irq_eop_mask_test.py
	python3 -m unittest discover -s tests/host -p navi33_irq_gate_test.py
	$(HOST_CXX) -std=c++17 -Wall -Wextra -Werror -pedantic -IRedNavi tests/host/navi33_dcn_vbl_irq_test.cpp -o build/navi33_dcn_vbl_irq_test
	./build/navi33_dcn_vbl_irq_test
	python3 -m unittest discover -s tests/host -p navi33_dcn_vbl_irq_gate_test.py
	python3 -m unittest discover -s tests/host -p navi33_gfx_queue_gate_test.py
	python3 -m unittest discover -s tests/host -p 'navi33_pci_resources_test.py'
	python3 -m unittest discover -s tests/host -p 'navi33_diag_isolation_test.py'
	python3 -m unittest discover -s tests/host -p 'navi33_p6_firmware_audit_test.py'
	python3 -m unittest discover -s tests/host -p 'navi33_p6_firmware_generator_test.py'
	python3 -m unittest discover -s tests/host -p 'navi33_smu_firmware_generator_test.py'
	python3 -m unittest discover -s tests/host -p 'navi33_sdma_firmware_generator_test.py'
	python3 -m unittest discover -s tests/host -p 'navi33_gc_pfp_firmware_generator_test.py'
	python3 -m unittest discover -s tests/host -p 'navi33_gc_me_firmware_generator_test.py'
	python3 -m unittest discover -s tests/host -p 'navi33_gc_mec_firmware_generator_test.py'
	python3 -m unittest discover -s tests/host -p 'navi33_gc_rlc_firmware_generator_test.py'
	python3 -m unittest discover -s tests/host -p 'navi33_gc_imu_firmware_generator_test.py'
	python3 -m unittest discover -s tests/host -p 'navi33_mes_firmware_generator_test.py'
	$(HOST_CXX) -std=c++17 -Wall tests/host/asic_test.cpp RedNavi/asic.cpp RedNavi/asic_navi32.cpp RedNavi/asic_navi33.cpp -o build/asic_test
	./build/asic_test
	python3 -I tests/host/compare_discovery_test.py
	python3 -I tests/host/decode_discovery_test.py
	$(CC) -std=c11 -Wall -Wextra -Werror -DRN_HAVE_FFMPEG_HEADERS=0 -IRedNaviVideo tests/host/rn_vk_video_test.c RedNaviVideo/rn_vk_video.c -ldl -lpthread -o build/rn_vk_video_test
	./build/rn_vk_video_test
	$(CC) -std=c11 -Wall -Wextra $(HOST_VK_HEADERS) -Ibuild/toolchain/vulkan-headers/include tests/host/rn_caps_test.c -pthread -ldl -o build/rn_caps_test
	./build/rn_caps_test
	env -u RN_MTL_TILE_SHADERS ./build/rn_caps_test --interlock-only
	RN_MTL_TILE_SHADERS=1 ./build/rn_caps_test --interlock-only
	$(CC) -std=c11 -Wall -Wextra $(HOST_VK_HEADERS) -Ibuild/toolchain/vulkan-headers/include tests/host/rn_image_cache_budget_test.c -pthread -ldl -o build/rn_image_cache_budget_test
	./build/rn_image_cache_budget_test
	$(CC) -std=c11 -Wall -Wextra -Werror -IRedNaviMTL tests/host/rn_admission_test.c RedNaviMTL/rn_admission.c -o build/rn_admission_test
	./build/rn_admission_test
	$(HOST_CXX) -std=c++17 -Wall -Wextra -Werror -pedantic -IRedNavi tests/host/navi33_sdma_queue_test.cpp -o build/navi33_sdma_queue_test
	./build/navi33_sdma_queue_test
	$(HOST_CXX) -std=c++17 -Wall -Wextra -Werror -pedantic -IRedNavi tests/host/rn_gpu_client_policy_test.cpp -o build/rn_gpu_client_policy_test
	./build/rn_gpu_client_policy_test
	$(HOST_CXX) -std=c++17 -Wall -Wextra -Werror -pedantic -IRedNavi tests/host/navi33_vm_hugepage_test.cpp -o build/navi33_vm_hugepage_test
	./build/navi33_vm_hugepage_test
	$(HOST_CXX) -std=c++17 -Wall -Wextra -Werror -pedantic -IRedNavi tests/host/navi33_hang_recovery_test.cpp -o build/navi33_hang_recovery_test
	./build/navi33_hang_recovery_test
	$(HOST_CXX) -std=c++17 -Wall -Wextra -Werror -pedantic -IRedNavi tests/host/navi33_gfxoff_test.cpp -o build/navi33_gfxoff_test
	./build/navi33_gfxoff_test
	$(HOST_CXX) -std=c++17 -Wall -Wextra -Werror -pedantic -IRedNavi tests/host/navi33_gfx_cg_test.cpp -o build/navi33_gfx_cg_test
	./build/navi33_gfx_cg_test
	$(HOST_CXX) -std=c++17 -Wall -Wextra -Werror -pedantic -IRedNavi tests/host/rn_accel_perf_stats_test.cpp -o build/rn_accel_perf_stats_test
	./build/rn_accel_perf_stats_test
	$(CC) -std=c11 -Wall -Wextra -Werror -Itools tests/host/rn_frame_stats_test.c -o build/rn_frame_stats_test
	./build/rn_frame_stats_test
	$(HOST_CXX) -std=c++17 -Wall -Wextra -Werror -pedantic -IRedNavi tests/host/navi33_pm_suspend_test.cpp -o build/navi33_pm_suspend_test
	./build/navi33_pm_suspend_test
	$(CC) -std=c11 -Wall -Wextra -Werror $(HOST_ENCODE_HEADERS) -Ibuild/toolchain/vulkan-headers/include -IRedNaviVideo tests/host/rn_vk_video_encode_test.c RedNaviVideo/rn_vk_video_encode.c -o build/rn_vk_video_encode_test
	./build/rn_vk_video_encode_test
	$(CC) -std=c11 -O2 -Wall -Wextra -Werror $(HOST_SHIM_FLAGS) -fvisibility=hidden -Ibuild/toolchain/vulkan-headers/include mesa-bridge/tools/rn_vk_loader_shim.c -o build/libvulkan.1.test.dylib
	@for sym in vkCreateInstance vkCreateDevice vkQueueSubmit2 vkCmdBeginRendering vkCopyMemoryToImage vkCmdPushDescriptorSet vkCreateMetalSurfaceEXT vkCreateMacOSSurfaceMVK vkCreateSwapchainKHR; do \
		$(HOST_SHIM_NM) build/libvulkan.1.test.dylib | grep -q " $(HOST_SHIM_PREFIX)$$sym$$" || { echo "missing loader shim export $$sym"; exit 1; }; \
	done
	@rm -f build/libvulkan.1.test.dylib
	$(CC) -std=c11 -Wall -Wextra -Werror -IRedNaviMTL tests/host/rn_air_abi_test.c -o build/rn_air_abi_test
	./build/rn_air_abi_test
	python3 -m unittest discover -s tests/host -p 'rn_repo_lint_test.py'
	python3 -m unittest discover -s tests/host -p 'rn_commit_lint_test.py'
	python3 -m unittest discover -s tests/host -p 'rn_air_verify_test.py'
	python3 -m unittest discover -s tests/host -p 'rn_kernel_safety_gates_test.py'
	python3 tools/rn_repo_lint.py --all
	python3 tests/host/wsi_mailbox_test.py

# Exercise optional firmware call sites without embedding or linking any firmware.
# The declaration-only fixture is visible exclusively to this syntax check.
check-kernel-firmware:
	$(CXX) $(CXXFLAGS) -DRN_HAVE_GC_FW -DRN_COMPILE_ONLY_FIRMWARE -Itests/compile -fsyntax-only RedNavi/kern_probe.cpp

check-kernel-psp-firmware:
	$(CXX) $(CXXFLAGS) -DRN_HAVE_PSP_FW -DRN_HAVE_SMU_FW -DRN_HAVE_NAVI33_SDMA_FW -DRN_HAVE_NAVI33_GC_PFP_FW -DRN_HAVE_NAVI33_GC_ME_FW -DRN_HAVE_NAVI33_GC_MEC_FW -DRN_HAVE_NAVI33_GC_RLC_FW -DRN_HAVE_NAVI33_GC_IMU_FW -DRN_HAVE_NAVI33_MES_FW -DRN_HAVE_NAVI33_VCN_FW -Itests/compile -fsyntax-only RedNavi/kern_probe.cpp

# Force compilation of the dangerous opt-in path under a fake fixture;
# no GPU hardware writes are performed by -fsyntax-only.
check-kernel-rlc-autoload:
	$(CXX) $(CXXFLAGS) -DRN_HAVE_NAVI33_MES_FW -DRN_ENABLE_NAVI33_RLC_AUTOLOAD_UNSAFE -Itests/compile -fsyntax-only RedNavi/kern_probe.cpp

build/rn_surface_writers_test: tests/host/rn_surface_writers_test.m RedNaviMTL/rn_surface_writers.h RedNaviMTL/rn_surface_import_alias.h
	@mkdir -p build
	$(CC) -O3 -Wall -Wextra -Werror -fobjc-arc -IRedNaviMTL -framework Foundation $< -o $@

# Optional Metal bridge unit test: needs the local Vulkan headers, no GPU.
build/metal_descriptor_pool_test: tests/host/metal_descriptor_pool_test.c RedNaviMTL/rn_vk.c RedNaviMTL/rn_vk.h $(RN_VK_SHADER_HEADERS) RedNaviMTL/rn_profile.h
	@mkdir -p build
	$(CC) $(CPPFLAGS) $(CFLAGS) -Wall -Wextra -Ibuild/toolchain/vulkan-headers/include $< -pthread -ldl -o $@

test-metal-descriptor-pool: build/metal_descriptor_pool_test
	env -u RN_VK_DISABLE_DESCRIPTOR_CACHE ./build/metal_descriptor_pool_test
	RN_VK_DISABLE_DESCRIPTOR_CACHE=1 ./build/metal_descriptor_pool_test

build/metal_descriptor_array_test: tests/host/metal_descriptor_array_test.c RedNaviMTL/rn_vk.c RedNaviMTL/rn_vk.h $(RN_VK_SHADER_HEADERS) RedNaviMTL/rn_profile.h
	@mkdir -p build
	$(CC) $(CPPFLAGS) $(CFLAGS) -Wall -Wextra -Ibuild/toolchain/vulkan-headers/include $< -pthread -ldl -o $@

test-metal-descriptor-array: build/metal_descriptor_array_test
	./build/metal_descriptor_array_test

# A texture nobody has written reads as zeros (no stale slab or pool VRAM): local Vulkan headers, no GPU.
build/metal_uninit_image_zero_test: tests/host/metal_uninit_image_zero_test.c RedNaviMTL/rn_vk.c RedNaviMTL/rn_vk.h $(RN_VK_SHADER_HEADERS) RedNaviMTL/rn_profile.h
	@mkdir -p build
	$(CC) $(CPPFLAGS) $(CFLAGS) -Wall -Wextra -Ibuild/toolchain/vulkan-headers/include $< -pthread -ldl -o $@

test-metal-uninit-image-zero: build/metal_uninit_image_zero_test
	./build/metal_uninit_image_zero_test

# A compressed texture-to-texture copy sized in whole blocks ends at the edge of a small level: local Vulkan headers, no GPU.
build/metal_compressed_copy_extent_test: tests/host/metal_compressed_copy_extent_test.c RedNaviMTL/rn_vk.c RedNaviMTL/rn_vk.h $(RN_VK_SHADER_HEADERS) RedNaviMTL/rn_profile.h
	@mkdir -p build
	$(CC) $(CPPFLAGS) $(CFLAGS) -Wall -Wextra -Ibuild/toolchain/vulkan-headers/include $< -pthread -ldl -o $@

test-metal-compressed-copy-extent: build/metal_compressed_copy_extent_test
	./build/metal_compressed_copy_extent_test

.PHONY: all clean test mtl diag navi33-p4 check-kernel-firmware check-kernel-psp-firmware check-kernel-rlc-autoload test-metal-descriptor-pool test-metal-uninit-image-zero test-metal-compressed-copy-extent


build/metal_pipeline_test build/metal_pipeline_test_caret: tests/host/metal_pipeline_test.c RedNaviMTL/rn_vk.c RedNaviMTL/rn_vk.h $(wildcard RedNaviMTL/rn_vk*.inc) $(RN_VK_SHADER_HEADERS) RedNaviMTL/rn_profile.h RedNaviMTL/rn_surface_rows.h
	@mkdir -p build
	$(CC) $(CPPFLAGS) $(CFLAGS) -Wall -Wextra -Ibuild/toolchain/vulkan-headers/include $< -pthread -ldl -o $@

# Opt-in RX 7600 offscreen timing only. Never run hardware from make test.
build/metal_pipe_stages: tests/host/metal_pipe_stages.c tests/host/metal_pipe_patch.inc RedNaviMTL/rn_vk.c $(wildcard RedNaviMTL/rn_vk*.inc RedNaviMTL/*.h) $(RN_VK_SHADER_HEADERS) mesa-bridge/test/vk_draw_spv.h tools/rn_mtl_color_spv.h
	@mkdir -p build
	$(CC) $(CPPFLAGS) $(CFLAGS) -O2 -Wall -Wextra -Ibuild/toolchain/vulkan-headers/include $< -pthread -ldl -framework IOSurface -framework CoreFoundation -o $@

build/metal_pipeline_test_caret: CPPFLAGS += -DRN_VK_CARET_TRACE

build/caret_bench_test: tests/host/caret_bench_test.c RedNaviMTL/rn_vk_caret_bench.inc
	@mkdir -p build
	$(CC) $(CPPFLAGS) $(CFLAGS) -Wall -Wextra $< -pthread -o $@

.PHONY: test-metal-pipeline
test-metal-pipeline: build/metal_pipeline_test build/metal_pipeline_test_caret build/caret_bench_test
	python3 tests/host/metal_pipeline_trace_test.py $<
	python3 tests/host/caret_trace_test.py $< build/metal_pipeline_test_caret
	./build/caret_bench_test
	python3 -m unittest discover -s tests/host -p 'test_rn_metal_perf_ab.py'

# This harness catches validation exceptions and checks ownership after unwinding.
build/metal_command_lifecycle_bench: MTL_OBJCFLAGS += -O3
build/metal_command_lifecycle_test build/metal_command_lifecycle_bench: tests/host/metal_command_lifecycle_test.m tests/host/metal_composite.inc Makefile tools/rn_mtl_perf.h tools/rn_mtl_atlas_bench.m tests/host/metal_hazard_graph.h tests/host/metal_nocopy_scatter_test.h tests/host/metal_swiftshader_guard.h mesa-bridge/test/vk_draw_spv.h tools/rn_mtl_color_spv.h RedNaviMTL/compute.m $(wildcard RedNaviMTL/rn_mtl3*.inc RedNaviMTL/rn_mtl4*.inc RedNaviMTL/rn_vk*.inc) RedNaviMTL/rn_admission.c RedNaviMTL/rn_caps.c RedNaviMTL/rn_vk.c RedNaviMTL/rn_air.c RedNaviMTL/metallib.c RedNaviMTL/rn_hang.c RedNaviMTL/rn_vt_bridge.m RedNaviVideo/rn_vk_video.c RedNaviVideo/rn_vk_video.h RedNaviVideo/rn_vk_video_encode.c RedNaviVideo/rn_vk_video_encode.h RedNaviVideo/rn_venc_csc_spv.h RedNaviVideo/rn_cv_video.h RedNaviVideo/rn_video_layout.h RedNaviVideo/rn_video_shared_surface.h RedNaviVideo/rn_video_xfer_profile.h $(wildcard RedNaviMTL/*.h)
	@mkdir -p build
	$(CC) $(MTL_OBJCFLAGS) $(MTL_VIDEO_CFLAGS) -Ibuild/toolchain/vulkan-headers/include -IRedNaviVideo -IRedNaviMTL $< tools/rn_mtl_atlas_bench.m RedNaviMTL/rn_admission.c RedNaviMTL/rn_caps.c RedNaviMTL/rn_vk.c RedNaviMTL/rn_air.c RedNaviMTL/metallib.c RedNaviMTL/rn_hang.c RedNaviMTL/rn_vt_bridge.m RedNaviVideo/rn_vk_video.c RedNaviVideo/rn_vk_video_encode.c \
		-framework Foundation -framework Metal -framework IOKit -framework IOSurface -framework CoreGraphics -framework ImageIO -framework VideoToolbox -framework CoreMedia -framework CoreVideo -lcompression -o $@

build/metal_pso_flight_test: tests/host/metal_pso_flight_test.m RedNaviMTL/rn_pso_flight.h RedNaviMTL/rn_profile.h Makefile
	@mkdir -p build
	$(CC) $(MTL_OBJCFLAGS) -IRedNaviMTL $< -framework Foundation -o $@

.PHONY: test-metal-command-lifecycle
test-metal-command-lifecycle: build/metal_command_lifecycle_test build/metal_pso_flight_test
	./build/metal_pso_flight_test
	RN_MTL_ASYNC_FRAMES=1 ./build/metal_command_lifecycle_test

.PHONY: test-metal-software-vulkan
test-metal-software-vulkan:
	sh scripts/test_metal_software_vulkan.sh

build/metal_hang_test: tests/host/metal_hang_test.c RedNaviMTL/rn_hang.c RedNaviMTL/rn_hang.h
	@mkdir -p build
	$(CC) $(CPPFLAGS) $(CFLAGS) -Wall -Wextra $< -pthread -o $@

.PHONY: test-metal-hang
test-metal-hang: build/metal_hang_test
	./build/metal_hang_test

build/wsi_darwin_metal_test: tests/host/wsi_darwin_metal_test.m mesa-bridge/src/wsi_common_darwin_metal.m mesa-bridge/src/wsi_common_darwin_metal.h
	@mkdir -p build
	$(CC) -fobjc-arc -Wall -Wextra -Werror -Imesa-bridge/src tests/host/wsi_darwin_metal_test.m mesa-bridge/src/wsi_common_darwin_metal.m \
		-framework Foundation -framework QuartzCore -framework IOSurface -o $@

.PHONY: test-wsi-darwin-metal
test-wsi-darwin-metal: build/wsi_darwin_metal_test
	./build/wsi_darwin_metal_test

build/vk_loader_mock_icd.dylib: tests/host/vk_loader_mock_icd.c
	@mkdir -p build
	clang -std=c11 -O2 -Wall -Wextra -Werror -dynamiclib -arch x86_64 -mmacosx-version-min=12.0 -fvisibility=hidden \
		-DMOCK_KIND=0 -Ibuild/toolchain/vulkan-headers/include $< -o $@
	$(call SIGN,$@)

build/vk_loader_mock_fallback.dylib: tests/host/vk_loader_mock_icd.c
	@mkdir -p build
	clang -std=c11 -O2 -Wall -Wextra -Werror -dynamiclib -arch x86_64 -mmacosx-version-min=12.0 -fvisibility=hidden \
		-DMOCK_KIND=1 -Ibuild/toolchain/vulkan-headers/include $< -o $@
	$(call SIGN,$@)

build/vk_loader_shim_test: tests/host/vk_loader_shim_test.c
	@mkdir -p build
	clang -std=c11 -O2 -Wall -Wextra -Werror -arch x86_64 -mmacosx-version-min=12.0 \
		-Ibuild/toolchain/vulkan-headers/include $< -ldl -o $@

.PHONY: test-vk-loader-shim
test-vk-loader-shim: $(OUT)/libvulkan.1.dylib build/vk_loader_mock_icd.dylib build/vk_loader_mock_fallback.dylib build/vk_loader_shim_test
	./build/vk_loader_shim_test "$(abspath $(OUT)/libvulkan.1.dylib)" "$(abspath build/vk_loader_mock_icd.dylib)" "$(abspath build/vk_loader_mock_fallback.dylib)"

.PHONY: vk-global-status vk-global-install vk-global-install-user vk-global-uninstall vk-global-probe
vk-global-status:
	bash scripts/rn_vulkan_global.sh status

vk-global-install: $(OUT)/libvulkan.1.dylib
	bash scripts/rn_vulkan_global.sh install --loader "$(abspath $(OUT)/libvulkan.1.dylib)"

vk-global-install-user: $(OUT)/libvulkan.1.dylib
	bash scripts/rn_vulkan_global.sh install --user --loader "$(abspath $(OUT)/libvulkan.1.dylib)"

vk-global-uninstall:
	bash scripts/rn_vulkan_global.sh uninstall

build/vk_global_passthrough_probe: tools/vk_global_passthrough_probe.m
	@mkdir -p build
	clang -O2 -Wall -Wextra -fobjc-arc -arch x86_64 -mmacosx-version-min=12.0 \
		-Ibuild/toolchain/vulkan-headers/include $< -framework Cocoa -framework QuartzCore -ldl -o $@

vk-global-probe: build/vk_global_passthrough_probe
	./build/vk_global_passthrough_probe

# CoreSimulator translation cache fixture. Runs on macOS without Metal or a GPU driver.
AIR_SIM_TEST_DIR := build/air-sim-resource-cache-test
AIR_SIM_TEST_LIB := $(AIR_SIM_TEST_DIR)/librn_air2spirv.dylib
AIR_SIM_TEST_EXE := $(AIR_SIM_TEST_DIR)/air_sim_resource_cache_test

$(AIR_SIM_TEST_LIB): tests/host/air_sim_resource_translator.c RedNaviMTL/rn_air.h
	@mkdir -p $(AIR_SIM_TEST_DIR)
	$(CC) $(CPPFLAGS) $(CFLAGS) -dynamiclib $< -o $@

$(AIR_SIM_TEST_EXE): tests/host/air_sim_resource_cache_test.c RedNaviMTL/rn_air.c $(wildcard RedNaviMTL/*.h)
	@mkdir -p $(AIR_SIM_TEST_DIR)
	$(CC) $(CPPFLAGS) $(CFLAGS) -Ibuild/toolchain/vulkan-headers/include $(filter %.c,$^) -pthread -ldl -o $@

.PHONY: test-air-sim-resource-cache
test-air-sim-resource-cache: $(AIR_SIM_TEST_EXE) $(AIR_SIM_TEST_LIB)
	@set -eu; tmp=$$(mktemp -d); trap 'rm -rf "$$tmp"' EXIT; \
	export RN_AIR_TRANSLATOR_DIR="$(abspath $(AIR_SIM_TEST_DIR))"; \
	unset RN_AIR_NO_CACHE RN_AIR_NO_MEMORY_CACHE RN_AIR_CACHE_ONLY RN_AIR_SIM_RESOURCE_CACHE; \
	RN_AIR_CACHE_DIR="$$tmp/default" $(AIR_SIM_TEST_EXE) SimMetalHost 64 "$(abspath $(AIR_SIM_TEST_LIB))"; \
	RN_AIR_SIM_RESOURCE_CACHE=1 RN_AIR_CACHE_DIR="$$tmp/non-sim" $(AIR_SIM_TEST_EXE) WindowServer 64 "$(abspath $(AIR_SIM_TEST_LIB))"; \
	RN_AIR_SIM_RESOURCE_CACHE=1 RN_AIR_NO_MEMORY_CACHE=1 RN_AIR_CACHE_DIR="$$tmp/disabled" $(AIR_SIM_TEST_EXE) SimMetalHost 64 "$(abspath $(AIR_SIM_TEST_LIB))"; \
	RN_AIR_SIM_RESOURCE_CACHE=1 RN_AIR_CACHE_DIR="$$tmp/render" $(AIR_SIM_TEST_EXE) SimRenderServer 1 "$(abspath $(AIR_SIM_TEST_LIB))"; \
	RN_AIR_SIM_RESOURCE_CACHE=1 RN_AIR_CACHE_DIR="$$tmp/worker" $(AIR_SIM_TEST_EXE) 'SimMetalHost (iPhone)' 1 "$(abspath $(AIR_SIM_TEST_LIB))"

# The VCN decoder registered with VideoToolbox, on the card: hardware sessions against the software decoder.
build/rn_vt_decoder_test: tests/video/rn_vt_decoder_test.m Makefile
	@mkdir -p build
	clang -fobjc-arc -Wall -Wextra -o $@ $< -framework Foundation -framework VideoToolbox -framework CoreMedia -framework CoreVideo -framework IOKit

.PHONY: test-vt-decoder
test-vt-decoder: $(MTLBUNDLE) build/rn_vt_decoder_test
	build/rn_vt_decoder_test "$(MTLBUNDLE)"

# MP4 input via AVAssetReader passthrough. Redirect stdout to a raw reference file.
build/rn_decode_vector: tests/video/rn_decode_vector.m RedNaviVideo/rn_vk_video.c RedNaviVideo/rn_vk_video.h RedNaviVideo/rn_cv_video.h RedNaviVideo/rn_video_layout.h RedNaviVideo/rn_video_shared_surface.h RedNaviVideo/rn_video_xfer_profile.h $(RN_FFMPEG_LIBS)
	@mkdir -p build
	clang -fobjc-arc -Wno-deprecated-declarations $(MTL_VIDEO_CFLAGS) -Ibuild/toolchain/vulkan-headers/include -IRedNaviVideo \
	  tests/video/rn_decode_vector.m RedNaviVideo/rn_vk_video.c -framework AVFoundation -framework Foundation -framework CoreMedia -framework CoreVideo -framework IOSurface -o $@
