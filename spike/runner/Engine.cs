using System.Runtime.InteropServices;

namespace GBeam.Spike;

/// <summary>P/Invoke surface of gbeam_engine.dll. Keep in step with engine/engine.h.</summary>
internal static unsafe class Engine
{
    [StructLayout(LayoutKind.Sequential)]
    public struct StartParams
    {
        public nint Address;
        public nint AppVersion;
        public nint GfeVersion;
        public nint RtspSessionUrl;
        public nint LogPath;
        public nint StatsPath;
        public nint DumpPrefix;
        public int ServerCodecModeSupport;
        public int Width;
        public int Height;
        public int Fps;
        public int BitrateKbps;
        public int VideoFormats;
        public int RiKeyId;
        public int Vsr;
        public int Vsync;
        public int Fullscreen;
        public int DurationSec;
        public int DumpAfterSec;
        public fixed byte RiKey[16];
    }

    [DllImport("gbeam_engine", CallingConvention = CallingConvention.Cdecl)]
    public static extern int gb_run(StartParams* parameters);

    [DllImport("gbeam_engine", CallingConvention = CallingConvention.Cdecl)]
    private static extern nint gb_launch_query();

    public static string LaunchQuery() => Marshal.PtrToStringUTF8(gb_launch_query()) ?? "";

    // moonlight-common-c VIDEO_FORMAT_* values.
    public const int FormatH264 = 0x0001;
    public const int FormatHevc = 0x0100;
    public const int FormatAv1 = 0x1000;
}
