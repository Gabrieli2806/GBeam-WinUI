using System.Net.Security;
using System.Security.Cryptography.X509Certificates;
using System.Xml.Linq;
using GBeam.Core.Engine;

namespace GBeam.Core.Hosts;

/// <summary>The host answered, and said no.</summary>
public sealed class HostException(int status, string message) : InvalidOperationException($"The host answered {status}: {message}")
{
    public int Status { get; } = status;
}

/// <summary>
/// The host's HTTP API (the part of the GameStream protocol that is not in moonlight-common-c):
/// server info, app list, box art, launch, resume and quit.
/// </summary>
public sealed class HostClient : IDisposable
{
    // Moonlight sends the same id from every client; the host tells clients apart by certificate.
    private const string UniqueId = "0123456789ABCDEF";

    private readonly SavedHost _host;
    private readonly X509Certificate2 _certificate;
    private readonly HttpClient _http;
    private int _httpsPort;

    public HostClient(SavedHost host, X509Certificate2 clientCertificate) : this(host, clientCertificate, TimeSpan.FromSeconds(3)) { }

    private HostClient(SavedHost host, X509Certificate2 clientCertificate, TimeSpan connectTimeout)
    {
        _host = host;
        _certificate = clientCertificate;
        X509Certificate2? pinned = host.IsPaired ? X509Certificate2.CreateFromPem(host.ServerCertificatePem) : null;
        var handler = new SocketsHttpHandler
        {
            ConnectTimeout = connectTimeout,
            SslOptions = new SslClientAuthenticationOptions
            {
                // The host closes the connection after each reply and answers a resumed TLS
                // session with an "internal error" alert, so every request does a full handshake.
                AllowTlsResume = false,
                ClientCertificates = new X509CertificateCollection { clientCertificate },
                LocalCertificateSelectionCallback = (_, _, _, _, _) => clientCertificate,
                // The host's certificate is self-signed; trust exactly the one saved when pairing.
                RemoteCertificateValidationCallback = (_, certificate, _, _) =>
                    certificate is not null && pinned is not null &&
                    certificate.GetRawCertData().AsSpan().SequenceEqual(pinned.RawData),
            },
        };
        _http = new HttpClient(handler) { Timeout = TimeSpan.FromSeconds(120) };
    }

    /// <summary>Another client for the same host, with its own time to connect.</summary>
    internal HostClient WithConnectTimeout(TimeSpan connectTimeout) => new(_host, _certificate, connectTimeout);

    public async Task<ServerInfo> GetServerInfoAsync(CancellationToken cancel = default)
    {
        // Plain HTTP first: it tells us the HTTPS port (hosts do not always use the default).
        XElement info = await GetAsync($"http://{_host.Address}:{_host.HttpPort}/serverinfo?{Identity()}", cancel);
        _httpsPort = (int?)info.Element("HttpsPort") ?? 47984;

        // Then HTTPS with our certificate: only a paired client gets PairStatus = 1 there.
        if (_host.IsPaired) info = await GetAsync($"{HttpsBase()}/serverinfo?{Identity()}", cancel);
        return new ServerInfo(
            (string?)info.Element("hostname") ?? _host.Name,
            (string?)info.Element("appversion") ?? "",
            (string?)info.Element("GfeVersion"),
            _httpsPort,
            (int?)info.Element("ServerCodecModeSupport") ?? 0,
            _host.IsPaired && ((int?)info.Element("PairStatus") ?? 0) == 1,
            (int?)info.Element("currentgame") ?? 0,
            (string?)info.Element("state") ?? "")
        { Uuid = (string?)info.Element("uniqueid") ?? "" };
    }

    public async Task<List<HostApp>> GetAppsAsync(CancellationToken cancel = default)
    {
        XElement root = await GetAsync($"{HttpsBase()}/applist?{Identity()}", cancel);
        return root.Elements("App")
            .Select(app => new HostApp((string?)app.Element("AppTitle") ?? "", (int?)app.Element("ID") ?? 0))
            .ToList();
    }

    /// <summary>The app's cover image as the host has it (PNG), or null if it has none.</summary>
    public async Task<byte[]?> GetBoxArtAsync(int appId, CancellationToken cancel = default)
    {
        try
        {
            return await _http.GetByteArrayAsync($"{HttpsBase()}/appasset?{Identity()}&appid={appId}&AssetType=2&AssetIdx=0", cancel);
        }
        catch (HttpRequestException)
        {
            return null;
        }
    }

    /// <summary>Starts (or resumes) an app and returns the RTSP session URL, if the host gave one.</summary>
    public async Task<string?> StartAsync(bool resume, int appId, int width, int height, int fps, byte[] riKey, int riKeyId,
        CancellationToken cancel = default)
    {
        const int stereo = (0x3 << 16) | 2;  // surroundAudioInfo for 2 channels, front left + right
        string query =
            $"{Identity()}&appid={appId}&mode={width}x{height}x{fps}&additionalStates=1&sops=1" +
            $"&rikey={Convert.ToHexString(riKey).ToLowerInvariant()}&rikeyid={riKeyId}" +
            $"&localAudioPlayMode=0&surroundAudioInfo={stereo}" +
            "&remoteControllersBitmap=1&gcmap=1&gcpersist=0" +
            StreamRunner.Engine.LaunchQuery();
        XElement root = await GetAsync($"{HttpsBase()}/{(resume ? "resume" : "launch")}?{query}", cancel);

        string session = (string?)root.Element(resume ? "resume" : "gamesession") ?? "0";
        if (session == "0") throw new InvalidOperationException("The host did not start the session.");
        return (string?)root.Element("sessionUrl0");
    }

    /// <summary>Quits the app running on the host.</summary>
    public async Task QuitAsync() => await GetAsync($"{HttpsBase()}/cancel?{Identity()}", default);

    private string HttpsBase() => $"https://{_host.Address}:{_httpsPort}";

    private static string Identity() => $"uniqueid={UniqueId}&uuid={Guid.NewGuid():N}";

    private async Task<XElement> GetAsync(string url, CancellationToken cancel)
    {
        string body = await _http.GetStringAsync(url, cancel);
        XElement root = XDocument.Parse(body).Root ?? throw new InvalidOperationException("Empty reply from the host.");
        int status = (int?)root.Attribute("status_code") ?? 200;
        if (status != 200)
        {
            string message = (string?)root.Attribute("status_message") ?? "no message";
            throw new HostException(status, message);
        }
        return root;
    }

    public void Dispose() => _http.Dispose();
}
