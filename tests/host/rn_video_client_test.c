// SPDX-License-Identifier: BSD-3-Clause
#include "rn_video_client.h"
#include <assert.h>
#include <stdio.h>

int main(void) {
    assert(!rn_video_client_allowed_by_name(NULL));
    assert(!rn_video_client_allowed_by_name(""));
    assert(!rn_video_client_allowed_by_name("WindowServer"));
    assert(rn_video_client_allowed_by_name("rn_vt_decoder_test"));
    assert(rn_video_client_allowed_by_name("Google Chrome Helper (Aperitif)"));
    puts("rn_video_client_test: PASS");
    return 0;
}
