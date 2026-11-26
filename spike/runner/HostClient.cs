using System.Net.Security;
using System.Security.Cryptography.X509Certificates;
using System.Xml.Linq;

namespace GBeam.Spike;

internal sealed record ServerInfo(
    string HostName, string AppVersion, string? GfeVersion, int HttpsPort, int CodecModeSupport,
    bool Paired, int CurrentGame, string State);

internal sealed record HostApp(string Title, int Id);

/// <summary>
/// The host's HTTP API (the part of the GameStream protocol that is not in moonlight-common-c):
/// server info, app list, launch, resume and quit.
/// </summary>
internal sealed class HostClient : IDisposable
{
    // Moonlight sends the same id from every client; the host tells clients apart by certificate.
    private const string UniqueId = "0123456789ABCDEF";

    private readonly SavedHost _host;
    private readonly HttpClient _http;
    private int _httpsPort;

    public HostClient(SavedHost host, X509Certificate2 clientCertificate)
    {
        _host = host;
        var handler = new SocketsHttpHandler
        {
            ConnectTimeout = TimeSpan.FromSeconds(5),
            SslOptions = new SslClientAuthenticationOptions
            {
                // The host closes the connection after each reply and answers a resumed TLS
                // session with an "internal error" alert, so every request does a full handshake.
                AllowTlsResume = false,
                ClientCertificates = new X509CertificateCollection { clientCertificate },
                LocalCertificateSelectionCallback = (_, _, _, _, _) => clientCertificate,
                // The host's certificate is self-signed; trust exactly the one saved when pairing.
                RemoteCertificateValidationCallback = (_, certificate, _, _) =>
                    certificate is not null && host.ServerCertificate is not null &&
                    certificate.GetRawCertData().AsSpan().SequenceEqual(host.ServerCertificate.RawData),
            },
        };
        _http = new HttpClient(handler) { Timeout = TimeSpan.FromSeconds(120) };
    }

    public async Task<ServerInfo> GetServerInfoAsync()
    {
        // Plain HTTP first: it tells us the HTTPS port (hosts do not always use the default).
        XElement plain = await GetAsync($"http://{_host.Address}:{_host.HttpPort}/serverinfo?{Identity()}");
        _httpsPort = (int?)plain.Element("HttpsPort") ?? 47984;

        // Then HTTPS with our certificate: only a paired client gets PairStatus = 1 here.
        XElement secure = await GetAsync($"{HttpsBase()}/serverinfo?{Identity()}");
        return new ServerInfo(
            (string?)secure.Element("hostname") ?? _host.Name,
            (string?)secure.Element("appversion") ?? "",
            (string?)secure.Element("GfeVersion"),
            _httpsPort,
            (int?)secure.Element("ServerCodecModeSupport") ?? 0,
            ((int?)secure.Element("PairStatus") ?? 0) == 1,
            (int?)secure.Element("currentgame") ?? 0,
            (string?)secure.Element("state") ?? "");
    }

    public async Task<List<HostApp>> GetAppsAsync()
    {
        XElement root = await GetAsync($"{HttpsBase()}/applist?{Identity()}");
        return root.Elements("App")
            .Select(app => new HostApp((string?)app.Element("AppTitle") ?? "", (int?)app.Element("ID") ?? 0))
            .ToList();
    }

    /// <summary>Starts (or resumes) an app and returns the RTSP session URL, if the host gave one.</summary>
    public async Task<string?> StartAsync(bool resume, int appId, int width, int height, int fps, byte[] riKey, int riKeyId)
    {
        const int stereo = (0x3 << 16) | 2;  // surroundAudioInfo for 2 channels, front left + right
        string query =
            $"{Identity()}&appid={appId}&mode={width}x{height}x{fps}&additionalStates=1&sops=1" +
            $"&rikey={Convert.ToHexString(riKey).ToLowerInvariant()}&rikeyid={riKeyId}" +
            $"&localAudioPlayMode=0&surroundAudioInfo={stereo}" +
            "&remoteControllersBitmap=0&gcmap=0&gcpersist=0" +
            Engine.LaunchQuery();
        XElement root = await GetAsync($"{HttpsBase()}/{(resume ? "resume" : "launch")}?{query}");

        string session = (string?)root.Element(resume ? "resume" : "gamesession") ?? "0";
        if (session == "0") throw new InvalidOperationException("The host did not start the session.");
        return (string?)root.Element("sessionUrl0");
    }

    /// <summary>Quits the running app, leaving the host as it was before a test.</summary>
    public async Task QuitAsync() => await GetAsync($"{HttpsBase()}/cancel?{Identity()}");

    private string HttpsBase() => $"https://{_host.Address}:{_httpsPort}";

    private static string Identity() => $"uniqueid={UniqueId}&uuid={Guid.NewGuid():N}";

    private async Task<XElement> GetAsync(string url)
    {
        string body = await _http.GetStringAsync(url);
        XElement root = XDocument.Parse(body).Root ?? throw new InvalidOperationException("Empty reply from the host.");
        int status = (int?)root.Attribute("status_code") ?? 200;
        if (status != 200)
        {
            string message = (string?)root.Attribute("status_message") ?? "no message";
            throw new InvalidOperationException($"The host answered {status}: {message}");
        }
        return root;
    }

    public void Dispose() => _http.Dispose();
}
