namespace GBeam.Windows.Services;

/// <summary>
/// Settings in %LOCALAPPDATA%\GBeam\settings.json, written atomically.
/// A file that fails to load is kept as .corrupt rather than overwritten.
/// </summary>
public sealed class SettingsService
{
    public static SettingsService Instance { get; } = new();

    private static readonly JsonSerializerOptions JsonOptions = new() { WriteIndented = true };
    private readonly object _gate = new();
    private readonly string _path;

    private SettingsService()
    {
        var folder = Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.LocalApplicationData), "GBeam");
        Directory.CreateDirectory(folder);
        _path = Path.Combine(folder, "settings.json");
        Settings = Load();
    }

    public AppSettings Settings { get; }

    private AppSettings Load()
    {
        if (!File.Exists(_path))
            return new AppSettings();
        try
        {
            return JsonSerializer.Deserialize<AppSettings>(File.ReadAllText(_path), JsonOptions) ?? new AppSettings();
        }
        catch (Exception ex)
        {
            System.Diagnostics.Debug.WriteLine($"[Settings] Unreadable, moved aside: {ex.Message}");
            try { File.Move(_path, _path + ".corrupt", overwrite: true); } catch { }
            return new AppSettings();
        }
    }

    public void Save()
    {
        lock (_gate)
        {
            try
            {
                var temp = _path + ".tmp";
                File.WriteAllText(temp, JsonSerializer.Serialize(Settings, JsonOptions));
                File.Move(temp, _path, overwrite: true);
            }
            catch (Exception ex)
            {
                System.Diagnostics.Debug.WriteLine($"[Settings] Save failed: {ex.Message}");
            }
        }
    }
}
