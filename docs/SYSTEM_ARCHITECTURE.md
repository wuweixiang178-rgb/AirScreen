# AirScreen 系统总体架构设计 (SYSTEM_ARCHITECTURE.md)

## 1. 架构设计原则

1. **关注点分离与进程隔离（Process Isolation）**：
   * 虚拟显示驱动运行在 Windows UMDF 宿主进程（`WUDFHost.exe`）中；
   * 驱动安装、设备节点管理与看门狗保活运行在具备可靠生命周期的宿主守护模块中；
   * 极低延迟的视频采集、GPU 编解码与网络收发全部下沉至纯 **C++20 原生动态库 (`airscreen-core.dll`)**，彻底规避托管语言 GC（垃圾回收）停顿引起的微卡顿（Micro-stuttering）；
   * 中文图形界面（UI）仅负责配置下发、设备列表展示与遥测数据可视化，通过干净的 C ABI 接口与核心引擎通信。
2. **GPU 显存驻留与零拷贝优先（VRAM Residency & Zero-Copy First）**：
   * 在单 GPU（或虚拟显示器与采集器绑定同一物理 GPU）场景下，桌面帧从 `IDXGIOutputDuplication` 获取后，以 `ID3D11Texture2D` 形式全程驻留在 GPU 显存（VRAM）中，经 `ID3D11VideoProcessor` 转换为 `NV12` 纹理后直接送入绑定了 `IMFDXGIDeviceManager` 的硬件 H.264 MFT 编码器，**实现 0 次 CPU 内存复制**。
3. **控制面与数据面物理解耦（Control Plane vs Data Plane Separation）**：
   * 控制面（握手、鉴权、分辨率协商、心跳、显示配置变更）采用可靠的 **TCP 长连接**；
   * 数据面（H.264 视频帧分片、高频硬件光标状态、NACK 重传请求与 IDR 关键帧请求）采用无队头阻塞（No Head-of-Line Blocking）的 **自定义轻量级 UDP 协议**。
4. **故障安全（Fail-Safe by Default）**：
   * 任何软件崩溃、断电、网络彻底中断或驱动更新，绝不能让用户电脑陷入“主屏黑屏”或“窗口卡在看不见的虚拟副屏上无法拖回”的死锁状态。

## 2. 系统分层与模块拓扑

### 2.1 主机端（Host）七大子模块
1. **`AirScreen.Driver`（虚拟显示驱动层）**：
   * 基于 [Microsoft IddCx](https://learn.microsoft.com/en-us/windows-hardware/drivers/display/indirect-display-driver-model-overview) 框架（UMDF 2.x 用户态驱动）。
   * 负责向 Windows 内核 Dxgkrnl 报告虚拟显示适配器与虚拟显示器热插拔（Arrival/Departure）、提供包含 Surface Go 3:2 分辨率的 EDID 与模式表、接收 DWM 合成的桌面 SwapChain 并立即释放缓冲以确保 DWM 帧率不掉速。
2. **`Host.DriverManager`（驱动管理与拓扑控制器）**：
   * 封装驱动安装/卸载（基于 [nefconw](https://github.com/nefarius/nefcon) / SetupAPI）、驱动状态探测、虚拟显示器增删（IOCTL / Named Pipe）、**100ms 硬件看门狗心跳线程**，以及 Win32 DisplayConfig API（[`QueryDisplayConfig`](https://learn.microsoft.com/en-us/windows/win32/api/winuser/nf-winuser-querydisplayconfig) / [`SetDisplayConfig`](https://learn.microsoft.com/en-us/windows/win32/api/winuser/nf-winuser-setdisplayconfig) / `ChangeDisplaySettingsExW`）分辨率与多屏排列控制。
3. **`Host.CaptureEngine`（DXGI 桌面与硬件光标采集器）**：
   * 定位虚拟显示器对应的 `IDXGIAdapter1` 与 `IDXGIOutput1`，通过 [`IDXGIOutputDuplication`](https://learn.microsoft.com/en-us/windows/win32/direct3ddxgi/desktop-dup-api) 采集桌面纹理、脏矩形（Dirty Rects）、移动矩形（Move Rects）及独立硬件光标（`GetFramePointerShape`）。
   * 包含**跨 GPU 适配器桥接器（Cross-Adapter Bridge）**：当双显卡笔记本中虚拟驱动挂载在核显而编码器在独显（或反之）时，自动通过共享纹理（`D3D11_RESOURCE_MISC_SHARED_NTHANDLE`）或双缓冲 Staging 纹理完成高速跨卡同步。
4. **`Host.VideoEncoder`（GPU 硬件视频编码器）**：
   * 基于 Direct3D 11 Video API（[`ID3D11VideoContext::VideoProcessorBlt`](https://learn.microsoft.com/en-us/windows/win32/api/d3d11/nf-d3d11-id3d11videocontext-videoprocessorblt) 完成硬件 BGRA→NV12 转换）与 [Media Foundation H.264 硬件编码 MFT](https://learn.microsoft.com/en-us/windows/win32/medfound/h-264-video-encoder)（支持 Intel QSV、NVIDIA NVENC、AMD AMF 及软件回退）。
   * 支持动态码率调整（Dynamic Bitrate）、强制 IDR 帧插入（`CODECAPI_AVEncVideoForceKeyFrame`）与静态画面零编码跳过（Zero-Change Frame Skip）。
5. **`Common.NetworkEngine`（统一网络传输与设备发现引擎）**：
   * 主机与接收端共用的网络底座（基于 C++ Standalone Asio + Winsock2 `WSAPoll`/IOCP）。
   * 包含局域网发现服务（UDP Broadcast + mDNS）、多网卡接口监控与智能路由（有线 Ethernet / USB4 P2P 优先于 Wi-Fi）、TCP 控制信道、UDP 分片发送器与 NACK 发送/接收环形缓冲队列（Ring Buffer）。
6. **`Host.SessionController`（主机端会话状态机）**：
   * 串联驱动管理、采集、编码与网络引擎的中心协调器，管理 `Idle -> Discovering -> Handshaking -> Extending -> Reconnecting -> Stopping` 全生命周期。
7. **`AirScreen.UI`（中文交互界面与配置中心）**：
   * 基于 .NET 8 + WPF（采用 Fluent 现代深浅主题定制，完全兼容 Windows 10 1809 且无需外部庞大运行时依赖），提供主机/接收端一体化或分体式中文界面、系统托盘常驻与 JSON 本地配置持久化。

### 2.2 接收端（Client - Surface Go）五大子模块
1. **`Common.NetworkEngine`（接收端网络与抖动组装器）**：
   * 广播本机接收端能力信息（设备名、原生分辨率 `1800×1200`、DPI、硬解能力）；
   * 接收 UDP 视频分片并执行**零帧排队组装（Zero-Frame-Delay Depacketizer）**：一旦收齐某个 Access Unit 的所有分片，立即唤醒解码线程；若检测到分片丢失，立即通过 UDP 发送 `NACK` 请求重传，若超时未恢复则发送 `PLI/IDR` 请求关键帧。
2. **`Client.VideoDecoder`（GPU 硬件视频解码器）**：
   * 基于 [Media Foundation H.264 Video Decoder MFT](https://learn.microsoft.com/en-us/windows/win32/medfound/h-264-video-decoder) + [`IMFDXGIDeviceManager`](https://learn.microsoft.com/en-us/windows/win32/medfound/mft-message-set-d3d-manager)，开启 `CODECAPI_AVLowLatencyMode = VARIANT_TRUE`，确保输入一帧 H.264 NALU 立即输出一帧 `NV12` 格式的 `ID3D11Texture2D`（消除了标准 H.264 解码器默认的 4~16 帧 DPB 重排序缓冲延迟）。
3. **`Client.VideoRenderer`（超低延迟 D3D11 Flip 渲染器）**：
   * 创建绑定到接收端全屏窗口 `HWND` 的 DXGI 1.3+ Flip Model 交换链（`DXGI_SWAP_EFFECT_FLIP_DISCARD` + [`DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT`](https://learn.microsoft.com/en-us/windows/win32/direct3ddxgi/for-best-performance--use-dxgi-flip-model)），设置最大帧延迟 `SetMaximumFrameLatency(1)`。
   * 使用 D3D11 VideoProcessor 或轻量级 Pixel Shader 将 `NV12` 纹理渲染至后备缓冲，并支持当满足条件时触发 DWM **Independent Flip（独立翻转）** 或 **DirectFlip**，绕过 DWM 额外合成拷贝。
4. **`Client.CursorOverlay`（独立硬件光标渲染器）**：
   * 接收来自独立 UDP 通道的高频光标位置（可达 120~250Hz）与光标位图形状，通过 DirectComposition 独立视觉层（Visual）或窗口原生光标指针渲染，使鼠标移动完全不受视频编码帧率（如静态画面降频至 10fps）的影响。
5. **`Client.SessionController & UI`（接收端窗口与中文控制栏）**：
   * 管理无边框全屏切换、屏幕防息屏（`SetThreadExecutionState(ES_DISPLAY_REQUIRED | ES_CONTINUOUS)`）、顶部悬浮控制条（断开、画质切换、全屏/窗口切换、性能监控开关）。

## 3. 模块间通信机制

| 通信边界 | 通信机制 | 传输内容 | 选型理由与性能特征 |
| :--- | :--- | :--- | :--- |
| **UI 进程 (`AirScreen.App.exe`) ↔ 核心引擎 (`airscreen-core.dll`)** | **进程内 C ABI 调用 + 异步函数指针回调** | 启动/停止指令、显示器配置参数、发现设备列表、每秒 2 次的遥测结构体 `AirScreenStats` | 同一进程内直接调用，无序列化开销；C ABI 保证 C++ 与 C# P/Invoke 边界清晰，且各模块可被独立 C++ 测试程序直接驱动。 |
| **核心引擎 (`Host.DriverManager`) ↔ 虚拟显示驱动 (`WUDFHost.exe`)** | **`DeviceIoControl` (IOCTL) / Named Pipe + Win32 Display API** | 插入虚拟屏 (`VDD_IOCTL_ADD`)、移除虚拟屏 (`VDD_IOCTL_REMOVE`)、100ms 保活心跳 (`VDD_IOCTL_UPDATE`)、EDID/模式配置 | IOCTL 是 Windows 用户态与 UMDF 驱动通信的标准最快路径，单次调用耗时 `< 50 μs`；分辨率切换通过标准 Win32 `SetDisplayConfig` 完成。 |
| **虚拟显示驱动 ↔ Windows DWM ↔ `Host.CaptureEngine`** | **Dxgkrnl 内核交换链 + `IDXGIOutputDuplication`** | 虚拟显示器的 GPU 桌面纹理 (`ID3D11Texture2D`)、脏矩形、硬件光标状态 | DWM 直接将虚拟屏桌面渲染至 GPU 纹理，采集引擎通过 `AcquireNextFrame` 直接获得同一 GPU 显存中的纹理引用，无需跨进程 IPC 拷贝像素。 |
| **`Host.CaptureEngine` → `Host.VideoEncoder`** | **进程内有界无锁队列（Bounded SPSC Queue, 容量=2）传递 `ComPtr<ID3D11Texture2D>`** | 包含 `NV12` 图像的 GPU 纹理指针与采集高精度时间戳 (`QueryPerformanceCounter`) | 队列仅传递 8 字节 COM 接口指针与元数据，像素数据始终留在 GPU VRAM；队列容量严格限制为 2（最新帧覆盖旧帧），杜绝排队延迟。 |
| **Host 网络引擎 ↔ Client 网络引擎** | **TCP 套接字 (控制) + UDP 套接字 (视频 & 光标)** | Protobuf/紧凑二进制控制报文、RTP-like 视频分片报文、光标坐标报文、NACK/IDR 反馈 | TCP 保证信令可靠；UDP 消除队头阻塞，配合应用层 NACK 与按需 IDR 实现毫秒级丢包恢复。 |

## 4. 视频数据端到端流动与零拷贝优化

以下为单帧 `1800×1200` 画面从主机产生到 Surface Go 屏幕点亮的完整生命周期与内存驻留轨迹：

```
[主机端 GPU VRAM]                                    [主机端 CPU RAM]
1. DWM 渲染扩展桌面至虚拟屏 SwapChain (BGRA32, ~8.6MB)
       |
       | IDXGIOutputDuplication::AcquireNextFrame() (0 拷贝, 获取 GPU 纹理引用)
       v
2. ID3D11VideoContext::VideoProcessorBlt()
   在 GPU 内部将 BGRA32 转换为 NV12 纹理 (~3.2MB)
       |
       | IMFDXGIDeviceManager (MFCreateDXGISurfaceBuffer, 0 拷贝传入 MFT)
       v
3. Media Foundation H.264 硬件编码器 (NVENC/QSV/AMF)
   在 GPU 专用编码单元 (ASIC) 内压缩为 H.264 码流
       |
       +--- 仅输出压缩后的 H.264 NALU 字节流 (约 15~40 KB/帧) ---> 4. IMFMediaBuffer::Lock()
                                                                         |
                                                                         | 切分为 ≤1400B UDP 分片 (附带 24B 帧头)
                                                                         v
                                                                   5. Winsock2 WSASendTo() 经网卡 DMA 发送
                                                                         |
==================================== 网络传输 (Wi-Fi / 千兆有线) ====================================
                                                                         |
[接收端 Surface Go GPU (HD 615 VRAM)]                [接收端 Surface Go CPU RAM]
                                                                         v
                                                                   6. Winsock2 WSARecvFrom() 接收分片并组装为完整帧
                                                                         |
       +<-- 7. MFT ProcessInput (仅传入 15~40 KB 压缩码流) --------------+
       v
8. Media Foundation H.264 硬件解码器 (Intel HD 615 D3D11VA)
   直接解码输出至 GPU 显存中的 NV12 ID3D11Texture2D (0 拷贝回 CPU)
       |
       | ID3D11VideoProcessorBlt / Pixel Shader
       v
9. DXGI Flip Model SwapChain 后备缓冲 (BGRA32)
       |
       | IDXGISwapChain1::Present1(0, 0) (Independent Flip 直通显示控制器)
       v
10. Surface Go PixelSense 物理屏幕点亮
```

**关键数据对比**：
* 一帧 `1800×1200` 未压缩 BGRA32 图像大小为 **`8,640,000 字节 (8.64 MB)`**，60fps 下原始带宽高达 **`518.4 MB/s (4.15 Gbps)`**。
* 在 AirScreen 的零拷贝架构中，**主机 CPU 与接收端 CPU 全程不接触这 8.64 MB 的原始像素数据**；CPU 与系统内存总线仅处理压缩后的 **`15~40 KB`** H.264 NALU 数据包（数据量缩减 **99.5% 以上**）。

## 5. 无线与有线共用传输架构设计

为实现“有线连接优先、无线无缝回退、未来兼容 USB-C 虚拟网卡”的目标，网络层采用 **多路径传输抽象（Multipath-Aware Transport Abstraction）**：

1. **全网卡枚举与接口评分（Interface Scoring）**：
   * 通过 Windows IP Helper API (`GetAdaptersAddresses`) 枚举所有处于 `IfOperStatusUp` 状态的 IPv4/IPv6 网卡，根据 `IfType` 与 NDIS 介质类型计算优先级得分：
     * **Tier 1 (得分 100)**：USB4 / Thunderbolt P2P 虚拟以太网卡（Compatible ID `USB4\\USB4NET`）或 USB-C 转千兆有线网卡；
     * **Tier 2 (得分 90)**：PCIe 物理千兆/2.5G 有线以太网卡（`IF_TYPE_ETHERNET_CSMACD`）；
     * **Tier 3 (得分 60)**：5GHz / 6GHz 无线局域网卡（`IF_TYPE_IEEE80211`）；
     * **Tier 4 (得分 30)**：2.4GHz 无线局域网卡。
2. **多候选地址通告（Multi-Address Discovery Payload）**：
   * 接收端在发送发现响应（或主机端发送广播）时，不仅携带当前 socket 的源 IP，还会在负载中列出本机所有可用网口 IP 及其接口类型评分（例如同时携带 `169.254.x.x [有线直连]` 与 `192.168.1.x [Wi-Fi]`）。
3. **并发探测与最优路径绑定（Happy Eyeballs Path Selection）**：
   * 主机端向接收端的所有候选 IP 并发发送轻量级 UDP 探测包（Probe Ping），实测可达性与 RTT，自动选择**可达且得分最高（RTT 最低）**的链路建立视频流会话。
4. **运行期热切换（Hitless Path Migration）**：
   * 会话建立后，TCP 控制通道每隔 2 秒交换一次网卡状态。若用户在 Wi-Fi 连接过程中插上了有线网线，主机端探测到新的 Tier 1/2 链路可达后，立即通知接收端将 UDP 视频流目的地址切换至有线 IP，并调整编码器目标码率（例如从 Wi-Fi 的 15Mbps 自动提升至有线的 35Mbps），整个过程无需拔插虚拟显示器，桌面窗口毫无感知。

## 6. 模块独立开发与可测试性保障

为保证后续多个 AI Agent 能够独立开发、独立编译、独立测试各模块：
1. **基于纯虚接口（C++ Abstract Interfaces）的依赖倒置**：
   * 所有核心组件（`IVirtualDisplayDriver`、`IDesktopCapturer`、`IVideoEncoder`、`IVideoDecoder`、`IVideoRenderer`、`INetworkTransport`）均在 `API_CONTRACTS.md` 中定义为纯接口。
2. **内置 Mock / Stub 仿真实现**：
   * **无驱动开发采集与编码**：`Host.CaptureEngine` 支持传入 `monitor_index = 0`（采集主物理显示器）或使用 `MockFrameGenerator`（生成带动态移动色块与高精度时间戳的 D3D11 纹理），无需安装虚拟驱动即可开发和测试视频编码与网络传输。
   * **本机环回测试（Loopback Mode）**：Host 与 Client 可在同一台开发机上通过 `127.0.0.1` 运行（Client 以窗口模式打开），无需第二台物理电脑即可完成端到端联调。
