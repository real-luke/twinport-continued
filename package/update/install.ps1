# Puts a new vodka-coop.exe and story_probe.asi into an installed TwinPort, and their fingerprints in hashes.json.
param([string]$TwinPort)
$ErrorActionPreference = 'Stop'
$files = [ordered]@{ 'vodka-coop.exe' = 'vodka-coop.exe'; 'shvi/plugins/story_probe.asi' = 'story_probe.asi' }

if (!$TwinPort) {
    $TwinPort = @("$PSScriptRoot\..", $PSScriptRoot, 'D:\Games\Grand Theft Auto VI\TwinPort') |
        Where-Object { Test-Path -LiteralPath (Join-Path $_ 'payload\1.1.5\hashes.json') } | Select-Object -First 1
}
while (!$TwinPort -or !(Test-Path -LiteralPath (Join-Path $TwinPort 'payload\1.1.5\hashes.json'))) {
    $TwinPort = (Read-Host 'Path of your TwinPort folder (the one with TwinPort.exe)').Trim('"', ' ')
}
$TwinPort = (Resolve-Path -LiteralPath $TwinPort).ProviderPath
if (Get-Process -Name 'vodka-coop', 'TwinPort' -ErrorAction SilentlyContinue) {
    throw 'Close the game and TwinPort first, then run this again.'
}

$payload = Join-Path $TwinPort 'payload\1.1.5'
$list = Join-Path $payload 'hashes.json'
$backup = Join-Path $TwinPort ('backup-' + (Get-Date -Format 'yyyyMMdd-HHmmss'))
[void][IO.Directory]::CreateDirectory($backup)
Copy-Item -LiteralPath $list -Destination $backup
$hashes = Get-Content -Raw -LiteralPath $list | ConvertFrom-Json
foreach ($name in $files.Keys) {
    $new = Join-Path $PSScriptRoot $files[$name]
    $old = Join-Path $payload $name
    if (Test-Path -LiteralPath $old) { Copy-Item -LiteralPath $old -Destination $backup }
    [void][IO.Directory]::CreateDirectory((Split-Path -Parent $old))
    Copy-Item -LiteralPath $new -Destination $old -Force
    $hash = (Get-FileHash -LiteralPath $old -Algorithm SHA256).Hash
    $hashes | Add-Member -NotePropertyName $name -NotePropertyValue $hash -Force
    Write-Host "Updated $name"
}
[IO.File]::WriteAllText($list, ($hashes | ConvertTo-Json))
Write-Host "Done. The previous files are in $backup"
