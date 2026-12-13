using System;
using System.Drawing;
using System.Drawing.Drawing2D;
using System.Windows.Forms;

namespace GdPlayer;

/// <summary>Crop and zoom a picture to the 1280x452 screen before sending it.</summary>
public sealed class WallpaperForm : Form
{
    private const int FrameW = 720, FrameH = 254;
    private readonly Bitmap _source;
    private readonly Panel _preview = new() { Size = new Size(FrameW, FrameH), Location = new Point(16, 16) };
    private float _zoom = 1f;
    private PointF _pan;
    private bool _dragging;
    private Point _last;

    public Bitmap? Result { get; private set; }

    public WallpaperForm(string path)
    {
        using (var raw = Image.FromFile(path)) _source = new Bitmap(raw);

        Text = "裁剪壁纸";
        ClientSize = new Size(FrameW + 32, FrameH + 118);
        StartPosition = FormStartPosition.CenterParent;
        BackColor = Color.FromArgb(18, 22, 32);
        ForeColor = Color.Gainsboro;
        FormBorderStyle = FormBorderStyle.FixedDialog;
        MaximizeBox = false;
        MinimizeBox = false;

        _preview.BackColor = Color.Black;
        _preview.Paint += PaintPreview;
        _preview.MouseDown += (_, e) => { _dragging = true; _last = e.Location; };
        _preview.MouseUp += (_, _) => _dragging = false;
        _preview.MouseMove += (_, e) =>
        {
            if (!_dragging) return;
            _pan = new PointF(_pan.X + e.X - _last.X, _pan.Y + e.Y - _last.Y);
            _last = e.Location;
            Clamp();
            _preview.Invalidate();
        };
        _preview.MouseWheel += (_, e) =>
        {
            float old = Scale();
            _zoom = Math.Clamp(_zoom * (e.Delta > 0 ? 1.12f : 1f / 1.12f), 1f, 8f);
            float ratio = Scale() / old;
            _pan = new PointF(_pan.X * ratio, _pan.Y * ratio);
            Clamp();
            _preview.Invalidate();
        };

        var hint = new Label
        {
            Text = "拖动平移 · 滚轮缩放 · 画面按 1280×452 比例裁剪",
            AutoSize = true,
            Location = new Point(18, FrameH + 26),
            ForeColor = Color.FromArgb(160, 176, 198),
        };
        var fit = new Button { Text = "适应", Location = new Point(FrameW - 330, FrameH + 52), Width = 82, Height = 36 };
        var cancel = new Button { Text = "取消", Location = new Point(FrameW - 236, FrameH + 52), Width = 82, Height = 36 };
        var send = new Button { Text = "发送到屏幕", Location = new Point(FrameW - 142, FrameH + 52), Width = 132, Height = 36, BackColor = Color.FromArgb(72, 118, 214), ForeColor = Color.White };
        fit.Click += (_, _) => { _zoom = 1f; _pan = PointF.Empty; Clamp(); _preview.Invalidate(); };
        cancel.Click += (_, _) => DialogResult = DialogResult.Cancel;
        send.Click += (_, _) => { Result = Render(1280, 452); DialogResult = DialogResult.OK; };

        Controls.AddRange(new Control[] { _preview, hint, fit, cancel, send });
    }

    private float BaseScale => Math.Max((float)FrameW / _source.Width, (float)FrameH / _source.Height);
    private float Scale() => BaseScale * _zoom;

    private void Clamp()
    {
        float w = _source.Width * Scale(), h = _source.Height * Scale();
        float maxX = Math.Max(0, (w - FrameW) / 2), maxY = Math.Max(0, (h - FrameH) / 2);
        _pan = new PointF(Math.Clamp(_pan.X, -maxX, maxX), Math.Clamp(_pan.Y, -maxY, maxY));
    }

    private void PaintPreview(object? sender, PaintEventArgs e)
    {
        e.Graphics.InterpolationMode = InterpolationMode.HighQualityBicubic;
        e.Graphics.PixelOffsetMode = PixelOffsetMode.HighQuality;
        DrawInto(e.Graphics, FrameW, FrameH, 0, 0);
    }

    private void DrawInto(Graphics g, int width, int height, int ox, int oy)
    {
        float k = (float)width / FrameW;
        float scale = Scale() * k;
        float w = _source.Width * scale, h = _source.Height * scale;
        float x = ox + (width - w) / 2 + _pan.X * k;
        float y = oy + (height - h) / 2 + _pan.Y * k;
        g.DrawImage(_source, x, y, w, h);
    }

    public Bitmap Render(int width, int height)
    {
        var bmp = new Bitmap(width, height, System.Drawing.Imaging.PixelFormat.Format24bppRgb);
        using (var g = Graphics.FromImage(bmp))
        {
            g.InterpolationMode = InterpolationMode.HighQualityBicubic;
            g.PixelOffsetMode = PixelOffsetMode.HighQuality;
            DrawInto(g, width, height, 0, 0);
        }
        return bmp;
    }

    protected override void Dispose(bool disposing)
    {
        if (disposing) _source.Dispose();
        base.Dispose(disposing);
    }
}
