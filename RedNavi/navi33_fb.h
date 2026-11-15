// The framebuffer of a Navi 33 (checkpoint 0.0.117). Pure data and rules, no kernel: the probe uses it to
// publish what the framebuffer kext matches on, the framebuffer kext reads the mode list with it, and the
// host test checks the rules.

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
