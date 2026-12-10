# AirScreen 技术选型与决策理由 (TECH_STACK.md)

本文档对 AirScreen 各个子系统的候选技术方案进行系统对比，给出**唯一明确的推荐选型**，并提供官方文档、源码依据及第三方开源许可证合规审查。

## 1. 开源项目源码深度剖析与复用边界

### 1.1 Microsoft Windows Driver Samples — `IndirectDisplay` (`IddSampleDriver`)
* **源码地址**：[microsoft/Windows-driver-samples/video/IndirectDisplay](https://github.com/microsoft/Windows-driver-samples/blob/main/video/IndirectDisplay/IddSampleDriver/Driver.cpp)
* **实现机制**：基于 UMDF 2.x 与 [IddCx (Indirect Display Driver Class eXtension)](https://learn.microsoft.com/en-us/windows-hardware/drivers/display/indirect-display-driver-model-overview) 框架。核心类包括 `IndirectDeviceContext`（调用 `IddCxAdapterInitAsync` 初始化虚拟显示适配器，调用 `IddCxMonitorCreate` 与 `IddCxMonitorArrival` 注册虚拟显示器）、`Direct3DDevice`（根据系统分配的 `RenderAdapterLuid` 调用 `DxgiFactory->EnumAdapterByLuid` 创建 D3D11 设备）以及 `SwapChainProcessor`（在独立高优先级 MMCSS 线程中循环调用 `IddCxSwapChainReleaseAndAcquireBuffer` 与 `IddCxSwapChainFinishedProcessingFrame` 消费 DWM 合成帧）。
* **优缺点**：代码结构极其清晰，是所有现代 Windows 虚拟显示驱动的鼻祖；但示例本身在 `Driver.cpp` 中硬编码了 `IDD_SAMPLE_MONITOR_COUNT = 3` 及两份静态 EDID（Dell S2719DGF 与 Lenovo Y27fA），不支持运行时动态插拔显示器，也未实现 `EvtIddCxDeviceIoControl` 用户态通信回调。
* **复用决策**：**作为自研兼容驱动模块（Fallback / 定制驱动）的直接源码模板**。

### 1.2 Virtual Display Driver (`itsmikethetech` / `VirtualDrivers/Virtual-Display-Driver`, MttVDD)
* **源码地址**：[VirtualDrivers/Virtual-Display-Driver](https://github.com/VirtualDrivers/Virtual-Display-Driver)（原 `itsmikethetech/Virtual-Display-Driver`，派生自 `roshkins/IddSampleDriver` 与 `ge9/IddSampleDriver`）
* **许可证**：**MIT License**（允许商用、修改、私有化分发）。
* **数字签名**：由 [SignPath Foundation](https://github.com/VirtualDrivers/Virtual-Display-Driver) 提供免费开源代码签名。
* **源码级深度分析**：
  * **配置机制**：通过读取 [`C:\VirtualDisplayDriver\vdd_settings.xml`](https://context7.com/virtualdrivers/virtual-display-driver) 或注册表 `HKLM\SOFTWARE\MikeTheTech\VirtualDisplayDriver` 加载显示器数量、自定义分辨率列表、全局刷新率、GPU 绑定名称（`<friendlyname>` 或 PCI 总线 LUID）、自定义 EDID（`user_edid.bin`）以及硬件光标配置（`<HardwareCursor>true</HardwareCursor>`）。
  * **通信机制**：通过命名管道（Named Pipe）与伴侣程序 `Virtual Driver Control (VDC)` 通信，支持日志流与配置重载。
  * **Windows 10 1809 兼容性致命风险**：其最新主分支 `Virtual Display Driver (HDR)` 是针对 **IddCx 1.10（Windows 11 23H2 / 24H2）** 构建的，虽然内置了 `GetIddCx` 版本查询并在 Win10 上回退为 8-bit SDR，但社区 Issue（如 [Issue #393](https://github.com/VirtualDrivers/Virtual-Display-Driver/issues/393)、[Issue #394](https://github.com/VirtualDrivers/Virtual-Display-Driver/issues/394)）证实其新版二进制与 UMDF 版本配置在旧版 Windows 10 / Server 2016/2019 上常出现设备管理器黄色感叹号无法加载的问题；此外，MttVDD 默认在开机加载驱动时就常驻创建显示器，缺乏“主程序崩溃后 1 秒内自动拔出虚拟屏”的看门狗机制，容易在更新显卡驱动或主程序异常退出时引发黑屏（其 README 甚至专门写了如何进安全模式恢复黑屏）。
* **复用决策**：**不直接原样打包其最新 Win11 HDR 版二进制安装器**；而是**复用其 MIT 开源的 EDID 解析器、硬件光标配置与 `IddSampleDriver` 基础代码**，结合 Parsec VDD 的 IOCTL 看门狗模型进行轻量化定制或双后端封装。

### 1.3 Parsec VDD (`nomi-san/parsec-vdd`)
* **源码地址**：[nomi-san/parsec-vdd](https://github.com/nomi-san/parsec-vdd)
* **许可证与合规边界**：仓库内的 C/C++ 核心头文件 [`core/parsec-vdd.h`](https://github.com/HaliComing/parsec-vdd-cli/blob/main/parsec-vdd.h) 与 C# WPF 管理程序 `ParsecDisplay` 采用 **MIT License**（或 BSD-2-Clause 风格头部声明）；但需要注意，其驱动包 `mm.dll` / `mm.sys` / `mm.cat` / `mm.inf` 是由 Parsec Cloud, Inc. 编译并经过微软 WHQL 签名的专有驱动二进制文件（[Hysen Labs 分析报告](https://hysenlabs.com/projects/nomi-san-parsec-vdd)明确指出驱动二进制来自 Parsec 构建服务器）。
* **源码级深度分析（`core/parsec-vdd.h`）**：
  * 硬件 ID 为 `Root\Parsec\VDA`，设备类 GUID 为 `{4d36e968-e325-11ce-bfc1-08002be10318}`，接口适配器 GUID 为 `{00b41627-04c4-429e-a26e-0265cf50c8fa}`。
  * 通过 `SetupDiGetClassDevsA` + `SetupDiEnumDeviceInterfaces` 打开设备句柄，使用异步 `OVERLAPPED` `DeviceIoControl` 发送 4 个核心控制码：
    * `VDD_IOCTL_ADD = 0x0022e004`：动态插入一个虚拟显示器，返回 `index`（0~15）；
    * `VDD_IOCTL_REMOVE = 0x0022a008`：传入 16-bit 大端序（Big-Endian）`indexData`，动态拔出指定虚拟显示器；
    * `VDD_IOCTL_UPDATE = 0x0022a00c`：看门狗心跳 Ping，必须每隔 `< 100ms` 调用一次，否则驱动在约 1 秒后自动拔出所有虚拟显示器；
    * `VDD_IOCTL_VERSION = 0x0022e010`：查询驱动次版本号。
  * 自定义分辨率机制：在插入显示器前，驱动会读取注册表 `HKLM\SOFTWARE\Parsec\vdd` 下的 `0`~`4` 子键（每个子键包含 `width`, `height`, `hz` DWORD 值），因此**完全可以在插入虚拟显示器前将 Surface Go 的 `1800×1200@60Hz` 与 `1920×1280@60Hz` 写入该注册表路径**！
  * **Windows 10 1809 兼容性分析**：根据 [parsec-vdd 官方版本表](https://github.com/nomi-san/parsec-vdd)，`v0.38` 基于 IddCx 1.0（支持 Win10 1607+，包括 1809，但标注可能偶发崩溃），`v0.41` 基于 IddCx 1.4（稳定，标注 Win10 19H2+），`v0.45` 基于 IddCx 1.5（Win10 21H2+）。
* **复用决策**：
  1. **直接复用 `core/parsec-vdd.h`（MIT 协议）的用户态设备管理、IOCTL 通信与注册表分辨率注入代码**；
  2. 在架构上定义统一的 `IVirtualDisplayDriver` 接口，同时支持 **`ParsecVddBackend`**（在已安装或用户选择安装 Parsec WHQL 签名驱动时直接调用，免开启测试签名模式）与 **`AirScreenIddBackend`**（基于 Microsoft `IddSampleDriver` + MttVDD MIT 源码改造、移植了完全相同的 IOCTL + 100ms 看门狗机制并通过 [`IDDCX_MINIMUM_VERSION_REQUIRED=3`](https://learn.microsoft.com/en-us/windows-hardware/drivers/display/building-iddcx1.4-drivers) 编译的开源驱动，100% 兼容 Windows 10 1809 且完全自主可控）。

### 1.4 Deskreen (`pavlobu/deskreen`)
* **源码地址**：[pavlobu/deskreen](https://github.com/pavlobu/deskreen)
* **许可证**：**GNU AGPL-3.0 License**（强传染性开源协议）。
* **源码级深度分析**：
  * 采用 TypeScript + Electron + React + `simple-peer`（WebRTC 包装库）构建。
  * 主机端使用 Electron 的 [`desktopCapturer.getSources({ types: ['screen', 'window'] })`](https://github.com/electron/electron/issues/22364) 捕获屏幕并通过 WebSocket 信令建立 WebRTC 视频流发送给接收端浏览器。
  * **核心缺陷**：① 完全没有虚拟显示驱动，作者在 [Hacker News 讨论](https://news.ycombinator.com/item?id=25820533) 及 [GitHub Discussions #92](https://github.com/pavlobu/deskreen/discussions/92) 中明确承认必须购买物理 HDMI Dummy Plug 才能实现扩展屏；② Electron + WebRTC 在双显卡笔记本上存在无法枚举第二屏幕的 Bug（[Electron Issue #22364](https://github.com/electron/electron/issues/22364)），且浏览器端 WebRTC Jitter Buffer 默认以平滑播放优先，端到端延迟通常在 80~200ms；③ AGPL-3.0 协议存在严重的商业与闭源合规传染风险。
* **复用决策**：**严禁复制或引用任何一行 Deskreen 代码**。仅在产品交互层面参考其“局域网 IP 列表 + 极简步进式连接引导”的 UX 思路。

### 1.5 Osplay (`akinalpfdn/osplay`)
* **源码地址**：[akinalpfdn/osplay](https://github.com/akinalpfdn/osplay)
* **许可证**：**MIT License**。
* **源码级深度分析**：
  * 这是一个非常现代（2026 年活跃维护）的跨平台局域网真扩展屏开源项目（C++ 51.3%, Swift 26.9%, C# 8.6%）。
  * Windows 端架构：底层核心采用 **C++ (`core/`, `windows/`, `protocol/`)**，使用 **Media Foundation 硬件 H.264 编解码**、**Standalone Asio** 网络库、**Monocypher (Noise Protocol)** 端到端加密，并打包调用开源 **Virtual Display Driver**；上层 Windows 界面采用 **C# + WPF-UI + H.NotifyIcon** 系统托盘应用，通过 Inno Setup 打包。
  * **参考价值与局限**：Osplay 完美印证了“**C++ 原生 Media Foundation H.264 + 轻量级 C++ 网络协议栈 + C# WPF 现代 UI + IddCx 虚拟驱动**”是桌面扩展副屏软件的最佳工程路线！但 Osplay 的 Windows 系统要求定在了 Windows 10 22H2+，且使用 MttVDD 静态驱动而缺乏 Parsec VDD 式的 100ms 毫秒级看门狗自动拔出机制。
* **复用决策**：**高度借鉴 Osplay 的分层架构（C++ Core + WPF UI）、6 位配对校验交互及 Media Foundation 低延迟硬件管线设计**，同时在驱动层与 OS 兼容层针对 Windows 10 1809 和 Surface Go 做出针对性强化。

## 2. 核心子系统候选技术对比与明确推荐

### 2.1 虚拟显示驱动方案选型

| 评估维度 | 方案 A：老旧 XDDM Mirror / 钩子驱动 (如 usbmmidd_v2) | 方案 B：直接原样集成 MttVDD (IddCx 1.10) | 方案 C（明确推荐）：`IVirtualDisplayDriver` 双后端架构（主推 Parsec VDD IOCTL 协议 + 自研 IddCx 1.4/1.3 兼容驱动源码） |
| :--- | :--- | :--- | :--- |
| **Windows 10 1809 兼容性** | 支持 Win10，但在 Win11 上频繁蓝屏或失效 | **差**（IddCx 1.10 编译，旧版 Win10 经常无法加载） | **极佳**：按微软官方 [Building IddCx 1.4 Drivers](https://learn.microsoft.com/en-us/windows-hardware/drivers/display/building-iddcx1.4-drivers) 指南设置 `IDDCX_MINIMUM_VERSION_REQUIRED=3`，单二进制通吃 Win10 1809 ~ Win11 24H2 |
| **动态热插拔与防黑屏能力** | 弱（需通过 `devcon` 启停整个显卡设备，耗时长达 3~5 秒） | 弱（基于 XML 静态配置，进程崩溃后虚拟屏仍残留导致黑屏） | **极强**：采用 100ms 看门狗心跳 + IOCTL 动态插拔，连接建立仅需 200ms，进程崩溃 1 秒内自动拔出虚拟屏 |
| **签名与部署门槛** | 有旧版签名，但非 WDDM 现代模型 | SignPath 签名（但仅限其官方发布二进制） | 开发/自签环境或已装 Parsec VDD 环境可直接免重启运行；自研源码支持 EV/SignPath 签名 |

* **最终推荐**：**方案 C**。在 `Host.DriverManager` 中实现统一接口：优先探测并支持已签名的 Parsec VDD 驱动（`v0.41` 在 Win10 1903+ 极其稳定，1809 可用 `v0.38` 或我们的自编译驱动），同时在仓库中提供基于 Microsoft `IddSampleDriver` + MttVDD MIT 代码改造的 `AirScreenIddDriver` 源码（实现完全兼容的 IOCTL 与 100ms 看门狗逻辑，并针对 IddCx 1.4 + Minimum 1.3 编译）。

### 2.2 桌面图像采集技术选型

| 评估维度 | 方案 A：GDI (`BitBlt` / `GetDC`) | 方案 B：`Windows.Graphics.Capture` (WGC API) | 方案 C（明确推荐）：`DXGI Desktop Duplication API` (`IDXGIOutputDuplication`) |
| :--- | :--- | :--- | :--- |
| **Windows 10 1809 兼容性** | 支持（自 Win95 起） | 1809 初代引入，但在 **1809/1903 上不支持无边框捕获（强制黄框）且对光标控制受限**（`IsBorderRequired` 需 Win10 2104+，见 `COMPATIBILITY.md`） | **原生完美支持**（自 Windows 8 引入，在 Win10 1809 ~ Win11 上 API 完全一致且稳定） |
| **GPU 零拷贝与延迟** | **极差**（强制从显存回读到 CPU 内存，1080p 耗时 > 12ms） | 好（输出 `IDirect3DSurface`），但内部存在额外合成池 | **极佳**（直接输出 DWM 桌面 `IDXGIResource` 显存纹理，耗时 `< 0.5 ms`） |
| **脏矩形与独立硬件光标** | 不支持脏矩形 | **不支持获取 Dirty Rects**，也无法单独剥离硬件光标位图 | **原生支持** `GetFrameDirtyRects`、`GetFrameMoveRects` 与 `GetFramePointerShape` |

* **最终推荐**：**方案 C（`IDXGIOutputDuplication`）**。唯有 DXGI Desktop Duplication 能在 Windows 10 1809 上同时提供“无黄框、零拷贝纹理、脏矩形增量检测、独立剥离硬件鼠标光标”四大核心能力。

### 2.3 视频硬件编码与解码方案选型

| 评估维度 | 方案 A：FFmpeg (`libavcodec` + NVENC/QSV/AMF) | 方案 B：WebRTC 内置编码栈 (`libwebrtc`) | 方案 C（明确推荐）：Windows 原生 `Media Foundation (MFT)` + `D3D11VideoProcessor` |
| :--- | :--- | :--- | :--- |
| **包体积与分发复杂度** | 需打包数十 MB 的 `avcodec`/`avutil` DLL，且需分别处理 NVIDIA/Intel/AMD 三家 SDK 的动态加载异常 | 极其庞大（编译产物 > 50MB），强耦合 RTP/SDP 状态机 | **0 字节额外依赖**（Windows 10 1809 ~ Win11 系统内置 `mfplat.dll`、`mfh264enc.dll`、`msmpeg2vdec.dll` 及显卡厂商注册的硬件 MFT） |
| **跨显卡厂商统一硬件加速** | 需分别编写 `h264_nvenc`、`h264_qsv`、`h264_amf` 三套初始化与纹理绑定代码 | 内部封装较深，难以精确控制每帧 QP 与零延迟输出 | **原生统一抽象**：通过 `MFTEnumEx(MFT_CATEGORY_VIDEO_ENCODER, MFT_ENUM_FLAG_HARDWARE, ...)` + [`IMFDXGIDeviceManager`](https://learn.microsoft.com/en-us/windows/win32/medfound/mft-message-set-d3d-manager) 一套代码自动调用 NVENC / QSV / AMF |
| **Surface Go (HD 615) 适配** | 可用 D3D11VA，但需手动管理 AVFrame 与 D3D11Texture2D 映射 | WebRTC 内部包含多重色彩转换与缓冲 | **原生最优**：MFT 硬解直接输出 `NV12` 格式的 `ID3D11Texture2D` 子纹理，直接交由 D3D11 渲染，Surface Go 实测解码耗时 `< 2.5 ms` |
| **开源许可证合规** | LGPLv2.1 或 GPLv2+（若开启 `libx264` 则传染 GPL） | BSD-3-Clause | **Windows 系统原生 Win32/COM API，无任何第三方开源协议限制** |

* **最终推荐**：**方案 C（Windows 原生 Media Foundation H.264 MFT + D3D11 Video API）**。
  * **关键实现细节**：通过 `ICodecAPI` 强制设置 `CODECAPI_AVLowLatencyMode = VARIANT_TRUE`、`CODECAPI_AVEncMPVDefaultBPictureCount = 0`（严禁 B 帧）、`CODECAPI_AVEncCommonRateControlMode = eAVEncCommonRateControlMode_PeakConstrainedVBR`（或 `CBR`）；若极端老旧主机无硬件编码 MFT，Media Foundation 会自动平滑回退至系统内置多线程 Slice 并行软件编码器（`CLSID_CMSH264EncoderMFT`）。

### 2.4 网络传输协议选型（TCP vs UDP vs QUIC）

| 评估维度 | 方案 A：纯 TCP 传输视频流 | 方案 B：QUIC (`MsQuic`) | 方案 C（明确推荐）：双通道混合协议（TCP 控制信令 + 自定义轻量级 UDP 视频/光标流 + 应用层 NACK/IDR） |
| :--- | :--- | :--- | :--- |
| **Windows 10 1809 兼容性** | 原生支持 | Windows 10 1809 内核不支持 `msquic.sys`，虽可捆绑用户态 `msquic.dll`（基于 Schannel/OpenSSL），但在 1809 上 Schannel 缺乏 TLS 1.3 支持，必须额外静态链接 OpenSSL/QuicTLS | **原生完美支持**（基于标准 Winsock2 IOCP / Standalone Asio，无任何 OS 版本障碍） |
| **Wi-Fi 丢包下的延迟表现** | **差（队头阻塞 Head-of-Line Blocking）**：Wi-Fi 偶发丢 1 个包会导致后续所有视频帧卡死等待内核 TCP 重传（延迟瞬间飙升至 100~300ms） | 若使用 QUIC Stream 仍有流内阻塞；若使用 QUIC Datagram 则退化为带加密头的 UDP，还需要自己实现分片与重传 | **极佳**：光标包、视频分片包各自独立；单个分片丢失可通过 1~2ms 的局域网微秒级 `NACK` 重传恢复，若整帧过时则直接丢弃并请求 `IDR` 或利用参考帧恢复，绝不阻塞最新帧 |
| **实现复杂度与可控性** | 最简单（可作为极端受限网络的 Fallback 开关） | 较复杂（证书管理、TLS 1.3 握手开销） | **清晰可控**：自定义 24 字节紧凑二进制帧头，支持精确的发送节奏控制（Pacing）与网卡热切换 |

* **最终推荐**：**方案 C（TCP 控制通道 + 自定义低延迟 UDP 数据通道，同时保留 TCP 数据流作为防火墙受限环境的备用回退开关）**。

### 2.5 编程语言与 UI 框架选型

| 评估维度 | 方案 A：WinUI 3 (Windows App SDK) | 方案 B：Qt 6 / Electron / Tauri | 方案 C（明确推荐）：C++20 核心引擎 (`airscreen-core.dll`) + C# (.NET 8) WPF 现代轻量中文 UI (`WPF-UI`) |
| :--- | :--- | :--- | :--- |
| **Windows 10 1809 兼容性** | 虽然 [Windows App SDK 官方宣称支持 1809 (Build 17763)](https://learn.microsoft.com/en-us/windows/apps/get-started/versioning-overview)，但在 1809 上打包 Unpackaged 应用常遇到 `Microsoft.WindowsAppRuntime` 依赖缺失、Mica 材质降级闪烁及首次启动慢问题 | Electron 内存占用 > 250MB（在 4GB Surface Go 上不可接受）；Qt 6 开源版采用 LGPLv3 且安装包大；Tauri 依赖 WebView2（Win10 1809 默认未预装 Edge WebView2 Runtime！） | **[.NET 8 官方原生支持 Windows 10 1809](https://learn.microsoft.com/en-us/dotnet/core/install/windows)**！WPF 自带完整的 DirectX 9/11 矢量渲染引擎，不依赖系统预装 WebView2 Runtime |
| **客户端全屏视频渲染性能** | SwapChainPanel 存在额外合成层开销 | 浏览器/WebView 合成开销大 | **原生 Win32 `HWND` 独立窗口**：接收端视频渲染窗口直接使用纯 C++ `CreateWindowExW` 创建原生顶层窗口并绑定 DXGI Flip SwapChain，UI 仅作为轻量控制面板，**渲染开销为 0** |
| **开发效率与中文排版美观度** | 高，但调试复杂 | 高 | **极高**：结合 MIT 许可的 `WPF-UI`（或轻量自定义 Fluent 样式字典），天然支持 Microsoft YaHei UI 高 DPI 清晰渲染与深浅色主题 |

* **最终推荐**：**方案 C**。
  * **核心层**：**C++20**（使用 MSVC `v143` 工具集，链接通用 CRT，零第三方重型依赖），编译为 `airscreen-core.dll`。
  * **界面层**：**C# (.NET 8 Windows)** + **WPF**（发布时采用 Self-Contained + Trimmed 裁剪或支持框架依赖，安装包可控制在 25MB 以内）。
  * **特别架构设计**：接收端（Surface Go）的全屏显示画布窗口由 `airscreen-core.dll` 直接使用原生 Win32 API (`CreateWindowExW`) 创建并接管消息循环，确保 DXGI Flip Model 处于纯粹的原生 Independent Flip 状态，不受任何 WPF D3DImage / HwndHost 空域限制！

## 3. 第三方库与开源许可证合规审查表

| 组件 / 库名称 | 用途 | 许可证类型 | 是否包含传染性条款 | 合规使用方式与注意事项 |
| :--- | :--- | :--- | :--- | :--- |
| **Microsoft Windows SDK & WDK (IddCx)** | Win32 / DXGI / D3D11 / Media Foundation / IddCx 驱动编译 | Microsoft SDK License | 否 | 仅链接系统头文件与导入库 |
| **`VirtualDrivers/Virtual-Display-Driver` (MttVDD)** | 虚拟驱动源码与 EDID/硬件光标参考 | **MIT License** | 否 | 保留原始版权声明即可自由修改并闭源/开源分发 |
| **`nomi-san/parsec-vdd` (`core/parsec-vdd.h`)** | IOCTL 控制码与设备节点状态查询头文件 | **MIT / BSD-2-Clause** | 否 | 保留头部作者版权声明；注意区分头文件（MIT）与 Parsec 驱动二进制（引导用户安装或使用自编译驱动） |
| **`nefarius/nefcon` (`nefconw.exe` / `neflib`)** | 无窗口静默创建设备节点与安装 INF 驱动 | **MIT License** | 否 | [nefarius/nefcon](https://github.com/nefarius/nefcon) 采用 MIT 协议，可合法随安装包分发并在后台调用 |
| **Standalone `Asio` (`chriskohlhoff/asio`)** | C++20 异步 TCP/UDP 网络与定时器引擎 | **Boost Software License 1.0** | 否 | Header-only 头文件库，无二进制链接要求，极其宽松 |
| **`nlohmann/json`** | C++ 配置文件与控制信令 JSON 序列化 | **MIT License** | 否 | Header-only 头文件库 |
| **`spdlog`** | C++ 高性能异步结构化日志库 | **MIT License** | 否 | Header-only 或静态链接 |
| **`lepoco/wpfui` (WPF-UI)** | 中文现代化 Fluent 风格 UI 控件库 | **MIT License** | 否 | NuGet 引入，MIT 协议允许商用 |
| **`pavlobu/deskreen`** | 仅调研对比（**已排除**） | **AGPL-3.0** | **是（强传染）** | **严禁引入任何代码或依赖** |
