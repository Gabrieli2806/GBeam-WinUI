namespace GBeam.Core.Engine;

/// <summary>A text of the app's resources, by its key, with the English beside it for a program without resources.</summary>
public sealed record UiText(string Key, string English);

/// <summary>The words the engine draws over the picture, in the order of GbText in engine.h.</summary>
public static class EngineTexts
{
    public static IReadOnlyList<UiText> All { get; } =
    [
        new UiText("MetricFps", "Frames per second"),
        new UiText("MetricHost", "Other computer"),
        new UiText("MetricNetwork", "Network"),
        new UiText("MetricBitrate", "Bitrate"),
        new UiText("MetricDecode", "Decoding"),
        new UiText("MetricRender", "Showing"),
        new UiText("MetricPacing", "Frame pacing"),
        new UiText("MetricLost", "Frames lost"),
        new UiText("OverlaySteady", "Steady"),
        new UiText("OverlayBelowTarget", "Below target"),
        new UiText("OverlayPoor", "Poor connection"),
        new UiText("OverlayNoSignal", "No signal"),
        new UiText("OverlayReconnecting", "The connection was cut"),
        new UiText("OverlayReconnectingBody", "Reconnecting to the other computer…"),
        new UiText("OverlayCut", "Connection lost"),
        new UiText("OverlayCutBody", "The game may still be open on the other computer. Check the network and try again."),
        new UiText("OverlayRetry", "Try again"),
        new UiText("OverlayEnd", "End stream"),
    ];
}
