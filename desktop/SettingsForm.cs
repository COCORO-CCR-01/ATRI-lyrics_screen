using System;
using System.Drawing;
using System.Windows.Forms;

namespace GdPlayer;

public sealed class SettingsForm : Form
{
    private readonly Bridge _bridge;
    private readonly TextBox _key = new() { Width = 420 };
    private readonly TextBox _city = new() { Width = 200 };
    private readonly Label _status = new() { AutoSize = true, ForeColor = Color.Gainsboro };
    private readonly CheckBox _autoWall = new() { Text = "自动更换二次元壁纸", AutoSize = true, Location = new Point(24, 150), ForeColor = Color.Gainsboro };
    private readonly NumericUpDown _wallMinutes = new() { Minimum = 5, Maximum = 240, Value = 15, Location = new Point(300, 148), Width = 70 };

    public SettingsForm(Bridge bridge)
    {
        _bridge = bridge;
        Text = "屏幕设置";
        Width = 640;
        Height = 380;
        StartPosition = FormStartPosition.CenterParent;
        BackColor = Color.FromArgb(20, 24, 34);
        ForeColor = Color.Gainsboro;
        FormBorderStyle = FormBorderStyle.FixedDialog;
        MaximizeBox = false;
        MinimizeBox = false;

        var keyLabel = new Label { Text = "心知天气 API Key", AutoSize = true, Location = new Point(24, 24) };
        _key.Location = new Point(24, 50);
        _key.UseSystemPasswordChar = true;
        var cityLabel = new Label { Text = "城市（拼音/中文）", AutoSize = true, Location = new Point(24, 90) };
        _city.Location = new Point(24, 116);

        var save = new Button { Text = "保存并下发", Location = new Point(24, 196), Width = 120, Height = 36 };
        var weather = new Button { Text = "刷新天气", Location = new Point(156, 196), Width = 110, Height = 36 };
        var saying = new Button { Text = "换一言", Location = new Point(278, 196), Width = 100, Height = 36 };
        var wallLabel = new Label { Text = "分钟", AutoSize = true, Location = new Point(376, 151), ForeColor = Color.Gainsboro };
        var wall = new Button { Text = "选择壁纸并发送", Location = new Point(390, 196), Width = 160, Height = 36 };
        _status.Location = new Point(24, 248);
        _autoWall.Checked = _bridge.AutoWallEnabled;
        _wallMinutes.Value = _bridge.WallMinutes;

        var (key, city) = _bridge.ScreenSettings;
        _key.Text = key;
        _city.Text = city;

        save.Click += async (_, _) =>
        {
            _status.Text = "正在下发…";
            await _bridge.ConfigureScreenAsync(_key.Text, _city.Text, _autoWall.Checked, (int)_wallMinutes.Value);
            _status.Text = "已保存，天气与一言已发送";
        };
        weather.Click += async (_, _) =>
        {
            _status.Text = "正在更新天气…";
            await _bridge.RefreshWeatherAsync();
            _status.Text = "天气请求完成，详情见主窗口状态栏";
        };
        saying.Click += async (_, _) =>
        {
            _status.Text = "正在获取一言…";
            await _bridge.RefreshSayingAsync();
            _status.Text = "一言已发送";
        };
        wall.Click += async (_, _) =>
        {
            using var pick = new OpenFileDialog { Filter = "图片|*.jpg;*.jpeg;*.png;*.bmp;*.webp" };
            if (pick.ShowDialog(this) != DialogResult.OK) return;
            using var crop = new WallpaperForm(pick.FileName);
            if (crop.ShowDialog(this) != DialogResult.OK || crop.Result is null) { _status.Text = "已取消"; return; }
            _status.Text = "正在传输壁纸…";
            using (var result = crop.Result) await _bridge.SendWallpaperAsync(result);
            _status.Text = "壁纸已发送";
        };

        Controls.AddRange(new Control[] { keyLabel, _key, cityLabel, _city, _autoWall, _wallMinutes, wallLabel, save, weather, saying, wall, _status });
    }
}
