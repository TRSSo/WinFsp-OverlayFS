# Exercise the retry policy without network delays or a transient real server.
$ErrorActionPreference = 'Stop'
. (Join-Path $PSScriptRoot '../scripts/download.ps1')

function Invoke-WebRequest {
    [CmdletBinding()]
    param([uri] $Uri, [string] $OutFile, [int] $ConnectionTimeoutSeconds, [int] $OperationTimeoutSeconds)
    $script:requests++
    [IO.File]::WriteAllText($OutFile, 'partial transfer')
    $failure = $script:responses.Dequeue()
    if ($null -ne $failure) { throw $failure }
    [IO.File]::WriteAllText($OutFile, 'verified payload')
}

function Start-Sleep([int] $Seconds) { $script:waits.Add($Seconds) }

function New-HttpError([int] $Status, [int] $RetryAfter = 0) {
    $response = [Net.Http.HttpResponseMessage]::new([Net.HttpStatusCode]$Status)
    if ($RetryAfter) {
        $response.Headers.RetryAfter = [Net.Http.Headers.RetryConditionHeaderValue]::new([TimeSpan]::FromSeconds($RetryAfter))
    }
    [Microsoft.PowerShell.Commands.HttpResponseException]::new("HTTP $Status", $response)
}

function Test-Download(
    [string] $Name, [object[]] $Responses, [int[]] $Waits,
    [string] $Sha256 = $payloadHash, [string] $GitBlob, [string] $ExpectedError
) {
    $script:requests = 0
    $script:responses = [Collections.Generic.Queue[object]]::new()
    foreach ($entry in $Responses) { $script:responses.Enqueue($entry) }
    $script:waits = [Collections.Generic.List[int]]::new()
    $path = Join-Path $work "$Name.bin"
    $errorText = $null
    try {
        $download = @{ Uri = 'https://example.invalid/fixture'; Path = $path; Sha256 = $Sha256 }
        if ($GitBlob) { $download.GitBlob = $GitBlob }
        Get-VerifiedDownload @download -WarningAction SilentlyContinue
    } catch {
        $errorText = $_.Exception.Message
    }
    if ($script:requests -ne $Responses.Count -or ($script:waits -join ',') -ne ($Waits -join ',')) {
        throw "$Name attempted $script:requests requests with delays $($script:waits -join ',')"
    }
    if ($ExpectedError) {
        if ($errorText -notlike "*$ExpectedError*" -or [IO.File]::Exists($path)) {
            throw "$Name did not fail cleanly: $errorText"
        }
    } elseif ($errorText -or [IO.File]::ReadAllText($path) -cne 'verified payload') {
        throw "$Name did not publish the verified download: $errorText"
    }
    if (@(Get-ChildItem -LiteralPath $work -Filter "$Name.bin.download-*").Count) {
        throw "$Name left a partial download"
    }
    Write-Host "PASS download retry / $Name"
}

$work = Join-Path ([IO.Path]::GetTempPath()) ("download-test-" + [guid]::NewGuid())
$null = [IO.Directory]::CreateDirectory($work)
try {
    $seed = Join-Path $work 'payload'
    [IO.File]::WriteAllText($seed, 'verified payload')
    $payloadHash = (Get-FileHash -LiteralPath $seed -Algorithm SHA256).Hash
    Test-Download 'success' @($null) @()
    Test-Download 'recovered' @((New-HttpError 503), [TimeoutException]::new('stall'), $null) @(2, 4)
    Test-Download 'exhausted' @((New-HttpError 502), (New-HttpError 504), (New-HttpError 503)) @(2, 4) -ExpectedError 'HTTP 503'
    Test-Download 'rate-limited' @((New-HttpError 429 5), $null) @(5)
    Test-Download 'long-retry-after' @((New-HttpError 429 90)) @() -ExpectedError 'HTTP 429'
    Test-Download 'not-found' @((New-HttpError 404)) @() -ExpectedError 'HTTP 404'
    Test-Download 'forbidden' @((New-HttpError 403)) @() -ExpectedError 'HTTP 403'
    Test-Download 'local-io' @([IO.IOException]::new('local write failed')) @() -ExpectedError 'local write failed'
    Test-Download 'cancelled' @([OperationCanceledException]::new('cancelled by caller')) @() -ExpectedError 'cancelled by caller'
    Test-Download 'sha-mismatch' @($null) @() -Sha256 ('0' * 64) -ExpectedError 'SHA256 mismatch'
    Test-Download 'blob-mismatch' @($null) @() -GitBlob ('0' * 40) -ExpectedError 'Git blob hash mismatch'
} finally {
    [IO.Directory]::Delete($work, $true)
}
