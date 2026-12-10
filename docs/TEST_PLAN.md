# AirScreen 测试方案与验收标准 (TEST_PLAN.md)

## 1. 测试总体策略

AirScreen 涉及内核/UMDF 虚拟驱动、GPU D3D11/DXGI 图形管线、硬件视频编解码与实时网络传输，必须建立 **“四层递进式验证体系”**：
1. **L1 单元与组件隔离测试（Unit & Component Tests）**：无需安装虚拟显示驱动、无需第二台电脑，利用 Mock 接口单测协议分片组装、NACK 环形队列、EDID/模式配置解析、以及基于主物理屏的采集与硬件编解码闭环。
2. **L2 本机单机环回测试（Single-PC Loopback Integration Test）**：在同一台开发主机上同时启动 Host 与 Client（Client 以窗口模式运行并通过 `127.0.0.1` 连接），验证虚拟显示器创建、扩展桌面拖拽、画面同步与关闭回收全流程。
3. **L3 双机真实物理环境联调测试（Host PC + Surface Go Target Test）**：在真实 5GHz Wi-Fi 与千兆有线网络下，针对 Surface Go (Pentium 4415Y / HD 615) 进行延迟、帧率、CPU/GPU 占用与温升测试。
4. **L4 破坏性异常注入与兼容性回归测试（Chaos & Compatibility Test）**：在 Windows 10 1809 (Build 17763) 虚拟机/物理机、Windows 10 22H2、Windows 11 23H2/24H2 上测试拔网线、强杀进程、睡眠唤醒、UAC 安全桌面切换等极端场景。

---

## 2. 端到端延迟科学测量方案（禁止拍脑袋编造数据）

为确保延迟数据真实可信，我们规定两套标准化延迟测量方法：

### 2.1 软件高精度时钟打点法（Pipeline Stage Profiling）
在每一帧 `GpuFramePacket` 中写入 `QueryPerformanceCounter` 微秒时间戳：
* `T_capture`：`AcquireNextFrame` 返回时刻；
* `T_color_conv`：`VideoProcessorBlt (BGRA->NV12)` 完成时刻；
* `T_encode_out`：硬件 MFT `ProcessOutput` 输出 NALU 时刻；
* `T_net_rtt / 2`：通过 TCP/UDP 心跳测算的单向网络传输估算耗时；
* `T_decode_out`：Surface Go 硬件 MFT `ProcessOutput` 返回 NV12 纹理时刻；
* `T_present`：`IDXGISwapChain1::Present1` 返回时刻。
* **计算公式**：`Pipeline_Latency = (T_encode_out - T_capture) + (RTT / 2) + (T_present - T_net_recv)`，实时显示在 `Ctrl+Alt+Shift+I` 统计面板中。

### 2.2 物理光电/高速相机同框比对法（True Glass-to-Glass Test）
1. 在主机端运行一个极简毫秒计时器测试窗口（以 1000fps 刷新黑底白字毫秒计数 + 60Hz 移动竖线），将该窗口跨屏放置在主物理显示器与虚拟扩展屏交界处（一半在主屏，一半在 Surface Go 副屏）；
2. 使用手机 240fps 慢动作视频同时拍摄主机物理屏幕与 Surface Go 屏幕（连续拍摄 30 秒，抽取 50 张清晰帧）；
3. **读取两块屏幕上的毫秒数字差值**：`Delta_ms = T_Host_Monitor - T_Surface_Go`，计算平均值（Mean）、中位数（P50）与 99 分位数（P99）。

---

## 3. 核心测试用例矩阵

### 3.1 虚拟显示驱动与显示拓扑测试 (`DRIVER_SUITE`)

| 用例编号 | 测试场景 | 操作步骤 | 预期验收结果 |
| :--- | :--- | :--- | :--- |
| `DRV-01` | 驱动静默安装与状态检测 | 在未安装驱动的干净 Win10 1809 / Win11 系统上调用 `InstallDriver()` | 提权后 5 秒内完成安装，设备管理器“显示适配器”下无黄色感叹号，`QueryStatus()` 返回 `AS_OK`，无需重启电脑 |
| `DRV-02` | 动态插入与 Surface Go 3:2 分辨率生效 | 调用 `PlugAndConfigureDisplay(1800, 1200, 60, 150%, AS_POS_RIGHT)` | 500ms 内系统“显示设置”出现第 2 块独立显示器，模式为“扩展这些显示器”，分辨率精确为 `1800×1200@60Hz` |
| `DRV-03` | **进程被强杀防黑屏看门狗测试（关键！）** | 在扩展显示进行中，打开任务管理器直接 `End Task (TerminateProcess)` 强杀 `AirScreen.Host` 进程 | **在 1.0 ~ 1.5 秒内**，虚拟显示器被驱动内部看门狗自动拔出，原先拖到副屏的窗口 100% 自动回到主屏幕，绝不残留幽灵显示器 |
| `DRV-04` | 动态切换分辨率与方位 | 在会话运行中从 `1800×1200` 切换为 `1350×900`，并将方位从右侧改为左侧 | 虚拟显示器不拔出，画面在 1 秒内完成分辨率重配置与采集编码器热重启，鼠标从主屏左侧边缘可平滑穿入副屏 |
| `DRV-05` | 驱动干净卸载 | 调用 `UninstallDriver()` | 虚拟显示器拔出，设备管理器中虚拟显示适配器节点彻底消失，注册表自定义模式项清理干净 |

### 3.2 视频管线与 Surface Go 硬件解码测试 (`MEDIA_SUITE`)

| 用例编号 | 测试场景 | 操作步骤 | 预期验收结果 |
| :--- | :--- | :--- | :--- |
| `MED-01` | 零拷贝硬件编码与解码激活验证 | 启动会话并检查 `AirScreenTelemetry.gpu_encoder_name` 与解码器日志 | 主机显示使用硬件 MFT（NVENC/QSV/AMF）；Surface Go 显示激活 `Intel HD Graphics 615 D3D11VA` 硬解，单帧解码耗时 `≤ 3.0 ms` |
| `MED-02` | 文字清晰度与色彩还原测试 | 在副屏打开 VS Code 代码编辑器与白底黑字/红蓝字网页，对比 `1800×1200` 点对点显示效果 | 1:1 像素对齐无拉伸模糊，静止 500ms 后触发低 QP 刷新帧，文字边缘无明显压缩蚊噪 |
| `MED-03` | 60FPS 动态视频与窗口拖拽流畅度 | 在副屏全屏播放 60fps 测试视频并快速拖拽窗口 | 接收端 `render_fps` 稳定在 `58 ~ 60 FPS`，无撕裂、无积压延迟（停止拖动鼠标后画面立即静止，无惯性追赶现象） |
| `MED-04` | 静态画面零编码省电测试 | 保持副屏画面完全静止 10 秒，仅在副屏上移动鼠标光标 | 视频编码帧率降至 `0 ~ 2 FPS`，网络码率降至 `< 200 Kbps`，而鼠标光标仍以 `60~120Hz` 丝滑移动且形状随文本框自动切换 |
| `MED-05` | UAC 弹窗（安全桌面）自动恢复 | 在扩展过程中触发管理员 UAC 弹窗，停留 5 秒后点击“是”或“否” | UAC 期间 `CaptureNextFrame` 捕获 `E_ACCESSDENIED` 不崩溃；退出 UAC 后 **200ms 内**自动重建 `IDXGIOutputDuplication` 并恢复画面 |

### 3.3 网络传输、抗丢包与有线/无线切换测试 (`NET_SUITE`)

| 用例编号 | 测试场景 | 操作步骤 | 预期验收结果 |
| :--- | :--- | :--- | :--- |
| `NET-01` | 局域网自动发现与手动 IP 连接 | 在同一路由器 Wi-Fi 及网线直连 (`169.254.x.x`) 下启动两端 | 主机在 `< 2 秒` 内发现 Surface Go；关闭广播后通过手动输入 IP 仍能在 `< 1 秒` 内连接成功 |
| `NET-02` | 1%~3% 弱网丢包下的 NACK 与 PLI 恢复 | 使用 `clumsy` 网络损伤工具在主机端注入 2% 随机 UDP 丢包与 10ms 抖动 | 90% 以上单包丢失由 NACK 在 `< 5ms` 内重传补齐，画面无绿屏、无大面积马赛克崩溃，偶发重度丢包在 `< 100ms` 内通过 IDR 关键帧自愈 |
| `NET-03` | Wi-Fi 运行中热插拔有线网线（无缝路径迁移） | 先通过 Wi-Fi 建立扩展屏会话，随后插上 USB-C 千兆网线；稳定后再拔掉网线 | 插上网线 3 秒内自动迁移至有线 IP（延迟降至 `< 15ms`）；拔掉网线后在 5 秒缓冲期内自动切回 Wi-Fi，**期间虚拟显示器不拔出、副屏窗口不跳回主屏** |

---

## 4. MVP 阶段上线验收硬性标准 (Acceptance Criteria Checklist)

1. [ ] **真扩展验证**：无需插入任何物理 HDMI/DP 欺骗器，Windows 10 1809 和 Windows 11 均将虚拟屏识别为独立扩展显示器。
2. [ ] **Surface Go 性能达标**：在 Surface Go (Pentium Gold 4415Y / 4GB RAM) 上以 `1800×1200@60fps` 运行 30 分钟，CPU 平均占用率 **< 15%**，内存占用 **< 80MB**，无风扇降频卡顿。
3. [ ] **端到端延迟达标**：有线连接下总延迟 **≤ 18ms**，5GHz Wi-Fi 下总延迟 **≤ 30ms**，光标移动延迟 **≤ 15ms**。
4. [ ] **防黑屏安全达标**：无论正常退出、强杀进程还是拔掉电源/网线，绝不导致主屏幕黑屏或窗口遗失在无法访问的虚拟屏中。
5. [ ] **Windows 10 1809 实机验证**：在 Windows 10 Version 1809 (Build 17763) 环境下无需安装额外第三方大体积运行时即可正常启动、安装驱动并完成扩展投屏。
