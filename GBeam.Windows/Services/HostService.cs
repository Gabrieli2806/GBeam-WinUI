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

    private HostService()
    {
        DataFolder = Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.LocalApplicationData), "GBeam");
        Directory.CreateDirectory(DataFolder);
    }

    public string DataFolder { get; }

    private string IdentityPath => Path.Combine(DataFolder, "identity.json");

    public List<SavedHost> Hosts => SettingsService.Instance.Settings.Hosts;

    public bool HasIdentity => ClientIdentity.Load(IdentityPath) is not null;

    /// <summary>Runs once per launch: takes Moonlight's identity and hosts if we have none yet.</summary>
    public void Initialize()
    {
        if (!HasIdentity || Hosts.Count == 0) ImportFromMoonlight();
        // A PC without Moonlight gets an identity of its own; its hosts are paired from here.
        if (!HasIdentity)
        {
            ClientIdentity.Create().Save(IdentityPath);
            _certificate = null;
        }
    }

    /// <summary>Adds a computer by address ("192.168.1.20" or "192.168.1.20:47989") after asking it who it is.</summary>
    public async Task<SavedHost> AddAsync(string address)
    {
        string[] parts = address.Trim().Split(':');
        var host = new SavedHost { Address = parts[0], HttpPort = parts.Length > 1 && int.TryParse(parts[1], out int port) ? port : 47989 };
        using HostClient client = CreateClient(host) ?? throw new InvalidOperationException("This PC has no identity.");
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
        ClientIdentity identity = ClientIdentity.Load(IdentityPath) ?? throw new InvalidOperationException("This PC has no identity.");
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

    /// <summary>Copies Moonlight's identity (if we have none) and any host we do not know. Returns how many hosts were added or updated.</summary>
    public int ImportFromMoonlight()
    {
        try
        {
            if (!HasIdentity)
            {
                ClientIdentity? identity = ClientIdentity.ReadFromMoonlight();
                if (identity is null) return 0;
                identity.Save(IdentityPath);
                _certificate = null;
            }

            int changed = 0;
            foreach (SavedHost imported in ClientIdentity.ReadHostsFromMoonlight())
            {
                SavedHost? known = Hosts.FirstOrDefault(h =>
                    (h.Uuid.Length > 0 && h.Uuid == imported.Uuid) || h.Name.Equals(imported.Name, StringComparison.OrdinalIgnoreCase));
                if (known is null)
                {
                    Hosts.Add(imported);
                    changed++;
                }
                else if (!known.IsPaired && imported.IsPaired)
                {
                    known.ServerCertificatePem = imported.ServerCertificatePem;
                    known.Address = imported.Address;
                    known.HttpPort = imported.HttpPort;
                    changed++;
                }
            }
            if (changed > 0) SettingsService.Instance.Save();
            return changed;
        }
        catch (Exception ex)
        {
            App.Log($"Moonlight import failed: {ex.Message}");
            return 0;
        }
    }

    public void Remove(SavedHost host)
    {
        Hosts.Remove(host);
        SettingsService.Instance.Save();
    }

    /// <summary>A client for the host's HTTP API, or null when this PC has no identity yet.</summary>
    public HostClient? CreateClient(SavedHost host)
    {
        _certificate ??= ClientIdentity.Load(IdentityPath)?.ToCertificate();
        return _certificate is null ? null : new HostClient(host, _certificate);
    }
}
