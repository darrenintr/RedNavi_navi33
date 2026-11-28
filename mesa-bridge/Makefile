# SPDX-License-Identifier: BSD-3-Clause
# Copyright (c) 2026 Helemen7 and RedNavi contributors

# The bridge and its test, built on their own for x86_64 macOS (the machine with the card). Inside a Mesa tree only src/ac_apple_iokit.c goes in.
CC ?= clang
CFLAGS := -O1 -Wall -Wextra -Wno-unused-parameter -arch x86_64 -mmacosx-version-min=12 -Iinclude -I../RedNavi
LIBS := -framework IOKit -framework CoreFoundation

test: bridge_test vm_model_test
bridge_test: test/bridge_test.c src/ac_apple_iokit.c include/*.h ../RedNavi/rn_uapi.h ../RedNavi/rn_drm_uapi.h
	$(CC) $(CFLAGS) test/bridge_test.c src/ac_apple_iokit.c -o $@ $(LIBS)
vm_model_test: test/vm_model_test.c src/ac_apple_iokit.c include/*.h ../RedNavi/rn_uapi.h ../RedNavi/rn_drm_uapi.h
	$(CC) $(CFLAGS) test/vm_model_test.c src/ac_apple_iokit.c -o $@ $(LIBS)
BRIDGE_HOST_TEST := ../build/bridge_sync_host_test
$(BRIDGE_HOST_TEST): test/bridge_sync_host_test.c src/ac_apple_iokit.c include/*.h ../RedNavi/rn_uapi.h ../RedNavi/rn_drm_uapi.h
	@mkdir -p ../build
	$(CC) $(CFLAGS) $< -o $@ $(LIBS)

check-host: $(BRIDGE_HOST_TEST)
	RN_BRIDGE_TRACE_SYNC=1 ./$(BRIDGE_HOST_TEST)

clean:
	rm -f bridge_test vm_model_test $(BRIDGE_HOST_TEST)
.PHONY: test check-host clean
