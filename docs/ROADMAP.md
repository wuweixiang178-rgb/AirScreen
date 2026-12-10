# AirScreen 分阶段开发路线图 (ROADMAP.md)

为确保技术方案稳扎稳打、及早暴露并化解最核心的跨 GPU 采集、驱动兼容性与硬件低延迟解码风险，项目严格划分为 **4 个阶段（Phase 0 ~ Phase 3）** 推进。

---

## 阶段 0：核心技术原型验证阶段 (Phase 0 — Technical PoC & De-risking)

> **阶段目标**：在不编写复杂 UI 的前提下，通过 4 个独立的命令行最小原型（CLI Prototypes）验证最核心的技术难点。**所有原型验证通过后方可进入大规模并行开发。**

* **里程碑 M0.1：虚拟显示驱动动态插拔与 100ms 看门狗原型 (`poc-driver-cli`)**
  * 验证 `nefconw.exe` 静默安装驱动流程；
  * 验证通过 IOCTL 动态插入 1 块 `1800×1200@60Hz` 虚拟显示器并调用 `SetDisplayConfig` 设为扩展模式；
  * 验证直接按 `Ctrl+C` 强杀 CLI 进程后，虚拟显示器能否在 **1.0 秒内自动从系统中消失**；
  * 验证在 Windows 10 1809 (Build 17763) 虚拟机上的加载兼容性。
* **里程碑 M0.2：DXGI 零拷贝采集 + D3D11 NV12 转换 + MFT 硬件 H.264 编码原型 (`poc-capture-encode`)**
  * 验证定位虚拟显示器 `IDXGIOutput1`（含双显卡笔记本核显/独显识别）；
  * 验证 `IDXGIOutputDuplication` -> `ID3D11VideoProcessorBlt (BGRA->NV12)` -> `Media Foundation H.264 Hardware MFT` 全 GPU 显存管线；
  * 实测输出单帧编码耗时（要求 `< 5ms`）及生成的 `.h264` 裸流文件是否严格为 `Zero-B-Frame`（仅含 I/P 帧）。
* **里程碑 M0.3：Surface Go (HD 615) 零帧缓冲硬件解码与 Flip 渲染原型 (`poc-client-decode`)**
  * 验证开启 `CODECAPI_AVLowLatencyMode = TRUE` 与注入 SPS `max_num_reorder_frames = 0` 后，Media Foundation H.264 解码器是否实现 **“进 1 帧立即出 1 帧（0 帧排队延迟）”**；
  * 验证在 Surface Go 上硬解 `1800×1200@60fps` 并通过 `DXGI_SWAP_EFFECT_FLIP_DISCARD` 渲染时的 CPU/GPU 占用率与帧耗时。
* **里程碑 M0.4：UDP 低延迟视频分片与独立光标环回传输原型 (`poc-net-loopback`)**
  * 将 M0.2 与 M0.3 通过 UDP 套接字串联，在局域网双机上跑通第一帧实时画面与独立硬件光标。

---

## 阶段 1：第一版最小可行产品 (Phase 1 — V1.0 MVP Core Loop)

> **阶段目标**：完成四大模块的代码合并，交付具备完整中文 UI、支持 Wi-Fi 与有线连接、支持设备自动发现与手动 IP 连接的 V1.0 MVP 版本。

* **里程碑 M1.1：C++20 核心引擎库 (`airscreen-core.dll`) 封装**
  * 实现 `API_CONTRACTS.md` 中定义的全部接口（`Host.DriverManager`, `Host.CaptureEngine`, `Host.VideoEncoder`, `Client.VideoPipeline`, `Common.NetworkEngine`）；
  * 导出标准 C ABI 接口（`airscreen_core_capi.h`），完成 C++ 单元测试与单机 Loopback 集成测试。
* **里程碑 M1.2：局域网设备发现与控制信道状态机**
  * 实现全网口 UDP 广播发现、接收端原生分辨率自动上报（自动识别 Surface Go `1800×1200` / `1920×1280`）；
  * 实现 TCP 控制通道握手、分辨率协商与心跳检测。
* **里程碑 M1.3：中文现代化桌面 UI (`AirScreen.App.exe`)**
  * 基于 .NET 8 + WPF 实现主机端与接收端中文界面；
  * 主机端：驱动状态一键检测/安装卡片、附近可用副屏列表、手动 IP 连接输入框、分辨率/帧率/码率/屏幕方位快捷选择器；
  * 接收端：等待连接状态页、无边框全屏渲染画布、顶部下滑悬浮控制栏、快捷键（`Ctrl+Alt+Shift+I` 统计面板、`Ctrl+Alt+Shift+Q` 退出全屏）。

---

## 阶段 2：低延迟强化、抗弱网与有线/无线无缝切换 (Phase 2 — Stability & Ultra-Low Latency)

> **阶段目标**：针对复杂无线环境与极端系统事件进行工程加固，达到生产级稳定性。

* **里程碑 M2.1：NACK 微秒级重传与按需 IDR 恢复机制**
  * 实现主机端 512 槽位 UDP 分片环形缓存与接收端缺失分片位图检测（`PKT_NACK_REQ`）；
  * 实现分片等待超时（12ms）丢弃与 `PKT_PLI_IDR_REQ` 关键帧瞬时恢复。
* **里程碑 M2.2：静态画面零编码优化与脏矩形增量合成**
  * 实现桌面无变化时降频至 0~2fps + 500ms 质量刷新帧，同时保持 120Hz 独立硬件光标传输。
* **里程碑 M2.3：有线/无线双路径自动优选与断线 5 秒保活重连**
  * 实现多网卡评分（USB4 P2P / 有线 LAN > 5GHz Wi-Fi）与运行期热迁移（`CTRL_PATH_MIGRATE`）；
  * 实现网络闪断时主机端保留虚拟显示器 5 秒缓冲期并后台自动重连。
* **里程碑 M2.4：系统级边缘场景加固**
  * 完善 UAC 安全桌面切换、锁屏恢复、主机/接收端睡眠唤醒（`WM_POWERBROADCAST`）、双显卡笔记本跨 Adapter 共享纹理回退。

---

## 阶段 3：安装部署体验与 USB-C 进阶扩展 (Phase 3 — Packaging & V2.0 Extensions)

> **阶段目标**：降低普通用户安装门槛，探索更多连接形态。

* **里程碑 M3.1：一键安装包与防火墙自动化配置**
  * 使用 Inno Setup 制作单文件中文安装程序，自动配置 Windows Defender 防火墙入站规则（放行 `UDP/TCP 47890-47891`）并静默部署虚拟显示驱动。
* **里程碑 M3.2：USB-C 高速直连引导与 USB Bridge 扩展（可选迭代）**
  * 在 UI 中内置“有线极速模式向导”（自动识别 USB-C 千兆网卡直连 `169.254.x.x` 与 USB4/雷电直连虚拟网卡）；
  * 视需求扩展基于 WinUSB 的 USB 3.0 Host-to-Host Bridge 线缆传输插件。
