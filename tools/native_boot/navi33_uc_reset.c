// Resets the compute queue of Navi 33 and proves the queue still works.
//
// The queue belongs to the MES: the reset takes the queue away from the
// scheduler, empties the software ring, writes the MQD again and maps the
// queue again. The program runs a command buffer before the reset and again
// after it: the GPU has to run both, and the second one proves that the
// queue works again after the reset.
//
//     clang -O1 -mmacosx-version-min=12 -framework IOKit -framework CoreFoundation \
//         tools/native_boot/navi33_uc_reset.c -o build/navi33_uc_reset
//     ./build/navi33_uc_reset
#include "navi33_uc_common.h"

int main(void) {
    io_connect_t c = 0;
    if (!navi33OpenClient(&c)) return 1;

    printf("--- before the reset ---\n");
    const int before = navi33RunOwnBuffer(c);

    struct rn_uc_reset_result rr;
    memset(&rr, 0, sizeof(rr));
    size_t rrSize = sizeof(rr);
    kern_return_t kr = IOConnectCallStructMethod(c, RN_UC_QUEUE_RESET, NULL, 0, &rr, &rrSize);
    printf("queue reset: 0x%x, status %u (0 is a queue that was reset and mapped again), "
           "resets %u, lost %u..%u\n",
           kr, rr.status, rr.resets, rr.lost_from, rr.lost_to);

    printf("--- after the reset ---\n");
    const int after = navi33RunOwnBuffer(c);

    const int ok = kr == KERN_SUCCESS && rr.status == 0 && before && after;
    printf("%s\n", ok ? "PASS: the queue was reset and runs work again"
                       : "FAIL");
    IOServiceClose(c);
    return ok ? 0 : 1;
}
