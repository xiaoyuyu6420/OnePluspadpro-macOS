// SPDX-License-Identifier: BSD-2-Clause-Patent
// Kernel-side H4 Broadcom/Apple vendor-command compatibility shim for stock
// unmodified macOS bluetoothd + BlueTool over the WCN7850 GENI UART.
//
// All standard Bluetooth Classic + LE Core HCI commands (OGF != 0x3f), ACL,
// SCO, and ISO packets pass transparently to the WCN7850 controller.
// Broadcom/Apple vendor-specific commands (OGF == 0x3f, opcodes 0xfc00..0xffff)
// are answered locally with Command Complete events so stock macOS bluetoothd
// initializes and operates the WCN7850 radio without userspace modifications.
#pragma once

struct PadBtVscShim {
    // Outgoing H4 frame reassembly buffer (/dev/cu.BLTH -> WCN7850)
    uint8_t txBuf[1056];
    size_t txHave;
    size_t txNeed;
    bool txReady;

    // Synthesized incoming H4 event FIFO (shim -> /dev/cu.BLTH)
    uint8_t rxBuf[1024];
    size_t rxHead;
    size_t rxLen;

    // H4 RX packet framer to patch Read_Local_Supported_Commands (0x1002)
    // so stock macOS bluetoothd sees 0x0c5a/0x0c5b (Default Erroneous Data
    // Reporting) supported, matching the commands intercepted below.
    struct RxFramer {
        uint8_t hdr[7];
        size_t pos;
        size_t total;
        bool patchCmdMask;
    } rxFramer;
    bool cmdMaskPatched;

    // Diagnostics: unique intercepted VSC opcodes and counters
    uint32_t vscCount;
    uint32_t vscUnique;
    uint16_t vscOpcodes[24];
    uint32_t stdErrors;
    uint32_t lastStdError;
    bool hasRandomAddress;
    uint32_t leSanitizeLogs;
    uint32_t leSanitizedCount;
    uint8_t lastScanEnable;

    // Small ring buffer of recent forwarded standard HCI commands so any
    // controller rejection logs the exact transmitted parameters.
    struct TxRecord {
        uint16_t opcode;
        uint8_t plen;
        uint8_t params[12];
    };
    TxRecord txRing[16];
    uint32_t txRingPos;

    void reset() {
        txHave = 0;
        txNeed = 0;
        txReady = false;
        rxHead = 0;
        rxLen = 0;
        rxFramer = {};
        hasRandomAddress = false;
        leSanitizedCount = 0;
        lastScanEnable = 0xff;
        txRingPos = 0;
        for (auto &r : txRing) r = {};
    }

    void recordTx(uint16_t opcode, const uint8_t *params, uint8_t plen) {
        TxRecord &r = txRing[txRingPos++ & 15u];
        r.opcode = opcode;
        r.plen = plen;
        const size_t n = plen < sizeof(r.params) ? plen : sizeof(r.params);
        for (size_t i = 0; i < n; ++i) r.params[i] = params[i];
        for (size_t i = n; i < sizeof(r.params); ++i) r.params[i] = 0;
    }

    const TxRecord *findRecentTx(uint16_t opcode) const {
        for (uint32_t k = 1; k <= 16; ++k) {
            const TxRecord &r = txRing[(txRingPos - k) & 15u];
            if (r.opcode == opcode) return &r;
        }
        return nullptr;
    }

    void sanitizeStandardCmd(uint16_t opcode, uint8_t *params, uint8_t plen) {
        if (opcode == 0x0c03u) {
            hasRandomAddress = false;
        } else if (opcode == 0x2005u && plen == 6u) {
            hasRandomAddress = true;
        } else if (opcode == 0x200bu && plen == 7u) {
            // HCI_LE_Set_Scan_Parameters: Core Spec 7.8.11 forbids enabling
            // scanning with Own_Address_Type 0x01/0x03 (Random/RPA-Random)
            // before HCI_LE_Set_Random_Address (0x2005) has been set; WCN7850
            // strictly enforces this by returning 0x12 on 0x200c.
            const uint8_t origOat = params[5];
            if (!hasRandomAddress && (origOat == 0x01u || origOat == 0x03u)) {
                params[5] = uint8_t(origOat & ~0x01u);
                ++leSanitizedCount;
                if (leSanitizeLogs < 8u) {
                    ++leSanitizeLogs;
                    IOLog("[caihong bt-shim] sanitized 0x200b Own_Address_Type %u -> %u (no random addr yet; type=%u int=%u win=%u fp=%u)\n",
                          origOat, params[5], params[0],
                          unsigned(params[1]) | (unsigned(params[2]) << 8),
                          unsigned(params[3]) | (unsigned(params[4]) << 8),
                          params[6]);
                }
            } else if (leSanitizeLogs < 4u) {
                ++leSanitizeLogs;
                IOLog("[caihong bt-shim] pass 0x200b type=%u int=%u win=%u oat=%u fp=%u hasRand=%u\n",
                      params[0],
                      unsigned(params[1]) | (unsigned(params[2]) << 8),
                      unsigned(params[3]) | (unsigned(params[4]) << 8),
                      params[5], params[6], unsigned(hasRandomAddress));
            }
        } else if (opcode == 0x200cu && plen == 2u) {
            // HCI_LE_Set_Scan_Enable: Core Spec allows only 0x00 or 0x01 for
            // both LE_Scan_Enable and Filter_Duplicates.
            const uint8_t origEn = params[0];
            const uint8_t origDup = params[1];
            if (params[0] > 1u) params[0] = 1u;
            if (params[1] > 1u) params[1] = 1u;
            if (origEn != params[0] || origDup != params[1] || leSanitizeLogs < 4u) {
                ++leSanitizeLogs;
                IOLog("[caihong bt-shim] 0x200c enable=%u->%u dup=%u->%u hasRand=%u\n",
                      origEn, params[0], origDup, params[1], unsigned(hasRandomAddress));
            }
        } else if (opcode == 0x2041u && plen >= 3u) {
            // HCI_LE_Set_Extended_Scan_Parameters: Own_Address_Type at params[0].
            if (!hasRandomAddress && (params[0] == 0x01u || params[0] == 0x03u)) {
                const uint8_t origOat = params[0];
                params[0] = uint8_t(origOat & ~0x01u);
                ++leSanitizedCount;
                if (leSanitizeLogs < 8u) {
                    ++leSanitizeLogs;
                    IOLog("[caihong bt-shim] sanitized 0x2041 Own_Address_Type %u -> %u\n",
                          origOat, params[0]);
                }
            }
        } else if (opcode == 0x2006u && plen == 15u) {
            // HCI_LE_Set_Advertising_Parameters: Own_Address_Type at params[5].
            if (!hasRandomAddress && (params[5] == 0x01u || params[5] == 0x03u)) {
                const uint8_t origOat = params[5];
                params[5] = uint8_t(origOat & ~0x01u);
                ++leSanitizedCount;
                if (leSanitizeLogs < 8u) {
                    ++leSanitizeLogs;
                    IOLog("[caihong bt-shim] sanitized 0x2006 Own_Address_Type %u -> %u\n",
                          origOat, params[5]);
                }
            }
        } else if (opcode == 0x200du && plen == 25u) {
            // HCI_LE_Create_Connection: Own_Address_Type at params[12].
            if (!hasRandomAddress && (params[12] == 0x01u || params[12] == 0x03u)) {
                const uint8_t origOat = params[12];
                params[12] = uint8_t(origOat & ~0x01u);
                ++leSanitizedCount;
                if (leSanitizeLogs < 16u) {
                    ++leSanitizeLogs;
                    IOLog("[caihong bt-shim] sanitized 0x200d Own_Address_Type %u -> %u peer=%02x:%02x:%02x:%02x:%02x:%02x\n",
                          origOat, params[12], params[11], params[10], params[9], params[8], params[7], params[6]);
                }
            } else if (leSanitizeLogs < 16u) {
                ++leSanitizeLogs;
                IOLog("[caihong bt-shim] pass 0x200d oat=%u peerType=%u peer=%02x:%02x:%02x:%02x:%02x:%02x hasRand=%u\n",
                      params[12], params[5], params[11], params[10], params[9], params[8], params[7], params[6],
                      unsigned(hasRandomAddress));
            }
        } else if (opcode == 0x2043u && plen >= 10u) {
            // HCI_LE_Extended_Create_Connection: Own_Address_Type at params[1].
            if (!hasRandomAddress && (params[1] == 0x01u || params[1] == 0x03u)) {
                const uint8_t origOat = params[1];
                params[1] = uint8_t(origOat & ~0x01u);
                ++leSanitizedCount;
                if (leSanitizeLogs < 16u) {
                    ++leSanitizeLogs;
                    IOLog("[caihong bt-shim] sanitized 0x2043 Own_Address_Type %u -> %u\n",
                          origOat, params[1]);
                }
            }
        } else if (opcode == 0x0c1au && plen == 1u) {
            // HCI_Write_Scan_Enable: log Classic Inquiry/Page Scan transitions.
            lastScanEnable = params[0];
            if (leSanitizeLogs < 16u) {
                ++leSanitizeLogs;
                IOLog("[caihong bt-shim] 0x0c1a Write_Scan_Enable=0x%02x\n", params[0]);
            }
        }
    }

    uint8_t filterRxByte(RxFramer &f, uint8_t b, bool logPatch) {
        if (f.pos == 0) {
            f.hdr[0] = b;
            f.patchCmdMask = false;
            switch (b) {
            case 0x04: f.pos = 1; f.total = 3; break;
            case 0x03: f.pos = 1; f.total = 4; break;
            case 0x02:
            case 0x05: f.pos = 1; f.total = 5; break;
            default:   f.pos = 0; f.total = 0; break;
            }
            return b;
        }
        if (f.pos < sizeof(f.hdr)) f.hdr[f.pos] = b;
        if (f.hdr[0] == 0x04 && f.pos == 2) {
            f.total = 3u + b;
        } else if (f.hdr[0] == 0x03 && f.pos == 3) {
            f.total = 4u + b;
        } else if (f.hdr[0] == 0x02 && f.pos == 4) {
            f.total = 5u + (size_t(f.hdr[3]) | (size_t(b) << 8));
        } else if (f.hdr[0] == 0x05 && f.pos == 4) {
            f.total = 5u + ((size_t(f.hdr[3]) | (size_t(b) << 8)) & 0x3fffu);
        } else if (f.hdr[0] == 0x04 && f.pos == 6) {
            if (f.hdr[1] == 0x0e && f.hdr[2] == 0x44 &&
                f.hdr[4] == 0x02 && f.hdr[5] == 0x10 && b == 0x00) {
                f.patchCmdMask = true;
            }
        } else if (f.patchCmdMask && f.pos == 25) {
            const uint8_t orig = b;
            b |= 0x0cu; // Byte 18 bits 2..3: Read/Write Default Erroneous Data Reporting
            if (logPatch && !cmdMaskPatched) {
                cmdMaskPatched = true;
                IOLog("[caihong bt-shim] patched Read_Local_Supported_Commands[18]: 0x%02x -> 0x%02x\n",
                      orig, b);
            }
        }
        ++f.pos;
        if (f.pos >= f.total) {
            f.pos = 0;
            f.total = 0;
            f.patchCmdMask = false;
        }
        return b;
    }

    size_t forwardRealRx(const uint8_t *p, size_t n, size_t (*deliver)(const uint8_t *, size_t)) {
        size_t totalAccepted = 0;
        while (totalAccepted < n) {
            uint8_t tmp[256];
            const size_t chunk = (n - totalAccepted) < sizeof(tmp) ? (n - totalAccepted) : sizeof(tmp);
            RxFramer trial = rxFramer;
            for (size_t i = 0; i < chunk; ++i)
                tmp[i] = filterRxByte(trial, p[totalAccepted + i], false);
            const size_t took = deliver(tmp, chunk);
            for (size_t i = 0; i < took; ++i)
                (void)filterRxByte(rxFramer, p[totalAccepted + i], true);
            totalAccepted += took;
            if (took < chunk) break;
        }
        return totalAccepted;
    }

    size_t rxAvailable() const { return rxLen; }

    bool enqueueRx(const uint8_t *data, size_t len) {
        if (len > sizeof(rxBuf) - rxLen) return false;
        for (size_t i = 0; i < len; ++i)
            rxBuf[(rxHead + rxLen + i) % sizeof(rxBuf)] = data[i];
        rxLen += len;
        return true;
    }

    // Drain any synthesized events into /dev/cu.BLTH before/alongside real RX.
    void drainRx(size_t (*deliver)(const uint8_t *, size_t)) {
        while (rxLen) {
            const size_t contig = sizeof(rxBuf) - rxHead;
            const size_t chunk = rxLen < contig ? rxLen : contig;
            const size_t took = deliver(rxBuf + rxHead, chunk);
            if (!took) break;
            rxHead = (rxHead + took) % sizeof(rxBuf);
            rxLen -= took;
        }
    }

    void recordVsc(uint16_t opcode, uint8_t plen) {
        ++vscCount;
        bool seen = false;
        for (uint32_t i = 0; i < vscUnique; ++i) {
            if (vscOpcodes[i] == opcode) { seen = true; break; }
        }
        if (!seen) {
            if (vscUnique < sizeof(vscOpcodes) / sizeof(vscOpcodes[0]))
                vscOpcodes[vscUnique++] = opcode;
            IOLog("[caihong bt-shim] intercepted VSC 0x%04x plen=%u (count=%u)\n",
                  opcode, plen, vscCount);
        }
    }

    bool handleVsc(uint16_t opcode, const uint8_t *params, uint8_t plen) {
        (void)params;
        recordVsc(opcode, plen);
        uint8_t ev[32];
        size_t evLen = 0;
        // H4 Event (0x04), Command Complete (0x0e), param_len, num_pkts=1, op_lo, op_hi, status=0x00
        ev[0] = 0x04;
        ev[1] = 0x0e;
        ev[3] = 0x01;
        ev[4] = uint8_t(opcode & 0xff);
        ev[5] = uint8_t((opcode >> 8) & 0xff);
        ev[6] = 0x00;

        switch (opcode) {
        case 0x0c5a:
            // HCI_Read_Default_Erroneous_Data_Reporting (not advertised by WCN7850).
            ev[2] = 5;
            ev[7] = 0x01; // Erroneous Data Reporting enabled
            evLen = 8;
            break;
        case 0x0c5b:
            // HCI_Write_Default_Erroneous_Data_Reporting (required unconditionally
            // by stock macOS bluetoothd init on Broadcom/Apple transport path).
            ev[2] = 4;
            evLen = 7;
            break;
        case 0xfc79:
            // Broadcom Read_Verbose_Config_Version_Info / Read_Chip_Config_Version_Info.
            // BlueTool matches chip_id 0x85 (BCM4355) with WCN7850's real LMP
            // subversion low byte 0x4d (v77) as "Firmware update not needed",
            // returning result 0 on the very first boot without restarting bluetoothd.
            ev[2] = 10; // 4 + 6 bytes
            ev[7] = 0x85; // chip_id: BCM4355 (v77 up-to-date in BlueTool)
            ev[8] = 0x01; // target_id
            ev[9] = 0x00; // build_base lo
            ev[10] = 0x01; // build_base hi
            ev[11] = 0x01; // build_num lo
            ev[12] = 0x00; // build_num hi
            evLen = 13;
            break;
        case 0xfc5a:
            // Broadcom Read_Verbose_Config_Version_Info (extended) / Read_Controller_Features.
            ev[2] = 12; // 4 + 8 bytes
            for (unsigned i = 7; i < 15; ++i) ev[i] = 0;
            ev[7] = 0x85;
            ev[8] = 0x01;
            evLen = 15;
            break;
        case 0xfc01:
            // Broadcom Write_BD_ADDR (no extra response payload).
            ev[2] = 4;
            evLen = 7;
            break;
        default:
            // Return HCI Unknown Command (0x01) for un-emulated Broadcom/Apple
            // VSCs so bluetoothd's bcm_vsc response parsers skip payload reads
            // cleanly instead of asserting on ByteStream_NumReadBytesAvail.
            ev[6] = 0x01;
            ev[2] = 4;
            evLen = 7;
            break;
        }
        return enqueueRx(ev, evLen);
    }

    static size_t headerSize(uint8_t type) {
        switch (type) {
        case 0x01: case 0x03: return 4; // type + 3-byte header
        case 0x02: case 0x05: return 5; // type + 4-byte header
        default: return 0;
        }
    }

    static size_t frameTotal(const uint8_t *hdr) {
        switch (hdr[0]) {
        case 0x01: case 0x03: return 4u + hdr[3];
        case 0x02: return 5u + (size_t(hdr[3]) | (size_t(hdr[4]) << 8));
        case 0x05: return 5u + ((size_t(hdr[3]) | (size_t(hdr[4]) << 8)) & 0x3fffu);
        default: return 0;
        }
    }

    // Pull bytes from tty TX FIFO into a complete H4 frame.
    // Returns: 0 = incomplete/idle, 1 = forward txBuf[0..txHave) to WCN7850,
    //          2 = intercepted VSC (reply already queued in rxBuf).
    int pullFrame(uint32_t (*take)(uint8_t *, uint32_t)) {
        if (txReady) return 1;
        for (unsigned iter = 0; iter < 4; ++iter) {
            if (txHave == 0) {
                uint8_t type = 0;
                if (!take(&type, 1u)) return 0;
                const size_t hdr = headerSize(type);
                if (!hdr) {
                    // Pass unrecognized byte through so qbt_core handles protocol error normally.
                    txBuf[0] = type;
                    txHave = 1;
                    txNeed = 1;
                    txReady = true;
                    return 1;
                }
                txBuf[0] = type;
                txHave = 1;
                txNeed = hdr;
            }
            const size_t hdr = headerSize(txBuf[0]);
            if (txHave < hdr) {
                const size_t got = take(txBuf + txHave, uint32_t(hdr - txHave));
                txHave += got;
                if (txHave < hdr) return 0;
                txNeed = frameTotal(txBuf);
                if (!txNeed || txNeed > sizeof(txBuf)) {
                    // Oversized frame: forward what we have and reset.
                    txReady = true;
                    return 1;
                }
            }
            if (txHave < txNeed) {
                const size_t got = take(txBuf + txHave, uint32_t(txNeed - txHave));
                txHave += got;
                if (txHave < txNeed) return 0;
            }
            // Complete H4 frame in txBuf[0..txNeed).
            if (txBuf[0] == 0x01 && txNeed >= 4) {
                const uint16_t opcode = uint16_t(txBuf[1]) | (uint16_t(txBuf[2]) << 8);
                if ((opcode >> 10) == 0x3fu || opcode == 0x0c5au || opcode == 0x0c5bu) {
                    if (handleVsc(opcode, txBuf + 4, txBuf[3])) {
                        txHave = 0;
                        txNeed = 0;
                        return 2;
                    }
                    // RX shim FIFO full; keep txBuf pending until drained.
                    return 0;
                }
                sanitizeStandardCmd(opcode, txBuf + 4, txBuf[3]);
                recordTx(opcode, txBuf + 4, txBuf[3]);
            }
            txReady = true;
            return 1;
        }
        return 0;
    }

    void consumeForwarded() {
        txHave = 0;
        txNeed = 0;
        txReady = false;
    }
};
