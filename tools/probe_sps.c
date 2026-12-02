/**
 * @file probe_sps.c
 * @brief Read a .h264 file and print what the SDP would advertise.
 *
 * Exists so the parameter set path can be checked without a client: if the
 * base64 strings printed here do not match what ffprobe reports for the same
 * file, the description is wrong and no amount of handshaking will hide it.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "media/annexb.h"
#include "media/param_sets.h"

int main(int argc, char **argv)
{
    FILE *fp;
    long size;
    uint8_t *buffer;
    annexb_iter_t it;
    nal_unit_t nal;
    param_sets_t ps;
    size_t count = 0;
    size_t idr = 0;
    size_t slice = 0;
    char sprop[4096];
    char profile[16];

    if (argc < 2) {
        fprintf(stderr, "usage: %s <file.h264>\n", argv[0]);
        return 2;
    }
    fp = fopen(argv[1], "rb");
    if (fp == NULL) {
        perror("fopen");
        return 1;
    }
    fseek(fp, 0, SEEK_END);
    size = ftell(fp);
    fseek(fp, 0, SEEK_SET);
    if (size <= 0) {
        fclose(fp);
        return 1;
    }
    buffer = malloc((size_t)size);
    if (buffer == NULL) {
        fclose(fp);
        return 1;
    }
    if (fread(buffer, 1, (size_t)size, fp) != (size_t)size) {
        free(buffer);
        fclose(fp);
        return 1;
    }
    fclose(fp);

    param_sets_init(&ps);
    annexb_iter_init(&it, buffer, (size_t)size);
    while (annexb_iter_next(&it, &nal)) {
        unsigned type = nal_type_of(nal.data[0]);

        count += 1;
        if (type == NAL_TYPE_IDR_SLICE) {
            idr += 1;
        }
        if (nal_is_slice(type)) {
            slice += 1;
        }
        (void)param_sets_offer(&ps, nal.data, nal.len);
    }

    printf("file        %s (%ld bytes)\n", argv[1], size);
    printf("nal units   %zu\n", count);
    printf("slice nals  %zu\n", slice);
    printf("idr nals    %zu\n", idr);

    if (!ps.complete) {
        printf("param sets  INCOMPLETE\n");
        free(buffer);
        return 1;
    }

    printf("profile     %u\n", ps.info.profile_idc);
    printf("level       %u\n", ps.info.level_idc);
    printf("size        %ux%u\n", ps.info.width, ps.info.height);
    printf("fps         %u\n", ps.info.fps);
    printf("sps bytes   %zu\n", ps.sps.len);
    printf("pps bytes   %zu\n", ps.pps.len);
    printf("sps hex     ");
    {
        size_t i;

        for (i = 0; i < ps.sps.len; ++i) {
            printf("%02X", ps.sps.data[i]);
        }
        printf("\n");
    }
    printf("pps hex     ");
    {
        size_t i;

        for (i = 0; i < ps.pps.len; ++i) {
            printf("%02X", ps.pps.data[i]);
        }
        printf("\n");
    }

    if (param_sets_format_sprop(&ps, sprop, sizeof(sprop)) > 0) {
        printf("fmtp        %s\n", sprop);
    } else {
        printf("fmtp        FAILED\n");
    }
    if (param_sets_format_profile_level(&ps, profile, sizeof(profile)) > 0) {
        printf("profile-id  %s\n", profile);
    }

    free(buffer);
    return 0;
}
