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
    /// <summary>The step of the connection that failed, if it never got to stream.</summary>
    public ConnectStage FailedStage { get; init; }

    /// <summary>Who ended it, as the engine names it: shortcut, window, app-button, host, connection-lost…</summary>
    public string EndedBy { get; init; } = "";

    /// <summary>How many times it came back after a cut.</summary>
    public int Reconnections { get; init; }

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
    private static CancellationTokenSource? _stop;
    private static long _lastEnd;

    internal static IStreamEngine Engine { get; set; } = new NativeStreamEngine();

    /// <summary>Gets one line per event for the app's log, without addresses or titles.</summary>
    public static Action<string>? Log { get; set; }

    /// <summary>Puts the engine's words in the user's language; English without it.</summary>
    public static Func<UiText, string> Translate { get; set; } = text => text.English;

    public static bool IsRunning => _stop is not null;

    /// <summary>
    /// Asks the running stream to end (the same as its quit shortcut), at any point: while the host is
    /// answering, while connecting or while streaming. An app the host already started stays open there.
    /// </summary>
    public static void Stop(StopReason reason = StopReason.Button)
    {
        if (_stop is not { } stop) return;
        stop.Cancel();
        Engine.Stop(reason);
    }

    /// <summary>The live numbers; <see cref="LiveStats.State"/> also says when it is reconnecting.</summary>
    public static bool TryGetStats(out LiveStats stats)
    {
        stats = default;
        return IsRunning && Engine.TryGetStats(out stats) && stats.State >= 2;
    }

    /// <param name="monitorPoint">Any point of the monitor the stream should cover.</param>
    /// <returns>How it went; <see cref="StreamResult.Cancelled"/> when it was stopped before it connected.</returns>
    /// <exception cref="NoDecoderException">This PC cannot decode the chosen format.</exception>
    public static async Task<SessionReport> RunAsync(
        HostClient client, SavedHost host, HostApp app, StreamOptions options, (int X, int Y) monitorPoint, string dataFolder)
    {
        if (IsRunning) throw new InvalidOperationException("A stream is already running.");
        using var stop = new CancellationTokenSource();
        Engine.Prepare();
        _stop = stop;
        try
        {
            SessionReport report = await RunAsync(client, host, app, options, monitorPoint, dataFolder, stop.Token);
            _lastEnd = Environment.TickCount64;
            Log?.Invoke($"Stream ended by {report.EndedBy}: result {report.Result}, {report.Seconds:0} s, " +
                        $"{report.Reconnections} reconnection(s){(report.FailedStage == ConnectStage.None ? "" : $", failed at {report.FailedStage}")}.");
            return report;
        }
        catch (OperationCanceledException) when (stop.IsCancellationRequested)
        {
            Log?.Invoke("Stream stopped before it connected.");
            return new SessionReport { Result = StreamResult.Cancelled, AppTitle = app.Title };
        }
        finally
        {
            _stop = null;
        }
    }

    private static async Task<SessionReport> RunAsync(
        HostClient client, SavedHost host, HostApp app, StreamOptions options, (int X, int Y) monitorPoint, string dataFolder,
        CancellationToken stop)
    {
        DisplayMode display = Displays.ModeAt(monitorPoint);
        int width = options.Width > 0 ? options.Width : display.Width;
        int height = options.Height > 0 ? options.Height : display.Height;
        int fps = options.Fps > 0 ? options.Fps : display.RefreshHz;

        ServerInfo info = await client.GetServerInfoAsync(stop);
        // Asked each time: the user may have just installed the missing decoder.
        int decoders = await Task.Run(Engine.DecoderSupport, stop);
        int formats = CodecChoice.Pick(options.Codec, info.CodecModeSupport, decoders);

        byte[] riKey = RandomNumberGenerator.GetBytes(16);
        int riKeyId = RandomNumberGenerator.GetInt32(int.MaxValue);
        bool resume = info.CurrentGame == app.Id;
        // A stream that starts right after another sometimes gets no picture (-100), and the reason is not known:
        // these are the facts to look at when it happens.
        Log?.Invoke($"Stream starting: {(resume ? "resume" : "launch")}, host {info.State}, " +
                    (_lastEnd == 0 ? "first of this run." : $"{(Environment.TickCount64 - _lastEnd) / 1000.0:0.0} s after the last one ended."));
        string? sessionUrl = await client.StartAsync(resume, app.Id, width, height, fps, riKey, riKeyId, stop);
        stop.ThrowIfCancellationRequested();

        // A saved session gets a folder of its own, with a line per frame; otherwise only the
        // last stream's log and summary are kept.
        string folder = dataFolder;
        string? tracePath = null;
        if (options.SaveRecording)
        {
            folder = Path.Combine(dataFolder, "sessions", SessionFolders.NameFor(DateTime.Now, app.Title));
            tracePath = Path.Combine(folder, "frames.csv");
        }
        Directory.CreateDirectory(folder);
        string logPath = Path.Combine(folder, options.SaveRecording ? "stream.log" : "last-stream.log");
        string statsPath = Path.Combine(folder, options.SaveRecording ? "summary.json" : "last-stream.json");
        try { File.Delete(statsPath); } catch (IOException) { }

        using var resumer = new HostResumer(client.WithConnectTimeout(HostResumer.ConnectTimeout), app.Id, RunningAppAsync(client),
            width, height, fps, Log);
        var request = new EngineRequest(host.Address, info.AppVersion, info.GfeVersion, sessionUrl, logPath, statsPath, tracePath,
            $"GBeam - {app.Title}", info.CodecModeSupport, width, height, fps, formats, riKey, riKeyId, options, monitorPoint,
            [.. EngineTexts.All.Select(Translate)], resumer);

        // The engine owns a window and its message loop, so it gets a thread of its own.
        var done = new TaskCompletionSource<int>();
        var thread = new Thread(() =>
        {
            try
            {
                done.SetResult(Engine.Run(request));
            }
            catch (Exception ex)
            {
                done.SetException(ex);
            }
        })
        { IsBackground = true, Name = "GBeam stream" };
        thread.Start();
        int result = await done.Task;
        if (options.SaveRecording)
        {
            int deleted = await Task.Run(() => SessionFolders.Trim(Path.Combine(dataFolder, "sessions")));
            if (deleted > 0) Log?.Invoke($"Session recordings: the {deleted} oldest deleted, over {SessionFolders.MaxBytes >> 30} GB.");
        }

        return ReadReport(result, app.Title, statsPath, logPath, options.SaveRecording ? folder : null);
    }

    /// <summary>What the host says it is running. Not waited for: only a cut needs it.</summary>
    private static async Task<int> RunningAppAsync(HostClient client)
    {
        try
        {
            return (await client.GetServerInfoAsync()).CurrentGame;
        }
        catch (Exception ex)
        {
            Log?.Invoke($"Running app not read: {ex.GetType().Name}");
            return 0;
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
                FailedStage = ConnectStages.From(root.GetProperty("failedStage").GetInt32()),
                EndedBy = root.GetProperty("endedBy").GetString() ?? "",
                Reconnections = root.GetProperty("reconnections").GetInt32(),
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
}
