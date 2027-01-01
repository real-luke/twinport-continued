# Stage the TwinPort package. It supports VODKA Continued 1.1.5 only: payload\1.1.5 and its versions.json entry.
param(
    [Parameter(Mandatory = $true)][string]$Destination,
    # The official vodka-win64.zip, or an unmodified folder extracted from it.
    [string]$UpstreamZip,
    [string]$UpstreamDir,
    # Pinned hashes for the official archive when the upstream host is unavailable in CI.
    [string]$UpstreamHashes,
    [Parameter(Mandatory = $true)][string]$HostExe,
    [Parameter(Mandatory = $true)][string]$CoreDll,
    [Parameter(Mandatory = $true)][string]$PluginAsi,
    [Parameter(Mandatory = $true)][string]$NativeTable,
    [Parameter(Mandatory = $true)][string]$LauncherExe,
    # TwinPortClient.exe (labs\remote\build.ps1): the Remote client, started with --host by TwinPort.exe.
    # Left out of 0.8.0 (Remote waits for a later version): omit it and no remote folder is shipped.
    [string]$RemoteExe
)
. "$PSScriptRoot\common.ps1"

$VodkaVersion = '1.1.5'
# The official vodka-continued-win64.zip, and its vodka-continued.exe to accept an extracted folder instead.
$UpstreamSha256 = '4326AFFAEB2796C209F64518490B2C024860BDA5DBB43DEF6421DCDAC7E570BE'
$UpstreamHashesSha256 = '2E10ED179E441F4AE13797871ADE46C3D2B33C6C93F99715AB6DB61D6D7D8FB3'
$releases = @{ '70414A14A0CA3FE88D0A6420F4A66ACBEF43332F0F5714FA4583EB1FF790C9ED' = $VodkaVersion }
$upstreamInputs = @($UpstreamZip, $UpstreamDir, $UpstreamHashes)
if (@($upstreamInputs | Where-Object { $_ }).Count -ne 1) {
    throw 'Pass exactly one of -UpstreamZip, -UpstreamDir, or -UpstreamHashes.'
}
if ($UpstreamZip) { Assert-Digest $UpstreamZip $UpstreamSha256 }
if ($UpstreamHashes) { Assert-Digest $UpstreamHashes $UpstreamHashesSha256 }
$root = $ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($Destination)
$versionsPath = Join-Path $root 'versions.json'
if (Test-Path -LiteralPath $root) { throw "Destination already exists: $root" }
Assert-NormalDirectory (Split-Path -Parent $root)
# Player layout: TwinPort.exe and README.txt on top, the launcher's scripts in app\, binaries in payload\.
foreach ($dir in @('app', 'payload')) { [void][IO.Directory]::CreateDirectory((Join-Path $root $dir)) }
foreach ($file in @('common.ps1', 'launcher.ps1', 'switch-mode.ps1', 'status.ps1', 'play.ps1', 'uninstall.ps1', 'update.ps1')) {
    Copy-Item -LiteralPath (Join-Path $PSScriptRoot $file) -Destination (Join-Path $root 'app')
}
Copy-Item -LiteralPath "$PSScriptRoot\runtimes.json" -Destination (Join-Path $root 'payload')
Copy-Item -LiteralPath "$PSScriptRoot\README.txt" -Destination $root
Copy-Item -LiteralPath $LauncherExe -Destination (Join-Path $root 'TwinPort.exe')
$project = Split-Path -Parent $PSScriptRoot
foreach ($file in @('THIRD_PARTY_NOTICES.md', 'licenses', 'lang')) {
    Copy-Item -LiteralPath (Join-Path $project $file) -Destination $root -Recurse
}
Copy-Item -LiteralPath (Join-Path $project 'LICENSE') -Destination (Join-Path $root 'licenses\TwinPort-MIT.txt')
# The Remote client's bundled licenses ship only with the client.
if (!$RemoteExe) { Remove-Item -LiteralPath (Join-Path $root 'licenses\remote') -Recurse }
$payload = Join-Path $root "payload\$VodkaVersion"
[void][IO.Directory]::CreateDirectory($payload)

$files = [ordered]@{
    'vodka-coop.exe' = $HostExe
    'shvi/shvi_core.dll' = $CoreDll
    'shvi/plugins/story_probe.asi' = $PluginAsi
}
if ($RemoteExe) { $files['remote/TwinPortClient.exe'] = $RemoteExe }
# The unmodified NativeDB table of ScriptHook VI (CC BY 4.0, see THIRD_PARTY_NOTICES.md).
Assert-Digest $NativeTable '4CF36D398780C4BC669EB61CEBBCDF2D92EB7C75423119FA1D4561264198F4F7'
$files['shvi/natives/1794606036.json'] = $NativeTable
# SDL_GameControllerDB (zlib), filtered by tools/make-gamecontrollerdb.py: the co-op game's SDL reads it, nothing is downloaded.
$files['gamecontrollerdb.txt'] = "$PSScriptRoot\gamecontrollerdb.txt"
$hashes = [ordered]@{}
foreach ($file in $files.GetEnumerator()) {
    $target = Join-Path $payload $file.Key
    [void][IO.Directory]::CreateDirectory((Split-Path -Parent $target))
    Copy-Item -LiteralPath $file.Value -Destination $target
    $hashes[$file.Key] = (Get-FileHash -LiteralPath $target -Algorithm SHA256).Hash
}
Copy-Item -LiteralPath "$PSScriptRoot\game-build.json" -Destination $payload

if ($UpstreamDir) {
    $upstream = (Resolve-Path -LiteralPath $UpstreamDir).ProviderPath
    $vodkaHash = (Get-FileHash -LiteralPath (Join-Path $upstream 'vodka-continued.exe') -Algorithm SHA256).Hash
    if ($releases[$vodkaHash] -ne $VodkaVersion) { throw "Not an official VODKA $VodkaVersion folder: $upstream" }
    foreach ($file in Get-ChildItem -LiteralPath (Join-Path $upstream 'shader-replace') -Recurse -File) {
        $name = 'shader-replace/' + $file.FullName.Substring($upstream.Length + 16).Replace('\', '/')
        $hashes[$name] = (Get-FileHash -LiteralPath $file.FullName -Algorithm SHA256).Hash
    }
} elseif ($UpstreamHashes) {
    $metadata = Get-Content -LiteralPath $UpstreamHashes -Raw | ConvertFrom-Json
    if (([string]$metadata.archive_sha256).ToUpperInvariant() -ne $UpstreamSha256) {
        throw 'Shader hash metadata is for a different VODKA archive.'
    }
    $vodkaHash = ([string]$metadata.vodka_exe_sha256).ToUpperInvariant()
    if ($releases[$vodkaHash] -ne $VodkaVersion) { throw 'Shader hash metadata does not identify official VODKA 1.1.5.' }
    $shaderCount = 0
    foreach ($entry in $metadata.shader_replacements.PSObject.Properties) {
        if ($entry.Name -notmatch '^shader-replace/(?:[A-Za-z0-9_.-]+/)*[A-Za-z0-9_.-]+$' -or
            ([string]$entry.Value) -notmatch '^[A-Fa-f0-9]{64}$') {
            throw "Invalid shader fingerprint metadata entry: $($entry.Name)"
        }
        $hashes[$entry.Name] = ([string]$entry.Value).ToUpperInvariant()
        $shaderCount++
    }
    if (!$shaderCount) { throw 'Shader hash metadata contains no shader replacements.' }
} else {
Add-Type -AssemblyName System.IO.Compression.FileSystem
$zip = [IO.Compression.ZipFile]::OpenRead((Resolve-Path -LiteralPath $UpstreamZip).ProviderPath)
try {
    $vodka = $zip.GetEntry('vodka-continued.exe')
    if (!$vodka) { throw 'The VODKA Continued archive has no vodka-continued.exe.' }
    $sha = [Security.Cryptography.SHA256]::Create()
    $stream = $vodka.Open()
    try { $vodkaHash = [BitConverter]::ToString($sha.ComputeHash($stream)).Replace('-', '') }
    finally { $stream.Dispose(); $sha.Dispose() }
    foreach ($entry in $zip.Entries) {
        if ($entry.FullName -notmatch '^shader-replace/(?:[A-Za-z0-9_.-]+/)*[A-Za-z0-9_.-]+$' -or
            $entry.FullName -match '(?:^|/)\.\.?(/|$)') { continue }
        # Hash only: the user's own VODKA folder has the same files and app\common.ps1 copies them.
        $sha = [Security.Cryptography.SHA256]::Create()
        $stream = $entry.Open()
        try { $hashes[$entry.FullName] = [BitConverter]::ToString($sha.ComputeHash($stream)).Replace('-', '') }
        finally { $stream.Dispose(); $sha.Dispose() }
    }
} finally { $zip.Dispose() }
}
if ($hashes.Count -eq $files.Count + 1) { throw 'Verified VODKA archive did not contain shader replacements.' }
$hashes | ConvertTo-Json | Set-Content -LiteralPath "$payload\hashes.json" -Encoding ASCII
# The plugin finds the package root by this file: keep it even with one version.
@{ $vodkaHash = $VodkaVersion } | ConvertTo-Json | Set-Content -LiteralPath $versionsPath -Encoding ASCII
# Every shipped file with its SHA-256: app\update.ps1 removes a file a later version no longer ships only while it is
# still this one, so a file the player changed is never deleted. Written last, after every other file.
$inventory = [ordered]@{}
foreach ($file in Get-ChildItem -LiteralPath $root -Recurse -File -Force | Sort-Object { $_.FullName.ToUpperInvariant() }) {
    $inventory[$file.FullName.Substring($root.TrimEnd('\').Length + 1).Replace('\', '/')] = (Get-FileHash -LiteralPath $file.FullName -Algorithm SHA256).Hash
}
$inventory | ConvertTo-Json | Set-Content -LiteralPath (Join-Path $root 'inventory.json') -Encoding ASCII
Write-Output "Staged VODKA $VodkaVersion ($($hashes.Count) verified payload paths) at $root"
