using System.Runtime.InteropServices;
using System.Text;
using GBeam.Core.Hosts;

namespace GBeam.Core.Engine;

/// <summary>Why a stream ended, besides the protocol's own codes. The negative ones below -199 mirror engine.h.</summary>
public static class StreamResult
{
    /// <summary>The host accepted the session but sent no video (moonlight-common-c).</summary>
    public const int NoVideoTraffic = -100;

    /// <summary>Stopped by the user before the connection was ready.</summary>
    public const int Cancelled = -200;

    /// <summary>This PC's graphics device was removed or reset.</summary>
    public const int GpuLost = -201;

    /// <summary>This PC cannot decode the video format on its GPU.</summary>
    public const int NoDecoder = -202;

    /// <summary>After a cut, the app was no longer open on the host.</summary>
    public const int AppGone = -203;
}

/// <summary>Who asks for the end of a stream; the numbers are GB_END_* of engine.h.</summary>
public enum StopReason
{
    Button = 1,
    AppClosing = 2,
}

/// <summary>Everything the engine needs for one stream.</summary>
internal sealed record EngineRequest(
    string Address, string AppVersion, string? GfeVersion, string? SessionUrl, string LogPath, string StatsPath, string? TracePath,
    string Title, int CodecModeSupport, int Width, int Height, int Fps, int Formats, byte[] RiKey, int RiKeyId,
    StreamOptions Options, (int X, int Y) MonitorPoint, IReadOnlyList<string> Texts, IResumer? Resumer);

/// <summary>The streaming engine as the rest of the app sees it; the tests put a fake one in its place.</summary>
internal interface IStreamEngine
{
    /// <summary>Forgets an earlier <see cref="Stop"/>. From here on a stop counts, even before <see cref="Run"/>.</summary>
    void Prepare();

    /// <summary>Blocks until the stream ends.</summary>
    int Run(EngineRequest request);

    void Stop(StopReason reason);

    bool TryGetStats(out LiveStats stats);

    /// <summary>The Format* values this PC decodes on its GPU; -1 when it cannot tell.</summary>
    int DecoderSupport();

    string LaunchQuery();
}

/// <summary>gbeam_engine.dll.</summary>
internal sealed class NativeStreamEngine : IStreamEngine
{
    public void Prepare() => EngineNative.gb_prepare();

    public void Stop(StopReason reason) => EngineNative.gb_stop((int)reason);

    public bool TryGetStats(out LiveStats stats) => EngineNative.gb_get_stats(out stats) == 1;

    public int DecoderSupport() => EngineNative.gb_decoder_support();

    public string LaunchQuery() => EngineNative.LaunchQuery();

    public unsafe int Run(EngineRequest request)
    {
        StreamOptions options = request.Options;
        nint[] texts = [.. request.Texts.Select(Marshal.StringToCoTaskMemUni)];
        fixed (nint* textList = texts)
        {
            // Held until gb_run() returns: the engine calls it from its own threads.
            EngineNative.ResumeCallback? resume = request.Resumer is { } resumer ? session => Resume(resumer, session) : null;
            try
            {
                return Run(request, options, textList, resume is null ? 0 : Marshal.GetFunctionPointerForDelegate(resume));
            }
            finally
            {
                GC.KeepAlive(resume);
                foreach (nint text in texts) Marshal.FreeCoTaskMem(text);
            }
        }
    }

    /// <summary>GbResume of engine.h. Nothing may be thrown into the engine.</summary>
    internal static unsafe int Resume(IResumer resumer, EngineNative.Session* session)
    {
        const int notNow = 1;
        try
        {
            if (session is null)
            {
                resumer.GiveUp();
                return 0;
            }
            ResumeAnswer answer = resumer.Resume();
            if (answer.Outcome == ResumeOutcome.AppGone) return StreamResult.AppGone;
            if (answer.Outcome != ResumeOutcome.Ready || answer.RiKey is not { Length: 16 } key) return notNow;

            byte[] url = Encoding.UTF8.GetBytes(answer.SessionUrl ?? "");
            if (url.Length > 255) return notNow;
            url.CopyTo(new Span<byte>(session->RtspSessionUrl, 256));
            session->RtspSessionUrl[url.Length] = 0;
            key.CopyTo(new Span<byte>(session->RiKey, 16));
            session->RiKeyId = answer.RiKeyId;
            return 0;
        }
        catch (Exception)
        {
            return notNow;
        }
    }

    private static unsafe int Run(EngineRequest request, StreamOptions options, nint* texts, nint resume)
    {
        var parameters = new EngineNative.StartParams
        {
            Address = Marshal.StringToCoTaskMemUTF8(request.Address),
            AppVersion = Marshal.StringToCoTaskMemUTF8(request.AppVersion),
            GfeVersion = request.GfeVersion is null ? 0 : Marshal.StringToCoTaskMemUTF8(request.GfeVersion),
            RtspSessionUrl = request.SessionUrl is null ? 0 : Marshal.StringToCoTaskMemUTF8(request.SessionUrl),
            LogPath = Marshal.StringToCoTaskMemUni(request.LogPath),
            StatsPath = Marshal.StringToCoTaskMemUni(request.StatsPath),
            DumpPrefix = options.MeasureDumpPrefix is null ? 0 : Marshal.StringToCoTaskMemUni(options.MeasureDumpPrefix),
            Title = Marshal.StringToCoTaskMemUni(request.Title),
            TracePath = request.TracePath is null ? 0 : Marshal.StringToCoTaskMemUni(request.TracePath),
            Texts = (nint)texts,
            Resume = resume,
            ServerCodecModeSupport = request.CodecModeSupport,
            Width = request.Width,
            Height = request.Height,
            Fps = request.Fps,
            BitrateKbps = options.BitrateKbps,
            VideoFormats = request.Formats,
            RiKeyId = request.RiKeyId,
            Vsr = options.SuperResolution ? 1 : 0,
            PresentMode = options.PresentMode == "vsync" ? 1 : 0,
            Fullscreen = options.Fullscreen ? 1 : 0,
            DurationSec = options.MeasureSeconds,
            DumpAfterSec = Math.Max(2, options.MeasureSeconds / 2),
            Audio = options.Audio ? 1 : 0,
            ShowOverlay = options.ShowStats ? 1 : 0,
            MonitorX = request.MonitorPoint.X,
            MonitorY = request.MonitorPoint.Y,
        };
        for (int i = 0; i < 16; i++) parameters.RiKey[i] = request.RiKey[i];

        try
        {
            return EngineNative.gb_run(&parameters);
        }
        finally
        {
            Marshal.FreeCoTaskMem(parameters.Address);
            Marshal.FreeCoTaskMem(parameters.AppVersion);
            Marshal.FreeCoTaskMem(parameters.GfeVersion);
            Marshal.FreeCoTaskMem(parameters.RtspSessionUrl);
            Marshal.FreeCoTaskMem(parameters.LogPath);
            Marshal.FreeCoTaskMem(parameters.StatsPath);
            Marshal.FreeCoTaskMem(parameters.Title);
            Marshal.FreeCoTaskMem(parameters.DumpPrefix);
            Marshal.FreeCoTaskMem(parameters.TracePath);
        }
    }
}
