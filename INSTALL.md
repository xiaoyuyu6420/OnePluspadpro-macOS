# 已安装设备的启动与更新 / Launch and Update

本页适用于已完成 1/17/82 GiB UniXNU 直连 UFS 布局的一加 Pad Pro（OPD2404 / caihong，12 GB / 256 GB）。设备从 ColorOS 的 A 槽启动，并有这台设备的 Boot、Root 和 Data 安装记录。

## 准备

1. 从 ColorOS 开机。在开发者选项开启 USB 调试，用数据线连接主机并在平板上授权。主机需要 Python 3.11 或更新版本以及 `adb`、`fastboot`。Bootloader 须已解锁，Android 须允许 ADB shell 通过 `su` 读取现有布局，并在更新时写入 Boot FAT。预检复用 UniXNU 的 GPT 工具，请将 [固定版本的 UniXNU](https://github.com/UniXNU/UniXNU/commit/429d337ca53c8f88759710c4daf35bd6ff502f5f) 检出到 `sources/UniXNU`。
2. 在仓库根目录根据 [device.json.example](device.json.example) 创建自己的 `device.json`，填写这台平板的 ADB 和 fastboot 序列号。已有绑定时核对这两个字段。
3. 准备与当前安装匹配的构建目录，其中应有 `boot.fat`、`payload-build.json`、`kernel-build.json`，以及绑定本机 Boot 分区的 `carrier/boot.img` 和同级 `boot.json`。`--storage` 默认读取 `out/caihong-12g/storage`，其中需要 `installed-layout.json`、`seed-install.json`，以及 `plan-100g/` 下的 `plan.json`、`gpt-primary.after` 和 `gpt-backup.after`。

## 从 Android 启动

在仓库根目录运行，替换 `PATH` 为构建目录。先检查当前设备和安装。

```sh
python scripts/pad_macos.py check --boot-build "PATH"
```

如果平板上已经安装了这个候选的 Boot FAT，直接启动。命令会进入 fastboot 并用 `fastboot boot` 临时载入匹配的 UEFI 启动镜像。

```sh
python scripts/pad_macos.py boot --boot-build "PATH"
```

如果要切换到新候选，使用更新命令。它会更新现有的 UniXNU Boot FAT 分区，完成后临时引导。更新前保留可回退的 Boot FAT、匹配的 UEFI 启动镜像和当前 Data 备份。

```sh
python scripts/pad_macos.py update-and-boot --boot-build "PATH"
```

当存储安装记录或 UEFI 启动镜像放在别处时，可显式指定它们。只想离线检查本机文件时，在 `check` 后加 `--host-only`。如果设备绑定文件放在仓库外，可加 `--device-config`。

```sh
python scripts/pad_macos.py check --boot-build "PATH" --storage "STORAGE" --carrier "CARRIER"
```

电脑先核对本机绑定、两份 GPT、发行镜像及 Data 归属。更新只写 `unixnu-boot` 并读回校验。临时启动时电脑让平板进入 fastboot，再发送 UEFI 启动镜像。UEFI 从内部 UFS 加载 macOS。通过 macOS 的苹果菜单正常重新启动即可回到 Android。

## Android 桌面入口

上游参考机曾通过无线 ADB 触发一次性 Recovery 启动，并在回到 Android 后恢复 Recovery。12 GB 平板上的 v2 启动器目前只有构建和主机拆验记录。从平板桌面点图标、独立于电脑启动，需要另外验证该设备的 Recovery 引导和自动恢复。现有 USB 方案由电脑发送启动镜像，Android 界面负责开启调试和授权连接。 [Recovery v2 实验入口](scripts/build_pad_recovery_launcher_v2.py)

## 原厂布局的首次安装

首次安装需要按目标平板的实际分区几何制定并人工验证安装方案。先完整备份用户数据和受影响的分区，准备并确认可用的 Android 恢复路径，再分别核对主、备 GPT 和 APFS Data 的归属。公开仓库的一键入口只接受已配置的 UniXNU 布局。构建输入和移植范围见交接文档。 [构建输入](BUILD-INPUTS.md) · [移植交接](HANDOFF.md)
