using System;
using System.IO;
using Microsoft.Win32;

namespace AirScreen.App.Services;

public static class AutoStartService
{
    private const string RunSubKeyPath = @"Software\Microsoft\Windows\CurrentVersion\Run";
    private const string ValueName = "AirScreen";

    public static string ResolveExecutablePath()
    {
        string? procPath = Environment.ProcessPath;
        if (!string.IsNullOrWhiteSpace(procPath) &&
            procPath.EndsWith(".exe", StringComparison.OrdinalIgnoreCase) &&
            !procPath.EndsWith("dotnet.exe", StringComparison.OrdinalIgnoreCase))
        {
            return procPath;
        }
        return Path.Combine(AppContext.BaseDirectory, "AirScreen.exe");
    }

    public static string BuildRunCommand() => $"\"{ResolveExecutablePath()}\" --autostart";

    public static bool IsRegistered()
    {
        try
        {
            using RegistryKey? key = Registry.CurrentUser.OpenSubKey(RunSubKeyPath, writable: false);
            return key?.GetValue(ValueName) is string val && !string.IsNullOrWhiteSpace(val);
        }
        catch
        {
            return false;
        }
    }

    public static bool SetEnabled(bool enabled, out string errorMessage)
    {
        errorMessage = "";
        try
        {
            using RegistryKey? key = Registry.CurrentUser.CreateSubKey(RunSubKeyPath, writable: true);
            if (key == null)
            {
                errorMessage = "无法打开 Windows 启动项注册表键值";
                return false;
            }

            if (enabled)
            {
                key.SetValue(ValueName, BuildRunCommand(), RegistryValueKind.String);
            }
            else
            {
                key.DeleteValue(ValueName, throwOnMissingValue: false);
            }
            return true;
        }
        catch (Exception ex)
        {
            errorMessage = ex.Message;
            return false;
        }
    }

    public static void RefreshPathIfRegistered()
    {
        try
        {
            using RegistryKey? key = Registry.CurrentUser.OpenSubKey(RunSubKeyPath, writable: true);
            if (key?.GetValue(ValueName) is string existing && !string.IsNullOrWhiteSpace(existing))
            {
                string desired = BuildRunCommand();
                if (!string.Equals(existing, desired, StringComparison.OrdinalIgnoreCase))
                {
                    key.SetValue(ValueName, desired, RegistryValueKind.String);
                }
            }
        }
        catch
        {
            // Ignore non-fatal registry refresh errors
        }
    }
}
