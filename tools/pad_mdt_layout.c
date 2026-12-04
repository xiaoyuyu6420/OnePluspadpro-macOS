/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Host-side placement check with the same Qualcomm MDT reader as the loader. */
#include "QcomMdt.h"
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int read_bytes(void *file, uint64_t offset, void *to, size_t size)
{
    FILE *f = file;
    return fseek(f, (long)offset, SEEK_SET) || fread(to, 1, size, f) != size;
}

int main(int argc, char **argv)
{
    if (argc != 4) return 1;
    uint64_t base = strtoull(argv[2], NULL, 0), size = strtoull(argv[3], NULL, 0);
    FILE *file = fopen(argv[1], "rb");
    if (!file || fseek(file, 0, SEEK_END)) return 1;
    long length = ftell(file);
    QcomMdtImage image;
    if (length <= 0 || qcom_mdt_parse(&image, length, read_bytes, file) ||
        !image.relocatable || qcom_mdt_span(&image) > size) return 1;
    uint64_t metadata_size = qcom_mdt_metadata_size(&image);
    if (!metadata_size || metadata_size > (uint64_t)length) return 1;
    uint8_t *metadata = malloc(metadata_size);
    if (!metadata || qcom_mdt_metadata(&image, read_bytes, file, metadata, metadata_size)) return 1;
    free(metadata);
    printf("%u %" PRIu64 " %" PRIu64 "\n", image.count, metadata_size, qcom_mdt_span(&image));
    for (unsigned i = 0; i < image.count; ++i) {
        if (!image.segment[i].load) continue;
        uint64_t at;
        if (qcom_mdt_place(&image, i, base, size, &at)) return 1;
        printf("%u %" PRIu64 " %" PRIu64 " %" PRIu64 "\n", i, at,
               image.segment[i].file_size, image.segment[i].memory_size);
    }
    return fclose(file) != 0;
}
