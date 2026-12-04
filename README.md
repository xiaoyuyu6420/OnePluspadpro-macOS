# OnePlus Pad Pro · UniXNU macOS port

一加 Pad Pro（OPD2404 / caihong，Snapdragon 8 Gen 3）的 UniXNU macOS 板级移植。欢迎接手驱动、性能和构建复现工作。

12 GB / 256 GB 实机已进入 macOS 27.3 桌面。核对过原生 16 KiB 页、8 核、约 10.36 GiB 可用内存、3000×2120 120 Hz DPU 直出、Adreno 750 Metal、Wi-Fi、官方磁吸键盘和触控板。本项目仍处于开发阶段。桌面动画有掉帧，持续负载下温度与功耗偏高，IRIS33 视频硬解尚未通过。144 Hz、整机休眠与更多外设仍待验收。

- [实机结果、源码入口和回退](HANDOFF.md)
- [Linux 构建输入、上游提交和复现缺口](BUILD-INPUTS.md)
- [板级移植记录](porting.toml)

仓库提供板级源码、构建脚本和补丁。构建需要开发者自行取得匹配的 Apple 系统输入和原厂固件，并按目标设备生成绑定、分区几何及恢复资料。部署入口保留对设备和分区的核验，公开模板的绑定值默认为空。详见交接文档。

本项目基于 [UniXNU](https://github.com/UniXNU/UniXNU)。板级项目采用 [BSD-2-Clause-Patent](LICENSE)。IRIS 文件按各自 SPDX 声明适用 [GPL-2.0-only](LICENSES/GPL-2.0-only.txt)，Mesa 寄存器定义保留 [上游 MIT 声明](drivers/PadNativeMetal/cpp/pm4-a740/third_party/mesa-registers/xml/freedreno_copyright.xml)。其它引用以相应文件和上游项目的版权声明为准。
