using System;
using System.IO;
using System.Threading;
using System.Windows.Forms;

namespace GdPlayer;

internal static class Program
{
    private static Mutex? _mutex;

    private static void StartupLog(string message)
    {
        try
        {
            string dir = Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.LocalApplicationData), "GDPlayer");
            Directory.CreateDirectory(dir);
            File.AppendAllText(Path.Combine(dir, "startup.log"), $"{DateTime.Now:HH:mm:ss.fff} {message}\n");
        }
        catch { }
    }

    private static async System.Threading.Tasks.Task<int> RunWallAsync(string path)
    {
        var bridge = new Bridge();
        bridge.Start();
        // Give the screen time to reconnect to this short-lived server.
        await System.Threading.Tasks.Task.Delay(2500);
        await bridge.SendWallpaperAsync(path);
        await System.Threading.Tasks.Task.Delay(2500);
        await bridge.DisposeAsync();
        return 0;
    }

    private static async System.Threading.Tasks.Task<int> RunRandomWallAsync()
    {
        var bridge = new Bridge();
        bridge.Start();
        await System.Threading.Tasks.Task.Delay(2500);
        await bridge.RefreshAutoWallpaperAsync();
        await System.Threading.Tasks.Task.Delay(4000);
        await bridge.DisposeAsync();
        return 0;
    }

    [STAThread]
    private static int Main(string[] args)
    {
        StartupLog("main enter");
        if (args.Length >= 1 && args[0] == "--randomwall")
            return RunRandomWallAsync().GetAwaiter().GetResult();
        if (args.Length >= 2 && args[0] == "--wall")
        {
            return RunWallAsync(args[1]).GetAwaiter().GetResult();
        }
        _mutex = new Mutex(true, "GDPlayer.SingleInstance", out bool created);
        if (!created)
        {
            MessageBox.Show("GD 音乐台播放器已经在运行。", "GD 播放器", MessageBoxButtons.OK, MessageBoxIcon.Information);
            return 1;
        }
        ApplicationConfiguration.Initialize();
        Application.Run(new MainForm());
        GC.KeepAlive(_mutex);
        return 0;
    }
}
