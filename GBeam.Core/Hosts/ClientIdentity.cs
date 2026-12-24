using System.Security.Cryptography;
using System.Security.Cryptography.X509Certificates;
using System.Text.Json;
using Microsoft.Win32;

namespace GBeam.Core.Hosts;

/// <summary>
/// The certificate and key this PC presents to hosts. GBeam keeps its own copy in its data folder;
/// the first copy comes from the Moonlight installed here, so hosts paired with Moonlight accept
/// GBeam without pairing again. Moonlight's settings are only ever read.
/// </summary>
public sealed class ClientIdentity
{
    private const string MoonlightKey = @"Software\Moonlight Game Streaming Project\Moonlight";

    public string CertificatePem { get; set; } = "";

    public string KeyPem { get; set; } = "";

    public bool IsValid => CertificatePem.Contains("BEGIN CERTIFICATE") && KeyPem.Contains("PRIVATE KEY");

    /// <summary>The certificate with its private key, ready to present over TLS.</summary>
    public X509Certificate2 ToCertificate()
    {
        using var ephemeral = X509Certificate2.CreateFromPem(CertificatePem, KeyPem);
        // Windows TLS cannot use a key that only lives in memory; a PKCS#12 round trip fixes that.
        return X509CertificateLoader.LoadPkcs12(ephemeral.Export(X509ContentType.Pkcs12), null);
    }

    /// <summary>A brand new identity, for a PC that never had Moonlight. Hosts need pairing with it.</summary>
    public static ClientIdentity Create()
    {
        using RSA key = RSA.Create(2048);
        var request = new CertificateRequest("CN=NVIDIA GameStream Client", key, HashAlgorithmName.SHA256, RSASignaturePadding.Pkcs1);
        using X509Certificate2 certificate = request.CreateSelfSigned(DateTimeOffset.UtcNow.AddDays(-1), DateTimeOffset.UtcNow.AddYears(20));
        return new ClientIdentity
        {
            CertificatePem = certificate.ExportCertificatePem() + "\n",
            KeyPem = key.ExportPkcs8PrivateKeyPem() + "\n",
        };
    }

    /// <summary>Writes the file whole or not at all. Reading it back is <see cref="IdentityStore"/>'s job.</summary>
    /// <param name="overwrite">False fails with an IOException when there is a file already.</param>
    internal void Save(string path, bool overwrite)
    {
        string temp = path + ".tmp";
        try
        {
            File.WriteAllText(temp, JsonSerializer.Serialize(this));
            File.Move(temp, path, overwrite);
        }
        catch
        {
            try { File.Delete(temp); } catch (Exception ex) when (ex is IOException or UnauthorizedAccessException) { }
            throw;
        }
    }

    /// <summary>Moonlight's identity, or null when Moonlight is not installed or never ran.</summary>
    public static ClientIdentity? ReadFromMoonlight()
    {
        using var key = Registry.CurrentUser.OpenSubKey(MoonlightKey);
        if (key is null) return null;
        var identity = new ClientIdentity
        {
            CertificatePem = Unwrap(key.GetValue("certificate") as string),
            KeyPem = Unwrap(key.GetValue("key") as string),
        };
        return identity.IsValid ? identity : null;
    }

    /// <summary>The hosts Moonlight knows. Only those with a saved certificate are paired.</summary>
    public static List<SavedHost> ReadHostsFromMoonlight()
    {
        var hosts = new List<SavedHost>();
        using var key = Registry.CurrentUser.OpenSubKey(MoonlightKey + @"\hosts");
        if (key is null) return hosts;

        foreach (string name in key.GetSubKeyNames())
        {
            using var host = key.OpenSubKey(name);
            if (host is null) continue;

            string manual = host.GetValue("manualaddress") as string ?? "";
            string local = host.GetValue("localaddress") as string ?? "";
            bool useManual = manual.Length > 0;
            int port = Convert.ToInt32(host.GetValue(useManual ? "manualport" : "localport") ?? 47989);
            string pem = Unwrap(host.GetValue("srvcert") as string);

            bool paired = false;
            try
            {
                if (pem.Contains("BEGIN CERTIFICATE"))
                {
                    using var parsed = X509Certificate2.CreateFromPem(pem);
                    paired = true;
                }
            }
            catch (Exception)
            {
                // An empty or truncated certificate means "not paired".
            }

            hosts.Add(new SavedHost
            {
                Name = host.GetValue("hostname") as string ?? name,
                Uuid = host.GetValue("uuid") as string ?? "",
                Address = useManual ? manual : local,
                HttpPort = port == 0 ? 47989 : port,
                ServerCertificatePem = paired ? pem : "",
            });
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
