// GBeam PHASE 1 SPIKE launcher. Throwaway code: it exists to measure, not to be the app.
//
//   gbeam-spike hosts
//   gbeam-spike info   [--host NAME]
//   gbeam-spike stream [--host NAME] [--app Desktop] [--res 1920x1080] [--fps 60] [--bitrate 20000]
//                      [--codec h264|hevc|av1] [--vsr on|off] [--vsync on|off] [--seconds 20]
//                      [--windowed] [--label NAME] [--out DIR] [--keep]
//   gbeam-spike quit   [--host NAME]
//
// Without --seconds the stream is interactive (mouse and keyboard go to the host) and ends
// with Ctrl+Alt+Shift+Q.

using System.Diagnostics;
using System.Runtime.InteropServices;
using System.Security.Cryptography;
using System.Text.Json;
using System.Text.Json.Nodes;
using GBeam.Spike;

string command = args.Length > 0 ? args[0].ToLowerInvariant() : "hosts";
var options = ParseOptions(args.Skip(1).ToArray());

try
{
    List<SavedHost> hosts = MoonlightStore.LoadHosts();
    if (command == "hosts")
    {
        foreach (SavedHost saved in hosts)
            Console.WriteLine($"{saved.Name,-16} {saved.Address}:{saved.HttpPort,-6} {(saved.IsPaired ? "paired" : "not paired")}");
        return 0;
    }

    SavedHost host = PickHost(hosts, Option("host", ""));
    using var certificate = MoonlightStore.LoadClientCertificate();
    using var client = new HostClient(host, certificate);
    ServerInfo info = await client.GetServerInfoAsync();
    Console.WriteLine($"Host {info.HostName} ({host.Address}), version {info.AppVersion}, state {info.State}, " +
                      $"paired with Moonlight's certificate: {(info.Paired ? "yes" : "NO")}");
    if (!info.Paired)
    {
        Console.Error.WriteLine("The host does not recognise Moonlight's certificate; it would need pairing.");
        return 2;
    }

    switch (command)
    {
        case "info":
            Console.WriteLine($"HTTPS port {info.HttpsPort}, codec support 0x{info.CodecModeSupport:x}, running app id {info.CurrentGame}");
            foreach (HostApp app in await client.GetAppsAsync()) Console.WriteLine($"  {app.Id,-12} {app.Title}");
            return 0;

        case "quit":
            await client.QuitAsync();
            Console.WriteLine("Asked the host to quit the running app.");
            return 0;

        case "stream":
            return await StreamAsync(host, client, info);

        default:
            Console.Error.WriteLine($"Unknown command '{command}'.");
            return 1;
    }
}
catch (Exception ex)
{
    Console.Error.WriteLine($"Failed: {ex.Message}");
    for (Exception? inner = ex.InnerException; inner is not null; inner = inner.InnerException)
        Console.Error.WriteLine($"  caused by {inner.GetType().Name}: {inner.Message}");
    return 1;
}

async Task<int> StreamAsync(SavedHost host, HostClient client, ServerInfo info)
{
    string appName = Option("app", "Desktop");
    string[] size = Option("res", "1920x1080").Split('x');
    int width = int.Parse(size[0]), height = int.Parse(size[1]);
    int fps = int.Parse(Option("fps", "60"));
    int bitrate = int.Parse(Option("bitrate", "20000"));
    int seconds = int.Parse(Option("seconds", "0"));
    bool vsr = Option("vsr", "off") == "on";
    bool vsync = Option("vsync", "on") == "on";
    string codec = Option("codec", "h264");
    int formats = codec switch
    {
        "hevc" => Engine.FormatHevc,
        "av1" => Engine.FormatAv1,
        _ => Engine.FormatH264,
    };
    string label = Option("label", $"{codec}-{width}x{height}-vsr{(vsr ? "on" : "off")}");
    string outDir = Path.GetFullPath(Option("out", Path.Combine("runs", label)));
    Directory.CreateDirectory(outDir);

    HostApp app = (await client.GetAppsAsync()).FirstOrDefault(a => a.Title.Equals(appName, StringComparison.OrdinalIgnoreCase))
        ?? throw new InvalidOperationException($"The host has no app called '{appName}'.");

    bool resume = info.CurrentGame != 0;
    if (resume && info.CurrentGame != app.Id)
    {
        Console.Error.WriteLine($"The host is already running another app (id {info.CurrentGame}); not touching it.");
        return 3;
    }
    if (resume && !options.ContainsKey("resume"))
    {
        Console.Error.WriteLine("The host already has a session of this app. Pass --resume to join it, or run 'quit' first.");
        return 3;
    }

    byte[] riKey = RandomNumberGenerator.GetBytes(16);
    int riKeyId = RandomNumberGenerator.GetInt32(int.MaxValue);
    var launchWatch = Stopwatch.StartNew();
    string? sessionUrl = await client.StartAsync(resume, app.Id, width, height, fps, riKey, riKeyId);
    launchWatch.Stop();
    Console.WriteLine($"{(resume ? "Resumed" : "Launched")} '{app.Title}' in {launchWatch.ElapsedMilliseconds} ms");

    string statsPath = Path.Combine(outDir, "engine-stats.json");
    string logPath = Path.Combine(outDir, "engine.log");
    var process = Process.GetCurrentProcess();
    TimeSpan cpuBefore = process.TotalProcessorTime;
    var wall = Stopwatch.StartNew();

    // Sample our own memory while the stream runs.
    var workingSet = new List<long>();
    var privateBytes = new List<long>();
    using var stopSampling = new CancellationTokenSource();
    Task sampler = Task.Run(async () =>
    {
        while (!stopSampling.IsCancellationRequested)
        {
            process.Refresh();
            workingSet.Add(process.WorkingSet64);
            privateBytes.Add(process.PrivateMemorySize64);
            try { await Task.Delay(500, stopSampling.Token); } catch (OperationCanceledException) { }
        }
    });

    int result = RunEngine(host.Address, info, sessionUrl, logPath, statsPath, Path.Combine(outDir, "frame"),
                           width, height, fps, bitrate, formats, riKey, riKeyId, vsr, vsync, seconds);

    wall.Stop();
    stopSampling.Cancel();
    await sampler;
    process.Refresh();
    double cpuPercentOfOneCore = (process.TotalProcessorTime - cpuBefore).TotalMilliseconds / wall.Elapsed.TotalMilliseconds * 100;

    if (!options.ContainsKey("keep"))
    {
        try { await client.QuitAsync(); }
        catch (Exception ex) { Console.Error.WriteLine($"Could not quit the app on the host: {ex.Message}"); }
    }

    JsonObject summary = File.Exists(statsPath)
        ? JsonNode.Parse(File.ReadAllText(statsPath))!.AsObject()
        : new JsonObject();
    summary["label"] = label;
    summary["engineResult"] = result;
    summary["bitrateKbps"] = bitrate;
    summary["launchMs"] = launchWatch.ElapsedMilliseconds;
    summary["wallSeconds"] = Math.Round(wall.Elapsed.TotalSeconds, 2);
    summary["cpuPercentOfOneCore"] = Math.Round(cpuPercentOfOneCore, 1);
    summary["workingSetAvgMb"] = workingSet.Count > 0 ? Math.Round(workingSet.Average() / 1048576.0, 1) : 0;
    summary["privateBytesAvgMb"] = privateBytes.Count > 0 ? Math.Round(privateBytes.Average() / 1048576.0, 1) : 0;
    File.WriteAllText(Path.Combine(outDir, "summary.json"),
        summary.ToJsonString(new JsonSerializerOptions { WriteIndented = true }));

    Console.WriteLine($"Engine result {result}; results in {outDir}");
    Console.WriteLine(summary.ToJsonString(new JsonSerializerOptions { WriteIndented = true }));
    return result == 0 ? 0 : 4;
}

unsafe int RunEngine(string address, ServerInfo info, string? sessionUrl, string logPath, string statsPath, string dumpPrefix,
                     int width, int height, int fps, int bitrate, int formats, byte[] riKey, int riKeyId,
                     bool vsr, bool vsync, int seconds)
{
    var parameters = new Engine.StartParams
    {
        Address = Marshal.StringToCoTaskMemUTF8(address),
        AppVersion = Marshal.StringToCoTaskMemUTF8(info.AppVersion),
        GfeVersion = info.GfeVersion is null ? 0 : Marshal.StringToCoTaskMemUTF8(info.GfeVersion),
        RtspSessionUrl = sessionUrl is null ? 0 : Marshal.StringToCoTaskMemUTF8(sessionUrl),
        LogPath = Marshal.StringToCoTaskMemUni(logPath),
        StatsPath = Marshal.StringToCoTaskMemUni(statsPath),
        DumpPrefix = Marshal.StringToCoTaskMemUni(dumpPrefix),
        ServerCodecModeSupport = info.CodecModeSupport,
        Width = width,
        Height = height,
        Fps = fps,
        BitrateKbps = bitrate,
        VideoFormats = formats,
        RiKeyId = riKeyId,
        Vsr = vsr ? 1 : 0,
        Vsync = vsync ? 1 : 0,
        Fullscreen = options.ContainsKey("windowed") ? 0 : 1,
        DurationSec = seconds,
        DumpAfterSec = seconds > 0 ? Math.Max(2, seconds / 2) : 5,
    };
    for (int i = 0; i < 16; i++) parameters.RiKey[i] = riKey[i];

    try
    {
        return Engine.gb_run(&parameters);
    }
    finally
    {
        Marshal.FreeCoTaskMem(parameters.Address);
        Marshal.FreeCoTaskMem(parameters.AppVersion);
        Marshal.FreeCoTaskMem(parameters.GfeVersion);
        Marshal.FreeCoTaskMem(parameters.RtspSessionUrl);
        Marshal.FreeCoTaskMem(parameters.LogPath);
        Marshal.FreeCoTaskMem(parameters.StatsPath);
        Marshal.FreeCoTaskMem(parameters.DumpPrefix);
    }
}

SavedHost PickHost(List<SavedHost> hosts, string name)
{
    if (name.Length > 0)
    {
        return hosts.FirstOrDefault(h => h.Name.Equals(name, StringComparison.OrdinalIgnoreCase))
            ?? throw new InvalidOperationException($"Moonlight has no host called '{name}'.");
    }
    return hosts.FirstOrDefault(h => h.IsPaired)
        ?? throw new InvalidOperationException("Moonlight has no paired host to reuse.");
}

string Option(string name, string fallback) => options.TryGetValue(name, out string? value) ? value : fallback;

static Dictionary<string, string> ParseOptions(string[] arguments)
{
    var result = new Dictionary<string, string>(StringComparer.OrdinalIgnoreCase);
    for (int i = 0; i < arguments.Length; i++)
    {
        if (!arguments[i].StartsWith("--")) continue;
        string name = arguments[i][2..];
        bool hasValue = i + 1 < arguments.Length && !arguments[i + 1].StartsWith("--");
        result[name] = hasValue ? arguments[++i] : "true";
    }
    return result;
}
