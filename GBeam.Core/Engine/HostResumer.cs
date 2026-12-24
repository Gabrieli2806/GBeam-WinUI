using System.Security.Cryptography;
using GBeam.Core.Hosts;

namespace GBeam.Core.Engine;

internal enum ResumeOutcome
{
    Ready,

    /// <summary>The app is no longer open on the host: there is nothing to go back to.</summary>
    AppGone,

    /// <summary>The host did not answer, or it turned the request down.</summary>
    NotNow,
}

internal sealed record ResumeAnswer(ResumeOutcome Outcome, string? SessionUrl = null, byte[]? RiKey = null, int RiKeyId = 0);

/// <summary>Gets a stream back after a cut. The engine calls it from a thread of its own.</summary>
internal interface IResumer
{
    /// <summary>Blocks until the host answers, the time is up or <see cref="GiveUp"/> is called.</summary>
    ResumeAnswer Resume();

    /// <summary>Ends a <see cref="Resume"/> that is running. Any thread, any number of times.</summary>
    void GiveUp();
}

/// <param name="client">Its own client: it is disposed with this.</param>
/// <param name="runningApp">
/// What the host said was running once the stream started. It is not always the app that was asked for:
/// some hosts list a "resume" entry that stands for another one.
/// </param>
internal sealed class HostResumer(
    HostClient client, int appId, Task<int> runningApp, int width, int height, int fps, Action<string>? log) : IResumer, IDisposable
{
    /// <summary>
    /// One attempt: long enough for Windows to repeat the first packets of a connection while the network
    /// comes back, short enough to ask the user soon.
    /// </summary>
    internal static readonly TimeSpan ConnectTimeout = TimeSpan.FromSeconds(10);

    private static readonly TimeSpan Limit = TimeSpan.FromSeconds(15);

    private readonly Lock _gate = new();
    private CancellationTokenSource? _attempt;
    private bool _givenUp;

    public ResumeAnswer Resume()
    {
        using var attempt = new CancellationTokenSource(Limit);
        lock (_gate)
        {
            if (_givenUp) return new ResumeAnswer(ResumeOutcome.NotNow);
            _attempt = attempt;
        }
        try
        {
            return ResumeAsync(attempt.Token).GetAwaiter().GetResult();
        }
        catch (Exception ex)
        {
            // The message can carry the host's address; its kind is enough to tell what happened.
            log?.Invoke($"Resume: {ex.GetType().Name}{(ex is HostException host ? $" {host.Status}" : "")}");
            return new ResumeAnswer(ResumeOutcome.NotNow);
        }
        finally
        {
            lock (_gate) _attempt = null;
        }
    }

    public void GiveUp()
    {
        lock (_gate)
        {
            _givenUp = true;
            _attempt?.Cancel();
        }
    }

    private async Task<ResumeAnswer> ResumeAsync(CancellationToken cancel)
    {
        // Asked first: the host answers a /resume of nothing with the same code as other refusals.
        ServerInfo info = await client.GetServerInfoAsync(cancel).ConfigureAwait(false);
        int expected = runningApp.IsCompletedSuccessfully && runningApp.Result != 0 ? runningApp.Result : appId;
        if (info.CurrentGame != expected) return new ResumeAnswer(ResumeOutcome.AppGone);

        byte[] riKey = RandomNumberGenerator.GetBytes(16);
        int riKeyId = RandomNumberGenerator.GetInt32(int.MaxValue);
        string? url = await client.StartAsync(resume: true, expected, width, height, fps, riKey, riKeyId, cancel).ConfigureAwait(false);
        return new ResumeAnswer(ResumeOutcome.Ready, url, riKey, riKeyId);
    }

    public void Dispose() => client.Dispose();
}
