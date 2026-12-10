using System;
using System.Runtime.InteropServices;
using System.Windows;
using System.Windows.Controls;
using System.Windows.Input;
using System.Windows.Interop;
using System.Windows.Media.Animation;
using System.Windows.Threading;
using AirScreen.App.Services;

namespace AirScreen.App;

public partial class OnboardingWindow : Window
{
    private readonly DeviceHardwareInfo _deviceInfo;
    private readonly string _localIpSummary;
    private readonly uint _physicalWidth;
    private readonly uint _physicalHeight;
    private readonly Func<(bool healthy, int errCode)> _checkDriver;
    private readonly Func<bool> _installDriver;

    private int _slideIndex = 1;
    private string _selectedRole;
    private bool _autoPlay = true;
    private readonly DispatcherTimer _autoAdvanceTimer;
    private Storyboard? _activeSlideStoryboard;

    public string SelectedRoleMode => _selectedRole;
    public bool AutoStartClientListening =>
        string.Equals(_selectedRole, "Client", StringComparison.OrdinalIgnoreCase)
        && (ChkAutoStartClientListen.IsChecked == true);
    public bool EnableAutoStartOnBoot => ChkGuideEnableAutoStart.IsChecked == true;

    private const int DwmwaWindowCornerPreference = 33;
    private const int DwmwcpRound = 2;

    [DllImport("dwmapi.dll")]
    private static extern int DwmSetWindowAttribute(IntPtr hwnd, int dwAttribute, ref int pvAttribute, int cbAttribute);

    public OnboardingWindow(
        DeviceHardwareInfo deviceInfo,
        string initialRoleMode,
        string localIpSummary,
        uint physicalWidth,
        uint physicalHeight,
        Func<(bool healthy, int errCode)> checkDriver,
        Func<bool> installDriver,
        bool initialAutoStart = false)
    {
        InitializeComponent();
        _deviceInfo = deviceInfo;
        _localIpSummary = localIpSummary;
        _physicalWidth = physicalWidth;
        _physicalHeight = physicalHeight;
        _checkDriver = checkDriver;
        _installDriver = installDriver;
        ChkGuideEnableAutoStart.IsChecked = initialAutoStart;

        _selectedRole = string.Equals(initialRoleMode, "Client", StringComparison.OrdinalIgnoreCase)
            ? "Client"
            : "Host";

        _autoAdvanceTimer = new DispatcherTimer
        {
            Interval = TimeSpan.FromSeconds(5.5)
        };
        _autoAdvanceTimer.Tick += (_, _) =>
        {
            if (_autoPlay)
            {
                int next = (_slideIndex % 3) + 1;
                ShowSlide(next, directionForward: true, animate: true);
            }
        };

        Loaded += OnboardingWindow_Loaded;
        Closed += OnboardingWindow_Closed;
    }

    private void OnboardingWindow_Loaded(object sender, RoutedEventArgs e)
    {
        try
        {
            IntPtr hwnd = new WindowInteropHelper(this).Handle;
            if (hwnd != IntPtr.Zero)
            {
                int pref = DwmwcpRound;
                DwmSetWindowAttribute(hwnd, DwmwaWindowCornerPreference, ref pref, sizeof(int));
            }
        }
        catch
        {
        }

        string winVer = DeviceIdentityService.GetFriendlyWindowsVersion();
        TxtGuideEnvBadge.Text = $"{_deviceInfo.DisplayLabel} · {winVer} · {_physicalWidth}×{_physicalHeight}";
        TxtGuideNetworkSummary.Text = string.IsNullOrWhiteSpace(_localIpSummary)
            ? "未检测到局域网 IPv4"
            : $"本机 IPv4：{_localIpSummary}";

        UpdateRoleCards();
        RefreshGuideDriverState();
        ShowSlide(1, directionForward: true, animate: false);
        _autoAdvanceTimer.Start();
    }

    private void OnboardingWindow_Closed(object? sender, EventArgs e)
    {
        _autoAdvanceTimer.Stop();
        _activeSlideStoryboard?.Stop(this);
        _activeSlideStoryboard = null;
    }

    private void ShowSlide(int slide, bool directionForward, bool animate)
    {
        int nextSlide = Math.Clamp(slide, 1, 3);
        _slideIndex = nextSlide;

        _activeSlideStoryboard?.Stop(this);
        _activeSlideStoryboard = null;

        SlideExtendPanel.Visibility = _slideIndex == 1 ? Visibility.Visible : Visibility.Collapsed;
        SlideMirrorPanel.Visibility = _slideIndex == 2 ? Visibility.Visible : Visibility.Collapsed;
        SlideMousePanel.Visibility = _slideIndex == 3 ? Visibility.Visible : Visibility.Collapsed;

        TxtSlideCounterPill.Text = $"{_slideIndex} / 3";
        BtnPrevStep.Visibility = _slideIndex > 1 ? Visibility.Visible : Visibility.Collapsed;
        BtnNextStep.Content = _slideIndex switch
        {
            1 => "下一页 (1/3)",
            2 => "下一页 (2/3)",
            _ => "开始使用 AirScreen"
        };

        UpdateDot(DotIndicator1, _slideIndex == 1);
        UpdateDot(DotIndicator2, _slideIndex == 2);
        UpdateDot(DotIndicator3, _slideIndex == 3);

        if (_slideIndex == 1)
        {
            RefreshGuideDriverState();
        }

        if (animate)
        {
            double startX = directionForward ? 36.0 : -36.0;
            var slideAnim = new DoubleAnimation(startX, 0.0, TimeSpan.FromMilliseconds(260))
            {
                EasingFunction = new CubicEase { EasingMode = EasingMode.EaseInOut }
            };
            var fadeAnim = new DoubleAnimation(0.2, 1.0, TimeSpan.FromMilliseconds(240))
            {
                EasingFunction = new CubicEase { EasingMode = EasingMode.EaseInOut }
            };
            StageSlideTransform.BeginAnimation(System.Windows.Media.TranslateTransform.XProperty, slideAnim);
            SlideStageContainer.BeginAnimation(OpacityProperty, fadeAnim);
        }

        string storyboardKey = _slideIndex switch
        {
            1 => "AnimSlideExtend",
            2 => "AnimSlideMirror",
            _ => "AnimSlideMouse"
        };
        if (TryFindResource(storyboardKey) is Storyboard sb)
        {
            _activeSlideStoryboard = sb;
            sb.Begin(this, isControllable: true);
        }
    }

    private static void UpdateDot(Border dot, bool active)
    {
        double targetWidth = active ? 26.0 : 8.0;
        var widthAnim = new DoubleAnimation(targetWidth, TimeSpan.FromMilliseconds(220))
        {
            EasingFunction = new CubicEase { EasingMode = EasingMode.EaseInOut }
        };
        dot.BeginAnimation(WidthProperty, widthAnim);
        dot.SetResourceReference(Border.BackgroundProperty, active ? "AccentBlue" : "BgSegmentedTrough");
    }

    public void PreviewClientSlide3ForSnapshot()
    {
        PauseAutoPlay();
        _selectedRole = "Client";
        UpdateRoleCards();
        ShowSlide(3, directionForward: true, animate: false);
    }

    private void PauseAutoPlay()
    {
        if (!_autoPlay) return;
        _autoPlay = false;
        BtnToggleAutoPlay.Content = "已暂停轮播";
    }

    private void BtnToggleAutoPlay_Click(object sender, RoutedEventArgs e)
    {
        _autoPlay = !_autoPlay;
        BtnToggleAutoPlay.Content = _autoPlay ? "自动轮播中" : "已暂停轮播";
        if (_autoPlay)
        {
            _autoAdvanceTimer.Stop();
            _autoAdvanceTimer.Start();
        }
    }

    private void UpdateRoleCards()
    {
        bool isClient = string.Equals(_selectedRole, "Client", StringComparison.OrdinalIgnoreCase);
        BtnRoleHostCard.IsChecked = !isClient;
        BtnRoleClientCard.IsChecked = isClient;
        ChkAutoStartClientListen.Visibility = isClient ? Visibility.Visible : Visibility.Collapsed;
    }

    private void RefreshGuideDriverState()
    {
        var (healthy, _) = _checkDriver();
        if (healthy)
        {
            GuideDriverDot.SetResourceReference(System.Windows.Shapes.Shape.FillProperty, "AccentGreen");
            TxtGuideDriverStatus.Text = "虚拟显示驱动已就绪，拓展屏幕 / 复制屏幕 / 键鼠共享均可直接使用";
            BtnGuideInstallDriver.Visibility = Visibility.Collapsed;
        }
        else if (!DeviceIdentityService.SupportsVirtualDisplayDriver)
        {
            GuideDriverDot.SetResourceReference(System.Windows.Shapes.Shape.FillProperty, "AccentAmber");
            TxtGuideDriverStatus.Text = "当前系统低于 Win10 1607：支持「复制屏幕」「键鼠共享」与副屏接收";
            BtnGuideInstallDriver.Visibility = Visibility.Collapsed;
        }
        else
        {
            GuideDriverDot.SetResourceReference(System.Windows.Shapes.Shape.FillProperty, "AccentAmber");
            TxtGuideDriverStatus.Text = "拓展屏幕需虚拟显示驱动（若作副屏接收端或仅复制/键鼠则无需安装）";
            BtnGuideInstallDriver.Visibility = Visibility.Visible;
        }
    }

    private void RoleCard_Click(object sender, RoutedEventArgs e)
    {
        PauseAutoPlay();
        _selectedRole = (sender == BtnRoleClientCard) ? "Client" : "Host";
        UpdateRoleCards();
    }

    private void Dot_Click(object sender, RoutedEventArgs e)
    {
        PauseAutoPlay();
        int target = 1;
        if (sender == BtnDot2) target = 2;
        else if (sender == BtnDot3) target = 3;
        ShowSlide(target, directionForward: target >= _slideIndex, animate: true);
    }

    private void BtnGuideInstallDriver_Click(object sender, RoutedEventArgs e)
    {
        PauseAutoPlay();
        BtnGuideInstallDriver.IsEnabled = false;
        try
        {
            _installDriver();
            RefreshGuideDriverState();
        }
        finally
        {
            BtnGuideInstallDriver.IsEnabled = true;
        }
    }

    private void BtnPrevStep_Click(object sender, RoutedEventArgs e)
    {
        PauseAutoPlay();
        if (_slideIndex > 1)
        {
            ShowSlide(_slideIndex - 1, directionForward: false, animate: true);
        }
    }

    private void BtnNextStep_Click(object sender, RoutedEventArgs e)
    {
        PauseAutoPlay();
        if (_slideIndex < 3)
        {
            ShowSlide(_slideIndex + 1, directionForward: true, animate: true);
            return;
        }
        DialogResult = true;
        Close();
    }

    private void BtnSkipGuide_Click(object sender, RoutedEventArgs e)
    {
        DialogResult = true;
        Close();
    }

    private void OnboardingWindow_KeyDown(object sender, KeyEventArgs e)
    {
        if (e.Key == Key.Right)
        {
            PauseAutoPlay();
            if (_slideIndex < 3) ShowSlide(_slideIndex + 1, directionForward: true, animate: true);
            e.Handled = true;
        }
        else if (e.Key == Key.Left)
        {
            PauseAutoPlay();
            if (_slideIndex > 1) ShowSlide(_slideIndex - 1, directionForward: false, animate: true);
            e.Handled = true;
        }
        else if (e.Key == Key.Escape)
        {
            BtnSkipGuide_Click(this, new RoutedEventArgs());
            e.Handled = true;
        }
    }
}
