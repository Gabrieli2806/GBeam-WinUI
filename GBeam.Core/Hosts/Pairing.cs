using System.Formats.Asn1;
using System.Net.Security;
using System.Security.Cryptography;
using System.Security.Cryptography.X509Certificates;
using System.Text;
using System.Xml.Linq;

namespace GBeam.Core.Hosts;

public enum PairOutcome
{
    Paired,
    WrongPin,
    /// <summary>The host is already in the middle of pairing with someone (or with an earlier try).</summary>
    Busy,
    Cancelled,
    Failed,
}

public sealed record PairResult(PairOutcome Outcome, string ServerCertificatePem = "", string Detail = "");

/// <summary>
/// The GameStream pairing handshake, as Moonlight does it: this PC shows a PIN, the user types it on
/// the host, and both sides prove they know it without sending it. At the end each side holds the
/// other's certificate, which is what later connections trust.
/// </summary>
public static class Pairing
{
    private const string UniqueId = "0123456789ABCDEF";

    public static string NewPin() => RandomNumberGenerator.GetInt32(10000).ToString("D4");

    /// <param name="appVersion">The host's appversion from /serverinfo: it decides the hash in use.</param>
    public static async Task<PairResult> PairAsync(
        SavedHost host, ClientIdentity identity, string pin, string appVersion, int httpsPort, CancellationToken cancel)
    {
        // Step 1 only answers once the PIN has been typed on the host, so no timeout of our own.
        using var http = new HttpClient { Timeout = Timeout.InfiniteTimeSpan };
        string device = Uri.EscapeDataString(Environment.MachineName);
        string Url(string query) =>
            $"http://{host.Address}:{host.HttpPort}/pair?uniqueid={UniqueId}&uuid={Guid.NewGuid():N}&devicename={device}&updateState=1&{query}";

        try
        {
            using X509Certificate2 clientCertificate = identity.ToCertificate();
            using RSA clientKey = RSA.Create();
            clientKey.ImportFromPem(identity.KeyPem);

            // Hosts from generation 7 on (every Sunshine, Apollo and Vibepollo) use SHA-256.
            bool sha256 = !int.TryParse(appVersion.Split('.')[0], out int major) || major >= 7;
            int hashLength = sha256 ? 32 : 20;
            byte[] Hash(byte[] data) => sha256 ? SHA256.HashData(data) : SHA1.HashData(data);

            byte[] salt = RandomNumberGenerator.GetBytes(16);
            byte[] aesKey = Hash([.. salt, .. Encoding.ASCII.GetBytes(pin)])[..16];
            using Aes aes = Aes.Create();
            aes.Key = aesKey;

            // 1. Send our certificate; the host answers with its own after the PIN is entered there.
            string certificateHex = Convert.ToHexString(Encoding.ASCII.GetBytes(identity.CertificatePem));
            XElement reply = await GetAsync(http, Url($"phrase=getservercert&salt={Convert.ToHexString(salt)}&clientcert={certificateHex}"), cancel);
            if (!IsPaired(reply)) return new PairResult(PairOutcome.Failed, Detail: "The host refused to start pairing.");
            string? plainCertificate = (string?)reply.Element("plaincert");
            if (string.IsNullOrEmpty(plainCertificate)) return new PairResult(PairOutcome.Busy);
            string serverPem = Encoding.ASCII.GetString(Convert.FromHexString(plainCertificate));
            using X509Certificate2 serverCertificate = X509Certificate2.CreateFromPem(serverPem);

            // 2. Challenge the host with a random value encrypted under the PIN-derived key.
            byte[] challenge = RandomNumberGenerator.GetBytes(16);
            reply = await GetAsync(http, Url($"clientchallenge={Convert.ToHexString(aes.EncryptEcb(challenge, PaddingMode.None))}"), cancel);
            if (!IsPaired(reply)) return await FailAsync(http, host, PairOutcome.Failed, "The host rejected the challenge.");
            byte[] challengeReply = aes.DecryptEcb(Convert.FromHexString((string?)reply.Element("challengeresponse") ?? ""), PaddingMode.None);
            if (challengeReply.Length < hashLength + 16) return await FailAsync(http, host, PairOutcome.Failed, "Short challenge reply.");
            byte[] serverHash = challengeReply[..hashLength];
            byte[] serverChallenge = challengeReply[hashLength..(hashLength + 16)];

            // 3. Answer the host's challenge with a hash that binds our certificate and a secret.
            byte[] clientSecret = RandomNumberGenerator.GetBytes(16);
            byte[] answer = Hash([.. serverChallenge, .. SignatureOf(clientCertificate), .. clientSecret]);
            Array.Resize(ref answer, 32);
            reply = await GetAsync(http, Url($"serverchallengeresp={Convert.ToHexString(aes.EncryptEcb(answer, PaddingMode.None))}"), cancel);
            if (!IsPaired(reply)) return await FailAsync(http, host, PairOutcome.Failed, "The host rejected our answer.");
            byte[] pairingSecret = Convert.FromHexString((string?)reply.Element("pairingsecret") ?? "");
            if (pairingSecret.Length <= 16) return await FailAsync(http, host, PairOutcome.Failed, "Short pairing secret.");
            byte[] serverSecret = pairingSecret[..16];
            byte[] serverSignature = pairingSecret[16..];

            // The secret must be signed by the certificate we were just given: otherwise someone sits in between.
            using RSA? serverKey = serverCertificate.GetRSAPublicKey();
            if (serverKey is null || !serverKey.VerifyData(serverSecret, serverSignature, HashAlgorithmName.SHA256, RSASignaturePadding.Pkcs1))
                return await FailAsync(http, host, PairOutcome.Failed, "The host's signature does not match its certificate.");

            // And the host's first reply only matches if it used the same PIN as we did.
            byte[] expected = Hash([.. challenge, .. SignatureOf(serverCertificate), .. serverSecret]);
            if (!CryptographicOperations.FixedTimeEquals(expected, serverHash))
                return await FailAsync(http, host, PairOutcome.WrongPin, "");

            // 4. Give the host our secret, signed with our key.
            byte[] signedSecret = [.. clientSecret, .. clientKey.SignData(clientSecret, HashAlgorithmName.SHA256, RSASignaturePadding.Pkcs1)];
            reply = await GetAsync(http, Url($"clientpairingsecret={Convert.ToHexString(signedSecret)}"), cancel);
            if (!IsPaired(reply)) return await FailAsync(http, host, PairOutcome.Failed, "The host rejected our secret.");

            // 5. Confirm over HTTPS, now authenticated with both certificates.
            using var secure = new HttpClient(new SocketsHttpHandler
            {
                ConnectTimeout = TimeSpan.FromSeconds(5),
                SslOptions = new SslClientAuthenticationOptions
                {
                    AllowTlsResume = false,
                    ClientCertificates = new X509CertificateCollection { clientCertificate },
                    LocalCertificateSelectionCallback = (_, _, _, _, _) => clientCertificate,
                    RemoteCertificateValidationCallback = (_, certificate, _, _) =>
                        certificate is not null && certificate.GetRawCertData().AsSpan().SequenceEqual(serverCertificate.RawData),
                },
            })
            { Timeout = TimeSpan.FromSeconds(15) };
            reply = await GetAsync(secure,
                $"https://{host.Address}:{httpsPort}/pair?uniqueid={UniqueId}&uuid={Guid.NewGuid():N}&devicename={device}&updateState=1&phrase=pairchallenge", cancel);
            if (!IsPaired(reply)) return await FailAsync(http, host, PairOutcome.Failed, "The final confirmation failed.");

            return new PairResult(PairOutcome.Paired, serverPem);
        }
        catch (OperationCanceledException)
        {
            await FailAsync(http, host, PairOutcome.Cancelled, "");
            return new PairResult(PairOutcome.Cancelled);
        }
        catch (Exception ex)
        {
            return await FailAsync(http, host, PairOutcome.Failed, ex.Message);
        }
    }

    private static bool IsPaired(XElement reply) => (string?)reply.Element("paired") == "1";

    /// <summary>Tells the host to forget the half-done pairing, so the next try starts clean.</summary>
    private static async Task<PairResult> FailAsync(HttpClient http, SavedHost host, PairOutcome outcome, string detail)
    {
        try
        {
            using var timeout = new CancellationTokenSource(TimeSpan.FromSeconds(3));
            await http.GetStringAsync($"http://{host.Address}:{host.HttpPort}/unpair?uniqueid={UniqueId}&uuid={Guid.NewGuid():N}", timeout.Token);
        }
        catch (Exception)
        {
            // Best effort: the host also drops a stale pairing by itself.
        }
        return new PairResult(outcome, Detail: detail);
    }

    private static async Task<XElement> GetAsync(HttpClient http, string url, CancellationToken cancel)
    {
        string body = await http.GetStringAsync(url, cancel);
        XElement root = XDocument.Parse(body).Root ?? throw new InvalidOperationException("Empty reply from the host.");
        int status = (int?)root.Attribute("status_code") ?? 200;
        if (status != 200)
            throw new InvalidOperationException($"The host answered {status}: {(string?)root.Attribute("status_message") ?? "no message"}");
        return root;
    }

    /// <summary>The raw signature of a certificate: the last field of its outer sequence.</summary>
    private static byte[] SignatureOf(X509Certificate2 certificate)
    {
        var reader = new AsnReader(certificate.RawData, AsnEncodingRules.DER);
        AsnReader sequence = reader.ReadSequence();
        sequence.ReadEncodedValue();  // the signed part
        sequence.ReadEncodedValue();  // the signature algorithm
        return sequence.ReadBitString(out _);
    }
}
