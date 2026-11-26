using Microsoft.UI.Composition.SystemBackdrops;

namespace GBeam.Windows.Services;

/// <summary>Theme and backdrop, the same options as the other apps.</summary>
public sealed class ThemeService
{
    public static ThemeService Instance { get; } = new();

    private Window? _window;

    public void Initialize(Window window)
    {
        _window = window;
        var settings = SettingsService.Instance.Settings;
        ApplyTheme(settings.ThemeMode);
        ApplyBackdrop(settings.BackdropType);
    }

    public void ApplyTheme(string theme)
    {
        if (_window?.Content is FrameworkElement root)
        {
            root.RequestedTheme = theme switch
            {
                "Light" => ElementTheme.Light,
                "Dark" => ElementTheme.Dark,
                _ => ElementTheme.Default,
            };
        }
    }

    public void ApplyBackdrop(string backdrop)
    {
        if (_window is null) return;
        _window.SystemBackdrop = backdrop switch
        {
            "Mica" => new MicaBackdrop { Kind = MicaKind.Base },
            "MicaAlt" => new MicaBackdrop { Kind = MicaKind.BaseAlt },
            "Acrylic" => new DesktopAcrylicBackdrop(),
            _ => null,
        };
    }
}
