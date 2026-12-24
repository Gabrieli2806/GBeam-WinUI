using System.Text.RegularExpressions;

namespace GBeam.Core.Engine;

/// <summary>Keeps the saved sessions from growing for ever.</summary>
public static partial class SessionFolders
{
    /// <summary>Over a hundred hours at 60 frames per second.</summary>
    public const long MaxBytes = 2L * 1024 * 1024 * 1024;

    /// <summary>All that a stream writes in its folder. Nothing else is ever deleted.</summary>
    private static readonly string[] OurFiles = ["frames.csv", "stream.log", "summary.json"];

    /// <summary>The name RunAsync gives: date, time and title.</summary>
    [GeneratedRegex(@"^\d{8}-\d{6}-")]
    private static partial Regex OurName();

    public static string NameFor(DateTime start, string title) =>
        $"{start:yyyyMMdd-HHmmss}-{string.Concat(title.Select(c => char.IsLetterOrDigit(c) ? c : '-'))}";

    /// <summary>Deletes the oldest sessions until the rest fit. The newest always stays.</summary>
    /// <returns>How many sessions were deleted.</returns>
    public static int Trim(string sessions, long maxBytes = MaxBytes)
    {
        var root = new DirectoryInfo(sessions);
        if (!root.Exists) return 0;
        // The names sort by date. A link is not a folder we made.
        List<(DirectoryInfo Folder, List<FileInfo> Files)> ours =
        [
            .. root.EnumerateDirectories()
                .Where(d => OurName().IsMatch(d.Name) && !d.Attributes.HasFlag(FileAttributes.ReparsePoint))
                .OrderByDescending(d => d.Name, StringComparer.Ordinal)
                .Select(d => (d, OurFiles.Select(name => new FileInfo(Path.Combine(d.FullName, name))).Where(f => f.Exists).ToList())),
        ];

        long total = 0;
        int deleted = 0;
        for (int i = 0; i < ours.Count; i++)
        {
            total += ours[i].Files.Sum(f => f.Length);
            if (i == 0 || total <= maxBytes) continue;
            try
            {
                foreach (FileInfo file in ours[i].Files) file.Delete();
                if (!ours[i].Folder.EnumerateFileSystemInfos().Any()) ours[i].Folder.Delete();
                deleted++;
            }
            catch (Exception ex) when (ex is IOException or UnauthorizedAccessException)
            {
                // Open in another program: it goes the next time.
            }
        }
        return deleted;
    }
}
