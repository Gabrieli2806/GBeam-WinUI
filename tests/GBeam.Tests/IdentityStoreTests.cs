using GBeam.Core.Hosts;

namespace GBeam.Tests;

public sealed class IdentityStoreTests : IDisposable
{
    private readonly string _folder = Directory.CreateTempSubdirectory("gbeam-tests-").FullName;
    private readonly List<string> _log = [];
    private int _imports;

    private string FilePath => Path.Combine(_folder, "identity.json");

    public void Dispose() => Directory.Delete(_folder, recursive: true);

    private IdentityStore Open() => new(FilePath, () => { _imports++; return null; }, _log.Add);

    private string[] Files() => [.. Directory.GetFiles(_folder).Select(f => Path.GetFileName(f)!).Order()];

    [Fact]
    public void A_first_run_creates_one_and_the_next_run_reads_it()
    {
        IdentityStore first = Open();
        string pem = first.Get()!.CertificatePem;
        Assert.True(first.Created);
        Assert.Equal(1, _imports);

        IdentityStore second = Open();
        Assert.Equal(pem, second.Get()!.CertificatePem);
        Assert.False(second.Created);
        Assert.Equal(1, _imports);
        Assert.Equal(["identity.json"], Files());
    }

    [Fact]
    public void A_locked_file_is_not_touched_and_is_read_once_it_is_free()
    {
        string pem = Open().Get()!.CertificatePem;
        byte[] before = File.ReadAllBytes(FilePath);
        _imports = 0;

        IdentityStore store = Open();
        using (new FileStream(FilePath, FileMode.Open, FileAccess.Read, FileShare.None))
        {
            Assert.Null(store.Get());
            Assert.Null(store.Get());
            Assert.Equal(IdentityProblem.Unavailable, store.Problem);
            Assert.Equal(0, _imports);
            Assert.Single(_log);
        }
        Assert.Equal(before, File.ReadAllBytes(FilePath));
        Assert.Equal(["identity.json"], Files());

        Assert.Equal(pem, store.Get()!.CertificatePem);
        Assert.Equal(IdentityProblem.None, store.Problem);
    }

    /// <summary>Readable but not replaceable, which is how a lock that lets others read would lose the file.</summary>
    [Fact]
    public void A_damaged_file_that_cannot_be_replaced_stays()
    {
        File.WriteAllText(FilePath, "{ damaged");
        IdentityStore store = Open();
        using (new FileStream(FilePath, FileMode.Open, FileAccess.Read, FileShare.Read))
        {
            for (int i = 0; i < 5; i++) Assert.Null(store.Get());  // the computers page asks every few seconds
        }
        Assert.Equal(IdentityProblem.Unavailable, store.Problem);
        Assert.Equal("{ damaged", File.ReadAllText(FilePath));
        Assert.Equal(["identity.json", "identity.json.corrupt"], Files());

        Assert.NotNull(store.Get());  // free again
        Assert.Equal(IdentityProblem.Replaced, store.Problem);
        Assert.Equal(["identity.json", "identity.json.corrupt"], Files());
    }

    [Theory]
    [InlineData("")]
    [InlineData("{ \"CertificatePem\": \"-----BEGIN CERT")]
    [InlineData("{ \"CertificatePem\": \"-----BEGIN CERTIFICATE-----\", \"KeyPem\": \"-----BEGIN PRIVATE KEY-----\" }")]
    public void A_damaged_file_is_copied_before_a_new_one_is_made(string damaged)
    {
        File.WriteAllText(FilePath, damaged);
        File.WriteAllText(FilePath + ".corrupt", "an older one");

        IdentityStore store = Open();
        Assert.NotNull(store.Get());
        Assert.Equal(IdentityProblem.Replaced, store.Problem);
        Assert.Equal("an older one", File.ReadAllText(FilePath + ".corrupt"));
        Assert.Equal(damaged, File.ReadAllText(FilePath + ".corrupt-2"));
        Assert.NotNull(Open().Get());
    }

    [Fact]
    public void The_log_never_quotes_the_file()
    {
        File.WriteAllText(FilePath, "{ \"KeyPem\": \"SECRETSECRET\", oops");
        Open().Get();
        Assert.DoesNotContain(_log, line => line.Contains("SECRET"));
    }
}
