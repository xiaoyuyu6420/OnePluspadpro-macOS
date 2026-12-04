#!/usr/bin/env python3
"""Build sheng's locked portable wireless module with caihong's Linux compiler."""
import os
from pathlib import Path
import subprocess
import sys

root = Path(__file__).resolve().parents[1]
sheng = root / "sources/UniXNU-sheng"
module = sheng / "drivers/Ath12kWifi"
recipe = sheng / "scripts/build-ath12k-wifi.py"
output = root / "out/wifi-wcn7850/objects"
prefix = root / ".cache/pad-toolchain"
llvm = Path("/usr/lib/llvm-21/bin")
if not (llvm / "llvm-nm").is_file():
    llvm = Path("/usr/lib/llvm-18/bin")
compiler = prefix / "CommandLineTools/usr/bin/clang"
if not (compiler.is_file() and all((llvm / name).is_file() for name in ("llvm-nm", "llvm-objcopy"))):
    raise SystemExit("Prepare caihong's Linux arm64e compiler and LLVM object tools")
def rev(repo, spec):
    return subprocess.check_output(["git", "-C", repo, "rev-parse", spec], text=True).strip()
if not os.environ.get("UNIXNU_SHENG_SNAPSHOT") and rev(module, "HEAD") != rev(sheng, "HEAD:drivers/Ath12kWifi"):
    raise SystemExit("Ath12kWifi does not match the sheng revision")
runtime_path = Path("shim/src/lx_rt.c")
runtime_source = (module / runtime_path).read_text()
poll_limit = "return g_irq_polling && maximum > 1 ? 1 : maximum;"
if runtime_source.count(poll_limit) != 1:
    raise SystemExit("Review the Ath12kWifi polling deadline for OPD2404")
# PadWifiRuntime bounds each wait by association state and recent traffic.
# The shim has already shortened maximum for pending IRQs, work and both timer lists.
board_runtime = output / "opd2404" / runtime_path.name
board_runtime.parent.mkdir(parents=True, exist_ok=True)
board_runtime.write_text(runtime_source.replace(poll_limit, "return maximum;"))

# OPD2404 / WCN7850 single_pdev_only 5 GHz discovery fixes:
# 1. reg.c (ath12k_regd_update): ar->pdev->cap.band[] is indexed by NL80211_BAND_*
#    (0=2GHz, 1=5GHz), not WMI_HOST_WLAN_*_CAP (1, 2). Indexing with WMI_HOST_WLAN_5GHZ_CAP (2)
#    read uninitialized phy_id=0 (2 GHz reg_cap with low/high_5ghz_chan=0), leaving
#    ar->freq_range at 2.4 GHz only so ath12k_reg_update_chan_list omitted all 5 GHz channels.
#    Also allow 5 GHz range update even when supports_6ghz is true.
# 2. mac.c (ath12k_mac_setup_channels_rates): switch reg_cap to the 5 GHz phy_id before
#    testing reg_cap->high_5ghz_chan / low_5ghz_chan, instead of after those checks.
reg_path = Path("out/ath12k-src/reg.c")
reg_source = (module / reg_path).read_text()
old_reg_block = """\tif (supported_bands & WMI_HOST_WLAN_2GHZ_CAP) {
\t\tif (ab->hw_params->single_pdev_only) {
\t\t\tphy_id = ar->pdev->cap.band[WMI_HOST_WLAN_2GHZ_CAP].phy_id;
\t\t\treg_cap = &ab->hal_reg_cap[phy_id];
\t\t}

\t\tfreq_low = max(reg_cap->low_2ghz_chan, ab->reg_freq_2ghz.start_freq);
\t\tfreq_high = min(reg_cap->high_2ghz_chan, ab->reg_freq_2ghz.end_freq);

\t\tath12k_mac_update_freq_range(ar, freq_low, freq_high);
\t}

\tif (supported_bands & WMI_HOST_WLAN_5GHZ_CAP && !ar->supports_6ghz) {
\t\tif (ab->hw_params->single_pdev_only) {
\t\t\tphy_id = ar->pdev->cap.band[WMI_HOST_WLAN_5GHZ_CAP].phy_id;
\t\t\treg_cap = &ab->hal_reg_cap[phy_id];
\t\t}

\t\tfreq_low = max(reg_cap->low_5ghz_chan, ab->reg_freq_5ghz.start_freq);
\t\tfreq_high = min(reg_cap->high_5ghz_chan, ab->reg_freq_5ghz.end_freq);

\t\tath12k_mac_update_freq_range(ar, freq_low, freq_high);
\t}

\tif (supported_bands & WMI_HOST_WLAN_5GHZ_CAP && ar->supports_6ghz) {
\t\tfreq_low = max(reg_cap->low_5ghz_chan, ab->reg_freq_6ghz.start_freq);
\t\tfreq_high = min(reg_cap->high_5ghz_chan, ab->reg_freq_6ghz.end_freq);

\t\tath12k_mac_update_freq_range(ar, freq_low, freq_high);
\t}"""
new_reg_block = """\tif (supported_bands & WMI_HOST_WLAN_2GHZ_CAP) {
\t\tif (ab->hw_params->single_pdev_only) {
\t\t\tphy_id = ar->pdev->cap.band[NL80211_BAND_2GHZ].phy_id;
\t\t\treg_cap = &ab->hal_reg_cap[phy_id];
\t\t}

\t\tfreq_low = max(reg_cap->low_2ghz_chan, ab->reg_freq_2ghz.start_freq);
\t\tfreq_high = min(reg_cap->high_2ghz_chan, ab->reg_freq_2ghz.end_freq);

\t\tath12k_mac_update_freq_range(ar, freq_low, freq_high);
\t}

\tif (supported_bands & WMI_HOST_WLAN_5GHZ_CAP) {
\t\tif (ab->hw_params->single_pdev_only) {
\t\t\tphy_id = ar->pdev->cap.band[NL80211_BAND_5GHZ].phy_id;
\t\t\treg_cap = &ab->hal_reg_cap[phy_id];
\t\t}

\t\tif (reg_cap->low_5ghz_chan < ATH12K_MIN_6GHZ_FREQ) {
\t\t\tfreq_low = max(reg_cap->low_5ghz_chan, ab->reg_freq_5ghz.start_freq);
\t\t\tfreq_high = min(reg_cap->high_5ghz_chan, ab->reg_freq_5ghz.end_freq);
\t\t\tif (freq_low <= freq_high)
\t\t\t\tath12k_mac_update_freq_range(ar, freq_low, freq_high);
\t\t}

\t\tif (ar->supports_6ghz) {
\t\t\tfreq_low = max(reg_cap->low_5ghz_chan, ab->reg_freq_6ghz.start_freq);
\t\t\tfreq_high = min(reg_cap->high_5ghz_chan, ab->reg_freq_6ghz.end_freq);
\t\t\tif (freq_low <= freq_high)
\t\t\t\tath12k_mac_update_freq_range(ar, freq_low, freq_high);
\t\t}
\t}"""
if reg_source.count(old_reg_block) != 1:
    raise SystemExit("Review ath12k reg.c 5 GHz freq_range block")
board_reg = output / "opd2404" / reg_path.name
board_reg.write_text(reg_source.replace(old_reg_block, new_reg_block))

mac_path = Path("out/ath12k-src/mac.c")
mac_source = (module / mac_path).read_text()
old_mac_5g_head = """\tif (supported_bands & WMI_HOST_WLAN_5GHZ_CAP) {
\t\tif (reg_cap->high_5ghz_chan >= ATH12K_MIN_6GHZ_FREQ) {"""
new_mac_5g_head = """\tif (supported_bands & WMI_HOST_WLAN_5GHZ_CAP) {
\t\tif (ab->hw_params->single_pdev_only) {
\t\t\tphy_id = ath12k_get_phy_id(ar, WMI_HOST_WLAN_5GHZ_CAP);
\t\t\treg_cap = &ab->hal_reg_cap[phy_id];
\t\t}

\t\tif (reg_cap->high_5ghz_chan >= ATH12K_MIN_6GHZ_FREQ) {"""
old_mac_5g_dup = """\t\t\tif (ab->hw_params->single_pdev_only) {
\t\t\t\tphy_id = ath12k_get_phy_id(ar, WMI_HOST_WLAN_5GHZ_CAP);
\t\t\t\treg_cap = &ab->hal_reg_cap[phy_id];
\t\t\t}
"""
if mac_source.count(old_mac_5g_head) != 1 or mac_source.count(old_mac_5g_dup) != 1:
    raise SystemExit("Review ath12k mac.c 5 GHz reg_cap selection")
board_mac = output / "opd2404" / mac_path.name
board_mac.write_text(
    mac_source.replace(old_mac_5g_head, new_mac_5g_head, 1).replace(old_mac_5g_dup, "", 1)
)
source = recipe.read_text()
replacements = {
    "subprocess.run(['xcrun', '-f', 'clang'], check=True, capture_output=True, text=True).stdout.strip()": repr(str(compiler)),
    "Path(subprocess.run(['brew', '--prefix', 'llvm'], check=True, capture_output=True, text=True).stdout.strip()) / 'bin'": repr(llvm.as_posix()),
}
for original, new in replacements.items():
    if source.count(original) != 1:
        raise SystemExit("Review sheng's wireless build tool selection")
    source = source.replace(original, "Path(" + new + ")" if original.startswith("Path(") else new)
job = "    jobs.append((src, obj, extra))"
if source.count(job) != 1:
    raise SystemExit("Review the Ath12kWifi source selection")
overrides = (
    f"    if src == module / {runtime_path.as_posix()!r}:\n"
    f"        src = Path({str(board_runtime)!r})\n"
    f"    elif src == module / {reg_path.as_posix()!r}:\n"
    f"        src = Path({str(board_reg)!r})\n"
    f"    elif src == module / {mac_path.as_posix()!r}:\n"
    f"        src = Path({str(board_mac)!r})\n"
)
source = source.replace(job, overrides + job)
os.environ.update(UNIXNU_XNU_ARCH="arm64e", UNIXNU_IOS_VERSION="27.0", UNIXNU_TOOLCHAIN=str(prefix))
sys.path.insert(0, str(root / "sources/UniXNU/scripts"))
sys.argv = [str(recipe), str(module), str(output)]
exec(compile(source, str(recipe), "exec"), {"__name__": "__main__", "__file__": str(recipe)})
