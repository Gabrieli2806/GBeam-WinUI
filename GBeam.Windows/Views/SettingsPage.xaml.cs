using Windows.ApplicationModel;

namespace GBeam.Windows.Views;

public sealed partial class SettingsPage : Page
{
    private bool _loading = true;

    public SettingsPage()
    {
        InitializeComponent();
        var s = SettingsService.Instance.Settings;
        Select(ThemeCombo, s.ThemeMode);
        Select(BackdropCombo, s.BackdropType);

        try
        {
            var v = Package.Current.Id.Version;
            VersionText.Text = Loc.GetFormat("VersionFormat", $"{v.Major}.{v.Minor}.{v.Build}.{v.Revision}");
        }
        catch
        {
        }
        _loading = false;
    }

    private static void Select(ComboBox combo, string tag) =>
        combo.SelectedItem = combo.Items.OfType<ComboBoxItem>().FirstOrDefault(i => string.Equals((string)i.Tag, tag, StringComparison.OrdinalIgnoreCase))
            ?? combo.Items[0];

    private static AppSettings S => SettingsService.Instance.Settings;

    private void Theme_SelectionChanged(object sender, SelectionChangedEventArgs e)
    {
        if (_loading || ThemeCombo.SelectedItem is not ComboBoxItem { Tag: string tag }) return;
        S.ThemeMode = tag;
        SettingsService.Instance.Save();
        ThemeService.Instance.ApplyTheme(tag);
    }

    private void Backdrop_SelectionChanged(object sender, SelectionChangedEventArgs e)
    {
        if (_loading || BackdropCombo.SelectedItem is not ComboBoxItem { Tag: string tag }) return;
        S.BackdropType = tag;
        SettingsService.Instance.Save();
        ThemeService.Instance.ApplyBackdrop(tag);
    }
}
