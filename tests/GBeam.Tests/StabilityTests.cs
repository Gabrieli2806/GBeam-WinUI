using System.Diagnostics;
using System.Runtime.CompilerServices;
using System.Text.RegularExpressions;
using GBeam.Core.Engine;
using GBeam.Core.Hosts;

namespace GBeam.Tests;

[Collection("StreamRunner.Engine")]
public sealed class HostResumerTests : IDisposable
{
    private readonly FakeHost _host = new();
    private readonly List<string> _log = [];

    private readonly IStreamEngine _before = StreamRunner.Engine;

    public HostResumerTests() => StreamRunner.Engine = new FakeEngine();

    public void Dispose()
    {
        StreamRunner.Engine = _before;
        _host.Dispose();
    }

    private HostResumer Resumer(int app, Task<int>? running = null) =>
        new(_host.Client(_host.Saved()), app, running ?? Task.FromResult(app), 1920, 1080, 60, _log.Add);

    [Fact]
    public void Resumes_the_app_that_is_still_open_with_a_new_key()
    {
        _host.CurrentGame = 7;
        using HostResumer resumer = Resumer(7);
        ResumeAnswer first = resumer.Resume(), second = resumer.Resume();
        Assert.Equal((ResumeOutcome.Ready, "rtsp://127.0.0.1:2"), (first.Outcome, first.SessionUrl));
        Assert.NotEqual(first.RiKey, second.RiKey);
        Assert.Equal(2, _host.Resumes.Count);
        Assert.Contains($"rikey={Convert.ToHexString(first.RiKey!).ToLowerInvariant()}&rikeyid={first.RiKeyId}&", _host.Resumes.First());
    }

    [Theory]
    [InlineData(0)]
    [InlineData(9)]
    public void Says_that_the_app_is_gone_and_asks_for_nothing(int running)
    {
        _host.CurrentGame = running;
        using HostResumer resumer = Resumer(7);
        Assert.Equal(ResumeOutcome.AppGone, resumer.Resume().Outcome);
        Assert.Empty(_host.Resumes);
    }

    [Fact]
    public void An_entry_that_stands_for_another_app_resumes_that_one()
    {
        _host.CurrentGame = 9;
        using HostResumer resumer = Resumer(7, Task.FromResult(9));
        Assert.Equal(ResumeOutcome.Ready, resumer.Resume().Outcome);
        Assert.Contains("appid=9&", _host.Resumes.Single());
    }

    [Fact]
    public void Without_the_running_app_it_goes_by_the_one_asked_for()
    {
        _host.CurrentGame = 7;
        using HostResumer resumer = Resumer(7, new TaskCompletionSource<int>().Task);
        Assert.Equal(ResumeOutcome.Ready, resumer.Resume().Outcome);
    }

    [Fact]
    public void A_refusal_or_silence_is_not_the_end_and_the_log_has_no_address()
    {
        _host.CurrentGame = 7;
        _host.ResumeStatus = 503;
        using HostResumer resumer = Resumer(7);
        Assert.Equal(ResumeOutcome.NotNow, resumer.Resume().Outcome);
        _host.Dispose();
        Assert.Equal(ResumeOutcome.NotNow, resumer.Resume().Outcome);
        Assert.Equal(["Resume: HostException 503", "Resume: HttpRequestException"], _log);
    }

    [Fact]
    public async Task Giving_up_ends_the_call_that_is_running_and_the_next_ones()
    {
        _host.CurrentGame = 7;
        _host.InfoDelay = TimeSpan.FromSeconds(8);
        using HostResumer resumer = Resumer(7);
        Task<ResumeAnswer> call = Task.Run(resumer.Resume);
        await Task.Delay(200);
        var clock = Stopwatch.StartNew();
        resumer.GiveUp();
        resumer.GiveUp();
        Assert.Equal(ResumeOutcome.NotNow, (await call).Outcome);
        Assert.Equal(ResumeOutcome.NotNow, resumer.Resume().Outcome);
        Assert.True(clock.Elapsed < TimeSpan.FromSeconds(3), $"took {clock.Elapsed}");
        Assert.Empty(_host.Resumes);
    }
}

public unsafe class EngineContractTests
{
    private sealed class Fake(ResumeAnswer? answer) : IResumer
    {
        public int GivenUp;
        public ResumeAnswer Resume() => answer ?? throw new IOException();
        public void GiveUp() => GivenUp++;
    }

    private static int Call(ResumeAnswer? answer, EngineNative.Session* session) => NativeStreamEngine.Resume(new Fake(answer), session);

    [Fact]
    public void The_structures_have_the_size_the_engine_checks()
    {
        Assert.Equal(168, sizeof(EngineNative.StartParams));
        Assert.Equal(276, sizeof(EngineNative.Session));
    }

    [Fact]
    public void There_is_a_text_for_every_GB_TEXT()
    {
        string header = File.ReadAllText(Path.Combine(Here(), "..", "..", "GBeam.Engine", "engine.h"));
        string names = Regex.Match(header, @"enum GbText \{(.*?)\}", RegexOptions.Singleline).Groups[1].Value;
        Assert.Equal(Regex.Count(names, @"GB_TEXT_\w+") - 1, EngineTexts.All.Count);  // less GB_TEXT_COUNT
        Assert.Equal(EngineTexts.All.Count, EngineTexts.All.Select(t => t.Key).Distinct().Count());
    }

    [Fact]
    public void The_answer_reaches_the_engine_whole()
    {
        EngineNative.Session session;
        for (int i = 0; i < 256; i++) session.RtspSessionUrl[i] = 0xFF;
        byte[] key = [.. Enumerable.Range(1, 16).Select(i => (byte)i)];
        Assert.Equal(0, Call(new ResumeAnswer(ResumeOutcome.Ready, "rtsp://h:1", key, 42), &session));
        Assert.Equal("rtsp://h:1", System.Runtime.InteropServices.Marshal.PtrToStringUTF8((nint)session.RtspSessionUrl));
        Assert.Equal((1, 16, 42), (session.RiKey[0], session.RiKey[15], session.RiKeyId));
    }

    [Fact]
    public void Nothing_is_thrown_into_the_engine()
    {
        EngineNative.Session session;
        Assert.Equal(StreamResult.AppGone, Call(new ResumeAnswer(ResumeOutcome.AppGone), &session));
        Assert.Equal(1, Call(new ResumeAnswer(ResumeOutcome.NotNow), &session));
        Assert.Equal(1, Call(null, &session));
        Assert.Equal(1, Call(new ResumeAnswer(ResumeOutcome.Ready, new string('a', 300), new byte[16]), &session));
        var fake = new Fake(null);
        Assert.Equal(0, NativeStreamEngine.Resume(fake, null));
        Assert.Equal(1, fake.GivenUp);
    }

    private static string Here([CallerFilePath] string file = "") => Path.GetDirectoryName(file)!;
}

public class ConnectStageTests
{
    [Theory]
    [InlineData(0, ConnectStage.None, 0)]
    [InlineData(2, ConnectStage.Address, 0)]
    [InlineData(4, ConnectStage.Handshake, 48010)]
    [InlineData(8, ConnectStage.Control, 47999)]
    [InlineData(9, ConnectStage.Video, 47998)]
    [InlineData(10, ConnectStage.Audio, 48000)]
    [InlineData(11, ConnectStage.Other, 0)]
    public void Names_the_step_and_its_port(int stage, ConnectStage expected, int port)
    {
        Assert.Equal(expected, ConnectStages.From(stage));
        Assert.Equal(port, ConnectStages.Port(expected, 47989));
        Assert.Equal(port == 0 ? 0 : port + 1000, ConnectStages.Port(expected, 48989));
    }
}

public sealed class SessionFoldersTests : IDisposable
{
    private readonly string _root = Directory.CreateTempSubdirectory("gbeam-tests-").FullName;

    public void Dispose() => Directory.Delete(_root, recursive: true);

    private string Session(string name, int bytes, string file = "frames.csv")
    {
        string folder = Directory.CreateDirectory(Path.Combine(_root, name)).FullName;
        File.WriteAllBytes(Path.Combine(folder, file), new byte[bytes]);
        return folder;
    }

    private string[] Left() => [.. Directory.GetDirectories(_root).Select(d => Path.GetFileName(d)!).Order(StringComparer.Ordinal)];

    [Fact]
    public void Deletes_the_oldest_until_the_rest_fit()
    {
        Session("20260101-000000-A", 40);
        Session("20260301-000000-C", 40);
        Session("20260201-000000-B", 40);
        Assert.Equal(0, SessionFolders.Trim(_root, 120));
        Assert.Equal(1, SessionFolders.Trim(_root, 119));
        Assert.Equal(["20260201-000000-B", "20260301-000000-C"], Left());
    }

    [Fact]
    public void The_newest_stays_however_big()
    {
        Session("20260101-000000-A", 10);
        Session("20260301-000000-C", 500);
        Assert.Equal(1, SessionFolders.Trim(_root, 100));
        Assert.Equal(["20260301-000000-C"], Left());
    }

    [Fact]
    public void Only_what_GBeam_wrote_is_deleted()
    {
        Session("20260501-000000-New", 500);
        Session("Mine", 500);
        Session("2026-notes", 500);
        string mixed = Session("20260101-000000-A", 500);
        File.WriteAllText(Path.Combine(mixed, "notes.txt"), "mine");
        Directory.CreateDirectory(Path.Combine(mixed, "clips"));
        SessionFolders.Trim(_root, 1);
        Assert.Equal(["2026-notes", "20260101-000000-A", "20260501-000000-New", "Mine"], Left());
        Assert.False(File.Exists(Path.Combine(mixed, "frames.csv")));
        Assert.Equal("mine", File.ReadAllText(Path.Combine(mixed, "notes.txt")));
        Assert.True(Directory.Exists(Path.Combine(mixed, "clips")));
    }

    [Fact]
    public void One_that_is_open_waits_for_the_next_time()
    {
        Session("20260501-000000-New", 500);
        string old = Session("20260101-000000-A", 500);
        using (File.Open(Path.Combine(old, "frames.csv"), FileMode.Open, FileAccess.Read, FileShare.Read))
            Assert.Equal(0, SessionFolders.Trim(_root, 1));
        Assert.Equal(1, SessionFolders.Trim(_root, 1));
    }

    [Fact]
    public void Its_own_names_are_recognised_and_a_missing_folder_is_fine()
    {
        Session(SessionFolders.NameFor(new DateTime(2026, 1, 2, 3, 4, 5), "▶ Mi juego: 2"), 10);
        Assert.Equal(["20260102-030405---Mi-juego--2"], Left());
        Session("20270101-000000-B", 10);
        Assert.Equal(1, SessionFolders.Trim(_root, 1));
        Assert.Equal(0, SessionFolders.Trim(Path.Combine(_root, "none"), 1));
    }
}
