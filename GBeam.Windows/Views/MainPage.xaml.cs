namespace GBeam.Windows.Views;

public sealed partial class MainPage : Page
{
    public UIElement TitleBarElement => titleBar;

    public static MainPage? Current { get; private set; }

    public MainPage()
    {
        InitializeComponent();
        Current = this;
        Loaded += (_, _) =>
        {
            if (NavView.SelectedItem is null) SelectNavTag("hosts");
            ApplyAdaptivePaneState();
        };
    }

    public void SelectNavTag(string tag)
    {
        foreach (var item in NavView.MenuItems.OfType<NavigationViewItem>())
        {
            if ((string?)item.Tag == tag)
            {
                NavView.SelectedItem = item;
                return;
            }
        }
    }

    /// <summary>Opens a computer's apps; the Computers item stays selected, as it is one level down.</summary>
    public void OpenHost(SavedHost host) => ContentFrame.Navigate(typeof(AppsPage), host);

    public void ShowHosts() => ContentFrame.Navigate(typeof(HostsPage));

    private void NavView_SelectionChanged(NavigationView sender, NavigationViewSelectionChangedEventArgs args)
    {
        var page = args.IsSettingsSelected
            ? typeof(SettingsPage)
            : (args.SelectedItem as NavigationViewItem)?.Tag switch
            {
                "stream" => typeof(StreamPage),
                _ => typeof(HostsPage),
            };
        if (ContentFrame.CurrentSourcePageType != page) ContentFrame.Navigate(page);
        if (NavView.DisplayMode == NavigationViewDisplayMode.Minimal)
            NavView.IsPaneOpen = false;
    }

    private void NavView_DisplayModeChanged(NavigationView sender, NavigationViewDisplayModeChangedEventArgs args) =>
        ApplyAdaptivePaneState();

    private void TitleBar_PaneToggleRequested(TitleBar sender, object args) => NavView.IsPaneOpen = !NavView.IsPaneOpen;

    private void ApplyAdaptivePaneState() =>
        NavView.IsPaneOpen = NavView.DisplayMode != NavigationViewDisplayMode.Minimal;
}
