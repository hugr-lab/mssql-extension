# Spec 096's lab: an HTTP function that runs probe.ps1 in the function's own process environment (Windows,
# Consumption: App Service on Windows) -- the identity variables, the endpoint's answers, an ATTACH with that token.
using namespace System.Net
param($Request, $TriggerMetadata)
$params = $Request.Body
foreach ($k in 'PROBE_PLATFORM', 'PROBE_URL', 'RESULT_URL', 'SQL_SERVER', 'SQL_DATABASE', 'UAMI_CLIENT_ID', 'EXT_URL', 'CLI_URL', 'SQL_URL', 'PROBE_RESOURCE') {
    # A warm worker keeps the last run's variables: each one set or cleared.
    [Environment]::SetEnvironmentVariable($k, $(if ($params.$k) { [string]$params.$k } else { $null }))
}
# Only the lab's own storage account (LAB_ARTIFACTS, an app setting): the function key alone runs nothing else.
if (-not $env:PROBE_URL -or -not $env:PROBE_URL.StartsWith($env:LAB_ARTIFACTS)) {
    Push-OutputBinding -Name Response -Value ([HttpResponseContext]@{ StatusCode = [HttpStatusCode]::BadRequest; Body = 'PROBE_URL is not in the lab storage account' })
    return
}
$script = Join-Path ([System.IO.Path]::GetTempPath()) 'probe.ps1'
Invoke-WebRequest -Uri $env:PROBE_URL -OutFile $script -TimeoutSec 60 -UseBasicParsing
$out = & $script 2>&1 | Out-String
Push-OutputBinding -Name Response -Value ([HttpResponseContext]@{ StatusCode = [HttpStatusCode]::OK; Body = $out.Substring([Math]::Max(0, $out.Length - 4000)) })
