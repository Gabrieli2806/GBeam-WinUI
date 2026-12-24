using G2806.Common.Storage;
namespace GBeam.Windows;

public partial class App : Application
{
    public static Window? MainWindow { get; private set; }

    public App()
    {
        Loc.ApplyDevLanguage("GBEAM_LANG");
        AppInfo.Initialize("GBeam");
        // A host that goes away mid-request must never take the window down.
        CrashHandler.Install(this, keepRunning: true);
        InitializeComponent();
    }

    protected override void OnLaunched(Microsoft.UI.Xaml.LaunchActivatedEventArgs e)
    {
        // One window per user: a second launch brings the running one forward (the library does it in Ready).
        if (!SingleInstance.TryClaim("G2806.GBeam", out _))
        {
            Exit();
            return;
        }

        // The settings file is read here, after the claim: a second copy must not touch it.
        var settings = SettingsService.Instance.Settings;

        var window = WindowSetup.Create(new MainWindowOptions
        {
            Title = "GBeam",
            IconPath = @"Assets\gbeam.ico",
            Width = 1180,
            Height = 860,
            // Measured on the installed app at 150 %: below 1120 DIPs the Computers page header (title,
            // subtitle and three buttons) squeezes the English title to one letter per line (the nav pane
            // stays expanded at 320). Spanish fits from 1060.
            MinWidth = 1120,
            MinHeight = 640,
        });
        MainWindow = window;
        window.AppWindow.Closing += Window_Closing;
        StreamRunner.Log = AppLog.Write;
        StreamRunner.Translate = text => Loc.GetOr(text.Key, text.English);

        HostService.Instance.Initialize();

        var frame = new Frame();
        window.Content = frame;
        ThemeService.Instance.Initialize(window,
            AppearanceValues.ParseTheme(settings.ThemeMode), AppearanceValues.ParseBackdrop(settings.BackdropType));
        StorageNotice.Attach(window);
        frame.Navigate(typeof(MainPage));
        if (frame.Content is MainPage page)
            window.SetTitleBar(page.TitleBarElement);

        SingleInstance.Ready(window);
        window.Activate();
    }

    /// <summary>
    /// How long closing the app waits for its stream. Telling the host takes up to 2 s; it can take longer only
    /// while connecting to one that does not answer, and there nobody is left waiting.
    /// </summary>
    private static readonly TimeSpan CloseLimit = TimeSpan.FromSeconds(5);

    private static bool _closing, _mayClose;

    private static async void Window_Closing(Microsoft.UI.Windowing.AppWindow sender, Microsoft.UI.Windowing.AppWindowClosingEventArgs args)
    {
        SettingsService.Instance.Flush();
        if (_mayClose || !StreamSession.Current.IsActive) return;
        args.Cancel = true;
        if (_closing) return;
        _closing = true;
        if (!await StreamSession.Current.EndAsync(StopReason.AppClosing, CloseLimit))
            AppLog.Write("Closing without waiting any longer for the stream to end.");
        _mayClose = true;
        MainWindow?.Close();
    }

    /// <summary>A point in the middle of the app window: the stream opens on that monitor.</summary>
    public static (int X, int Y) WindowCenter()
    {
        if (MainWindow?.AppWindow is { } window)
            return (window.Position.X + window.Size.Width / 2, window.Position.Y + window.Size.Height / 2);
        return (0, 0);
    }
}
