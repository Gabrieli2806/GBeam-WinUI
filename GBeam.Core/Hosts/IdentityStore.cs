using System.Security.Cryptography;
using System.Security.Cryptography.X509Certificates;
using System.Text.Json;

namespace GBeam.Core.Hosts;

public enum IdentityProblem
{
    None,

    /// <summary>The file is there but could not be read, or a new one could not be written. Nothing was changed.</summary>
    Unavailable,

    /// <summary>The file was damaged: a copy was kept and this PC has a new identity.</summary>
    Replaced,
}

/// <summary>
/// identity.json, which holds this PC's private key: losing it loses every pairing. "Not there", "could
/// not be read" and "damaged" are different things here, and only the first one creates a file freely.
/// </summary>
/// <param name="path">The file.</param>
/// <param name="import">An identity to start from (Moonlight's), or null when there is none.</param>
/// <param name="log">Gets one line per problem; never the contents.</param>
public sealed class IdentityStore(string path, Func<ClientIdentity?> import, Action<string>? log = null)
{
    private enum FileState { Good, Missing, Unreadable, Damaged }

    private ClientIdentity? _identity;

    public IdentityProblem Problem { get; private set; }

    /// <summary>True when this run wrote a new identity.</summary>
    public bool Created { get; private set; }

    /// <summary>
    /// The identity, made if this PC never had one. Null when the file cannot be read right now; the next
    /// call tries again.
    /// </summary>
    public ClientIdentity? Get()
    {
        if (_identity is not null) return _identity;
        switch (Read(out ClientIdentity? identity))
        {
            case FileState.Good:
                _identity = identity;
                Problem = IdentityProblem.None;
                break;
            case FileState.Missing:
                Create(replace: false);
                break;
            case FileState.Damaged when KeepCopy():
                if (Create(replace: true)) Problem = IdentityProblem.Replaced;
                break;
            default:
                Problem = IdentityProblem.Unavailable;
                break;
        }
        return _identity;
    }

    private FileState Read(out ClientIdentity? identity)
    {
        identity = null;
        string text;
        try
        {
            text = File.ReadAllText(path);
        }
        catch (Exception ex) when (ex is FileNotFoundException or DirectoryNotFoundException)
        {
            return FileState.Missing;
        }
        catch (Exception ex) when (ex is IOException or UnauthorizedAccessException)
        {
            Report($"Identity: the file could not be read and was left as it is ({ex.GetType().Name}).");
            return FileState.Unreadable;
        }

        try
        {
            identity = JsonSerializer.Deserialize<ClientIdentity>(text);
            if (identity is { IsValid: true })
            {
                // The key must also parse and belong to the certificate; all of it in memory.
                using X509Certificate2 parsed = X509Certificate2.CreateFromPem(identity.CertificatePem, identity.KeyPem);
                return FileState.Good;
            }
        }
        catch (Exception ex) when (ex is JsonException or CryptographicException or ArgumentException)
        {
            // Damaged, as below. The message could quote the file, so it is not logged.
        }
        identity = null;
        return FileState.Damaged;
    }

    /// <summary>Keeps the damaged file under a name nothing else uses. False: the original must not be touched.</summary>
    private bool KeepCopy()
    {
        for (int i = 1; i <= 100; i++)
        {
            string copy = path + ".corrupt" + (i == 1 ? "" : $"-{i}");
            try
            {
                if (File.Exists(copy))
                {
                    // Kept already, by an earlier try that could not go on to replace the file.
                    if (File.ReadAllBytes(copy).AsSpan().SequenceEqual(File.ReadAllBytes(path))) return true;
                    continue;
                }
                File.Copy(path, copy, overwrite: false);
                Report($"Identity: the file was damaged; a copy was kept as {Path.GetFileName(copy)}.");
                return true;
            }
            catch (Exception ex) when (ex is IOException or UnauthorizedAccessException)
            {
                Report($"Identity: the file is damaged and could not be copied, so it was left as it is ({ex.GetType().Name}).");
                return false;
            }
        }
        Report("Identity: the file is damaged and there are too many copies already; it was left as it is.");
        return false;
    }

    private bool Create(bool replace)
    {
        ClientIdentity identity = import() ?? ClientIdentity.Create();
        try
        {
            identity.Save(path, replace);
        }
        catch (Exception ex) when (ex is IOException or UnauthorizedAccessException)
        {
            Report($"Identity: a new one could not be saved ({ex.GetType().Name}).");
            Problem = IdentityProblem.Unavailable;
            return false;
        }
        _identity = identity;
        Created = true;
        Problem = IdentityProblem.None;
        return true;
    }

    private string? _lastReport;

    /// <summary>The computers page asks every few seconds; the same line is written once.</summary>
    private void Report(string line)
    {
        if (line == _lastReport) return;
        _lastReport = line;
        log?.Invoke(line);
    }
}
