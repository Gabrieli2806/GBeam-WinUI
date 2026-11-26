using System.Runtime.InteropServices;
using Microsoft.UI;
using Microsoft.UI.Windowing;
using Microsoft.Windows.AppLifecycle;
using WinRT.Interop;

namespace GBeam.Windows;

public partial class App : Application
{
    private const string InstanceKey = "GBeam.Main";

    private Window? _window;
    private IntPtr _hwnd;
    private AppWindow? _appWindow;

    public static Window? MainWindow { get; private set; }

    public App()
    {
        InitializeComponent();
        UnhandledException += (_, e) =>
        {
            // A host that goes away mid-request must never take the window down.
            System.Diagnostics.Debug.WriteLine($"[App] Unhandled: {e.Exception}");
            Log($"Unhandled: {e.Exception}");
            e.Handled = true;
        };
    }

    protected override void OnLaunched(Microsoft.UI.Xaml.LaunchActivatedEventArgs e)
    {
        // One window per user: a second launch brings the running one forward.
        var activation = AppInstance.GetCurrent().GetActivatedEventArgs();
        var main = AppInstance.FindOrRegisterForKey(InstanceKey);
        if (!main.IsCurrent)
        {
            Task.Run(() => main.RedirectActivationToAsync(activation).AsTask()).Wait();
            Exit();
            return;
        }
        main.Activated += (_, _) => UiThread.Post(ShowWindow);

        _window = new Window { Title = "GBeam", ExtendsContentIntoTitleBar = true };
        MainWindow = _window;
        _hwnd = WindowNative.GetWindowHandle(_window);
        _appWindow = AppWindow.GetFromWindowId(Win32Interop.GetWindowIdFromWindow(_hwnd));
        _appWindow.SetIcon(Path.Combine(AppContext.BaseDirectory, "Assets", "gbeam.ico"));

        var scale = GetDpiForWindow(_hwnd) / 96.0;
        _appWindow.Resize(new global::Windows.Graphics.SizeInt32((int)(1180 * scale), (int)(860 * scale)));
        _appWindow.Closing += (_, _) => StreamRunner.Stop();

        UiThread.Initialize(_window.DispatcherQueue);
        HostService.Instance.Initialize();

        var frame = new Frame();
        _window.Content = frame;
        ThemeService.Instance.Initialize(_window);
        frame.Navigate(typeof(MainPage));
        if (frame.Content is MainPage page)
            _window.SetTitleBar(page.TitleBarElement);

        _window.Activate();
    }

    public void ShowWindow()
    {
        _appWindow?.Show();
        ShowWindowNative(_hwnd, 9);     // SW_RESTORE
        SetForegroundWindow(_hwnd);
    }

    /// <summary>A point in the middle of the app window: the stream opens on that monitor.</summary>
    public static (int X, int Y) WindowCenter()
    {
        if (Current is App { _appWindow: { } window })
            return (window.Position.X + window.Size.Width / 2, window.Position.Y + window.Size.Height / 2);
        return (0, 0);
    }

    /// <summary>Errors that were swallowed to keep the window up, so they can still be found.</summary>
    public static void Log(string message)
    {
        try
        {
            var folder = Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.LocalApplicationData), "GBeam");
            Directory.CreateDirectory(folder);
            var file = Path.Combine(folder, "app.log");
            if (File.Exists(file) && new FileInfo(file).Length > 512 * 1024) File.Delete(file);
            File.AppendAllText(file, $"{DateTime.Now:yyyy-MM-dd HH:mm:ss} {message}{Environment.NewLine}");
        }
        catch
        {
        }
    }

    [DllImport("user32.dll")] private static extern int GetDpiForWindow(IntPtr hwnd);
    [DllImport("user32.dll", EntryPoint = "ShowWindow")] private static extern bool ShowWindowNative(IntPtr hwnd, int cmd);
    [DllImport("user32.dll")] private static extern bool SetForegroundWindow(IntPtr hwnd);
}
