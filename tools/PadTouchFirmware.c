// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host file inspector using the selected project's unchanged firmware parser.
#include <stdio.h>
#include <stdlib.h>
#include "NvtProtocol.h"

int main(int argc, char **argv) {
    if (argc != 2) return 2;
    FILE *input = fopen(argv[1], "rb");
    if (!input) return 2;
    if (fseek(input, 0, SEEK_END)) { fclose(input); return 2; }
    long length = ftell(input);
    if (length < 0x40 || length > 4 * 1024 * 1024 || fseek(input, 0, SEEK_SET)) {
        fclose(input); return 2;
    }
    unsigned char *data = malloc((size_t)length);
    if (!data) { fclose(input); return 2; }
    size_t actual = fread(data, 1, (size_t)length, input);
    int read_error = ferror(input);
    fclose(input);
    if (actual != (size_t)length || read_error) { free(data); return 2; }
    struct nvt_fw firmware;
    int result = nvt_fw_parse(&firmware, data, (size_t)length);
    if (result) {
        fprintf(stderr, "Project firmware parser rejected this input: %d\n", result);
        free(data); return 1;
    }
    printf("{\"bytes\":%ld,\"cascade_second_header\":%d,\"partitions\":[",
           length, firmware.cascade_2nd_header);
    for (unsigned i = 0; i < firmware.count; ++i) {
        const struct nvt_fw_partition *part = &firmware.part[i];
        printf("%s{\"name\":\"%s\",\"bin_offset\":%u,\"sram_address\":%u,"
               "\"size\":%u,\"crc\":%u}", i ? "," : "", part->name,
               part->bin_addr, part->sram_addr, part->size, part->crc);
    }
    puts("]}");
    free(data);
    return 0;
}
