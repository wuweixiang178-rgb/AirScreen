# AirScreen 视频采集、编码、传输、解码与渲染全流程设计 (VIDEO_PIPELINE.md)

## 1. 端到端延迟预算分解 (Latency Budget)

为在 `1800×1200 @ 60fps` 下将端到端总延迟（Glass-to-Glass Latency）控制在 **16ms（有线）~ 25ms（5GHz Wi-Fi）** 以内，我们对管线每个阶段制定了严格的毫秒级预算：

| 阶段序号 | 管线环节 | 所在端与硬件单元 | 目标耗时 (有线) | 目标耗时 (5GHz Wi-Fi) | 核心低延迟技术手段 |
| :--- | :--- | :--- | :--- | :--- | :--- |
| **Stage 1** | 虚拟屏合成与采集 (`AcquireNextFrame`) | Host GPU (DWM / DXGI) | `0.4 ~ 0.8 ms` | `0.4 ~ 0.8 ms` | 事件驱动唤醒 + `IDXGIOutputDuplication` 零拷贝纹理获取 |
| **Stage 2** | 色彩空间转换 (`BGRA32 -> NV12`) | Host GPU (`ID3D11VideoProcessor`) | `0.3 ~ 0.6 ms` | `0.3 ~ 0.6 ms` | GPU 专用视频处理器硬件 Blt，禁止 CPU 参与 `libswscale` |
| **Stage 3** | H.264 硬件编码 (`MFT ProcessInput/Output`) | Host GPU (NVENC / QSV / AMF) | `2.5 ~ 4.5 ms` | `2.5 ~ 4.5 ms` | 开启 `CODECAPI_AVLowLatencyMode`、0 B帧、Slice 级并行、VRAM 直通 |
| **Stage 4** | 网络分片发送、传输与接收组装 | Host NIC -> Router -> Surface Go NIC | `0.6 ~ 1.5 ms` | `2.5 ~ 8.0 ms` | UDP 无阻塞分片、零帧排队缓冲（收齐单帧最后一个包立即触发解码） |
| **Stage 5** | H.264 硬件解码 (`D3D11VA MFT`) | Surface Go GPU (Intel HD 615) | `1.5 ~ 2.5 ms` | `1.5 ~ 2.5 ms` | 开启 `CODECAPI_AVLowLatencyMode` 绕过 DPB 重排序缓冲、输出 D3D11 纹理 |
| **Stage 6** | 渲染上屏与独立翻转 (`Flip SwapChain`) | Surface Go GPU -> PixelSense 面板 | `1.0 ~ 4.0 ms` | `1.0 ~ 4.0 ms` | `DXGI_SWAP_EFFECT_FLIP_DISCARD` + `WaitableObject` (MaxFrameLatency=1) |
| **总计** | **端到端视频画面延迟** | **Host DWM -> Client Screen** | **6.3 ~ 13.9 ms** | **8.2 ~ 20.4 ms** | 全程 0 次 CPU 像素拷贝，队列深度严格限制为 1 |
| **旁路** | **独立硬件光标通道延迟** | Host DXGI Pointer -> UDP -> Client Overlay | **1.5 ~ 3.5 ms** | **3.0 ~ 9.0 ms** | 绕过视频编解码器，坐标包仅 32 字节，以 120Hz 高频直接更新图层 |

---

## 2. 主机端采集模块详细设计 (`Host.CaptureEngine`)

### 2.1 虚拟显示器枚举与目标绑定
当 `Host.DriverManager` 插入虚拟显示器并调用 `SetDisplayConfig` 激活扩展桌面后，采集引擎执行以下步骤定位目标输出：
1. 创建 `IDXGIFactory1`，遍历所有 `IDXGIAdapter1` 及其挂载的 `IDXGIOutput`。
2. 调用 `IDXGIOutput::GetDesc(&outputDesc)` 获取 `DXGI_OUTPUT_DESC`，通过 `outputDesc.DeviceName`（如 `\\.\DISPLAY2`）与 `QueryDisplayConfig` 查询到的虚拟显示器硬件标识（`ParsecVDA` / `PSCCDD0` 或 `AirScreenVDD`）进行精确匹配，确保只采集虚拟扩展屏，绝不误采主物理屏。
3. 将 `IDXGIOutput` 查询接口升级为 `IDXGIOutput1`（Windows 8+ 标准接口，Windows 10 1809 原生支持；若系统支持 DXGI 1.5 则可选升级为 `IDXGIOutput5::DuplicateOutput1`）。

### 2.2 多 GPU（核显 + 独显）跨适配器架构难题与解决方案
这是 Windows 虚拟显示软件最核心的技术痛点之一（参见 [MttVDD Issue #43](https://github.com/VirtualDrivers/Virtual-Display-Driver/issues/43) 与 [Electron Issue #22364](https://github.com/electron/electron/issues/22364)）：
* **问题本质**：在双显卡笔记本（如 Intel UHD 核显 + NVIDIA RTX 独显，Optimus 架构）上，IddCx 虚拟显示器会被系统绑定到某一个渲染适配器 `RenderAdapterLuid`（在 IddCx 1.4+ 中可通过 [`IddCxAdapterSetRenderAdapter`](https://learn.microsoft.com/en-us/windows-hardware/drivers/display/iddcx1.4-updates-for-console-and-remote-idds) 优选）。`IDXGIOutput1::DuplicateOutput(pDevice, ...)` **硬性要求传入的 `pDevice` 必须创建在挂载该虚拟显示器的同一个 `IDXGIAdapter1` 上**，否则立即返回 `DXGI_ERROR_UNSUPPORTED` 或 `E_INVALIDARG`。
* **工程解决方案**：
  1. **同卡零拷贝主路径（首选，占比 > 90%）**：我们在该虚拟显示器所属的 `IDXGIAdapter1` 上创建采集与编码共用的 `ID3D11Device`（开启 `D3D11_CREATE_DEVICE_VIDEO_SUPPORT | D3D11_CREATE_DEVICE_BGRA_SUPPORT`，并开启 `ID3D10Multithread::SetMultithreadProtected(TRUE)`）。此时无论是 Intel 核显（QuickSync）还是 NVIDIA/AMD 独显（NVENC/AMF），均直接在同一个 GPU 设备上完成 `DuplicateOutput -> VideoProcessorBlt -> MFT H.264 硬编码`，**完全不需要跨卡拷贝**！
  2. **跨卡共享纹理路径（次选，当用户强制指定另一张显卡编码时）**：在采集 GPU 上创建带 `D3D11_RESOURCE_MISC_SHARED_NTHANDLE | D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX` 标志的中转纹理，通过 `IDXGIResource1::CreateSharedHandle` 与编码 GPU 的 `ID3D11Device1::OpenSharedResource1` 共享，由 PCIe DMA 完成跨卡传输。
  3. **自适应渲染显卡绑定**：在 Windows 10 1903+ (IddCx 1.4+) 上，自研驱动通过运行时宏 `IDD_IS_FUNCTION_AVAILABLE(IddCxAdapterSetRenderAdapter)` 将虚拟显示器直接绑定至系统主高性能 GPU，从根源上消除跨卡问题。

### 2.3 帧采集循环、脏矩形优化与静态帧跳过
采集线程通过 `AvSetMmThreadCharacteristicsW(L"Pro Audio", &taskIndex)` 提升至 MMCSS 实时调度优先级：
1. 调用 `pDeskDupl->AcquireNextFrame(16, &frameInfo, &pDesktopResource)`（超时设为 16ms 即 60Hz 周期）。
2. **静态画面零编码优化（Zero-Change Optimization）**：
   * 检查 `frameInfo.LastPresentTime.QuadPart == 0`（表示桌面像素自上一帧以来未发生任何变化）：
     * 若仅 `frameInfo.LastMouseUpdateTime.QuadPart != 0`（仅鼠标移动，桌面画面静止），则**只提取鼠标坐标并通过 UDP 光标通道立即发送**，**跳过视频编码**！这在阅读文档或代码时可将无线网络流量降至接近 `0 Kbps`，并将 Surface Go 功耗降至最低。
     * 若连续 500ms 画面完全静止，编码器每隔 500ms 发送一帧低 QP 质量刷新帧（Quality Refresh Frame），确保即使之前的 P 帧有任何微小量化损失也能迅速变成无损锐利文字。
3. **脏矩形（Dirty Rects）拷贝优化**：
   * 当 `frameInfo.TotalMetadataBufferSize > 0` 时，调用 `GetFrameMoveRects` 与 `GetFrameDirtyRects`。
   * 若脏矩形面积之和小于全屏面积的 40%，使用 `ID3D11DeviceContext::CopySubresourceRegion` 仅将发生变化的矩形区域从 `pDesktopResource` 更新到持久化的桌面画布纹理 `m_pCanvasTexture` 中，大幅节省 GPU 显存带宽；否则直接执行全纹理 `CopyResource`。
4. **立即释放桌面帧**：拷贝指令提交至 GPU 命令队列后，立即调用 `pDeskDupl->ReleaseFrame()`，绝不阻塞 DWM 合成下一帧。

### 2.4 `DXGI_ERROR_ACCESS_LOST` 自动恢复机制
当发生分辨率切换、显示器旋转、UAC 弹窗（Secure Desktop 切换）或显卡驱动重置（TDR）时，`AcquireNextFrame` 会返回 `DXGI_ERROR_ACCESS_LOST`（参见 [MttVDD Issue #399](https://github.com/VirtualDrivers/Virtual-Display-Driver/issues/399)）。
* **恢复状态机**：捕获该错误后，立即销毁当前 `IDXGIOutputDuplication` 实例，等待 50ms 后重新调用 `DuplicateOutput`；若返回 `E_ACCESSDENIED`（说明当前处于 UAC 安全桌面或锁屏界面），采集线程进入 200ms 轮询等待并向客户端发送“主机处于安全桌面/锁屏状态”状态码，待用户退出 UAC 后自动无缝恢复采集与编码器分辨率。

---

## 3. 色彩转换与 GPU 硬件编码详细设计 (`Host.VideoEncoder`)

### 3.1 GPU 硬件色彩空间转换 (`BGRA32 -> NV12`)
`IDXGIOutputDuplication` 输出的纹理格式恒为 [`DXGI_FORMAT_B8G8R8A8_UNORM`](https://learn.microsoft.com/en-us/windows/win32/direct3ddxgi/desktop-dup-api)，而所有硬件 H.264 编码器（NVENC/QSV/AMF）原生要求输入格式为 `DXGI_FORMAT_NV12`（YUV 4:2:0）。
* 使用 [`ID3D11VideoDevice::CreateVideoProcessorEnumerator`](https://learn.microsoft.com/en-us/windows/win32/api/d3d11/nf-d3d11-id3d11videocontext-videoprocessorblt) 与 `ID3D11VideoDevice::CreateVideoProcessor`：
  * 输入配置：`DXGI_FORMAT_B8G8R8A8_UNORM`，色彩空间 `RGB_FULL_G22_NONE_P709`（sRGB）；
  * 输出配置：预先分配的 3 个环形缓冲 `ID3D11Texture2D`（格式 `DXGI_FORMAT_NV12`，绑定标志 `D3D11_BIND_RENDER_TARGET | D3D11_BIND_VIDEO_ENCODER`，色彩空间 `YCBCR_STUDIO_G22_LEFT_P709` 即 Rec.709）；
  * 调用 `pVideoContext->VideoProcessorBlt(pProcessor, pOutputView, frameIdx, 1, &stream)` 在 GPU 内部极速完成 RGB 到 NV12 转换（以及可选的分辨率缩放，例如将 `1800×1200` 缩放至 `1350×900`）。

### 3.2 Media Foundation 硬件 H.264 MFT 零拷贝配置
遵循微软官方 [H.264 Video Encoder 文档](https://learn.microsoft.com/en-us/windows/win32/medfound/h-264-video-encoder) 与 [Direct3D-Aware MFTs 规范](https://learn.microsoft.com/en-us/windows/win32/medfound/direct3d-aware-mfts)：
1. **硬件编码器枚举**：
   * 调用 `MFTEnumEx(MFT_CATEGORY_VIDEO_ENCODER, MFT_ENUM_FLAG_HARDWARE | MFT_ENUM_FLAG_ASYNCMFT | MFT_ENUM_FLAG_SORTANDFILTER, &inputType, &outputType, &ppActivate, &count)`。
   * 通过设置 `MFT_ENUM_HARDWARE_VENDOR_ID_Attribute` 或匹配 Adapter LUID，确保激活与采集 D3D11 设备属于同一块 GPU 的硬件 MFT（如 `NVIDIA H.264 Encoder MFT`、`Intel® Quick Sync Video H.264 Encoder MFT` 或 `AMDh264Encoder`）。
2. **解锁异步 MFT 与绑定 D3D11 设备管理器**：
   * 硬件 MFT 均为异步 MFT（Asynchronous MFT），必须先在其 `IMFAttributes` 上设置 `MF_TRANSFORM_ASYNC_UNLOCK = TRUE`；
   * 调用 `MFCreateDXGIDeviceManager(&resetToken, &pDXGIManager)` 并关联 `pDXGIManager->ResetDevice(pD3D11Device, resetToken)`；
   * 发送消息 `pEncoderMFT->ProcessMessage(MFT_MESSAGE_SET_D3D_MANAGER, reinterpret_cast<ULONG_PTR>(pDXGIManager.Get()))`。
3. **低延迟编码参数调优（`ICodecAPI`）**：
   * `CODECAPI_AVLowLatencyMode = VARIANT_TRUE`（强制开启单帧 Slice 级低延迟模式，关闭多帧排队）；
   * `CODECAPI_AVEncMPVDefaultBPictureCount = 0`（**严禁生成 B 帧**，消除编码与解码端的双向参考帧等待延迟）；
   * `CODECAPI_AVEncMPVGOPSize = 120`（2 秒一个常规 IDR 帧，配合网络丢包按需触发 `CODECAPI_AVEncVideoForceKeyFrame = 1`）；
   * `CODECAPI_AVEncCommonRateControlMode = eAVEncCommonRateControlMode_PeakConstrainedVBR`（或 `CBR`），平均码率默认设为 `15,000,000` (15 Mbps @ 1800×1200)，峰值码率 `25,000,000`，VBV 缓冲区大小设为 `Bitrate / 10` 以抑制突发帧体积；
   * `CODECAPI_AVEncCommonQualityVsSpeed = 20`（偏向极致编码速度，降低单帧编码耗时）；
   * 输出类型 Profile 设为 `eAVEncH264VProfile_High`（或 `Main`），启用 CABAC 以提升文字边缘清晰度。
4. **零拷贝输入提交**：
   * 使用 `MFCreateDXGISurfaceBuffer(__uuidof(ID3D11Texture2D), pNV12Texture.Get(), 0, FALSE, &pMediaBuffer)` 将 GPU 显存中的 NV12 纹理直接包装为 `IMFSample` 送入 `ProcessInput`，全程无 CPU 内存复制。

---

## 4. 接收端 Surface Go 硬件解码与低延迟渲染 (`Client.VideoDecoder` & `Renderer`)

### 4.1 Surface Go (Intel HD Graphics 615) 解码能力与调优
根据对 [Surface Go (Pentium Gold 4415Y + HD Graphics 615)](https://www.notebookcheck.net/Microsoft-Surface-Go-Pentium-64GB-eMMC-Tablet-Review.336420.0.html) 的硬件调研：
* Intel HD Graphics 615 属于 Kaby Lake Gen9.5 架构，内置完整的固定功能硬件媒体引擎（MFD - Multi-Format Codec Engine），原生支持 **H.264 High Profile @ Level 5.1 硬件加速解码（D3D11VA / DXVA2）**，最高支持 4K@60fps。
* **消除 H.264 解码器内部重排序缓存延迟（关键！）**：
  * 标准 H.264 解码器默认会缓冲 4~8 帧以应对可能存在的 B 帧重排序（DPB Reordering），这在 60fps 下会凭空增加 **66~133ms** 的严重延迟！
  * **解决方案**：
    1. 在创建 [Media Foundation H.264 Video Decoder (`CLSID_CMSH264DecoderMFT`)](https://learn.microsoft.com/en-us/windows/win32/medfound/h-264-video-decoder) 后，在设置输入/输出媒体类型之前，获取其 `IMFAttributes` 或 `ICodecAPI`，**必须设置 `CODECAPI_AVLowLatencyMode = TRUE`（属性 GUID `{9c27891a-ed7a-40e1-88e8-b22727a024ee}`）**。
    2. 主机端编码器输出的 SPS（Sequence Parameter Set）NALU 中若未携带 VUI `max_num_reorder_frames = 0` 比特流限制标志，我们在主机端发送 SPS 时通过轻量级 Bitstream Filter 自动注入 `bitstream_restriction_flag = 1` 且 `max_num_reorder_frames = 0`。这双管齐下可强制 Intel HD 615 硬件解码器执行**“进一帧、立即出一帧（Zero-Frame Output Delay）”**！

### 4.2 零拷贝 D3D11VA 硬解输出
1. 接收端创建开启了 `D3D11_CREATE_DEVICE_VIDEO_SUPPORT | D3D11_CREATE_DEVICE_BGRA_SUPPORT` 的 `ID3D11Device`，并通过 `MFCreateDXGIDeviceManager` 绑定至解码器 MFT（发送 [`MFT_MESSAGE_SET_D3D_MANAGER`](https://learn.microsoft.com/en-us/windows/win32/medfound/mft-message-set-d3d-manager)）。
2. 解码器检测到 `MF_SA_D3D11_AWARE = TRUE` 后，會在 GPU 显存中分配 `DXGI_FORMAT_NV12` 纹理数组（Texture2D Array）。
3. 当收到完整一帧 H.264 NALU 并调用 `ProcessInput` 与 `ProcessOutput` 后，从输出的 `IMFSample` 中通过 `IMFMediaBuffer::QueryInterface(IID_PPV_ARGS(&pDXGIBuffer))` 调用 `pDXGIBuffer->GetResource(IID_PPV_ARGS(&pDecodedTexture))` 和 `pDXGIBuffer->GetSubresourceIndex(&subresourceIdx)`，直接拿到驻留在 Intel HD 615 显存中的解码后图像！

### 4.3 超低延迟 DXGI Flip Model 渲染管线
遵循微软官方 [For best performance, use DXGI flip model](https://learn.microsoft.com/en-us/windows/win32/direct3ddxgi/for-best-performance--use-dxgi-flip-model) 指南：
1. **交换链创建参数**：
   * 调用 `IDXGIFactory2::CreateSwapChainForHwnd`：
     * `Format = DXGI_FORMAT_B8G8R8A8_UNORM`；
     * `BufferCount = 2`（双缓冲）；
     * `SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD`（启用直接翻转/反向合成模式）；
     * `Flags = DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT | DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING`（通过 `IDXGIFactory5::CheckFeatureSupport` 检测系统是否支持 `ALLOW_TEARING`）。
2. **最大帧延迟设为 1**：
   * 将交换链查询为 `IDXGISwapChain2`，调用 `pSwapChain2->SetMaximumFrameLatency(1)` 并获取 `GetFrameLatencyWaitableObject()`，将 DWM 合成排队延迟压至极限的 1 帧以内。
3. **NV12 -> BGRA 上屏与比例保持缩放**：
   * 使用 `ID3D11VideoContext::VideoProcessorBlt`（或预编译的 15 行 HLSL BT.709 NV12->RGB Pixel Shader + 双线性/Lanczos 采样器）将解码器输出的 `pDecodedTexture[subresourceIdx]` 直接绘制到 SwapChain 的 `BackBuffer`。
   * 若主机发来的是 `1800×1200`（或 `1920×1280`），与 Surface Go 物理屏幕实现 **1:1 像素点对点无损映射（Pixel-Perfect 1:1 Mapping）**，文字锐利度堪比原生显示器！
4. **立即呈现（Immediate Present）**：
   * 调用 `pSwapChain1->Present1(0, DXGI_PRESENT_ALLOW_TEARING, &presentParams)`（若开启无撕裂模式则使用 `SyncInterval = 1` 配合 WaitableObject），画面立即送往 Surface Go 屏幕控制器。
