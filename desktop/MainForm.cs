using System;
using System.Drawing;
using System.IO;
using System.Text.Json;
using System.Threading.Tasks;
using System.Windows.Forms;
using Microsoft.Web.WebView2.Core;
using Microsoft.Web.WebView2.WinForms;

namespace GdPlayer;

public sealed class MainForm : Form
{
    private readonly WebView2 _webView = new() { Dock = DockStyle.Fill };
    private readonly ToolStripStatusLabel _status = new("正在启动…");
    private readonly Bridge _bridge = new();
    private NotifyIcon? _tray;
    private System.Windows.Forms.Timer? _weatherTimer, _sayingTimer, _wallTimer;
    private FileStream? _profileLock;

    private const string HomeUrl = "https://music.gdstudio.org/";

    public MainForm()
    {
        Text = "GD 音乐台 · 桌面播放器";
        Width = 1440;
        Height = 900;
        MinimumSize = new Size(960, 640);
        StartPosition = FormStartPosition.CenterScreen;
        BackColor = Color.FromArgb(12, 14, 20);

        var strip = new StatusStrip { SizingGrip = false, BackColor = Color.FromArgb(18, 22, 32), ForeColor = Color.Gainsboro };
        _status.Spring = true;
        _status.TextAlign = ContentAlignment.MiddleLeft;
        strip.Items.Add(_status);

        var bar = new Panel
        {
            Dock = DockStyle.Top,
            Height = 56,
            BackColor = Color.FromArgb(20, 26, 38),
            Padding = new Padding(16, 10, 16, 10),
        };
        var barTitle = new Label
        {
            Text = "GD 音乐台",
            Dock = DockStyle.Left,
            Width = 200,
            TextAlign = ContentAlignment.MiddleLeft,
            ForeColor = Color.Gainsboro,
            Font = new Font("Microsoft YaHei UI", 10.5f, FontStyle.Bold),
        };
        var settingsButton = new Button
        {
            Text = "⚙ 屏幕设置",
            Dock = DockStyle.Right,
            Width = 150,
            FlatStyle = FlatStyle.Flat,
            BackColor = Color.FromArgb(72, 118, 214),
            ForeColor = Color.White,
            Font = new Font("Microsoft YaHei UI", 10f, FontStyle.Bold),
            Cursor = Cursors.Hand,
        };
        settingsButton.FlatAppearance.BorderSize = 0;
        var wallButton = new Button
        {
            Text = "更换壁纸",
            Dock = DockStyle.Right,
            Width = 120,
            FlatStyle = FlatStyle.Flat,
            BackColor = Color.FromArgb(38, 48, 66),
            ForeColor = Color.Gainsboro,
            Font = new Font("Microsoft YaHei UI", 9.5f),
            Cursor = Cursors.Hand,
        };
        wallButton.FlatAppearance.BorderSize = 0;
        var weatherButton = new Button
        {
            Text = "刷新天气",
            Dock = DockStyle.Right,
            Width = 110,
            FlatStyle = FlatStyle.Flat,
            BackColor = Color.FromArgb(38, 48, 66),
            ForeColor = Color.Gainsboro,
            Font = new Font("Microsoft YaHei UI", 9.5f),
            Cursor = Cursors.Hand,
        };
        weatherButton.FlatAppearance.BorderSize = 0;
        var randomWall = new Button
        {
            Text = "随机壁纸",
            Dock = DockStyle.Right,
            Width = 110,
            FlatStyle = FlatStyle.Flat,
            BackColor = Color.FromArgb(38, 48, 66),
            ForeColor = Color.Gainsboro,
            Font = new Font("Microsoft YaHei UI", 9.5f),
            Cursor = Cursors.Hand,
        };
        randomWall.FlatAppearance.BorderSize = 0;
        bar.Controls.Add(settingsButton);
        bar.Controls.Add(randomWall);
        bar.Controls.Add(wallButton);
        bar.Controls.Add(weatherButton);
        bar.Controls.Add(barTitle);

        settingsButton.Click += (_, _) => OpenScreenSettings();
        randomWall.Click += async (_, _) =>
        {
            _status.Text = "正在获取二次元壁纸…";
            await _bridge.RefreshAutoWallpaperAsync();
            _status.Text = "壁纸已更新";
        };
        weatherButton.Click += async (_, _) =>
        {
            _status.Text = "正在刷新天气…";
            await _bridge.RefreshWeatherAsync();
            await _bridge.RefreshSayingAsync();
            _status.Text = "天气与一言已下发";
        };
        wallButton.Click += async (_, _) =>
        {
            using var pick = new OpenFileDialog { Filter = "图片|*.jpg;*.jpeg;*.png;*.bmp;*.webp" };
            if (pick.ShowDialog(this) != DialogResult.OK) return;
            using var crop = new WallpaperForm(pick.FileName);
            if (crop.ShowDialog(this) != DialogResult.OK || crop.Result is null) { _status.Text = "已取消发送壁纸"; return; }
            if (!_bridge.IsDeviceConnected()) { _status.Text = "设备未连接，请稍后重试"; return; }
            _status.Text = "正在发送壁纸…";
            using (var result = crop.Result) await _bridge.SendWallpaperAsync(result);
            _status.Text = _bridge.IsDeviceConnected() ? "壁纸已发送" : "发送中断：设备已断开";
        };

        Controls.Add(_webView);
        Controls.Add(bar);
        Controls.Add(strip);

        _bridge.Log += msg => BeginInvoke(() => _status.Text = msg);
        _bridge.Command += (action, pos, query) => BeginInvoke(async () =>
        {
            string q = query ?? "";
            if ((action == "searchZh" || action == "searchEn") && q.Length > 0)
            {
                if (action == "searchZh") q = await PinyinToChineseAsync(q);
                _bridge.LogLine($"[search] {action} {query} -> {q}");
            }
            try
            {
                _webView.CoreWebView2?.PostWebMessageAsJson(JsonSerializer.Serialize(new { action, pos, query = q }));
            }
            catch { }
        });

        Load += async (_, _) => await InitializeAsync();
        Load += (_, _) => SetupTray();

        FormClosing += (_, _) =>
        {
            _tray?.Dispose();
            _profileLock?.Dispose();
            _profileLock = null;
            _ = _bridge.DisposeAsync();
        };
    }

    private void SetupTray()
    {
        try
        {
            _tray = new NotifyIcon
            {
                Icon = SystemIcons.Application,
                Visible = true,
                Text = "GD 音乐台 · 桌面播放器",
            };
            var menu = new ContextMenuStrip();
            menu.Items.Add("屏幕设置…", null, (_, _) => OpenScreenSettings());
            menu.Items.Add("退出", null, (_, _) => Close());
            _tray.ContextMenuStrip = menu;
            _tray.DoubleClick += (_, _) => OpenScreenSettings();

            _weatherTimer = new System.Windows.Forms.Timer { Interval = 15 * 60 * 1000 };
            _weatherTimer.Tick += async (_, _) => await _bridge.RefreshWeatherAsync();
            _weatherTimer.Start();
            _sayingTimer = new System.Windows.Forms.Timer { Interval = 5 * 60 * 1000 };
            _sayingTimer.Tick += async (_, _) => await _bridge.RefreshSayingAsync();
            _sayingTimer.Start();
            _wallTimer = new System.Windows.Forms.Timer { Interval = 60 * 1000 };
            _wallTimer.Tick += async (_, _) =>
            {
                if (_bridge.WallDue) await _bridge.RefreshAutoWallpaperAsync();
            };
            _wallTimer.Start();
        }
        catch (Exception ex)
        {
            Trace("tray fail: " + ex.Message);
        }
    }

    private void OpenScreenSettings()
    {
        using var form = new SettingsForm(_bridge);
        form.ShowDialog(this);
    }

    private static void Trace(string message)
    {
        try
        {
            string dir = Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.LocalApplicationData), "GDPlayer");
            Directory.CreateDirectory(dir);
            File.AppendAllText(Path.Combine(dir, "startup.log"), $"{DateTime.Now:HH:mm:ss.fff} {message}\n");
        }
        catch { }
    }

    private static FileStream? TryLockProfile(string dir)
    {
        try
        {
            return new FileStream(Path.Combine(dir, "player.lock"), FileMode.OpenOrCreate,
                                  FileAccess.ReadWrite, FileShare.None);
        }
        catch
        {
            return null;
        }
    }

    private static async Task<CoreWebView2Environment> CreateEnvAsync(string dir)
    {
        var options = new CoreWebView2EnvironmentOptions("--autoplay-policy=no-user-gesture-required");
        var task = CoreWebView2Environment.CreateAsync(null, dir, options);
        if (await Task.WhenAny(task, Task.Delay(20000)) != task) throw new TimeoutException("WebView2 environment timeout");
        return await task;
    }

    private async Task EnsureCoreAsync(CoreWebView2Environment env)
    {
        var task = _webView.EnsureCoreWebView2Async(env);
        if (await Task.WhenAny(task, Task.Delay(20000)) != task) throw new TimeoutException("WebView2 control timeout");
        await task;
    }

    private async Task InitializeAsync()
    {
        Trace("init start");
        try
        {
            string root = System.IO.Path.Combine(
                Environment.GetFolderPath(Environment.SpecialFolder.LocalApplicationData), "GDPlayer", "WebView2");
            string dataDir = System.IO.Path.Combine(root, "profile");
            System.IO.Directory.CreateDirectory(dataDir);
            // A stale msedgewebview2 can keep the profile busy; detect that before
            // CreateAsync, otherwise it waits forever without throwing.
            _profileLock = TryLockProfile(dataDir);
            CoreWebView2Environment env;
            try
            {
                if (_profileLock == null) throw new IOException("WebView2 profile in use");
                env = await CreateEnvAsync(dataDir);
                await EnsureCoreAsync(env);
                Trace("webview ready");
            }
            catch (Exception ex)
            {
                Trace("profile fallback: " + ex.Message);
                _profileLock?.Dispose();
                _profileLock = null;
                string fallback = System.IO.Path.Combine(root, "profile-" + Guid.NewGuid().ToString("N").Substring(0, 8));
                System.IO.Directory.CreateDirectory(fallback);
                env = await CreateEnvAsync(fallback);
                await EnsureCoreAsync(env);
                Trace("webview ready (fallback)");
            }
            _ = _bridge.RefreshWeatherAsync();
            _ = _bridge.RefreshSayingAsync();

            CoreWebView2 core = _webView.CoreWebView2;
            core.Settings.IsWebMessageEnabled = true;
            core.Settings.AreDefaultContextMenusEnabled = true;
            core.Settings.IsStatusBarEnabled = false;
            core.DownloadStarting += (_, e) =>
            {
                e.Cancel = true;
                _bridge.LogLine("[download] 已拦截 " + e.DownloadOperation.ResultFilePath);
            };
            core.Settings.AreDevToolsEnabled = true;
            core.WebMessageReceived += OnWebMessage;
            core.NavigationCompleted += (_, e) => _status.Text = e.IsSuccess ? "页面已加载" : "页面加载失败";
            await core.AddScriptToExecuteOnDocumentCreatedAsync(JsBridge);

            _bridge.Start();
            Trace("bridge started");
            _status.Text = "歌词服务 8616 / 设备 8617 / 发现 8618";
            core.Navigate(HomeUrl);
        }
        catch (Exception ex)
        {
            MessageBox.Show(this, "启动失败：" + ex.Message, Text, MessageBoxButtons.OK, MessageBoxIcon.Error);
            Close();
        }
    }

    private void OnWebMessage(object? sender, CoreWebView2WebMessageReceivedEventArgs e)
    {
        try
        {
            using JsonDocument doc = JsonDocument.Parse(e.WebMessageAsJson);
            JsonElement root = doc.RootElement;
            if (!root.TryGetProperty("type", out JsonElement type)) return;
            if (type.GetString() == "probe")
            {
                _bridge.LogLine("[probe] " + e.WebMessageAsJson);
                return;
            }
            if (type.GetString() == "lyrics")
            {
                _bridge.UpdateLyrics(e.WebMessageAsJson);
                _bridge.LogLine("[lyrics] " + e.WebMessageAsJson.Length + " bytes");
                return;
            }
            if (type.GetString() == "playlist")
            {
                _bridge.UpdatePlaylist(e.WebMessageAsJson);
                _bridge.LogLine("[playlist] " + e.WebMessageAsJson.Length + " bytes");
                return;
            }
            if (type.GetString() != "state") return;

            double pos = GetDouble(root, "pos");
            double dur = GetDouble(root, "dur");
            bool playing = root.TryGetProperty("playing", out JsonElement p) && p.GetBoolean();
            string title = GetString(root, "title");
            string cover = GetString(root, "cover");
            _bridge.UpdateState(pos, dur, playing, title, cover, (int)GetDouble(root, "track"));
        }
        catch { }
    }

    private static readonly HttpClient _imeHttp = new() { Timeout = TimeSpan.FromSeconds(8) };

    private static async Task<string> PinyinToChineseAsync(string pinyin)
    {
        try
        {
            string url = "https://inputtools.google.com/request?text=" + Uri.EscapeDataString(pinyin) +
                "&itc=zh-t-i0-pinyin&num=1&cp=0&cs=1&ie=utf-8&oe=utf-8&app=demopage";
            using var doc = JsonDocument.Parse(await _imeHttp.GetStringAsync(url));
            if (doc.RootElement.ValueKind == JsonValueKind.Array && doc.RootElement.GetArrayLength() >= 2 &&
                doc.RootElement[0].GetString() == "SUCCESS" && doc.RootElement[1].GetArrayLength() > 0)
            {
                var cands = doc.RootElement[1][0];
                if (cands.ValueKind == JsonValueKind.Array && cands.GetArrayLength() >= 2)
                {
                    var list = cands[1];
                    if (list.ValueKind == JsonValueKind.Array && list.GetArrayLength() > 0)
                    {
                        string? v = list[0].GetString();
                        if (!string.IsNullOrWhiteSpace(v)) return v!;
                    }
                }
            }
        }
        catch { }
        return pinyin;
    }

    private static double GetDouble(JsonElement e, string name) =>
        e.TryGetProperty(name, out JsonElement v) && v.ValueKind == JsonValueKind.Number ? v.GetDouble() : 0;

    private static string GetString(JsonElement e, string name) =>
        e.TryGetProperty(name, out JsonElement v) && v.ValueKind == JsonValueKind.String ? v.GetString() ?? "" : "";

    // 注入到页面的桥：直接读 <audio>，所以进度、拖动、暂停都是真实的
    private const string JsBridge = """
    (function () {
      if (window.__gdBridgeInstalled) return;
      window.__gdBridgeInstalled = true;

      function getAudio() {
        const list = document.querySelectorAll('audio');
        for (const a of list) if (a) return a;
        return null;
      }

      // Normalize NBSP / full-width / other Unicode spaces, which the device fonts do not have.
      function normSpace(v) {
        return String(v == null ? '' : v)
          .replace(/[\u00A0\u1680\u2000-\u200A\u202F\u205F\u3000]/g, ' ')
          .replace(/[\u200B-\u200D\u2060\uFEFF]/g, '');
      }

      function pickTitle() {
        try {
          const m = navigator.mediaSession && navigator.mediaSession.metadata;
          if (m && m.title) return normSpace(m.title);
        } catch (e) {}
        if (navigator.mediaSession) {
          try {
            const m = navigator.mediaSession.metadata;
            if (m && m.title) return normSpace(m.title);
          } catch (e) {}
        }
        return normSpace((document.title || '').replace(/\s*-\s*GD.*$/, ''));
      }

      function pickCover() {
        try {
          const m = navigator.mediaSession && navigator.mediaSession.metadata;
          if (m && m.artwork && m.artwork.length) {
            return m.artwork[m.artwork.length - 1].src;
          }
        } catch (e) {}
        let best = '', area = 0;
        const imgs = document.images || [];
        for (const img of imgs) {
          const r = img.getBoundingClientRect();
          if (r.width >= 80 && Math.abs(r.width - r.height) < 10) {
            const a = r.width * r.height;
            if (a > area && img.currentSrc && !img.currentSrc.startsWith('data:')) {
              area = a; best = img.currentSrc;
            }
          }
        }
        if (best) return best;
        const nodes = document.querySelectorAll('div,section');
        for (const el of nodes) {
          const r = el.getBoundingClientRect();
          if (r.width < 120 || Math.abs(r.width - r.height) > 12) continue;
          const bg = getComputedStyle(el).backgroundImage || '';
          const m = bg.match(/url\(["']?(.*?)["']?\)/);
          if (m && m[1] && !m[1].startsWith('data:')) {
            const a = r.width * r.height;
            if (a > area) { area = a; best = m[1]; }
          }
        }
        return best;
      }

      function clickBy(words) {
        const nodes = document.querySelectorAll('button,[role="button"],a,i,span,div');
        for (const el of nodes) {
          let label = '';
          try {
            label = (el.getAttribute('aria-label') || el.getAttribute('title') || '') + ' ' +
                    (typeof el.className === 'string' ? el.className : '');
          } catch (e) {}
          if (!label || label.length > 90) continue;
          const low = label.toLowerCase();
          for (const w of words) {
            if (low.indexOf(w.toLowerCase()) >= 0) { el.click(); return true; }
          }
        }
        return false;
      }

      let track = Date.now() % 2000000000;
      let trackSource = null, seenLyrics = null, oldLyrics = null;
      function trackFor(a) {
        const source = a.currentSrc || a.src || '';
        if (source !== trackSource) {
          if (trackSource !== null) {
            track = (track + 1) % 2000000000;
            oldLyrics = seenLyrics;
          }
          trackSource = source;
        }
        return track;
      }
      function send() {
        const a = getAudio();
        if (!a) return;
        window.chrome.webview.postMessage({
          type: 'state',
          track: trackFor(a),
          pos: a.currentTime || 0,
          dur: a.duration || 0,
          playing: !a.paused,
          title: pickTitle(),
          cover: pickCover()
        });
      }

      function playlistRows() {
        let rows = Array.from(document.querySelectorAll('.music-list .list-item'));
        if (!rows.length) rows = Array.from(document.querySelectorAll('.list-item'));
        if (!rows.length) {
          rows = Array.from(document.querySelectorAll('.music-name'))
            .map(function (el) { return el.closest('li') || el.parentElement || el; });
        }
        return rows.filter(function (row) {
          const el = row.querySelector ? row.querySelector('.music-name') : null;
          const t = ((el ? el.textContent : row.textContent) || '').trim().replace(/\s+/g, ' ');
          if (!t || t === '歌曲' || t === '歌名') return false;
          if (t.indexOf('点击加载更多') >= 0 || t.indexOf('加载更多') >= 0) return false;
          return true;
        });
      }
      function playlistTitle(row) {
        const el = row.querySelector ? row.querySelector('.music-name') : null;
        return normSpace((el ? el.textContent : row.textContent) || '').trim().replace(/\s+/g, ' ');
      }
      function sendPlaylist() {
        const rows = playlistRows();
        const items = rows.map(playlistTitle);
        let current = -1;
        try {
          const pi = window.rem && window.rem.playingIndex;
          if (typeof pi === 'number' && pi >= 0) current = pi;
        } catch (e) {}
        window.chrome.webview.postMessage({ type: 'playlist', items: items, current: current });
      }
      function ensurePlaying() {
        let tries = 0;
        const timer = setInterval(function () {
          const a = getAudio();
          if (a && !a.paused) { clearInterval(timer); return; }
          if (a && a.src && a.paused) { try { a.play(); } catch (e) {} }
          if (++tries > 25) clearInterval(timer);
        }, 300);
      }
      function playPlaylistIndex(idx) {
        const rows = playlistRows();
        const row = rows[idx];
        if (!row) return false;
        let no = row.getAttribute ? row.getAttribute('data-no') : null;
        if (no === null && row.dataset && row.dataset.no !== undefined) no = row.dataset.no;
        if (no !== null && no !== undefined && typeof window.listClick === 'function') {
          window.listClick(parseInt(no, 10));
          ensurePlaying();
          return true;
        }
        if (window.jQuery) { window.jQuery(row).trigger('dblclick'); ensurePlaying(); return true; }
        row.dispatchEvent(new MouseEvent('dblclick', { bubbles: true }));
        ensurePlaying();
        return true;
      }
      function doSearch(q, chinese) {
        q = normSpace(q || '').trim();
        if (!q) return;
        const btn = document.querySelector("[data-action='search']");
        if (btn) btn.click();
        setTimeout(function () {
          try {
            const input = document.getElementById('search-wd');
            if (input) {
              input.value = q;
              input.dispatchEvent(new Event('input', { bubbles: true }));
            }
            if (typeof window.searchSubmit === 'function') window.searchSubmit();
            else if (input && input.form) input.form.requestSubmit ? input.form.requestSubmit() : input.form.submit();
          } catch (e) {}
          setTimeout(sendPlaylist, 1400);
          setTimeout(sendPlaylist, 3200);
        }, 300);
      }
      setTimeout(function () { try { sendPlaylist(); } catch (e) {} }, 6000);

      window.chrome.webview.addEventListener('message', function (ev) {
        const msg = ev.data || {};
        const a = getAudio();
        try {
          if (msg.action === 'play' && a) a.play();
          else if (msg.action === 'pause' && a) a.pause();
          else if (msg.action === 'toggle' && a) { a.paused ? a.play() : a.pause(); }
          else if (msg.action === 'seek' && a) { a.currentTime = msg.pos || 0; }
          else if (msg.action === 'searchZh' || msg.action === 'searchEn') { doSearch(msg.query || '', msg.action === 'searchZh'); }
          else if (msg.action === 'playlist') { sendPlaylist(); }
          else if (msg.action === 'playlistPlay') {
            playPlaylistIndex(Number(msg.pos) || 0);
          }
          else if (msg.action === 'next') { if (!clickBy(['下一首','下一曲','next'])) clickBy(['next']); }
          else if (msg.action === 'prev') { if (!clickBy(['上一首','上一曲','prev'])) clickBy(['prev']); }
        } catch (e) {}
        send();
      });

      // 尽量切到“播放界面”，那里会显示当前曲目信息
      setTimeout(function () {
        try {
          const nodes = document.querySelectorAll('div,span,a,button,li');
          for (const el of nodes) {
            const t = (el.textContent || '').trim();
            if (t === '播放界面' && el.offsetParent !== null) { el.click(); break; }
          }
        } catch (e) {}
      }, 2500);

      // 探测页面里可用的播放器对象，便于定位歌名来源
      setTimeout(function () {
        try {
          const info = {
            type: 'probe',
            playerKeys: window.mkPlayer ? Object.keys(window.mkPlayer).slice(0, 60) : [],
            globals: ['player', 'mkPlayer', 'audio', 'currentSong', 'songInfo']
              .filter(function (k) { return typeof window[k] !== 'undefined'; }),
            audioTitle: (document.querySelector('audio') || {}).title || '',
            docTitle: document.title || '',
            playerType: typeof window.player,
            playerKeys: window.player ? Object.keys(window.player).slice(0, 50) : [],
            msTitle: (navigator.mediaSession && navigator.mediaSession.metadata) ? (navigator.mediaSession.metadata.title || '') : '',
            msArtist: (navigator.mediaSession && navigator.mediaSession.metadata) ? (navigator.mediaSession.metadata.artist || '') : '',
            msArt: (navigator.mediaSession && navigator.mediaSession.metadata && navigator.mediaSession.metadata.artwork) ? navigator.mediaSession.metadata.artwork.length : -1,
            rows: Array.from(document.querySelectorAll('.music-name')).slice(0, 8).map(function (e) { return (e.className || '') + '|' + (e.textContent || '').trim(); }),
            bottom: Array.from(document.querySelectorAll('*')).filter(function (el) {
              const r = el.getBoundingClientRect();
              return r.height > 0 && r.top > window.innerHeight * 0.78 && el.children.length === 0;
            }).map(function (el) { return (el.className || '') + '|' + (el.textContent || '').trim(); }).filter(function (x) { return x.split('|')[1]; }).slice(0, 12),
            remProbe: (function () {
              try {
                const r = window.rem || {};
                const keys = Object.keys(r).slice(0, 40);
                let lyricInfo = null, tInfo = null;
                try {
                  if (r.lyric) lyricInfo = { n: Object.keys(r.lyric).length, sample: Object.entries(r.lyric).slice(0, 3) };
                } catch (e) {}
                try {
                  if (r.tlyric) tInfo = { n: Object.keys(r.tlyric).length, sample: Object.entries(r.tlyric).slice(0, 3) };
                } catch (e) {}
                return { keys: keys, lyric: lyricInfo, tlyric: tInfo };
              } catch (e) { return { err: String(e) }; }
            })(),
            lrcProbe: (function () {
              try {
                let t = typeof lrcText;
                let sample = '';
                if (t === 'function') { try { sample = String(lrcText()).slice(0, 100); } catch (e) { sample = 'ERR ' + e; } }
                let blobType = '';
                try { blobType = Object.prototype.toString.call(lyricBlob()); } catch (e) { blobType = 'ERR ' + e; }
                return { lrcTextType: t, lrcSample: sample, blobType: blobType, remType: typeof rem };
              } catch (e) { return { err: String(e) }; }
            })(),
            lyricProbe2: (function () {
              try {
                const mi = window.musicInfo || {};
                const area = window.lyricArea;
                let sample = [];
                let count = -1;
                try {
                  const el = area && area[0] ? area[0] : area;
                  if (el && el.children) {
                    count = el.children.length;
                    for (let i = 0; i < Math.min(count, 3); i++) {
                      const c = el.children[i];
                      sample.push((c.className || '') + '|' + (c.textContent || '').trim().slice(0, 30) + '|' +
                                  (c.getAttribute('data-time') || c.getAttribute('data-t') || c.getAttribute('data-id') || ''));
                    }
                  }
                } catch (e) {}
                return {
                  musicKeys: Object.keys(mi).slice(0, 30),
                  name: mi.name || mi.title || mi.songname || '',
                  artist: mi.artist || mi.singer || '',
                  lyricType: typeof window.lyricBlob,
                  lyricLen: window.lyricBlob ? String(window.lyricBlob).length : -1,
                  lyricHead: window.lyricBlob ? String(window.lyricBlob).slice(0, 120) : '',
                  areaCount: count,
                  areaSample: sample
                };
              } catch (e) { return { err: String(e) }; }
            })(),
            lyricProbe: (function () {
              try {
                const out = { globals: Object.keys(window).filter(function (k) { return /lyric|song|music/i.test(k); }).slice(0, 20), containers: [] };
                const nodes = document.querySelectorAll('[class*=lyric],[id*=lyric]');
                for (const el of nodes) {
                  const kids = Array.from(el.children).slice(0, 4).map(function (c) {
                    return (c.className || '') + '|' + (c.textContent || '').trim().slice(0, 30) + '|' + (c.getAttribute('data-time') || c.getAttribute('data-t') || '');
                  });
                  out.containers.push({ tag: el.tagName, cls: el.className, id: el.id, n: el.children.length, kids: kids });
                  if (out.containers.length >= 6) break;
                }
                return out;
              } catch (e) { return { err: String(e) }; }
            })(),
            playerName: window.player ? (window.player.name || window.player.title || (window.player.song && window.player.song.name) || '') : '',
            playerDom: (function () {
              const out = [];
              for (const el of document.querySelectorAll('[class*=player],[class*=active],[class*=current],[class*=playing]')) {
                const t = (el.textContent || '').trim().replace(/\s+/g, ' ');
                if (t && t.length < 60) { out.push(el.className + ' :: ' + t); if (out.length >= 15) break; }
              }
              return out;
            })(),
            dom: (function () {
              const out = [];
              const nodes = document.querySelectorAll('[class*=song],[class*=music],[class*=title],[class*=info]');
              for (const el of nodes) {
                const t = (el.textContent || '').trim().replace(/\s+/g, ' ');
                if (t && t.length < 80) {
                  out.push((el.className || '') + ' :: ' + t);
                  if (out.length >= 12) break;
                }
              }
              return out;
            })()
          };
          window.chrome.webview.postMessage(info);
        } catch (e) {}
      }, 5000);

      // 自动打开网页端的“桌面歌词”，让它连到本机的 8616
      try { localStorage.setItem('desktoplyrics', '1'); } catch (e) {}
      let tries = 0;
      const connector = setInterval(function () {
        try {
          if (typeof connectDesktopLyric === 'function') {
            connectDesktopLyric();
            clearInterval(connector);
          }
        } catch (e) {}
        if (++tries > 30) clearInterval(connector);
      }, 1500);

      // 页面内部的 rem.lyric / rem.tlyric 就是整曲时间轴
      let lastSig = '';
      function collectLyrics() {
        try {
          const r = window.rem || {};
          if (!r.lyric) return null;
          if (r.lyric === oldLyrics) return null;
          seenLyrics = r.lyric;
          const keys = Object.keys(r.lyric).map(Number).filter(t => Number.isFinite(t) && t >= 0).sort(function (a, b) { return a - b; });
          const out = [];
          for (const t of keys) {
            const text = normSpace(String(r.lyric[t] || '')).trim();
            if (!text) continue;
            let trans = '';
            if (r.tlyric) trans = normSpace(String(r.tlyric[t] || r.tlyric[String(t)] || '')).trim();
            out.push({ t: Math.round(t * 1000), text: text, trans: trans });
          }
          return out.length ? out : null;
        } catch (e) { return null; }
      }
      setInterval(function () {
        // 只读页面内存里的歌词，不另发请求；没在播放就不做任何事
        const a = getAudio();
        if (!a || !a.duration) return;
        const id = trackFor(a);
        const lines = collectLyrics();
        if (!lines) return;
        const sig = id + ':' + JSON.stringify(lines);
        if (sig === lastSig) return;
        lastSig = sig;
        send(); // announce the matching track before sending its timeline
        window.chrome.webview.postMessage({ type: 'lyrics', track: id, lines: lines });
      }, 3000);

      for (const event of ['seeked', 'play', 'pause', 'loadedmetadata']) {
        document.addEventListener(event, e => { if (e.target === getAudio()) send(); }, true);
      }
      setInterval(send, 350);
      setInterval(() => { if (window.chrome && window.chrome.webview) send(); }, 2000);
    })();
    """;
}
