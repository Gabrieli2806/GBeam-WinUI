namespace GBeam.Windows.Models;

public sealed class AppSettings
{
    public string ThemeMode { get; set; } = "System";

    public string BackdropType { get; set; } = "Mica";

    /// <summary>The computers this PC can stream from.</summary>
    public List<SavedHost> Hosts { get; set; } = [];

    /// <summary>Picture, latency and sound choices for every stream.</summary>
    public StreamOptions Stream { get; set; } = new();
}
