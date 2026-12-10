using System;
using System.Collections.Generic;

namespace AirScreen.App.Services;

public sealed record DisplayPreset(
    uint Width,
    uint Height,
    uint DpiScalePercent,
    string MainLabel,
    string CompactLabel,
    bool IsAuto = false);

public static class DisplayPresets
{
    public static IReadOnlyList<DisplayPreset> All { get; } = new[]
    {
        new DisplayPreset(
            1920, 1080, 100,
            "自动匹配副屏分辨率 · 推荐 (自适应任意 Windows)",
            "自动匹配副屏分辨率 (推荐)",
            IsAuto: true),
        new DisplayPreset(
            1920, 1080, 100,
            "1920 × 1080 @ 60Hz · 通用全高清 (16:9)",
            "1920 × 1080 (16:9 全高清)"),
        new DisplayPreset(
            2560, 1440, 125,
            "2560 × 1440 @ 60Hz · 2K 高分显示器 (16:9)",
            "2560 × 1440 (2K 16:9)"),
        new DisplayPreset(
            2560, 1600, 150,
            "2560 × 1600 @ 60Hz · 2.5K 宽屏本 (16:10)",
            "2560 × 1600 (2.5K 16:10)"),
        new DisplayPreset(
            1920, 1200, 125,
            "1920 × 1200 @ 60Hz · 全高清办公本 (16:10)",
            "1920 × 1200 (16:10 办公)"),
        new DisplayPreset(
            1800, 1200, 150,
            "1800 × 1200 @ 60Hz · 3:2 轻薄平板 (Surface Go)",
            "1800 × 1200 (3:2 平板)"),
        new DisplayPreset(
            1920, 1280, 150,
            "1920 × 1280 @ 60Hz · 3:2 高分平板 (Surface)",
            "1920 × 1280 (3:2 高分)"),
        new DisplayPreset(
            1440, 960, 100,
            "1440 × 960 @ 60Hz · 3:2 均衡低延迟",
            "1440 × 960 (3:2 低延迟)"),
        new DisplayPreset(
            1280, 720, 100,
            "1280 × 720 @ 60Hz · 弱网极速流畅 (16:9)",
            "1280 × 720 (弱网 16:9)")
    };

    public static string FormatMainLabel(int index, uint peerNativeW, uint peerNativeH)
    {
        if (index == 0 && peerNativeW >= 640 && peerNativeH >= 360)
        {
            (uint rw, uint rh, _) = ResolveResolution(0, peerNativeW, peerNativeH);
            string tag = (rw != peerNativeW || rh != peerNativeH)
                ? $"{peerNativeW}×{peerNativeH} → 优化至 {rw}×{rh}"
                : $"{rw}×{rh}";
            return $"自动匹配副屏分辨率 · 当前目标 {tag}";
        }
        int clamped = Math.Clamp(index, 0, All.Count - 1);
        return All[clamped].MainLabel;
    }

    public static string FormatCompactLabel(int index, uint peerNativeW, uint peerNativeH)
    {
        if (index == 0 && peerNativeW >= 640 && peerNativeH >= 360)
        {
            (uint rw, uint rh, _) = ResolveResolution(0, peerNativeW, peerNativeH);
            return $"自动匹配 ({rw}×{rh})";
        }
        int clamped = Math.Clamp(index, 0, All.Count - 1);
        return All[clamped].CompactLabel;
    }

    public static (uint w, uint h, uint dpi) ResolveResolution(int index, uint peerNativeW, uint peerNativeH)
    {
        int clamped = Math.Clamp(index, 0, All.Count - 1);
        DisplayPreset preset = All[clamped];
        if (!preset.IsAuto)
        {
            return (preset.Width, preset.Height, preset.DpiScalePercent);
        }

        if (peerNativeW >= 640 && peerNativeH >= 360)
        {
            double scaleW = peerNativeW > 2560 ? 2560.0 / peerNativeW : 1.0;
            double scaleH = peerNativeH > 1600 ? 1600.0 / peerNativeH : 1.0;
            double scale = Math.Min(scaleW, scaleH);

            uint w = RoundEven((uint)Math.Round(peerNativeW * scale));
            uint h = RoundEven((uint)Math.Round(peerNativeH * scale));
            uint dpi = ComputeRecommendedDpi(w, h);
            return (w, h, dpi);
        }

        return (1920u, 1080u, 100u);
    }

    public static uint ComputeRecommendedDpi(uint width, uint height)
    {
        if (width >= 2400) return 150u;
        bool isThreeByTwo = height > 0 && Math.Abs(((double)width / height) - 1.5) < 0.08;
        if (isThreeByTwo && width >= 1800) return 150u;
        if (width >= 1920 && height >= 1200) return 125u;
        return 100u;
    }

    public static uint RoundEven(uint v) => Math.Max(320u, (v + 1u) & ~1u);
}
