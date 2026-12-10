# AirScreen 产品需求规格说明书 (PROJECT_SPEC.md)

## 1. 产品背景与核心目标

许多拥有两台 Windows 电脑的用户（尤其是拥有一台主力台式机/高性能笔记本，同时持有一台轻便的 **Microsoft Surface Go** 二合一平板的用户），希望在移动办公或桌面多任务场景下，将 Surface Go 作为主力电脑的第二块**扩展显示器（Extended Monitor）**使用。

然而现有方案普遍存在明显痛点：
1. **伪扩展（仅镜像）**：如 [Deskreen](https://github.com/pavlobu/deskreen) 等开源工具本身不包含虚拟显示驱动，若不额外购买并插入物理 HDMI 欺骗器（Dummy Plug），只能复制主屏幕画面，无法扩展桌面空间。
2. **闭源或收费高昂**：商业软件（如 Duet Display、Luna Display）需付费订阅或购买专用硬件加密狗；免费软件（如 spacedesk）闭源且在特定旧版系统或特殊网络拓扑下缺乏定制能力。
3. **低功耗接收端卡顿**：Surface Go 初代搭载 [Intel Pentium Gold 4415Y（双核 1.6GHz，6W TDP）与 Intel HD Graphics 615](https://www.notebookcheck.net/Microsoft-Surface-Go-Pentium-64GB-eMMC-Tablet-Review.336420.0.html)，CPU 算力十分有限。如果采用浏览器 WebRTC 或 CPU 软解码方案，CPU 占用率极易飙升至 100%，导致画面严重掉帧、延迟超过 150ms 且机身发烫。

**AirScreen 的核心目标**：构建一套原生支持 **Windows 10 1809 (Build 17763) 至 Windows 11**、自带免硬件欺骗器的虚拟显示驱动、全流程启用 GPU 硬件编解码（H.264）、同时支持 Wi-Fi 与有线网络的高性能中文扩展副屏软件。

## 2. 功能范围与边界定义（MVP 阶段）

为确保第一版（MVP 及 V1.0）工程高质高效落地，严格划定产品功能边界：

### 2.1 必须实现的核心功能（In-Scope）
1. **真正的独立扩展显示（True Extended Display）**：
   * 主机端（Host）通过安装并控制基于 [IddCx](https://learn.microsoft.com/en-us/windows-hardware/drivers/display/indirect-display-driver-model-overview) 的虚拟显示驱动，按需动态插入（Plug）或拔出（Unplug）1 个虚拟显示器。
   * Windows 系统“设置 -> 系统 -> 显示”将该虚拟显示器识别为独立物理显示器，默认将其设置为“扩展这些显示器（Extend these displays）”模式。
   * 支持预设及自定义分辨率与刷新率，原生内置 Surface Go 黄金分辨率档位：
     * `1800 × 1200 @ 60Hz`（Surface Go 1 原生物理分辨率，3:2 比例，推荐 150% DPI）
     * `1920 × 1280 @ 60Hz`（Surface Go 2 / Go 3 / Go 4 原生物理分辨率，3:2 比例，推荐 150% DPI）
     * `1350 × 900 @ 60Hz` / `1440 × 960 @ 60Hz`（Surface Go 3:2 1:1 逻辑像素高帧率低带宽档位）
     * `1920 × 1080 @ 60Hz` / `1280 × 720 @ 60Hz`（通用 16:9 接收端兼容档位）
   * 连接断开或主程序退出（含异常崩溃）时，必须在 **1 秒内自动拔出虚拟显示器**，将所有窗口自动归位至主机主屏幕，严禁残留“幽灵显示器”。
2. **全硬件加速视频传输管线（GPU H.264 Pipeline）**：
   * 主机端捕获虚拟显示器桌面帧，优先使用 GPU 硬件编码器（Intel QuickSync / NVIDIA NVENC / AMD AMF，通过 [Media Foundation H.264 Video Encoder MFT](https://learn.microsoft.com/en-us/windows/win32/medfound/h-264-video-encoder) 统一调度）编码为低延迟 H.264 码流（无 B 帧，开启 `CODECAPI_AVLowLatencyMode`）。
   * 接收端（Surface Go）优先使用 [Media Foundation H.264 Video Decoder MFT](https://learn.microsoft.com/en-us/windows/win32/medfound/h-264-video-decoder) 配合 `IMFDXGIDeviceManager`（底层调用 Intel HD Graphics 615 D3D11VA 硬解）并直接通过 [DXGI Flip Model SwapChain](https://learn.microsoft.com/en-us/windows/win32/direct3ddxgi/for-best-performance--use-dxgi-flip-model) 全屏或窗口化渲染。
   * 鼠标光标独立高频传输与合成：将主机在虚拟屏上的光标位置与形状独立打包发送，接收端本地合成渲染，消除视频编码带来的鼠标拖影与滞后感。
3. **多网络介质支持与智能切换**：
   * 支持 **Wi-Fi 无线连接**（推荐 5GHz 频段）。
   * 支持 **有线以太网连接**（通过路由器/交换机 LAN、双机网线直连 Auto MDI-X、或 USB-C 转千兆网卡）。
   * 当主机与接收端同时存在有线与无线两条可达路径时，自动优先绑定有线低延迟路径，并在有线拔出时平滑回退至无线路径。
4. **设备发现、连接管理与状态监控**：
   * 支持局域网自动设备发现（UDP 广播 + mDNS），在主机端列表中实时展示在线的接收端设备名称、型号、IP 地址与连接介质图标（有线/无线）。
   * 支持手动输入 IP 地址与端口号直接发起连接（应对跨网段或校园网/企业网隔离广播的场景）。
   * 支持断线自动重连（指数退避策略，可配置开关）与实时连接质量遥测监控（当前分辨率、实时帧率 FPS、编码耗时、网络 RTT、接收端解码耗时、实时码率 Mbps）。
5. **简洁、现代、直观的中文 UI**：
   * 全中文界面设计，分为“主机端（扩展本机屏幕）”与“接收端（作为副屏显示）”两种工作模式（可封装在同一个单文件安装包的模式切换页，或分为两个清晰入口）。

### 2.2 明确排除的非核心功能（Out-of-Scope for V1.0）
遵循“第一版只关注双机扩展显示，不增加非核心复杂度”的原则，以下功能在第一版中**明确不做**：
* **不做反向键鼠/触控远程控制（KVM / Touchback）**：用户直接使用主机的鼠标和键盘跨屏操作移动到 Surface Go 副屏上的窗口；第一版不采集 Surface Go 的触控屏或外接键鼠回传给主机。
* **不做音频重定向（Audio Streaming）**：不安装虚拟声卡，不传输主机系统音频至接收端。
* **不做公网穿透、账号体系或云服务**：纯本地局域网/直连通信，零云端依赖，无需注册登录。
* **不做 DRM 受保护内容绕过**：遵循操作系统 HDCP/OPM 安全规范，受保护流媒体窗口在副屏显示黑屏属于正常系统行为。
* **不将 USB-C 纯数据线直连作为第一版阻塞项**：已在 `NETWORK_PROTOCOL.md` 完成 USB-C 直连可行性论证（因初代 Surface Go 为 USB 3.1 Gen 1 Type-C，不支持 USB4/Thunderbolt 3 P2P 网络，纯 C-to-C 线无法免驱建立主机对主机网络；第一版推荐通过“USB-C 千兆网卡 + 网线”或支持 USB4 的新机型自动映射虚拟网卡，纯 USB 桥接/主从驱动留作后续迭代）。

## 3. 目标设备画像：Microsoft Surface Go 专项分析

作为本项目的首要接收端目标设备，架构设计必须严格受限于 Surface Go 的硬件边界：

| 维度 | Surface Go (第 1 代, 2018) | Surface Go 2 (2020) | Surface Go 3 (2021) / Go 4 (2023) | 架构设计约束与应对策略 |
| :--- | :--- | :--- | :--- | :--- |
| **处理器 (CPU)** | [Intel Pentium Gold 4415Y](https://www.notebookcheck.net/Intel-Pentium-4415Y-SoC.275686.0.html) (Kaby Lake, 2C/4T, 1.6GHz 无睿频, 6W TDP) | Pentium Gold 4425Y (1.7GHz) / Core m3-8100Y (up to 3.4GHz) | Pentium Gold 6500Y / Core i3-10100Y / Intel N200 (Go 4) | **严禁 CPU 软解与 CPU 像素格式转换**：4415Y 单核性能极弱且采用被动无风扇散热，CPU 占用率必须控制在 **< 15%**，否则触发 4.5W cTDP 降频。 |
| **图形处理器 (iGPU)** | [Intel HD Graphics 615](https://www.notebookcheck.net/Microsoft-Surface-Go-Pentium-64GB-eMMC-Tablet-Review.336420.0.html) (24 EUs, 300–850 MHz, Gen9.5 架构) | Intel UHD Graphics 615 (24 EUs) | Intel UHD Graphics 615 / Intel UHD (Alder Lake-N) | **必须启用 Gen9.5 硬件解码引擎 (QuickSync / D3D11VA)**：HD 615 原生支持 H.264 High Profile Level 5.1 4K@60fps 硬解，解码 `1800×1200@60fps` 耗时仅 **1.5~2.5ms**，GPU 占用 < 20%。 |
| **内存与存储** | 4GB / 8GB LPDDR3-1866；64GB eMMC / 128GB SSD | 4GB / 8GB；64GB eMMC / 128GB SSD | 4GB / 8GB；64GB eMMC / 128GB/256GB UFS/SSD | **极小内存足迹**：4GB 内存机型除去系统后可用内存不足 1.8GB。禁止使用 Electron/Chromium，接收端运行时内存占用必须 **< 80MB**。 |
| **显示屏规格** | 10.0 英寸 PixelSense, **1800 × 1200** (3:2, 216 PPI, 60Hz) | 10.5 英寸 PixelSense, **1920 × 1280** (3:2, 220 PPI, 60Hz) | 10.5 英寸 PixelSense, **1920 × 1280** (3:2, 220 PPI, 60Hz) | **原生支持 3:2 比例**：若强制输出 `1920×1080` (16:9) 会在上下产生黑边或导致字体拉伸模糊；虚拟驱动必须注入 `1800×1200` 与 `1920×1280` 精确模式。 |
| **网络与接口** | Qualcomm QCA6174A (802.11ac 2x2 Wi-Fi 5)；1 × USB-C 3.1 Gen 1 (支持 DP 视频输出与网卡扩展) | Intel Wi-Fi 6 AX200；1 × USB-C 3.1 Gen 1 | Intel Wi-Fi 6；1 × USB-C 3.1 Gen 1 | 5GHz Wi-Fi 实测吞吐约 300~450Mbps，但存在无线信道竞争抖动；推荐码率控制在 **8~25 Mbps (Wi-Fi)** 与 **20~50 Mbps (有线)**。 |

## 4. 核心用户流程与交互设计

### 4.1 首次部署与连接流程
1. **主机端启动**：用户运行主机端程序，程序自动检测系统是否已安装虚拟显示驱动。若未安装，弹出简洁提示“首次使用需安装虚拟显示器驱动（需管理员权限）”，用户点击“一键安装”后，后台通过 [nefconw](https://github.com/nefarius/nefcon) 静默完成设备节点创建与签名驱动安装（无需重启系统）。
2. **接收端启动**：在 Surface Go 上打开 AirScreen（默认进入“接收端/副屏模式”），界面显示本机设备名（如 `Surface-Go-Tablet`）、本机所有可用 IP 地址（标明有线/无线）以及“正在等待主机连接...”状态，同时在局域网广播自身屏幕物理分辨率（如 `1800×1200 @ 60Hz, DPI 150%`）。
3. **发现与一键连接**：主机端主界面“附近可用副屏”列表自动出现 `Surface-Go-Tablet (192.168.1.105 - 5GHz Wi-Fi)`。用户点击“连接并扩展”，主机端立即：
   * 与接收端建立 TCP 控制会话，协商最佳分辨率（默认匹配接收端原生比例 `1800×1200` 或 `1350×900`）与编码参数；
   * 通知虚拟显示驱动插入（Plug）一台虚拟显示器，并调用 Win32 [`SetDisplayConfig`](https://learn.microsoft.com/en-us/windows/win32/api/winuser/nf-winuser-setdisplayconfig) 将其设为扩展模式、调整位置（默认位于主屏右侧）；
   * 启动 GPU 采集与 H.264 硬编码管线，向接收端推送低延迟视频流。
4. **全屏沉浸显示**：接收端收到首帧 IDR 关键帧后，自动切换为无边框全屏独占/Flip 窗口，并弹出半透明轻提示“已连接至主机 [Host-PC]，按 `Ctrl+Alt+Shift+Q` 或从顶部边缘下滑呼出控制栏”。

### 4.2 运行中配置与状态交互
* **快捷显示设置**：主机端 UI 可直接调整虚拟副屏相对于主屏的方位（左/右/上/下）、分辨率档位（高清原生 `1800×1200` / 流畅等效 `1350×900` / 1080p）、帧率（30 / 60 FPS）与画质码率档位（省流 8Mbps / 标准 15Mbps / 高清 25Mbps / 有线极致 50Mbps）。
* **实时统计悬浮窗（Stats Overlay）**：接收端可通过快捷键 `Ctrl+Alt+Shift+I` 开启/关闭左上角极简性能读数（格式：`1800x1200@60fps | 端到端: 18ms (采集1.2ms 编码3.5ms 网络4.1ms 解码2.1ms) | 码率: 14.2 Mbps | 传输: 有线 LAN`）。
* **断线重连与优雅退出**：
  * 当网络发生短暂闪断（如 Wi-Fi 漫游或切换有线网卡），主机端保持虚拟显示器在线 **5 秒（可配置缓冲期）**，防止桌面窗口瞬间全部跳回主屏打乱用户布局；期间后台每 500ms 自动尝试重连并在接收端提示“正在重新同步画面...”。
  * 若超过缓冲期仍未恢复或用户主动点击“断开连接”，主机端立即拔出虚拟显示器，窗口平滑回归主屏。

## 5. 非功能性需求与性能指标 (SLA)

| 指标类别 | 目标值 (有线千兆网络) | 目标值 (5GHz Wi-Fi 局域网) | 极限保底值 (Win10 1809 / Surface Go 1) |
| :--- | :--- | :--- | :--- |
| **端到端总延迟 (Glass-to-Glass)** | **≤ 16 ms** (约 1 帧 @ 60Hz) | **≤ 28 ms** (无明显鼠标滞后感) | **≤ 40 ms** |
| **鼠标光标移动视觉延迟** | **≤ 8 ms** (独立高频 UDP 通道) | **≤ 15 ms** | **≤ 25 ms** |
| **帧率稳定性 (1800×1200)** | 稳定 **60 FPS** (动态画面) | 稳定 **60 FPS** | 最低不低于 **30 FPS** |
| **主机端 CPU 占用率** | **< 3%** (四核及以上主流 CPU) | **< 4%** | **< 8%** |
| **接收端 (Surface Go) CPU 占用率** | **< 12%** (Pentium 4415Y 硬解) | **< 15%** | **< 25%** |
| **内存占用 (Working Set)** | 主机端 **< 100 MB**，接收端 **< 70 MB** | 同左 | 主机端 **< 150 MB**，接收端 **< 90 MB** |
| **异常退出虚拟屏回收时间** | **≤ 1.0 秒** (驱动级看门狗自动拔出) | **≤ 1.0 秒** | **≤ 1.5 秒** |
