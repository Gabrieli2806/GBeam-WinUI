using GBeam.Core.Hosts;

namespace GBeam.Core.Engine;

/// <summary>
/// The one stream there can be, and how the last one went. It belongs to the app and not to a page, so
/// leaving a page loses neither the way to end the stream nor its report. <see cref="Changed"/> is raised
/// on the thread that called <see cref="RunAsync"/> or <see cref="Stop"/>: the UI thread.
/// </summary>
public sealed class StreamSession
{
    public static StreamSession Current { get; } = new();

    public event Action? Changed;

    public bool IsActive { get; private set; }

    /// <summary>The user asked to end it and it has not finished yet.</summary>
    public bool IsEnding { get; private set; }

    /// <summary>The computer of the running stream, or of <see cref="Report"/> or <see cref="Error"/>.</summary>
    public SavedHost? Host { get; private set; }

    public string AppTitle { get; private set; } = "";

    /// <summary>How the last stream went. Null while one runs, after a cancelled one, or once dismissed.</summary>
    public SessionReport? Report { get; private set; }

    /// <summary>Why the last stream could not start.</summary>
    public Exception? Error { get; private set; }

    private TaskCompletionSource? _finished;

    /// <summary>Runs a stream to its end. Never throws for a stream that fails: see <see cref="Error"/>.</summary>
    /// <param name="client">The session's own client: it is disposed when the stream ends.</param>
    public async Task RunAsync(
        HostClient client, SavedHost host, HostApp app, StreamOptions options, (int X, int Y) monitorPoint, string dataFolder)
    {
        using (client)
        {
            if (IsActive) throw new InvalidOperationException("A stream is already running.");
            IsActive = true;
            _finished = new TaskCompletionSource(TaskCreationOptions.RunContinuationsAsynchronously);
            IsEnding = false;
            Host = host;
            AppTitle = app.Title;
            Report = null;
            Error = null;
            try
            {
                Task<SessionReport> stream = StreamRunner.RunAsync(client, host, app, options, monitorPoint, dataFolder);
                Changed?.Invoke();
                SessionReport report = await stream;
                if (report.Result != StreamResult.Cancelled) Report = report;
            }
            catch (Exception ex)
            {
                Error = ex;
            }
            IsActive = false;
            IsEnding = false;
        }
        _finished.TrySetResult();
        Changed?.Invoke();
    }

    /// <summary>Ends the stream and waits, so that the host is told and the recording is whole.</summary>
    /// <returns>False when it did not finish in time.</returns>
    public async Task<bool> EndAsync(StopReason reason, TimeSpan limit)
    {
        if (!IsActive || _finished is null) return true;
        Stop(reason);
        return await Task.WhenAny(_finished.Task, Task.Delay(limit)) == _finished.Task;
    }

    public void Stop(StopReason reason = StopReason.Button)
    {
        if (!IsActive) return;
        IsEnding = true;
        StreamRunner.Stop(reason);
        Changed?.Invoke();
    }

    /// <summary>The user has seen the report or the error.</summary>
    public void Dismiss()
    {
        Report = null;
        Error = null;
    }
}
