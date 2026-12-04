# 构建输入与复现 / Build Inputs

本页面向熟悉 UniXNU、XNU、UEFI 和 arm64e 的维护者。范围为一加 Pad Pro（OPD2404 / caihong）、SM8650、原生 16 KiB CPU 页、macOS 目标构建 `26C5035r`。快照可用于源码评审。完整构建及逐字节复现还需要下列输入和构建记录。

## 已知公开源码基线

| 组件 | 修订 |
| --- | --- |
| UniXNU 构建与共享框架 | [429d337ca53c8f88759710c4daf35bd6ff502f5f](https://github.com/UniXNU/UniXNU/commit/429d337ca53c8f88759710c4daf35bd6ff502f5f) |
| Apple XNU 12377.121.6 | [ac9718fb1af618d5ce8678d0dc6e8a58f252216f](https://github.com/apple-oss-distributions/xnu/commit/ac9718fb1af618d5ce8678d0dc6e8a58f252216f) |
| Sheng 共享组件参考基线 | [9a69dc2de2a8aade744b2187693e9c69c03625a0](https://github.com/UniXNU/UniXNU-sheng/commit/9a69dc2de2a8aade744b2187693e9c69c03625a0) |
| SM8550 共用描述 | [23b2049fcd9e30356161def84231334fb55ecca9](https://github.com/UniXNU/UniXNU-sm8550-common/commit/23b2049fcd9e30356161def84231334fb55ecca9) |
| Adreno 内核侧 | [2962e289c9690aeb668072c170679e6fb28bf8de](https://github.com/UniXNU/Adreno740/commit/2962e289c9690aeb668072c170679e6fb28bf8de) |
| Linux arm64e 工具链基线 | [58c46bae21181fb4240cf964461bea738d96d50e](https://github.com/llvm/llvm-project/commit/58c46bae21181fb4240cf964461bea738d96d50e) |
| DarwinBoot | [5243c68ec332a227fe3680cd5da6d5a0e127035c](https://github.com/UniXNU/DarwinBoot/commit/5243c68ec332a227fe3680cd5da6d5a0e127035c) |
| Mu-Silicium | [fb4efb37b4ac289ce83ad94c7acb73defb87955c](https://github.com/Project-Silicium/Mu-Silicium/commit/fb4efb37b4ac289ce83ad94c7acb73defb87955c) |

Adreno 内核侧应单独固定到表中修订，因为框架锁定的子模块使用另一修订。Sheng 参考基线之上还有实际构建使用的文件覆盖和补丁。共用描述与固件集成也有工作树差异。需要把这些差异整理成可审查的补丁序列，并记录应用后输入的 SHA-256。

## 其它组件与工具来源

- WCN7850 Wi-Fi 使用 Ath12kWifi 的 Linux 无线栈和 wpa_supplicant。蓝牙基于 QcaBluetooth，构建时按组件的来源锁定表取用 Linux `btqca.c`。 [Ath12kWifi](https://github.com/UniXNU/Ath12kWifi) · [wpa_supplicant](https://w1.fi/wpa_supplicant/) · [QcaBluetooth](https://github.com/UniXNU/QcaBluetooth) · [锁定的 btqca.c](https://raw.githubusercontent.com/ianchb/sm8550-mainline/1fb56e66091e71160d7c7f8e13b065d5b6ab8b8c/drivers/bluetooth/btqca.c)
- Route 3 使用 Rust/Cargo 构建原生 Metal 组件。旧的可选 GPU 构建流程使用 Mesa Turnip 和 metal2vulkan。 [Rust](https://www.rust-lang.org/) · [Mesa Turnip](https://docs.mesa3d.org/drivers/freedreno.html) · [metal2vulkan](https://github.com/steelbrain/metal2vulkan) · [UniXNU 分支](https://github.com/UniXNU/metal2vulkan)
- Linux 主机使用 LLVM/Clang 编译 arm64e，cctools-port 链接 Mach-O，ldid 生成签名，ipsw 准备 AEA 和 dyld 输入。 [LLVM](https://github.com/llvm/llvm-project) · [cctools-port](https://github.com/tpoechtrager/cctools-port) · [ldid 固定修订](https://github.com/ProcursusTeam/ldid/commit/af86971ae72ec3ed3d0a699107c4e882324c941b) · [ipsw](https://github.com/blacktop/ipsw/releases/tag/v3.1.749)

## Linux IRIS33 输入

按 Linux stable 7.3.3 修订 `d50d994bffa3c7c6db2d8bc4c5f0c55e3f46b0cd` 取得四份源码，逐文件核对原始字节后再交给板级 shim。保持 LF 换行和原始许可证标记。 [Linux stable 修订](https://github.com/gregkh/linux/commit/d50d994bffa3c7c6db2d8bc4c5f0c55e3f46b0cd)

| 文件 | SHA-256 |
| --- | --- |
| [iris_vpu_buffer.c](https://raw.githubusercontent.com/gregkh/linux/d50d994bffa3c7c6db2d8bc4c5f0c55e3f46b0cd/drivers/media/platform/qcom/iris/iris_vpu_buffer.c) | `5a377805fb0b68ef20587e1105dc98acc729777d7e6361c734ac75fd54ba8e2e` |
| [iris_vpu_buffer.h](https://raw.githubusercontent.com/gregkh/linux/d50d994bffa3c7c6db2d8bc4c5f0c55e3f46b0cd/drivers/media/platform/qcom/iris/iris_vpu_buffer.h) | `8661857988ba99bbc52af2d58a9a31e59ae803a025bc8ec0815148db4a6d70d9` |
| [iris_hfi_gen1_defines.h](https://raw.githubusercontent.com/gregkh/linux/d50d994bffa3c7c6db2d8bc4c5f0c55e3f46b0cd/drivers/media/platform/qcom/iris/iris_hfi_gen1_defines.h) | `55f3d6df21d3865dcf318793e40fcaf6af7096911fdf91ef20802cdd97f847ed` |
| [iris_hfi_gen2_defines.h](https://raw.githubusercontent.com/gregkh/linux/d50d994bffa3c7c6db2d8bc4c5f0c55e3f46b0cd/drivers/media/platform/qcom/iris/iris_hfi_gen2_defines.h) | `4caef320905199464babd26a7cb381866f5420e08a13b542c105a6e845c6463a` |

IRIS 还需目标 ColorOS 的原厂签名 `vpu33_4v.mbn` 和同机型、同配置采集的原厂 FDT。打包时应核对签名镜像字节和 carveout，再确认运行时 addon 内的固件与内核的预期摘要一致。DMA32 是可选的 PAS 元数据分配诊断，保留 OEM 认证流程。硬件解码须通过实机播放和 VPU 输入、输出、完成图片计数确认。 [Linux PAS 元数据接口](https://github.com/torvalds/linux/blob/master/drivers/firmware/qcom/qcom_scm.c#L597-L644)

## 仍需补齐的材料

- **Apple 输入和工具链**。独立准备目标版本的 Apple 系统输入、用于 prelink 的原始内核缓存、匹配 SDK 和 Linux 上可运行的 Darwin 链接与签名工具。板级 LLVM 补丁必须在固定修订上应用，并保留 arm64e 指针认证。
- **设备固件和设备树**。由维护者提供目标平板的原厂 FDT、UEFI 所需的厂商固件，以及对应的 A750、WCN7850、蓝牙和 IRIS 固件。记录来源、大小与 SHA-256。设备绑定、卷标识、凭据、完整磁盘和个人数据通过授权渠道独立保管。
- **相机和显示 ABI 输入**。从获授权的输入本地重做原厂 Chromatix 派生表 `PadCameraTables.h` 和目标 macOS 构建专用的显示、UVC ABI 映射。公开快照保留引用这些材料的驱动与编译入口。依赖这些文件的构建需要先补齐输入。
- **Route 3 运行时**。构建配方还需要 Rust 1.98、固定 Mesa `85fda3b36405bcaea8bffc64aa4f2651dc90770d` 的编译器静态库、匹配 SDK 和 arm64e PAC 审计工具。按同一签名清单匹配 Metal 插件、GPU addon、TrustCache 和关联运行时载荷。 [NativeMetal 源码](https://github.com/UniXNU/NativeMetal)
- **精确候选重放**。IRIS DMA32 与 GPU 缓存展开各自从冻结的控制内核重链，只替换对应的 IRIS 或 GPU 对象。逐字节重放还需要生成的源码与头文件、原始归档成员、完整链接命令和 Apple prelink 输入。GPU A/B 使用同一内核、同一签名运行时和同一 UEFI carrier，通过 ADT 切换 GPU 缓存选项。单对象重链范围须以归档与 FAT 回读证明。

## 建议的首轮重建

1. 在隔离的 Linux 工作树检出表中修订，依次应用板级补丁及审核后的共享组件差异。把源码 URL、完整修订、补丁顺序、生成文件与工具版本写入机器可读清单。补齐缺失的覆盖文件后，再把清单用作重建入口。
2. 从独立取得的 Apple 与设备输入生成根卷策略、固件清单和运行时。通过 `toolchain/build.py` 准备 LLVM，使用 `build_pad_storage_kernel.py` 与 `build_pad_storage_payload.py` 构建原生 16 KiB 的直连 UFS 控制组。保留 120 Hz 硬件 VBlank、16 ms Pogo 与同一 Data 配置作为比较基线。
3. 先复现可核对的控制组，再分别开启 `--iris-dma32` 和 `--gpu-cache-unroll`。核验原生内核构建参数、prelink 闭包、实际 FAT 成员、ADT 选项与独立 trace token。随后单独记录实机启动、IRIS 硬解和 GPU A/B 结果。
