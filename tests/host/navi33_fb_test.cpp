// The rules of the framebuffer of a Navi 33 (checkpoint 0.0.117). The framebuffer is published only when
// the operator asked for it, the framebuffer slot of the card is ours and the geometry of the scanout is
// known; the mode list is four 32-bit words per mode and both kexts read it that way.

#include "navi33_fb.h"

#include <cstddef>
#include <cstdio>

static int failures = 0;

static void check(bool ok, const char *what) {
    if (!ok) {
        std::printf("FAIL %s\n", what);
        failures++;
    }
}

int main() {
    using rn_navi33::fb::Mode;

    check(sizeof(Mode) == 16, "a mode is sixteen bytes");
    check(offsetof(Mode, w) == 0, "the width comes first");
    check(offsetof(Mode, h) == 4, "the height comes second");
    check(offsetof(Mode, refresh) == 8, "the refresh rate comes third");
    check(offsetof(Mode, probeIndex) == 12, "the index of the probe comes last");

    check(rn_navi33::fb::decide(true, true, true, true) == rn_navi33::fb::kPublishOk,
          "everything in place publishes");
    check(rn_navi33::fb::decide(false, true, true, true) == rn_navi33::fb::kPublishNotNavi33,
          "another card does not publish");
    check(rn_navi33::fb::decide(true, false, true, true) == rn_navi33::fb::kPublishNotAsked,
          "without the switch nothing is published");
    check(rn_navi33::fb::decide(true, true, false, true) == rn_navi33::fb::kPublishNoSlot,
          "without the slot nothing is published");
    check(rn_navi33::fb::decide(true, true, true, false) == rn_navi33::fb::kPublishNoGeometry,
          "without the geometry nothing is published");

    if (failures) {
        std::printf("%d failures\n", failures);
        return 1;
    }
    std::printf("navi33_fb_test: ok\n");
    return 0;
}
