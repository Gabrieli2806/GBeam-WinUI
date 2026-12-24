using System.Security.Cryptography.X509Certificates;

namespace GBeam.Windows.Services;

/// <summary>
/// The computers GBeam knows and the identity it presents to them. Both start as a copy of what
/// the Moonlight installed on this PC has, so nothing needs pairing again.
/// </summary>
public sealed class HostService
{
    public static HostService Instance { get; } = new();

    private X509Certificate2? _certificate;

    /// <summary>%LOCALAPPDATA%\GBeam, created by AppInfo.Initialize; identity.json and the stream sessions live here.</summary>
    public string DataFolder => AppInfo.DataFolder;

    private IdentityStore? _identityStore;

    private IdentityStore Identity => _identityStore ??=
        new IdentityStore(Path.Combine(DataFolder, "identity.json"), ReadMoonlightIdentity, AppLog.Write);

    public List<SavedHost> Hosts => SettingsService.Instance.Settings.Hosts;

    /// <summary>What is wrong with this PC's identity, for the Computers page to say.</summary>
    public IdentityProblem IdentityProblem => Identity.Problem;

    /// <summary>
    /// Runs once per launch. A PC without an identity takes Moonlight's, or gets one of its own; one that
    /// is there but cannot be read is left alone and tried again when it is needed.
    /// </summary>
    public void Initialize()
    {
        Identity.Get();
        if (Identity.Created || Hosts.Count == 0) ImportFromMoonlight();
    }

    private static ClientIdentity? ReadMoonlightIdentity()
    {
        try
        {
            return ClientIdentity.ReadFromMoonlight();
        }
        catch (Exception ex)
        {
            AppLog.Write($"Moonlight identity not read: {ex.GetType().Name}");
            return null;
        }
    }

    private string IdentityError() =>
        Loc.Get(IdentityProblem == IdentityProblem.Unavailable ? "IdentityUnavailable" : "ErrorNoIdentity");

    /// <summary>Adds a computer by address ("192.168.1.20" or "192.168.1.20:47989") after asking it who it is.</summary>
    public async Task<SavedHost> AddAsync(string address)
    {
        string[] parts = address.Trim().Split(':');
        var host = new SavedHost { Address = parts[0], HttpPort = parts.Length > 1 && int.TryParse(parts[1], out int port) ? port : 47989 };
        using HostClient client = CreateClient(host) ?? throw new InvalidOperationException(IdentityError());
        using var timeout = new CancellationTokenSource(TimeSpan.FromSeconds(5));
        ServerInfo info = await client.GetServerInfoAsync(timeout.Token);
        host.Name = info.HostName;
        host.Uuid = info.Uuid;

        SavedHost? known = Hosts.FirstOrDefault(h => h.Uuid.Length > 0 && h.Uuid == host.Uuid);
        if (known is not null)
        {
            // Same computer at a new address: keep its pairing.
            known.Address = host.Address;
            known.HttpPort = host.HttpPort;
            known.Name = host.Name;
            host = known;
        }
        else
        {
            Hosts.Add(host);
        }
        SettingsService.Instance.Save();
        return host;
    }

    public string NewPin() => Pairing.NewPin();

    /// <summary>Runs the PIN pairing with a computer and, if it works, remembers its certificate.</summary>
    public async Task<PairResult> PairAsync(SavedHost host, string pin, CancellationToken cancel)
    {
        ClientIdentity identity = Identity.Get() ?? throw new InvalidOperationException(IdentityError());
        ServerInfo info;
        using (HostClient client = CreateClient(host)!)
        {
            using var timeout = CancellationTokenSource.CreateLinkedTokenSource(cancel);
            timeout.CancelAfter(TimeSpan.FromSeconds(5));
            info = await client.GetServerInfoAsync(timeout.Token);
        }
        PairResult result = await Pairing.PairAsync(host, identity, pin, info.AppVersion, info.HttpsPort, cancel);
        if (result.Outcome == PairOutcome.Paired)
        {
            host.ServerCertificatePem = result.ServerCertificatePem;
            if (info.Uuid.Length > 0) host.Uuid = info.Uuid;
            SettingsService.Instance.Save();
        }
        return result;
    }

    /// <summary>Takes Moonlight's computers: new ones, new pairings and new addresses. Returns how many were added or updated.</summary>
    public int ImportFromMoonlight()
    {
        try
        {
            int changed = HostImport.Merge(Hosts, ClientIdentity.ReadHostsFromMoonlight());
            if (changed > 0) SettingsService.Instance.Save();
            return changed;
        }
        catch (Exception ex)
        {
            AppLog.Write($"Moonlight import failed: {ex.Message}");
            return 0;
        }
    }

    public void Remove(SavedHost host)
    {
        Hosts.Remove(host);
        SettingsService.Instance.Save();
    }

    /// <summary>A client for the host's HTTP API, or null when this PC's identity cannot be read.</summary>
    public HostClient? CreateClient(SavedHost host)
    {
        _certificate ??= Identity.Get()?.ToCertificate();
        return _certificate is null ? null : new HostClient(host, _certificate);
    }
}
