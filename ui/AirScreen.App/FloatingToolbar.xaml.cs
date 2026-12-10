using System;
using System.Collections.Generic;
using System.Diagnostics;
using System.Runtime.InteropServices;
using System.Threading.Tasks;
using System.Windows;
using System.Windows.Controls;
using System.Windows.Input;
using System.Windows.Interop;
using System.Windows.Threading;
using AirScreen.App.Interop;
using AirScreen.App.Services;

namespace AirScreen.App;

/// <summary>
/// 悬浮快捷工作台（v1.2.7）：支持「展开工作台 / 顶部迷你胶囊」双形态切换，
/// 内置多屏高频实用功能：一键找回鼠标（Ctrl+Alt+M）、将活动窗口移至副屏、
/// 一键归拢副屏所有窗口回主屏、三大低延迟/高清场景预设，以及实时全链路遥测。
/// </summary>
public partial class FloatingToolbar : Window
{
    public event Action<AirScreenWorkMode>? WorkModeSelected;
    public event Action<int, uint>? QualityApplied;
    private bool _suppressToggleEvents;
    private bool _isCompactPill;
    private AirScreenDisplayPosition _currentPosition = AirScreenDisplayPosition.Right;
    private uint _peerNativeWidth;
    private uint _peerNativeHeight;
    private IntPtr _lastExternalForegroundHwnd = IntPtr.Zero;
    private readonly DispatcherTimer _fgTrackTimer;

    #region Win32 Multi-Monitor & Window Management Interop

    [StructLayout(LayoutKind.Sequential)]
    private struct RECT
    {
        public int Left, Top, Right, Bottom;
        public int Width => Right - Left;
        public int Height => Bottom - Top;
    }

    [StructLayout(LayoutKind.Sequential, CharSet = CharSet.Auto)]
    private struct MONITORINFO
    {
        public int cbSize;
        public RECT rcMonitor;
        public RECT rcWork;
        public uint dwFlags;
    }

    private const uint MONITORINFOF_PRIMARY = 0x00000001;
    private const uint SWP_NOZORDER = 0x0004;
    private const uint SWP_NOACTIVATE = 0x0010;
    private const uint SWP_SHOWWINDOW = 0x0040;
    private const int SW_RESTORE = 9;
    private const int SW_SHOWMAXIMIZED = 3;
    private const int GWL_STYLE = -16;
    private const uint WS_VISIBLE = 0x10000000;
    private const uint WS_CAPTION = 0x00C00000;

    private delegate bool MonitorEnumProc(IntPtr hMonitor, IntPtr hdcMonitor, ref RECT lprcMonitor, IntPtr dwData);
    private delegate bool EnumWindowsProc(IntPtr hWnd, IntPtr lParam);

    [DllImport("user32.dll")]
    private static extern bool SetCursorPos(int x, int y);

    [DllImport("user32.dll")]
    private static extern IntPtr GetForegroundWindow();

    [DllImport("user32.dll")]
    private static extern uint GetWindowThreadProcessId(IntPtr hWnd, out uint lpdwProcessId);

    [DllImport("user32.dll")]
    private static extern bool IsWindowVisible(IntPtr hWnd);

    [DllImport("user32.dll")]
    private static extern bool IsIconic(IntPtr hWnd);

    [DllImport("user32.dll")]
    private static extern bool IsZoomed(IntPtr hWnd);

    [DllImport("user32.dll")]
    private static extern bool GetWindowRect(IntPtr hWnd, out RECT lpRect);

    [DllImport("user32.dll")]
    private static extern bool SetWindowPos(IntPtr hWnd, IntPtr hWndInsertAfter, int X, int Y, int cx, int cy, uint uFlags);

    [DllImport("user32.dll")]
    private static extern bool ShowWindow(IntPtr hWnd, int nCmdShow);

    [DllImport("user32.dll")]
    private static extern int GetWindowLong(IntPtr hWnd, int nIndex);

    [DllImport("user32.dll")]
    private static extern int GetWindowTextLength(IntPtr hWnd);

    [DllImport("user32.dll")]
    private static extern bool EnumWindows(EnumWindowsProc lpEnumFunc, IntPtr lParam);

    [DllImport("user32.dll")]
    private static extern bool EnumDisplayMonitors(IntPtr hdc, IntPtr lprcClip, MonitorEnumProc lpfnEnum, IntPtr dwData);

    [DllImport("user32.dll", CharSet = CharSet.Auto)]
    private static extern bool GetMonitorInfo(IntPtr hMonitor, ref MONITORINFO lpmi);

    #endregion

    public FloatingToolbar()
    {
        InitializeComponent();
        UpdateBitrateLabel();
        UpdateScaleLabel();
        CmbResolution.SelectionChanged += (_, _) => UpdateScaleLabel();
        Loaded += (_, _) => ClampIntoWorkArea();

        // Track the last active external application window so clicking "➔ 窗口移至副屏" on our
        // toolbar knows which window the user was just interacting with!
        _fgTrackTimer = new DispatcherTimer { Interval = TimeSpan.FromMilliseconds(250) };
        _fgTrackTimer.Tick += (_, _) => TrackLastExternalForegroundWindow();
        _fgTrackTimer.Start();
        Closed += (_, _) => _fgTrackTimer.Stop();
    }

    private void TrackLastExternalForegroundWindow()
    {
        IntPtr fg = GetForegroundWindow();
        if (fg == IntPtr.Zero || !IsWindowVisible(fg)) return;
        GetWindowThreadProcessId(fg, out uint pid);
        if (pid == (uint)Environment.ProcessId) return;

        int style = GetWindowLong(fg, GWL_STYLE);
        if (((uint)style & WS_CAPTION) == 0) return;
        if (GetWindowTextLength(fg) <= 0) return;

        _lastExternalForegroundHwnd = fg;
    }

    /// <summary>将鼠标指针立即召回主屏幕正中心（供工具栏按钮和 Ctrl+Alt+M 全局快捷键调用）。</summary>
    public static void SummonCursorToPrimaryScreenCenter()
    {
        var (_, primaryWork, _) = QueryMonitors();
        int cx = primaryWork.Left + primaryWork.Width / 2;
        int cy = primaryWork.Top + primaryWork.Height / 2;
        if (cx <= 0 && cy <= 0)
        {
            cx = (int)(SystemParameters.PrimaryScreenWidth / 2);
            cy = (int)(SystemParameters.PrimaryScreenHeight / 2);
        }
        SetCursorPos(cx, cy);
    }

    private static (RECT primaryMon, RECT primaryWork, List<RECT> secondaryWorks) QueryMonitors()
    {
        RECT primaryMon = new() { Left = 0, Top = 0, Right = 1920, Bottom = 1080 };
        RECT primaryWork = new() { Left = 0, Top = 0, Right = 1920, Bottom = 1040 };
        var secondaryWorks = new List<RECT>();

        EnumDisplayMonitors(IntPtr.Zero, IntPtr.Zero, (IntPtr hMon, IntPtr hdc, ref RECT rc, IntPtr data) =>
        {
            var mi = new MONITORINFO { cbSize = Marshal.SizeOf<MONITORINFO>() };
            if (GetMonitorInfo(hMon, ref mi))
            {
                if ((mi.dwFlags & MONITORINFOF_PRIMARY) != 0)
                {
                    primaryMon = mi.rcMonitor;
                    primaryWork = mi.rcWork;
                }
                else
                {
                    secondaryWorks.Add(mi.rcWork);
                }
            }
            return true;
        }, IntPtr.Zero);

        return (primaryMon, primaryWork, secondaryWorks);
    }

    private void SummonCursor_Click(object sender, RoutedEventArgs e)
    {
        try { NativeCore.AirScreen_HostRecallCursorFromRemote(); } catch { }
        SummonCursorToPrimaryScreenCenter();
        TxtStatus.Text = "已将鼠标指针召回主显示器中心 (快捷键 Ctrl+Alt+M)";
    }

    private void SendWindowToSub_Click(object sender, RoutedEventArgs e)
    {
        var (_, _, secondaryWorks) = QueryMonitors();
        if (secondaryWorks.Count == 0)
        {
            TxtStatus.Text = "当前未检测到扩展副屏，请先连接并扩展桌面";
            return;
        }
        if (_lastExternalForegroundHwnd == IntPtr.Zero || !IsWindowVisible(_lastExternalForegroundHwnd))
        {
            TxtStatus.Text = "请先点击一下需要移动的目标窗口，再点「窗口移至副屏」";
            return;
        }

        RECT targetWork = secondaryWorks[0];
        bool wasMax = IsZoomed(_lastExternalForegroundHwnd);
        if (wasMax || IsIconic(_lastExternalForegroundHwnd))
        {
            ShowWindow(_lastExternalForegroundHwnd, SW_RESTORE);
        }

        GetWindowRect(_lastExternalForegroundHwnd, out RECT winRect);
        int w = Math.Min(Math.Max(640, winRect.Width), Math.Max(640, targetWork.Width - 40));
        int h = Math.Min(Math.Max(420, winRect.Height), Math.Max(420, targetWork.Height - 40));
        int newX = targetWork.Left + (targetWork.Width - w) / 2;
        int newY = targetWork.Top + (targetWork.Height - h) / 2;

        SetWindowPos(_lastExternalForegroundHwnd, IntPtr.Zero, newX, newY, w, h, SWP_NOZORDER | SWP_SHOWWINDOW);
        if (wasMax)
        {
            ShowWindow(_lastExternalForegroundHwnd, SW_SHOWMAXIMIZED);
        }
        TxtStatus.Text = "已将活动窗口传送至扩展副屏";
    }

    private void GatherWindows_Click(object sender, RoutedEventArgs e)
    {
        var (primaryMon, primaryWork, _) = QueryMonitors();
        uint selfPid = (uint)Environment.ProcessId;
        int movedCount = 0;

        EnumWindows((hWnd, lParam) =>
        {
            if (!IsWindowVisible(hWnd) || IsIconic(hWnd)) return true;
            GetWindowThreadProcessId(hWnd, out uint pid);
            if (pid == selfPid) return true;

            int style = GetWindowLong(hWnd, GWL_STYLE);
            if (((uint)style & WS_VISIBLE) == 0 || ((uint)style & WS_CAPTION) == 0) return true;
            if (GetWindowTextLength(hWnd) <= 0) return true;

            if (!GetWindowRect(hWnd, out RECT rc)) return true;
            int centerX = rc.Left + rc.Width / 2;
            int centerY = rc.Top + rc.Height / 2;

            bool insidePrimary = centerX >= primaryMon.Left && centerX < primaryMon.Right &&
                                 centerY >= primaryMon.Top && centerY < primaryMon.Bottom;
            if (!insidePrimary)
            {
                bool wasMax = IsZoomed(hWnd);
                if (wasMax) ShowWindow(hWnd, SW_RESTORE);

                int w = Math.Min(Math.Max(640, rc.Width), Math.Max(640, primaryWork.Width - 80));
                int h = Math.Min(Math.Max(420, rc.Height), Math.Max(420, primaryWork.Height - 80));
                int offset = (movedCount % 5) * 28;
                int newX = primaryWork.Left + Math.Max(20, (primaryWork.Width - w) / 2 + offset);
                int newY = primaryWork.Top + Math.Max(20, (primaryWork.Height - h) / 2 + offset);

                SetWindowPos(hWnd, IntPtr.Zero, newX, newY, w, h, SWP_NOZORDER | SWP_NOACTIVATE | SWP_SHOWWINDOW);
                movedCount++;
            }
            return true;
        }, IntPtr.Zero);

        TxtStatus.Text = movedCount > 0
            ? $"已将副屏上的 {movedCount} 个窗口一键归拢回主显示器"
            : "当前副屏上没有需要归拢的应用窗口";
    }

    private void ToggleCollapse_Click(object sender, RoutedEventArgs e)
    {
        _isCompactPill = !_isCompactPill;
        MiniPillBorder.Visibility = _isCompactPill ? Visibility.Visible : Visibility.Collapsed;
        ExpandedWorkbenchBorder.Visibility = _isCompactPill ? Visibility.Collapsed : Visibility.Visible;
        Dispatcher.BeginInvoke(ClampIntoWorkArea, DispatcherPriority.Loaded);
    }

    private void PresetFast_Click(object sender, RoutedEventArgs e)
    {
        SldScale.Value = 80;
        SldBitrate.Value = 15000;
        Apply_Click(sender, e);
    }

    private void PresetText_Click(object sender, RoutedEventArgs e)
    {
        SldScale.Value = 100;
        SldBitrate.Value = 20000;
        Apply_Click(sender, e);
    }

    private void PresetUltra_Click(object sender, RoutedEventArgs e)
    {
        SldScale.Value = 100;
        SldBitrate.Value = 35000;
        Apply_Click(sender, e);
    }

    /// <summary>会话状态由主窗口推送进来，用于禁用/启用按钮并提示原因。</summary>
    public void SetSessionActive(bool active, string? detail)
    {
        BtnApply.IsEnabled = active;
        BtnStop.IsEnabled = active;
        BtnExtend.IsEnabled = true;
        BtnClone.IsEnabled = true;
        BtnMouseShare.IsEnabled = true;
        BtnPresetFast.IsEnabled = active;
        BtnPresetText.IsEnabled = active;
        BtnPresetUltra.IsEnabled = active;
        CmbResolution.IsEnabled = active;
        SldBitrate.IsEnabled = active;
        SldScale.IsEnabled = active;

        TxtStatus.Text = active
            ? (string.IsNullOrWhiteSpace(detail) ? "会话运行中，可切换模式与调参" : detail!)
            : "未连接会话，请在主窗口发起连接";
    }

    /// <summary>主机每 500ms 推送一次遥测。</summary>
    public void UpdateTelemetry(AirScreenTelemetry tel)
    {
        TxtLatCap.Text = FormatMs(tel.CaptureTimeMs);
        TxtLatEnc.Text = FormatMs(tel.EncodeTimeMs);
        TxtLatRtt.Text = FormatMs(tel.NetworkRttMs);
        TxtLatDec.Text = FormatMs(tel.DecodeTimeMs);
        TxtLatRen.Text = FormatMs(tel.RenderTimeMs);
        TxtLatE2E.Text = FormatMs(tel.EstimatedE2EMs);
        TxtLatencyFps.Text = tel.RenderFps > 0.5f ? $"{tel.RenderFps:F1} FPS" : "— FPS";
        TxtLatBitrate.Text = tel.BitrateKbps > 0
            ? $"{tel.BitrateKbps / 1000.0:F1} Mbps"
            : "— Mbps";
        if (string.Equals(tel.GpuEncoderName, "Mouse without Borders", StringComparison.Ordinal))
        {
            TxtPillTelemetry.Text = tel.NetworkRttMs > 0.01f
                ? $" · 键鼠共享 · {tel.NetworkRttMs:F1} ms"
                : " · 键鼠共享";
        }
        else
        {
            TxtPillTelemetry.Text = tel.RenderFps > 0.5f
                ? $" · {tel.RenderFps:F0} FPS · {tel.EstimatedE2EMs:F1} ms"
                : " · 待命";
        }
    }

    private static string FormatMs(float ms) => ms > 0.05f ? $"{ms:F1} ms" : "— ms";

    /// <summary>主窗口把当前配置同步到工具栏，避免两处控件显示不一致。</summary>
    public void SyncFrom(
        int resolutionIndex,
        uint bitrateKbps,
        AirScreenWorkMode workMode,
        AirScreenDisplayPosition position,
        uint peerNativeWidth = 0,
        uint peerNativeHeight = 0)
    {
        _suppressToggleEvents = true;
        try
        {
            _currentPosition = position;
            _peerNativeWidth = peerNativeWidth;
            _peerNativeHeight = peerNativeHeight;
            if (CmbResolution.Items.Count > 0 && CmbResolution.Items[0] is ComboBoxItem autoItem)
            {
                autoItem.Content = DisplayPresets.FormatCompactLabel(0, peerNativeWidth, peerNativeHeight);
            }
            CmbResolution.SelectedIndex = Math.Clamp(resolutionIndex, 0, DisplayPresets.All.Count - 1);
            SldBitrate.Value = Math.Clamp(bitrateKbps, 4000u, 50000u);
            BtnExtend.IsChecked = (workMode == AirScreenWorkMode.Extend);
            BtnClone.IsChecked = (workMode == AirScreenWorkMode.Mirror);
            BtnMouseShare.IsChecked = (workMode == AirScreenWorkMode.MouseShare);
            UpdateBitrateLabel();
            UpdateScaleLabel();
        }
        finally
        {
            _suppressToggleEvents = false;
        }
    }

    private void ClampIntoWorkArea()
    {
        var area = SystemParameters.WorkArea;
        if (double.IsNaN(Left) || Left < area.Left || Left > area.Right - ActualWidth)
        {
            Left = area.Right - ActualWidth - 28;
        }
        if (double.IsNaN(Top) || Top < area.Top || Top > area.Bottom - ActualHeight)
        {
            Top = area.Top + 48;
        }
    }

    private void Header_MouseLeftButtonDown(object sender, MouseButtonEventArgs e)
    {
        if (e.ClickCount == 2)
        {
            ToggleCollapse_Click(sender, e);
            return;
        }
        if (e.ButtonState == MouseButtonState.Pressed)
        {
            try { DragMove(); } catch (InvalidOperationException) { }
        }
    }

    private void Close_Click(object sender, RoutedEventArgs e) => Hide();

    private void SldBitrate_ValueChanged(object sender, RoutedPropertyChangedEventArgs<double> e)
    {
        if (TxtBitrate != null)
        {
            UpdateBitrateLabel();
        }
    }

    private void UpdateBitrateLabel() =>
        TxtBitrate.Text = $"{Math.Round(SldBitrate.Value / 1000.0):0} Mbps";

    private void SldScale_ValueChanged(object sender, RoutedPropertyChangedEventArgs<double> e) => UpdateScaleLabel();

    private void UpdateScaleLabel()
    {
        if (TxtScale == null) return;
        var mode = ScaledMode();
        TxtScale.Text = $"{mode.Width}×{mode.Height} ({(int)Math.Round(SldScale.Value)}%)";
    }

    private void Extend_Click(object sender, RoutedEventArgs e)
    {
        if (_suppressToggleEvents) return;
        SelectWorkMode(AirScreenWorkMode.Extend);
    }

    private void Clone_Click(object sender, RoutedEventArgs e)
    {
        if (_suppressToggleEvents) return;
        SelectWorkMode(AirScreenWorkMode.Mirror);
    }

    private void MouseShare_Click(object sender, RoutedEventArgs e)
    {
        if (_suppressToggleEvents) return;
        SelectWorkMode(AirScreenWorkMode.MouseShare);
    }

    private void SelectWorkMode(AirScreenWorkMode mode)
    {
        _suppressToggleEvents = true;
        BtnExtend.IsChecked = (mode == AirScreenWorkMode.Extend);
        BtnClone.IsChecked = (mode == AirScreenWorkMode.Mirror);
        BtnMouseShare.IsChecked = (mode == AirScreenWorkMode.MouseShare);
        _suppressToggleEvents = false;
        TxtStatus.Text = mode switch
        {
            AirScreenWorkMode.Mirror => "已选模式：复制屏幕（同屏镜像）",
            AirScreenWorkMode.MouseShare => "已选模式：鼠标共享（Mouse without Borders）",
            _ => "已选模式：拓展屏幕（独立桌面）"
        };
        WorkModeSelected?.Invoke(mode);
    }

    private void Apply_Click(object sender, RoutedEventArgs e)
    {
        var mode = BuildMode();
        uint bitrate = (uint)Math.Round(SldBitrate.Value);
        try
        {
            int rc = NativeCore.AirScreen_HostUpdateDisplayMode(ref mode, bitrate);
            TxtStatus.Text = rc == 0
                ? $"正在切换为 {mode.Width}×{mode.Height} @ {bitrate / 1000} Mbps…"
                : $"应用失败 (返回码 {rc})，请确认扩展会话仍然活动";
            if (rc == 0)
            {
                QualityApplied?.Invoke(CmbResolution.SelectedIndex, bitrate);
            }
        }
        catch (DllNotFoundException)
        {
            TxtStatus.Text = "未找到 airscreen-core.dll";
        }
    }

    private AirScreenDisplayMode BuildMode() => ScaledMode();

    private AirScreenDisplayMode ScaledMode()
    {
        (uint baseW, uint baseH, uint dpi) = BaseResolution();
        double scale = Math.Clamp(SldScale?.Value ?? 100.0, 50.0, 100.0) / 100.0;
        uint w = RoundEven((uint)Math.Round(baseW * scale));
        uint h = RoundEven((uint)Math.Round(baseH * scale));
        return new AirScreenDisplayMode
        {
            Width = w,
            Height = h,
            RefreshHz = 60,
            DpiScalePercent = dpi,
            Position = _currentPosition
        };
    }

    private static uint RoundEven(uint v) => Math.Max(320u, (v + 1u) & ~1u);

    private (uint w, uint h, uint dpi) BaseResolution() =>
        DisplayPresets.ResolveResolution(CmbResolution.SelectedIndex, _peerNativeWidth, _peerNativeHeight);

    private void Stop_Click(object sender, RoutedEventArgs e)
    {
        try
        {
            int rc = NativeCore.AirScreen_HostStopSession();
            TxtStatus.Text = rc == 0 ? "已停止扩展并回收虚拟显示器" : $"停止失败 (返回码 {rc})";
            if (rc == 0)
            {
                SetSessionActive(false, null);
            }
        }
        catch (DllNotFoundException)
        {
            TxtStatus.Text = "未找到 airscreen-core.dll";
        }
    }
}
