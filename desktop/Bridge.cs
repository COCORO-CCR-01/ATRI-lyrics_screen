using System;
using System.Collections.Generic;
using System.Drawing;
using System.Drawing.Drawing2D;
using System.Drawing.Imaging;
using System.IO;
using System.Linq;
using System.Net;
using System.Net.Http;
using System.Net.Sockets;
using System.Net.WebSockets;
using System.Text;
using System.Text.Json;
using System.Text.RegularExpressions;
using System.Runtime.InteropServices;
using System.Threading;
using System.Threading.Tasks;

namespace GdPlayer;

/// <summary>
/// 播放器与 ESP32 歌词屏之间的桥：
/// - 8616：接收网页端「桌面歌词」WebSocket，转发歌词
/// - 8617：设备 TCP，下发 state / cover / lyric，接收播放指令
/// - 8618：UDP 设备发现广播
/// </summary>
public sealed class Bridge : IAsyncDisposable
{
    private const int WsPort = 8616;
    private const int TcpPort = 8617;
    private const int UdpPort = 8618;

    public event Action<string, double, string>? Command;
    public event Action<string>? Log;

    private readonly HttpClient _http = new() { Timeout = TimeSpan.FromSeconds(30) };
    private HttpListener? _httpListener;
    private TcpListener? _tcpListener;
    private UdpClient? _udp;
    private CancellationTokenSource _cts = new();

    private TcpClient? _device;
    private StreamWriter? _deviceWriter;
    private readonly object _deviceLock = new();

    private string _lastCoverUrl = "";
    private string _currentCoverJson = "";
    private string _lastStateJson = "";
    private string _lastTitle = "";
    private string _lastLyricsJson = "";
    private string _lastPlaylistJson = "";
    private string _weatherJson = "", _sayingJson = "";
    private string _apiKey = "", _city = "shanghai";
    private bool _autoWall = true;
    private int _wallMinutes = 15;
    private DateTime _lastWallAt = DateTime.UtcNow;
    private readonly string _screenSettingsPath = Path.Combine(
        Environment.GetFolderPath(Environment.SpecialFolder.LocalApplicationData), "GDPlayer", "screen.json");
    private int _lastTrack;

    public Bridge()
    {
        LoadScreenSettings();
        _http.DefaultRequestHeaders.UserAgent.ParseAdd(
            "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 Chrome/128 Safari/537.36");
    }

    public void Start()
    {
        _ = Task.Run(RunHttpAsync);
        _ = Task.Run(RunTcpAsync);
        _ = Task.Run(RunUdpAsync);
    }

    private static readonly string LogPath = Path.Combine(
        Environment.GetFolderPath(Environment.SpecialFolder.LocalApplicationData), "GDPlayer", "app.log");

    public void LogLine(string message)
    {
        try
        {
            Directory.CreateDirectory(Path.GetDirectoryName(LogPath)!);
            File.AppendAllText(LogPath, $"{DateTime.Now:HH:mm:ss} {message}\n");
        }
        catch { }
        Log?.Invoke(message);
    }

    private static readonly Regex SpaceChars = new(@"[\u00A0\u1680\u2000-\u200A\u202F\u205F\u3000]", RegexOptions.Compiled);
    private static readonly Regex ZeroWidthChars = new(@"[\u200B-\u200D\u2060\uFEFF]", RegexOptions.Compiled);

    public static string NormalizeText(string? text) =>
        SpaceChars.Replace(ZeroWidthChars.Replace(text ?? "", ""), " ");

    // ---------------- 设备状态 ----------------

    public void UpdateState(double pos, double dur, bool playing, string title, string coverUrl, int track)
    {
        title = NormalizeText(title);
        int p = (int)Math.Round(pos);
        int d = (int)Math.Round(dur);
        bool pageTitle = title.Contains("GD音乐台") || title.Contains("GD Studio") || title.Contains("Online Music Platform");
        if (!string.IsNullOrWhiteSpace(title) && !pageTitle)
        {
            if (title != _lastTitle) LogLine($"[title] {title}");
            _lastTitle = title;
        }
        string stateJson = JsonSerializer.Serialize(new
        {
            v = 1,
            type = "state",
            playing,
            pos = p,
            pos_ms = (int)Math.Clamp(pos * 1000, 0, int.MaxValue),
            track,
            dur = d,
            title = _lastTitle,
        });
        lock (_deviceLock)
        {
            if (_lastTrack != track) _lastLyricsJson = "";
            _lastTrack = track;
            if (stateJson != _lastStateJson) SendToDevice(stateJson);
            _lastStateJson = stateJson;
        }

        if (dur > 0 && !pageTitle && !string.IsNullOrWhiteSpace(coverUrl) && coverUrl != _lastCoverUrl)
        {
            _lastCoverUrl = coverUrl;
            _ = Task.Run(() => FetchAndSendCoverAsync(coverUrl, title));
        }
    }

    private async Task FetchAndSendCoverAsync(string url, string title)
    {
        try
        {
            byte[] raw = await _http.GetByteArrayAsync(url);
            using var ms = new MemoryStream(raw);
            using var src = Image.FromStream(ms);
            using var bmp = new Bitmap(160, 160, PixelFormat.Format24bppRgb);
            using (var g = Graphics.FromImage(bmp))
            {
                g.InterpolationMode = InterpolationMode.HighQualityBicubic;
                g.DrawImage(src, 0, 0, 160, 160);
            }

            var bd = bmp.LockBits(new Rectangle(0, 0, 160, 160), ImageLockMode.ReadOnly, PixelFormat.Format24bppRgb);
            byte[] pix = new byte[bd.Stride * 160];
            System.Runtime.InteropServices.Marshal.Copy(bd.Scan0, pix, 0, pix.Length);
            bmp.UnlockBits(bd);

            byte[] rgb565 = new byte[160 * 160 * 2];
            int o = 0;
            for (int y = 0; y < 160; y++)
            {
                int row = y * bd.Stride;
                for (int x = 0; x < 160; x++)
                {
                    int i = row + x * 3;
                    int b = pix[i], gg = pix[i + 1], rr = pix[i + 2];
                    ushort v = (ushort)(((rr >> 3) << 11) | ((gg >> 2) << 5) | (b >> 3));
                    rgb565[o++] = (byte)(v & 0xFF);
                    rgb565[o++] = (byte)(v >> 8);
                }
            }

            int[] colors = BuildPalette(bmp);
            string json = JsonSerializer.Serialize(new
            {
                v = 1,
                type = "cover",
                w = 160,
                h = 160,
                data = Convert.ToBase64String(rgb565),
                colors,
                title = string.IsNullOrWhiteSpace(title) ? _lastTitle : title,
            });
            _currentCoverJson = json;
            SendToDevice(json);
            LogLine($"[cover] {title}");
        }
        catch (Exception ex)
        {
            LogLine($"[cover] 失败：{ex.Message}");
        }
    }

    private static int[] BuildPalette(Bitmap bmp)
    {
        var bins = new Dictionary<int, int>();
        for (int y = 0; y < 160; y += 4)
        {
            for (int x = 0; x < 160; x += 4)
            {
                Color c = bmp.GetPixel(x, y);
                int key = ((c.R >> 4) << 8) | ((c.G >> 4) << 4) | (c.B >> 4);
                bins[key] = bins.TryGetValue(key, out int n) ? n + 1 : 1;
            }
        }
        var picked = new List<(int R, int G, int B)>();
        foreach (var kv in bins.OrderByDescending(k => k.Value))
        {
            int r = ((kv.Key >> 8) & 0xF) * 17;
            int g = ((kv.Key >> 4) & 0xF) * 17;
            int b = (kv.Key & 0xF) * 17;
            if (picked.All(p => Math.Abs(p.R - r) + Math.Abs(p.G - g) + Math.Abs(p.B - b) > 80))
                picked.Add((r, g, b));
            if (picked.Count >= 3) break;
        }
        while (picked.Count < 3) picked.Add(picked.Count == 0 ? (90, 140, 255) : picked[0]);

        return picked.Select(p =>
        {
            int max = Math.Max(p.R, Math.Max(p.G, p.B));
            int min = Math.Min(p.R, Math.Min(p.G, p.B));
            int avg = (max + min) / 2;
            int Boost(int v) => Math.Clamp((int)(avg + (v - avg) * 1.7), 0, 255);
            return (Boost(p.R) << 16) | (Boost(p.G) << 8) | Boost(p.B);
        }).ToArray();
    }

    // ---------------- TCP：设备 ----------------

    private async Task RunTcpAsync()
    {
        try
        {
            _tcpListener = new TcpListener(IPAddress.Any, TcpPort);
            _tcpListener.Start();
            LogLine($"[tcp] 监听 0.0.0.0:{TcpPort}");
            while (!_cts.IsCancellationRequested)
            {
                TcpClient client = await _tcpListener.AcceptTcpClientAsync(_cts.Token);
                _ = Task.Run(() => HandleDeviceAsync(client));
            }
        }
        catch (Exception ex)
        {
            LogLine($"[tcp] {ex.Message}");
        }
    }

    private async Task HandleDeviceAsync(TcpClient client)
    {
        client.NoDelay = true;
        lock (_deviceLock)
        {
            try { _device?.Dispose(); } catch { }
            _device = client;
            _deviceWriter = new StreamWriter(client.GetStream(), new UTF8Encoding(false)) { AutoFlush = true, NewLine = "\n" };
            SendToDevice(JsonSerializer.Serialize(new { v = 1, type = "hello", name = "gd-player", ver = "1.0" }));
            if (!string.IsNullOrEmpty(_currentCoverJson)) SendToDevice(_currentCoverJson);
            if (!string.IsNullOrEmpty(_lastStateJson)) SendToDevice(_lastStateJson);
            if (!string.IsNullOrEmpty(_lastLyricsJson)) SendToDevice(_lastLyricsJson);
            if (!string.IsNullOrEmpty(_lastPlaylistJson)) SendToDevice(_lastPlaylistJson);
            if (!string.IsNullOrEmpty(_weatherJson)) SendToDevice(_weatherJson);
            if (!string.IsNullOrEmpty(_sayingJson)) SendToDevice(_sayingJson);
        }
        LogLine($"[tcp] 设备接入 {client.Client.RemoteEndPoint}");

        try
        {
            using var reader = new StreamReader(client.GetStream(), Encoding.UTF8);
            while (!_cts.IsCancellationRequested)
            {
                string? line = await reader.ReadLineAsync();
                if (line is null) break;
                line = line.Trim();
                if (line.Length == 0) continue;
                try
                {
                    using var doc = JsonDocument.Parse(line);
                    var root = doc.RootElement;
                    if (root.TryGetProperty("type", out var t) && t.GetString() == "cmd" &&
                        root.TryGetProperty("action", out var a))
                    {
                        string action = a.GetString() ?? "";
                        double pos = root.TryGetProperty("pos", out var p) ? p.GetDouble() : 0;
                        string query = root.TryGetProperty("query", out var q) && q.ValueKind == JsonValueKind.String ? q.GetString() ?? "" : "";
                        LogLine($"[cmd] {action}");
                        Command?.Invoke(action, pos, query);
                    }
                }
                catch { }
            }
        }
        catch { }
        finally
        {
            lock (_deviceLock)
            {
                if (ReferenceEquals(_device, client)) { _device = null; _deviceWriter = null; }
            }
            try { client.Dispose(); } catch { }
            LogLine("[tcp] 设备断开");
        }
    }

    public (string key, string city) ScreenSettings => (_apiKey, _city);

    private sealed class ScreenConfig { public string key { get; set; } = ""; public string city { get; set; } = "shanghai"; public bool autoWall { get; set; } = true; public int wallMinutes { get; set; } = 15; }

    private void LoadScreenSettings()
    {
        try
        {
            if (!File.Exists(_screenSettingsPath)) return;
            var cfg = JsonSerializer.Deserialize<ScreenConfig>(File.ReadAllText(_screenSettingsPath));
            if (cfg != null) { _apiKey = cfg.key ?? ""; _city = string.IsNullOrWhiteSpace(cfg.city) ? "shanghai" : cfg.city; _autoWall = cfg.autoWall; _wallMinutes = Math.Clamp(cfg.wallMinutes, 5, 240); }
        }
        catch { }
    }

    private void SaveScreenSettings()
    {
        try
        {
            Directory.CreateDirectory(Path.GetDirectoryName(_screenSettingsPath)!);
            File.WriteAllText(_screenSettingsPath, JsonSerializer.Serialize(new ScreenConfig { key = _apiKey, city = _city, autoWall = _autoWall, wallMinutes = _wallMinutes }));
        }
        catch { }
    }

    public bool AutoWallEnabled => _autoWall;
    public int WallMinutes => _wallMinutes;
    public bool WallDue => _autoWall && (DateTime.UtcNow - _lastWallAt).TotalMinutes >= _wallMinutes;

    public async Task ConfigureScreenAsync(string key, string city, bool autoWall, int wallMinutes)
    {
        _apiKey = key.Trim();
        _city = string.IsNullOrWhiteSpace(city) ? "shanghai" : city.Trim();
        _autoWall = autoWall;
        _wallMinutes = Math.Clamp(wallMinutes, 5, 240);
        SaveScreenSettings();
        await RefreshWeatherAsync();
        await RefreshSayingAsync();
    }

    public async Task RefreshWeatherAsync()
    {
        if (string.IsNullOrWhiteSpace(_apiKey))
        {
            LogLine("[weather] 未设置心知 API Key");
            return;
        }
        try
        {
            string city = Uri.EscapeDataString(_city);
            string nowUrl = $"https://api.seniverse.com/v3/weather/now.json?key={Uri.EscapeDataString(_apiKey)}&location={city}&language=zh-Hans&unit=c";
            string dayUrl = $"https://api.seniverse.com/v3/weather/daily.json?key={Uri.EscapeDataString(_apiKey)}&location={city}&language=zh-Hans&unit=c&days=3";
            using var nowDoc = JsonDocument.Parse(await _http.GetStringAsync(nowUrl));
            var nowRoot = nowDoc.RootElement.GetProperty("results")[0];
            var now = nowRoot.GetProperty("now");
            string high = "--", low = "--";
            var days = new List<object>();
            try
            {
                using var dayDoc = JsonDocument.Parse(await _http.GetStringAsync(dayUrl));
                var daily = dayDoc.RootElement.GetProperty("results")[0].GetProperty("daily");
                for (int i = 0; i < daily.GetArrayLength() && i < 3; i++)
                {
                    var d = daily[i];
                    string date = d.GetProperty("date").GetString() ?? "";
                    days.Add(new
                    {
                        date = date.Length >= 10 ? date.Substring(5) : date,
                        text = d.GetProperty("text_day").GetString() ?? "--",
                        high = d.GetProperty("high").GetString() ?? "--",
                        low = d.GetProperty("low").GetString() ?? "--",
                        code = d.TryGetProperty("code_day", out var cd) ? cd.GetString() : null,
                    });
                }
                if (daily.GetArrayLength() > 0)
                {
                    high = daily[0].GetProperty("high").GetString() ?? "--";
                    low = daily[0].GetProperty("low").GetString() ?? "--";
                }
            }
            catch (Exception ex) when (ex is HttpRequestException or TaskCanceledException or JsonException or KeyNotFoundException or InvalidOperationException or IndexOutOfRangeException)
            {
                LogLine("[weather] 今日高低温暂不可用，仍显示实况");
            }
            string name = nowRoot.GetProperty("location").GetProperty("name").GetString() ?? _city;
            string json = JsonSerializer.Serialize(new
            {
                v = 1,
                type = "weather",
                city = name,
                temp = now.GetProperty("temperature").GetString() ?? "--",
                text = now.GetProperty("text").GetString() ?? "--",
                code = now.TryGetProperty("code", out var code) ? code.GetString() : null,
                high,
                low,
                days,
            });
            _weatherJson = json;
            SendToDevice(json);
            string desc = now.GetProperty("text").GetString() ?? "--";
            string deg = now.GetProperty("temperature").GetString() ?? "--";
            LogLine($"[weather] {name} {desc} {deg}°");
        }
        catch (Exception ex)
        {
            LogLine("[weather] " + ex.Message);
        }
    }

    public async Task RefreshSayingAsync()
    {
        try
        {
            using var doc = JsonDocument.Parse(await _http.GetStringAsync("https://uapis.cn/api/v1/saying"));
            string text = doc.RootElement.TryGetProperty("text", out var t) ? t.GetString() ?? "" : "";
            if (string.IsNullOrWhiteSpace(text)) return;
            string json = JsonSerializer.Serialize(new { v = 1, type = "saying", text });
            _sayingJson = json;
            SendToDevice(json);
            LogLine("[saying] " + (text.Length > 22 ? text[..22] + "…" : text));
        }
        catch (Exception ex)
        {
            LogLine("[saying] " + ex.Message);
        }
    }

    public bool IsDeviceConnected()
    {
        lock (_deviceLock) return _deviceWriter != null;
    }

    private static (int x, int y, int w, int h) CenterCrop(int width, int height)
    {
        const double target = 640.0 / 226.0;
        int w, h;
        if (width / (double)height > target) { h = height; w = (int)(height * target); }
        else { w = width; h = (int)(width / target); }
        return ((width - w) / 2, (height - h) / 2, w, h);
    }

    private static Bitmap LoadBitmap(byte[] bytes)
    {
        try
        {
            using var ms = new MemoryStream(bytes);
            return new Bitmap(Image.FromStream(ms));
        }
        catch
        {
            using var img = SixLabors.ImageSharp.Image.Load(bytes);
            using var png = new MemoryStream();
            SixLabors.ImageSharp.ImageExtensions.SaveAsPng(img, png);
            return new Bitmap(new MemoryStream(png.ToArray()));
        }
    }

    public async Task RefreshAutoWallpaperAsync()
    {
        try
        {
            byte[]? bytes = null;
            string used = "";
            // Direct image endpoints: no per-image API quota. They mostly return WebP.
            string[] direct = { "https://www.loliapi.com/acg/pc/", "https://t.alcy.cc/pc" };
            int start = (int)(Environment.TickCount64 % direct.Length);
            for (int k = 0; k < direct.Length && bytes == null; k++)
            {
                string url = direct[(start + k) % direct.Length];
                bytes = await TryDownloadAsync(url);
                if (bytes != null) used = url;
            }
            if (bytes == null)
            {
                try
                {
                    using var doc = JsonDocument.Parse(await _http.GetStringAsync("https://api.lolicon.app/setu/v2?r18=0&num=20&size=regular&proxy=i.pixiv.re"));
                    if (doc.RootElement.TryGetProperty("data", out var arr))
                    {
                        foreach (var item in arr.EnumerateArray())
                        {
                            int w = item.GetProperty("width").GetInt32(), h = item.GetProperty("height").GetInt32();
                            if (w >= h * 1.2)
                            {
                                string u = item.GetProperty("urls").GetProperty("regular").GetString() ?? "";
                                bytes = await TryDownloadAsync(u);
                                if (bytes != null) used = u;
                                break;
                            }
                        }
                    }
                }
                catch (Exception ex) { LogLine("[wallpaper] lolicon 失败：" + ex.Message); }
            }
            if (bytes == null)
            {
                try
                {
                    using var bing = JsonDocument.Parse(await _http.GetStringAsync("https://www.bing.com/HPImageArchive.aspx?format=js&idx=0&n=1&mkt=zh-CN"));
                    string rel = bing.RootElement.GetProperty("images")[0].GetProperty("url").GetString() ?? "";
                    used = "https://www.bing.com" + rel;
                    bytes = await TryDownloadAsync(used);
                }
                catch (Exception ex) { LogLine("[wallpaper] Bing 兜底失败：" + ex.Message); }
            }
            if (bytes == null) { LogLine("[wallpaper] 自动更换失败：所有图源均不可用"); return; }
            using var img = LoadBitmap(bytes);
            var crop = CenterCrop(img.Width, img.Height);
            await SendWallpaperAsync(img, crop.x, crop.y, crop.w, crop.h);
            _lastWallAt = DateTime.UtcNow;
            LogLine($"[wallpaper] 自动更换 {img.Width}x{img.Height} <- {used}");
        }
        catch (Exception ex)
        {
            LogLine("[wallpaper] 自动更换失败：" + ex.Message);
        }
    }

    private async Task<byte[]?> TryDownloadAsync(string url)
    {
        try
        {
            using var cts = new CancellationTokenSource(TimeSpan.FromSeconds(25));
            return await _http.GetByteArrayAsync(url, cts.Token);
        }
        catch (Exception ex)
        {
            LogLine("[wallpaper] 下载失败：" + ex.Message);
            return null;
        }
    }

    public Task SendWallpaperAsync(string path) => Task.Run(async () =>
    {
        using var src = Image.FromStream(new MemoryStream(File.ReadAllBytes(path)));
        await SendWallpaperAsync(src, 0, 0, 0, 0);
    });

    public Task SendWallpaperAsync(Image source) => SendWallpaperAsync(source, 0, 0, 0, 0);

    /// <summary>Send a wallpaper; the crop rectangle is in source pixels.</summary>
    public Task SendWallpaperAsync(Image source, int cropX, int cropY, int cropW, int cropH) => Task.Run(async () =>
    {
        try
        {
            const int W = 640, H = 226;
            using var bmp = new Bitmap(W, H, PixelFormat.Format24bppRgb);
            using (var g = Graphics.FromImage(bmp))
            {
                g.InterpolationMode = InterpolationMode.HighQualityBicubic;
                g.PixelOffsetMode = PixelOffsetMode.HighQuality;
                var dest = new Rectangle(0, 0, W, H);
                if (cropW > 0 && cropH > 0) g.DrawImage(source, dest, cropX, cropY, cropW, cropH, GraphicsUnit.Pixel);
                else g.DrawImage(source, dest);
            }
            byte[] raw = new byte[W * H * 2];
            var bits = bmp.LockBits(new Rectangle(0, 0, W, H), ImageLockMode.ReadOnly, PixelFormat.Format24bppRgb);
            try
            {
                int stride = bits.Stride;
                byte[] row = new byte[stride];
                for (int y = 0; y < H; y++)
                {
                    Marshal.Copy(bits.Scan0 + y * stride, row, 0, stride);
                    int at = y * W * 2;
                    for (int x = 0; x < W; x++)
                    {
                        int i = x * 3;
                        ushort v = (ushort)(((row[i + 2] >> 3) << 11) | ((row[i + 1] >> 2) << 5) | (row[i] >> 3));
                        raw[at++] = (byte)(v & 0xFF);
                        raw[at++] = (byte)(v >> 8);
                    }
                }
            }
            finally { bmp.UnlockBits(bits); }

            if (!IsDeviceConnected())
            {
                LogLine("[wallpaper] 设备未连接，未发送");
                return;
            }
            SendToDevice(JsonSerializer.Serialize(new { v = 1, type = "wall_begin", bytes = raw.Length }));
            const int Chunk = 16000;
            for (int off = 0, seq = 0; off < raw.Length; off += Chunk, seq++)
            {
                int len = Math.Min(Chunk, raw.Length - off);
                SendToDevice(JsonSerializer.Serialize(new { v = 1, type = "wall_chunk", seq, data = Convert.ToBase64String(raw, off, len) }));
                await Task.Delay(20).ConfigureAwait(false);
            }
            SendToDevice("{\"v\":1,\"type\":\"wall_end\"}");
            _lastWallAt = DateTime.UtcNow;
            LogLine("[wallpaper] 已发送");
        }
        catch (Exception ex)
        {
            LogLine("[wallpaper] " + ex.Message);
        }
    });

    public void UpdatePlaylist(string json)
    {
        _lastPlaylistJson = json;
        SendToDevice(json);
    }

    public void UpdateLyrics(string json)
    {
        if (Encoding.UTF8.GetByteCount(json) >= 192 * 1024 - 1) return;
        using var doc = JsonDocument.Parse(json);
        if (!doc.RootElement.TryGetProperty("track", out var value) || !value.TryGetInt32(out int track)) return;
        lock (_deviceLock)
        {
            if (track != _lastTrack) return;
            _lastLyricsJson = json;
            SendToDevice(json);
        }
    }

    private void SendToDevice(string json)
    {
        lock (_deviceLock)
        {
            try
            {
                _deviceWriter?.WriteLine(json);
            }
            catch { }
        }
    }

    // ---------------- UDP：发现 ----------------

    private async Task RunUdpAsync()
    {
        try
        {
            _udp = new UdpClient { EnableBroadcast = true };
            string payload = JsonSerializer.Serialize(new { v = 1, type = "discover", tcp_port = TcpPort, ws_port = WsPort });
            byte[] data = Encoding.UTF8.GetBytes(payload);
            while (!_cts.IsCancellationRequested)
            {
                foreach (var addr in BroadcastAddresses())
                {
                    try { await _udp.SendAsync(data, data.Length, new IPEndPoint(addr, UdpPort)); } catch { }
                }
                await Task.Delay(2000, _cts.Token);
            }
        }
        catch (Exception ex)
        {
            LogLine($"[udp] {ex.Message}");
        }
    }

    private static IEnumerable<IPAddress> BroadcastAddresses()
    {
        yield return IPAddress.Broadcast;
        foreach (var ni in System.Net.NetworkInformation.NetworkInterface.GetAllNetworkInterfaces())
        {
            if (ni.OperationalStatus != System.Net.NetworkInformation.OperationalStatus.Up) continue;
            foreach (var ua in ni.GetIPProperties().UnicastAddresses)
            {
                if (ua.Address.AddressFamily != AddressFamily.InterNetwork) continue;
                byte[] ip = ua.Address.GetAddressBytes();
                byte[] mask = ua.IPv4Mask.GetAddressBytes();
                if (mask.All(b => b == 0)) continue;
                byte[] bc = new byte[4];
                for (int i = 0; i < 4; i++) bc[i] = (byte)(ip[i] | (mask[i] ^ 255));
                yield return new IPAddress(bc);
            }
        }
    }

    // ---------------- WebSocket：网页歌词 ----------------

    private async Task RunHttpAsync()
    {
        try
        {
            _httpListener = new HttpListener();
            _httpListener.Prefixes.Add($"http://127.0.0.1:{WsPort}/");
            _httpListener.Start();
            LogLine($"[ws] 监听 127.0.0.1:{WsPort}");
            while (!_cts.IsCancellationRequested)
            {
                HttpListenerContext ctx = await _httpListener.GetContextAsync();
                if (!ctx.Request.IsWebSocketRequest)
                {
                    ctx.Response.StatusCode = 400;
                    ctx.Response.Close();
                    continue;
                }
                _ = Task.Run(() => HandleLyricSocketAsync(ctx));
            }
        }
        catch (Exception ex)
        {
            LogLine($"[ws] {ex.Message}");
        }
    }

    private async Task HandleLyricSocketAsync(HttpListenerContext ctx)
    {
        HttpListenerWebSocketContext wsCtx = await ctx.AcceptWebSocketAsync(null);
        WebSocket ws = wsCtx.WebSocket;
        LogLine($"[ws] 网页接入 {ctx.Request.RemoteEndPoint}");
        byte[] buffer = new byte[16 * 1024];
        var sb = new StringBuilder();
        try
        {
            while (ws.State == WebSocketState.Open && !_cts.IsCancellationRequested)
            {
                WebSocketReceiveResult result = await ws.ReceiveAsync(new ArraySegment<byte>(buffer), _cts.Token);
                if (result.MessageType == WebSocketMessageType.Close)
                {
                    await ws.CloseAsync(WebSocketCloseStatus.NormalClosure, "", CancellationToken.None);
                    break;
                }
                sb.Append(Encoding.UTF8.GetString(buffer, 0, result.Count));
                if (!result.EndOfMessage) continue;
                string text = sb.ToString();
                sb.Clear();
                HandleLyricText(text);
            }
        }
        catch { }
        finally
        {
            try { ws.Dispose(); } catch { }
            LogLine("[ws] 网页断开");
        }
    }

    private void HandleLyricText(string text)
    {
        if (text.Contains("桌面歌词已连接") || text.Contains("Desktop Lyrics Connected")) return;

        string[] lines = text.Replace("\r", "").Split('\n');
        string main = lines.Length > 0 ? NormalizeText(lines[0]).Trim() : "";
        string trans = lines.Length > 1 ? NormalizeText(lines[1]).Trim() : "";

        // 桌面歌词在切歌时会先推一行 "歌名 - 歌手"，用它更新曲名最可靠
        if (main.Length > 2 && main.Length < 90 && main.Contains(" - ") &&
            !main.Contains("作词") && !main.Contains("作曲") && !main.Contains("编曲") &&
            !main.StartsWith("http"))
        {
            if (main != _lastTitle)
            {
                _lastTitle = main;
                LogLine($"[title] {main}");
                SendToDevice(JsonSerializer.Serialize(new { v = 1, type = "meta", title = main }));
            }
        }

        string json;
        if (main.Length == 0 && trans.Length == 0)
        {
            json = JsonSerializer.Serialize(new { v = 1, type = "clear" });
        }
        else
        {
            json = JsonSerializer.Serialize(new { v = 1, type = "lyric", text = main, trans });
        }
        SendToDevice(json);
    }

    public async ValueTask DisposeAsync()
    {
        _cts.Cancel();
        try { _httpListener?.Stop(); } catch { }
        try { _tcpListener?.Stop(); } catch { }
        try { _udp?.Dispose(); } catch { }
        lock (_deviceLock) { try { _device?.Dispose(); } catch { } }
        _http.Dispose();
        await Task.CompletedTask;
    }
}
