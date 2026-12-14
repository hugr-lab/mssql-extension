@echo off
rem Spec 096 lab: run the probe once per run (its parameters change per run), then stay up: a guest executable that
rem exits is restarted by Service Fabric.
powershell.exe -NoProfile -ExecutionPolicy Bypass -Command "[Net.ServicePointManager]::SecurityProtocol=[Net.SecurityProtocolType]::Tls12; if ($env:PROBE_URL) { $p = Join-Path $env:TEMP probe.ps1; Invoke-WebRequest -UseBasicParsing -Uri $env:PROBE_URL -OutFile $p; & $p }; while ($true) { Start-Sleep -Seconds 3600 }"
