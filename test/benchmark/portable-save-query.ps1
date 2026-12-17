# Independent warm API microbenchmark. This does not instrument Notepad++.
param([hashtable] $States, [string[]] $Arms, [string] $ResultPath)

Add-Type -TypeDefinition @'
using System;
using System.ComponentModel;
using System.Diagnostics;
using System.Runtime.InteropServices;

public static class PortableSaveQuery {
    [StructLayout(LayoutKind.Sequential)]
    private struct FileAttributes {
        public uint Flags, CreatedLow, CreatedHigh, AccessLow, AccessHigh,
            WriteLow, WriteHigh, SizeHigh, SizeLow;
    }

    [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true, ExactSpelling = true)]
    private static extern bool GetDiskFreeSpaceExW(string directory, out ulong available,
        out ulong total, out ulong totalFree);

    [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true, ExactSpelling = true)]
    private static extern bool GetFileAttributesExW(string path, int level, out FileAttributes data);

    public static double FreeSpaceUs(string directory, int count) {
        var timer = Stopwatch.StartNew();
        for (int i = 0; i < count; i++) {
            ulong available, total, free;
            if (!GetDiskFreeSpaceExW(directory, out available, out total, out free))
                throw new Win32Exception(Marshal.GetLastWin32Error(), "Query free space: " + directory);
            if (total == 0 || available == 0)
                throw new InvalidOperationException("Unexpected capacity for " + directory);
        }
        return timer.Elapsed.TotalMilliseconds * 1000.0 / count;
    }

    public static double AttributesUs(string path, int count, ulong expectedSize) {
        var timer = Stopwatch.StartNew();
        for (int i = 0; i < count; i++) {
            FileAttributes data;
            if (!GetFileAttributesExW(path, 0, out data))
                throw new Win32Exception(Marshal.GetLastWin32Error(), "Query attributes: " + path);
            ulong size = ((ulong)data.SizeHigh << 32) | data.SizeLow;
            if (size != expectedSize || (data.Flags & 16) != 0)
                throw new InvalidOperationException("Unexpected file metadata for " + path);
        }
        return timer.Elapsed.TotalMilliseconds * 1000.0 / count;
    }
}
'@

# Round zero was saved as warmup. Use a never-edited file and a known upper
# copy (the saved fixture has a three-byte UTF-8 BOM).
$untouchedName = $benchmarkDocument
$writtenName = Get-SaveBenchDocument 128 5
$querySamples = [Collections.Generic.List[object]]::new()
foreach ($round in 0..5) {
    $queries = if ($round -eq 0) { 1 } else { 64 }
    for ($slot = 0; $slot -lt $Arms.Count; ++$slot) {
        $arm = $Arms[($round + $slot) % $Arms.Count]
        $dir = Join-Path $States[$arm].Mount $relative
        $values = [pscustomobject]@{
            arm = $arm
            round = $round
            queries = $queries
            free_space_us = [PortableSaveQuery]::FreeSpaceUs($dir, $queries)
            untouched_attrs_us = [PortableSaveQuery]::AttributesUs((Join-Path $dir $untouchedName), $queries, $benchmarkText.Length)
            saved_attrs_us = [PortableSaveQuery]::AttributesUs((Join-Path $dir $writtenName), $queries, (128 + 3 + 2))
        }
        if ($round -gt 0) { $querySamples.Add($values) }
    }
}
$querySamples | Export-Csv -LiteralPath $ResultPath -NoTypeInformation
foreach ($row in $querySamples) {
    Write-Host ('PORTABLE-SAVE-QUERY {0} round={1} free_space_us={2:F3} untouched_attrs_us={3:F3} saved_attrs_us={4:F3}' -f
        $row.arm, $row.round, $row.free_space_us, $row.untouched_attrs_us, $row.saved_attrs_us)
}
