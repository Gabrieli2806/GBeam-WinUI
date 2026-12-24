using System.ComponentModel;
using Microsoft.UI.Xaml.Media.Imaging;
using Microsoft.UI.Xaml.Navigation;
using Windows.Storage.Streams;

namespace GBeam.Windows.Views;

/// <summary>A label and a value, shown as one small tile.</summary>
public sealed record Metric(string Label, string Value);

/// <summary>One game or app of the computer.</summary>
public sealed class AppTile : INotifyPropertyChanged
{
    private ImageSource? _art;
    private bool _running;

    public AppTile(HostApp app) => App = app;

    public HostApp App { get; }

    public string Title => App.Title;

    public string RunningLabel => Loc.Get("AppRunning");

    public ImageSource? Art
    {
        get => _art;
        set { _art = value; Changed(nameof(Art)); }
    }

    public bool Running
    {
        get => _running;
        set { _running = value; Changed(nameof(RunningVisibility)); }
    }

    public Visibility RunningVisibility => _running ? Visibility.Visible : Visibility.Collapsed;

    public event PropertyChangedEventHandler? PropertyChanged;

    private void Changed(string name) => PropertyChanged?.Invoke(this, new PropertyChangedEventArgs(name));
}

public sealed partial class AppsPage : Page
{
    private readonly DispatcherTimer _liveTimer = new() { Interval = TimeSpan.FromSeconds(1) };
    private readonly List<AppTile> _tiles = [];
    private SavedHost? _host;
    private HostClient? _client;
    private ServerInfo? _info;
    private bool _starting;
    private string _reportFolder = "";
    private SessionReport? _shownReport;

    public AppsPage()
    {
        InitializeComponent();
        _liveTimer.Tick += (_, _) => ShowLiveStats();
        // The stream belongs to the app: this page only shows it, and picks it up again when it is reopened.
        Loaded += (_, _) =>
        {
            StreamSession.Current.Changed += Session_Changed;
            ShowSession();
        };
        Unloaded += (_, _) =>
        {
            StreamSession.Current.Changed -= Session_Changed;
            _liveTimer.Stop();
            _client?.Dispose();
            _client = null;
        };
    }

    protected override async void OnNavigatedTo(NavigationEventArgs e)
    {
        base.OnNavigatedTo(e);
        _host = e.Parameter as SavedHost;
        if (_host is null) return;
        HostTitle.Text = _host.Name;
        HostSubtitle.Text = $"{_host.Address}:{_host.HttpPort}";
        _client = HostService.Instance.CreateClient(_host);
        await LoadAsync();
    }

    private async Task LoadAsync()
    {
        if (_client is null || _host is null) return;
        try
        {
            _info = await _client.GetServerInfoAsync();
            List<HostApp> apps = await _client.GetAppsAsync();
            _tiles.Clear();
            _tiles.AddRange(apps.Select(a => new AppTile(a)));
            AppGrid.ItemsSource = _tiles.ToList();
            ShowHostState();
            LoadingRing.IsActive = false;
            LoadingRing.Visibility = Visibility.Collapsed;

            // Covers come one by one; the grid is usable while they arrive.
            foreach (AppTile tile in _tiles.ToList())
            {
                if (_client is null) return;
                byte[]? png = await _client.GetBoxArtAsync(tile.App.Id);
                if (png is { Length: > 0 }) tile.Art = await ToImageAsync(png);
            }
        }
        catch (Exception ex)
        {
            LoadingRing.IsActive = false;
            LoadingRing.Visibility = Visibility.Collapsed;
            ShowNotice(InfoBarSeverity.Error, Loc.GetFormat("AppsLoadFailed", ex.Message));
        }
    }

    private void ShowHostState()
    {
        if (_info is null || _host is null) return;
        HostApp? running = _tiles.FirstOrDefault(t => t.App.Id == _info.CurrentGame)?.App;
        foreach (AppTile tile in _tiles) tile.Running = tile.App.Id == _info.CurrentGame;
        HostSubtitle.Text = _info.IsBusy
            ? Loc.GetFormat("AppsHostBusy", running?.Title ?? Loc.Get("AppsUnknownApp"))
            : Loc.GetFormat("AppsHostReady", _host.Address);
        QuitButton.Visibility = _info.IsBusy ? Visibility.Visible : Visibility.Collapsed;
    }

    private static async Task<ImageSource?> ToImageAsync(byte[] bytes)
    {
        try
        {
            using var stream = new InMemoryRandomAccessStream();
            using (var writer = new DataWriter(stream.GetOutputStreamAt(0)))
            {
                writer.WriteBytes(bytes);
                await writer.StoreAsync();
            }
            var image = new BitmapImage { DecodePixelWidth = 336 };
            await image.SetSourceAsync(stream);
            return image;
        }
        catch (Exception)
        {
            return null;
        }
    }

    private async void App_Click(object sender, ItemClickEventArgs e)
    {
        if (e.ClickedItem is not AppTile tile || _client is null || _host is null || _starting) return;
        if (StreamRunner.IsRunning)
        {
            ShowNotice(InfoBarSeverity.Informational, Loc.Get("StreamAlreadyOpen"));
            return;
        }
        _starting = true;
        try
        {
            _info = await _client.GetServerInfoAsync();
            if (_info.IsBusy && _info.CurrentGame != tile.App.Id)
            {
                string other = _tiles.FirstOrDefault(t => t.App.Id == _info.CurrentGame)?.Title ?? Loc.Get("AppsUnknownApp");
                var dialog = new ContentDialog
                {
                    XamlRoot = XamlRoot,
                    Title = Loc.GetFormat("SwitchAskTitle", other),
                    Content = Loc.GetFormat("SwitchAskBody", other, tile.Title),
                    PrimaryButtonText = Loc.Get("SwitchConfirm"),
                    CloseButtonText = Loc.Get("Cancel"),
                    DefaultButton = ContentDialogButton.Close,
                };
                if (await Dialogs.ShowAsync(dialog) != ContentDialogResult.Primary) return;
                await _client.QuitAsync();
                _info = await _client.GetServerInfoAsync();
            }

            Notice.IsOpen = false;
            // The session gets a client of its own: this page's goes away with the page.
            HostClient? client = HostService.Instance.CreateClient(_host);
            if (client is null) return;
            await StreamSession.Current.RunAsync(
                client, _host, tile.App, SettingsService.Instance.Settings.Stream, App.WindowCenter(), HostService.Instance.DataFolder);
            App.MainWindow?.BringToFront();
        }
        catch (Exception ex)
        {
            ShowNotice(InfoBarSeverity.Error, Loc.GetFormat("StreamFailed", ex.Message));
        }
        finally
        {
            _starting = false;
        }
    }

    private async void Session_Changed()
    {
        ShowSession();
        if (!StreamSession.Current.IsActive) await RefreshStateAsync();
    }

    /// <summary>The running stream, whichever computer it is from, or how this computer's last one went.</summary>
    private void ShowSession()
    {
        StreamSession session = StreamSession.Current;
        LiveCard.Visibility = session.IsActive ? Visibility.Visible : Visibility.Collapsed;
        LiveStop.IsEnabled = !session.IsEnding;
        if (session.IsActive)
        {
            ReportCard.Visibility = Visibility.Collapsed;
            LiveTitle.Text = Loc.GetFormat(session.IsEnding ? "LiveEnding" : "LiveStarting", session.AppTitle);
            LiveTiles.ItemsSource = null;
            ShowLiveStats();
            _liveTimer.Start();
            return;
        }

        _liveTimer.Stop();
        if (session.Host is null || session.Host != _host) return;
        if (session.Report is { } report && report != _shownReport)
        {
            _shownReport = report;
            ShowReport(report);
        }
        if (session.Error is { } error)
        {
            ShowNotice(InfoBarSeverity.Error, error is NoDecoderException missing
                ? Loc.GetFormat("ErrorNoDecoder", missing.Codec)
                : Loc.GetFormat("StreamFailed", error.Message));
            session.Dismiss();
        }
    }

    private async Task RefreshStateAsync()
    {
        if (_client is null) return;
        try
        {
            _info = await _client.GetServerInfoAsync();
            ShowHostState();
        }
        catch (Exception)
        {
            // The list stays as it was; the next action reports the problem.
        }
    }

    private void ShowLiveStats()
    {
        if (StreamSession.Current.IsEnding || !StreamRunner.TryGetStats(out LiveStats s)) return;
        if (s.State != 2)
        {
            LiveTitle.Text = Loc.Get(s.State == 3 ? "LiveReconnecting" : "LiveCut");
            LiveTiles.ItemsSource = null;
            return;
        }
        LiveTitle.Text = Loc.GetFormat("LiveTitle", $"{s.Width}x{s.Height} {s.CodecName}");
        LiveTiles.ItemsSource = new List<Metric>
        {
            new(Loc.Get("MetricFps"), $"{s.IncomingFps:0} / {s.Fps}"),
            new(Loc.Get("MetricHost"), $"{s.HostMs:0.0} ms"),
            new(Loc.Get("MetricNetwork"), $"{s.RttMs:0} ms"),
            new(Loc.Get("MetricDecode"), $"{s.DecodeMs:0.0} ms"),
            new(Loc.Get("MetricRender"), $"{s.RenderMs:0.0} ms"),
            new(Loc.Get("MetricPacing"), $"\u00B1{s.ArrivalJitterMs:0.0} ms"),
            new(Loc.Get("MetricBitrate"), $"{s.BitrateMbps:0.0} Mbps"),
            new(Loc.Get("MetricLost"), $"{s.FramesLostNetwork}"),
        };
    }

    /// <summary>How the stream went and, when it was not smooth, which part was responsible.</summary>
    private void ShowReport(SessionReport r)
    {
        ReportAdvice.Children.Clear();
        _reportFolder = r.RecordingFolder ?? Path.GetDirectoryName(r.LogPath) ?? "";
        ReportFolder.Content = Loc.Get(r.RecordingFolder is null ? "ReportOpenLog" : "ReportFolder.Content");
        ReportTitle.Text = Loc.GetFormat("ReportTitle", r.AppTitle);
        if (r.Seconds <= 0)
        {
            ReportSummary.Text = Loc.GetFormat("ReportNoVideo", r.Result);
            ReportTiles.ItemsSource = null;
            AddAdvice(r.Result switch
            {
                StreamResult.NoVideoTraffic => Loc.Get("AdviceNoTraffic"),
                StreamResult.NoDecoder => Loc.Get("AdviceNoDecoder"),
                StreamResult.GpuLost => Loc.Get("AdviceGpuLost"),
                _ => FailedStageText(r.FailedStage),
            });
            ReportCard.Visibility = Visibility.Visible;
            return;
        }

        var length = TimeSpan.FromSeconds(r.Seconds);
        ReportSummary.Text = $"{r.Width}x{r.Height} {r.Codec} \u00B7 {(int)length.TotalMinutes}:{length.Seconds:00}";
        ReportTiles.ItemsSource = new List<Metric>
        {
            new(Loc.Get("MetricFps"), $"{r.RenderedFps:0.0} / {r.TargetFps}"),
            new(Loc.Get("MetricHost"), $"{r.HostMs:0.0} ms"),
            new(Loc.Get("MetricDecode"), $"{r.DecodeMs:0.00} ms"),
            new(Loc.Get("MetricThisPc"), $"{r.ClientMs:0.0} ms"),
            new(Loc.Get("MetricThisPcWorst"), $"{r.ClientP99Ms:0.0} ms"),
            new(Loc.Get("MetricLost"), $"{r.FramesLostNetwork}"),
        };

        double frameMs = 1000.0 / Math.Max(1, r.TargetFps);
        bool anything = false;
        if (r.Result != 0)
        {
            AddAdvice(r.Result switch
            {
                StreamResult.GpuLost => Loc.Get("AdviceGpuLost"),
                StreamResult.AppGone => Loc.Get("AdviceAppGone"),
                _ => Loc.GetFormat("AdviceEndedWithError", r.Result),
            });
            anything = true;
        }
        if (r.Reconnections > 0) { AddAdvice(Loc.Plural("AdviceReconnected", r.Reconnections)); anything = true; }
        if (r.FramesLostNetwork > r.Seconds) { AddAdvice(Loc.GetFormat("AdviceNetwork", r.FramesLostNetwork)); anything = true; }
        if (r.Seconds > 10 && r.RenderedFps < r.TargetFps * 0.9)
        {
            AddAdvice(Loc.GetFormat("AdviceHostFps", $"{r.RenderedFps:0}", r.TargetFps));
            anything = true;
        }
        else if (r.ArrivalP99Ms > frameMs * 2.2)
        {
            AddAdvice(Loc.GetFormat("AdvicePacing", $"{r.ArrivalP99Ms:0}", $"{frameMs:0.0}"));
            anything = true;
        }
        if (r.ClientP99Ms > frameMs) { AddAdvice(Loc.GetFormat("AdviceClient", $"{r.ClientP99Ms:0}")); anything = true; }
        if (!anything) AddAdvice(Loc.Get("AdviceSmooth"));
        ReportCard.Visibility = Visibility.Visible;
    }

    /// <summary>What to look at when the connection did not get past one of its steps.</summary>
    private string FailedStageText(ConnectStage stage)
    {
        int port = ConnectStages.Port(stage, _host?.HttpPort ?? 0);
        return stage switch
        {
            ConnectStage.Address => Loc.Get("FailedAddress"),
            ConnectStage.Handshake => Loc.GetFormat("FailedHandshake", port),
            ConnectStage.Control => Loc.GetFormat("FailedControl", port),
            ConnectStage.Video => Loc.GetFormat("FailedVideo", port),
            ConnectStage.Audio => Loc.GetFormat("FailedAudio", port),
            _ => Loc.Get("AdviceStartFailed"),
        };
    }

    private void AddAdvice(string text) =>
        ReportAdvice.Children.Add(new TextBlock
        {
            Text = text,
            TextWrapping = TextWrapping.Wrap,
            Style = (Style)Application.Current.Resources["BodyTextBlockStyle"],
        });

    private void ShowNotice(InfoBarSeverity severity, string message)
    {
        Notice.Severity = severity;
        Notice.Message = message;
        Notice.IsOpen = true;
    }

    private void ReportFolder_Click(object sender, RoutedEventArgs e) => AppInfo.OpenFolder(_reportFolder);

    private void Stop_Click(object sender, RoutedEventArgs e) => StreamSession.Current.Stop();

    private void CloseReport_Click(object sender, RoutedEventArgs e)
    {
        StreamSession.Current.Dismiss();
        ReportCard.Visibility = Visibility.Collapsed;
    }

    private void Back_Click(object sender, RoutedEventArgs e) => MainPage.Current?.ShowHosts();

    private async void Quit_Click(object sender, RoutedEventArgs e)
    {
        if (_client is null) return;
        try
        {
            await _client.QuitAsync();
        }
        catch (Exception ex)
        {
            ShowNotice(InfoBarSeverity.Error, Loc.GetFormat("QuitFailed", ex.Message));
        }
        await RefreshStateAsync();
    }
}
