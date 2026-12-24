using System.Net;
using System.Net.Security;
using System.Net.Sockets;
using System.Security.Authentication;
using System.Security.Cryptography.X509Certificates;
using System.Text;
using GBeam.Core.Engine;
using GBeam.Core.Hosts;

namespace GBeam.Tests;

/// <summary>A host's HTTP and HTTPS sides on free ports of 127.0.0.1, with certificates made for the test.</summary>
internal sealed class FakeHost : IDisposable
{
    private readonly TcpListener _http = new(IPAddress.Loopback, 0), _https = new(IPAddress.Loopback, 0);
    private readonly ClientIdentity _serverIdentity = ClientIdentity.Create();
    private readonly X509Certificate2 _serverCertificate, _clientCertificate;
    private readonly CancellationTokenSource _end = new();

    /// <summary>How long /launch takes to answer.</summary>
    public TimeSpan LaunchDelay { get; set; }

    /// <summary>What /serverinfo says is running; /launch sets it.</summary>
    public int CurrentGame { get; set; }

    /// <summary>What a launched app turns out to be; 0 = the one asked for.</summary>
    public int LaunchesAs { get; set; }

    public int ResumeStatus { get; set; } = 200;

    public TimeSpan InfoDelay { get; set; }

    /// <summary>The query of every /resume.</summary>
    public System.Collections.Concurrent.ConcurrentQueue<string> Resumes { get; } = new();

    public int CodecSupport { get; set; } = EngineNative.HostHevc | 1;

    public TaskCompletionSource LaunchAsked { get; } = new(TaskCreationOptions.RunContinuationsAsynchronously);

    public FakeHost()
    {
        _serverCertificate = _serverIdentity.ToCertificate();
        _clientCertificate = ClientIdentity.Create().ToCertificate();
        _http.Start();
        _https.Start();
        _ = AcceptAsync(_http, tls: false);
        _ = AcceptAsync(_https, tls: true);
    }

    public SavedHost Saved() => new()
    {
        Name = "Fake", Uuid = "fake", Address = "127.0.0.1", HttpPort = ((IPEndPoint)_http.LocalEndpoint).Port,
        ServerCertificatePem = _serverIdentity.CertificatePem,
    };

    public HostClient Client(SavedHost host) => new(host, _clientCertificate);

    private async Task AcceptAsync(TcpListener listener, bool tls)
    {
        try
        {
            while (true) _ = ServeAsync(await listener.AcceptTcpClientAsync(_end.Token), tls);
        }
        catch (Exception) when (_end.IsCancellationRequested) { }
    }

    private async Task ServeAsync(TcpClient connection, bool tls)
    {
        try
        {
            using (connection)
            {
                Stream stream = connection.GetStream();
                if (tls)
                {
                    var secure = new SslStream(stream, false, (_, _, _, _) => true);
                    await secure.AuthenticateAsServerAsync(_serverCertificate, true, SslProtocols.Tls12, false);
                    stream = secure;
                }
                using var reader = new StreamReader(stream, Encoding.ASCII, leaveOpen: true);
                string[] url = (await reader.ReadLineAsync(_end.Token) ?? "").Split(' ')[1].Split('?');
                string path = url[0];
                while (!string.IsNullOrEmpty(await reader.ReadLineAsync(_end.Token))) { }
                if (path == "/serverinfo") await Task.Delay(InfoDelay, _end.Token);
                if (path == "/launch")
                    CurrentGame = LaunchesAs != 0 ? LaunchesAs : int.Parse(url[1].Split('&').Single(p => p.StartsWith("appid="))[6..]);
                if (path == "/resume") Resumes.Enqueue(url[1]);
                int status = path == "/resume" ? ResumeStatus : 200;
                string body = $"<root status_code=\"{status}\" status_message=\"m\">" + path switch
                {
                    "/serverinfo" => $"<hostname>Fake</hostname><appversion>7.1.431.-1</appversion><HttpsPort>{((IPEndPoint)_https.LocalEndpoint).Port}</HttpsPort>" +
                                     $"<ServerCodecModeSupport>{CodecSupport}</ServerCodecModeSupport><PairStatus>1</PairStatus><currentgame>{CurrentGame}</currentgame><state>SUNSHINE_SERVER_FREE</state>",
                    "/launch" => "<gamesession>1</gamesession><sessionUrl0>rtsp://127.0.0.1:1</sessionUrl0>",
                    "/resume" => "<resume>1</resume><sessionUrl0>rtsp://127.0.0.1:2</sessionUrl0>",
                    _ => "",
                } + "</root>";
                if (path == "/launch")
                {
                    LaunchAsked.TrySetResult();
                    await Task.Delay(LaunchDelay, _end.Token);
                }
                await stream.WriteAsync(Encoding.ASCII.GetBytes(
                    $"HTTP/1.1 200 OK\r\nContent-Length: {body.Length}\r\nConnection: close\r\n\r\n{body}"), _end.Token);
                await stream.FlushAsync(_end.Token);
            }
        }
        catch (Exception)
        {
            // The client went away, which is what some tests are about.
        }
    }

    public void Dispose()
    {
        _end.Cancel();
        _http.Stop();
        _https.Stop();
    }
}

/// <summary>An engine that "streams" until it is stopped or told to end.</summary>
internal sealed class FakeEngine : IStreamEngine
{
    private readonly ManualResetEventSlim _over = new();
    private volatile bool _stopped;
    private int _result;

    public int Decoders { get; set; } = EngineNative.FormatH264 | EngineNative.FormatHevc;
    /// <summary>What it leaves in summary.json.</summary>
    public string? Summary { get; set; }

    public EngineRequest? Request { get; private set; }
    public TaskCompletionSource Running { get; } = new(TaskCreationOptions.RunContinuationsAsynchronously);

    public void Prepare() { _stopped = false; _over.Reset(); }

    public int Run(EngineRequest request)
    {
        Request = request;
        Running.TrySetResult();
        _over.Wait(TimeSpan.FromSeconds(20));
        if (Summary is not null) File.WriteAllText(request.StatsPath, Summary);
        return _result;
    }

    public void End(int result) { _result = result; _over.Set(); }

    /// <summary>Takes this long to end once asked.</summary>
    public TimeSpan StopDelay { get; set; }

    public StopReason? Stopped { get; private set; }

    public void Stop(StopReason reason)
    {
        Stopped = reason;
        _stopped = true;
        _ = Task.Delay(StopDelay).ContinueWith(_ => _over.Set());
    }

    public bool TryGetStats(out LiveStats stats) { stats = new LiveStats { State = 2 }; return Request is not null && !_stopped; }

    public int DecoderSupport() => Decoders;

    public string LaunchQuery() => "";
}
