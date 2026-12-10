using System;
using System.Runtime.InteropServices;

namespace AirScreen.App.Interop;

public enum AirScreenDisplayPosition : int
{
    Right  = 0,
    Left   = 1,
    Top    = 2,
    Bottom = 3
}

public enum AirScreenWorkMode : int
{
    Extend     = 0,
    Mirror     = 1,
    MouseShare = 2
}

public enum AirScreenNetMedium : int
{
    Unknown  = 0,
    Usb4P2P  = 1,
    Ethernet = 2,
    WiFi5G   = 3,
    WiFi24G  = 4,
    Loopback = 5
}

[StructLayout(LayoutKind.Sequential, Pack = 4)]
public struct AirScreenDisplayMode
{
    public uint Width;
    public uint Height;
    public uint RefreshHz;
    public uint DpiScalePercent;
    public AirScreenDisplayPosition Position;
}

[StructLayout(LayoutKind.Sequential, CharSet = CharSet.Ansi)]
public struct AirScreenTelemetry
{
    public uint ActiveWidth;
    public uint ActiveHeight;
    public float CaptureFps;
    public float EncodeFps;
    public float RenderFps;
    public float CaptureTimeMs;
    public float EncodeTimeMs;
    public float NetworkRttMs;
    public float DecodeTimeMs;
    public float RenderTimeMs;
    public float EstimatedE2EMs;
    public uint BitrateKbps;
    public uint NackSentCount;
    public uint PliIdrCount;
    public AirScreenNetMedium ActiveMedium;

    [MarshalAs(UnmanagedType.ByValTStr, SizeConst = 64)]
    public string ActivePeerIp;

    [MarshalAs(UnmanagedType.ByValTStr, SizeConst = 128)]
    public string GpuEncoderName;
}

[UnmanagedFunctionPointer(CallingConvention.StdCall)]
public delegate void OnDeviceDiscoveredDelegate(
    IntPtr deviceIdPtr,
    IntPtr deviceNamePtr,
    IntPtr bestIpPtr,
    int mediumType,
    uint nativeWidth,
    uint nativeHeight);

[UnmanagedFunctionPointer(CallingConvention.StdCall)]
public delegate void OnSessionStateChangedDelegate(
    int newState,
    int errorCode,
    IntPtr statusMessageUtf8Ptr);

[UnmanagedFunctionPointer(CallingConvention.StdCall)]
public delegate void OnTelemetryUpdatedDelegate(
    IntPtr telemetryPtr);

public static class NativeCore
{
    private const string DllName = "airscreen-core.dll";

    [DllImport(DllName, CallingConvention = CallingConvention.StdCall, CharSet = CharSet.Ansi)]
    public static extern int AirScreen_Initialize([MarshalAs(UnmanagedType.LPUTF8Str)] string logFilePath);

    [DllImport(DllName, CallingConvention = CallingConvention.StdCall)]
    public static extern void AirScreen_Shutdown();

    [DllImport(DllName, CallingConvention = CallingConvention.StdCall)]
    public static extern int AirScreen_CheckDriverStatus(out int outBackendType);

    [DllImport(DllName, CallingConvention = CallingConvention.StdCall, CharSet = CharSet.Ansi)]
    public static extern int AirScreen_InstallDriver([MarshalAs(UnmanagedType.LPUTF8Str)] string driverDir);

    [DllImport(DllName, CallingConvention = CallingConvention.StdCall)]
    public static extern int AirScreen_UninstallDriver();

    [DllImport(DllName, CallingConvention = CallingConvention.StdCall)]
    public static extern int AirScreen_HostStartDiscovery(
        OnDeviceDiscoveredDelegate onDiscovered,
        OnSessionStateChangedDelegate onStateChanged,
        OnTelemetryUpdatedDelegate onTelemetry);

    [DllImport(DllName, CallingConvention = CallingConvention.StdCall, CharSet = CharSet.Ansi)]
    public static extern int AirScreen_HostStartExtendSession(
        [MarshalAs(UnmanagedType.LPUTF8Str)] string targetIp,
        ushort targetPort,
        ref AirScreenDisplayMode desiredMode,
        uint targetBitrateKbps);

    [DllImport(DllName, CallingConvention = CallingConvention.StdCall, CharSet = CharSet.Ansi)]
    public static extern int AirScreen_HostStartSession(
        [MarshalAs(UnmanagedType.LPUTF8Str)] string targetIp,
        ushort targetPort,
        ref AirScreenDisplayMode desiredMode,
        uint targetBitrateKbps,
        int workMode);

    [DllImport(DllName, CallingConvention = CallingConvention.StdCall)]
    public static extern int AirScreen_HostRecallCursorFromRemote();

    [DllImport(DllName, CallingConvention = CallingConvention.StdCall)]
    public static extern int AirScreen_HostConfigureKmShare(
        float sensitivity,
        int edgeThresholdPx);

    [DllImport(DllName, CallingConvention = CallingConvention.StdCall)]
    public static extern int AirScreen_HostUpdateDisplayMode(
        ref AirScreenDisplayMode newMode,
        uint newBitrateKbps);

    [DllImport(DllName, CallingConvention = CallingConvention.StdCall)]
    public static extern int AirScreen_HostStopSession();

    [DllImport(DllName, CallingConvention = CallingConvention.StdCall)]
    public static extern int AirScreen_HostSetTopology(int extendMode);

    [DllImport(DllName, CallingConvention = CallingConvention.StdCall, CharSet = CharSet.Ansi)]
    public static extern int AirScreen_ClientStartListening(
        [MarshalAs(UnmanagedType.LPUTF8Str)] string customDeviceName,
        ushort listenPort,
        IntPtr renderHwnd,
        OnSessionStateChangedDelegate onStateChanged,
        OnTelemetryUpdatedDelegate onTelemetry);

    [DllImport(DllName, CallingConvention = CallingConvention.StdCall)]
    public static extern int AirScreen_ClientSetFullscreen([MarshalAs(UnmanagedType.I1)] bool fullscreen);

    [DllImport(DllName, CallingConvention = CallingConvention.StdCall)]
    public static extern int AirScreen_ClientToggleStatsOverlay([MarshalAs(UnmanagedType.I1)] bool showOverlay);

    [DllImport(DllName, CallingConvention = CallingConvention.StdCall)]
    public static extern int AirScreen_ClientStopListening();

    public static string PtrToUtf8(IntPtr ptr)
    {
        return ptr == IntPtr.Zero ? string.Empty : (Marshal.PtrToStringUTF8(ptr) ?? string.Empty);
    }
}
