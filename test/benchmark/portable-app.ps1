[CmdletBinding()]
param(
    [Parameter(Mandatory)] [string] $Dwarfs,
    [Parameter(Mandatory)] [string] $OverlayPath,
    [Parameter(Mandatory)] [string] $Image,
    [Parameter(Mandatory)] [string] $WorkDir,
    [Parameter(Mandatory)] [string] $ResultPath
)
$ErrorActionPreference = 'Stop'
. (Join-Path $PSScriptRoot '../mount-process.ps1')
$null = [IO.Directory]::CreateDirectory($WorkDir)
$relative = 'portable\editor\amd64'
$profile = [IO.Directory]::CreateDirectory((Join-Path $WorkDir 'timed-profile')).FullName
$document = 'overlay-startup.txt'
# An ASCII document lets SCI_GETLENGTH confirm that the editor loaded the data, not just a window.
$fixtureLength = 39

Add-Type -TypeDefinition @'
using System;
using System.Runtime.InteropServices;
using System.Text;

public static class OvlPortableEditor {
    private delegate bool ChildProc(IntPtr hwnd, IntPtr data);
    [DllImport("user32.dll")] private static extern bool EnumChildWindows(IntPtr hwnd, ChildProc callback, IntPtr data);
    [DllImport("user32.dll")] private static extern bool IsWindowVisible(IntPtr hwnd);
    [DllImport("user32.dll", CharSet = CharSet.Unicode)] private static extern int GetClassName(IntPtr hwnd, StringBuilder name, int size);
    [DllImport("user32.dll", SetLastError = true)] private static extern IntPtr SendMessageTimeout(
        IntPtr hwnd, uint message, IntPtr wparam, IntPtr lparam, uint flags, uint timeout, out IntPtr result);

    public static long Send(IntPtr hwnd, uint message, int wparam) {
        IntPtr value;
        if (SendMessageTimeout(hwnd, message, new IntPtr(wparam), IntPtr.Zero, 2, 200, out value) == IntPtr.Zero)
            return -1;
        return value.ToInt64();
    }

    public static IntPtr ReadyEditor(IntPtr main, int length) {
        IntPtr found = IntPtr.Zero;
        EnumChildWindows(main, (hwnd, data) => {
            var name = new StringBuilder(32);
            if (IsWindowVisible(hwnd) && GetClassName(hwnd, name, name.Capacity) != 0 &&
                name.ToString() == "Scintilla" && Send(hwnd, 2006, 0) == length) {
                found = hwnd;
                return false;
            }
            return true;
        }, IntPtr.Zero);
        return found;
    }
}
'@

function Wait-PortableMount([string] $Mount, $Process) {
    $deadline = [DateTime]::UtcNow.AddSeconds(20)
    while (![IO.File]::Exists((Join-Path $Mount 'open-read.exe'))) {
        if ($Process.HasExited -or [DateTime]::UtcNow -ge $deadline) { throw "Portable benchmark mount not ready: $Mount" }
        Start-Sleep -Milliseconds 5
    }
}

function Open-PortableEditor([string] $Mount, [string] $Settings = '', [int] $Length = $fixtureLength) {
    $folder = Join-Path $Mount $relative
    $arguments = @('-multiInst', '-nosession')
    if ($Settings) { $arguments += "-settingsDir=$Settings" }
    $arguments += (Join-Path $folder $document)
    $watch = [Diagnostics.Stopwatch]::StartNew()
    $child = Start-BenchProcess (Join-Path $folder 'notepad++.exe') $arguments $WorkDir
    try {
        $deadline = [DateTime]::UtcNow.AddSeconds(20)
        do {
            $child.Refresh()
            if ($child.HasExited) { throw "Notepad++ exited before opening the document: $($child.ExitCode)" }
            $main = $child.MainWindowHandle
            if ($main -ne [IntPtr]::Zero -and $child.MainWindowTitle.Contains($document)) {
                $editor = [OvlPortableEditor]::ReadyEditor($main, $Length)
                if ($editor -ne [IntPtr]::Zero) {
                    return @{ Process = $child; Main = $main; Editor = $editor; ReadyMs = $watch.Elapsed.TotalMilliseconds }
                }
            }
            Start-Sleep -Milliseconds 5
        } while ([DateTime]::UtcNow -lt $deadline)
        throw "Notepad++ did not open an interactive editor for $document on $Mount (window: $($child.MainWindowTitle))"
    } catch {
        Stop-Filesystem $child
        throw
    }
}

function Close-PortableEditor($App) {
    try {
        if (!$App.Process.CloseMainWindow() -or !$App.Process.WaitForExit(10000) -or $App.Process.ExitCode -ne 0) {
            throw 'Notepad++ did not close cleanly'
        }
    } finally { Stop-Filesystem $App.Process }
}

function Test-PortableSettings([string] $Arm, [string] $Mount, [string] $Lower, [string] $Upper) {
    $config = Join-Path $relative 'config.xml'
    $app = Open-PortableEditor $Mount
    try {
        # SCI_GETWRAPMODE and Notepad++ IDM_VIEW_WRAP (44022).
        if ([OvlPortableEditor]::Send($app.Editor, 2269, 0) -ne 0 -or
            [OvlPortableEditor]::Send($app.Main, 0x111, 44022) -eq -1 -or
            [OvlPortableEditor]::Send($app.Editor, 2269, 0) -ne 1) {
            throw "$Arm did not toggle the editor's word wrap"
        }
    } finally { Close-PortableEditor $app }
    foreach ($expected in @(@{ Root = $Lower; Wrap = 'no' }, @{ Root = $Upper; Wrap = 'yes' })) {
        $xml = [xml][IO.File]::ReadAllText((Join-Path $expected.Root $config))
        $node = $xml.SelectSingleNode("//GUIConfig[@name='ScintillaPrimaryView']")
        if (!$node -or $node.GetAttribute('Wrap') -ne $expected.Wrap) {
            throw "$Arm saved unexpected word wrap under $($expected.Root)"
        }
    }
}

function Save-PortableDocument([string] $Arm, $State) {
    $path = Join-Path $relative $document
    $lower = Join-Path $State.Lower $path
    $upper = Join-Path $State.Upper $path
    if (Test-Path -LiteralPath $upper) { throw "$Arm already has an upper copy of the document" }
    $before = [IO.File]::ReadAllText($lower)
    $lowerHash = (Get-FileHash -LiteralPath $lower).Hash
    $app = Open-PortableEditor $State.Mount
    $saved = $false
    try {
        # SCI_DOCUMENTEND, WM_CHAR, and the application's File > Save command.
        if ([OvlPortableEditor]::Send($app.Editor, 2318, 0) -eq -1 -or
            [OvlPortableEditor]::Send($app.Editor, 0x102, 33) -eq -1 -or
            [OvlPortableEditor]::Send($app.Editor, 2006, 0) -ne ($fixtureLength + 1) -or
            [OvlPortableEditor]::Send($app.Main, 0x111, 41006) -eq -1) {
            throw "$Arm could not edit and save the lower-layer document"
        }
        if (![IO.File]::Exists($upper) -or [IO.File]::ReadAllText($upper) -cne ($before + '!')) {
            throw "$Arm did not save the expected document to the upper layer"
        }
        if ((Get-FileHash -LiteralPath $lower).Hash -ne $lowerHash) { throw "$Arm modified the lower document" }
        $saved = $true
    } finally {
        if ($saved) { Close-PortableEditor $app }
        else { Stop-Filesystem $app.Process }
    }
}

function Test-RestartedPortableEditor([string] $Arm, $State) {
    $path = Join-Path $relative $document
    $expected = [IO.File]::ReadAllText((Join-Path $State.Lower $path)) + '!'
    if ([IO.File]::ReadAllText((Join-Path $State.Mount $path)) -cne $expected) {
        throw "$Arm lost the saved document after remount"
    }
    $app = Open-PortableEditor $State.Mount -Length ($fixtureLength + 1)
    try {
        if ([OvlPortableEditor]::Send($app.Editor, 2269, 0) -ne 1) {
            throw "$Arm did not load the saved setting after remount"
        }
    } finally { Close-PortableEditor $app }
    Write-Host "PASS portable Notepad++ ${Arm}: reopened saved document and word wrap after remount; lower unchanged"
}

function New-PortableMount([string] $Arm, [string] $Tag, [string] $UpperPath = '') {
    $name = "$Tag-lower"
    $lower = Join-Path $WorkDir $name
    $d = $o = $null
    $watch = [Diagnostics.Stopwatch]::StartNew()
    try {
        $d = Start-BenchProcess $Dwarfs @($Image, $name, '-o', 'case_insensitive') $WorkDir
        Wait-PortableMount $lower $d
        $mount = $lower
        $upper = $null
        if ($Arm -ne 'direct') {
            if (!$UpperPath) { $UpperPath = Join-Path $WorkDir "$Tag-upper" }
            $upper = [IO.Directory]::CreateDirectory($UpperPath).FullName
            $name = "$Tag-overlay"
            $mount = Join-Path $WorkDir $name
            $options = @('-l', $lower, '-u', $upper, '-m', $name)
            if ($Arm -eq 'batch') { $options += '--batch-lower-parents' }
            $o = Start-BenchProcess $OverlayPath $options $WorkDir
            Wait-PortableMount $mount $o
        }
        @{ Mount = $mount; Lower = $lower; Upper = $upper; Overlay = $o; Dwarfs = $d; MountMs = $watch.Elapsed.TotalMilliseconds }
    } catch {
        try { Stop-Filesystem $o } finally { Stop-Filesystem $d }
        throw
    }
}

function Remove-PortableMount($Mount) {
    if ($Mount) { try { Stop-Filesystem $Mount.Overlay } finally { Stop-Filesystem $Mount.Dwarfs } }
}

function Get-PortableSample([string] $Arm, [string] $Phase, [int] $Round, $State) {
    $app = Open-PortableEditor $State.Mount $profile
    try {
        $mountMs = if ($Phase -eq 'fresh') { $State.MountMs } else { 0 }
        [pscustomobject]@{ arm = $Arm; phase = $Phase; round = $Round; mount_ms = $mountMs
            app_ms = $app.ReadyMs; total_ms = $mountMs + $app.ReadyMs }
    } finally { Close-PortableEditor $app }
}

$arms = @('direct', 'default', 'batch')
$warm = @{}
$samples = [Collections.Generic.List[object]]::new()
try {
    foreach ($arm in $arms) {
        $warm[$arm] = New-PortableMount $arm "warm-$arm"
        if ($arm -eq 'direct') {
            Copy-Item -LiteralPath (Join-Path $warm[$arm].Mount "$relative\config.xml") -Destination $profile
        }
        $null = Get-PortableSample $arm 'warm' 0 $warm[$arm]
    }
    foreach ($round in 0..8) {
        foreach ($slot in 0..2) {
            $arm = $arms[($round + $slot) % 3]
            $samples.Add((Get-PortableSample $arm 'warm' ($round + 1) $warm[$arm]))
        }
    }
    foreach ($arm in @('default', 'batch')) {
        $state = $warm[$arm]
        Test-PortableSettings $arm $state.Mount $state.Lower $state.Upper
        Save-PortableDocument $arm $state
    }
} finally { foreach ($state in $warm.Values) { Remove-PortableMount $state } }

foreach ($arm in @('default', 'batch')) {
    $state = New-PortableMount $arm "reopen-$arm" $warm[$arm].Upper
    try { Test-RestartedPortableEditor $arm $state }
    finally { Remove-PortableMount $state }
}

foreach ($round in 0..5) {
    foreach ($slot in 0..2) {
        $arm = $arms[($round + $slot) % 3]
        $state = New-PortableMount $arm "fresh-$arm-$round"
        try { $samples.Add((Get-PortableSample $arm 'fresh' ($round + 1) $state)) }
        finally { Remove-PortableMount $state }
    }
}
foreach ($phase in @('warm', 'fresh')) {
    foreach ($arm in $arms) {
        $set = @($samples | Where-Object { $_.phase -eq $phase -and $_.arm -eq $arm })
        $total = @($set | ForEach-Object total_ms)
        Write-Host ('PORTABLE-APP {0} {1} n={2} total_ms={3:F3} min_ms={4:F3} max_ms={5:F3} mount_ms={6:F3} app_ms={7:F3}' -f
            $phase, $arm, $set.Count, (Get-Median $total), ($total | Measure-Object -Minimum).Minimum,
            ($total | Measure-Object -Maximum).Maximum, (Get-Median @($set | ForEach-Object mount_ms)),
            (Get-Median @($set | ForEach-Object app_ms)))
    }
}
$samples | Export-Csv -LiteralPath $ResultPath -NoTypeInformation
