# 从 GD 音乐台窗口截取专辑封面（自动检测彩色方形区域），输出 160x160 RGB565(base64)
param(
    [int]$Size = 160,
    [string]$SavePng = ""
)

$ErrorActionPreference = "Stop"
Add-Type -AssemblyName System.Drawing

Add-Type -ReferencedAssemblies System.Drawing @"
using System;
using System.Drawing;
using System.Drawing.Imaging;
using System.Runtime.InteropServices;
using System.Text;

public class GdCover2 {
    [DllImport("user32.dll")] static extern bool EnumWindows(EnumWindowsProc cb, IntPtr lp);
    [DllImport("user32.dll", CharSet=CharSet.Unicode)] static extern int GetWindowText(IntPtr h, StringBuilder s, int n);
    [DllImport("user32.dll")] static extern bool IsWindowVisible(IntPtr h);
    [DllImport("user32.dll")] static extern bool GetWindowRect(IntPtr h, out RECT r);
    [DllImport("user32.dll")] static extern bool PrintWindow(IntPtr h, IntPtr hdc, uint flags);
    delegate bool EnumWindowsProc(IntPtr h, IntPtr lp);
    [StructLayout(LayoutKind.Sequential)] public struct RECT { public int Left, Top, Right, Bottom; }

    static IntPtr FindGd() {
        IntPtr found = IntPtr.Zero;
        EnumWindows((h, lp) => {
            if (!IsWindowVisible(h)) return true;
            var sb = new StringBuilder(512);
            GetWindowText(h, sb, sb.Capacity);
            string tt = sb.ToString(); if (tt.Contains("GD Studio") || tt.Contains("GD音乐台")) { found = h; return false; }
            return true;
        }, IntPtr.Zero);
        return found;
    }

    static Bitmap CaptureWindow(IntPtr h) {
        RECT r;
        if (!GetWindowRect(h, out r)) return null;
        int w = r.Right - r.Left, ht = r.Bottom - r.Top;
        if (w <= 0 || ht <= 0) return null;
        var bmp = new Bitmap(w, ht);
        using (var g = Graphics.FromImage(bmp)) {
            IntPtr hdc = g.GetHdc();
            PrintWindow(h, hdc, 2);
            g.ReleaseHdc(hdc);
        }
        return bmp;
    }

    static bool FindCover(Bitmap bmp, out Rectangle best) {
        best = Rectangle.Empty;
        int w = bmp.Width, ht = bmp.Height;
        var rect = new Rectangle(0, 0, w, ht);
        var bd = bmp.LockBits(rect, ImageLockMode.ReadOnly, PixelFormat.Format24bppRgb);
        byte[] rgb = new byte[bd.Stride * ht];
        Marshal.Copy(bd.Scan0, rgb, 0, rgb.Length);
        bmp.UnlockBits(bd);

        int stride = bd.Stride;
        int sw = w / 4, sh = ht / 4;
        if (sw < 8 || sh < 8) return false;
        int[] sat = new int[sw * sh];
        for (int y = 0; y < sh; y++) {
            for (int x = 0; x < sw; x++) {
                int i = (y * 4) * stride + (x * 4) * 3;
                int b = rgb[i], g = rgb[i + 1], r = rgb[i + 2];
                int mx = Math.Max(r, Math.Max(g, b));
                int mn = Math.Min(r, Math.Min(g, b));
                sat[y * sw + x] = mx - mn;
            }
        }
        long[] ii = new long[(sw + 1) * (sh + 1)];
        for (int y = 1; y <= sh; y++) {
            long row = 0;
            for (int x = 1; x <= sw; x++) {
                row += sat[(y - 1) * sw + (x - 1)];
                ii[y * (sw + 1) + x] = ii[(y - 1) * (sw + 1) + x] + row;
            }
        }
        Func<int, int, int, long> sum = (x, y, s) =>
            ii[(y + s) * (sw + 1) + (x + s)] - ii[y * (sw + 1) + (x + s)] -
            ii[(y + s) * (sw + 1) + x] + ii[y * (sw + 1) + x];

        long bestScore = 0;
        int minS = (int)(sh * 0.20), maxS = (int)(sh * 0.55);
        for (int s = minS; s <= maxS; s += 2) {
            for (int y = 0; y + s <= sh; y += 2) {
                for (int x = 0; x + s <= sw; x += 2) {
                    long v = sum(x, y, s);
                    if (v > bestScore) {
                        bestScore = v;
                        best = new Rectangle(x * 4, y * 4, s * 4, s * 4);
                    }
                }
            }
        }
        if (best.Width <= 0) return false;
        double avg = (double)bestScore / ((best.Width / 4) * (best.Height / 4));
        if (avg < 18) return false;
        if (best.Y > ht * 0.55) return false;
        return true;
    }

    public static string Capture(int outSize, string savePng) {
        IntPtr h = FindGd();
        if (h == IntPtr.Zero) return "ERR=window not found";
        using (Bitmap full = CaptureWindow(h)) {
            if (full == null) return "ERR=capture";
            Rectangle cover;
            if (!FindCover(full, out cover)) return "ERR=no cover";
            if (savePng != "") {
                using (var tmp = new Bitmap(cover.Width, cover.Height))
                using (var g = Graphics.FromImage(tmp)) {
                    g.DrawImage(full, new Rectangle(0, 0, tmp.Width, tmp.Height), cover, GraphicsUnit.Pixel);
                    tmp.Save(savePng, ImageFormat.Png);
                }
            }
            using (var outBmp = new Bitmap(outSize, outSize)) {
                using (var g2 = Graphics.FromImage(outBmp)) {
                    g2.InterpolationMode = System.Drawing.Drawing2D.InterpolationMode.HighQualityBicubic;
                    g2.DrawImage(full, new Rectangle(0, 0, outSize, outSize), cover, GraphicsUnit.Pixel);
                }
                var od = outBmp.LockBits(new Rectangle(0, 0, outSize, outSize), ImageLockMode.ReadOnly, PixelFormat.Format24bppRgb);
                try {
                    byte[] pix = new byte[od.Stride * outSize];
                    Marshal.Copy(od.Scan0, pix, 0, pix.Length);
                    byte[] out565 = new byte[outSize * outSize * 2];
                    int o = 0;
                    for (int y = 0; y < outSize; y++) {
                        int row = y * od.Stride;
                        for (int x = 0; x < outSize; x++) {
                            int i = row + x * 3;
                            int b = pix[i], gg = pix[i + 1], rr = pix[i + 2];
                            ushort v = (ushort)(((rr >> 3) << 11) | ((gg >> 2) << 5) | (b >> 3));
                            out565[o++] = (byte)(v & 0xFF);
                            out565[o++] = (byte)(v >> 8);
                        }
                    }
                    return Convert.ToBase64String(out565);
                } finally {
                    outBmp.UnlockBits(od);
                }
            }
        }
    }
}
"@

$b64 = [GdCover2]::Capture($Size, $SavePng)
Write-Output $b64
