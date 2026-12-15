using G2806.Common.Storage;

namespace GBeam.Windows.Services;

/// <summary>
/// The settings in %LOCALAPPDATA%\GBeam\settings.json, kept by the library's <see cref="JsonSettingsStore{T}"/>
/// (atomic writes, a bad file is kept as .corrupt, an unreadable one as .unread). Created on first use, which
/// must come after <c>AppInfo.Initialize</c> and the single-instance claim. The file keeps the default options
/// (indented, PascalCase) it has always had.
/// </summary>
public sealed class SettingsService
{
    public static SettingsService Instance { get; } = new();

    private readonly JsonSettingsStore<AppSettings> _store;

    private SettingsService()
    {
        _store = new JsonSettingsStore<AppSettings>(Path.Combine(AppInfo.DataFolder, "settings.json"));
    }

    public AppSettings Settings => _store.Value;

    public void Save() => _store.Save();

    /// <summary>Writes a change a failed save left pending; called when the app exits.</summary>
    public void Flush() => _store.Flush();
}
