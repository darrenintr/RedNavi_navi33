// Builds a compute command buffer in user space and submits it to the GPU.
//
// The program writes the command buffer itself: the PM4 packets that set the
// compute state and start the dispatch, and the GFX11 shader the dispatch
// runs. The only thing the driver tells it is where the compute state
// registers are (RN_UC_COMPUTE_CAPS): the register map belongs to the chip.
//
//     clang -O1 -mmacosx-version-min=12 -framework IOKit -framework CoreFoundation \
//         tools/native_boot/navi33_uc_submit.c -o build/navi33_uc_submit
//     ./build/navi33_uc_submit          (or sudo)
//
// The buffer is the program's own: it is created with RN_UC_BO_CREATE, the
// command buffer, the shader and the result all live in it, and the driver
// submits it to the compute queue the native path mapped. The result is the
// magic the shader stores (0x600dc0de); the pre-fill is 0xdead0000.
#include "navi33_uc_common.h"

int main(void) {
    io_connect_t c = 0;
    if (!navi33OpenClient(&c)) return 1;
    const int ok = navi33RunOwnBuffer(c);
    printf("%s\n", ok ? "PASS: the GPU ran the command buffer the program built"
                       : "FAIL");
    IOServiceClose(c);
    return ok ? 0 : 1;
}
