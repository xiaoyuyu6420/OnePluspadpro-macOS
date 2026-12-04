# OnePlus Pad Pro · UniXNU macOS port

一加 Pad Pro（OPD2404 / caihong，Snapdragon 8 Gen 3）的 UniXNU macOS 板级移植。欢迎接手驱动、性能和构建复现工作。

12 GB / 256 GB 实机已进入 macOS 27.3 桌面。核对过原生 16 KiB 页、8 核、约 10.36 GiB 可用内存、3000×2120 120 Hz DPU 直出、Adreno 750 Metal、Wi-Fi、官方磁吸键盘和触控板。本项目仍处于开发阶段。桌面动画有掉帧，持续负载下温度与功耗偏高，IRIS33 视频硬解尚未通过。144 Hz、整机休眠与更多外设仍待验收。

- [实机结果、源码入口和回退](HANDOFF.md)
- [从 Android 一键启动或更新已安装的 macOS](INSTALL.md)
- [Linux 构建输入、上游提交和复现缺口](BUILD-INPUTS.md)
- [板级移植记录](porting.toml)

仓库提供板级源码、构建脚本和补丁。构建需要开发者自行取得匹配的 Apple 系统输入和原厂固件，并按目标设备生成绑定、分区几何及恢复资料。部署入口保留对设备和分区的核验，公开模板的绑定值默认为空。详见交接文档。

## 上游项目与致谢

- **系统与板级基础**。UniXNU 提供构建框架和共享驱动。UniXNU-sheng 提供已验证根卷、平台电源和音频等实现的移植基础，共用设备树来自 SM8550 平台描述。 [UniXNU](https://github.com/UniXNU/UniXNU) · [UniXNU-sheng](https://github.com/UniXNU/UniXNU-sheng) · [SM8550 共用描述](https://github.com/UniXNU/UniXNU-sm8550-common) · [Apple 开源 XNU](https://github.com/apple-oss-distributions/xnu)
- **UEFI 与启动**。Project Mu 和 EDK II 提供固件基础，Mu-Silicium 提供 ARM64 平台移植，DarwinBoot 加载 XNU。板级固件的启动超时逻辑借鉴了 xigua 的 `XiguaProbeResetDxe`。 [Project Mu](https://microsoft.github.io/mu/) · [EDK II](https://github.com/tianocore/edk2) · [Mu-Silicium](https://github.com/Project-Silicium/Mu-Silicium) · [DarwinBoot](https://github.com/UniXNU/DarwinBoot) · [xigua 源码引用](firmware/Platforms/OnePlus/caihongPkg/Drivers/PadProbeResetDxe/PadProbeResetDxe.c)
- **图形**。本项目在 NativeMetal 和 Adreno740 的基础上适配 Adreno 750。Metal 着色器编译使用 Mesa 的 NIR 和 Freedreno IR3，寄存器 XML、生成器和生成头文件也来自 Mesa。 [NativeMetal](https://github.com/UniXNU/NativeMetal) · [Adreno740](https://github.com/UniXNU/Adreno740) · [Mesa/Freedreno](https://docs.mesa3d.org/drivers/freedreno.html) · [Mesa 来源清单](drivers/PadNativeMetal/manifests/mesa_pin.json)
- **存储与外设**。UFS、Novatek 触控、HID、Wi-Fi、蓝牙和 USB 分别复用或适配下列 UniXNU 组件。 [ShengUfs](https://github.com/UniXNU/ShengUfs) · [ShengNovatekTouch](https://github.com/UniXNU/ShengNovatekTouch) · [ShengHidInput](https://github.com/UniXNU/ShengHidInput) · [Ath12kWifi](https://github.com/UniXNU/Ath12kWifi) · [QcaBluetooth](https://github.com/UniXNU/QcaBluetooth) · [QcomDwc3](https://github.com/UniXNU/QcomDwc3)
- **视频解码与面板**。IRIS33 适配引用 Linux IRIS 驱动，并保留 Qualcomm Innovation Center 与 The Linux Foundation 在 HFI 头文件中的版权声明。面板时序和 DSI 接口参考一加公开的 SM8650 显示驱动。 [Linux IRIS 修订与文件来源](BUILD-INPUTS.md#linux-iris33-输入) · [厂商 HFI 头文件](package/iris33/vendor/) · [OnePlusOSS SM8650 显示驱动](https://github.com/OnePlusOSS/android_kernel_modules_and_devicetree_oneplus_sm8650/tree/0a4a245d2786bf25a9683cfc3839d6ee5b8562e4/vendor/qcom/opensource/display-drivers)

板级项目采用 [BSD-2-Clause-Patent](LICENSE)。仓库保留 [固件上游声明](LICENSES/Mu-Silicium.txt)、[NativeMetal 组件 MIT 声明](LICENSES/)、[Mesa MIT 声明](drivers/PadNativeMetal/cpp/pm4-a740/third_party/mesa-registers/xml/freedreno_copyright.xml)、[IRIS GPL-2.0-only 文本](LICENSES/GPL-2.0-only.txt) 和 [LLVM 补丁相关许可证](LICENSES/LLVM.txt)。具体文件适用其源码中的许可证标记。 [完整来源与固定修订](BUILD-INPUTS.md)
