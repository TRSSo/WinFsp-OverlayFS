# Shared by the Windows CI entry point and standalone test/benchmark scripts.
function Get-DownloadRetryDelay([Exception] $Error, [int] $Backoff) {
    $transportFailure = $false
    for ($cause = $Error; $null -ne $cause; $cause = $cause.InnerException) {
        if ($cause -is [Microsoft.PowerShell.Commands.HttpResponseException]) {
            if ([int]$cause.Response.StatusCode -notin @(408, 429, 500, 502, 503, 504)) { return }
            $retryAfter = $cause.Response.Headers.RetryAfter
            if ($retryAfter) {
                $seconds = if ($null -ne $retryAfter.Delta) {
                    $retryAfter.Delta.TotalSeconds
                } elseif ($null -ne $retryAfter.Date) {
                    ($retryAfter.Date - [DateTimeOffset]::UtcNow).TotalSeconds
                } else { 0 }
                # Don't cut short a long Retry-After or let it hang a CI job.
                if ($seconds -gt 30) { return }
                return [int][Math]::Max($Backoff, [Math]::Ceiling($seconds))
            }
            return $Backoff
        }
        if ($cause -is [Net.Http.HttpRequestException] -and $null -ne $cause.StatusCode) {
            if ([int]$cause.StatusCode -in @(408, 429, 500, 502, 503, 504)) { return $Backoff }
            return
        }
        if ($cause -is [TimeoutException] -or
            ($cause -is [Net.Sockets.SocketException] -and
             $cause.SocketErrorCode -in @('TimedOut', 'ConnectionReset', 'ConnectionAborted', 'TryAgain')) -or
            (($cause -is [Net.Http.HttpRequestException] -or $cause -is [Net.Http.HttpIOException]) -and
             $cause.HttpRequestError -in @('ConnectionError', 'NameResolutionError', 'ResponseEnded'))) {
            $transportFailure = $true
        }
    }
    if ($transportFailure) { return $Backoff }
}

function Get-VerifiedDownload {
    [CmdletBinding()]
    param(
        [Parameter(Mandatory)] [uri] $Uri,
        [Parameter(Mandatory)] [string] $Path,
        [ValidatePattern('^[0-9a-fA-F]{64}$')] [string] $Sha256,
        [ValidatePattern('^[0-9a-fA-F]{40}$')] [string] $GitBlob
    )

    $destination = $ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($Path)
    $partial = "$destination.download-$([guid]::NewGuid().ToString('N'))"
    $name = [IO.Path]::GetFileName($destination)
    try {
        for ($attempt = 1; ; $attempt++) {
            try {
                Invoke-WebRequest -Uri $Uri -OutFile $partial -ConnectionTimeoutSeconds 45 -OperationTimeoutSeconds 45 -ErrorAction Stop
                break
            } catch {
                if ($attempt -ge 3) { throw }
                $delay = Get-DownloadRetryDelay $_.Exception (2 * $attempt)
                if ($null -eq $delay) { throw }
                [IO.File]::Delete($partial)
                Write-Warning "Download $name failed (attempt $attempt/3); retrying in $delay s."
                Start-Sleep -Seconds $delay
            }
        }

        # Integrity and local filesystem failures never enter the retry loop.
        if ($Sha256 -and (Get-FileHash -LiteralPath $partial -Algorithm SHA256).Hash -ne $Sha256) {
            throw "SHA256 mismatch: $name"
        }
        if ($GitBlob) {
            $blob = & git hash-object --no-filters $partial
            if ($LASTEXITCODE -ne 0 -or $blob -ne $GitBlob) {
                throw "Git blob hash mismatch: $name"
            }
        }
        [IO.File]::Move($partial, $destination, $true)
    } finally {
        [IO.File]::Delete($partial)
    }
}
