namespace GBeam.Core.Hosts;

/// <summary>A host this PC is paired with. Serialized into the app's settings.</summary>
public sealed class SavedHost
{
    public string Name { get; set; } = "";

    public string Uuid { get; set; } = "";

    public string Address { get; set; } = "";

    public int HttpPort { get; set; } = 47989;

    /// <summary>The host's certificate saved when pairing, in PEM. Empty means "not paired".</summary>
    public string ServerCertificatePem { get; set; } = "";

    public bool IsPaired => ServerCertificatePem.Contains("BEGIN CERTIFICATE");
}

public sealed record ServerInfo(
    string HostName, string AppVersion, string? GfeVersion, int HttpsPort, int CodecModeSupport,
    bool Paired, int CurrentGame, string State)
{
    public bool IsBusy => CurrentGame != 0;

    /// <summary>The host's own id, the same across address changes.</summary>
    public string Uuid { get; init; } = "";
}

public sealed record HostApp(string Title, int Id);

/// <summary>What the user chose on the Streaming page.</summary>
public sealed class StreamOptions
{
    /// <summary>0 means "the size of this display".</summary>
    public int Width { get; set; } = 1920;

    public int Height { get; set; } = 1080;

    /// <summary>0 means "the refresh rate of this display".</summary>
    public int Fps { get; set; }

    public int BitrateKbps { get; set; } = 30000;

    /// <summary>auto, h264, hevc or av1.</summary>
    public string Codec { get; set; } = "auto";

    /// <summary>immediate (lowest latency) or vsync.</summary>
    public string PresentMode { get; set; } = "immediate";

    public bool SuperResolution { get; set; }

    public bool Audio { get; set; } = true;

    public bool ShowStats { get; set; }

    public bool Fullscreen { get; set; } = true;

    /// <summary>Keep each session in its own folder with a line per frame, to look into stutter afterwards.</summary>
    public bool SaveRecording { get; set; } = true;

    /// <summary>Measurement runs (GBeam.Cli): the stream ends by itself after this many seconds and sends no input.</summary>
    [System.Text.Json.Serialization.JsonIgnore]
    public int MeasureSeconds { get; set; }

    /// <summary>Measurement runs: save what is on screen halfway through to "prefix-full.png" and "prefix-crop.png".</summary>
    [System.Text.Json.Serialization.JsonIgnore]
    public string? MeasureDumpPrefix { get; set; }
}
