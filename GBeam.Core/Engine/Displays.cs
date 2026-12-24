using System.Runtime.InteropServices;

namespace GBeam.Core.Engine;

public readonly record struct DisplayMode(int Width, int Height, int RefreshHz);

/// <summary>Size and refresh rate of the monitors, in real pixels.</summary>
public static class Displays
{
    /// <summary>The mode of the monitor that holds a point (the nearest one, if it is outside them all).</summary>
    public static DisplayMode ModeAt((int X, int Y) point) => ModeAt(point, DeviceAt, ModeOf);

    internal static DisplayMode ModeAt(
        (int X, int Y) point, Func<(int X, int Y), string?> deviceAt, Func<string?, DisplayMode?> modeOf) =>
        modeOf(deviceAt(point)) ?? modeOf(null) ?? new DisplayMode(1920, 1080, 60);

    private static string? DeviceAt((int X, int Y) point)
    {
        const uint nearest = 2;
        var info = new MonitorInfo { cbSize = Marshal.SizeOf<MonitorInfo>() };
        nint monitor = MonitorFromPoint(new Point { X = point.X, Y = point.Y }, nearest);
        return GetMonitorInfoW(monitor, ref info) ? info.szDevice : null;
    }

    /// <summary>A null device is the primary monitor.</summary>
    private static DisplayMode? ModeOf(string? device)
    {
        var mode = new DevMode { dmSize = (short)Marshal.SizeOf<DevMode>() };
        if (!EnumDisplaySettingsW(device, -1, ref mode) || mode.dmPelsWidth <= 0) return null;
        return new DisplayMode(mode.dmPelsWidth, mode.dmPelsHeight, mode.dmDisplayFrequency > 1 ? mode.dmDisplayFrequency : 60);
    }

    [StructLayout(LayoutKind.Sequential)]
    private struct Point
    {
        public int X, Y;
    }

    [StructLayout(LayoutKind.Sequential, CharSet = CharSet.Unicode)]
    private struct MonitorInfo
    {
        public int cbSize;
        public int left, top, right, bottom;
        public int workLeft, workTop, workRight, workBottom;
        public int dwFlags;
        [MarshalAs(UnmanagedType.ByValTStr, SizeConst = 32)] public string szDevice;
    }

    [StructLayout(LayoutKind.Sequential, CharSet = CharSet.Unicode)]
    private struct DevMode
    {
        [MarshalAs(UnmanagedType.ByValTStr, SizeConst = 32)] public string dmDeviceName;
        public short dmSpecVersion, dmDriverVersion, dmSize, dmDriverExtra;
        public int dmFields, dmPositionX, dmPositionY, dmDisplayOrientation, dmDisplayFixedOutput;
        public short dmColor, dmDuplex, dmYResolution, dmTTOption, dmCollate;
        [MarshalAs(UnmanagedType.ByValTStr, SizeConst = 32)] public string dmFormName;
        public short dmLogPixels;
        public int dmBitsPerPel, dmPelsWidth, dmPelsHeight, dmDisplayFlags, dmDisplayFrequency;
        public int dmICMMethod, dmICMIntent, dmMediaType, dmDitherType, dmReserved1, dmReserved2, dmPanningWidth, dmPanningHeight;
    }

    [DllImport("user32.dll", CharSet = CharSet.Unicode)]
    private static extern bool EnumDisplaySettingsW(string? deviceName, int modeNum, ref DevMode devMode);

    [DllImport("user32.dll")]
    private static extern nint MonitorFromPoint(Point point, uint flags);

    [DllImport("user32.dll", CharSet = CharSet.Unicode)]
    private static extern bool GetMonitorInfoW(nint monitor, ref MonitorInfo info);
}
