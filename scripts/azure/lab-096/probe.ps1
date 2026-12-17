# Spec 096's lab probe on Windows: probe.sh's twin, for the platforms that run a Windows process -- a Windows function
# app (App Service on Windows) and a Service Fabric node. The same inputs, the same report: the identity variables, the
# endpoint's answers without the token's text, then DuckDB with the extension attached with that token.
$ErrorActionPreference = 'Continue'
# Windows PowerShell 5.1 (a Service Fabric node) as well as PowerShell 7 (a function app): TLS 1.2 for the downloads, no
# -SkipHttpErrorCheck there (an error status is read from the exception), basic parsing (no browser engine).
[Net.ServicePointManager]::SecurityProtocol = [Net.SecurityProtocolType]::Tls12 -bor [Net.SecurityProtocolType]'Tls13'
$ps7 = $PSVersionTable.PSVersion.Major -ge 7
$resource = if ($env:PROBE_RESOURCE) { $env:PROBE_RESOURCE } else { 'https://database.windows.net/' }
$work = Join-Path ([System.IO.Path]::GetTempPath()) ("probe-" + [guid]::NewGuid())
New-Item -ItemType Directory -Path $work | Out-Null
$report = New-Object System.Collections.Generic.List[string]
$script:token = $null
function Say([string]$line) { $report.Add($line); Write-Output $line }

# A token answer with its secret parts replaced by their length and its own token's claims shown; the first token of
# the run is kept for the ATTACH (the platform's endpoint is asked before the metadata service).
function Redact([string]$raw) {
    $script:last = $null
    try { $body = $raw | ConvertFrom-Json } catch { return $raw.Substring(0, [Math]::Min(2000, $raw.Length)) }
    $own = $null
    foreach ($k in 'access_token', 'refresh_token', 'id_token') {
        if ($body.PSObject.Properties.Name -contains $k) {
            if ($k -eq 'access_token') { $own = [string]$body.$k; $script:last = $own; if (-not $script:token) { $script:token = $own } }
            $body.$k = "<redacted, $($body.$k.Length) characters>"
        }
    }
    if ($own -and $own.Split('.').Count -eq 3) {
        $p = $own.Split('.')[1].Replace('-', '+').Replace('_', '/')
        while ($p.Length % 4) { $p += '=' }
        try {
            $claims = [Text.Encoding]::UTF8.GetString([Convert]::FromBase64String($p)) | ConvertFrom-Json
            $body | Add-Member -NotePropertyName _claims -NotePropertyValue ($claims | Select-Object aud, iss, exp, iat, oid, appid, xms_mirid, idtyp) -Force
        } catch {}
    }
    return ($body | ConvertTo-Json -Depth 4)
}

function Ask([string]$label, [string]$uri, [hashtable]$headers, [string]$method = 'GET', $form = $null) {
    Say ''; Say "== $label"
    $sw = [Diagnostics.Stopwatch]::StartNew()
    $call = @{ Uri = $uri; Headers = $headers; Method = $method; TimeoutSec = 20; UseBasicParsing = $true }
    if ($form) { $call.Body = $form }
    if ($ps7) { $call.SkipHttpErrorCheck = $true }
    try {
        $r = Invoke-WebRequest @call
        $status = [int]$r.StatusCode; $headersOut = $r.Headers; $content = [string]$r.Content
    } catch {
        $resp = $_.Exception.Response
        if (-not $resp) { Say "request failed after $($sw.ElapsedMilliseconds) ms: $($_.Exception.Message)"; return }
        $status = [int]$resp.StatusCode; $headersOut = @{}
        foreach ($k in $resp.Headers.AllKeys) { $headersOut[$k] = $resp.Headers[$k] }
        $content = (New-Object IO.StreamReader($resp.GetResponseStream())).ReadToEnd()
    }
    Say "status $status; elapsed $($sw.ElapsedMilliseconds) ms"
    foreach ($h in $headersOut.Keys) { if ($h -notmatch 'secret|authorization') { Say "${h}: $($headersOut[$h])" } }
    Say (Redact $content)
    if ($script:last) { Say "-> a token ($($script:last.Length) characters)" }
}

Say "== platform: $($env:PROBE_PLATFORM); $((Get-Date).ToUniversalTime().ToString('o')); $([Environment]::OSVersion.VersionString)"
Say ''; Say '== identity variables'
foreach ($v in 'IDENTITY_ENDPOINT', 'IDENTITY_HEADER', 'IDENTITY_SERVER_THUMBPRINT', 'IDENTITY_API_VERSION', 'IMDS_ENDPOINT',
    'MSI_ENDPOINT', 'MSI_SECRET', 'AZURE_CLIENT_ID', 'WEBSITE_SITE_NAME', 'Fabric_ApplicationName', 'Fabric_NodeName') {
    $val = [Environment]::GetEnvironmentVariable($v)
    if ($val) { if ($v -in 'IDENTITY_HEADER', 'MSI_SECRET') { $val = "<set, $($val.Length) characters>" }; Say "$v=$val" }
}
$q = 'resource=' + [Uri]::EscapeDataString($resource)
if ($env:IDENTITY_ENDPOINT -and $env:IDENTITY_SERVER_THUMBPRINT) {
    # Service Fabric (spec 096 rule 1): the endpoint's certificate pinned by thumbprint; header secret.
    $api = if ($env:IDENTITY_API_VERSION) { $env:IDENTITY_API_VERSION } else { '2019-07-01-preview' }
    # The endpoint's certificate is pinned by thumbprint. A script block as the callback runs on no runspace in
    # Windows PowerShell's TLS thread (the request fails "on a send"): a compiled callback instead. PowerShell 7's
    # Invoke-WebRequest takes no such callback, and skipping the check would send the header secret to whatever answers
    # (issue #791): there the endpoint is not asked. launch.cmd runs Windows PowerShell 5.1.
    $pinned = $false
    if ($ps7) {
        Say "PowerShell 7: the endpoint's certificate cannot be pinned here, so it is not asked (run under Windows PowerShell 5.1)"
    } else {
        try {
            Add-Type -TypeDefinition @"
using System; using System.Net; using System.Net.Security; using System.Security.Cryptography.X509Certificates;
public static class LabPin {
    static string thumbprint;
    static bool Check(object s, X509Certificate c, X509Chain ch, SslPolicyErrors e) {
        // Process-wide in Windows PowerShell: a certificate that verifies passes (the downloads, the report's upload),
        // and the identity endpoint's passes by its thumbprint (Microsoft's sample does the same).
        return e == SslPolicyErrors.None ||
               (c != null && string.Equals(c.GetCertHashString(), thumbprint, StringComparison.OrdinalIgnoreCase));
    }
    public static void Enable(string t) {
        thumbprint = t;
        ServicePointManager.ServerCertificateValidationCallback = Check;
    }
}
"@
            [LabPin]::Enable($env:IDENTITY_SERVER_THUMBPRINT)
            $pinned = $true
            Say "(the endpoint's certificate pinned to IDENTITY_SERVER_THUMBPRINT)"
        } catch { Say "could not pin the endpoint's certificate, so it is not asked: $($_.Exception.Message)" }
    }
    if ($pinned) { Ask 'Service Fabric form' "$($env:IDENTITY_ENDPOINT)?api-version=$api&$q" @{ secret = $env:IDENTITY_HEADER } }
} elseif ($env:IDENTITY_ENDPOINT -and $env:IDENTITY_HEADER) {
    Ask 'App Service form, system-assigned' "$($env:IDENTITY_ENDPOINT)?api-version=2019-08-01&$q" @{ 'X-IDENTITY-HEADER' = $env:IDENTITY_HEADER }
    if ($env:UAMI_CLIENT_ID) {
        Ask 'App Service form, user-assigned' "$($env:IDENTITY_ENDPOINT)?api-version=2019-08-01&$q&client_id=$($env:UAMI_CLIENT_ID)" @{ 'X-IDENTITY-HEADER' = $env:IDENTITY_HEADER }
    }
}
Ask 'IMDS, system-assigned' "http://169.254.169.254/metadata/identity/oauth2/token?api-version=2018-02-01&$q" @{ Metadata = 'true' }

if ($script:token -and $env:EXT_URL -and $env:CLI_URL -and $env:SQL_SERVER) {
    Say ''; Say '== DuckDB with the extension, attached with the token'
    $ext = Join-Path $work 'mssql.duckdb_extension'; $cli = Join-Path $work 'duckdb.exe'; $sql = Join-Path $work 'probe.sql'
    Invoke-WebRequest -Uri $env:EXT_URL -OutFile $ext -TimeoutSec 300 -UseBasicParsing
    Invoke-WebRequest -Uri $env:CLI_URL -OutFile $cli -TimeoutSec 300 -UseBasicParsing
    $extSql = $ext.Replace('\', '/')
    if ($env:SQL_URL) {
        (Invoke-WebRequest -Uri $env:SQL_URL -TimeoutSec 60 -UseBasicParsing).Content.Replace('{EXTENSION}', $extSql).Replace('{SQL_SERVER}', $env:SQL_SERVER).Replace('{SQL_DATABASE}', $env:SQL_DATABASE) | Set-Content $sql
    } else {
        @("LOAD '$extSql';",
          "ATTACH 'Server=$($env:SQL_SERVER);Database=$($env:SQL_DATABASE)' AS lab (TYPE mssql, ACCESS_TOKEN '$($script:token)');",
          "SELECT * FROM mssql_scan('lab', 'SELECT SUSER_SNAME() AS login_name, DB_NAME() AS database_name');") | Set-Content $sql
    }
    $out = & $cli -unsigned -no-agent -csv -bail -c ".read $($sql.Replace('\', '/'))" 2>&1 | Out-String
    Say "duckdb exit $LASTEXITCODE"
    Say ($out -replace 'eyJ[A-Za-z0-9._-]{20,}', '<token>')
}

if ($env:RESULT_URL) {
    $text = [string]::Join("`n", $report)
    Invoke-WebRequest -Uri $env:RESULT_URL -Method Put -Headers @{ 'x-ms-blob-type' = 'BlockBlob' } -Body ([Text.Encoding]::UTF8.GetBytes($text)) -ContentType 'text/plain; charset=utf-8' -TimeoutSec 60 -UseBasicParsing | Out-Null
    Write-Output '(report uploaded)'
}
Remove-Item -Recurse -Force $work -ErrorAction SilentlyContinue
