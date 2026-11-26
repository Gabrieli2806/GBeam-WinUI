using System.Runtime.InteropServices;
using System.Security.Cryptography;
using System.Text.Json;
using GBeam.Core.Hosts;

namespace GBeam.Core.Engine;

/// <summary>How a finished stream went, read from the engine's end-of-stream statistics.</summary>
public sealed class SessionReport
{
    /// <summary>0 = ended normally; anything else is the engine's or the protocol's error code.</summary>
    public int Result { get; init; }

    public string AppTitle { get; init; } = "";
    public string Codec { get; init; } = "";
    public int Width { get; init; }
    public int Height { get; init; }
    public int TargetFps { get; init; }
    public double Seconds { get; init; }
    public double RenderedFps { get; init; }
    public int FramesLostNetwork { get; init; }
    public int FramesSkipped { get; init; }
    public int FailedStage { get; init; }
    public double HostMs { get; init; }
    public double DecodeMs { get; init; }
    public double ClientMs { get; init; }
    public double ClientP99Ms { get; init; }

    /// <summary>Time between consecutive frames arriving: the median and the worst 1 %.</summary>
    public double ArrivalP50Ms { get; init; }
    public double ArrivalP99Ms { get; init; }
    public string LogPath { get; init; } = "";

    /// <summary>Where this session was saved (log, summary and one line per frame), if recording was on.</summary>
    public string? RecordingFolder { get; init; }
}

/// <summary>Starts an app on a host and runs the native engine until the stream ends.</summary>
public static class StreamRunner
{
    public static bool IsRunning { get; private set; }

    /// <summary>Asks the running stream to end (the same as its quit shortcut).</summary>
    public static void Stop()
    {
        if (IsRunning) EngineNative.gb_stop();
    }

    public static bool TryGetStats(out LiveStats stats)
    {
        stats = default;
        return IsRunning && EngineNative.gb_get_stats(out stats) == 1 && stats.State == 2;
    }

    /// <param name="monitorPoint">Any point of the monitor the stream should cover.</param>
    public static async Task<SessionReport> RunAsync(
        HostClient client, SavedHost host, ServerInfo info, HostApp app, StreamOptions options,
        (int X, int Y) monitorPoint, string dataFolder)
    {
        if (IsRunning) throw new InvalidOperationException("A stream is already running.");
        IsRunning = true;
        try
        {
            var (displayWidth, displayHeight, displayHz) = GetDisplayMode();
            int width = options.Width > 0 ? options.Width : displayWidth;
            int height = options.Height > 0 ? options.Height : displayHeight;
            int fps = options.Fps > 0 ? options.Fps : displayHz;

            bool hostHevc = (info.CodecModeSupport & EngineNative.HostHevc) != 0;
            bool hostAv1 = (info.CodecModeSupport & EngineNative.HostAv1) != 0;
            int formats = options.Codec switch
            {
                "h264" => EngineNative.FormatH264,
                "hevc" when hostHevc => EngineNative.FormatHevc,
                "av1" when hostAv1 => EngineNative.FormatAv1,
                // Auto: HEVC where the host has it (same quality at a lower bitrate), else H.264.
                _ => hostHevc ? EngineNative.FormatHevc : EngineNative.FormatH264,
            };

            byte[] riKey = RandomNumberGenerator.GetBytes(16);
            int riKeyId = RandomNumberGenerator.GetInt32(int.MaxValue);
            bool resume = info.CurrentGame == app.Id;
            string? sessionUrl = await client.StartAsync(resume, app.Id, width, height, fps, riKey, riKeyId);

            // A saved session gets a folder of its own, with a line per frame; otherwise only the
            // last stream's log and summary are kept.
            string folder = dataFolder;
            string? tracePath = null;
            if (options.SaveRecording)
            {
                string safeTitle = string.Concat(app.Title.Select(c => char.IsLetterOrDigit(c) ? c : '-'));
                folder = Path.Combine(dataFolder, "sessions", $"{DateTime.Now:yyyyMMdd-HHmmss}-{safeTitle}");
                tracePath = Path.Combine(folder, "frames.csv");
            }
            Directory.CreateDirectory(folder);
            string logPath = Path.Combine(folder, options.SaveRecording ? "stream.log" : "last-stream.log");
            string statsPath = Path.Combine(folder, options.SaveRecording ? "summary.json" : "last-stream.json");
            try { File.Delete(statsPath); } catch (IOException) { }

            // The engine owns a window and its message loop, so it gets a thread of its own.
            var done = new TaskCompletionSource<int>();
            var thread = new Thread(() =>
            {
                try
                {
                    done.SetResult(RunEngine(host.Address, info, sessionUrl, logPath, statsPath, tracePath, $"GBeam - {app.Title}",
                        width, height, fps, formats, riKey, riKeyId, options, monitorPoint));
                }
                catch (Exception ex)
                {
                    done.SetException(ex);
                }
            })
            { IsBackground = true, Name = "GBeam stream" };
            thread.Start();
            int result = await done.Task;

            return ReadReport(result, app.Title, statsPath, logPath, options.SaveRecording ? folder : null);
        }
        finally
        {
            IsRunning = false;
        }
    }

    private static unsafe int RunEngine(
        string address, ServerInfo info, string? sessionUrl, string logPath, string statsPath, string? tracePath, string title,
        int width, int height, int fps, int formats, byte[] riKey, int riKeyId, StreamOptions options, (int X, int Y) monitorPoint)
    {
        var parameters = new EngineNative.StartParams
        {
            Address = Marshal.StringToCoTaskMemUTF8(address),
            AppVersion = Marshal.StringToCoTaskMemUTF8(info.AppVersion),
            GfeVersion = info.GfeVersion is null ? 0 : Marshal.StringToCoTaskMemUTF8(info.GfeVersion),
            RtspSessionUrl = sessionUrl is null ? 0 : Marshal.StringToCoTaskMemUTF8(sessionUrl),
            LogPath = Marshal.StringToCoTaskMemUni(logPath),
            StatsPath = Marshal.StringToCoTaskMemUni(statsPath),
            DumpPrefix = options.MeasureDumpPrefix is null ? 0 : Marshal.StringToCoTaskMemUni(options.MeasureDumpPrefix),
            Title = Marshal.StringToCoTaskMemUni(title),
            TracePath = tracePath is null ? 0 : Marshal.StringToCoTaskMemUni(tracePath),
            ServerCodecModeSupport = info.CodecModeSupport,
            Width = width,
            Height = height,
            Fps = fps,
            BitrateKbps = options.BitrateKbps,
            VideoFormats = formats,
            RiKeyId = riKeyId,
            Vsr = options.SuperResolution ? 1 : 0,
            PresentMode = options.PresentMode == "vsync" ? 1 : 0,
            Fullscreen = options.Fullscreen ? 1 : 0,
            DurationSec = options.MeasureSeconds,
            DumpAfterSec = Math.Max(2, options.MeasureSeconds / 2),
            Audio = options.Audio ? 1 : 0,
            ShowOverlay = options.ShowStats ? 1 : 0,
            MonitorX = monitorPoint.X,
            MonitorY = monitorPoint.Y,
        };
        for (int i = 0; i < 16; i++) parameters.RiKey[i] = riKey[i];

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

    private static SessionReport ReadReport(int result, string appTitle, string statsPath, string logPath, string? recordingFolder)
    {
        try
        {
            using var document = JsonDocument.Parse(File.ReadAllText(statsPath));
            JsonElement root = document.RootElement;
            double Series(string name, string field) =>
                root.TryGetProperty(name, out JsonElement series) ? series.GetProperty(field).GetDouble() : 0;
            return new SessionReport
            {
                Result = result,
                AppTitle = appTitle,
                Codec = root.GetProperty("codec").GetString() ?? "",
                Width = root.GetProperty("streamWidth").GetInt32(),
                Height = root.GetProperty("streamHeight").GetInt32(),
                TargetFps = root.GetProperty("streamFps").GetInt32(),
                Seconds = root.GetProperty("renderedSeconds").GetDouble(),
                RenderedFps = root.GetProperty("renderedFps").GetDouble(),
                FramesLostNetwork = root.GetProperty("framesLostNetwork").GetInt32(),
                FramesSkipped = root.GetProperty("framesSkippedByRenderer").GetInt32(),
                FailedStage = root.GetProperty("failedStage").GetInt32(),
                HostMs = Series("hostProcessingMs", "avg"),
                DecodeMs = Series("decodeMs", "avg"),
                ClientMs = Series("clientTotalMs", "avg"),
                ClientP99Ms = Series("clientTotalMs", "p99"),
                ArrivalP50Ms = Series("frameArrivalIntervalMs", "p50"),
                ArrivalP99Ms = Series("frameArrivalIntervalMs", "p99"),
                LogPath = logPath,
                RecordingFolder = recordingFolder,
            };
        }
        catch (Exception)
        {
            // No statistics means the stream never got as far as showing a frame.
            return new SessionReport { Result = result == 0 ? -1 : result, AppTitle = appTitle, LogPath = logPath, RecordingFolder = recordingFolder };
        }
    }

    /// <summary>Size and refresh rate of the primary display, in real pixels.</summary>
    public static (int Width, int Height, int RefreshHz) GetDisplayMode()
    {
        var mode = new DevMode { dmSize = (short)Marshal.SizeOf<DevMode>() };
        if (EnumDisplaySettingsW(null, -1, ref mode) && mode.dmPelsWidth > 0)
            return (mode.dmPelsWidth, mode.dmPelsHeight, mode.dmDisplayFrequency > 1 ? mode.dmDisplayFrequency : 60);
        return (1920, 1080, 60);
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
}
