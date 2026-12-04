// SPDX-License-Identifier: BSD-2-Clause-Patent
// Metadata on the native H4 stream, after IBS and firmware traffic have been
// removed. Keep command opcodes, completion status, and advertising counts.
#pragma once

struct PadHciStream {
    uint8_t type, header[4], have, need;
    uint8_t eventPrefix[4], prefixLength;
    unsigned remaining;
};

struct PadHciCommands {
    uint32_t sent, completed, rejected, lastTx, lastRx, lastStatus, firstError, adverts;
};

static void padHciCount(PadHciStream &stream, PadHciCommands &stats,
                        const uint8_t *bytes, size_t count) {
    while (count) {
        if (!stream.type) {
            stream.type = *bytes++;
            --count;
            switch (stream.type) {
            case 1: case 3: stream.need = 3; break;
            case 2: case 5: stream.need = 4; break;
            case 4: stream.need = 2; break;
            default: stream = {}; return;
            }
        }
        while (count && stream.have < stream.need) {
            stream.header[stream.have++] = *bytes++;
            --count;
            if (stream.have == stream.need) {
                stream.remaining = stream.header[stream.need - 1];
                if (stream.need == 4)
                    stream.remaining = (stream.header[2] | unsigned(stream.header[3]) << 8)
                                     & (stream.type == 5 ? 0x3fff : 0xffff);
            }
        }
        if (stream.have < stream.need) return;
        const size_t take = count < stream.remaining ? count : stream.remaining;
        if (stream.type == 4 && (stream.header[0] == 0x0e || stream.header[0] == 0x0f || stream.header[0] == 0x3e)) {
            // The first byte alone identifies a LE subevent.
            unsigned limit = stream.header[0] == 0x3e ? 1 : 4;
            for (size_t i = 0; i < take && stream.prefixLength < limit; ++i)
                stream.eventPrefix[stream.prefixLength++] = bytes[i];
        }
        bytes += take;
        count -= take;
        stream.remaining -= take;
        if (stream.remaining) return;
        if (stream.type == 1) {
            ++stats.sent;
            stats.lastTx = stream.header[0] | unsigned(stream.header[1]) << 8;
        } else if (stream.type == 4 && stream.prefixLength == 4) {
            bool complete = stream.header[0] == 0x0e;
            unsigned i = complete ? 1 : 2;
            unsigned opcode = stream.eventPrefix[i] | unsigned(stream.eventPrefix[i+1]) << 8;
            unsigned status = stream.eventPrefix[complete ? 3 : 0];
            ++stats.completed;
            stats.lastRx = opcode;
            stats.lastStatus = status;
            if (status) {
                ++stats.rejected;
                if (!stats.firstError) stats.firstError = (opcode << 8) | status;
            }
        } else if (stream.type == 4 && stream.header[0] == 0x3e && stream.prefixLength &&
                   (stream.eventPrefix[0] == 2 || stream.eventPrefix[0] == 13)) {
            ++stats.adverts;
        }
        stream = {};
    }
}
