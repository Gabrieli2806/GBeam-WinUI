namespace GBeam.Core.Engine;

/// <summary>The format the user chose has no decoder on this PC.</summary>
public sealed class NoDecoderException(string codec) : Exception($"This PC cannot decode {codec} on its graphics card.")
{
    public string Codec { get; } = codec;
}

/// <summary>Picks the video format from the setting, what the host encodes and what this PC decodes.</summary>
internal static class CodecChoice
{
    /// <param name="option">auto, h264, hevc or av1.</param>
    /// <param name="hostSupport">ServerCodecModeSupport of /serverinfo.</param>
    /// <param name="decoders">The Format* values this PC decodes; -1 when it is not known.</param>
    /// <exception cref="NoDecoderException">This PC has no decoder for the only format left.</exception>
    public static int Pick(string option, int hostSupport, int decoders)
    {
        bool Here(int format) => decoders < 0 || (decoders & format) != 0;
        bool hostHevc = (hostSupport & EngineNative.HostHevc) != 0;
        bool hostAv1 = (hostSupport & EngineNative.HostAv1) != 0;

        // A format chosen by hand is not swapped in silence for lack of a decoder: installing it is up to the user.
        if (option == "hevc" && hostHevc) return Here(EngineNative.FormatHevc) ? EngineNative.FormatHevc : throw new NoDecoderException("HEVC");
        if (option == "av1" && hostAv1) return Here(EngineNative.FormatAv1) ? EngineNative.FormatAv1 : throw new NoDecoderException("AV1");

        // Auto: HEVC where both ends have it (same quality at a lower bitrate), else H.264.
        if (option != "h264" && hostHevc && Here(EngineNative.FormatHevc)) return EngineNative.FormatHevc;
        return Here(EngineNative.FormatH264) ? EngineNative.FormatH264 : throw new NoDecoderException("H.264");
    }
}
