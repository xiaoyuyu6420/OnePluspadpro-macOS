"""Reuse sheng's portable ath12k platform callbacks with the OPD2404 transport."""
from pathlib import Path
import subprocess


def network_source(device: Path, name: str) -> str:
    source = device / "sources/UniXNU-sheng/package" / name
    patch = device / "patches/wifi" / (source.stem + ".patch")
    return subprocess.check_output(
        ["patch", "--silent", "--batch", "--fuzz=0", "--output=-", source, patch],
        text=True,
    )


def compose(device: Path, output: Path):
    donor = device / "sources/UniXNU-sheng/package"
    source = (donor / "WifiProbe.cpp").read_text()

    def part(first, end):
        if source.count(first) != 1 or source.count(end) != 1:
            raise ValueError(f"Review the upstream Wi-Fi platform section starting at {first}")
        return source[source.index(first):source.index(end, source.index(first))]

    arena = part("constexpr unsigned kArenaBlocks", "// Each line carries")
    arena = arena.replace("if (&native_ufs_extra_va == nullptr || !native_ufs_extra_va", "if (!native_ufs_extra_va")
    arena = arena.replace("    n = (n + 63)", "    if (!n || n > gArena.bytes) return nullptr;\n    n = (n + 63)")
    alloc = part("void pHalt() {", "// Data-backed firmware files")
    alloc = alloc.replace("uint64_t pDmaMap(void *p, size_t, int)", "uint64_t pDmaMap(void *p, size_t n, int)")
    alloc = alloc.replace("return gArena.iova + ((uint8_t *)p - gArena.va);",
                          "const size_t offset=(uint8_t *)p-gArena.va;\n"
                          "    return n <= gArena.bytes-offset ? gArena.iova+offset : 0;")
    alloc = alloc.replace("void pDmaSync(uint64_t, size_t, int) {}", 'void pDmaSync(uint64_t, size_t, int) { __asm__ volatile("dsb sy" ::: "memory"); }')
    firmware = part("struct FwCache {", "// Configuration space of the endpoint")
    cfg = part("uint32_t gPcieCap, gMsiCap;", "// The network side (WifiNet.cpp)")
    cfg = cfg.replace("    const uint32_t w = gCfg[(o & ~3u) / 4];",
                      "    if ((size != 1 && size != 2 && size != 4) || o > 4096u-size || (o & (size-1))) return -1;\n"
                      "    const uint32_t w = gCfg[(o & ~3u) / 4];")
    cfg = cfg.replace("    if (size == 4)", "    if ((size != 1 && size != 2 && size != 4) || o > 4096u-size || (o & (size-1))) return -1;\n    if (size == 4)")
    control = part("struct ControlClient {", "void wifiStack(volatile")
    (output / "PadAth12kCallbacks.inc").write_text(arena + alloc + firmware + cfg + control)
    (output / "WifiFirmware.c").write_text(network_source(device, "WifiFirmware.c"))
    # The donor's optional scheduler diagnostics depend on its BootUiTraceProbe.
    # Keep the traffic and stall counters on this board.
    net = network_source(device, "WifiNet.cpp")
    # Count the public Apple80211 calls that reach this board. Auto-join and
    # the station's own scans do not pass this entry point.
    dispatch = "    int e = apple80211(cmd == SIOCSA80211, *rq);"
    if net.count(dispatch) != 1:
        raise ValueError("Review sheng's Apple80211 dispatch entry")
    # Count requests with ciaddr set (renewing or rebinding), and replies, at
    # the same en0 boundaries where the donor already inspects DHCP options.
    dhcp_log = '  static unsigned shown[2]; if (shown[out]++ < 24 && bl >= 240)'
    if net.count(dhcp_log) != 1:
        raise ValueError("Review the donor DHCP message decoder")
    net = net.replace(dhcp_log,
                      '  if (bl >= 240 && b[236] == 99 && b[237] == 130 && b[238] == 83 && b[239] == 99\n'
                      '      && ((out && sp == 68 && dp == 67 && b[0] == 1) || (!out && sp == 67 && dp == 68 && b[0] == 2)))\n'
                      '    opd2404_wifi_dhcp(out, msg, (b[12] | b[13] | b[14] | b[15]) != 0);\n' + dhcp_log)
    sample = '  lastIn = stats.packets_in; lastFrames = gRxFrames;'
    if net.count(sample) != 1:
        raise ValueError("Review the en0 input accounting sample")
    net = net.replace(sample, sample + '\n  opd2404_wifi_input_progress(lastFrames, lastIn, !moving && offered && !stalled);')
    net = ('#include <stdint.h>\n'
           'extern "C" void opd2404_wifi_request_observed(bool, bool, bool, int);\n'
           'extern "C" void opd2404_wifi_dhcp(bool, unsigned, bool);\n'
           'extern "C" void opd2404_wifi_input_progress(unsigned, uint64_t, bool);\n'
           'extern "C" void opd2404_wifi_country_get(unsigned, int);\n' +
           net.replace(dispatch, dispatch +
                       "\n    if (cmd == SIOCGA80211 && rq->req_type == kCountryCode) opd2404_wifi_country_get(len, e);"
                       "\n    opd2404_wifi_request_observed(ifp == kKernelRequest,\n"
                       "        cmd == SIOCSA80211 && (rq->req_type == kScanReq || rq->req_type == kScanReqMultiple),\n"
                       "        cmd == SIOCSA80211 && rq->req_type == kAssociate, e);"))
    first = net.index("    // Where the interface's input thread stands")
    end = net.index("\n  }", first)
    net = net[:first] + net[end:]
    first = net.index("  if (stalled > 3) return;")
    end = net.index("\n}", first)
    (output / "WifiNet.cpp").write_text(net[:first] + net[end:])
