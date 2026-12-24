using System.Runtime.CompilerServices;
using GBeam.Core.Engine;
using GBeam.Core.Hosts;

namespace GBeam.Tests;

public class CodecChoiceTests
{
    private const int HostAll = EngineNative.HostHevc | EngineNative.HostAv1;
    private const int H264 = EngineNative.FormatH264, Hevc = EngineNative.FormatHevc, Av1 = EngineNative.FormatAv1;

    [Theory]
    [InlineData("auto", HostAll, H264, H264)]  // the bug: HEVC was chosen without asking this PC
    [InlineData("auto", HostAll, H264 | Hevc | Av1, Hevc)]
    [InlineData("auto", 1, H264 | Hevc, H264)]
    [InlineData("auto", HostAll, -1, Hevc)]    // cannot tell: as before
    [InlineData("h264", HostAll, H264 | Hevc, H264)]
    [InlineData("av1", HostAll, H264 | Hevc | Av1, Av1)]
    [InlineData("av1", EngineNative.HostHevc, H264 | Hevc, Hevc)]
    [InlineData("hevc", 1, H264 | Hevc, H264)]
    public void Picks_what_both_ends_have(string option, int host, int decoders, int expected) =>
        Assert.Equal(expected, CodecChoice.Pick(option, host, decoders));

    [Theory]
    [InlineData("hevc", H264, "HEVC")]
    [InlineData("av1", H264 | Hevc, "AV1")]
    [InlineData("auto", 0, "H.264")]
    public void Names_the_missing_decoder(string option, int decoders, string codec) =>
        Assert.Equal(codec, Assert.Throws<NoDecoderException>(() => CodecChoice.Pick(option, HostAll, decoders)).Codec);
}

public class DisplaysTests
{
    private static string DeviceAt((int X, int Y) point) => point.X < 0 ? "left" : "main";

    private static DisplayMode? ModeOf(string? device) => device switch
    {
        "left" => new DisplayMode(1920, 1080, 60),
        "main" or null => new DisplayMode(3840, 2160, 144),
        _ => null,
    };

    [Fact]
    public void Uses_the_monitor_of_the_point()
    {
        Assert.Equal(new DisplayMode(1920, 1080, 60), Displays.ModeAt((-500, 300), DeviceAt, ModeOf));
        Assert.Equal(new DisplayMode(3840, 2160, 144), Displays.ModeAt((500, 300), DeviceAt, ModeOf));
    }

    [Fact]
    public void Falls_back_to_the_primary_monitor() =>
        Assert.Equal(new DisplayMode(3840, 2160, 144), Displays.ModeAt((0, 0), _ => "unplugged", ModeOf));

    [Fact]
    public void Windows_answers_for_this_PC()
    {
        DisplayMode mode = Displays.ModeAt((0, 0));
        Assert.True(mode.Width > 0 && mode.Height > 0 && mode.RefreshHz > 1);
    }
}

public class HostImportTests
{
    private const string Pem = "-----BEGIN CERTIFICATE-----";

    private static SavedHost Host(string name, string uuid, string address, bool paired = true, int port = 47989) =>
        new() { Name = name, Uuid = uuid, Address = address, HttpPort = port, ServerCertificatePem = paired ? Pem + name : "" };

    [Fact]
    public void A_paired_computer_that_moved_gets_its_new_address_and_keeps_its_certificate()
    {
        List<SavedHost> hosts = [Host("A", "1", "10.0.0.1")];
        SavedHost moved = Host("A", "1", "10.0.0.9", port: 48989);
        moved.ServerCertificatePem = Pem + "other";
        Assert.Equal(1, HostImport.Merge(hosts, [moved]));
        SavedHost host = Assert.Single(hosts);
        Assert.Equal(("10.0.0.9", 48989, Pem + "A"), (host.Address, host.HttpPort, host.ServerCertificatePem));
        Assert.Equal(0, HostImport.Merge(hosts, [moved]));
    }

    [Fact]
    public void The_same_name_with_another_id_does_not_move_a_paired_computer()
    {
        List<SavedHost> hosts = [Host("A", "1", "10.0.0.1")];
        Assert.Equal(0, HostImport.Merge(hosts, [Host("a", "2", "10.0.0.9")]));
        Assert.Equal("10.0.0.1", hosts[0].Address);
    }

    [Fact]
    public void An_empty_address_is_ignored()
    {
        List<SavedHost> hosts = [Host("A", "1", "10.0.0.1")];
        Assert.Equal(0, HostImport.Merge(hosts, [Host("A", "1", "")]));
        Assert.Equal("10.0.0.1", hosts[0].Address);
    }

    [Fact]
    public void New_computers_and_new_pairings_still_come_in()
    {
        List<SavedHost> hosts = [Host("A", "1", "10.0.0.1", paired: false)];
        Assert.Equal(2, HostImport.Merge(hosts, [Host("A", "1", "10.0.0.1"), Host("B", "2", "10.0.0.2")]));
        Assert.True(hosts[0].IsPaired);
        Assert.Equal("B", hosts[1].Name);
    }
}

public class SourceRules
{
    /// <summary>
    /// Explorer runs outside the package and does not see %LOCALAPPDATA%\GBeam where the app does: it shows
    /// Documents instead. AppInfo.OpenFolder of G2806.Common opens the real folder.
    /// </summary>
    [Fact]
    public void The_app_opens_folders_through_the_library()
    {
        string app = Path.GetFullPath(Path.Combine(Here(), "..", "..", "GBeam.Windows"));
        var direct = Directory.EnumerateFiles(app, "*.cs", SearchOption.AllDirectories)
            .Where(f => !f.Contains(@"\obj\") && !f.Contains(@"\bin\"))
            .Where(f => File.ReadAllText(f).Contains("explorer.exe", StringComparison.OrdinalIgnoreCase));
        Assert.Empty(direct);
    }

    private static string Here([CallerFilePath] string file = "") => Path.GetDirectoryName(file)!;
}
