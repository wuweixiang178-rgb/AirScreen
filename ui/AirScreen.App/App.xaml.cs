using System;
using System.Windows;
using System.Windows.Media;
using AirScreen.App.Interop;

namespace AirScreen.App;

public partial class App : Application
{
    public static bool IsDarkTheme { get; private set; }

    public static void ApplyAppleTheme(bool isDark)
    {
        IsDarkTheme = isDark;
        var res = Current?.Resources;
        if (res == null) return;

        if (isDark)
        {
            SetBrush(res, "BgCanvas", "#1C1C1E");
            SetBrush(res, "BgTitlebar", "#242426");
            SetBrush(res, "BgCard", "#2C2C2E");
            SetBrush(res, "BgInset", "#232325");
            SetBrush(res, "BgControl", "#3A3A3C");
            SetBrush(res, "BgControlHover", "#48484A");
            SetBrush(res, "BgSegmentedTrough", "#141416");
            SetBrush(res, "BgSegmentedActive", "#3A3A3C");
            SetBrush(res, "BgPopover", "#F528282A");
            SetBrush(res, "BgPopoverHeader", "#FF303033");

            SetBrush(res, "BorderHairline", "#1AFFFFFF");
            SetBrush(res, "BorderControl", "#28FFFFFF");
            SetBrush(res, "BorderDivider", "#16FFFFFF");

            SetBrush(res, "TextPrimary", "#F5F5F7");
            SetBrush(res, "TextSecondary", "#B4B4B8");
            SetBrush(res, "TextMuted", "#929297");

            SetBrush(res, "AccentBlue", "#0A84FF");
            SetBrush(res, "AccentBlueHover", "#2A94FF");
            SetBrush(res, "AccentBluePressed", "#0070E0");
            SetBrush(res, "AccentBlueTint", "#240A84FF");
            SetBrush(res, "AccentBlueText", "#5AC8FA");

            SetBrush(res, "AccentGreen", "#30D158");
            SetBrush(res, "AccentGreenTint", "#2230D158");
            SetBrush(res, "AccentGreenText", "#30D158");

            SetBrush(res, "AccentAmber", "#FF9F0A");
            SetBrush(res, "AccentAmberTint", "#24FF9F0A");
            SetBrush(res, "AccentAmberText", "#FFD60A");

            SetBrush(res, "AccentRed", "#FF453A");
            SetBrush(res, "AccentRedTint", "#24FF453A");
            SetBrush(res, "AccentRedText", "#FF6961");

            res["CardShadowColor"] = Color.FromArgb(0x48, 0x00, 0x00, 0x00);
        }
        else
        {
            SetBrush(res, "BgCanvas", "#F5F5F7");
            SetBrush(res, "BgTitlebar", "#FAFAFC");
            SetBrush(res, "BgCard", "#FFFFFF");
            SetBrush(res, "BgInset", "#F2F2F7");
            SetBrush(res, "BgControl", "#FFFFFF");
            SetBrush(res, "BgControlHover", "#F0F0F5");
            SetBrush(res, "BgSegmentedTrough", "#E5E5EA");
            SetBrush(res, "BgSegmentedActive", "#FFFFFF");
            SetBrush(res, "BgPopover", "#F8FFFFFF");
            SetBrush(res, "BgPopoverHeader", "#FFFBFBFD");

            SetBrush(res, "BorderHairline", "#14000000");
            SetBrush(res, "BorderControl", "#1F000000");
            SetBrush(res, "BorderDivider", "#12000000");

            SetBrush(res, "TextPrimary", "#1D1D1F");
            SetBrush(res, "TextSecondary", "#6E6E73");
            SetBrush(res, "TextMuted", "#8E8E93");

            SetBrush(res, "AccentBlue", "#007AFF");
            SetBrush(res, "AccentBlueHover", "#0066D6");
            SetBrush(res, "AccentBluePressed", "#0055B3");
            SetBrush(res, "AccentBlueTint", "#14007AFF");
            SetBrush(res, "AccentBlueText", "#0066D6");

            SetBrush(res, "AccentGreen", "#34C759");
            SetBrush(res, "AccentGreenTint", "#1834C759");
            SetBrush(res, "AccentGreenText", "#1E8E3E");

            SetBrush(res, "AccentAmber", "#FF9500");
            SetBrush(res, "AccentAmberTint", "#18FF9500");
            SetBrush(res, "AccentAmberText", "#B25E00");

            SetBrush(res, "AccentRed", "#FF3B30");
            SetBrush(res, "AccentRedTint", "#14FF3B30");
            SetBrush(res, "AccentRedText", "#D70015");

            res["CardShadowColor"] = Color.FromArgb(0x18, 0x00, 0x00, 0x00);
        }
    }

    private static void SetBrush(ResourceDictionary res, string key, string hex)
    {
        var color = (Color)ColorConverter.ConvertFromString(hex);
        res[key] = new SolidColorBrush(color);
    }

    protected override void OnExit(ExitEventArgs e)
    {
        try
        {
            NativeCore.AirScreen_Shutdown();
        }
        catch
        {
            // Ignore if native DLL was not loaded
        }
        base.OnExit(e);
    }
}
