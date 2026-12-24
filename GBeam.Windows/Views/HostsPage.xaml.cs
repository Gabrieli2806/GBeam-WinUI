using System.ComponentModel;
using Microsoft.UI;

namespace GBeam.Windows.Views;

/// <summary>One computer in the list, with the state it reported last.</summary>
public sealed class HostRow : INotifyPropertyChanged
{
    private static readonly Brush Online = new SolidColorBrush(ColorHelper.FromArgb(255, 16, 185, 129));
    private static readonly Brush Busy = new SolidColorBrush(ColorHelper.FromArgb(255, 245, 158, 11));
    private static readonly Brush Offline = new SolidColorBrush(ColorHelper.FromArgb(255, 156, 163, 175));

    private string _status = Loc.Get("HostChecking");
    private Brush _statusBrush = Offline;
    private bool _canOpen;
    private bool _needsPairing;

    public HostRow(SavedHost host) => Host = host;

    public SavedHost Host { get; }

    public string Name => Host.Name.Length > 0 ? Host.Name : Host.Address;

    public string Detail => $"{Host.Address}:{Host.HttpPort}";

    /// <summary>The main button pairs a computer that is not paired yet, and opens one that is.</summary>
    public string OpenLabel => _needsPairing ? Loc.Get("HostPair") : Loc.Get("HostOpen");

    public string RemoveLabel => Loc.Get("HostRemove");

    public bool NeedsPairing => _needsPairing;

    public string Status => _status;

    public Brush StatusBrush => _statusBrush;

    public bool CanOpen => _canOpen;

    public event PropertyChangedEventHandler? PropertyChanged;

    /// <summary>Asks the computer how it is and shows the answer.</summary>
    public async Task RefreshAsync()
    {
        try
        {
            using HostClient? client = HostService.Instance.CreateClient(Host);
            if (client is null)
            {
                Set(Loc.Get(HostService.Instance.IdentityProblem == IdentityProblem.Unavailable ? "HostIdentityUnavailable" : "HostNoIdentity"),
                    Offline, false, false);
                return;
            }
            using var timeout = new CancellationTokenSource(TimeSpan.FromSeconds(4));
            ServerInfo info = await client.GetServerInfoAsync(timeout.Token);
            if (!info.Paired) Set(Loc.Get("HostNotPaired"), Busy, true, true);
            else if (info.IsBusy) Set(Loc.Get("HostBusy"), Busy, true, false);
            else Set(Loc.Get("HostOnline"), Online, true, false);
        }
        catch (Exception)
        {
            Set(Loc.Get("HostOffline"), Offline, false, !Host.IsPaired);
        }
    }

    private void Set(string status, Brush brush, bool canOpen, bool needsPairing)
    {
        _status = status;
        _statusBrush = brush;
        _canOpen = canOpen;
        _needsPairing = needsPairing;
        foreach (string name in new[] { nameof(Status), nameof(StatusBrush), nameof(CanOpen), nameof(OpenLabel) })
            PropertyChanged?.Invoke(this, new PropertyChangedEventArgs(name));
    }
}

public sealed partial class HostsPage : Page
{
    private readonly List<HostRow> _rows = [];
    private readonly DispatcherTimer _timer = new() { Interval = TimeSpan.FromSeconds(10) };

    public HostsPage()
    {
        InitializeComponent();
        _timer.Tick += async (_, _) => await RefreshAllAsync();
        Loaded += async (_, _) =>
        {
            Rebuild();
            _timer.Start();
            ShowIdentityProblem();
            await RefreshAllAsync();
        };
        Unloaded += (_, _) => _timer.Stop();
    }

    private void ShowIdentityProblem()
    {
        switch (HostService.Instance.IdentityProblem)
        {
            case IdentityProblem.Unavailable: ShowNotice(InfoBarSeverity.Error, Loc.Get("IdentityUnavailable")); break;
            case IdentityProblem.Replaced: ShowNotice(InfoBarSeverity.Warning, Loc.Get("IdentityReplaced")); break;
        }
    }

    private void Rebuild()
    {
        _rows.Clear();
        _rows.AddRange(HostService.Instance.Hosts.Select(h => new HostRow(h)));
        HostList.ItemsSource = _rows.ToList();
        EmptyCard.Visibility = _rows.Count == 0 ? Visibility.Visible : Visibility.Collapsed;
    }

    private Task RefreshAllAsync() => Task.WhenAll(_rows.Select(r => r.RefreshAsync()));

    private void ShowNotice(InfoBarSeverity severity, string message)
    {
        Notice.Severity = severity;
        Notice.Message = message;
        Notice.IsOpen = true;
    }

    private async void Refresh_Click(object sender, RoutedEventArgs e)
    {
        RefreshButton.IsEnabled = false;
        await RefreshAllAsync();
        RefreshButton.IsEnabled = true;
    }

    private async void Import_Click(object sender, RoutedEventArgs e)
    {
        int changed = HostService.Instance.ImportFromMoonlight();
        ShowNotice(changed > 0 ? InfoBarSeverity.Success : InfoBarSeverity.Informational,
                   changed > 0 ? Loc.GetFormat("ImportDone", changed) : Loc.Get("ImportNothing"));
        Rebuild();
        await RefreshAllAsync();
    }

    private async void Add_Click(object sender, RoutedEventArgs e)
    {
        var box = new TextBox { PlaceholderText = "192.168.1.20", AcceptsReturn = false };
        var panel = new StackPanel { Spacing = 12 };
        panel.Children.Add(new TextBlock { Text = Loc.Get("AddBody"), TextWrapping = TextWrapping.Wrap });
        panel.Children.Add(box);
        var dialog = new ContentDialog
        {
            XamlRoot = XamlRoot,
            Title = Loc.Get("AddTitle"),
            Content = panel,
            PrimaryButtonText = Loc.Get("AddConfirm"),
            CloseButtonText = Loc.Get("Cancel"),
            DefaultButton = ContentDialogButton.Primary,
        };
        if (await Dialogs.ShowAsync(dialog) != ContentDialogResult.Primary || string.IsNullOrWhiteSpace(box.Text)) return;

        try
        {
            SavedHost host = await HostService.Instance.AddAsync(box.Text);
            Rebuild();
            await RefreshAllAsync();
            HostRow? row = _rows.FirstOrDefault(r => r.Host == host);
            if (row is { NeedsPairing: true }) await PairAsync(row);
        }
        catch (Exception ex)
        {
            ShowNotice(InfoBarSeverity.Error, Loc.GetFormat("AddFailed", box.Text.Trim(), ex.Message));
        }
    }

    private async void Open_Click(object sender, RoutedEventArgs e)
    {
        if (sender is not Button { Tag: HostRow row }) return;
        if (row.NeedsPairing) await PairAsync(row);
        else MainPage.Current?.OpenHost(row.Host);
    }

    /// <summary>Shows the PIN and waits while the user types it on the other computer.</summary>
    private async Task PairAsync(HostRow row)
    {
        string pin = HostService.Instance.NewPin();
        using var cancel = new CancellationTokenSource();

        var panel = new StackPanel { Spacing = 14 };
        panel.Children.Add(new TextBlock { Text = Loc.GetFormat("PairBody", row.Name), TextWrapping = TextWrapping.Wrap });
        panel.Children.Add(new TextBlock
        {
            Text = pin,
            FontSize = 56,
            FontWeight = Microsoft.UI.Text.FontWeights.SemiBold,
            CharacterSpacing = 300,
            HorizontalAlignment = HorizontalAlignment.Center,
            Foreground = Ui.Brush("AccentTextFillColorPrimaryBrush"),
        });
        panel.Children.Add(new TextBlock
        {
            Text = Loc.GetFormat("PairWhere", $"https://{row.Host.Address}:{row.Host.HttpPort + 1}/pin"),
            TextWrapping = TextWrapping.Wrap,
            IsTextSelectionEnabled = true,
            Style = (Style)Application.Current.Resources["SecondaryCaptionStyle"],
        });
        var waiting = new StackPanel { Orientation = Orientation.Horizontal, Spacing = 10, HorizontalAlignment = HorizontalAlignment.Center };
        waiting.Children.Add(new ProgressRing { IsActive = true, Width = 18, Height = 18 });
        waiting.Children.Add(new TextBlock { Text = Loc.Get("PairWaiting"), VerticalAlignment = VerticalAlignment.Center });
        panel.Children.Add(waiting);

        var dialog = new ContentDialog
        {
            XamlRoot = XamlRoot,
            Title = Loc.GetFormat("PairTitle", row.Name),
            Content = panel,
            CloseButtonText = Loc.Get("Cancel"),
        };

        Task<PairResult> pairing = HostService.Instance.PairAsync(row.Host, pin, cancel.Token);
        _ = pairing.ContinueWith(_ => UiThread.Post(dialog.Hide), TaskScheduler.Default);
        await Dialogs.ShowAsync(dialog);
        if (!pairing.IsCompleted) cancel.Cancel();

        PairResult result;
        try { result = await pairing; }
        catch (Exception ex) { result = new PairResult(PairOutcome.Failed, Detail: ex.Message); }

        switch (result.Outcome)
        {
            case PairOutcome.Paired:
                ShowNotice(InfoBarSeverity.Success, Loc.GetFormat("PairDone", row.Name));
                break;
            case PairOutcome.WrongPin:
                ShowNotice(InfoBarSeverity.Error, Loc.Get("PairWrongPin"));
                break;
            case PairOutcome.Busy:
                ShowNotice(InfoBarSeverity.Warning, Loc.Get("PairBusy"));
                break;
            case PairOutcome.Failed:
                ShowNotice(InfoBarSeverity.Error, Loc.GetFormat("PairFailed", result.Detail));
                break;
        }
        await row.RefreshAsync();
    }

    private async void Remove_Click(object sender, RoutedEventArgs e)
    {
        if (sender is not Button { Tag: HostRow row }) return;
        var dialog = new ContentDialog
        {
            XamlRoot = XamlRoot,
            Title = Loc.GetFormat("RemoveAskTitle", row.Name),
            Content = Loc.Get("RemoveAskBody"),
            PrimaryButtonText = Loc.Get("HostRemove"),
            CloseButtonText = Loc.Get("Cancel"),
            DefaultButton = ContentDialogButton.Close,
        };
        if (await Dialogs.ShowAsync(dialog) != ContentDialogResult.Primary) return;
        HostService.Instance.Remove(row.Host);
        Rebuild();
        await RefreshAllAsync();
    }
}
