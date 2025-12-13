# android-tools-ios

[English](#english)

面向越狱 iOS 的有线 USB-C **`adb`** 与 **`fastboot`** 命令行工具集。

直接用一条 USB-C 线把 iPhone 连到 Android 手机（或经由 USB-C 扩展坞），就能在 iPhone 终端里执行 `adb shell`、`adb push/pull`、`adb install`、`adb forward` 和 `fastboot flash/boot` 等操作，不需要电脑，也不依赖 Wi-Fi 无线调试。

## 它解决了什么问题

- **插上即用**：USB-C iPhone 直连 Android 手机时默认只充电，本工具会自动切到 USB 主机模式，不需要手动切换。
- **开箱即用的 USB 权限**：安装脚本自动为 `adb` 与 `fastboot` 签好 IOKit USB Host 与 USB-C PD 权限，配合 Procursus 原版 `libusb-1.0-0` 即可直接以普通 `mobile` 用户运行。
- **原生轻量实现**：纯 C 实现，零重型 C++/BoringSSL/protobuf 依赖；RSA-2048 鉴权直接调用 iOS 原生 `Security.framework`，密钥按标准 PEM 格式保存在 `~/.android/adbkey`（也兼容从电脑复制过来的密钥）。
- **同时覆盖 `adb` 与 `fastboot`**：`adb` 支持有线 USB 与无线 TCP；`fastboot` 支持原始镜像与 Android Sparse 镜像，大镜像超出 `max-download-size` 时自动分片刷写。

## 支持命令

- **`adb`**：`devices [-l]`、`wait-for-device`、`shell`（`shell_v2` 交互式 PTY / 单条命令，自动回退经典 `shell:`）、`exec-out`、`push` / `pull`（`sync` v2 + `delayed_ack`，支持单文件与目录递归）、`ls`、`install`、`install-multiple`（Split APK 流式安装）、`uninstall`、`sideload`、`logcat`、`reboot`、`remount`、`tcpip`、`usb`、`root`、`unroot`、`get-state`、`get-serialno`、`connect`、`forward`
- **便捷命令与结构化输出**：全局 `--json`（`devices`、`ls`、`get-state`、`get-serialno`、`connect`、`app list|info`、`screenshot`、`ui dump|find`）、`screenshot [out.png|-]`、`open <url>`、`app list|info|launch|stop|clear|grant|revoke`、`ui tap|swipe|text|key|dump|find`
- **`fastboot`**：`devices`、`getvar`、`flash`、`boot`、`erase`、`set_active`、`oem`、`flashing`、`reboot`、`continue`

## 与官方 `adb` 的区别

本项目的 `adb` 是面向 iOS 从零实现的无守护进程精简客户端，并非官方 AOSP `adb` 的移植，行为存在以下差异：

- **无常驻 `adb server`**：每次命令直连设备、退出即释放。因此**不支持多终端并发共用同一条 USB 连接**；`adb connect <host:port>` 仅用于测试连通性，后续命令需显式指定 `-s <host:port>`。
- **端口转发为前台单连接**：`adb forward` 会阻塞在当前终端（Ctrl-C 退出），且一次仅处理一个串行连接，不支持 `forward --list` 与 `adb reverse`。
- **协议取舍**：
  - `shell_v2`、`sync` v2（无压缩，支持 > 4 GB 单文件与 64-bit 元数据）与 `delayed_ack` 滑动窗口流控已按设备能力自动协商（老设备自动回退经典协议）；不支持 `sync` 压缩传输（LZ4 / Zstd / Brotli）。
  - 无线调试仅支持传统明文 TCP（`adb tcpip 5555`），不支持 Android 11+ 的 `adb pair` / TLS / mDNS 自动发现。
- **命令子集**：不支持 `bugreport`、`backup/restore`、`jdwp`、`emu` 等桌面进阶命令；额外提供了 `screenshot`、`open`、`app`、`ui` 与全局 `--json` 输出。

## 路线图

| 状态 | 方向 / 能力 | 说明 |
| :--- | :--- | :--- |
| **已实现** | 有线 USB-C 自动切 Host、原生 RSA-2048 鉴权、roothide 路径兼容 | 无常驻守护进程、零重型依赖，覆盖核心 `adb` 与 `fastboot` 命令 |
| **已实现** | `shell_v2` 协议 | 分离 stdout/stderr、透传远程退出码、同步终端窗口缩放（`SIGWINCH`），自动回退旧协议 |
| **已实现** | `sync` v2（无压缩）与 `delayed_ack` 流控 | `STA2`/`LIS2`/`SND2`/`RCV2` 突破 4 GB 单文件上限，滑动窗口并发收发 |
| **已实现** | 全局 `--json` 结构化输出 | 为 `devices`、`ls`、`get-state`、`app list` 等查询命令提供机器可读输出 |
| **已实现** | 高层便捷命令：`screenshot` / `open` / `app` / `ui` | 封装截屏、打开链接、应用启停与列表、基础 UI 交互，减少手敲 `adb shell` |
| **已实现** | `install-multiple` | 支持 Split APK / 多包流式会话安装 |
| **暂不计划** | 常驻 `adb server`、Android 11+ `adb pair`/TLS/mDNS、`sync` 压缩、`backup/restore`/`emu`/`jdwp` | 保持无常驻、轻量零重型依赖定位；无线调试可插线执行 `adb tcpip 5555` |

## 环境要求

- 已越狱的 iOS 14+ 设备（rootless `iphoneos-arm64` 或 roothide `iphoneos-arm64e`）
- 已安装 Procursus 的 `libusb-1.0-0` 和 `ldid`
- USB-C iPhone 支持全自动角色切换；Lightning 机型可通过苹果官方 USB 相机转换器（CCK）以 Host 模式连接

## 安装与使用

见文末 [安装 / Installation](#安装--installation)、[常用命令 / Usage](#常用命令--usage) 与 [从源码构建 / Build from Source](#从源码构建--build-from-source)。

---

# English

Wired USB-C **`adb`** and **`fastboot`** CLI tools for jailbroken iOS.

Connect an Android phone to your iPhone over a USB-C cable (or a USB-C hub) and run `adb shell`, `adb push/pull`, `adb install`, `adb forward`, and `fastboot flash/boot` directly from an iOS terminal — no computer or Wi-Fi debugging required.

## What It Solves

- **Plug-and-Play USB-C Connection**: Automatically switches a USB-C iPhone from charging-only mode into USB Host mode without manual intervention.
- **Ready-to-Run Entitlements**: Package installation signs both `adb` and `fastboot` with the required IOKit USB Host and USB-C PD entitlements so they run directly as non-root `mobile` on top of stock Procursus `libusb-1.0-0`.
- **Lightweight Native C Implementation**: Zero C++/BoringSSL/protobuf bloat. ADB RSA-2048 authentication uses Apple's native `Security.framework` and stores standard PEM keys at `~/.android/adbkey` (compatible with keys copied from a desktop host).
- **Both `adb` and `fastboot` Included**: `adb` supports both wired USB and TCP (`-s host:port`); `fastboot` handles raw and Android sparse images with automatic chunked sparse splitting when an image exceeds `max-download-size`.

## Supported Commands

- **`adb`**: `devices [-l]`, `wait-for-device`, `shell` (`shell_v2` interactive PTY or single command, with legacy `shell:` fallback), `exec-out`, `push` / `pull` (`sync` v2 + `delayed_ack`, files and recursive directories), `ls`, `install`, `install-multiple` (streaming Split APK install), `uninstall`, `sideload`, `logcat`, `reboot`, `remount`, `tcpip`, `usb`, `root`, `unroot`, `get-state`, `get-serialno`, `connect`, `forward`
- **Ergonomic commands & JSON**: global `--json` (`devices`, `ls`, `get-state`, `get-serialno`, `connect`, `app list|info`, `screenshot`, `ui dump|find`), `screenshot [out.png|-]`, `open <url>`, `app list|info|launch|stop|clear|grant|revoke`, `ui tap|swipe|text|key|dump|find`
- **`fastboot`**: `devices`, `getvar`, `flash`, `boot`, `erase`, `set_active`, `oem`, `flashing`, `reboot`, `continue`

## Differences from Official `adb`

This `adb` is a lightweight, daemonless clean-room C client for iOS rather than a port of AOSP `adb`. Keep these differences in mind:

- **No persistent `adb server`**: Each invocation connects directly to the device and exits cleanly. Concurrent access to the same USB device from multiple terminals is **not supported**. `adb connect <host:port>` only verifies reachability; pass `-s <host:port>` on subsequent commands.
- **Foreground single-client forwarding**: `adb forward` runs in the foreground (stop with Ctrl-C) and handles one client connection at a time. `forward --list` and `adb reverse` are not supported.
- **Protocol scope**:
  - `shell_v2`, uncompressed `sync` v2 (> 4 GB files & 64-bit metadata), and `delayed_ack` sliding-window flow control are negotiated automatically with fallback for older devices; `sync` compression (LZ4 / Zstd / Brotli) is not implemented.
  - Wireless debugging supports plain TCP (`adb tcpip 5555`) only — Android 11+ `adb pair` / TLS / mDNS discovery is not supported.
- **Command subset**: Desktop commands such as `bugreport`, `backup/restore`, `jdwp`, and `emu` are not implemented. Extra convenience commands (`screenshot`, `open`, `app`, `ui`) and global `--json` output are included.

## Roadmap

| Status | Feature | Notes |
| :--- | :--- | :--- |
| **Done** | Auto USB-C Host swap, native RSA-2048 auth, roothide path mapping | Daemonless, zero heavy dependencies, core `adb` & `fastboot` commands |
| **Done** | `shell_v2` protocol | Separate stdout/stderr, remote exit codes, terminal resize (`SIGWINCH`), legacy fallback |
| **Done** | `sync` v2 (uncompressed) & `delayed_ack` flow control | `STA2`/`LIS2`/`SND2`/`RCV2` 64-bit metadata & sliding-window flow control |
| **Done** | Global `--json` output | Machine-readable output for `devices`, `ls`, `get-state`, `app list`, and more |
| **Done** | High-level ergonomics: `screenshot`, `open`, `app`, `ui` | One-line screenshot, URL open, app list/launch/stop, and basic UI actions |
| **Done** | `install-multiple` | Split APK / multi-package streaming session installation |
| **Won't Do** | Persistent `adb server`, Android 11+ `adb pair`/TLS/mDNS, `sync` compression, `backup/restore`/`emu`/`jdwp` | Keep the tool daemonless and lightweight; use `adb tcpip 5555` for wireless TCP |

## Requirements

- Jailbroken iOS 14+ (rootless `iphoneos-arm64` or roothide `iphoneos-arm64e`)
- Stock Procursus `libusb-1.0-0` and `ldid`
- USB-C iPhones support automatic PD Host switching; Lightning iPhones work via Apple's Lightning to USB Camera Adapter

---

## 安装 / Installation

```sh
# Install dependencies from Procursus / Sileo
sudo apt update && sudo apt install libusb-1.0-0 ldid

# Install package (choose arm64 for rootless or arm64e for roothide)
sudo dpkg -i com.starmoor.android-tools_0.1.0_iphoneos-arm64e.deb
```

## 常用命令 / Usage

```sh
# List connected USB devices (auto-swaps USB-C iPhone to Host if needed)
adb devices -l

# Interactive shell or single command
adb shell
adb shell "uname -a; getprop ro.product.model"

# File transfer & APK install (single or split APKs)
adb push app.apk /data/local/tmp/
adb pull /data/local/tmp/log.txt ./
adb install -r app.apk
adb install-multiple -r base.apk split_config.arm64_v8a.apk

# Ergonomic commands & JSON output
adb --json devices
adb screenshot screen.png
adb open https://example.com
adb --json app list -3
adb --json app info com.android.settings
adb app launch com.android.settings
adb app grant com.example.app CAMERA
adb --json ui find --clickable "Settings"
adb ui tap 540 1200 && adb ui key home

# Port forwarding & wireless TCP ADB
adb forward tcp:8080 tcp:8080
adb -s 192.168.1.50:5555 shell id

# Fastboot
fastboot devices
fastboot getvar all
fastboot flash boot boot.img
fastboot reboot
```

## 从源码构建 / Build from Source

Requires an iOS SDK (e.g. Theos `iPhoneOS16.5.sdk`), sibling [iUSBHost](https://github.com/starmoor/iUSBHost) checkout, `ldid`, and `dpkg-deb`:

```sh
git clone https://github.com/starmoor/iUSBHost.git
git clone https://github.com/starmoor/android-tools-ios.git
cd android-tools-ios

# Build binaries + rootless & roothide .deb packages
make deb
```

## 许可证 / License

[MIT](LICENSE)
