# OnePlus Pad Pro · macOS 移植交接 / Port Handoff

本仓库维护一加 Pad Pro（OPD2404 / caihong，Snapdragon 8 Gen 3 / SM8650，Adreno 750）的 UniXNU 板级移植。本文的实机结论来自 12 GB / 256 GB 配置与 macOS 27.3（26C5035r）。其它容量、面板、厂商系统版本和同型号参考机需要独立核对。

## 已验证的桌面

| 范围 | 实机结果 |
| --- | --- |
| 启动与内存 | 原生 arm64e XNU、16 KiB CPU 页、8 核在线（6P + 2E），进入并解锁 macOS 桌面。该配置约有 10.36 GiB 对 XNU 可见。其余内存涉及固件保留和 EFI 所有权。 |
| UFS 与 APFS | 从内部 UFS 启动。Boot FAT、验证根卷和可写 Data 卷分开。已验证 Data 持久化、正常回到 Android 和再次临时引导。 |
| 显示 | 双 DSI 原生 3000×2120、120 Hz，DPU 直出和硬件 VBlank 已验证。另有实机启动记录的 60 Hz GOP 拷屏诊断路径。面板刷新率与桌面实际提交帧率分别记录。 |
| GPU | Route 3 将 Metal 着色器 AIR 编译至 NIR、IR3，支持的工作由 Adreno 750 执行。签名插件直接提交 PM4，运行时为零 Vulkan／Turnip。桌面合成和实际 GPU 作业已观察到。 |
| 输入 | 官方磁吸键盘输入，Pogo 触控板的 UART 接收中断与 macOS 原生多点 HID 已验证。16 ms 活跃超时选项曾从 FIFO 读出未同时观测到中断的数据。100 ms 对照保留原时序，两者都记录超时分类。 |
| 无线与音频 | Wi-Fi 关联、DHCP 和数据传输已验证。蓝牙已完成固件启动与 HCI 通信，附件兼容性需逐项验收。原配内置扬声器已完成 48 kHz 双声道播放。 |

## 源码入口

- [板级配置](board.toml)、[移植记录](porting.toml)、[依赖来源](feeds.toml) 和 [XNU 补丁顺序](patches/xnu/series) 描述设备、配置和补丁边界。
- [固件平台](firmware/) 使用 Project Mu、DarwinBoot 和板级 UEFI 适配。内核配置位于 [configs](configs/)，板级设备树位于 [dts](dts/)。
- [板级驱动](package/) 中，`PadDpuScanout.inc` 与 `PadDpuVblank.inc` 管理显示，`PadA750*.inc` 管理 GPU 交接和调频，`PadPogoUart.inc` 与 `PadPogoTrackpad.inc` 管理磁吸触控板。`PadUfsBootTrace.inc` 保存启动和运行诊断。
- [Route 3 Metal](drivers/PadNativeMetal/) 包含 Objective-C++ 前端、AIR 编译器、Rust 计划器和 PM4 生成器。签名插件及其 owner trust 随匹配的 GPU addon 打包。

## 构建与复现

在 Linux 或 Linux 虚拟机中使用隔离的 arm64e 工具链。准备 Python 3、Git、CMake、Ninja、匹配的 Darwin linker 和签名工具。Metal 构建还需要其指定的 Rust、SDK 和固定版本 Mesa 输入。保留 arm64e 指针认证和 16 KiB 配置。参见 [Linux 工具链说明](toolchain/README.md) 和 [本地来源配置模板](local.toml.example)。

独立准备匹配版本的 UniXNU 及共享组件、合法取得的 Apple 系统输入、从目标平板提取的原厂固件和设备树。用 [系统输入准备](scripts/prepare_pad_images.py)、[厂商固件准备](scripts/prepare_pad_firmware.py) 和 [根卷策略生成](scripts/make_pad_root_policies.py) 生成各阶段输入。系统镜像、原厂固件、SDK、启动盘、卷镜像、签名凭据和设备原始回执留在本地。公共源码包只携带允许再分发的代码与文档。

每台设备需要自己的绑定、GPT 布局、Data 归属和恢复记录。公开快照中的占位序列号、固件 Boot 分区 GUID 和 `device.json.example` 需要按目标设备配置。首次安装需要先补齐通用绑定入口，并在目标设备上分别验证 GPT 两份副本、原 Android 数据备份和恢复路径。下列构建模板适用于已具备匹配输入与恢复计划的开发配置。更完整的输入清单见 [构建输入](BUILD-INPUTS.md)。

```sh
python3 toolchain/build.py --jobs 16
export UNIXNU_TOOLCHAIN="$PWD/.cache/pad-toolchain"

python3 scripts/build_pad_native_metal_r3.py

python3 scripts/build_pad_storage_kernel.py \
  --direct-ufs --gop-display --edge-scheduler \
  --dpu-commit-active --dpu-fence-gate \
  --a750-graphics --a750-upstream "$ADRENO_SOURCE" --a750-cp-timestamps \
  --wifi-stack --bluetooth --iris33 \
  --root-policy-report "$ROOT_POLICY_REPORT" \
  --work-dir "$BUILD_WORK" --report "$KERNEL_REPORT"

python3 scripts/build_pad_storage_payload.py \
  --direct-ufs --graphics-console-trace --stay-in-macos \
  --a750-graphics --a750-metal-runtime "$METAL_RUNTIME" \
  --observe-a750-clocks --gpu-stock-dvfs \
  --touch-transport --pogo-keyboard --pogo-active-watchdog 16 \
  --backlight-ui --panel-120hz --dpu-scanout 2 --dpu-vblank \
  --desktop-metrics-only --edge-weighted-spill --wifi-pcie 4 \
  --ipi-evidence "$IPI_EVIDENCE" \
  --drop-boot-arg armcpu-diagnostics --drop-boot-arg exec-log \
  --work-dir "$BUILD_WORK" --boot-image "$BOOT_FAT" --report-dir "$PAYLOAD_REPORT_DIR"
```

`ADRENO_SOURCE` 指向与内核匹配的上游驱动源码。根卷策略和 IPI 记录来自同一目标设备与构建配置。先用 [音频 HAL 构建](scripts/build_pad_audio_hal.py)、[音频运行时组装](scripts/build_pad_audio_runtime.py) 与 [启动运行时组装](scripts/build_pad_boot_runtime.py) 准备所选功能，再把与签名、信任缓存和 addon 对应的运行时 manifest 传给 `METAL_RUNTIME`。内部 UFS 的临时引导载体另由 [固件构建脚本](scripts/build_pad_firmware_probe.py) 生成并校验。

每个可复现候选应保存源码提交和补丁顺序、编译器与链接器版本、所有输入摘要、内核与 payload manifest。发布诊断结论前，核对严格预链接无缺失或桩项、arm64e/PAC、原生 16 KiB 配置、实际 FAT 中的内核、设备树、加载参数、信任缓存和 addon。新机器的产物哈希以实际输入和读回为准。

## 回退与贡献者起点

从 ColorOS 更新或启动已经配置好的平板，使用 [一键启动与更新入口](INSTALL.md)。

1. 保存当前可用的 Boot FAT、匹配的临时载体、构建 manifest 和独立的恢复记录。首次布局工作使用目标机自己的只读核验与上游回退流程。
2. 在已有且核验通过的 UFS 布局上，从 rooted Android 使用 [Boot 更新入口](scripts/install_pad_ufs.py) 的 `--update-boot` 仅更新 Boot，完成整卷读回。启动用仓库的 [临时引导入口](scripts/start_pad_12g_macos.py) 和匹配载体。正常换版保留 Android 启动分区、Root 和 Data。
3. 若候选停在 Qualcomm 900E，记录枚举状态并用物理电源键回到 Android。先保存故障 Boot 读回，再恢复上一份已验证的 Boot FAT，核对整卷以及原 Data 卷的保留情况。
4. 用同一次启动的证据确认真正进入桌面、16 KiB 页、8 核、刷新率和 DPU 锁存增长。只读入口包括 `hw.pagesize`、`hw.ncpu`、`hw.opd2404_input_status`、`hw.opd2404_charger_status`、`CaihongScanout` 和 `CaihongGpuTiming`。从完整 Boot 读回离线解析时带上配对 manifest。

```sh
python3 scripts/read_pad_boot_trace.py --checkpoint graphics-console-trace \
  --manifest "$PAYLOAD_MANIFEST" --image "$BOOT_READBACK" --output "$TRACE_DIR"
```

启动事故报告区分主机编译通过、载体接受、桌面确认和持续运行。共享记录先去除设备标识、卷标识、网络信息和凭据。性能对照使用同内核、同刷新率、亮度、电源输入和温度区间，只切换一个待验证选项。

## 2026 年 12 月 5 日实机交接验证

- **IRIS DMA32 候选 `b1f21c27…`。** 确认进入原生 3000×2120、120 Hz DPU 直出桌面，8 核、16 KiB 页、原 Data 卷和 ZCode 可用。44 秒离线 H.264 720p30 播放期间，VideoToolbox 会话计数从 20 增至 22，IRIS 输入、输出和完成图片计数始终为 0。`meta_dma32=1` 已生效，16 KiB 元数据缓冲的物理地址仍需 36 位，触发 `metadata-range rc=-22`，该路径未提交 PAS 初始化。下一步是检查低地址分配 API 实际限制的地址范围和分配回退条件，同时保留固件认证流程。
- **回退镜像 `776a437e…`。** 120 Hz、16 ms Pogo 版本已回写、读回并再次进入桌面。原 Data 卷与 ZCode 可用，DPU 已确认锁存。候选保全了 184 个 Boot trace 样本，记录内核 panic 为 0。
- **GPU cache 循环展开。** 同内核的控制版和候选版已完成主机产物核验。尚未实机比较，暂无帧率、温度或能效收益数据。

## 当前质量缺口

- **桌面表现与热管理。** 120 Hz 是面板刷新率。实际滚动仍有跨多个刷新周期的帧，且已观测到 GPU 栅栏前等待、持续负载下的升温和掉电。空闲、合成、应用前台任务和软件视频播放需要分别计量。以实测锁存增量和帧间隔报告流畅度。
- **144 Hz。** 原厂设备树有时序与 LP DCS 切换命令。双 DSI／DPU 同步切换、读回与回退仍待资格验证。日常候选沿用已验证的 120 Hz。
- **媒体。** 基准版停在 PAS 元数据初始化，DMA32 候选在调用 PAS 之前被元数据地址检查拒绝。两版均未观察到 IRIS33 硬件解码出帧。NPU 应用接口仍待实现。
- **休眠与外设。** 显示熄屏与恢复已有实机记录。整机 suspend/resume、硬件按键唤醒与休眠后的外设重连需单独验证。麦克风、摄像头桌面取流、USB-C 外设模式和更多蓝牙附件也需要各自的端到端证据。

优先贡献可独立复现的修补，例如核对同一次启动的 GPU 作业和 DPU 锁存、在等条件下比较空闲功耗，或为指定外设补充最小的读回诊断。板型、输入来源、改动点和实机证据应随变更一起记录。
