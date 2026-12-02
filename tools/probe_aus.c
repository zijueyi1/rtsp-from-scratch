/**
 * @file probe_aus.c
 * @brief Report how the media source groups NAL units into access units.
 *
 * Existence reason: the pump's behaviour is only correct if the access unit
 * boundaries are right, and a boundary bug is invisible from the outside - the
 * client decodes what it receives and simply shows fewer frames. This prints the
 * unit count and the size distribution so a truncated unit can be spotted before
 * blaming the network.
 */
#include <stdio.h>
#include <stdlib.h>

#include "media/source.h"

int main(int argc, char **argv)
{
    media_source_t *src;
    media_access_unit_t au;
    unsigned count = 0;
    size_t total = 0;
    size_t max_len = 0;
    size_t min_len = (size_t)-1;

    if (argc < 2) {
        fprintf(stderr, "usage: %s <file.h264>\n", argv[0]);
        return 2;
    }
    src = media_source_open_file(argv[1]);
    if (src == NULL) {
        fprintf(stderr, "cannot open %s\n", argv[1]);
        return 1;
    }

    printf("fps %u\n", src->fps);
    while (src->next_access_unit(src, &au)) {
        count += 1;
        total += au.len;
        if (au.len > max_len) {
            max_len = au.len;
        }
        if (au.len < min_len) {
            min_len = au.len;
        }
        if (count <= 10) {
            printf("au %3u len=%-6zu key=%d ts=%u\n",
                   count, au.len, (int)au.keyframe, (unsigned)au.timestamp);
        }
    }
    printf("units    %u\n", count);
    printf("bytes    %zu\n", total);
    printf("avg len  %zu\n", count > 0 ? total / count : 0);
    printf("min len  %zu\n", count > 0 ? min_len : 0);
    printf("max len  %zu\n", max_len);

    src->close(src);
    return 0;
}
