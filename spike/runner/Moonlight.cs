using System.Security.Cryptography.X509Certificates;
using Microsoft.Win32;

namespace GBeam.Spike;

/// <summary>A host Moonlight already knows, as saved in its settings.</summary>
internal sealed record SavedHost(string Name, string Uuid, string Address, int HttpPort, X509Certificate2? ServerCertificate)
{
    /// <summary>Moonlight only stores a real server certificate once pairing finished.</summary>
    public bool IsPaired => ServerCertificate is not null;
}

/// <summary>
/// Reads the identity and the paired hosts of the Moonlight installed on this PC, so the same
/// hosts accept us without pairing again. Read-only: nothing in Moonlight's settings is changed.
/// </summary>
internal static class MoonlightStore
{
    private const string KeyPath = @"Software\Moonlight Game Streaming Project\Moonlight";

    /// <summary>The client certificate with its private key, ready to present over TLS.</summary>
    public static X509Certificate2 LoadClientCertificate()
    {
        using var key = Registry.CurrentUser.OpenSubKey(KeyPath)
            ?? throw new InvalidOperationException("Moonlight has no settings for this user; nothing to reuse.");
        string certificatePem = Unwrap(key.GetValue("certificate") as string);
        string keyPem = Unwrap(key.GetValue("key") as string);
        if (certificatePem.Length == 0 || keyPem.Length == 0)
            throw new InvalidOperationException("Moonlight has not created its client certificate yet.");

        using var ephemeral = X509Certificate2.CreateFromPem(certificatePem, keyPem);
        // Windows TLS cannot use a key that only lives in memory; a PKCS#12 round trip fixes that.
        return X509CertificateLoader.LoadPkcs12(ephemeral.Export(X509ContentType.Pkcs12), null);
    }

    public static List<SavedHost> LoadHosts()
    {
        var hosts = new List<SavedHost>();
        using var key = Registry.CurrentUser.OpenSubKey(KeyPath + @"\hosts");
        if (key is null) return hosts;

        foreach (string name in key.GetSubKeyNames())
        {
            using var host = key.OpenSubKey(name);
            if (host is null) continue;

            string manual = host.GetValue("manualaddress") as string ?? "";
            string local = host.GetValue("localaddress") as string ?? "";
            bool useManual = manual.Length > 0;
            int port = Convert.ToInt32(host.GetValue(useManual ? "manualport" : "localport") ?? 47989);

            X509Certificate2? serverCertificate = null;
            try
            {
                string pem = Unwrap(host.GetValue("srvcert") as string);
                if (pem.Contains("BEGIN CERTIFICATE")) serverCertificate = X509Certificate2.CreateFromPem(pem);
            }
            catch (Exception)
            {
                // An empty or truncated certificate means "not paired".
            }

            hosts.Add(new SavedHost(
                host.GetValue("hostname") as string ?? name,
                host.GetValue("uuid") as string ?? "",
                useManual ? manual : local,
                port == 0 ? 47989 : port,
                serverCertificate));
        }
        return hosts;
    }

    /// <summary>Qt stores byte arrays in the registry as "@ByteArray(...)".</summary>
    private static string Unwrap(string? value)
    {
        if (string.IsNullOrEmpty(value)) return "";
        value = value.TrimEnd('\0');
        const string prefix = "@ByteArray(";
        return value.StartsWith(prefix, StringComparison.Ordinal) && value.EndsWith(')')
            ? value[prefix.Length..^1]
            : value;
    }
}
