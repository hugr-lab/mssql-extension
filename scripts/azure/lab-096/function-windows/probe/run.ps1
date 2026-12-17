# Spec 096's lab: an HTTP function that runs probe.ps1 in the function's own process environment (Windows,
# Consumption: App Service on Windows) -- the identity variables, the endpoint's answers, an ATTACH with that token.
#
# The run's values are app settings, written by `lab.sh run` and removed after it (issue #791): nothing of a request
# is used but the run's stamp, only compared with PROBE_URL (a request on an instance started before the settings
# changed is told to try again). The function key starts the probe lab.sh configured, and nothing else.
using namespace System.Net
param($Request, $TriggerMetadata)
function Reply([HttpStatusCode]$code, [string]$body) {
    Push-OutputBinding -Name Response -Value ([HttpResponseContext]@{ StatusCode = $code; Body = $body })
}
if (-not $env:PROBE_URL) { Reply NotFound 'no run configured (lab.sh run sets one)'; return }
$stamp = [string]$Request.Query.stamp
if (-not $stamp -or -not $env:PROBE_URL.Contains("/$stamp/")) { Reply Conflict "this run's settings are not applied here yet"; return }
if (-not $env:LAB_ARTIFACTS -or -not $env:PROBE_URL.StartsWith($env:LAB_ARTIFACTS)) { Reply BadRequest 'PROBE_URL is not in the lab storage account'; return }
$script = Join-Path ([System.IO.Path]::GetTempPath()) 'probe.ps1'
Invoke-WebRequest -Uri $env:PROBE_URL -OutFile $script -TimeoutSec 60 -UseBasicParsing
$out = & $script 2>&1 | Out-String
Reply OK $out.Substring([Math]::Max(0, $out.Length - 4000))
