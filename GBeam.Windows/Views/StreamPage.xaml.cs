namespace GBeam.Windows.Views;

public sealed partial class StreamPage : Page
{
    private bool _loading = true;

    public StreamPage()
    {
        InitializeComponent();
        StreamOptions o = Options;
        Select(ResolutionCombo, $"{o.Width}x{o.Height}");
        Select(FpsCombo, o.Fps.ToString());
        Select(CodecCombo, o.Codec);
        Select(PresentCombo, o.PresentMode);
        BitrateSlider.Value = o.BitrateKbps / 1000.0;
        BitrateText.Text = $"{o.BitrateKbps / 1000} Mbps";
        VsrSwitch.IsOn = o.SuperResolution;
        StatsSwitch.IsOn = o.ShowStats;
        AudioSwitch.IsOn = o.Audio;
        FullscreenSwitch.IsOn = o.Fullscreen;
        RecordingSwitch.IsOn = o.SaveRecording;

        var (width, height, hz) = StreamRunner.GetDisplayMode();
        DisplayText.Text = Loc.GetFormat("StreamSubtitle", width, height, hz);
        _loading = false;
    }

    private static StreamOptions Options => SettingsService.Instance.Settings.Stream;

    private static void Select(ComboBox combo, string tag) =>
        combo.SelectedItem = combo.Items.OfType<ComboBoxItem>().FirstOrDefault(i => string.Equals((string)i.Tag, tag, StringComparison.OrdinalIgnoreCase))
            ?? combo.Items[0];

    private static string TagOf(ComboBox combo) => (combo.SelectedItem as ComboBoxItem)?.Tag as string ?? "";

    private void Combo_Changed(object sender, SelectionChangedEventArgs e) => Store();

    private void Toggle_Changed(object sender, RoutedEventArgs e) => Store();

    private void Bitrate_Changed(object sender, Microsoft.UI.Xaml.Controls.Primitives.RangeBaseValueChangedEventArgs e)
    {
        if (BitrateText is not null) BitrateText.Text = $"{e.NewValue:0} Mbps";
        Store();
    }

    private void OpenRecordings_Click(object sender, RoutedEventArgs e)
    {
        string folder = Path.Combine(HostService.Instance.DataFolder, "sessions");
        Directory.CreateDirectory(folder);
        System.Diagnostics.Process.Start(new System.Diagnostics.ProcessStartInfo("explorer.exe", $"\"{folder}\"") { UseShellExecute = true });
    }

    private void Store()
    {
        if (_loading) return;
        StreamOptions o = Options;
        string[] size = TagOf(ResolutionCombo).Split('x');
        if (size.Length == 2 && int.TryParse(size[0], out int width) && int.TryParse(size[1], out int height))
        {
            o.Width = width;
            o.Height = height;
        }
        if (int.TryParse(TagOf(FpsCombo), out int fps)) o.Fps = fps;
        o.Codec = TagOf(CodecCombo);
        o.PresentMode = TagOf(PresentCombo);
        o.BitrateKbps = (int)BitrateSlider.Value * 1000;
        o.SuperResolution = VsrSwitch.IsOn;
        o.ShowStats = StatsSwitch.IsOn;
        o.Audio = AudioSwitch.IsOn;
        o.Fullscreen = FullscreenSwitch.IsOn;
        o.SaveRecording = RecordingSwitch.IsOn;
        SettingsService.Instance.Save();
    }
}
