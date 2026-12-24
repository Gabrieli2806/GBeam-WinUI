using System.Diagnostics;
using GBeam.Core.Engine;
using GBeam.Core.Hosts;

namespace GBeam.Tests;

/// <summary>The engine is one for the whole process, so the classes that replace it take turns.</summary>
[Collection("StreamRunner.Engine")]
public sealed class StreamTests : IDisposable
{
    private static readonly HostApp Game = new("Game", 7);

    private readonly string _folder = Directory.CreateTempSubdirectory("gbeam-tests-").FullName;
    private readonly FakeHost _host = new();
    private readonly FakeEngine _engine = new();
    private readonly IStreamEngine _before = StreamRunner.Engine;
    private readonly StreamSession _session = new();

    public StreamTests() => StreamRunner.Engine = _engine;

    public void Dispose()
    {
        StreamRunner.Engine = _before;
        _host.Dispose();
        Directory.Delete(_folder, recursive: true);
    }

    private Task Start(SavedHost host, StreamOptions? options = null) =>
        _session.RunAsync(_host.Client(host), host, Game, options ?? new StreamOptions { SaveRecording = false }, (0, 0), _folder);

    [Fact]
    public async Task Stop_while_the_host_is_still_answering_ends_it_and_never_starts_the_engine()
    {
        _host.LaunchDelay = TimeSpan.FromSeconds(8);
        Task stream = Start(_host.Saved());
        await _host.LaunchAsked.Task.WaitAsync(TimeSpan.FromSeconds(10));
        var clock = Stopwatch.StartNew();
        _session.Stop();
        Assert.True(_session.IsEnding);
        await stream.WaitAsync(TimeSpan.FromSeconds(30));
        Assert.True(clock.Elapsed < TimeSpan.FromSeconds(3), $"took {clock.Elapsed}");
        Assert.Null(_engine.Request);
        Assert.False(_session.IsActive || StreamRunner.IsRunning);
        Assert.Null(_session.Report);
        Assert.Null(_session.Error);
    }

    [Fact]
    public async Task A_stream_stopped_before_it_connected_is_not_reported_as_a_failure()
    {
        Task stream = Start(_host.Saved());
        await _engine.Running.Task.WaitAsync(TimeSpan.FromSeconds(10));
        _engine.End(StreamResult.Cancelled);
        await stream;
        Assert.Null(_session.Report);
        Assert.Null(_session.Error);
    }

    [Fact]
    public async Task The_stream_and_its_report_outlive_the_page()
    {
        SavedHost host = _host.Saved();
        int seen = 0;
        void Page() => seen++;
        _session.Changed += Page;
        Task stream = Start(host);
        await _engine.Running.Task.WaitAsync(TimeSpan.FromSeconds(10));
        _session.Changed -= Page;  // the page is left
        Assert.Equal(1, seen);

        // Another page opens: it can see the stream, and end it.
        Assert.True(_session.IsActive);
        Assert.Same(host, _session.Host);
        Assert.Equal("Game", _session.AppTitle);
        _engine.End(StreamResult.GpuLost);
        await stream;
        Assert.False(_session.IsActive);
        Assert.Equal(StreamResult.GpuLost, _session.Report!.Result);
        _session.Dismiss();
        Assert.Null(_session.Report);
    }

    [Fact]
    public async Task Automatic_uses_what_this_PC_decodes()
    {
        _engine.Decoders = EngineNative.FormatH264;
        Task stream = Start(_host.Saved());
        await _engine.Running.Task.WaitAsync(TimeSpan.FromSeconds(10));
        Assert.Equal(EngineNative.FormatH264, _engine.Request!.Formats);
        _engine.End(0);
        await stream;
    }

    [Fact]
    public async Task A_missing_decoder_is_said_before_the_game_is_launched()
    {
        _engine.Decoders = EngineNative.FormatH264;
        await Start(_host.Saved(), new StreamOptions { Codec = "hevc", SaveRecording = false });
        Assert.Equal("HEVC", Assert.IsType<NoDecoderException>(_session.Error).Codec);
        Assert.False(_host.LaunchAsked.Task.IsCompleted);
        Assert.False(StreamRunner.IsRunning);
    }

    [Fact]
    public async Task A_second_stream_can_follow_a_cancelled_one()
    {
        _host.LaunchDelay = TimeSpan.FromSeconds(8);
        Task first = Start(_host.Saved());
        await _host.LaunchAsked.Task.WaitAsync(TimeSpan.FromSeconds(10));
        _session.Stop();
        await first;
        _host.LaunchDelay = TimeSpan.Zero;
        Task second = Start(_host.Saved());
        await _engine.Running.Task.WaitAsync(TimeSpan.FromSeconds(10));
        Assert.False(_session.IsEnding);
        _engine.End(0);
        await second;
        Assert.NotNull(_session.Report);
    }

    [Fact]
    public async Task Closing_the_app_waits_for_the_stream_to_end()
    {
        _engine.StopDelay = TimeSpan.FromMilliseconds(300);
        Task stream = Start(_host.Saved());
        await _engine.Running.Task.WaitAsync(TimeSpan.FromSeconds(10));
        Assert.True(await _session.EndAsync(StopReason.AppClosing, TimeSpan.FromSeconds(10)));
        Assert.Equal(StopReason.AppClosing, _engine.Stopped);
        Assert.False(_session.IsActive || StreamRunner.IsRunning);
        await stream;
        Assert.True(await _session.EndAsync(StopReason.AppClosing, TimeSpan.Zero));  // nothing to wait for
    }

    [Fact]
    public async Task Closing_the_app_does_not_wait_for_ever()
    {
        _engine.StopDelay = TimeSpan.FromSeconds(3);
        Task stream = Start(_host.Saved());
        await _engine.Running.Task.WaitAsync(TimeSpan.FromSeconds(10));
        var clock = Stopwatch.StartNew();
        Assert.False(await _session.EndAsync(StopReason.AppClosing, TimeSpan.FromMilliseconds(200)));
        Assert.True(clock.Elapsed < TimeSpan.FromSeconds(2));
        await stream;
    }

    [Fact]
    public async Task The_engine_can_resume_what_the_host_really_launched()
    {
        _host.LaunchesAs = 33;
        Task stream = Start(_host.Saved());
        await _engine.Running.Task.WaitAsync(TimeSpan.FromSeconds(10));
        ResumeAnswer answer = new(ResumeOutcome.NotNow);
        for (int i = 0; i < 50 && answer.Outcome != ResumeOutcome.Ready; i++)
        {
            await Task.Delay(50);  // the running app is read while the stream starts
            answer = await Task.Run(_engine.Request!.Resumer!.Resume);
        }
        Assert.Equal(ResumeOutcome.Ready, answer.Outcome);
        Assert.Contains("appid=33&", _host.Resumes.Last());
        _engine.End(0);
        await stream;
    }

    [Fact]
    public async Task The_log_tells_what_happened_without_addresses_or_titles()
    {
        var log = new System.Collections.Concurrent.ConcurrentQueue<string>();
        StreamRunner.Log = log.Enqueue;
        try
        {
            _engine.Summary = """
                {"codec":"HEVC","streamWidth":1920,"streamHeight":1080,"streamFps":60,"renderedSeconds":12.0,"renderedFps":60,
                 "framesLostNetwork":0,"framesSkippedByRenderer":0,"failedStage":4,"endedBy":"shortcut","reconnections":2}
                """;
            Task stream = Start(_host.Saved());
            await _engine.Running.Task.WaitAsync(TimeSpan.FromSeconds(10));
            _engine.End(0);
            await stream;
            Assert.Equal(("shortcut", 2, ConnectStage.Handshake), (_session.Report!.EndedBy, _session.Report.Reconnections, _session.Report.FailedStage));
            Assert.Contains("Stream ended by shortcut: result 0, 12 s, 2 reconnection(s), failed at Handshake.", log);
            Assert.Contains(log, line => line.StartsWith("Stream starting: launch, host SUNSHINE_SERVER_FREE"));
            Assert.DoesNotContain(log, line => line.Contains("127.0.0.1") || line.Contains("Game"));
        }
        finally
        {
            StreamRunner.Log = null;
        }
    }
}
