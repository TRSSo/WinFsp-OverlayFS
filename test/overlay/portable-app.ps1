[CmdletBinding()]
param(
    [Parameter(Mandatory)] [string] $Dwarfs,
    [Parameter(Mandatory)] [string] $OverlayPath,
    [Parameter(Mandatory)] [string] $MkDwarfs,
    [Parameter(Mandatory)] [uint16] $FixtureOwner,
    [Parameter(Mandatory)] [uint16] $FixtureGroup,
    [Parameter(Mandatory)] [string] $WorkDir,
    [string] $Sdk,
    [switch] $ExtendedTrace,
    [string] $LazyTracePath,
    [string] $ResultPath,
    [System.Collections.Generic.List[object]] $CheckReport
)
$ErrorActionPreference = 'Stop'
$upperBackend = 'Shared'
function Invoke-PortableCheck([string] $Mode, [string] $Phase, [scriptblock] $Action) {
    $row = [pscustomobject]@{ Upper = $upperBackend; Mode = $Mode; Phase = $Phase; Status = 'Incomplete'; Detail = '' }
    if ($null -ne $CheckReport) { $CheckReport.Add($row) }
    try {
        & $Action
        $row.Status = 'Passed'
    } catch {
        $row.Status = 'Failed'
        $row.Detail = $_.Exception.GetBaseException().Message
        throw
    }
}

. (Join-Path $PSScriptRoot '../mount-process.ps1')
$null = [IO.Directory]::CreateDirectory($WorkDir)
$relative = 'portable\editor\amd64'
$document = 'Overlay 保存 Étage.txt'
$alternateDocument = 'OVERLAY 保存 Étage.TXT'
$benchmarkDocument = 'overlay-startup.txt'
$benchmarkText = 'OverlayFS portable editor startup check'
$initialText = 'OverlayFS 保存测试：你好，世界 🌍'
$utf8Bom = [Text.UTF8Encoding]::new($true, $true)
$siblingDir = 'documents\archive\reference'
$siblingText = 'This separately archived document must not change.'
# Scintilla reports document length in UTF-8 bytes, excluding the on-disk BOM.
$fixtureLength = $utf8Bom.GetByteCount($initialText)
$savedDocument = 'x'
$saveBenchPayloads = [ordered]@{}
if ($ResultPath -or $LazyTracePath) {
    $line = ('0123456789abcdef' * 7) + 'abcdefghijklmno' + "`n"
    if ($ResultPath) { $saveBenchPayloads['128 B'] = $line }
    $saveBenchPayloads['1 MiB'] = $line * 8192
}
function Get-SaveBenchDocument([int] $Bytes, [int] $Round) { "save-bench-$Bytes-$Round.txt" }

$root = $WorkDir
$fixture = [IO.Directory]::CreateDirectory((Join-Path $WorkDir 'fixture')).FullName
$image = Join-Path $WorkDir 'portable-editor.dwarfs'
Invoke-PortableCheck 'Both' 'Prepare pinned fixture' {
    . (Join-Path $PSScriptRoot '../../scripts/download.ps1')
    # Pin the unmodified portable executable and its bundled DLLs/resources.
    $portableZip = Join-Path $WorkDir 'notepad-plus-plus.zip'
    $portableDir = Join-Path $fixture 'portable\editor\amd64'
    Get-VerifiedDownload -Uri 'https://github.com/notepad-plus-plus/notepad-plus-plus/releases/download/v8.9.9.1/npp.8.9.9.1.portable.x64.zip' -Path $portableZip -Sha256 'cbcefa34677e10fe6dd19802f7d6b3b9860cd6de62afeaae7680e09c51b47779'
    Expand-Archive -LiteralPath $portableZip -DestinationPath $portableDir
    if (!(Test-Path -LiteralPath (Join-Path $portableDir 'notepad++.exe') -PathType Leaf)) { throw 'Unexpected Notepad++ portable archive layout' }
    [IO.File]::WriteAllText((Join-Path $portableDir 'doLocalConf.xml'), '')
    [IO.File]::WriteAllText((Join-Path $portableDir 'config.xml'), '<NotepadPlus><GUIConfigs><GUIConfig name="noUpdate">yes</GUIConfig><GUIConfig name="ScintillaPrimaryView" Wrap="no"/></GUIConfigs></NotepadPlus>')
    [IO.File]::WriteAllText((Join-Path $portableDir $document), $initialText, $utf8Bom)
    [IO.File]::WriteAllText((Join-Path $portableDir $benchmarkDocument), $benchmarkText)
    foreach ($payload in $saveBenchPayloads.Values) {
        $rounds = if ($ResultPath) { 0..5 } else { @(1) }
        foreach ($round in $rounds) {
            $name = Get-SaveBenchDocument $payload.Length $round
            [IO.File]::WriteAllText((Join-Path $portableDir $name), $payload, $utf8Bom)
        }
    }

    $siblingPath = [IO.Directory]::CreateDirectory((Join-Path $portableDir $siblingDir)).FullName
    [IO.File]::WriteAllText((Join-Path $siblingPath $document), $siblingText)

    [IO.File]::WriteAllText((Join-Path $fixture 'portable-ready.txt'), 'ready')
    & $MkDwarfs -i $fixture -o $image '--chmod=u+wx' "--set-owner=$FixtureOwner" "--set-group=$FixtureGroup"
    if ($LASTEXITCODE -ne 0) { throw "Could not build portable Notepad++ image ($LASTEXITCODE)" }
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
        return SendWithTimeout(hwnd, message, wparam, 200);
    }

    public static long SendWithTimeout(IntPtr hwnd, uint message, int wparam, uint timeout) {
        IntPtr value;
        if (SendMessageTimeout(hwnd, message, new IntPtr(wparam), IntPtr.Zero, 2, timeout, out value) == IntPtr.Zero)
            return -1;
        return value.ToInt64();
    }

    [DllImport("user32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
    private static extern bool PostMessage(IntPtr hwnd, uint message, IntPtr wparam, IntPtr lparam);

    public static int QueueMenuCommand(IntPtr hwnd, int command) {
        if (PostMessage(hwnd, 0x111, new IntPtr(command), IntPtr.Zero))
            return 0;
        int error = Marshal.GetLastWin32Error();
        return error == 0 ? -1 : error;
    }

    // Only idempotent reads retry. Keep a shared budget for the whole check,
    // not a new timeout budget for each byte of a busy editor.
    private static string QueryText(IntPtr editor, uint message, int offset,
        System.Diagnostics.Stopwatch watch, out long result) {
        result = 0;
        for (;;) {
            long remaining = 3000 - watch.ElapsedMilliseconds;
            if (remaining <= 0)
                return "editor did not answer the text query within 3 seconds";
            IntPtr value;
            if (SendMessageTimeout(editor, message, new IntPtr(offset), IntPtr.Zero, 2,
                    (uint)Math.Min(200L, remaining), out value) != IntPtr.Zero) {
                result = value.ToInt64();
                return null;
            }
            int error = Marshal.GetLastWin32Error();
            // An unresponsive recipient can yield ERROR_TIMEOUT or no error.
            if (error != 0 && error != 1460)
                return "editor text query failed with Win32 " + error;
            System.Threading.Thread.Sleep(25);
        }
    }

    // SCI_GETCHARAT returns one byte by value; no cross-process buffer pointers.
    public static string CheckText(IntPtr editor, byte[] expected) {
        var watch = System.Diagnostics.Stopwatch.StartNew();
        long length;
        string error = QueryText(editor, 2006, 0, watch, out length);
        if (error != null)
            return "length: " + error;
        if (length != expected.Length)
            return "expected " + expected.Length + " bytes, editor reported " + length;
        for (int i = 0; i < expected.Length; ++i) {
            long result;
            error = QueryText(editor, 2007, i, watch, out result);
            if (error != null)
                return "byte offset " + i + ": " + error;
            // SCI_GETCHARAT may sign-extend bytes above 0x7f. Transport
            // success must not be inferred from that signed payload.
            long actual = result & 255;
            if (actual != expected[i])
                return "byte mismatch at offset " + i + ": expected " + expected[i] + ", got " + actual;
        }
        return null;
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
}
$originalHash = (Get-FileHash -LiteralPath $image).Hash

function Wait-PortableMount([string] $Mount, $Process) {
    $deadline = [DateTime]::UtcNow.AddSeconds(20)
    while (![IO.File]::Exists((Join-Path $Mount 'portable-ready.txt'))) {
        if ($Process.HasExited -or [DateTime]::UtcNow -ge $deadline) { throw "Portable benchmark mount not ready: $Mount" }
        Start-Sleep -Milliseconds 5
    }
}

function Open-PortableEditor([string] $Mount, [string] $Settings = '', [int] $Length = $fixtureLength, [string] $Name = $document) {
    $folder = Join-Path $Mount $relative
    $arguments = @('-multiInst', '-nosession')
    if ($Settings) { $arguments += "-settingsDir=$Settings" }
    $arguments += (Join-Path $folder $Name)
    $titleName = [IO.Path]::GetFileName($Name)
    $watch = [Diagnostics.Stopwatch]::StartNew()
    $child = Start-Filesystem (Join-Path $folder 'notepad++.exe') $arguments
    try {
        $deadline = [DateTime]::UtcNow.AddSeconds(20)
        do {
            $child.Refresh()
            if ($child.HasExited) { throw "Notepad++ exited before opening the document: $($child.ExitCode)" }
            $main = $child.MainWindowHandle
            if ($main -ne [IntPtr]::Zero -and $child.MainWindowTitle.Contains($titleName, [StringComparison]::OrdinalIgnoreCase)) {
                $editor = [OvlPortableEditor]::ReadyEditor($main, $Length)
                if ($editor -ne [IntPtr]::Zero) {
                    return @{ Process = $child; Main = $main; Editor = $editor; ReadyMs = $watch.Elapsed.TotalMilliseconds }
                }
            }
            Start-Sleep -Milliseconds 5
        } while ([DateTime]::UtcNow -lt $deadline)
        throw "Notepad++ did not open an interactive editor for $Name on $Mount (window: $($child.MainWindowTitle))"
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

function Assert-PortableEditorText($App, [string] $Expected, [string] $Label) {
    $errorDetail = [OvlPortableEditor]::CheckText($App.Editor, [Text.Encoding]::UTF8.GetBytes($Expected))
    if ($errorDetail) { throw "${Label}: $errorDetail" }
}

function Wait-PortableWrapMode($App, [int] $Expected, [string] $Label) {
    $watch = [Diagnostics.Stopwatch]::StartNew()
    $lastMode = $null
    $timeouts = 0
    do {
        if ($App.Process.HasExited) { throw "${Label}: Notepad++ exited before reporting wrap mode $Expected" }
        $mode = [OvlPortableEditor]::Send($App.Editor, 2269, 0) # SCI_GETWRAPMODE
        if ($mode -eq $Expected) { return }
        if ($mode -lt 0) { $timeouts++ }
        else { $lastMode = $mode }
        Start-Sleep -Milliseconds 25
    } while ($watch.ElapsedMilliseconds -lt 5000)
    if ($null -eq $lastMode) {
        throw "${Label}: editor did not answer wrap queries ($timeouts timed out or failed)"
    }
    throw "${Label}: expected wrap mode $Expected, last reported $lastMode ($timeouts query failures)"
}

function Assert-PortableSettings([string] $Arm, [string] $Lower, [string] $Upper) {
    $config = Join-Path $relative 'config.xml'
    foreach ($expected in @(@{ Root = $Lower; Wrap = 'no' }, @{ Root = $Upper; Wrap = 'yes' })) {
        $xml = [xml][IO.File]::ReadAllText((Join-Path $expected.Root $config))
        $node = $xml.SelectSingleNode("//GUIConfig[@name='ScintillaPrimaryView']")
        if (!$node -or $node.GetAttribute('Wrap') -ne $expected.Wrap) {
            throw "$Arm saved unexpected word wrap under $($expected.Root)"
        }
    }
}

function Assert-PortableSave($App, [string] $Upper, [string] $Expected, [switch] $Measure) {
    $expectedBytes = $utf8Bom.GetBytes($Expected)
    if ([OvlPortableEditor]::Send($App.Editor, 2006, 0) -ne $expectedBytes.Length) {
        throw 'Notepad++ had the wrong document length before save'
    }
    # File > Save is sent once. Time the synchronous command, not the content
    # check; command completion is not a power-loss durability guarantee.
    if ($Measure) {
        $watch = [Diagnostics.Stopwatch]::StartNew()
        $saveResult = [OvlPortableEditor]::SendWithTimeout($App.Main, 0x111, 41006, 5000)
        $watch.Stop()
    } else {
        $saveResult = [OvlPortableEditor]::Send($App.Main, 0x111, 41006)
    }
    if ($saveResult -eq -1) { throw 'Notepad++ could not save the edited document' }
    $expectedFile = [byte[]]($utf8Bom.GetPreamble() + $expectedBytes)
    if (![IO.File]::Exists($Upper) -or
        [Convert]::ToHexString([IO.File]::ReadAllBytes($Upper)) -cne [Convert]::ToHexString($expectedFile)) {
        throw "Notepad++ did not save the expected UTF-8 BOM and $($expectedBytes.Length) payload bytes"
    }
    if ($Measure) { $watch.Elapsed.TotalMilliseconds }
}

function Save-PortableDocument([string] $Arm, $State) {
    $path = Join-Path $relative $document
    $lower = Join-Path $State.Lower $path
    $upper = Join-Path $State.Upper $path
    if (Test-Path -LiteralPath $upper) { throw "$Arm already has an upper copy of the document" }
    $before = [IO.File]::ReadAllText($lower)
    $lowerHash = (Get-FileHash -LiteralPath $lower).Hash
    $app = Open-PortableEditor $State.Mount -Name $alternateDocument
    $saved = $false
    try {
        Assert-PortableEditorText $app $before "$Arm opened the original document through its case alias"
        Invoke-PortableCheck $Arm 'Set word wrap in editor' {
            Wait-PortableWrapMode $app 0 "$Arm before toggling word wrap"
            # Submit one toggle; observe its result without resending it.
            $posted = [OvlPortableEditor]::QueueMenuCommand($app.Main, 44022)
            if ($posted -ne 0) { throw "$Arm could not queue Notepad++ View > Word Wrap (Win32 $posted)" }
            Wait-PortableWrapMode $app 1 "$Arm after queuing word wrap"
        }
        Invoke-PortableCheck $Arm 'First document save copies up' {
            # SCI_DOCUMENTEND and WM_CHAR (!).
            if ([OvlPortableEditor]::Send($app.Editor, 2318, 0) -eq -1 -or
                [OvlPortableEditor]::Send($app.Editor, 0x102, 33) -eq -1) {
                throw 'Notepad++ could not append to the image document'
            }
            Assert-PortableSave $app $upper ($before + '!')
        }
        Invoke-PortableCheck $Arm 'Second save truncates the upper copy' {
            # SCI_SELECTALL and WM_CHAR replace the whole buffer with a single byte.
            if ([OvlPortableEditor]::Send($app.Editor, 2013, 0) -eq -1 -or
                [OvlPortableEditor]::Send($app.Editor, 0x102, [int][char]$savedDocument) -eq -1) {
                throw 'Notepad++ could not shorten the saved document'
            }
            Assert-PortableSave $app $upper $savedDocument
            if ((Get-FileHash -LiteralPath $lower).Hash -ne $lowerHash) { throw "$Arm modified the lower document" }
        }
        $saved = $true
    } finally {
        if ($saved) { Close-PortableEditor $app }
        else { Stop-Filesystem $app.Process }
    }
}

function Test-PortableEditorState([string] $Arm, $State, [switch] $Saved) {
    $path = Join-Path $relative $document
    $expected = [IO.File]::ReadAllText((Join-Path $fixture $path))
    if ($Saved) {
        $expected = $savedDocument
    } else {
        foreach ($entry in @($document, 'config.xml')) {
            if (Test-Path -LiteralPath (Join-Path (Join-Path $State.Upper $relative) $entry)) {
                throw "$Arm found a previous-session entry on the new MemFS upper: $entry"
            }
        }
    }
    if ([IO.File]::ReadAllText((Join-Path $State.Mount $path)) -cne $expected) {
        throw "$Arm reopened unexpected document contents (saved state expected: $Saved)"
    }
    if ($Saved) {
        foreach ($dir in @((Join-Path $State.Upper $relative), (Join-Path $State.Mount $relative))) {
            $entries = @(Get-ChildItem -LiteralPath $dir -File -Force | Where-Object {
                $_.Name.Equals($document, [StringComparison]::OrdinalIgnoreCase)
            })
            if ($entries.Count -ne 1) { throw "$Arm expected one spelling of $document under $dir, found $($entries.Count)" }
        }
        if ([IO.File]::ReadAllText((Join-Path (Join-Path $State.Mount $relative) $alternateDocument)) -cne $expected) {
            throw "$Arm did not resolve the case alias to the saved document"
        }
    }
    $app = Open-PortableEditor $State.Mount -Length ($utf8Bom.GetByteCount($expected))
    try {
        Assert-PortableEditorText $app $expected "$Arm reopened document"
        Wait-PortableWrapMode $app ([int]$Saved.IsPresent) "$Arm reopened editor"
    } finally { Close-PortableEditor $app }
    if ($Saved) {
        Write-Host "PASS portable Notepad++ $upperBackend/${Arm}: reopened saved document and word wrap after remount; lower unchanged"
    } else {
        Write-Host "PASS portable Notepad++ $upperBackend/${Arm}: new MemFS process at the same mount path reopens original document and settings"
    }
}

function Test-PortableSibling([string] $Arm, $State) {
    $name = Join-Path $siblingDir $document
    $path = Join-Path $relative $name
    foreach ($view in @($State.Lower, $State.Mount)) {
        if ([IO.File]::ReadAllText((Join-Path $view $path)) -cne $siblingText) {
            throw "$Arm read unexpected contents for the archived document in $view"
        }
    }
    # Read the actual editor buffer, not just the identically named tab.
    $app = Open-PortableEditor $State.Mount -Name $name -Length $siblingText.Length
    try { Assert-PortableEditorText $app $siblingText "$Arm archived document" }
    finally { Close-PortableEditor $app }
    if (Test-Path -LiteralPath (Join-Path $State.Upper $path)) {
        throw "$Arm unexpectedly copied the untouched archived document to the upper layer"
    }
    Write-Host "PASS portable Notepad++ $upperBackend/${Arm}: same-named archived document remained on lower and opened unchanged"
}

function New-PortableMount([string] $Arm, [string] $Tag, [string] $UpperPath = '',
                           [string] $ProfileExe, [string[]] $ProfileArgs) {
    $name = "$Tag-lower"
    $lower = Join-Path $WorkDir $name
    $d = $o = $null
    $watch = [Diagnostics.Stopwatch]::StartNew()
    try {
        $d = Start-Filesystem $Dwarfs @($image, $name, '-o', 'case_insensitive')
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
            if ($Arm -eq 'batch-upper') { $options += '--batch-upper-parents' }
            if ($Arm -eq 'lazy-write') { $options += '--lazy-write-copy-up' }
            $exe = $OverlayPath
            if ($ProfileExe) {
                $exe = $ProfileExe
                $options += $ProfileArgs
            }
            $o = Start-Filesystem $exe $options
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

$failures = [Collections.Generic.List[string]]::new()
# Preserve measurement order without letting an optional benchmark failure hide correctness results.
if ($ResultPath) {
    try {
        Invoke-PortableCheck 'All' 'Optional startup benchmark' {
            & (Join-Path $PSScriptRoot '../benchmark/portable-app.ps1') -ResultPath $ResultPath
        }
    } catch { $failures.Add($_.Exception.GetBaseException().Message) }
    try {
        Invoke-PortableCheck 'All' 'Optional save benchmark' {
            & (Join-Path $PSScriptRoot '../benchmark/portable-save.ps1') `
                -Path ([IO.Path]::ChangeExtension($ResultPath, '.profile-portable-save.csv'))
        }
    } catch { $failures.Add($_.Exception.GetBaseException().Message) }
    if ($ExtendedTrace) {
        try {
            Invoke-PortableCheck 'All' 'Optional save callback trace' {
                & (Join-Path $PSScriptRoot '../benchmark/portable-save-trace.ps1') -Sdk $Sdk `
                    -ResultPath ([IO.Path]::ChangeExtension($ResultPath, '.profile-portable-save-trace.csv'))
            }
        } catch { $failures.Add($_.Exception.GetBaseException().Message) }
    }
}
if ($LazyTracePath) {
    try {
        Invoke-PortableCheck 'All' 'Optional lazy first Save comparison' {
            & (Join-Path $PSScriptRoot '../benchmark/portable-save-trace.ps1') -Sdk $Sdk -LazyOnly `
                -ResultPath $LazyTracePath
        }
    } catch { $failures.Add($_.Exception.GetBaseException().Message) }
}
function Test-PortableUpper([string] $Arm, [string] $Tag, [string] $UpperPath = '') {
    $state = Invoke-PortableCheck $arm 'Initial mount' { New-PortableMount $arm "save-$Tag" $UpperPath }
    try {
        Invoke-PortableCheck $arm 'Edit and save document twice' { Save-PortableDocument $arm $state }
        Invoke-PortableCheck $arm 'Verify word wrap saved to upper' {
            Assert-PortableSettings $arm $state.Lower $state.Upper
        }
        $persistentUpper = $state.Upper
    } finally {
        Invoke-PortableCheck $arm 'Unmount after saving' { Remove-PortableMount $state }
    }
    $state = Invoke-PortableCheck $arm 'Remount with saved upper' { New-PortableMount $arm "reopen-$Tag" $persistentUpper }
    try {
        Invoke-PortableCheck $arm 'Reopen Unicode document, case alias and settings' { Test-PortableEditorState $arm $state -Saved }
        Invoke-PortableCheck $arm 'Open unchanged same-named archived document' { Test-PortableSibling $arm $state }
    } finally {
        Invoke-PortableCheck $arm 'Final unmount' { Remove-PortableMount $state }
    }
}

foreach ($upperBackend in @('NTFS', 'MemFS')) {
    foreach ($arm in @('default', 'batch')) {
        try {
            if ($upperBackend -eq 'MemFS') {
                # Keep one MemFS instance alive across both OverlayFS mounts.
                Invoke-PortableCheck $arm 'MemFS upper lifetime' {
                    Invoke-Memfs "memfs-$arm" -Body {
                        param($Upper)
                        Test-PortableUpper $arm "memfs-$arm" $Upper
                    }
                }
                # Reuse both mount paths but start an empty, independent MemFS.
                Invoke-PortableCheck $arm 'Reset MemFS and verify original document and settings' {
                    Invoke-Memfs "memfs-$arm" -Body {
                        param($Upper)
                        $state = New-PortableMount $arm "reopen-memfs-$arm" $Upper
                        try { Test-PortableEditorState $arm $state }
                        finally { Remove-PortableMount $state }
                    }
                }
            } else {
                Test-PortableUpper $arm "ntfs-$arm"
            }
        } catch {
            $failures.Add(('{0}/{1}: {2}' -f $upperBackend, $arm, $_.Exception.GetBaseException().Message))
        }
    }
}
$upperBackend = 'Shared'
try {
    Invoke-PortableCheck 'Both' 'Verify image hash' {
        if ((Get-FileHash -LiteralPath $image).Hash -ne $originalHash) { throw 'Portable Notepad++ image changed' }
    }
} catch { $failures.Add($_.Exception.GetBaseException().Message) }
if ($failures.Count) { throw "Portable Notepad++ checks failed: $($failures -join '; ')" }
