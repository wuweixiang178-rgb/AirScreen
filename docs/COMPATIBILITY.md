# AirScreen Windows 版本与硬件兼容性评估报告 (COMPATIBILITY.md)

## 1. 兼容性硬性基线说明

本项目将 **Windows 10 Version 1809（Redstone 5 / October 2018 Update，OS Build `17763`，含 Windows 10 Enterprise LTSC 2019 与 Windows Server 2019）** 设定为**硬性最低兼容要求**，并向上完整覆盖至 **Windows 10 22H2 (Build `19045`)** 与 **Windows 11 21H2 ~ 24H2 (Build `22000` ~ `26100`)**。

任何在 Windows 10 1809 上不可用或行为不一致的操作系统 API、驱动框架接口（DDI）、运行时库与 UI 控件，均在本报告中明确识别，并给出了强制性的替代方案或运行时动态降级策略。

---

## 2. Windows 操作系统版本兼容性矩阵

| Windows 版本 | 内部版本号 (Build) | 系统内置 IddCx 版本 (`IddCxGetVersion`) | 虚拟显示驱动兼容性 | 采集与硬件编解码兼容性 | UI 与 .NET 8 兼容性 | 综合支持等级 |
| :--- | :--- | :--- | :--- | :--- | :--- | :--- |
| **Windows 10 1809 (RS5) / LTSC 2019** | **Build 17763** | **[IddCx 1.3 (`0x1380`)](https://learn.microsoft.com/en-us/windows-hardware/drivers/display/iddcx-versions)** | **完全支持**：自研驱动设置 `IDDCX_MINIMUM_VERSION_REQUIRED=3` 编译；Parsec VDD 可用 `v0.38` 或切换至自研驱动后端 | **完全支持**：`IDXGIOutputDuplication` (DXGI 1.2+) + Media Foundation H.264 硬编硬解 | **[.NET 8 官方原生支持](https://learn.microsoft.com/en-us/dotnet/core/install/windows)** + WPF 原生支持 | **Tier 1 (硬性基线，完整支持)** |
| **Windows 10 1903 (19H1) / 1909 (19H2)** | Build 18362 / 18363 | **[IddCx 1.4 (`0x1400`)](https://learn.microsoft.com/en-us/windows-hardware/drivers/display/iddcx-versions)** | **完全支持**：额外解锁 `IddCxAdapterSetRenderAdapter` 指定渲染 GPU；Parsec VDD `v0.41` 稳定支持 | **完全支持** | **完全支持** | **Tier 1 (完整支持)** |
| **Windows 10 2004 ~ 22H2** | Build 19041 ~ 19045 | **[IddCx 1.5 (`0x1500`)](https://learn.microsoft.com/en-us/windows-hardware/drivers/display/iddcx-versions)** | **完全支持**：同时支持 Parsec VDD `v0.41`/`v0.45` 与自研驱动后端 | **完全支持** | **完全支持** | **Tier 1 (主力环境，完整支持)** |
| **Windows 11 21H2** | Build 22000 | **[IddCx 1.8 (`0x1800`)](https://learn.microsoft.com/en-us/windows-hardware/drivers/display/iddcx-versions)** | **完全支持**：额外支持 `PREFER_PRECISE_PRESENT_REGIONS` | **完全支持** | **完全支持**（额外支持圆角窗口 DWM 属性） | **Tier 1 (主力环境，完整支持)** |
| **Windows 11 22H2** | Build 22621 | **[IddCx 1.9 (`0x1900`)](https://learn.microsoft.com/en-us/windows-hardware/drivers/display/iddcx-versions)** | **完全支持**：额外支持 `IddCxSetRealtimeGPUPriority` 提升 GPU 调度优先级（注意：1.9 禁止 UMDF 进程池化） | **完全支持** | **完全支持** | **Tier 1 (主力环境，完整支持)** |
| **Windows 11 23H2 / 24H2** | Build 22631 / 26100 | **[IddCx 1.10 (`0x1A00`/`0x1A80`)](https://learn.microsoft.com/en-us/windows-hardware/drivers/display/iddcx-versions)** | **完全支持**（注意：需规避 Win11 24H2 主副屏枚举顺序变更问题） | **完全支持** | **完全支持** | **Tier 1 (主力环境，完整支持)** |

---

## 3. 关键技术在 Windows 10 1809 上的兼容性陷阱与工程对策

### 3.1 陷阱一：IddCx 版本与 UMDF 版本绑定问题
* **风险描述**：
  1. 在 Windows 10 1709 及更早版本中，针对新版本 IddCx 编译的驱动无法加载；但在 **Windows 10 1803/1809 (IddCx 1.3)** 中，微软重构了 IddCx 加载器，明确支持“使用 IddCx 1.4+ 头文件编译的单一驱动二进制在 Windows 10 1809 上运行”（[Microsoft Learn: Building IddCx 1.4 Drivers](https://learn.microsoft.com/en-us/windows-hardware/drivers/display/building-iddcx1.4-drivers)）。
  2. 如果驱动 INF 或项目属性中将 `UmdfVersion` 设置过高（例如设为 `2.33`，对应 Win11），在 Windows 10 1809（内置 **UMDF 2.25**）上安装会报 `Code 31 / Code 39` 驱动无法加载（参见 [MttVDD Issue #393](https://github.com/VirtualDrivers/Virtual-Display-Driver/issues/393)）。
  3. IddCx 1.9（Win11 22H2）开始禁止 `UmdfHostProcessSharing`（进程池化）。
* **工程对策（强制执行）**：
  1. 自研/定制驱动统一将目标 UMDF 版本锁定为 **UMDF 2.25**（Windows 10 1809 原生内置版本，且向上兼容所有 Win10/Win11），并在 INF 文件中设置 `UmdfHostProcessSharing = ProcessSharingDisabled`（独立 `WUDFHost.exe` 进程，既满足微软 [IndirectDisplay README](https://github.com/microsoft/Windows-driver-samples/blob/main/video/IndirectDisplay/README.md) 可靠性建议，又满足 Win11 22H2+ 要求）。
  2. 编译时定义 `IDDCX_MINIMUM_VERSION_REQUIRED=3`。
  3. 所有高于 IddCx 1.3 的 DDI 调用必须包裹在 `if (IDD_IS_FUNCTION_AVAILABLE(...))` 中：
     ```cpp
     // IddCx 1.4+ (Win10 1903+): 指定优先渲染 GPU，Win10 1809 自动跳过
     if (IDD_IS_FUNCTION_AVAILABLE(IddCxAdapterSetRenderAdapter)) {
         IDARG_IN_ADAPTERSETRENDERADAPTER prefAdapter = {};
         prefAdapter.PreferredRenderAdapter = targetLuid;
         IddCxAdapterSetRenderAdapter(m_Adapter, &prefAdapter);
     }
     // IddCx 1.9+ (Win11 22H2+): 提升实时 GPU 调度优先级，Win10 1809 自动跳过
     if (IDD_IS_FUNCTION_AVAILABLE(IddCxSetRealtimeGPUPriority)) {
         IDARG_IN_SETREALTIMEGPUPRIORITY prio = {};
         prio.Priority = IDDCX_REALTIME_GPU_PRIORITY_HIGH;
         IddCxSetRealtimeGPUPriority(m_hSwapChain, &prio);
     }
     ```

### 3.2 陷阱二：屏幕采集 API 选型陷阱（为何弃用 `Windows.Graphics.Capture`）
* **风险描述**：`Windows.Graphics.Capture` (WGC) 虽然恰巧在 Windows 10 1809 引入，但在 1809 上存在三个致命缺陷：
  1. `GraphicsCaptureItem::CreateFromVisual` 仅支持 UI 视觉对象，从 `HMONITOR` 创建捕获项的 `IGraphicsCaptureItemInterop::CreateForMonitor` 在早期 1809 补丁中存在兼容性问题；
  2. `GraphicsCaptureSession.IsCursorCaptureEnabled`（控制是否包含鼠标光标）直到 **Windows 10 2004 (Build 19041)** 才引入！在 1809 上无法关闭系统合成光标；
  3. `GraphicsCaptureSession.IsBorderRequired`（关闭录制黄框）直到 **Windows 10 2104 / Win11** 才引入！在 1809 上使用 WGC 会在屏幕四周强制显示刺眼的黄色边框。
* **工程对策（强制执行）**：
  * **全版本统一使用 [`IDXGIOutputDuplication` (Desktop Duplication API)](https://learn.microsoft.com/en-us/windows/win32/direct3ddxgi/desktop-dup-api)**。该 API 自 Windows 8 (DXGI 1.2) 起即为成熟标准，在 Windows 10 1809 上无任何黄色边框、原生分离桌面画面与鼠标光标，且提供脏矩形元数据。

### 3.3 陷阱三：UI 框架与运行时依赖陷阱（为何弃用 WebView2 / WinUI 3 Unpackaged）
* **风险描述**：
  1. **WebView2 缺失**：Windows 10 1809（特别是 LTSC 2019）默认**未预装** Microsoft Edge WebView2 Runtime。若采用 Tauri 或 WebView2 混合 UI，用户首次运行需额外下载安装上百 MB 的运行时。
  2. **.NET 版本支持**：[.NET Framework 4.8.1 不支持 Windows 10 1809](https://learn.microsoft.com/en-us/answers/questions/1461810/net-framework-is-not-supported-on-this-operating-s)（1809 最高仅支持 .NET Framework 4.8）；而现代跨平台的 **[.NET 8 (LTS) 官方明确支持 Windows 10 1809 (x64/x86/Arm64)](https://learn.microsoft.com/en-us/dotnet/core/install/windows)**。
  3. **DWM 窗口圆角与云母材质 API**：`DwmSetWindowAttribute` 的 `DWMWA_WINDOW_CORNER_PREFERENCE (33)` 与 `DWMWA_SYSTEMBACKDROP_TYPE (38)` 仅在 Windows 11 (Build 22000 / 22621) 可用。
* **工程对策（强制执行）**：
  1. 采用 **.NET 8 + WPF** 构建中文配置与状态界面，并在客户端全屏显示时使用 `airscreen-core.dll` 内的纯 Win32 `HWND` + DXGI Flip SwapChain 窗口。
  2. 对窗口视觉美化属性通过 `RtlGetVersion` 判断 OS Build：仅当 `dwBuildNumber >= 22000` 时调用 Win11 圆角/Mica API；在 Windows 10 1809~22H2 上使用 WPF 内置自定义无边框圆角阴影样式，确保视觉体验一致且永不报错。

### 3.4 陷阱四：DPI 感知与多显示器缩放兼容性
* **风险描述**：主力主机可能是 `1920×1080 (100% DPI)` 或 `3840×2160 (200% DPI)`，而 Surface Go 是 10 英寸 `1800×1200` 高分小屏（Windows 默认推荐 **150% DPI**）。若程序未声明 Per-Monitor DPI Aware V2，跨屏或全屏渲染时会被系统进行位图拉伸，导致副屏文字严重发糊！
* **工程对策（强制执行）**：
  * 在应用程序清单（`app.manifest`）中显式声明 **`PerMonitorV2` DPI 感知**（`DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2` 自 Windows 10 1703 引入，1809 原生支持）：
    ```xml
    <application xmlns="urn:schemas-microsoft-com:asm.v3">
      <windowsSettings>
        <dpiAwareness xmlns="http://schemas.microsoft.com/SMI/2016/WindowsSettings">PerMonitorV2, PerMonitor</dpiAwareness>
      </windowsSettings>
    </application>
    ```
  * 在 `app.manifest` 中同时添加 Windows 10 1809 (`10.0.17763.0`) 至 Windows 11 的 `<maxversiontested>` 兼容声明（参见 [Microsoft Learn: Use the Windows App SDK runtime / Application Manifests](https://learn.microsoft.com/en-us/windows/apps/windows-app-sdk/use-windows-app-sdk-run-time)）。

---

## 4. Surface Go 全系家族硬件解码与渲染兼容性评估

| 设备型号 | CPU 型号 | GPU 型号 | 物理屏幕分辨率 | H.264 硬件解码 (D3D11VA) | HEVC (H.265) 硬解 (备选) | 推荐工作模式 |
| :--- | :--- | :--- | :--- | :--- | :--- | :--- |
| **Surface Go (第 1 代)** | Pentium Gold 4415Y | Intel HD Graphics 615 (Gen9.5) | `1800 × 1200` (3:2) | **硬件全加速** (High Profile L5.1, 4K60) | 支持 (Main / Main10) | **原生 `1800×1200@60fps` (150% DPI)** 或省电档 `1350×900@60fps` (100% DPI) |
| **Surface Go 2** | Pentium 4425Y / Core m3-8100Y | Intel UHD Graphics 615 (Gen9.5) | `1920 × 1280` (3:2) | **硬件全加速** (High Profile L5.1, 4K60) | 支持 (Main / Main10) | **原生 `1920×1280@60fps` (150% DPI)** 或省电档 `1440×960@60fps` |
| **Surface Go 3** | Pentium 6500Y / Core i3-10100Y | Intel UHD Graphics 615 (Gen9.5) | `1920 × 1280` (3:2) | **硬件全加速** (High Profile L5.1, 4K60) | 支持 (Main / Main10) | **原生 `1920×1280@60fps` (150% DPI)** |
| **Surface Go 4** | Intel Processor N200 | Intel UHD Graphics (Gen12 Xe) | `1920 × 1280` (3:2) | **硬件全加速** (High Profile L5.2, 8K) | 支持 (含 AV1 硬解) | **原生 `1920×1280@60fps` (150% DPI)** |
| **其他普通 Windows 笔记本/平板** | Intel Core / AMD Ryzen / Qualcomm Snapdragon | 任意支持 DX11 的核显/独显 | `1920 × 1080` 等 | **硬件全加速**（附带 MFT 软解保底） | 视硬件而定（第一版统一使用 H.264 保证 100% 互通） | 自动读取接收端 `GetMonitorInfoW` 原生分辨率匹配 |

> **关键注意事项（Windows 10 S Mode）**：[Surface Go 出厂默认可能处于 Windows 10/11 S Mode](https://www.notebookcheck.net/Microsoft-Surface-Go-Pentium-64GB-eMMC-Tablet-Review.336420.0.html)（仅允许运行 Microsoft Store 应用）。在产品文档与首次运行检测中，需提示用户若处于 S Mode 请在系统设置中免费切换为标准 Windows 10/11 Home/Pro 模式以运行桌面程序。
