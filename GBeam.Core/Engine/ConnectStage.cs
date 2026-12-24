namespace GBeam.Core.Engine;

/// <summary>The step of a connection that failed, from the STAGE_* number of moonlight-common-c.</summary>
public enum ConnectStage
{
    None,
    Address,
    Handshake,
    Control,
    Video,
    Audio,
    Other,
}

public static class ConnectStages
{
    private const int DefaultHttpPort = 47989;

    public static ConnectStage From(int stage) => stage switch
    {
        0 => ConnectStage.None,
        2 => ConnectStage.Address,
        4 => ConnectStage.Handshake,
        5 or 8 => ConnectStage.Control,
        6 or 9 => ConnectStage.Video,
        3 or 10 => ConnectStage.Audio,
        _ => ConnectStage.Other,
    };

    /// <summary>The host's port for that step; hosts move them all together with the HTTP one. 0 when there is none.</summary>
    public static int Port(ConnectStage stage, int httpPort)
    {
        int usual = stage switch
        {
            ConnectStage.Video => 47998,
            ConnectStage.Control => 47999,
            ConnectStage.Audio => 48000,
            ConnectStage.Handshake => 48010,
            _ => 0,
        };
        return usual == 0 ? 0 : usual + httpPort - DefaultHttpPort;
    }
}
