using System;
using System.IO;
using System.Net.Sockets;
using System.Runtime.InteropServices;
using System.Security.Cryptography;
using System.Text;
using System.Threading;
using System.Threading.Tasks;
using System.Windows;
using System.Windows.Threading;

namespace AirScreen.App.Services;

/// <summary>
/// Bidirectional UTF-8 clipboard bridge between Windows (WM_CLIPBOARDUPDATE) and Android (TCP 47892).
/// Prevents echo loops by hashing the last remote text written locally.
/// </summary>
public sealed class ClipboardSyncService : IDisposable
{
    public const int WmClipboardUpdate = 0x031D;
    private const byte MsgText = 0x10;
    private const int MaxBytes = 64 * 1024;

    [DllImport("user32.dll", SetLastError = true)]
    private static extern bool AddClipboardFormatListener(IntPtr hwnd);

    [DllImport("user32.dll", SetLastError = true)]
    private static extern bool RemoveClipboardFormatListener(IntPtr hwnd);

    private readonly Dispatcher _dispatcher;
    private IntPtr _hwnd;
    private bool _listenerAttached;
    private CancellationTokenSource? _cts;
    private TcpClient? _client;
    private readonly SemaphoreSlim _writeLock = new(1, 1);

    private string _lastSyncedHash = "";
    private bool _suppressNextLocalChange;
    private bool _enabled;

    public event Action<string>? StatusChanged;

    public ClipboardSyncService(Dispatcher dispatcher)
    {
        _dispatcher = dispatcher;
    }

    public void AttachWindow(IntPtr hwnd)
    {
        if (hwnd == IntPtr.Zero || _listenerAttached) return;
        _hwnd = hwnd;
        _listenerAttached = AddClipboardFormatListener(hwnd);
    }

    public void Start(string host, ushort port)
    {
        Stop();
        _enabled = true;
        _cts = new CancellationTokenSource();
        CancellationToken ct = _cts.Token;
        _ = Task.Run(() => ConnectionLoopAsync(host, port, ct), ct);
    }

    public void Stop()
    {
        _enabled = false;
        try { _cts?.Cancel(); } catch { }
        try { _client?.Close(); } catch { }
        _client = null;
        _cts?.Dispose();
        _cts = null;
    }

    public void OnLocalClipboardChanged()
    {
        if (!_enabled) return;
        if (_suppressNextLocalChange)
        {
            _suppressNextLocalChange = false;
            return;
        }

        string? text = null;
        try
        {
            if (Clipboard.ContainsText())
            {
                text = Clipboard.GetText();
            }
        }
        catch
        {
            return;
        }

        if (string.IsNullOrEmpty(text)) return;
        string hash = ComputeHash(text);
        if (string.Equals(hash, _lastSyncedHash, StringComparison.Ordinal)) return;

        _lastSyncedHash = hash;
        _ = SendTextAsync(text);
    }

    private async Task ConnectionLoopAsync(string host, ushort port, CancellationToken ct)
    {
        while (!ct.IsCancellationRequested && _enabled)
        {
            try
            {
                using var tcp = new TcpClient { NoDelay = true };
                await tcp.ConnectAsync(host, port, ct);
                _client = tcp;
                StatusChanged?.Invoke("剪贴板已互通");

                // Push current Windows clipboard on initial attach so Ctrl+V works immediately
                await _dispatcher.InvokeAsync(() =>
                {
                    try
                    {
                        if (Clipboard.ContainsText())
                        {
                            string cur = Clipboard.GetText();
                            if (!string.IsNullOrEmpty(cur))
                            {
                                _lastSyncedHash = ComputeHash(cur);
                                _ = SendTextAsync(cur);
                            }
                        }
                    }
                    catch
                    {
                    }
                });

                NetworkStream stream = tcp.GetStream();
                byte[] header = new byte[5];
                while (!ct.IsCancellationRequested && _enabled)
                {
                    if (!await ReadExactAsync(stream, header, 5, ct)) break;
                    byte msgType = header[0];
                    int len = header[1] | (header[2] << 8) | (header[3] << 16) | (header[4] << 24);
                    if (msgType != MsgText || len < 0 || len > MaxBytes) break;

                    byte[] payload = new byte[len];
                    if (len > 0 && !await ReadExactAsync(stream, payload, len, ct)) break;
                    string remoteText = Encoding.UTF8.GetString(payload);
                    if (string.IsNullOrEmpty(remoteText)) continue;

                    string hash = ComputeHash(remoteText);
                    if (string.Equals(hash, _lastSyncedHash, StringComparison.Ordinal)) continue;

                    _lastSyncedHash = hash;
                    await _dispatcher.InvokeAsync(() =>
                    {
                        try
                        {
                            _suppressNextLocalChange = true;
                            Clipboard.SetText(remoteText);
                        }
                        catch
                        {
                            _suppressNextLocalChange = false;
                        }
                    });
                }
            }
            catch (OperationCanceledException)
            {
                break;
            }
            catch
            {
            }
            finally
            {
                _client = null;
            }

            if (!ct.IsCancellationRequested && _enabled)
            {
                try { await Task.Delay(1200, ct); } catch { break; }
            }
        }
    }

    private async Task SendTextAsync(string text)
    {
        TcpClient? tcp = _client;
        if (tcp == null || !tcp.Connected) return;

        byte[] utf8 = Encoding.UTF8.GetBytes(text);
        if (utf8.Length > MaxBytes)
        {
            Array.Resize(ref utf8, MaxBytes);
        }

        byte[] frame = new byte[5 + utf8.Length];
        frame[0] = MsgText;
        frame[1] = (byte)(utf8.Length & 0xFF);
        frame[2] = (byte)((utf8.Length >> 8) & 0xFF);
        frame[3] = (byte)((utf8.Length >> 16) & 0xFF);
        frame[4] = (byte)((utf8.Length >> 24) & 0xFF);
        Buffer.BlockCopy(utf8, 0, frame, 5, utf8.Length);

        await _writeLock.WaitAsync();
        try
        {
            if (tcp.Connected)
            {
                await tcp.GetStream().WriteAsync(frame, 0, frame.Length);
            }
        }
        catch
        {
        }
        finally
        {
            _writeLock.Release();
        }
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

    private static string ComputeHash(string s)
    {
        byte[] bytes = SHA256.HashData(Encoding.UTF8.GetBytes(s));
        return Convert.ToHexString(bytes);
    }

    public void Dispose()
    {
        Stop();
        if (_listenerAttached && _hwnd != IntPtr.Zero)
        {
            try { RemoveClipboardFormatListener(_hwnd); } catch { }
            _listenerAttached = false;
        }
        _writeLock.Dispose();
    }
}
