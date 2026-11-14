// The policy of a queue that stopped making progress: the Navi 32 reset does
// not exist on Navi 33, and the numbers that did not run have to be
// reported. Pure logic, no card, no kernel.
#include "rn_queue_hang_policy.h"
#include <cassert>
using namespace rn_queue_hang;

int main() {
    // Navi 32: the reset exists, so it is used.
    const Decision n32 = inspect({Card::Navi32});
    assert(n32.action == Action::ResetSdmaQueue);
    assert(n32.mayResetHardware);
    assert(!n32.mustReportLost);

    // Navi 33: the queue belongs to the MES. The Navi 32 SDMA reset must not
    // run there; the queue has a reset of its own (the scheduler takes it
    // away and maps it again), and the work that was queued did not run, so
    // the caller has to say so.
    const Decision n33 = inspect({Card::Navi33});
    assert(n33.action == Action::ResetMesQueue);
    assert(n33.mayResetHardware);
    assert(n33.mustReportLost);

    // A card that is not known to be Navi 33 keeps the Navi 32 reset: the
    // rule is fail-safe towards the path that exists.
    const Decision fallback = inspect({});
    assert(fallback.action == Action::ResetSdmaQueue);
    assert(fallback.mayResetHardware);
    assert(!fallback.mustReportLost);

    // The compute queue: the fence was stuck at 3, the connection had
    // submitted up to 5, so the numbers 4 and 5 did not run.
    const LostRange c = lostRange(3, 5, false);
    assert(c.from == 4);
    assert(c.to == 5);
    assert(c.fence == 5);
    assert(countLost(c) == 2);

    // Nothing was lost: the fence already stands at the last submitted
    // number, so the range is empty.
    const LostRange none = lostRange(5, 5, false);
    assert(none.from == 6);
    assert(none.to == 5);
    assert(none.fence == 5);
    assert(countLost(none) == 0);

    // The graphics queue: its numbers carry bit 31.
    const LostRange g = lostRange(0x80000003u, 0x80000005u, true);
    assert(g.from == 0x80000004u);
    assert(g.to == 0x80000005u);
    assert(g.fence == 0x80000005u);
    assert(countLost(g) == 2);

    // The counter wraps at 2^31: the number after the last one is 1 again,
    // and the range still says which numbers did not run.
    const LostRange w = lostRange(0x7fffffffu, 1, false);
    assert(w.from == 0);
    assert(w.to == 1);
    assert(w.fence == 1);
    assert(countLost(w) == 2);

    return 0;
}
