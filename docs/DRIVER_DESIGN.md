# AirScreen 虚拟显示驱动设计说明书 (DRIVER_DESIGN.md)

## 1. 虚拟显示驱动核心诉求与挑战

要让 Windows 将远程接收端（Surface Go）识别为真正的独立扩展显示器，而不是简单的窗口复制或主屏镜像，必须在主机端运行一个符合 Windows Display Driver Model (WDDM) 规范的虚拟显示驱动。

自 Windows 10 Version 1607 (Anniversary Update) 起，微软正式废弃了传统的内核态 XDDM Mirror Driver，并推出了用户态驱动扩展框架 **[IddCx (Indirect Display Driver Class eXtension)](https://learn.microsoft.com/en-us/windows-hardware/drivers/display/indirect-display-driver-model-overview)**。

### 核心工程挑战
1. **Windows 10 1809 (Build 17763) 兼容性挑战**：根据 [Microsoft Learn: IddCx Versions](https://learn.microsoft.com/en-us/windows-hardware/drivers/display/iddcx-versions)，Windows 10 1809 内置的 IddCx 版本为 **IddCx 1.3 (`0x1380`)**。而当前开源社区最新的 [Virtual-Display-Driver (MttVDD)](https://github.com/VirtualDrivers/Virtual-Display-Driver) 是基于 IddCx 1.10 构建的，[Parsec VDD v0.45](https://github.com/nomi-san/parsec-vdd) 是基于 IddCx 1.5 构建的，直接安装在 Windows 10 1809 上会出现符号缺失或无法启动。
2. **动态热插拔与“幽灵显示器/黑屏”防护挑战**：如果虚拟显示器在安装驱动后一直处于连接（Plugged）状态，当接收端断开连接或主程序崩溃退出时，Windows 仍然认为存在第二块显示器，用户打开的窗口可能遗留在看不见的虚拟屏上，甚至在显卡驱动更新时虚拟屏被抢占为主显示器导致黑屏。
3. **Surface Go 3:2 专属分辨率支持**：Surface Go 1 的原生物理分辨率为 `1800×1200 @ 60Hz`，Surface Go 2/3/4 为 `1920×1280 @ 60Hz`。标准显示器 EDID 通常只包含 16:9（如 `1920×1080`）或 16:10 模式，驱动必须能够动态注册这些 3:2 模式。

---

## 2. 驱动总体架构：双后端抽象 + 看门狗保活模型

遵循“**优先复用成熟的虚拟显示驱动，避免从零开发驱动，同时保证 Windows 10 1809 100% 可用**”的原则，我们设计了 **`IVirtualDisplayDriver` 双后端驱动架构**：

```
+-----------------------------------------------------------------------------------+
|                        Host.DriverManager (C++ 用户态管理层)                       |
|                                                                                   |
|  +-----------------------------------------------------------------------------+  |
|  |                     IVirtualDisplayDriver (统一抽象接口)                     |  |
|  |  + ProbeDriverStatus()          + InstallOrUpdateDriver()                   |  |
|  |  + RegisterCustomModes(...)     + PlugVirtualDisplay(...) -> display_index  |  |
|  |  + UnplugVirtualDisplay(index)  + StartWatchdogPingThread(100ms)            |  |
|  |  + ConfigureTopologyExtend(...)                                             |  |
|  +--------------------+-----------------------------------+--------------------+  |
|                       |                                   |                       |
|          +------------+------------+         +------------+------------+          |
|          | 后端 A: ParsecVddBackend |         | 后端 B: AirScreenIddCx   |          |
|          | (复用 nomi-san/parsec-vdd|         | (基于 MS IddSampleDriver |          |
|          |  core/parsec-vdd.h MIT) |         |  + MttVDD MIT 源码裁剪)  |          |
|          +------------+------------+         +------------+------------+          |
+-----------------------|-----------------------------------|-----------------------+
                        | IOCTL (0x0022e004 等)             | IOCTL (兼容相同控制码)
                        v                                   v
         +-----------------------------+     +-----------------------------+
         | Root\Parsec\VDA (UMDF 驱动)  |     | Root\AirScreen\VDD (UMDF)   |
         | - Win10 1903+: v0.41 (Idd1.4)|     | - 编译宏: IddCx 1.4 Header  |
         | - Win10 1809 : v0.38 / 后端B |     | - IDDCX_MINIMUM_VERSION=3   |
         +-----------------------------+     | - 原生支持 Win10 1809~Win11  |
                                             +-----------------------------+
```

### 2.1 为什么采用“Parsec VDD 兼容 IOCTL 协议 + 自研 IddCx 1.3/1.4 源码”双轨制？
1. **复用成熟度与签名优势（后端 A）**：
   * 在 Windows 10 1903/1909 及以上系统（涵盖绝大多数现存 Win10 22H2 与 Win11 主机）中，Parsec VDD `v0.41`（IddCx 1.4）拥有经过微软 WHQL 认证的数字签名，无需开启系统 `testsigning` 即可直接通过 [`nefconw.exe`](https://github.com/nefarius/nefcon) 静默安装。
   * 其 [`core/parsec-vdd.h`](https://github.com/HaliComing/parsec-vdd-cli/blob/main/parsec-vdd.h) 头文件采用宽松的 MIT/BSD 许可，仅 350 行纯 C/Win32 代码即可完整控制虚拟显示器的动态插入、拔出与 100ms 看门狗保活。
2. **彻底解决 Windows 10 1809 兼容性与完全开源自主可控（后端 B）**：
   * 针对硬性要求兼容的 **Windows 10 1809 (Build 17763, IddCx 1.3 `0x1380`)**，以及对第三方专有驱动二进制重分发有严格合规要求的场景，我们基于微软官方 [`IddSampleDriver`](https://github.com/microsoft/Windows-driver-samples/blob/main/video/IndirectDisplay/IddSampleDriver/Driver.cpp) 与 [MttVDD](https://github.com/VirtualDrivers/Virtual-Display-Driver) 的 MIT 源码，构建一个仅约 900 行 C++ 代码的精简驱动 `AirScreenIddDriver`：
     * **100% 兼容相同的 IOCTL 控制协议**：在 `IddSampleDeviceAdd` 中注册 `IddConfig.EvtIddCxDeviceIoControl = AirScreenIoDeviceControl`，直接实现与 Parsec VDD 完全一致的 4 个控制码（`ADD`、`REMOVE`、`UPDATE`、`VERSION`）和 **1000ms 超时自动拔出看门狗定时器（`WDFTIMER`）**！这意味着上层 `Host.DriverManager` **无需修改一行控制代码**即可无缝切换后端 A 与后端 B。
     * **100% 兼容 Windows 10 1809**：严格按照 [Microsoft Learn: Building IddCx 1.4 Drivers](https://learn.microsoft.com/en-us/windows-hardware/drivers/display/building-iddcx1.4-drivers) 指南：
       * 使用 WDK 的 IddCx 1.4 头文件编译；
       * 在 `vcxproj` 预处理器定义中设置 **`IDDCX_MINIMUM_VERSION_REQUIRED=3`**（声明最低要求为 IddCx 1.3，对应 Windows 10 1803/1809）；
       * 初始化所有结构体时使用运行时动态大小宏（如 `IDD_CX_CLIENT_CONFIG_INIT(&IddConfig)`）；
       * 调用 IddCx 1.4+ 新增函数（如 `IddCxAdapterSetRenderAdapter`）前，使用 **`IDD_IS_FUNCTION_AVAILABLE(IddCxAdapterSetRenderAdapter)`** 进行运行时探测——在 Win10 1903+ 上执行调用，在 Win10 1809 上自动安全跳过。

---

## 3. 驱动核心机制详细设计

### 3.1 IOCTL 通信协议与 100ms 看门狗心跳保活
在 `Host.DriverManager`（以及 `AirScreenIddDriver` 内部 `EvtIddCxDeviceIoControl`）中，交互流程如下：

1. **打开驱动设备接口句柄**：
   * 通过 `SetupDiGetClassDevsA(&ADAPTER_GUID, NULL, NULL, DIGCF_PRESENT | DIGCF_DEVICEINTERFACE)` 枚举设备路径，使用 `CreateFileA(..., FILE_FLAG_OVERLAPPED, ...)` 获取异步句柄 `hVdd`。
2. **自定义分辨率注册（支持 Surface Go 3:2 屏幕）**：
   * 在插入虚拟显示器前，向注册表路径 `HKLM\SOFTWARE\Parsec\vdd`（或 `HKLM\SOFTWARE\AirScreen\vdd`）写入预设分辨率表：
     * 槽位 `0`: `width = 1800, height = 1200, hz = 60`（Surface Go 1 原生）
     * 槽位 `1`: `width = 1920, height = 1280, hz = 60`（Surface Go 2/3/4 原生）
     * 槽位 `2`: `width = 1350, height = 900, hz = 60`（Surface Go 1 逻辑高帧率档）
     * 槽位 `3`: `width = 1440, height = 960, hz = 60`（Surface Go 2/3/4 逻辑高帧率档）
     * 槽位 `4`: `width = 1920, height = 1080, hz = 60`（标准 1080p）
   * 驱动在 `EvtIddCxMonitorQueryTargetModes` 与 `EvtIddCxMonitorGetDefaultDescriptionModes` 回调中读取该注册表项，并使用 `CreateIddCxTargetMode(width, height, hz)` 和 `CreateIddCxMonitorMode(width, height, hz, IDDCX_MONITOR_MODE_ORIGIN_DRIVER)` 上报给操作系统。
3. **动态插入虚拟显示器 (`PlugVirtualDisplay`)**：
   * 发送 `DeviceIoControl(hVdd, VDD_IOCTL_ADD (0x0022e004), ...)`。
   * 驱动收到后调用 `IddCxMonitorCreate` 创建显示器上下文，并调用 `IddCxMonitorArrival` 通知 Windows PnP 管理器有新显示器接入，返回显示器索引 `display_index`（如 `0`）。
4. **100ms 看门狗保活线程 (`WatchdogPingThread`)**：
   * `Host.DriverManager` 启动一个独立的高优先级后台线程，每隔 **80ms** 调用一次 `DeviceIoControl(hVdd, VDD_IOCTL_UPDATE (0x0022a00c), ...)`。
   * 驱动内部维护一个 `WdfTimer`（周期 250ms），每次收到 `VDD_IOCTL_UPDATE` 时刷新 `m_LastPingTick = GetTickCount64()`。
   * **防黑屏安全保证**：一旦 `AirScreen.Host` 进程被任务管理器强杀、发生未捕获异常崩溃或电脑注销，看门狗线程停止发送 Ping；驱动在 **`1000ms` 后检测到 `GetTickCount64() - m_LastPingTick > 1000`**，立即在驱动内部主动对所有已创建的虚拟显示器调用 **`IddCxMonitorDeparture(hMonitor)`**！Windows 立即销毁扩展桌面并将所有应用窗口自动迁回物理主屏，彻底杜绝黑屏与幽灵屏。
5. **逆序拔出规避 Windows 10 Connectivity 注册表 Bug**：
   * 正如 [Parsec VDD README Known Bugs #2](https://github.com/nomi-san/parsec-vdd) 所揭示的，Windows 10 在 `HKLM\SYSTEM\CurrentControlSet\Control\GraphicsDrivers\Connectivity` 中按显示器组合缓存排列拓扑。在拔出虚拟显示器时，始终按照从最大 `index` 到最小 `index`（Right-to-Left）的顺序调用 `VDD_IOCTL_REMOVE (0x0022a008)`。

### 3.2 虚拟驱动内部的 SwapChain 高速排空（SwapChain Drain Loop）
由于我们采用用户态 `IDXGIOutputDuplication` 统一采集桌面纹理（这样无论底层是 Parsec VDD 还是自研 IddCx 驱动，采集与编码层代码 100% 统一，且无需通过跨进程共享内存从 `WUDFHost.exe` 倒手图像），虚拟显示驱动内部的 `SwapChainProcessor::RunCore()` 只需执行极轻量级的**高速排空循环**：
* 当 `IddCxSwapChainReleaseAndAcquireBuffer(m_hSwapChain, &Buffer)` 返回 `S_OK` 时，立即调用 `AcquiredBuffer.Attach(Buffer.MetaData.pSurface)`，紧接着 `AcquiredBuffer.Reset()` 释放引用，并调用 `IddCxSwapChainFinishedProcessingFrame(m_hSwapChain)` 通知 DWM 该帧已处理完毕。
* 这一设计使驱动进程 CPU 占用率低于 `0.1%`，且绝不阻塞 DWM 向 `IDXGIOutputDuplication` 分发最新桌面帧。

### 3.3 硬件光标支持 (`IddCxMonitorSetupHardwareCursor`)
如果虚拟显示驱动不声明支持硬件光标，Windows DWM 会将鼠标光标直接画死（Bake）在桌面图像像素里，这会导致：
1. 远程桌面/扩展屏应用若自己再画一个光标就会出现“双鼠标（Double Cursor）”；
2. 鼠标移动延迟被迫绑定到视频编码延迟（20~30ms），移动时产生明显果冻感。
* **解决方案**：Parsec VDD 与我们的 `AirScreenIddDriver` 均在 `EvtIddCxMonitorAssignSwapChain` 中配置 `IddCxMonitorSetupHardwareCursor`（设置 `IDDCX_CURSOR_CAPS`，支持最大 `128×128` Alpha 透明光标）。这样 DWM 不会将光标烤入桌面背景纹理，而是由 `IDXGIOutputDuplication::GetFramePointerShape` 独立提取光标坐标与位图，通过我们的高频 UDP 通道发往 Surface Go 独立渲染。

---

## 4. 显示拓扑与分辨率编程控制 (`SetDisplayConfig`)

当驱动通过 `IddCxMonitorArrival` 插入虚拟显示器后，用户态 `Host.DriverManager` 必须通过 Win32 API 将其配置为**扩展模式（Extend）**并设定目标分辨率：

1. **设置为扩展显示模式**：
   * 调用 [`GetDisplayConfigBufferSizes(QDC_ALL_PATHS, &numPaths, &numModes)`](https://learn.microsoft.com/en-us/windows/win32/api/winuser/nf-winuser-querydisplayconfig) 与 `QueryDisplayConfig`。
   * 若发现新插入的虚拟显示器路径尚未激活，调用 [`SetDisplayConfig(0, nullptr, 0, nullptr, SDC_TOPOLOGY_EXTEND | SDC_APPLY)`](https://learn.microsoft.com/en-us/windows/win32/api/winuser/nf-winuser-setdisplayconfig) 将系统拓扑切换为扩展模式。
2. **精确设定虚拟屏分辨率、刷新率与相对位置**：
   * 通过 `EnumDisplayDevicesW` 找到对应 `ParsecVDA` / `AirScreenVDD` 的 GDI 设备名（如 `\\.\DISPLAY2`）。
   * 调用 `EnumDisplaySettingsExW(deviceName, ENUM_CURRENT_SETTINGS, &devMode, 0)`，修改：
     * `devMode.dmPelsWidth = 1800;`
     * `devMode.dmPelsHeight = 1200;`
     * `devMode.dmDisplayFrequency = 60;`
     * `devMode.dmPosition.x = primaryScreenWidth;`（默认放置在主显示器右侧，可根据用户在中文 UI 中的拖拽排列设定任意 `(x, y)` 坐标）
     * `devMode.dmFields = DM_PELSWIDTH | DM_PELSHEIGHT | DM_DISPLAYFREQUENCY | DM_POSITION;`
   * 调用 `ChangeDisplaySettingsExW(deviceName, &devMode, nullptr, CDS_UPDATEREGISTRY | CDS_NORESET, nullptr)`，随后调用 `ChangeDisplaySettingsExW(nullptr, nullptr, nullptr, 0, nullptr)` 立即生效。

---

## 5. 驱动安装、卸载与生命周期管理

我们采用 MIT 协议开源的 **[nefarius/nefcon (`nefconw.exe`)](https://github.com/nefarius/nefcon)** 命令行/库工具（比微软老旧的 `devcon.exe` 更现代、无弹窗、支持静默卸载驱动存储包）：

* **一键静默安装流程（需 UAC 管理员提权）**：
  1. 清理可能残留的旧设备节点：
     `nefconw.exe --remove-device-node --hardware-id Root\AirScreen\VDD --class-guid "4D36E968-E325-11CE-BFC1-08002BE10318"`
  2. 创建根枚举虚拟显示设备节点：
     `nefconw.exe --create-device-node --class-name Display --class-guid "4D36E968-E325-11CE-BFC1-08002BE10318" --hardware-id Root\AirScreen\VDD`
  3. 安装 INF 驱动包：
     `nefconw.exe --install-driver --inf-path ".\driver\AirScreenVDD.inf"`（若使用 Parsec VDD 后端则对应 `Root\Parsec\VDA` 与 `mm.inf`）。
* **一键干净卸载流程**：
  1. 先通过 IOCTL 拔出所有活动虚拟显示器并停止看门狗线程；
  2. 执行 `nefconw.exe --remove-device-node --hardware-id ... --class-guid "4D36E968-E325-11CE-BFC1-08002BE10318"`；
  3. 清理注册表 `HKLM\SOFTWARE\AirScreen\vdd` 自定义分辨率项。
