#include "rn_dcn_scanout.h"
#include <cassert>
#include <cstdio>

int main() {
    rn_dcn_scanout::Queue queue;
    uint64_t firstToken = 0, secondToken = 0, thirdToken = 0;
    assert(queue.acquire(12, 0, firstToken) == 0);
    assert(queue.take(12, 4) == 0);
    const uint32_t first = queue.acquire(12, 0, firstToken);
    const uint32_t second = queue.acquire(12, 0, secondToken);
    assert(first == 1 && second == 2);
    assert(queue.acquire(12, 0, thirdToken) == 0);
    assert(queue.take(12, 4) == 0);
    assert(!queue.finish(first, secondToken, 4, true));
    assert(queue.finish(first, firstToken, 4, true));
    assert(queue.take(12, 3) == 0);
    assert(queue.take(12, 4) == first);
    assert(queue.take(12, 4) == 0);
    assert(queue.acquire(12, first, thirdToken) == 0);
    assert(queue.finish(second, secondToken, 5, false));
    assert(queue.acquire(12, first, thirdToken) == second);
    assert(!queue.finish(second, secondToken, 5, true));
    assert(queue.finish(second, thirdToken, 5, true));
    assert(queue.take(12, 5) == second);
    queue.clear();
    assert(queue.acquire(12, second, firstToken) == 0);
    assert(!queue.finish(2, thirdToken, 5, true));
    std::puts("DCN scanout queue: destination, seed, exclusive slot, GPU completion and stale lease checks passed");
}
