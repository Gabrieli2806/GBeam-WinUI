namespace GBeam.Windows.Views;

public sealed partial class SettingsPage : Page
{
    public SettingsPage()
    {
        InitializeComponent();

        Appearance.Changed += (theme, backdrop) =>
        {
            var s = SettingsService.Instance.Settings;
            s.ThemeMode = theme.ToString();
            s.BackdropType = backdrop.ToString();
            SettingsService.Instance.Save();
        };

        // The note is a licence statement (GPLv3, Moonlight): it stays visible.
        About.Options = new AboutOptions
        {
            AppName = "GBeam",
            Tagline = Loc.Get("AboutTagline.Text"),
            Note = Loc.Get("AboutNote.Text"),
        };
    }
}
