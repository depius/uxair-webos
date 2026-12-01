#include "ndl_probe_frames.h"
#include <assert.h>

int main(void) {
    const unsigned char clip[] = {7, 0,0,0,1,9,0xf0, 0,0,0,1,9,0xf0, 0,0,1};
    size_t first = ndl_probe_next_frame(clip, sizeof clip, 0);
    assert(first == 1);
    for (int cycle = 0; cycle < 3; ++cycle) {
        size_t second = ndl_probe_next_frame(clip, sizeof clip, first + 5);
        assert(second == 7);
        assert(ndl_probe_next_frame(clip, sizeof clip, second + 5) == sizeof clip);
    }
    assert(ndl_probe_next_frame(clip, 0, 0) == 0);
    assert(ndl_probe_next_frame(clip, 5, 0) == 5);
    return 0;
}
