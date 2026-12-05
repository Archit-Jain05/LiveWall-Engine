using System.Threading;
using System.Windows;

namespace LiveWallSettings;

/// <summary>One window at a time: opening LiveWall again (tray, Start menu) brings the open one forward.</summary>
public partial class App : Application
{
    Mutex? single;
    const string ShowEvent = @"Local\LiveWall.Settings.Show";

    protected override void OnStartup(StartupEventArgs e)
    {
        single = new Mutex(true, @"Local\LiveWall.Settings", out bool first);
        if (!first)
        {
            if (EventWaitHandle.TryOpenExisting(ShowEvent, out EventWaitHandle? show)) show.Set();
            Shutdown();
            return;
        }
        base.OnStartup(e);
        var window = new MainWindow();
        window.Show();
        var signal = new EventWaitHandle(false, EventResetMode.AutoReset, ShowEvent);
        new Thread(() =>
        {
            while (signal.WaitOne())
                Dispatcher.Invoke(() =>
                {
                    if (window.WindowState == WindowState.Minimized) window.WindowState = WindowState.Normal;
                    window.Activate();
                    window.Topmost = true; window.Topmost = false;   // over whatever had the focus
                });
        }) { IsBackground = true }.Start();
    }
}
