namespace GBeam.Core.Hosts;

/// <summary>Brings another client's list of computers into ours.</summary>
public static class HostImport
{
    /// <summary>Adds the unknown ones and updates the known ones. Returns how many were added or changed.</summary>
    public static int Merge(List<SavedHost> hosts, IEnumerable<SavedHost> imported)
    {
        int changed = 0;
        foreach (SavedHost other in imported)
        {
            SavedHost? same = hosts.FirstOrDefault(h => h.Uuid.Length > 0 && h.Uuid == other.Uuid);
            SavedHost? known = same ?? hosts.FirstOrDefault(h => h.Name.Equals(other.Name, StringComparison.OrdinalIgnoreCase));
            if (known is null)
            {
                hosts.Add(other);
                changed++;
                continue;
            }

            bool pairs = !known.IsPaired && other.IsPaired;
            // The name alone does not prove it is the same computer: a paired one only moves by its id.
            bool moves = (same is not null || pairs) && other.Address.Length > 0 &&
                         (known.Address != other.Address || known.HttpPort != other.HttpPort);
            if (pairs) known.ServerCertificatePem = other.ServerCertificatePem;
            if (moves)
            {
                known.Address = other.Address;
                known.HttpPort = other.HttpPort;
            }
            if (pairs || moves) changed++;
        }
        return changed;
    }
}
