using Microsoft.UI.Dispatching;

namespace GBeam.Windows.Helpers;

/// <summary>Runs work on the UI thread from the HID, Bluetooth and timer threads.</summary>
public static class UiThread
{
    private static DispatcherQueue? _queue;

    public static void Initialize(DispatcherQueue queue) => _queue = queue;

    public static void Post(Action action)
    {
        if (_queue is null || _queue.HasThreadAccess)
            action();
        else
            _queue.TryEnqueue(() => action());
    }
}
