using System;
using System.IO;
using System.Text.Json;
using AirScreen.App.Interop;

namespace AirScreen.App.Services;

public class AirScreenUserConfig
{
    public bool OnboardingCompleted { get; set; } = false;
    public string RoleMode { get; set; } = ""; // "", "Host", or "Client"
    public string CustomDeviceName { get; set; } = Environment.MachineName + "-副屏";
    public string LastConnectedIp { get; set; } = "";
    public ushort ControlPort { get; set; } = 47890;
    public int PresetResolutionIndex { get; set; } = 0; // 0 = Auto-match receiver resolution
    public int RefreshHz { get; set; } = 60;
    public uint TargetBitrateKbps { get; set; } = 15000;
    public AirScreenDisplayPosition DisplayPosition { get; set; } = AirScreenDisplayPosition.Right;
    public AirScreenWorkMode WorkMode { get; set; } = AirScreenWorkMode.Extend;
    public bool AutoReconnect { get; set; } = true;
    public string ThemeMode { get; set; } = "Light";
    public string KmTargetType { get; set; } = "Windows"; // "Windows" or "Android"
    public bool AndroidPreferUsb { get; set; } = true;
    public double KmSensitivity { get; set; } = 1.0;
    public int KmEdgeThresholdPx { get; set; } = 24;
    public bool KmClipboardSync { get; set; } = true;
    public bool AutoStartEnabled { get; set; } = false;
    public string AutoStartAction { get; set; } = "Extend"; // "Extend", "MouseShare", "Mirror", "None"
    public bool AutoStartMinimized { get; set; } = false;
}

public static class ConfigService
{
    private static readonly string ConfigDir = Path.Combine(
        Environment.GetFolderPath(Environment.SpecialFolder.LocalApplicationData),
        "AirScreen");

    private static readonly string ConfigPath = Path.Combine(ConfigDir, "config.json");

    public static AirScreenUserConfig Load()
    {
        try
        {
            if (File.Exists(ConfigPath))
            {
                string json = File.ReadAllText(ConfigPath);
                return JsonSerializer.Deserialize<AirScreenUserConfig>(json) ?? new AirScreenUserConfig();
            }
        }
        catch
        {
            // Ignore corrupt config and use defaults
        }
        return new AirScreenUserConfig();
    }

    public static void Save(AirScreenUserConfig config)
    {
        try
        {
            Directory.CreateDirectory(ConfigDir);
            var opts = new JsonSerializerOptions { WriteIndented = true };
            File.WriteAllText(ConfigPath, JsonSerializer.Serialize(config, opts));
        }
        catch
        {
            // Ignore write errors
        }
    }
}
