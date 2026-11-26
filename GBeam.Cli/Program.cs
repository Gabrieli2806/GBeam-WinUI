// Developer console for GBeam.Core.
//
//   gbeam hosts
//   gbeam pair --address IP[:PORT] [--wait 120]
//   gbeam stream --host NAME [--app Desktop] [--seconds 15] [--res 1920x1080] [--fps 60] [--bitrate 30000]
//                [--codec auto|h264|hevc|av1] [--vsync] [--vsr] [--windowed] [--no-audio] [--stats] [--keep]
//
// It uses the identity saved by the app (or Moonlight's, if the app never ran). A timed stream
// sends no input and, unless --keep is given, asks the host to quit the app when it ends.

using System.Text.Json;
using GBeam.Core.Engine;
using GBeam.Core.Hosts;

var options = new Dictionary<string, string>(StringComparer.OrdinalIgnoreCase);
for (int i = 1; i < args.Length; i++)
{
    if (!args[i].StartsWith("--")) continue;
    bool hasValue = i + 1 < args.Length && !args[i + 1].StartsWith("--");
    options[args[i][2..]] = hasValue ? args[++i] : "true";
}
string Option(string name, string fallback) => options.TryGetValue(name, out string? value) ? value : fallback;

try
{
    string dataFolder = Path.Combine(Path.GetTempPath(), "GBeam.Cli");
    List<SavedHost> hosts = ClientIdentity.ReadHostsFromMoonlight();
    ClientIdentity identity = ClientIdentity.ReadFromMoonlight()
        ?? throw new InvalidOperationException("No identity: Moonlight has not been set up on this PC.");

    string command = args.Length > 0 ? args[0] : "hosts";
    if (command == "hosts")
    {
        foreach (SavedHost h in hosts) Console.WriteLine($"{h.Name,-16} {h.Address}:{h.HttpPort,-6} {(h.IsPaired ? "paired" : "not paired")}");
        return 0;
    }

    if (command == "pair")
    {
        // gbeam pair --address 192.168.1.20[:47989] [--wait 120]: shows a PIN and waits for it to be typed on the host.
        string[] parts = Option("address", "").Split(':');
        var target = new SavedHost { Address = parts[0], HttpPort = parts.Length > 1 ? int.Parse(parts[1]) : 47989 };
        using var pairCertificate = identity.ToCertificate();
        ServerInfo targetInfo;
        using (var probe = new HostClient(target, pairCertificate)) targetInfo = await probe.GetServerInfoAsync();
        string pin = Pairing.NewPin();
        Console.WriteLine($"{targetInfo.HostName} ({targetInfo.AppVersion}): type PIN {pin} at https://{target.Address}:{target.HttpPort + 1}/pin");
        using var wait = new CancellationTokenSource(TimeSpan.FromSeconds(int.Parse(Option("wait", "120"))));
        PairResult paired = await Pairing.PairAsync(target, identity, pin, targetInfo.AppVersion, targetInfo.HttpsPort, wait.Token);
        Console.WriteLine($"Outcome: {paired.Outcome} {paired.Detail}");
        return paired.Outcome == PairOutcome.Paired ? 0 : 2;
    }

    string hostName = Option("host", "");
    SavedHost host = hosts.FirstOrDefault(h => h.IsPaired && (hostName.Length == 0 || h.Name.Equals(hostName, StringComparison.OrdinalIgnoreCase)))
        ?? throw new InvalidOperationException("No paired host with that name.");
    using var certificate = identity.ToCertificate();
    using var client = new HostClient(host, certificate);
    ServerInfo info = await client.GetServerInfoAsync();
    Console.WriteLine($"{info.HostName}: {info.State}, paired {info.Paired}");
    if (command != "stream") return 0;

    string appName = Option("app", "Desktop");
    HostApp app = (await client.GetAppsAsync()).FirstOrDefault(a => a.Title.Equals(appName, StringComparison.OrdinalIgnoreCase))
        ?? throw new InvalidOperationException($"The host has no app called '{appName}'.");
    if (info.IsBusy && info.CurrentGame != app.Id)
        throw new InvalidOperationException("The host is running another app; not touching it.");

    string[] size = Option("res", "1920x1080").Split('x');
    var stream = new StreamOptions
    {
        Width = int.Parse(size[0]),
        Height = int.Parse(size[1]),
        Fps = int.Parse(Option("fps", "60")),
        BitrateKbps = int.Parse(Option("bitrate", "30000")),
        Codec = Option("codec", "auto"),
        PresentMode = options.ContainsKey("vsync") ? "vsync" : "immediate",
        SuperResolution = options.ContainsKey("vsr"),
        Audio = !options.ContainsKey("no-audio"),
        ShowStats = options.ContainsKey("stats"),
        Fullscreen = !options.ContainsKey("windowed"),
        MeasureSeconds = int.Parse(Option("seconds", "15")),
        MeasureDumpPrefix = options.TryGetValue("dump", out string? dump) ? Path.GetFullPath(dump) : null,
        SaveRecording = !options.ContainsKey("no-recording"),
    };

    SessionReport report = await StreamRunner.RunAsync(client, host, info, app, stream, (0, 0), dataFolder);
    if (!options.ContainsKey("keep")) await client.QuitAsync();
    Console.WriteLine(JsonSerializer.Serialize(report, new JsonSerializerOptions { WriteIndented = true }));
    string log = File.ReadAllText(report.LogPath);
    foreach (string line in log.Split('\n').Where(l => l.Contains("Audio") || l.Contains("Decoder:") || l.Contains("FAILED") || l.Contains("failed")))
        Console.WriteLine(line.Trim());
    return report.Result == 0 ? 0 : 2;
}
catch (Exception ex)
{
    Console.Error.WriteLine($"Failed: {ex.Message}");
    return 1;
}
