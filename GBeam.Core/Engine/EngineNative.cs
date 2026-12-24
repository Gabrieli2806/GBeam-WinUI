using System.Runtime.InteropServices;

namespace GBeam.Core.Engine;

/// <summary>P/Invoke surface of gbeam_engine.dll. Keep in step with GBeam.Engine/engine.h.</summary>
internal static unsafe class EngineNative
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
        public nint Title;
        public nint TracePath;
        public nint Texts;
        public nint Resume;
        public int ServerCodecModeSupport;
        public int Width;
        public int Height;
        public int Fps;
        public int BitrateKbps;
        public int VideoFormats;
        public int RiKeyId;
        public int Vsr;
        public int PresentMode;
        public int Fullscreen;
        public int DurationSec;
        public int DumpAfterSec;
        public int Audio;
        public int ShowOverlay;
        public int MonitorX;
        public int MonitorY;
        public fixed byte RiKey[16];
    }

    [StructLayout(LayoutKind.Sequential)]
    public struct Session
    {
        public fixed byte RtspSessionUrl[256];
        public fixed byte RiKey[16];
        public int RiKeyId;
    }

    [UnmanagedFunctionPointer(CallingConvention.Cdecl)]
    public delegate int ResumeCallback(Session* session);

    [DllImport("gbeam_engine", CallingConvention = CallingConvention.Cdecl)]
    public static extern int gb_run(StartParams* parameters);

    [DllImport("gbeam_engine", CallingConvention = CallingConvention.Cdecl)]
    public static extern void gb_prepare();

    [DllImport("gbeam_engine", CallingConvention = CallingConvention.Cdecl)]
    public static extern int gb_decoder_support();

    [DllImport("gbeam_engine", CallingConvention = CallingConvention.Cdecl)]
    public static extern void gb_stop(int endedBy);

    [DllImport("gbeam_engine", CallingConvention = CallingConvention.Cdecl)]
    public static extern int gb_get_stats(out LiveStats stats);

    [DllImport("gbeam_engine", CallingConvention = CallingConvention.Cdecl)]
    private static extern nint gb_launch_query();

    public static string LaunchQuery() => Marshal.PtrToStringUTF8(gb_launch_query()) ?? "";

    // moonlight-common-c VIDEO_FORMAT_* values.
    public const int FormatH264 = 0x0001;
    public const int FormatHevc = 0x0100;
    public const int FormatAv1 = 0x1000;

    // moonlight-common-c SCM_* values (what the host can encode).
    public const int HostHevc = 0x00000100;
    public const int HostAv1 = 0x00010000;
}

/// <summary>A one-second snapshot of the running stream. Mirrors GbLiveStats.</summary>
[StructLayout(LayoutKind.Sequential)]
public struct LiveStats
{
    public int State;
    public int Width;
    public int Height;
    public int Fps;
    public int Codec;
    public int ConnectionPoor;
    public int FramesLostNetwork;
    public int FramesSkipped;
    public float IncomingFps;
    public float RenderedFps;
    public float HostMs;
    public float NetworkMs;
    public float DecodeMs;
    public float RenderMs;
    public float ClientTotalMs;
    public float RttMs;
    public float ArrivalJitterMs;
    public float BitrateMbps;

    public readonly string CodecName => Codec switch { 1 => "HEVC", 2 => "AV1", _ => "H.264" };
}
