using System;
using System.IO;
using System.Collections.ObjectModel;
using System.Linq;
using System.Net;
using System.Net.Sockets;
using System.Reflection;
using System.Runtime.InteropServices;
using System.Threading;
using System.Threading.Tasks;
using System.Windows;
using System.Windows.Controls;
using System.Windows.Input;
using System.Windows.Interop;
using System.Windows.Media;
using System.Windows.Media.Animation;
using System.Windows.Media.Imaging;
using System.Windows.Shell;
using AirScreen.App.Interop;
using AirScreen.App.Services;

namespace AirScreen.App;

public partial class MainWindow : Window
{
    private sealed record PeerEntry(string Ip, string DeviceName, uint NativeWidth, uint NativeHeight, string DisplayText);

    private AirScreenUserConfig _config = new();
    private readonly ObservableCollection<string> _discoveredPeers = new();
    private readonly System.Collections.Generic.List<PeerEntry> _peerEntries = new();
    private uint _selectedPeerWidth;
    private uint _selectedPeerHeight;
    private string _firstLocalIpv4 = "";
    private bool _nativeInitialized;
    private bool _isFullscreenClient;
    private FloatingToolbar? _toolbar;
    private bool _hostSessionActive;
    private bool _clientListeningActive;
    private AirScreenDisplayPosition _selectedPosition = AirScreenDisplayPosition.Right;
    private AirScreenWorkMode _selectedWorkMode = AirScreenWorkMode.Extend;
    private WindowChrome? _savedChrome;
    private DeviceHardwareInfo _deviceInfo = new("", "", "", "", false, "");
    private bool _hostDiscoveryStarted;
    private readonly AndroidAdbService _adbService = new();
    private readonly ClipboardSyncService _clipboardSync;
    private readonly SemaphoreSlim _peerDiscoveredSignal = new(0, 1);
    private CancellationTokenSource? _bootAutoConnectCts;
    private bool _suppressUiEvents;

    private const int HotkeyIdSummonCursor = 0xA150;
    private const int HotkeyIdSummonCursorEsc = 0xA151;
    private const uint ModAlt = 0x0001;
    private const uint ModControl = 0x0002;
    private const uint VkM = 0x4D;
    private const uint VkEscape = 0x1B;

    private const int DwmwaWindowCornerPreference = 33;
    private const int DwmwcpDoNotRound = 1;
    private const int DwmwcpRound = 2;

    [DllImport("user32.dll")]
    private static extern bool RegisterHotKey(IntPtr hWnd, int id, uint fsModifiers, uint vk);

    [DllImport("user32.dll")]
    private static extern bool UnregisterHotKey(IntPtr hWnd, int id);

    [DllImport("user32.dll")]
    private static extern int GetSystemMetrics(int nIndex);

    private const int SM_CXSCREEN = 0;
    private const int SM_CYSCREEN = 1;

    [DllImport("dwmapi.dll")]
    private static extern int DwmSetWindowAttribute(IntPtr hwnd, int dwAttribute, ref int pvAttribute, int cbAttribute);

    private readonly OnDeviceDiscoveredDelegate _onDiscoveredCallback;
    private readonly OnSessionStateChangedDelegate _onStateChangedCallback;
    private readonly OnTelemetryUpdatedDelegate _onTelemetryCallback;

    public MainWindow()
    {
        InitializeComponent();
        _clipboardSync = new ClipboardSyncService(Dispatcher);
        DiscoveredDevicesList.ItemsSource = _discoveredPeers;

        _onDiscoveredCallback = OnNativeDeviceDiscovered;
        _onStateChangedCallback = OnNativeSessionStateChanged;
        _onTelemetryCallback = OnNativeTelemetryUpdated;

        Loaded += MainWindow_Loaded;
        Closed += MainWindow_Closed;
        StateChanged += (_, _) =>
        {
            if (!_isFullscreenClient)
            {
                ConsoleRootGrid.Margin = WindowState == WindowState.Maximized
                    ? new Thickness(7)
                    : new Thickness(0);
            }
            UpdateWindowMaximizeGlyph();
        };

        if (Environment.GetCommandLineArgs().Any(a => string.Equals(a, "--toolbar", StringComparison.OrdinalIgnoreCase)))
        {
            Loaded += (_, _) => ShowToolbar(syncFromMainWindow: true);
        }
    }

    private void MainWindow_Loaded(object sender, RoutedEventArgs e)
    {
        _config = ConfigService.Load();
        bool isDark = string.Equals(_config.ThemeMode, "Dark", StringComparison.OrdinalIgnoreCase);
        App.ApplyAppleTheme(isDark);
        UpdateThemeToggleGlyph(isDark);

        _suppressUiEvents = true;
        TxtTargetIp.Text = _config.LastConnectedIp;
        TxtTargetIpPlaceholder.Visibility = string.IsNullOrWhiteSpace(TxtTargetIp.Text)
            ? Visibility.Visible : Visibility.Collapsed;
        TxtClientDeviceName.Text = string.IsNullOrWhiteSpace(_config.CustomDeviceName)
            ? (Environment.MachineName + "-副屏") : _config.CustomDeviceName;
        CmbResolution.SelectedIndex = Math.Clamp(_config.PresetResolutionIndex, 0, DisplayPresets.All.Count - 1);
        CmbBitrate.SelectedIndex = BitrateToComboIndex(_config.TargetBitrateKbps);
        SldKmSensitivity.Value = Math.Clamp(_config.KmSensitivity, 0.5, 2.5);
        SldKmEdgeThreshold.Value = Math.Clamp(_config.KmEdgeThresholdPx, 8, 80);
        TxtKmSensitivity.Text = $"{SldKmSensitivity.Value:F1}×";
        TxtKmEdgeThreshold.Text = $"{(int)SldKmEdgeThreshold.Value} px";
        ChkClipboardSync.IsChecked = _config.KmClipboardSync;
        ApplyAndroidTargetUi(string.Equals(_config.KmTargetType, "Android", StringComparison.OrdinalIgnoreCase), _config.AndroidPreferUsb);
        _suppressUiEvents = false;
        RefreshResolutionAutoLabel();

        SetSelectedPosition(_config.DisplayPosition);
        SetSelectedWorkMode(_config.WorkMode);

        string ver = Assembly.GetExecutingAssembly().GetName().Version?.ToString(3) ?? "1.6.1";
        VersionBadgeText.Text = ver;
        Title = $"AirScreen {ver}";

        bool simulateSurface = Environment.GetCommandLineArgs()
            .Any(a => string.Equals(a, "--simulate-surface", StringComparison.OrdinalIgnoreCase));
        _deviceInfo = DeviceIdentityService.DetectCurrentDevice(simulateSurface);

        PopulateLocalClientNetworkInfo();
        ApplyDwmWindowCorners(round: true);
        UpdateWindowMaximizeGlyph();

        try
        {
            IntPtr hwnd = new WindowInteropHelper(this).Handle;
            HwndSource.FromHwnd(hwnd)?.AddHook(WndProc);
            RegisterHotKey(hwnd, HotkeyIdSummonCursor, ModControl | ModAlt, VkM);
            RegisterHotKey(hwnd, HotkeyIdSummonCursorEsc, ModControl | ModAlt, VkEscape);
            _clipboardSync.AttachWindow(hwnd);
        }
        catch
        {
        }

        try
        {
            int rc = NativeCore.AirScreen_Initialize(LogFilePath());
            _nativeInitialized = (rc == 0);
            if (_nativeInitialized)
            {
                NativeCore.AirScreen_HostConfigureKmShare((float)SldKmSensitivity.Value, (int)SldKmEdgeThreshold.Value);
            }
            RefreshDriverStatus();
        }
        catch (DllNotFoundException)
        {
            UpdateDriverVisualState(false, "未找到 airscreen-core.dll", "请先运行构建脚本生成原生引擎");
        }

        bool preferClient;
        if (string.Equals(_config.RoleMode, "Client", StringComparison.OrdinalIgnoreCase))
        {
            preferClient = true;
        }
        else if (string.Equals(_config.RoleMode, "Host", StringComparison.OrdinalIgnoreCase))
        {
            preferClient = false;
        }
        else
        {
            preferClient = _deviceInfo.IsSurface;
        }

        if (preferClient)
        {
            ApplyClientRoleView(isAutoDetectedSurface: _deviceInfo.IsSurface && string.IsNullOrEmpty(_config.RoleMode));
        }
        else
        {
            ApplyHostRoleView();
        }

        bool regEnabled = AutoStartService.IsRegistered();
        if (regEnabled)
        {
            AutoStartService.RefreshPathIfRegistered();
            if (!_config.AutoStartEnabled)
            {
                _config.AutoStartEnabled = true;
                ConfigService.Save(_config);
            }
        }
        SyncAutoStartUi();

        bool launchedByAutoStart = Environment.GetCommandLineArgs()
            .Any(a => string.Equals(a, "--autostart", StringComparison.OrdinalIgnoreCase));
        bool forceOnboarding = Environment.GetCommandLineArgs()
            .Any(a => string.Equals(a, "--onboarding", StringComparison.OrdinalIgnoreCase));
        bool skipOnboarding = Environment.GetCommandLineArgs()
            .Any(a => string.Equals(a, "--skip-onboarding", StringComparison.OrdinalIgnoreCase))
            || launchedByAutoStart;

        if (launchedByAutoStart && _config.AutoStartMinimized)
        {
            WindowState = WindowState.Minimized;
        }

        string[] cmdArgs = Environment.GetCommandLineArgs();
        string? captureDir = null;
        for (int idx = 0; idx < cmdArgs.Length - 1; idx++)
        {
            if (string.Equals(cmdArgs[idx], "--capture-ui", StringComparison.OrdinalIgnoreCase))
            {
                captureDir = cmdArgs[idx + 1];
                break;
            }
        }

        if (!string.IsNullOrWhiteSpace(captureDir))
        {
            string outDir = captureDir!;
            Dispatcher.BeginInvoke(() => _ = CaptureAllUiSnapshotsAsync(outDir),
                System.Windows.Threading.DispatcherPriority.Loaded);
        }
        else if (forceOnboarding || (!_config.OnboardingCompleted && !skipOnboarding))
        {
            Dispatcher.BeginInvoke(() => OpenOnboardingGuide(isFirstRun: true),
                System.Windows.Threading.DispatcherPriority.Loaded);
        }
        else if (launchedByAutoStart && _config.AutoStartEnabled)
        {
            Dispatcher.BeginInvoke(() => StartBootAutoLaunch(preferClient),
                System.Windows.Threading.DispatcherPriority.Loaded);
        }
    }

    private void MainWindow_Closed(object? sender, EventArgs e)
    {
        CancelBootAutoLaunch();
        _peerDiscoveredSignal.Dispose();
        try
        {
            IntPtr hwnd = new WindowInteropHelper(this).Handle;
            if (hwnd != IntPtr.Zero)
            {
                UnregisterHotKey(hwnd, HotkeyIdSummonCursor);
                UnregisterHotKey(hwnd, HotkeyIdSummonCursorEsc);
            }
        }
        catch
        {
        }
        _clipboardSync.Dispose();
        _adbService.Dispose();
        _toolbar?.Close();
    }

    private void ApplyDwmWindowCorners(bool round)
    {
        try
        {
            IntPtr hwnd = new WindowInteropHelper(this).Handle;
            if (hwnd != IntPtr.Zero)
            {
                int pref = round ? DwmwcpRound : DwmwcpDoNotRound;
                DwmSetWindowAttribute(hwnd, DwmwaWindowCornerPreference, ref pref, sizeof(int));
            }
        }
        catch
        {
        }
    }

    private IntPtr WndProc(IntPtr hwnd, int msg, IntPtr wParam, IntPtr lParam, ref bool handled)
    {
        const int WM_HOTKEY = 0x0312;
        if (msg == WM_HOTKEY && (wParam.ToInt32() == HotkeyIdSummonCursor || wParam.ToInt32() == HotkeyIdSummonCursorEsc))
        {
            if (_nativeInitialized)
            {
                NativeCore.AirScreen_HostRecallCursorFromRemote();
            }
            FloatingToolbar.SummonCursorToPrimaryScreenCenter();
            handled = true;
        }
        else if (msg == ClipboardSyncService.WmClipboardUpdate)
        {
            _clipboardSync.OnLocalClipboardChanged();
        }
        return IntPtr.Zero;
    }

    private static string LogFilePath()
    {
        string dir = Path.Combine(
            Environment.GetFolderPath(Environment.SpecialFolder.LocalApplicationData), "AirScreen");
        Directory.CreateDirectory(dir);
        string path = Path.Combine(dir, "airscreen.log");
        try
        {
            var info = new FileInfo(path);
            if (info.Exists && info.Length > 8 * 1024 * 1024)
            {
                File.Delete(path);
            }
        }
        catch (IOException)
        {
        }
        return path;
    }

    private void BtnWinClose_Click(object sender, RoutedEventArgs e) => Close();

    private void BtnWinMin_Click(object sender, RoutedEventArgs e) => WindowState = WindowState.Minimized;

    private void BtnWinMax_Click(object sender, RoutedEventArgs e) =>
        WindowState = WindowState == WindowState.Maximized ? WindowState.Normal : WindowState.Maximized;

    private void UpdateWindowMaximizeGlyph()
    {
        if (WinMaxIcon == null || BtnWinMax == null) return;
        if (WindowState == WindowState.Maximized)
        {
            WinMaxIcon.Data = Geometry.Parse("M2.5,0.5 L9.5,0.5 L9.5,7.5 L7.5,7.5 M0.5,2.5 L7.5,2.5 L7.5,9.5 L0.5,9.5 Z");
            BtnWinMax.ToolTip = "向下还原";
        }
        else
        {
            WinMaxIcon.Data = Geometry.Parse("M0.5,0.5 L9.5,0.5 L9.5,9.5 L0.5,9.5 Z");
            BtnWinMax.ToolTip = "最大化";
        }
    }

    private void BtnToggleTheme_Click(object sender, RoutedEventArgs e)
    {
        bool nextDark = !App.IsDarkTheme;
        App.ApplyAppleTheme(nextDark);
        UpdateThemeToggleGlyph(nextDark);
        _config.ThemeMode = nextDark ? "Dark" : "Light";
        ConfigService.Save(_config);
    }

    private void UpdateThemeToggleGlyph(bool isDark)
    {
        ThemeToggleIcon.Data = Geometry.Parse(isDark
            ? "M8,2 L8,3.5 M8,12.5 L8,14 M2,8 L3.5,8 M12.5,8 L14,8 M3.8,3.8 L4.9,4.9 M11.1,11.1 L12.2,12.2 M12.2,3.8 L11.1,4.9 M4.9,11.1 L3.8,12.2 M8,5 A3,3 0 1,0 8,11 A3,3 0 1,0 8,5 Z"
            : "M8,2 A6,6 0 1,0 14,10 A4.5,4.5 0 1,1 8,2 Z");
    }

    private void SetSelectedWorkMode(AirScreenWorkMode mode)
    {
        _selectedWorkMode = mode;
        SegModeExtend.IsChecked = (mode == AirScreenWorkMode.Extend);
        SegModeMirror.IsChecked = (mode == AirScreenWorkMode.Mirror);
        SegModeMouseShare.IsChecked = (mode == AirScreenWorkMode.MouseShare);

        if (mode == AirScreenWorkMode.Extend)
        {
            ArrangementEdgePanel.Visibility = Visibility.Visible;
            ArrangementEdgeLabel.Text = "排列方位";
            ArrangementSecondaryText.Text = "副屏";
            VideoParamsPanel.Visibility = Visibility.Visible;
            MouseShareGuidePanel.Visibility = Visibility.Collapsed;
            BtnStartExtendText.Text = "开始拓展屏幕";
            BtnApplyLiveConfigText.Text = "应用更改";
            ModeFeatureBadgeText.Text = "拓展副屏";
            UpdateArrangementTilePosition(_selectedPosition);
        }
        else if (mode == AirScreenWorkMode.Mirror)
        {
            ArrangementEdgePanel.Visibility = Visibility.Collapsed;
            ArrangementSecondaryText.Text = "镜像";
            Grid.SetRow(ArrangementSecondaryTile, 1);
            Grid.SetColumn(ArrangementSecondaryTile, 2);
            VideoParamsPanel.Visibility = Visibility.Visible;
            MouseShareGuidePanel.Visibility = Visibility.Collapsed;
            BtnStartExtendText.Text = "开始复制屏幕";
            BtnApplyLiveConfigText.Text = "应用更改";
            ModeFeatureBadgeText.Text = "零驱动镜像";
        }
        else
        {
            bool isAndroidTarget = string.Equals(_config.KmTargetType, "Android", StringComparison.OrdinalIgnoreCase);
            ArrangementEdgePanel.Visibility = Visibility.Visible;
            ArrangementEdgeLabel.Text = "穿梭边缘";
            ArrangementSecondaryText.Text = isAndroidTarget ? "手机*" : "键鼠";
            VideoParamsPanel.Visibility = Visibility.Collapsed;
            MouseShareGuidePanel.Visibility = Visibility.Visible;
            BtnStartExtendText.Text = isAndroidTarget ? "体验手机穿梭" : "开启鼠标共享";
            BtnApplyLiveConfigText.Text = "应用边缘";
            ModeFeatureBadgeText.Text = isAndroidTarget ? "手机穿梭 · 实验性" : "跨屏键鼠";
            UpdateArrangementTilePosition(_selectedPosition);
            if (isAndroidTarget)
            {
                _ = RefreshAndroidPhonePreviewAsync();
            }
        }
    }

    private void WorkModeSeg_Click(object sender, RoutedEventArgs e)
    {
        CancelBootAutoLaunch();
        AirScreenWorkMode target = AirScreenWorkMode.Extend;
        if (sender == SegModeMirror) target = AirScreenWorkMode.Mirror;
        else if (sender == SegModeMouseShare) target = AirScreenWorkMode.MouseShare;

        SetSelectedWorkMode(target);
        _config.WorkMode = target;
        ConfigService.Save(_config);

        if (_hostSessionActive)
        {
            StartCurrentHostSession();
        }
        else
        {
            BuildSelectedDisplayMode(out uint bitrateKbps);
            _toolbar?.SyncFrom(CmbResolution.SelectedIndex, bitrateKbps, target, _selectedPosition, _selectedPeerWidth, _selectedPeerHeight);
        }
    }

    private void SetSelectedPosition(AirScreenDisplayPosition pos)
    {
        _selectedPosition = pos;
        SegPosLeft.IsChecked = (pos == AirScreenDisplayPosition.Left);
        SegPosRight.IsChecked = (pos == AirScreenDisplayPosition.Right);
        SegPosTop.IsChecked = (pos == AirScreenDisplayPosition.Top);
        SegPosBottom.IsChecked = (pos == AirScreenDisplayPosition.Bottom);
        if (_selectedWorkMode != AirScreenWorkMode.Mirror)
        {
            UpdateArrangementTilePosition(pos);
        }
    }

    private void UpdateArrangementTilePosition(AirScreenDisplayPosition pos)
    {
        (int row, int col) = pos switch
        {
            AirScreenDisplayPosition.Left => (1, 0),
            AirScreenDisplayPosition.Top => (0, 1),
            AirScreenDisplayPosition.Bottom => (2, 1),
            _ => (1, 2)
        };
        Grid.SetRow(ArrangementSecondaryTile, row);
        Grid.SetColumn(ArrangementSecondaryTile, col);
    }

    private void ArrangementPos_Click(object sender, RoutedEventArgs e)
    {
        if (sender == SegPosLeft) SetSelectedPosition(AirScreenDisplayPosition.Left);
        else if (sender == SegPosTop) SetSelectedPosition(AirScreenDisplayPosition.Top);
        else if (sender == SegPosBottom) SetSelectedPosition(AirScreenDisplayPosition.Bottom);
        else SetSelectedPosition(AirScreenDisplayPosition.Right);

        _config.DisplayPosition = _selectedPosition;
        ConfigService.Save(_config);
        BuildSelectedDisplayMode(out uint bitrateKbps);
        _toolbar?.SyncFrom(CmbResolution.SelectedIndex, bitrateKbps, _selectedWorkMode, _selectedPosition, _selectedPeerWidth, _selectedPeerHeight);
    }

    private static (uint w, uint h, uint dpiPercent) GetPhysicalPrimaryResolution()
    {
        int pw = GetSystemMetrics(SM_CXSCREEN);
        int ph = GetSystemMetrics(SM_CYSCREEN);
        double logicalW = SystemParameters.PrimaryScreenWidth;
        uint w = (pw >= 320) ? (uint)pw : (uint)Math.Round(logicalW > 0 ? logicalW : 1920);
        uint h = (ph >= 240) ? (uint)ph : (uint)Math.Round(SystemParameters.PrimaryScreenHeight > 0 ? SystemParameters.PrimaryScreenHeight : 1080);
        uint dpiPercent = (logicalW > 100) ? (uint)Math.Round((w / logicalW) * 100.0) : 100u;
        return (w, h, Math.Clamp(dpiPercent, 100u, 300u));
    }

    private void PopulateLocalClientNetworkInfo()
    {
        try
        {
            var ips = Dns.GetHostEntry(Dns.GetHostName())
                .AddressList
                .Where(a => a.AddressFamily == AddressFamily.InterNetwork && !IPAddress.IsLoopback(a))
                .Select(a => a.ToString())
                .ToList();

            _firstLocalIpv4 = ips.FirstOrDefault() ?? "";
            ClientLocalIpText.Text = ips.Count > 0
                ? $"{string.Join(" · ", ips)}  (端口 47890)"
                : "127.0.0.1 (未连接局域网)";
        }
        catch
        {
            _firstLocalIpv4 = "";
            ClientLocalIpText.Text = "未检测到可用网络";
        }

        (uint physW, uint physH, uint dpiPercent) = GetPhysicalPrimaryResolution();
        ClientNativeResText.Text = $"{physW} × {physH}  ({dpiPercent}% 系统缩放)";
    }

    private void UpdateDriverVisualState(bool healthy, string mainText, string? subText)
    {
        DriverStatusText.Text = mainText;
        if (string.IsNullOrWhiteSpace(subText))
        {
            DriverSubStatusText.Text = string.Empty;
            DriverSubStatusText.Visibility = Visibility.Collapsed;
        }
        else
        {
            DriverSubStatusText.Text = subText;
            DriverSubStatusText.Visibility = Visibility.Visible;
        }
        if (healthy)
        {
            DriverCheckBadge.SetResourceReference(Border.BackgroundProperty, "AccentGreen");
            DriverCheckGlyph.Text = "✓";
            DriverStatePill.SetResourceReference(Border.BackgroundProperty, "AccentGreenTint");
            DriverStateBadgeText.SetResourceReference(TextBlock.ForegroundProperty, "AccentGreenText");
            DriverStateBadgeText.Text = "已就绪";
        }
        else
        {
            DriverCheckBadge.SetResourceReference(Border.BackgroundProperty, "AccentAmber");
            DriverCheckGlyph.Text = "!";
            DriverStatePill.SetResourceReference(Border.BackgroundProperty, "AccentAmberTint");
            DriverStateBadgeText.SetResourceReference(TextBlock.ForegroundProperty, "AccentAmberText");
            DriverStateBadgeText.Text = "待安装";
        }
    }

    private void RefreshDriverStatus()
    {
        if (!_nativeInitialized) return;
        int rc = NativeCore.AirScreen_CheckDriverStatus(out int backend);
        if (rc == 0)
        {
            string backendName = backend == 2 ? "AirScreenIddCx" : "Parsec VDD";
            UpdateDriverVisualState(true, $"{backendName} 已就绪 · 支持拓展屏幕", null);
        }
        else if (!DeviceIdentityService.SupportsVirtualDisplayDriver)
        {
            UpdateDriverVisualState(
                false,
                "系统低于 Win10 1607 · 仅支持复制与键鼠",
                "拓展屏幕需 Windows 10 1607 及以上");
        }
        else
        {
            UpdateDriverVisualState(
                false,
                $"未检测到虚拟显示驱动 (状态码 {rc})",
                "拓展屏幕需安装驱动；复制与鼠标共享免驱可用");
        }
    }

    private static int BitrateToComboIndex(uint bitrateKbps)
    {
        if (bitrateKbps <= 10000u) return 0;
        if (bitrateKbps <= 20000u) return 1;
        if (bitrateKbps <= 35000u) return 2;
        return 3;
    }

    private AirScreenDisplayMode BuildSelectedDisplayMode(out uint bitrateKbps)
    {
        (uint w, uint h, uint dpi) = DisplayPresets.ResolveResolution(
            CmbResolution.SelectedIndex, _selectedPeerWidth, _selectedPeerHeight);

        bitrateKbps = CmbBitrate.SelectedIndex switch
        {
            0 => 8000u,
            1 => 15000u,
            2 => 25000u,
            _ => 45000u
        };

        return new AirScreenDisplayMode
        {
            Width = w,
            Height = h,
            RefreshHz = 60,
            DpiScalePercent = dpi,
            Position = _selectedPosition
        };
    }

    private void SetStatusCapsule(string headline, string tintKey, string dotKey, string textKey)
    {
        StatusHeadlineText.Text = headline;
        StatusCapsuleBorder.SetResourceReference(Border.BackgroundProperty, tintKey);
        StatusDotEllipse.SetResourceReference(System.Windows.Shapes.Shape.FillProperty, dotKey);
        StatusHeadlineText.SetResourceReference(TextBlock.ForegroundProperty, textKey);
    }

    private void EnsureHostDiscoveryStarted()
    {
        if (!_nativeInitialized || _hostDiscoveryStarted) return;
        NativeCore.AirScreen_HostStartDiscovery(_onDiscoveredCallback, _onStateChangedCallback, _onTelemetryCallback);
        _hostDiscoveryStarted = true;
    }

    private static void AnimateViewFadeIn(UIElement panel)
    {
        var anim = new DoubleAnimation(0.25, 1.0, TimeSpan.FromMilliseconds(180))
        {
            EasingFunction = new CubicEase { EasingMode = EasingMode.EaseInOut }
        };
        panel.BeginAnimation(OpacityProperty, anim);
    }

    private void ApplyHostRoleView()
    {
        BtnSwitchHostMode.IsChecked = true;
        BtnSwitchClientMode.IsChecked = false;
        HostModePanel.Visibility = Visibility.Visible;
        ClientModePanel.Visibility = Visibility.Collapsed;
        AnimateViewFadeIn(HostModePanel);
        SetStatusCapsule(
            _hostSessionActive ? "运行中" : "系统就绪",
            "AccentGreenTint", "AccentGreen", "AccentGreenText");
        StatusBannerText.Text = _hostSessionActive
            ? $"协同会话运行中 → {_config.LastConnectedIp}"
            : "选择模式并连接附近的 Windows 设备或手机";
        EnsureHostDiscoveryStarted();
    }

    private void ApplyClientRoleView(bool isAutoDetectedSurface)
    {
        BtnSwitchHostMode.IsChecked = false;
        BtnSwitchClientMode.IsChecked = true;
        HostModePanel.Visibility = Visibility.Collapsed;
        ClientModePanel.Visibility = Visibility.Visible;
        AnimateViewFadeIn(ClientModePanel);
        PopulateLocalClientNetworkInfo();

        if (_deviceInfo.IsSurface)
        {
            SurfaceDetectedBadgeText.Text = $"已识别 {_deviceInfo.DisplayLabel} · 已设为副屏接收端";
            SurfaceDetectedBadge.Visibility = Visibility.Visible;
        }
        else
        {
            SurfaceDetectedBadge.Visibility = Visibility.Collapsed;
        }

        SetStatusCapsule(_clientListeningActive ? "监听中" : "接收端待命", "AccentBlueTint", "AccentBlue", "AccentBlueText");
        StatusBannerText.Text = isAutoDetectedSurface && _deviceInfo.IsSurface
            ? $"已识别 {_deviceInfo.DisplayLabel}，点击「启动接收端监听」即可等待主机连接"
            : "点击「启动接收端监听」，然后在主机端选择本机即可连接";
    }

    private void RefreshResolutionAutoLabel()
    {
        if (CmbResolution == null || CmbResolution.Items.Count == 0) return;
        if (CmbResolution.Items[0] is ComboBoxItem autoItem)
        {
            autoItem.Content = DisplayPresets.FormatMainLabel(0, _selectedPeerWidth, _selectedPeerHeight);
        }
    }

    private void CmbResolution_SelectionChanged(object sender, SelectionChangedEventArgs e)
    {
        if (!IsLoaded || _suppressUiEvents) return;
        _config.PresetResolutionIndex = Math.Clamp(CmbResolution.SelectedIndex, 0, DisplayPresets.All.Count - 1);
        ConfigService.Save(_config);
    }

    private void TxtTargetIp_TextChanged(object sender, TextChangedEventArgs e)
    {
        if (TxtTargetIpPlaceholder != null)
        {
            TxtTargetIpPlaceholder.Visibility = string.IsNullOrWhiteSpace(TxtTargetIp.Text)
                ? Visibility.Visible : Visibility.Collapsed;
        }
    }

    private void TxtClientDeviceName_LostFocus(object sender, RoutedEventArgs e)
    {
        string trimmed = TxtClientDeviceName.Text.Trim();
        if (string.IsNullOrEmpty(trimmed))
        {
            trimmed = Environment.MachineName + "-副屏";
            TxtClientDeviceName.Text = trimmed;
        }
        _config.CustomDeviceName = trimmed;
        ConfigService.Save(_config);
    }

    private void BtnCopyClientIp_Click(object sender, RoutedEventArgs e)
    {
        try
        {
            string ipToCopy = string.IsNullOrWhiteSpace(_firstLocalIpv4) ? "127.0.0.1" : _firstLocalIpv4;
            Clipboard.SetText(ipToCopy);
            StatusBannerText.Text = $"已复制本机 IPv4 地址：{ipToCopy}，可在主机端粘贴连接";
        }
        catch
        {
        }
    }

    private static int AutoStartActionToIndex(string? action) =>
        (action ?? "").ToUpperInvariant() switch
        {
            "MOUSESHARE" => 1,
            "MIRROR" => 2,
            "NONE" => 3,
            _ => 0
        };

    private static string IndexToAutoStartAction(int idx) => idx switch
    {
        1 => "MouseShare",
        2 => "Mirror",
        3 => "None",
        _ => "Extend"
    };

    private static string FormatAutoStartActionLabel(string? action) =>
        (action ?? "").ToUpperInvariant() switch
        {
            "MOUSESHARE" => "键鼠共享",
            "MIRROR" => "复制屏幕",
            "NONE" => "待机待命",
            _ => "拓展副屏"
        };

    private void SyncAutoStartUi()
    {
        bool prev = _suppressUiEvents;
        _suppressUiEvents = true;
        try
        {
            bool enabled = _config.AutoStartEnabled;
            bool minimized = _config.AutoStartMinimized;
            int actionIdx = AutoStartActionToIndex(_config.AutoStartAction);

            if (ChkHostAutoStart != null) ChkHostAutoStart.IsChecked = enabled;
            if (ChkClientAutoStart != null) ChkClientAutoStart.IsChecked = enabled;
            if (ChkHostAutoStartMin != null) ChkHostAutoStartMin.IsChecked = minimized;
            if (ChkClientAutoStartMin != null) ChkClientAutoStartMin.IsChecked = minimized;
            if (CmbHostAutoStartAction != null) CmbHostAutoStartAction.SelectedIndex = actionIdx;

            if (AutoStartStatePill != null && AutoStartStateText != null)
            {
                AutoStartStatePill.SetResourceReference(
                    Border.BackgroundProperty, enabled ? "AccentGreenTint" : "BgSegmentedTrough");
                AutoStartStateText.SetResourceReference(
                    TextBlock.ForegroundProperty, enabled ? "AccentGreenText" : "TextSecondary");
                AutoStartStateText.Text = enabled ? $"已开启 · {FormatAutoStartActionLabel(_config.AutoStartAction)}" : "未开启";
            }
        }
        finally
        {
            _suppressUiEvents = prev;
        }
    }

    private void ApplyAutoStartSetting(bool enabled, string action, bool minimized)
    {
        if (enabled && !AutoStartService.SetEnabled(true, out string regErr))
        {
            _config.AutoStartEnabled = false;
            ConfigService.Save(_config);
            SyncAutoStartUi();
            StatusBannerText.Text = $"开机自启设置失败：{regErr}";
            return;
        }
        if (!enabled)
        {
            AutoStartService.SetEnabled(false, out _);
        }

        _config.AutoStartEnabled = enabled;
        _config.AutoStartAction = action;
        _config.AutoStartMinimized = minimized;
        ConfigService.Save(_config);
        SyncAutoStartUi();

        StatusBannerText.Text = enabled
            ? $"已开启开机默认启动：随 Windows 登录后自动「{FormatAutoStartActionLabel(action)}」"
            : "已关闭开机默认启动";
    }

    private void ChkAutoStart_Changed(object sender, RoutedEventArgs e)
    {
        if (!IsLoaded || _suppressUiEvents) return;
        bool nextEnabled = (sender == ChkClientAutoStart)
            ? (ChkClientAutoStart.IsChecked == true)
            : (ChkHostAutoStart.IsChecked == true);
        ApplyAutoStartSetting(nextEnabled, IndexToAutoStartAction(CmbHostAutoStartAction.SelectedIndex), _config.AutoStartMinimized);
    }

    private void ChkAutoStartMin_Changed(object sender, RoutedEventArgs e)
    {
        if (!IsLoaded || _suppressUiEvents) return;
        bool nextMin = (sender == ChkClientAutoStartMin)
            ? (ChkClientAutoStartMin.IsChecked == true)
            : (ChkHostAutoStartMin.IsChecked == true);
        ApplyAutoStartSetting(_config.AutoStartEnabled, IndexToAutoStartAction(CmbHostAutoStartAction.SelectedIndex), nextMin);
    }

    private void CmbHostAutoStartAction_SelectionChanged(object sender, SelectionChangedEventArgs e)
    {
        if (!IsLoaded || _suppressUiEvents) return;
        string action = IndexToAutoStartAction(CmbHostAutoStartAction.SelectedIndex);
        ApplyAutoStartSetting(_config.AutoStartEnabled, action, _config.AutoStartMinimized);
    }

    private void CancelBootAutoLaunch()
    {
        try
        {
            _bootAutoConnectCts?.Cancel();
            _bootAutoConnectCts?.Dispose();
        }
        catch
        {
        }
        _bootAutoConnectCts = null;
    }

    private void StartBootAutoLaunch(bool preferClient)
    {
        CancelBootAutoLaunch();
        if (string.Equals(_config.AutoStartAction, "None", StringComparison.OrdinalIgnoreCase))
        {
            return;
        }

        var cts = new CancellationTokenSource();
        _bootAutoConnectCts = cts;
        _ = RunBootAutoLaunchAsync(preferClient, cts.Token);
    }

    private async Task RunBootAutoLaunchAsync(bool preferClient, CancellationToken ct)
    {
        try
        {
            if (preferClient)
            {
                await Task.Delay(900, ct);
                if (ct.IsCancellationRequested || _clientListeningActive) return;
                Dispatcher.Invoke(() =>
                {
                    if (!_clientListeningActive)
                    {
                        BtnStartClientListen_Click(this, new RoutedEventArgs());
                        StatusBannerText.Text = "开机自启：已自动启动副屏与键鼠接收监听，等待主机连接…";
                    }
                });
                return;
            }

            AirScreenWorkMode targetMode = (_config.AutoStartAction ?? "").ToUpperInvariant() switch
            {
                "MOUSESHARE" => AirScreenWorkMode.MouseShare,
                "MIRROR" => AirScreenWorkMode.Mirror,
                _ => AirScreenWorkMode.Extend
            };

            Dispatcher.Invoke(() =>
            {
                if (targetMode == AirScreenWorkMode.MouseShare)
                {
                    _config.KmTargetType = "Windows";
                    ApplyAndroidTargetUi(false, _config.AndroidPreferUsb);
                }
                SetSelectedWorkMode(targetMode);
                _config.WorkMode = targetMode;
                ConfigService.Save(_config);
                EnsureHostDiscoveryStarted();
                StatusBannerText.Text = $"开机自启：正在等待副屏接收端上线以自动开启「{FormatAutoStartActionLabel(_config.AutoStartAction)}」…";
            });

            DateTime deadline = DateTime.UtcNow.AddSeconds(90);
            while (!ct.IsCancellationRequested && DateTime.UtcNow < deadline)
            {
                string? readyIp = null;
                uint readyW = 0, readyH = 0;

                Dispatcher.Invoke(() =>
                {
                    if (_hostSessionActive) return;
                    PeerEntry? match = null;
                    if (!string.IsNullOrWhiteSpace(_config.LastConnectedIp))
                    {
                        match = _peerEntries.FirstOrDefault(p =>
                            string.Equals(p.Ip, _config.LastConnectedIp, StringComparison.OrdinalIgnoreCase));
                    }
                    match ??= _peerEntries.FirstOrDefault();
                    if (match != null)
                    {
                        readyIp = match.Ip;
                        readyW = match.NativeWidth;
                        readyH = match.NativeHeight;
                    }
                });

                if (string.IsNullOrEmpty(readyIp) && !string.IsNullOrWhiteSpace(_config.LastConnectedIp))
                {
                    if (await ProbeTcpPortAsync(_config.LastConnectedIp, 47890, 600, ct))
                    {
                        readyIp = _config.LastConnectedIp;
                    }
                }

                if (!string.IsNullOrEmpty(readyIp))
                {
                    await Task.Delay(350, ct);
                    Dispatcher.Invoke(() =>
                    {
                        if (_hostSessionActive || ct.IsCancellationRequested) return;
                        TxtTargetIp.Text = readyIp;
                        if (readyW > 0 && readyH > 0)
                        {
                            _selectedPeerWidth = readyW;
                            _selectedPeerHeight = readyH;
                            RefreshResolutionAutoLabel();
                        }
                        StartNativeHostSessionNow(readyIp, AndroidAdbService.DefaultClipboardPort);
                    });
                    return;
                }

                await _peerDiscoveredSignal.WaitAsync(2000, ct);
            }

            if (!ct.IsCancellationRequested && !_hostSessionActive)
            {
                Dispatcher.Invoke(() =>
                    StatusBannerText.Text = "开机自启：暂未发现已开机的接收端，待对方启动 AirScreen 后在左侧列表选中连接即可");
            }
        }
        catch (OperationCanceledException)
        {
        }
        catch
        {
        }
    }

    private static async Task<bool> ProbeTcpPortAsync(string ip, int port, int timeoutMs, CancellationToken ct)
    {
        try
        {
            using var tcp = new TcpClient();
            using var linked = CancellationTokenSource.CreateLinkedTokenSource(ct);
            linked.CancelAfter(timeoutMs);
            await tcp.ConnectAsync(ip, port, linked.Token);
            return tcp.Connected;
        }
        catch
        {
            return false;
        }
    }

    private void BtnOpenGuide_Click(object sender, RoutedEventArgs e) => OpenOnboardingGuide(isFirstRun: false);

    private void OpenOnboardingGuide(bool isFirstRun)
    {
        (uint physW, uint physH, _) = GetPhysicalPrimaryResolution();
        string initialRole = !string.IsNullOrWhiteSpace(_config.RoleMode)
            ? _config.RoleMode
            : (_deviceInfo.IsSurface ? "Client" : "Host");

        var guide = new OnboardingWindow(
            _deviceInfo,
            initialRole,
            _firstLocalIpv4,
            physW,
            physH,
            checkDriver: () =>
            {
                if (!_nativeInitialized) return (false, -1);
                int rc = NativeCore.AirScreen_CheckDriverStatus(out _);
                return (rc == 0, rc);
            },
            installDriver: RunDriverInstallCore,
            initialAutoStart: _config.AutoStartEnabled)
        {
            Owner = this
        };

        guide.ShowDialog();

        _config.OnboardingCompleted = true;
        _config.RoleMode = guide.SelectedRoleMode;
        ConfigService.Save(_config);
        if (guide.EnableAutoStartOnBoot != _config.AutoStartEnabled)
        {
            ApplyAutoStartSetting(guide.EnableAutoStartOnBoot, _config.AutoStartAction, _config.AutoStartMinimized);
        }

        if (string.Equals(guide.SelectedRoleMode, "Client", StringComparison.OrdinalIgnoreCase))
        {
            ApplyClientRoleView(isAutoDetectedSurface: false);
            if (guide.AutoStartClientListening && !_clientListeningActive)
            {
                BtnStartClientListen_Click(this, new RoutedEventArgs());
            }
        }
        else
        {
            ApplyHostRoleView();
            RefreshDriverStatus();
        }
    }

    private void BtnSwitchHostMode_Click(object sender, RoutedEventArgs e)
    {
        CancelBootAutoLaunch();
        _config.RoleMode = "Host";
        ConfigService.Save(_config);
        ApplyHostRoleView();
    }

    private void BtnSwitchClientMode_Click(object sender, RoutedEventArgs e)
    {
        CancelBootAutoLaunch();
        _config.RoleMode = "Client";
        ConfigService.Save(_config);
        ApplyClientRoleView(isAutoDetectedSurface: false);
    }

    private void BtnCopyIp_Click(object sender, RoutedEventArgs e)
    {
        try
        {
            string ip = TxtTargetIp.Text.Trim();
            if (!string.IsNullOrEmpty(ip))
            {
                Clipboard.SetText(ip);
                StatusBannerText.Text = $"已复制目标接收端 IP：{ip}";
            }
        }
        catch
        {
        }
    }

    private bool RunDriverInstallCore()
    {
        if (!_nativeInitialized) return false;

        string baseDir = AppDomain.CurrentDomain.BaseDirectory;
        int rc = NativeCore.AirScreen_InstallDriver(baseDir);

        if (rc != 0)
        {
            string script = Path.Combine(baseDir, "install_driver.ps1");
            if (!File.Exists(script))
            {
                script = Path.Combine(baseDir, "scripts", "install_driver.ps1");
            }
            if (File.Exists(script))
            {
                try
                {
                    var psi = new System.Diagnostics.ProcessStartInfo
                    {
                        FileName = "powershell.exe",
                        Arguments = $"-ExecutionPolicy Bypass -NoProfile -File \"{script}\" -Action install",
                        UseShellExecute = true,
                        Verb = "runas"
                    };
                    using var proc = System.Diagnostics.Process.Start(psi);
                    proc?.WaitForExit();
                    rc = NativeCore.AirScreen_CheckDriverStatus(out _);
                }
                catch (Exception ex)
                {
                    MessageBox.Show($"驱动安装程序启动失败：{ex.Message}", "AirScreen 驱动管理",
                        MessageBoxButton.OK, MessageBoxImage.Warning);
                }
            }
        }

        RefreshDriverStatus();
        return rc == 0;
    }

    private void BtnInstallDriver_Click(object sender, RoutedEventArgs e)
    {
        if (!_nativeInitialized) return;
        bool ok = RunDriverInstallCore();
        MessageBox.Show(
            ok ? "虚拟显示驱动安装流程已完成。若状态栏仍显示未检测到驱动，请重启一次本程序。"
               : "驱动安装需要管理员权限或驱动目录文件不完整，请以管理员身份重试。",
            "AirScreen 驱动管理",
            MessageBoxButton.OK,
            ok ? MessageBoxImage.Information : MessageBoxImage.Warning);
    }

    private void DiscoveredDevicesList_SelectionChanged(object sender, SelectionChangedEventArgs e)
    {
        int selIdx = DiscoveredDevicesList.SelectedIndex;
        if (selIdx >= 0 && selIdx < _peerEntries.Count)
        {
            var peer = _peerEntries[selIdx];
            TxtTargetIp.Text = peer.Ip;
            _selectedPeerWidth = peer.NativeWidth;
            _selectedPeerHeight = peer.NativeHeight;
            RefreshResolutionAutoLabel();
            BuildSelectedDisplayMode(out uint bitrateKbps);
            _toolbar?.SyncFrom(CmbResolution.SelectedIndex, bitrateKbps, _selectedWorkMode, _selectedPosition, _selectedPeerWidth, _selectedPeerHeight);
            return;
        }
        if (DiscoveredDevicesList.SelectedItem is string item)
        {
            int idx = item.IndexOf('[');
            int endIdx = item.IndexOf(']');
            if (idx >= 0 && endIdx > idx)
            {
                TxtTargetIp.Text = item.Substring(idx + 1, endIdx - idx - 1);
            }
        }
    }

    private void BtnStartExtend_Click(object sender, RoutedEventArgs e) => StartCurrentHostSession();

    private void ApplyAndroidTargetUi(bool isAndroid, bool preferUsb)
    {
        SegKmTargetWin.IsChecked = !isAndroid;
        SegKmTargetAndroid.IsChecked = isAndroid;
        AndroidDeployBar.Visibility = isAndroid ? Visibility.Visible : Visibility.Collapsed;
        SegAndroidUsb.IsChecked = preferUsb;
        SegAndroidWifi.IsChecked = !preferUsb;
        if (_selectedWorkMode == AirScreenWorkMode.MouseShare)
        {
            ArrangementSecondaryText.Text = isAndroid ? "手机*" : "键鼠";
            BtnStartExtendText.Text = isAndroid ? "体验手机穿梭 (实验性)" : "开启鼠标共享";
            ModeFeatureBadgeText.Text = isAndroid ? "实验性 · PC ↔ 手机 UHID" : "Windows 跨屏键鼠 · 正式版";
        }
    }

    private void KmTargetSeg_Click(object sender, RoutedEventArgs e)
    {
        bool isAndroid = (sender == SegKmTargetAndroid);
        _config.KmTargetType = isAndroid ? "Android" : "Windows";
        ConfigService.Save(_config);
        ApplyAndroidTargetUi(isAndroid, _config.AndroidPreferUsb);
        if (isAndroid)
        {
            _ = RefreshAndroidPhonePreviewAsync();
        }
    }

    private void AndroidLinkSeg_Click(object sender, RoutedEventArgs e)
    {
        bool preferUsb = (sender == SegAndroidUsb);
        _config.AndroidPreferUsb = preferUsb;
        ConfigService.Save(_config);
        ApplyAndroidTargetUi(string.Equals(_config.KmTargetType, "Android", StringComparison.OrdinalIgnoreCase), preferUsb);
    }

    private void SldKmTuning_ValueChanged(object sender, RoutedPropertyChangedEventArgs<double> e)
    {
        if (!IsLoaded || _suppressUiEvents || TxtKmSensitivity == null || TxtKmEdgeThreshold == null) return;
        double sens = Math.Round(SldKmSensitivity.Value, 1);
        int thresh = (int)Math.Round(SldKmEdgeThreshold.Value);
        TxtKmSensitivity.Text = $"{sens:F1}×";
        TxtKmEdgeThreshold.Text = $"{thresh} px";

        _config.KmSensitivity = sens;
        _config.KmEdgeThresholdPx = thresh;
        ConfigService.Save(_config);

        if (_nativeInitialized)
        {
            NativeCore.AirScreen_HostConfigureKmShare((float)sens, thresh);
        }
    }

    private void ChkClipboardSync_Click(object sender, RoutedEventArgs e)
    {
        bool enabled = (ChkClipboardSync.IsChecked == true);
        _config.KmClipboardSync = enabled;
        ConfigService.Save(_config);
        if (!enabled)
        {
            _clipboardSync.Stop();
        }
        else if (_hostSessionActive && _selectedWorkMode == AirScreenWorkMode.MouseShare && _adbService.IsRunning)
        {
            _clipboardSync.Start("127.0.0.1", AndroidAdbService.DefaultClipboardPort);
        }
    }

    private async System.Threading.Tasks.Task RefreshAndroidPhonePreviewAsync()
    {
        try
        {
            var phones = await _adbService.DetectConnectedPhonesAsync();
            if (phones.Count == 0)
            {
                AndroidStatusText.Text = "插线开启 USB 调试后点击一键部署";
            }
            else
            {
                var p = phones[0];
                AndroidStatusText.Text = p.IsAuthorized
                    ? $"{p.Model} ({p.StatusDetail})"
                    : $"{p.Model}: {p.StatusDetail}";
                if (p.IsAuthorized && !_config.AndroidPreferUsb && !string.IsNullOrWhiteSpace(p.WlanIp))
                {
                    TxtTargetIp.Text = p.WlanIp;
                }
            }
        }
        catch
        {
        }
    }

    private async void BtnDeployAndroid_Click(object sender, RoutedEventArgs e)
    {
        await DeployAndroidAsync(autoStartSession: false);
    }

    private async System.Threading.Tasks.Task<AndroidDeployResult> DeployAndroidAsync(bool autoStartSession)
    {
        BtnDeployAndroid.IsEnabled = false;
        AndroidStatusText.Text = "正在部署手机端 UHID 服务...";
        try
        {
            var res = await _adbService.DeployAndStartAsync(
                _config.AndroidPreferUsb,
                msg => Dispatcher.Invoke(() => AndroidStatusText.Text = msg));

            AndroidStatusText.Text = res.Message;
            StatusBannerText.Text = res.Message;
            if (res.Success)
            {
                TxtTargetIp.Text = res.TargetIp;
                _config.LastConnectedIp = res.TargetIp;
                ConfigService.Save(_config);
                if (autoStartSession)
                {
                    StartNativeHostSessionNow(res.ClipboardHost, res.ClipboardPort);
                }
            }
            return res;
        }
        finally
        {
            BtnDeployAndroid.IsEnabled = true;
        }
    }

    private void StartCurrentHostSession()
    {
        CancelBootAutoLaunch();
        bool isAndroidKm = (_selectedWorkMode == AirScreenWorkMode.MouseShare) &&
                           string.Equals(_config.KmTargetType, "Android", StringComparison.OrdinalIgnoreCase);

        if (isAndroidKm && !_adbService.IsRunning)
        {
            _ = DeployAndroidAsync(autoStartSession: true);
            return;
        }

        string clipHost = (_adbService.IsRunning && _adbService.ActiveUsingUsbTunnel)
            ? "127.0.0.1"
            : TxtTargetIp.Text.Trim();
        StartNativeHostSessionNow(clipHost, AndroidAdbService.DefaultClipboardPort);
    }

    private void StartNativeHostSessionNow(string clipboardHost, ushort clipboardPort)
    {
        string targetIp = TxtTargetIp.Text.Trim();
        if (string.IsNullOrWhiteSpace(targetIp))
        {
            StatusBannerText.Text = "请先在「附近的设备」选择接收端，或输入对方 IPv4 地址";
            TxtTargetIp.Focus();
            return;
        }

        var mode = BuildSelectedDisplayMode(out uint bitrateKbps);
        _config.LastConnectedIp = targetIp;
        _config.PresetResolutionIndex = CmbResolution.SelectedIndex;
        _config.DisplayPosition = mode.Position;
        _config.TargetBitrateKbps = bitrateKbps;
        _config.WorkMode = _selectedWorkMode;
        ConfigService.Save(_config);

        if (!_nativeInitialized) return;
        NativeCore.AirScreen_HostConfigureKmShare((float)SldKmSensitivity.Value, (int)SldKmEdgeThreshold.Value);

        int rc = NativeCore.AirScreen_HostStartSession(
            _config.LastConnectedIp, 47890, ref mode, bitrateKbps, (int)_selectedWorkMode);
        if (rc == 0)
        {
            BtnStartExtend.IsEnabled = false;
            BtnStopExtend.IsEnabled = true;
            _hostSessionActive = true;
            if (_selectedWorkMode == AirScreenWorkMode.MouseShare)
            {
                bool isAndroid = string.Equals(_config.KmTargetType, "Android", StringComparison.OrdinalIgnoreCase);
                if (isAndroid && _config.KmClipboardSync && !string.IsNullOrWhiteSpace(clipboardHost))
                {
                    _clipboardSync.Start(clipboardHost, clipboardPort);
                }
                else
                {
                    _clipboardSync.Stop();
                }
                SetStatusCapsule(isAndroid ? "手机穿梭 · 实验性" : "键鼠共享", "AccentGreenTint", "AccentGreen", "AccentGreenText");
                StatusBannerText.Text = isAndroid
                    ? $"[实验性] 已连接手机 ({_config.LastConnectedIp}) — 滑过屏幕边缘即可控制手机"
                    : $"鼠标共享已开启 — 滑过屏幕边缘即可控制 {_config.LastConnectedIp}";
            }
            else
            {
                _clipboardSync.Stop();
                SetStatusCapsule("运行中", "AccentGreenTint", "AccentGreen", "AccentGreenText");
                string label = _selectedWorkMode == AirScreenWorkMode.Mirror ? "正在复制主屏幕" : "已扩展第二块屏幕";
                StatusBannerText.Text = $"{label} ({mode.Width}×{mode.Height}) → {_config.LastConnectedIp}";
            }
            ShowToolbar(syncFromMainWindow: true);
        }
    }

    private void BtnStopExtend_Click(object sender, RoutedEventArgs e)
    {
        CancelBootAutoLaunch();
        _clipboardSync.Stop();
        if (_adbService.IsRunning)
        {
            _ = _adbService.StopAsync();
            AndroidStatusText.Text = "手机穿梭已断开";
        }
        if (_nativeInitialized)
        {
            NativeCore.AirScreen_HostStopSession();
        }
        BtnStartExtend.IsEnabled = true;
        BtnStopExtend.IsEnabled = false;
        _hostSessionActive = false;
        SetStatusCapsule("系统就绪", "AccentGreenTint", "AccentGreen", "AccentGreenText");
        StatusBannerText.Text = "协同会话已断开，桌面已恢复";
        _toolbar?.SetSessionActive(false, null);
    }

    private void BtnShowToolbar_Click(object sender, RoutedEventArgs e) => ShowToolbar(syncFromMainWindow: false);

    private void ShowToolbar(bool syncFromMainWindow)
    {
        bool createdNow = (_toolbar == null || !_toolbar.IsLoaded);
        if (createdNow)
        {
            _toolbar = new FloatingToolbar();
            _toolbar.WorkModeSelected += Toolbar_WorkModeSelected;
            _toolbar.QualityApplied += Toolbar_QualityApplied;
        }

        if (syncFromMainWindow || createdNow)
        {
            BuildSelectedDisplayMode(out uint bitrateKbps);
            _toolbar!.SyncFrom(CmbResolution.SelectedIndex, bitrateKbps, _selectedWorkMode, _selectedPosition, _selectedPeerWidth, _selectedPeerHeight);
        }

        _toolbar!.SetSessionActive(_hostSessionActive,
            _hostSessionActive ? $"已连接 {_config.LastConnectedIp} · 支持三模切换与快捷控制" : null);

        if (!_toolbar.IsVisible)
        {
            _toolbar.Show();
        }
        else
        {
            _toolbar.Activate();
        }
    }

    private void Toolbar_WorkModeSelected(AirScreenWorkMode mode)
    {
        Dispatcher.Invoke(() =>
        {
            SetSelectedWorkMode(mode);
            _config.WorkMode = mode;
            ConfigService.Save(_config);
            if (_hostSessionActive)
            {
                StartCurrentHostSession();
            }
        });
    }

    private void Toolbar_QualityApplied(int resolutionIndex, uint bitrateKbps)
    {
        Dispatcher.Invoke(() =>
        {
            _suppressUiEvents = true;
            try
            {
                CmbResolution.SelectedIndex = Math.Clamp(resolutionIndex, 0, DisplayPresets.All.Count - 1);
                CmbBitrate.SelectedIndex = BitrateToComboIndex(bitrateKbps);
            }
            finally
            {
                _suppressUiEvents = false;
            }
            _config.PresetResolutionIndex = CmbResolution.SelectedIndex;
            _config.TargetBitrateKbps = bitrateKbps;
            _config.DisplayPosition = _selectedPosition;
            ConfigService.Save(_config);
        });
    }

    private void BtnApplyLiveConfig_Click(object sender, RoutedEventArgs e)
    {
        var mode = BuildSelectedDisplayMode(out uint bitrateKbps);
        _config.PresetResolutionIndex = CmbResolution.SelectedIndex;
        _config.TargetBitrateKbps = bitrateKbps;
        _config.DisplayPosition = mode.Position;
        ConfigService.Save(_config);
        _toolbar?.SyncFrom(CmbResolution.SelectedIndex, bitrateKbps, _selectedWorkMode, mode.Position, _selectedPeerWidth, _selectedPeerHeight);

        if (!_nativeInitialized) return;
        if (!_hostSessionActive)
        {
            StatusBannerText.Text = $"已保存画质参数：{mode.Width}×{mode.Height} @ {bitrateKbps / 1000} Mbps（开始连接时自动生效）";
            return;
        }

        int rc = NativeCore.AirScreen_HostUpdateDisplayMode(ref mode, bitrateKbps);
        StatusBannerText.Text = rc == 0
            ? $"正在切换画质参数：{mode.Width}×{mode.Height} @ {bitrateKbps / 1000} Mbps…"
            : $"应用画质参数失败 (Code: {rc})";
    }

    private void BtnStartClientListen_Click(object sender, RoutedEventArgs e)
    {
        string devName = TxtClientDeviceName.Text.Trim();
        if (string.IsNullOrEmpty(devName))
        {
            devName = Environment.MachineName + "-副屏";
            TxtClientDeviceName.Text = devName;
        }
        _config.CustomDeviceName = devName;
        ConfigService.Save(_config);

        _clientListeningActive = true;
        if (_nativeInitialized)
        {
            IntPtr hwnd = new WindowInteropHelper(this).Handle;
            NativeCore.AirScreen_ClientStartListening(_config.CustomDeviceName, 47890, hwnd, _onStateChangedCallback, _onTelemetryCallback);
        }
        BtnStartClientListen.IsEnabled = false;
        BtnClientToggleFullscreen.IsEnabled = true;
        BtnStopClientListen.IsEnabled = true;
        SetStatusCapsule("监听中", "AccentBlueTint", "AccentBlue", "AccentBlueText");
    }

    private void BtnClientToggleFullscreen_Click(object sender, RoutedEventArgs e)
    {
        EnterFullscreenClientMode(!_isFullscreenClient);
    }

    private void BtnStopClientListen_Click(object sender, RoutedEventArgs e)
    {
        _clientListeningActive = false;
        if (_nativeInitialized)
        {
            NativeCore.AirScreen_ClientStopListening();
        }
        EnterFullscreenClientMode(false);
        BtnStartClientListen.IsEnabled = true;
        BtnClientToggleFullscreen.IsEnabled = false;
        BtnStopClientListen.IsEnabled = false;
        SetStatusCapsule("接收端待命", "AccentBlueTint", "AccentBlue", "AccentBlueText");
    }

    private void EnterFullscreenClientMode(bool fullscreen)
    {
        _isFullscreenClient = fullscreen;
        if (fullscreen)
        {
            _savedChrome ??= WindowChrome.GetWindowChrome(this);
            WindowChrome.SetWindowChrome(this, null);
            ApplyDwmWindowCorners(round: false);
            ConsoleRootGrid.Margin = new Thickness(0);
            ConsoleRootGrid.Visibility = Visibility.Collapsed;
            FullscreenRenderContainer.Visibility = Visibility.Visible;
            WindowStyle = WindowStyle.None;
            ResizeMode = ResizeMode.NoResize;
            WindowState = WindowState.Maximized;
        }
        else
        {
            FullscreenRenderContainer.Visibility = Visibility.Collapsed;
            ConsoleRootGrid.Visibility = Visibility.Visible;
            WindowState = WindowState.Normal;
            ResizeMode = ResizeMode.CanResize;
            WindowStyle = WindowStyle.SingleBorderWindow;
            if (_savedChrome != null)
            {
                WindowChrome.SetWindowChrome(this, _savedChrome);
            }
            ApplyDwmWindowCorners(round: true);
        }
    }

    private void Window_KeyDown(object sender, KeyEventArgs e)
    {
        if (e.Key == Key.F11 || (e.Key == Key.Escape && _isFullscreenClient))
        {
            EnterFullscreenClientMode(!_isFullscreenClient);
        }
        else if (e.Key == Key.I &&
                 (Keyboard.Modifiers & (ModifierKeys.Control | ModifierKeys.Alt | ModifierKeys.Shift)) ==
                 (ModifierKeys.Control | ModifierKeys.Alt | ModifierKeys.Shift))
        {
            StatsHudOverlay.Visibility = StatsHudOverlay.Visibility == Visibility.Visible
                ? Visibility.Collapsed
                : Visibility.Visible;
        }
    }

    private void OnNativeDeviceDiscovered(IntPtr idPtr, IntPtr namePtr, IntPtr ipPtr, int medium, uint w, uint h)
    {
        string name = NativeCore.PtrToUtf8(namePtr);
        string ip = NativeCore.PtrToUtf8(ipPtr);
        string entry = $"{name} · 副屏 [{ip}] ({w} × {h})";

        Dispatcher.BeginInvoke(() =>
        {
            int existingIdx = _peerEntries.FindIndex(p => string.Equals(p.Ip, ip, StringComparison.OrdinalIgnoreCase));
            var peer = new PeerEntry(ip, name, w, h, entry);
            if (existingIdx >= 0)
            {
                bool wasSelected = (DiscoveredDevicesList.SelectedIndex == existingIdx);
                if (!string.Equals(_peerEntries[existingIdx].DisplayText, entry, StringComparison.Ordinal))
                {
                    _peerEntries[existingIdx] = peer;
                    _discoveredPeers[existingIdx] = entry;
                    if (wasSelected)
                    {
                        DiscoveredDevicesList.SelectedIndex = existingIdx;
                    }
                }
                if (wasSelected)
                {
                    _selectedPeerWidth = w;
                    _selectedPeerHeight = h;
                    RefreshResolutionAutoLabel();
                }
            }
            else
            {
                _peerEntries.Add(peer);
                _discoveredPeers.Add(entry);
                if (DiscoveredDevicesList.SelectedIndex < 0)
                {
                    DiscoveredDevicesList.SelectedIndex = 0;
                }
                DiscoveryPlaceholderText.Text = "暂无其他设备";
                try
                {
                    if (_peerDiscoveredSignal.CurrentCount == 0)
                    {
                        _peerDiscoveredSignal.Release();
                    }
                }
                catch
                {
                }
            }
        });
    }

    private void OnNativeSessionStateChanged(int newState, int errCode, IntPtr msgPtr)
    {
        string msg = NativeCore.PtrToUtf8(msgPtr);
        Dispatcher.BeginInvoke(() =>
        {
            StatusBannerText.Text = $"状态：{msg} (Code: {errCode})";
            if (HostModePanel.Visibility == Visibility.Visible)
            {
                if (newState == 0 || newState == 4)
                {
                    _hostSessionActive = false;
                    BtnStartExtend.IsEnabled = true;
                    BtnStopExtend.IsEnabled = false;
                    if (newState == 4)
                        SetStatusCapsule("连接异常", "AccentRedTint", "AccentRed", "AccentRedText");
                    else
                        SetStatusCapsule("系统就绪", "AccentGreenTint", "AccentGreen", "AccentGreenText");
                    _toolbar?.SetSessionActive(false, null);
                }
                else if (newState == 1 || newState == 3)
                {
                    SetStatusCapsule("正在连接", "AccentAmberTint", "AccentAmber", "AccentAmberText");
                }
                else if (newState == 2)
                {
                    _hostSessionActive = true;
                    BtnStartExtend.IsEnabled = false;
                    BtnStopExtend.IsEnabled = true;
                    SetStatusCapsule("运行中", "AccentGreenTint", "AccentGreen", "AccentGreenText");
                    _toolbar?.SetSessionActive(true, msg);
                }
                else if (newState == 5)
                {
                    _hostSessionActive = true;
                    BtnStartExtend.IsEnabled = false;
                    BtnStopExtend.IsEnabled = true;
                    SetStatusCapsule("键鼠共享 · 主机", "AccentGreenTint", "AccentGreen", "AccentGreenText");
                    _toolbar?.SetSessionActive(true, msg);
                }
                else if (newState == 6)
                {
                    _hostSessionActive = true;
                    BtnStartExtend.IsEnabled = false;
                    BtnStopExtend.IsEnabled = true;
                    SetStatusCapsule("控制副屏中", "AccentBlueTint", "AccentBlue", "AccentBlueText");
                    _toolbar?.SetSessionActive(true, msg);
                }
            }
            else if (ClientModePanel.Visibility == Visibility.Visible || _isFullscreenClient)
            {
                if (newState == 2)
                {
                    if (!_isFullscreenClient)
                    {
                        EnterFullscreenClientMode(true);
                    }
                    SetStatusCapsule("画面接收中", "AccentGreenTint", "AccentGreen", "AccentGreenText");
                }
                else if (newState == 5)
                {
                    if (_isFullscreenClient)
                    {
                        EnterFullscreenClientMode(false);
                    }
                    SetStatusCapsule("键鼠共享中", "AccentBlueTint", "AccentBlue", "AccentBlueText");
                }
                else if (newState == 0)
                {
                    if (_isFullscreenClient)
                    {
                        EnterFullscreenClientMode(false);
                    }
                    SetStatusCapsule("接收端待命", "AccentBlueTint", "AccentBlue", "AccentBlueText");
                }
            }
        });
    }

    private void OnNativeTelemetryUpdated(IntPtr telPtr)
    {
        if (telPtr == IntPtr.Zero) return;
        var tel = Marshal.PtrToStructure<AirScreenTelemetry>(telPtr);
        Dispatcher.BeginInvoke(() =>
        {
            double mbps = tel.BitrateKbps / 1000.0;
            string rttStr = tel.NetworkRttMs > 0.01f ? $"{tel.NetworkRttMs:F1} ms" : "-- ms";
            if (string.Equals(tel.GpuEncoderName, "Mouse without Borders", StringComparison.Ordinal))
            {
                TelemetryReadoutText.Text =
                    $"跨屏键鼠 · RTT {rttStr} · 输入延迟 {tel.EstimatedE2EMs:F1} ms · 零视频占用";
            }
            else
            {
                TelemetryReadoutText.Text =
                    $"{tel.ActiveWidth}×{tel.ActiveHeight} · {tel.RenderFps:F1} FPS · E2E {tel.EstimatedE2EMs:F1} ms · RTT {rttStr} " +
                    $"(采 {tel.CaptureTimeMs:F1} / 编 {tel.EncodeTimeMs:F1} / 解 {tel.DecodeTimeMs:F1} / 渲 {tel.RenderTimeMs:F1}) · {mbps:F1} Mbps";
            }

            MediumBadgeText.Text = tel.ActiveMedium switch
            {
                AirScreenNetMedium.Usb4P2P => "USB4 P2P",
                AirScreenNetMedium.Ethernet => "有线千兆",
                AirScreenNetMedium.Loopback => "本机环回",
                AirScreenNetMedium.WiFi24G => "2.4G Wi-Fi",
                _ => "5G Wi-Fi"
            };

            _toolbar?.UpdateTelemetry(tel);

            if (!string.IsNullOrWhiteSpace(tel.GpuEncoderName))
            {
                GpuCodecBadgeText.Text = tel.GpuEncoderName;
            }

            HudLine1Text.Text = $"AirScreen Direct-Flip  ·  {tel.ActiveWidth}×{tel.ActiveHeight} @ {tel.RenderFps:F1} FPS";
            HudLine2Text.Text = $"E2E: {tel.EstimatedE2EMs:F1} ms  (解码: {tel.DecodeTimeMs:F1} ms  |  渲染: {tel.RenderTimeMs:F1} ms)  ·  {mbps:F1} Mbps";
        });
    }

    private static void SaveVisualToPng(FrameworkElement element, string filePath)
    {
        element.UpdateLayout();
        int w = Math.Max(1, (int)Math.Ceiling(element.ActualWidth * 2.0));
        int h = Math.Max(1, (int)Math.Ceiling(element.ActualHeight * 2.0));
        var rtb = new RenderTargetBitmap(w, h, 192, 192, PixelFormats.Pbgra32);
        rtb.Render(element);
        var enc = new PngBitmapEncoder();
        enc.Frames.Add(BitmapFrame.Create(rtb));
        using var fs = File.Create(filePath);
        enc.Save(fs);
    }

    private async Task CaptureAllUiSnapshotsAsync(string outDir)
    {
        try
        {
            Directory.CreateDirectory(outDir);
            await Task.Delay(250);

            App.ApplyAppleTheme(false);
            UpdateThemeToggleGlyph(false);
            ApplyHostRoleView();
            ApplyAndroidTargetUi(false, true);
            SetSelectedWorkMode(AirScreenWorkMode.Extend);
            await Task.Delay(260);
            SaveVisualToPng(ConsoleRootGrid, Path.Combine(outDir, "after_host_extend_light.png"));

            SetSelectedWorkMode(AirScreenWorkMode.MouseShare);
            await Task.Delay(160);
            SaveVisualToPng(ConsoleRootGrid, Path.Combine(outDir, "after_host_mouse_light.png"));

            ApplyAndroidTargetUi(true, true);
            SetSelectedWorkMode(AirScreenWorkMode.MouseShare);
            await Task.Delay(160);
            SaveVisualToPng(ConsoleRootGrid, Path.Combine(outDir, "after_host_mouse_android_light.png"));

            ApplyAndroidTargetUi(false, true);
            SetSelectedWorkMode(AirScreenWorkMode.Extend);
            ApplyClientRoleView(isAutoDetectedSurface: false);
            await Task.Delay(260);
            SaveVisualToPng(ConsoleRootGrid, Path.Combine(outDir, "after_client_light.png"));

            App.ApplyAppleTheme(true);
            UpdateThemeToggleGlyph(true);
            ApplyHostRoleView();
            SetSelectedWorkMode(AirScreenWorkMode.Extend);
            await Task.Delay(260);
            SaveVisualToPng(ConsoleRootGrid, Path.Combine(outDir, "after_host_extend_dark.png"));

            ApplyClientRoleView(isAutoDetectedSurface: false);
            await Task.Delay(260);
            SaveVisualToPng(ConsoleRootGrid, Path.Combine(outDir, "after_client_dark.png"));

            App.ApplyAppleTheme(false);
            UpdateThemeToggleGlyph(false);
            var tb = new FloatingToolbar();
            tb.SyncFrom(CmbResolution.SelectedIndex, _config.TargetBitrateKbps, AirScreenWorkMode.Extend, AirScreenDisplayPosition.Right, 0, 0);
            tb.SetSessionActive(false, null);
            tb.Show();
            await Task.Delay(200);
            if (tb.Content is FrameworkElement tbRoot)
            {
                SaveVisualToPng(tbRoot, Path.Combine(outDir, "after_toolbar_light.png"));
            }
            App.ApplyAppleTheme(true);
            await Task.Delay(160);
            if (tb.Content is FrameworkElement tbRootDark)
            {
                SaveVisualToPng(tbRootDark, Path.Combine(outDir, "after_toolbar_dark.png"));
            }
            tb.Close();

            App.ApplyAppleTheme(false);
            var guide = new OnboardingWindow(
                _deviceInfo, "Host", _firstLocalIpv4, 1920, 1080,
                checkDriver: () => (true, 0), installDriver: () => true, initialAutoStart: true)
            {
                Owner = this
            };
            guide.Show();
            await Task.Delay(280);
            if (guide.Content is FrameworkElement obRoot)
            {
                SaveVisualToPng(obRoot, Path.Combine(outDir, "after_onboarding_slide1.png"));
                guide.PreviewClientSlide3ForSnapshot();
                await Task.Delay(320);
                SaveVisualToPng(obRoot, Path.Combine(outDir, "after_onboarding_slide3_client.png"));
            }
            guide.Close();
        }
        finally
        {
            Application.Current?.Shutdown(0);
        }
    }
}
