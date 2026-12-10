# AirScreen

[![License: MIT](https://img.shields.io/badge/License-MIT-blue.svg)](LICENSE)
[![Platform](https://img.shields.io/badge/Platform-Windows%2010%201607%2B%20%7C%20Windows%2011%20x64-0078D4.svg)](docs/COMPATIBILITY.md)
[![Version](https://img.shields.io/badge/Version-1.6.3-34C759.svg)](#)

**AirScreen** 是一款面向任意 Windows 设备的**超低延迟无线 / 有线扩展副屏、屏幕镜像与跨屏键鼠协同工具**，基于 **C++20 原生硬件流水线（DXGI + D3D11 + Media Foundation H.264 + Custom UDP/TCP）** 与 **.NET 8 WPF（Apple 浅/深色双主题 UI）** 构建。

无需硬件 HDMI 显卡欺骗器，即可将局域网内的另一台 Windows 笔记本、台式机或二合一平板（如 Surface 系列）变为独立扩展副屏，或在零驱动模式下直接镜像屏幕、跨屏共享鼠标与键盘（支持 Windows ↔ Windows 正式版，以及实验性 PC ↔ Android 手机 UHID 免 Root 穿越）。

---

## 核心特性

### 1. 三种协同模式
- **拓展屏幕（Extended Display）**：在主机端创建操作系统级虚拟显示器（兼容 Parsec VDD 与自研 `IddCx` 驱动后端），支持 `左 / 右 / 上 / 下` 四向拓扑排列、自动匹配接收端原生分辨率与缩放比例，以及 `8–45 Mbps` 实时热切换。
- **复制屏幕（Mirror / 零驱动直采）**：无需安装虚拟显示驱动，开箱直接通过 `IDXGIOutputDuplication` 镜像主屏画面至接收端，适合兼容老版本 Windows（1507+）与演示场景。
- **鼠标共享（Mouse without Borders 模式）**：
  - **Windows ↔ Windows（正式稳定版）**：鼠标滑出指定屏幕边缘即可接管另一台 Windows 的光标与键盘输入，支持双向剪贴板同步（`Ctrl+C / Ctrl+V`）、灵敏度与边缘阻力调节、`Ctrl+Alt+M` 一键召回主屏幕。
  - **PC ↔ Android 手机（实验性）**：通过免 Root ADB + Android UHID 内核虚拟设备实现鼠标穿越与文字输入。

### 2. 全链路 GPU 硬件加速与超低延迟
- **零拷贝采集与前处理**：主机端采用 `DXGI Desktop Duplication`（配合 `VideoProcessorBlt` 完成同 GPU / 跨 GPU 色彩转换与缩放），并支持 165Hz → 60Hz QPC 节拍控制与空闲零唤醒等待。
- **Media Foundation H.264 硬件编解码**：启用 `CODECAPI_AVLowLatencyMode`（Zero-B-Frame + SPS `max_num_reorder_frames=0` 改写），兼容 Intel QuickSync / NVIDIA NVENC / AMD VCE / 软件回退。
- **DXGI Flip Model 直通渲染**：接收端采用 `DXGI_SWAP_EFFECT_FLIP_DISCARD` 与 waitable swapchain，降低 DWM 合成排队延迟。
- **可靠低延迟网络协议**：UDP 47890 自动发现 + TCP 控制信道 + UDP 分片视频流与 RTT 感知 NACK/PLI 快速恢复 + 100ms 虚拟屏心跳看门狗（防主机异常退出遗留幽灵副屏）。

### 3. 现代化桌面体验（v1.6.3）
- **双端一体化界面**：内置首次使用三页动态导览（`OnboardingWindow`）、主机/接收端一键角色切换、Surface 设备自动识别为接收端、顶部迷你胶囊/展开态悬浮控制中心（`FloatingToolbar`，支持找回鼠标、一键将活动窗口移至副屏、一键归拢窗口）。
- **浅色 / 深色双外观**：统一 Apple 风格控件与动效，支持实时切换外观。
- **双机开机自启与无感对接**：主/副屏电脑均可选装并配置开机自启（自动等待对方上线并在 90 秒窗口内自动发起拓展副屏、键鼠共享或复制屏幕）。

---

## 系统架构

```text
+-----------------------------------------------------------------------+
|                       AirScreen.exe (.NET 8 WPF)                      |
|   主机端控制台 · 副屏接收端 · 悬浮控制中心 · 首次导览 · 开机自启守护     |
+-----------------------------------+-----------------------------------+
                                    | P/Invoke (airscreen_core_capi.h)
+-----------------------------------v-----------------------------------+
|                   airscreen-core.dll (C++20 Engine)                   |
|  - 虚拟驱动与拓扑: Parsec VDD / AirScreenIddCx / DisplayConfig          |
|  - 媒体流水线: DXGI Capture -> D3D11 VideoProcessor -> MF H.264 MFT    |
|  - 网络传输: LAN UDP Broadcast + TCP Control + UDP Video/Input + NACK |
|  - 跨屏键鼠: Low-Level Mouse/Keyboard Hook + 4-Edge Normalization      |
+-----------------------------------+-----------------------------------+
                                    | LAN (Wi-Fi / Ethernet / USB RNDIS)
+-----------------------------------v-----------------------------------+
|                  AirScreen Receiver (Windows / Android)               |
|  - Windows: MF H.264 Hardware Decode -> DXGI Flip SwapChain / Input   |
|  - Android (实验性): AndroidAirScreenKmServer.java (UHID via ADB)      |
+-----------------------------------------------------------------------+
```

---

## 环境要求

| 组件 | 最低要求 | 说明 |
| :--- | :--- | :--- |
| **操作系统** | Windows 10 1607 (Build 14393) x64 | 推荐 Win10 1809+ 或 Windows 11；Win10 1507+ 支持复制屏幕与键鼠共享 |
| **原生构建工具** | CMake 3.20+、MSVC (VS 2022 / Build Tools)、Windows SDK | C++20 编译 `airscreen-core.dll` 与测试套件 |
| **UI 构建工具** | .NET 8 SDK (`net8.0-windows`) | 编译 WPF 桌面端 `AirScreen.exe` |
| **安装包（可选）** | Inno Setup 6 | 使用 [installer/airscreen_setup.iss](installer/airscreen_setup.iss) 打包安装程序 |

---

## 从源码构建

### 1. 构建 C++ 原生核心引擎并运行单元测试

```powershell
# 使用 Ninja 或 Visual Studio 生成器构建 C++20 核心库与单测
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --config Release --parallel

# 运行可移植单元测试（22 项协议/汇编器/SPS/边界映射与兼容性测试）
.\build\Release\test-core-portable.exe
```

### 2. 构建并发布 .NET 8 WPF 桌面端

```powershell
# 注：仓库不包含大体积二进制图标副本，首次构建会自动调用 scripts/generate_assets.ps1 生成默认图标
dotnet publish ui\AirScreen.App\AirScreen.App.csproj -c Release -r win-x64 --no-self-contained -o dist\AirScreen

# 将原生核心 DLL 拷贝到发布目录
Copy-Item build\Release\airscreen-core.dll dist\AirScreen\airscreen-core.dll -Force
```

也可直接运行自动化脚本：

```powershell
powershell -ExecutionPolicy Bypass -File scripts\build_all.ps1
```

### 3. 第三方运行期依赖说明（拓展副屏驱动 & Android 工具）

本开源仓库**仅包含纯源代码与脚本，未附带第三方闭源或预编译二进制文件**。如在本地打包完整分发版本，需按需补充以下运行期文件到发布目录：
- **虚拟显示驱动（拓展屏幕必需）**：
  - 将开源虚拟驱动工具 `nefconw.exe` 放至发布根目录，并将已签名的 Parsec VDD 驱动包（`mm.inf`、`mm.cat`、`mm.dll`）放入 `dist\AirScreen\driver\`，运行软件内「安装驱动」或 [scripts/install_driver.ps1](scripts/install_driver.ps1)。
  - 复制屏幕与键鼠共享模式无需虚拟驱动，可直接运行。
- **Android UHID 服务端（仅 PC ↔ 手机实验性功能需要）**：
  - 将 [android/AndroidAirScreenKmServer.java](android/AndroidAirScreenKmServer.java) 编译为 DEX (`android_km_server.dex`) 放入 `dist\AirScreen\android\`，并将 Android Platform Tools (`adb.exe`、`AdbWinApi.dll`、`AdbWinUsbApi.dll`) 放入 `dist\AirScreen\tools\`。

---

## 仓库目录导航

```text
├── android/                  # Android UHID 跨屏键鼠服务端源码 (Java)
├── docs/                     # 工程架构、协议、视频管线、驱动与兼容性文档
├── include/                  # C++ 核心头文件与 C ABI 接口定义
├── installer/                # Inno Setup 6 安装包脚本
├── scripts/                  # 构建、驱动安装与默认图标生成脚本
├── src/
│   ├── core/                 # Host / Client 会话状态机与 C API 导出
│   ├── driver/               # Parsec VDD / IddCx 驱动后端与显示拓扑控制
│   ├── input/                # 跨屏鼠标/键盘引擎 (Mouse without Borders)
│   ├── media/                # DXGI 采集、D3D11 前处理、MF 硬件编解码与渲染
│   └── network/              # LAN 自动发现、UDP/TCP 传输与帧重组器
├── tests/                    # 核心单测与 GPU 媒体质量回环测试
├── ui/AirScreen.App/         # .NET 8 WPF 桌面应用源码
├── CMakeLists.txt            # C++20 CMake 构建配置
└── LICENSE                   # MIT 开源协议
```

---

## 工程文档索引

- [系统总体架构设计](docs/SYSTEM_ARCHITECTURE.md)
- [产品需求规格说明书](docs/PROJECT_SPEC.md)
- [技术选型与开源合规分析](docs/TECH_STACK.md)
- [端到端视频采集与低延迟管线](docs/VIDEO_PIPELINE.md)
- [网络传输协议与局域网发现](docs/NETWORK_PROTOCOL.md)
- [虚拟显示驱动架构设计](docs/DRIVER_DESIGN.md)
- [Windows 兼容性矩阵](docs/COMPATIBILITY.md)
- [模块 API 接口契约](docs/API_CONTRACTS.md)
- [测试方案与验收清单](docs/TEST_PLAN.md)
- [分阶段路线图](docs/ROADMAP.md)

---

## 开源协议

本项目基于 [MIT License](LICENSE) 开源。
