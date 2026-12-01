#pragma once
#include <stddef.h>

/* The NDL fixture format uses a four-byte Annex B start code and an AUD.
 * Return the buffer size as the end iterator, including for a short suffix. */
static inline size_t ndl_probe_next_frame(const unsigned char *data, size_t size, size_t offset) {
    while (offset < size && size - offset >= 5) {
        if (data[offset] == 0 && data[offset + 1] == 0 && data[offset + 2] == 0 &&
            data[offset + 3] == 1 && (data[offset + 4] & 31) == 9)
            return offset;
        ++offset;
    }
    return size;
}
