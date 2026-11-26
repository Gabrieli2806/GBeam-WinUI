using Microsoft.Windows.ApplicationModel.Resources;

namespace GBeam.Windows.Helpers;

public static class Loc
{
    private static ResourceLoader? _loader;

    private static ResourceLoader Loader
        => _loader ??= new ResourceLoader();

    public static string Get(string key)
    {
        try
        {
            var value = Loader.GetString(key);
            return string.IsNullOrWhiteSpace(value) ? key : value;
        }
        catch
        {
            return key;
        }
    }

    public static string GetFormat(string key, params object[] args)
    {
        var format = Get(key);

        try
        {
            return string.Format(format, args);
        }
        catch
        {
            return format;
        }
    }
}
