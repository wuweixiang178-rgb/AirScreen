using System;
using System.Collections.Generic;
using System.Diagnostics;
using System.IO;
using System.Net;
using System.Net.Sockets;
using System.Text;
using System.Text.RegularExpressions;
using System.Threading;
using System.Threading.Tasks;

namespace AirScreen.App.Services;

public sealed record AndroidPhoneInfo(
    string Serial,
    string Model,
    int SdkVersion,
    int ScreenWidth,
    int ScreenHeight,
    string? WlanIp,
    bool IsAuthorized,
    string StatusDetail);

public sealed record AndroidDeployResult(
    bool Success,
    string TargetIp,
    bool UsingUsbTunnel,
    string ClipboardHost,
    ushort ClipboardPort,
    string Message,
    AndroidPhoneInfo? Phone);

/// <summary>
/// Manages ADB discovery, rootless DEX deployment, and USB low-latency UDP↔TCP tunneling
/// so the Host's KmShareHostEngine can seamlessly cross onto Android 11+ phones via /dev/uhid.
/// </summary>
public sealed class AndroidAdbService : IDisposable
{
    public const ushort DefaultUdpPort = 47891;
    public const ushort DefaultDiscoveryPort = 47890;
    public const ushort DefaultClipboardPort = 47892;
    public const ushort DefaultUsbTunnelPort = 47893;

    private Process? _remoteServerProc;
    private CancellationTokenSource? _tunnelCts;
    private UdpClient? _udpBridgeSock;
    private TcpClient? _tcpTunnelClient;
    private string? _activeSerial;
    private readonly SemaphoreSlim _lifecycleLock = new(1, 1);

    public bool IsRunning => _remoteServerProc != null && !_remoteServerProc.HasExited;
    public string? ActiveTargetIp { get; private set; }
    public bool ActiveUsingUsbTunnel { get; private set; }

    public static string? FindAdbExecutable()
    {
        string appDir = AppDomain.CurrentDomain.BaseDirectory;
        string bundled = Path.Combine(appDir, "tools", "adb.exe");
        if (File.Exists(bundled)) return bundled;

        string bundledFlat = Path.Combine(appDir, "adb.exe");
        if (File.Exists(bundledFlat)) return bundledFlat;

        string localSdk = Path.Combine(
            Environment.GetFolderPath(Environment.SpecialFolder.LocalApplicationData),
            "Android", "Sdk", "platform-tools", "adb.exe");
        if (File.Exists(localSdk)) return localSdk;

        foreach (string envVar in new[] { "ANDROID_HOME", "ANDROID_SDK_ROOT" })
        {
            string? val = Environment.GetEnvironmentVariable(envVar);
            if (!string.IsNullOrWhiteSpace(val))
            {
                string cand = Path.Combine(val, "platform-tools", "adb.exe");
                if (File.Exists(cand)) return cand;
            }
        }

        string? pathEnv = Environment.GetEnvironmentVariable("PATH");
        if (!string.IsNullOrWhiteSpace(pathEnv))
        {
            foreach (string dir in pathEnv.Split(Path.PathSeparator, StringSplitOptions.RemoveEmptyEntries))
            {
                try
                {
                    string cand = Path.Combine(dir.Trim(), "adb.exe");
                    if (File.Exists(cand)) return cand;
                }
                catch
                {
                }
            }
        }
        return null;
    }

    public static string? FindServerDexPath()
    {
        string appDir = AppDomain.CurrentDomain.BaseDirectory;
        string[] candidates =
        {
            Path.Combine(appDir, "android", "android_km_server.dex"),
            Path.Combine(appDir, "android_km_server.dex"),
            Path.GetFullPath(Path.Combine(appDir, "..", "..", "..", "android", "build", "android_km_server.dex")),
        };
        foreach (string c in candidates)
        {
            if (File.Exists(c)) return c;
        }
        return null;
    }

    public async Task<IReadOnlyList<AndroidPhoneInfo>> DetectConnectedPhonesAsync(CancellationToken ct = default)
    {
        var results = new List<AndroidPhoneInfo>();
        string? adb = FindAdbExecutable();
        if (adb == null) return results;

        (int rc, string stdout, _) = await RunAdbAsync(adb, "devices -l", 5000, ct);
        if (rc != 0) return results;

        foreach (string rawLine in stdout.Split(new[] { '\r', '\n' }, StringSplitOptions.RemoveEmptyEntries))
        {
            string line = rawLine.Trim();
            if (line.StartsWith("List of devices", StringComparison.OrdinalIgnoreCase) || line.StartsWith("*"))
                continue;

            string[] parts = Regex.Split(line, @"\s+");
            if (parts.Length < 2) continue;
            string serial = parts[0];
            string state = parts[1];

            if (!string.Equals(state, "device", StringComparison.OrdinalIgnoreCase))
            {
                string msg = string.Equals(state, "unauthorized", StringComparison.OrdinalIgnoreCase)
                    ? "请在手机屏幕上点击「允许 USB 调试」"
                    : $"设备状态异常 ({state})";
                results.Add(new AndroidPhoneInfo(serial, serial, 0, 1080, 2400, null, false, msg));
                continue;
            }

            string model = ExtractTokenValue(line, "model:")?.Replace('_', ' ') ?? serial;
            string sdkStr = (await RunAdbAsync(adb, $"-s \"{serial}\" shell getprop ro.build.version.sdk", 3000, ct)).stdout.Trim();
            _ = int.TryParse(sdkStr, out int sdk);

            if (string.Equals(model, serial, StringComparison.Ordinal))
            {
                string propModel = (await RunAdbAsync(adb, $"-s \"{serial}\" shell getprop ro.product.model", 3000, ct)).stdout.Trim();
                if (!string.IsNullOrWhiteSpace(propModel)) model = propModel;
            }

            (int sw, int sh) = await QueryScreenSizeAsync(adb, serial, ct);
            string? wlanIp = await QueryWlanIpAsync(adb, serial, ct);

            string detail = sdk >= 30
                ? $"Android SDK {sdk} · {sw}×{sh}" + (wlanIp != null ? $" · Wi-Fi {wlanIp}" : " · 仅 USB")
                : $"Android 版本过低 (SDK {sdk} < 30)，免 Root UHID 需 Android 11+";

            results.Add(new AndroidPhoneInfo(serial, model, sdk, sw, sh, wlanIp, true, detail));
        }

        return results;
    }

    public async Task<AndroidDeployResult> DeployAndStartAsync(
        bool preferUsb,
        Action<string>? onProgress = null,
        CancellationToken ct = default)
    {
        await _lifecycleLock.WaitAsync(ct);
        try
        {
            string? adb = FindAdbExecutable();
            if (adb == null)
            {
                return new AndroidDeployResult(false, "", false, "127.0.0.1", DefaultClipboardPort,
                    "未找到 adb.exe，请确保安装目录包含 tools\\adb.exe", null);
            }

            string? dexPath = FindServerDexPath();
            if (dexPath == null)
            {
                return new AndroidDeployResult(false, "", false, "127.0.0.1", DefaultClipboardPort,
                    "未找到 android_km_server.dex 服务组件", null);
            }

            onProgress?.Invoke("正在扫描已连接的 Android 手机...");
            var phones = await DetectConnectedPhonesAsync(ct);
            if (phones.Count == 0)
            {
                return new AndroidDeployResult(false, "", false, "127.0.0.1", DefaultClipboardPort,
                    "未检测到手机：请用数据线连接并开启「开发者选项 -> USB 调试」", null);
            }

            AndroidPhoneInfo phone = phones[0];
            if (!phone.IsAuthorized)
            {
                return new AndroidDeployResult(false, "", false, "127.0.0.1", DefaultClipboardPort,
                    phone.StatusDetail, phone);
            }
            if (phone.SdkVersion > 0 && phone.SdkVersion < 30)
            {
                return new AndroidDeployResult(false, "", false, "127.0.0.1", DefaultClipboardPort,
                    phone.StatusDetail, phone);
            }

            await StopInternalAsync();
            _activeSerial = phone.Serial;

            // Kill any orphaned server from prior crash
            await RunAdbAsync(adb, $"-s \"{phone.Serial}\" shell \"pkill -f AndroidAirScreenKmServer || true\"", 3000, ct);

            onProgress?.Invoke($"正在推送 UHID 键鼠引擎到 {phone.Model}...");
            const string remoteDex = "/data/local/tmp/airscreen_km_server.dex";
            (int pushRc, _, string pushErr) = await RunAdbAsync(
                adb, $"-s \"{phone.Serial}\" push \"{dexPath}\" {remoteDex}", 10000, ct);
            if (pushRc != 0)
            {
                return new AndroidDeployResult(false, "", false, "127.0.0.1", DefaultClipboardPort,
                    $"推送服务失败：{pushErr}", phone);
            }

            onProgress?.Invoke($"正在免 Root 启动 {phone.Model} 虚拟键鼠驱动...");
            var psi = new ProcessStartInfo
            {
                FileName = adb,
                Arguments = $"-s \"{phone.Serial}\" shell CLASSPATH={remoteDex} app_process / AndroidAirScreenKmServer {DefaultUdpPort} {DefaultDiscoveryPort} {DefaultClipboardPort} {DefaultUsbTunnelPort} {phone.ScreenWidth} {phone.ScreenHeight}",
                UseShellExecute = false,
                CreateNoWindow = true,
                RedirectStandardOutput = true,
                RedirectStandardError = true,
                StandardOutputEncoding = Encoding.UTF8,
                StandardErrorEncoding = Encoding.UTF8,
            };

            var readyTcs = new TaskCompletionSource<bool>(TaskCreationOptions.RunContinuationsAsynchronously);
            var errSb = new StringBuilder();
            var proc = new Process { StartInfo = psi, EnableRaisingEvents = true };
            proc.OutputDataReceived += (_, e) =>
            {
                if (e.Data != null && e.Data.StartsWith("READY", StringComparison.OrdinalIgnoreCase))
                {
                    readyTcs.TrySetResult(true);
                }
            };
            proc.ErrorDataReceived += (_, e) =>
            {
                if (!string.IsNullOrWhiteSpace(e.Data))
                {
                    lock (errSb) errSb.AppendLine(e.Data);
                }
            };
            proc.Exited += (_, _) => readyTcs.TrySetResult(false);

            proc.Start();
            proc.BeginOutputReadLine();
            proc.BeginErrorReadLine();
            _remoteServerProc = proc;

            Task timeoutTask = Task.Delay(5000, ct);
            Task finished = await Task.WhenAny(readyTcs.Task, timeoutTask);
            bool ready = (finished == readyTcs.Task) && await readyTcs.Task;
            if (!ready)
            {
                string errDetail;
                lock (errSb) errDetail = errSb.ToString().Trim();
                await StopInternalAsync();
                string hint = string.IsNullOrEmpty(errDetail)
                    ? "手机端 UHID 启动超时，请确认设备允许 USB 调试（安全设置）且支持 /dev/uhid"
                    : $"手机端启动失败：{errDetail}";
                return new AndroidDeployResult(false, "", false, "127.0.0.1", DefaultClipboardPort, hint, phone);
            }

            // Always forward clipboard over USB when connected via ADB so it works regardless of Wi-Fi AP isolation
            await RunAdbAsync(adb, $"-s \"{phone.Serial}\" forward tcp:{DefaultClipboardPort} tcp:{DefaultClipboardPort}", 3000, ct);

            bool useUsbTunnel = preferUsb || string.IsNullOrWhiteSpace(phone.WlanIp);
            if (useUsbTunnel)
            {
                (int fwdRc, _, string fwdErr) = await RunAdbAsync(
                    adb, $"-s \"{phone.Serial}\" forward tcp:{DefaultUsbTunnelPort} tcp:{DefaultUsbTunnelPort}", 3000, ct);
                if (fwdRc != 0)
                {
                    await StopInternalAsync();
                    return new AndroidDeployResult(false, "", false, "127.0.0.1", DefaultClipboardPort,
                        $"ADB 端口映射失败：{fwdErr}", phone);
                }

                await StartUsbUdpTunnelAsync(ct);
                ActiveTargetIp = "127.0.0.1";
                ActiveUsingUsbTunnel = true;
                return new AndroidDeployResult(
                    true,
                    "127.0.0.1",
                    true,
                    "127.0.0.1",
                    DefaultClipboardPort,
                    $"{phone.Model} 已就绪 (USB 极速直连 · {phone.ScreenWidth}×{phone.ScreenHeight})",
                    phone);
            }
            else
            {
                string targetIp = phone.WlanIp!;
                ActiveTargetIp = targetIp;
                ActiveUsingUsbTunnel = false;
                return new AndroidDeployResult(
                    true,
                    targetIp,
                    false,
                    "127.0.0.1",
                    DefaultClipboardPort,
                    $"{phone.Model} 已就绪 (Wi-Fi {targetIp} · {phone.ScreenWidth}×{phone.ScreenHeight})",
                    phone);
            }
        }
        finally
        {
            _lifecycleLock.Release();
        }
    }

    private async Task StartUsbUdpTunnelAsync(CancellationToken ct)
    {
        _tunnelCts = new CancellationTokenSource();
        CancellationToken token = _tunnelCts.Token;

        var tcp = new TcpClient { NoDelay = true };
        await tcp.ConnectAsync(IPAddress.Loopback, DefaultUsbTunnelPort, ct);
        _tcpTunnelClient = tcp;

        var udp = new UdpClient(new IPEndPoint(IPAddress.Loopback, DefaultUdpPort));
        _udpBridgeSock = udp;

        IPEndPoint hostEndpoint = new(IPAddress.Loopback, DefaultDiscoveryPort);
        var tcpWriteLock = new SemaphoreSlim(1, 1);
        NetworkStream tcpStream = tcp.GetStream();

        // Task A: PC Host (UDP -> 127.0.0.1:47891) -> TCP 47893 -> Android phone
        _ = Task.Run(async () =>
        {
            try
            {
                while (!token.IsCancellationRequested)
                {
                    UdpReceiveResult rx = await udp.ReceiveAsync(token);
                    hostEndpoint = rx.RemoteEndPoint;
                    if (rx.Buffer.Length == 0 || rx.Buffer.Length > 512) continue;

                    byte[] frame = new byte[2 + rx.Buffer.Length];
                    frame[0] = (byte)(rx.Buffer.Length & 0xFF);
                    frame[1] = (byte)((rx.Buffer.Length >> 8) & 0xFF);
                    Buffer.BlockCopy(rx.Buffer, 0, frame, 2, rx.Buffer.Length);

                    await tcpWriteLock.WaitAsync(token);
                    try
                    {
                        await tcpStream.WriteAsync(frame, 0, frame.Length, token);
                    }
                    finally
                    {
                        tcpWriteLock.Release();
                    }
                }
            }
            catch
            {
            }
        }, token);

        // Task B: Android phone replies (TCP 47893) -> UDP 47891 -> PC Host (127.0.0.1:47890)
        _ = Task.Run(async () =>
        {
            byte[] hdr = new byte[2];
            try
            {
                while (!token.IsCancellationRequested)
                {
                    if (!await ReadExactAsync(tcpStream, hdr, 2, token)) break;
                    int len = hdr[0] | (hdr[1] << 8);
                    if (len <= 0 || len > 512) break;
                    byte[] payload = new byte[len];
                    if (!await ReadExactAsync(tcpStream, payload, len, token)) break;
                    await udp.SendAsync(payload, len, hostEndpoint);
                }
            }
            catch
            {
            }
        }, token);
    }

    private static async Task<bool> ReadExactAsync(Stream stream, byte[] buf, int count, CancellationToken ct)
    {
        int read = 0;
        while (read < count)
        {
            int n = await stream.ReadAsync(buf, read, count - read, ct);
            if (n <= 0) return false;
            read += n;
        }
        return true;
    }

    public async Task StopAsync()
    {
        await _lifecycleLock.WaitAsync();
        try
        {
            await StopInternalAsync();
        }
        finally
        {
            _lifecycleLock.Release();
        }
    }

    private async Task StopInternalAsync()
    {
        ActiveTargetIp = null;
        ActiveUsingUsbTunnel = false;

        try { _tunnelCts?.Cancel(); } catch { }
        try { _udpBridgeSock?.Close(); } catch { }
        try { _tcpTunnelClient?.Close(); } catch { }
        _udpBridgeSock = null;
        _tcpTunnelClient = null;
        _tunnelCts?.Dispose();
        _tunnelCts = null;

        if (_remoteServerProc != null)
        {
            try
            {
                if (!_remoteServerProc.HasExited)
                {
                    _remoteServerProc.Kill(entireProcessTree: true);
                }
            }
            catch
            {
            }
            _remoteServerProc.Dispose();
            _remoteServerProc = null;
        }

        string? adb = FindAdbExecutable();
        if (adb != null && !string.IsNullOrWhiteSpace(_activeSerial))
        {
            string serial = _activeSerial;
            await RunAdbAsync(adb, $"-s \"{serial}\" shell \"pkill -f AndroidAirScreenKmServer || true\"", 2000, CancellationToken.None);
            await RunAdbAsync(adb, $"-s \"{serial}\" forward --remove tcp:{DefaultUsbTunnelPort}", 2000, CancellationToken.None);
            await RunAdbAsync(adb, $"-s \"{serial}\" forward --remove tcp:{DefaultClipboardPort}", 2000, CancellationToken.None);
        }
        _activeSerial = null;
    }

    private static async Task<(int w, int h)> QueryScreenSizeAsync(string adb, string serial, CancellationToken ct)
    {
        (_, string outText, _) = await RunAdbAsync(adb, $"-s \"{serial}\" shell wm size", 3000, ct);
        Match m = Regex.Match(outText, @"(\d{3,4})x(\d{3,4})");
        if (m.Success &&
            int.TryParse(m.Groups[1].Value, out int w) &&
            int.TryParse(m.Groups[2].Value, out int h) &&
            w > 0 && h > 0)
        {
            return (w, h);
        }
        return (1080, 2400);
    }

    private static async Task<string?> QueryWlanIpAsync(string adb, string serial, CancellationToken ct)
    {
        (_, string outText, _) = await RunAdbAsync(adb, $"-s \"{serial}\" shell ip -4 addr show wlan0", 3000, ct);
        Match m = Regex.Match(outText, @"inet\s+(\d+\.\d+\.\d+\.\d+)/");
        if (m.Success) return m.Groups[1].Value;

        (_, string routeText, _) = await RunAdbAsync(adb, $"-s \"{serial}\" shell ip route", 3000, ct);
        Match m2 = Regex.Match(routeText, @"src\s+(\d+\.\d+\.\d+\.\d+)");
        return m2.Success ? m2.Groups[1].Value : null;
    }

    private static string? ExtractTokenValue(string line, string prefix)
    {
        int idx = line.IndexOf(prefix, StringComparison.OrdinalIgnoreCase);
        if (idx < 0) return null;
        int start = idx + prefix.Length;
        int end = line.IndexOf(' ', start);
        return end < 0 ? line.Substring(start) : line.Substring(start, end - start);
    }

    private static async Task<(int exitCode, string stdout, string stderr)> RunAdbAsync(
        string adbPath,
        string args,
        int timeoutMs,
        CancellationToken ct)
    {
        try
        {
            var psi = new ProcessStartInfo
            {
                FileName = adbPath,
                Arguments = args,
                UseShellExecute = false,
                CreateNoWindow = true,
                RedirectStandardOutput = true,
                RedirectStandardError = true,
                StandardOutputEncoding = Encoding.UTF8,
                StandardErrorEncoding = Encoding.UTF8,
            };
            using var proc = Process.Start(psi);
            if (proc == null) return (-1, "", "无法启动 adb");

            Task<string> outTask = proc.StandardOutput.ReadToEndAsync(ct);
            Task<string> errTask = proc.StandardError.ReadToEndAsync(ct);
            using var timeoutCts = CancellationTokenSource.CreateLinkedTokenSource(ct);
            timeoutCts.CancelAfter(timeoutMs);

            try
            {
                await proc.WaitForExitAsync(timeoutCts.Token);
                return (proc.ExitCode, await outTask, await errTask);
            }
            catch
            {
                try { if (!proc.HasExited) proc.Kill(entireProcessTree: true); } catch { }
                return (-1, "", "ADB 命令超时");
            }
        }
        catch (Exception ex)
        {
            return (-1, "", ex.Message);
        }
    }

    public void Dispose()
    {
        try { StopAsync().GetAwaiter().GetResult(); } catch { }
        _lifecycleLock.Dispose();
    }
}
