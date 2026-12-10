using System;
using Microsoft.Win32;

namespace AirScreen.App.Services;

public sealed record DeviceHardwareInfo(
    string Manufacturer,
    string ProductName,
    string Family,
    string BaseBoardProduct,
    bool IsSurface,
    string DisplayLabel);

public static class DeviceIdentityService
{
    private const string BiosRegPath = @"HARDWARE\DESCRIPTION\System\BIOS";
    private const string SysInfoRegPath = @"SYSTEM\CurrentControlSet\Control\SystemInformation";

    public static bool IsSurfaceHardware(
        string? manufacturer,
        string? productName,
        string? family,
        string? baseBoardProduct)
    {
        return ContainsSurface(productName)
            || ContainsSurface(family)
            || ContainsSurface(baseBoardProduct);
    }

    public static string ResolveSurfaceDisplayLabel(
        string? productName,
        string? family,
        string? baseBoardProduct)
    {
        if (ContainsSurface(productName)) return productName!.Trim();
        if (ContainsSurface(baseBoardProduct)) return baseBoardProduct!.Trim();
        if (ContainsSurface(family)) return family!.Trim();
        return "Microsoft Surface";
    }

    public static DeviceHardwareInfo DetectCurrentDevice(bool forceSimulateSurface = false)
    {
        if (forceSimulateSurface)
        {
            return new DeviceHardwareInfo(
                "Microsoft Corporation",
                "Surface Go (Simulated)",
                "Surface",
                "Surface Go",
                true,
                "Surface Go");
        }

        string manufacturer = "";
        string productName = "";
        string family = "";
        string baseBoardProduct = "";

        try
        {
            using RegistryKey? biosKey = Registry.LocalMachine.OpenSubKey(BiosRegPath);
            if (biosKey != null)
            {
                manufacturer = ReadStringValue(biosKey, "SystemManufacturer");
                productName = ReadStringValue(biosKey, "SystemProductName");
                family = ReadStringValue(biosKey, "SystemFamily");
                baseBoardProduct = ReadStringValue(biosKey, "BaseBoardProduct");
            }
        }
        catch
        {
            // Ignore registry access failures cleanly
        }

        if (string.IsNullOrWhiteSpace(manufacturer) || string.IsNullOrWhiteSpace(productName))
        {
            try
            {
                using RegistryKey? sysKey = Registry.LocalMachine.OpenSubKey(SysInfoRegPath);
                if (sysKey != null)
                {
                    if (string.IsNullOrWhiteSpace(manufacturer))
                        manufacturer = ReadStringValue(sysKey, "SystemManufacturer");
                    if (string.IsNullOrWhiteSpace(productName))
                        productName = ReadStringValue(sysKey, "SystemProductName");
                }
            }
            catch
            {
                // Ignore fallback registry access failures cleanly
            }
        }

        bool isSurface = IsSurfaceHardware(manufacturer, productName, family, baseBoardProduct);
        string displayLabel = isSurface
            ? ResolveSurfaceDisplayLabel(productName, family, baseBoardProduct)
            : (!string.IsNullOrWhiteSpace(family)
                ? family.Trim()
                : (!string.IsNullOrWhiteSpace(productName) ? productName.Trim() : "Windows PC"));

        return new DeviceHardwareInfo(
            manufacturer.Trim(),
            productName.Trim(),
            family.Trim(),
            baseBoardProduct.Trim(),
            isSurface,
            displayLabel);
    }

    private static bool ContainsSurface(string? value) =>
        !string.IsNullOrWhiteSpace(value)
        && value.Contains("surface", StringComparison.OrdinalIgnoreCase);

    private static string ReadStringValue(RegistryKey key, string valueName) =>
        key.GetValue(valueName) is string s ? s.Trim() : "";

    public static bool SupportsVirtualDisplayDriver => Environment.OSVersion.Version.Build >= 14393;

    public static string GetFriendlyWindowsVersion()
    {
        int build = Environment.OSVersion.Version.Build;
        if (build >= 26100) return "Windows 11 24H2+";
        if (build >= 22631) return "Windows 11 23H2";
        if (build >= 22621) return "Windows 11 22H2";
        if (build >= 22000) return "Windows 11";
        if (build >= 19045) return "Windows 10 22H2";
        if (build >= 19041) return "Windows 10";
        if (build >= 17763) return "Windows 10 1809+";
        if (build >= 14393) return "Windows 10 1607+";
        if (build >= 10240) return "Windows 10";
        return $"Windows (Build {build})";
    }
}
