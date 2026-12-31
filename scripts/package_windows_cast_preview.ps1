# Package an already-built T99 development tree. No build, install or update
# manifest. Use a short, new destination for Windows PowerShell 5.1.
[CmdletBinding()]
param(
    [Parameter(Mandatory)][string]$BuildDir,
    [Parameter(Mandatory)][string]$ToolsRoot,
    [Parameter(Mandatory)][string]$UltraHdrRoot,
    [Parameter(Mandatory)][string]$Packages,
    [Parameter(Mandatory)][string]$Destination
)
Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'

$project = Split-Path -Parent $PSScriptRoot
$build = (Resolve-Path -LiteralPath $BuildDir).ProviderPath
$tools = (Resolve-Path -LiteralPath $ToolsRoot).ProviderPath
$uhdr = (Resolve-Path -LiteralPath $UltraHdrRoot).ProviderPath
$wheels = (Resolve-Path -LiteralPath $Packages).ProviderPath
$target = $ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($Destination)
if (Test-Path -LiteralPath $target) { throw "Preview destination already exists: $target" }
$target = $target.TrimEnd('\', '/')
$parent = [IO.Path]::GetDirectoryName($target)
$qt = Join-Path $tools 'Qt/6.11.2/msvc2022_64'
$python = Join-Path $tools 'python/runtime/tools'
$apps = @('SeriousShot.exe', 'SeriousShotUpdater.exe')
foreach ($source in @("$build/SeriousShot.exe", "$build/SeriousShotUpdater.exe",
        "$build/assets/fonts/NotoSansSC-VF.ttf", "$qt/bin/windeployqt.exe", "$python/python.exe",
        "$project/src/cast/worker.py", "$PSScriptRoot/package_windows_cast.py")) {
    if (-not (Test-Path -LiteralPath $source -PathType Leaf)) { throw "Missing preview input: $source" }
}

. "$PSScriptRoot/windows-dev-environment.ps1"
$env:Path = "$qt/bin;$env:Path"
$crt = Join-Path $env:VCToolsRedistDir 'x64/Microsoft.VC143.CRT'
# Keep the staging path short. Publish by a same-parent rename only after all
# tools and checks succeed; Directory.Move refuses an existing destination.
[IO.Directory]::CreateDirectory($parent) | Out-Null
$stage = Join-Path $parent ('.t99-' + [guid]::NewGuid().ToString('N').Substring(0, 10))
New-Item -ItemType Directory -Path $stage | Out-Null
try {
    foreach ($app in $apps) {
        Copy-Item -LiteralPath "$build/$app" -Destination $stage
        & "$qt/bin/windeployqt.exe" --release --compiler-runtime --no-translations --no-opengl-sw "$stage/$app"
        if ($LASTEXITCODE -ne 0) { throw "Qt deployment failed for $app (exit $LASTEXITCODE)" }
    }
    Get-ChildItem -LiteralPath $crt -Filter '*.dll' | Copy-Item -Destination $stage
    Copy-Item -LiteralPath "$build/assets" -Destination $stage -Recurse
    $licenses = New-Item -ItemType Directory -Path "$stage/licenses"
    foreach ($name in @('THIRD_PARTY_NOTICES.md', 'assets/licenses/Qt-Translations-BSD-3-Clause.txt',
            'assets/licenses/libsodium-LICENSE.txt', 'assets/licenses/libarchive-COPYING.txt',
            'assets/licenses/Intel-libvpl-LICENSE.txt', 'assets/fonts/OFL.txt', 'assets/color_profiles/CC0-1.0.txt')) {
        Copy-Item -LiteralPath "$project/$name" -Destination $licenses.FullName
    }
    Copy-Item -LiteralPath "$uhdr/LICENSE" -Destination "$stage/licenses/libultrahdr-LICENSE.txt"
    Copy-Item -LiteralPath "$uhdr/adobe-hdr-gain-map-license/NOTICE" -Destination "$stage/licenses/Adobe-NOTICE.txt"
    Copy-Item -LiteralPath "$uhdr/third_party/turbojpeg/LICENSE.md" -Destination "$stage/licenses/libjpeg-turbo-LICENSE.md"
    Copy-Item -LiteralPath "$tools/zlib/src/LICENSE" -Destination "$stage/licenses/zlib-LICENSE.txt"
    Copy-Item -LiteralPath "$qt/sbom" -Destination $licenses.FullName -Recurse

    & "$python/python.exe" -I -S -B "$PSScriptRoot/package_windows_cast.py" --python-root $python --packages $wheels --worker "$project/src/cast/worker.py" --destination "$stage/cast"
    if ($LASTEXITCODE -ne 0) { throw "Cast packaging failed (exit $LASTEXITCODE)" }
    if (Test-Path -LiteralPath "$stage/cast/python.exe") { throw 'Unexpected standalone Python launcher' }
    foreach ($name in @('Qt6Core.dll', 'Qt6Gui.dll', 'Qt6Widgets.dll', 'Qt6Network.dll',
            'platforms/qwindows.dll', 'msvcp140.dll', 'vcruntime140.dll', 'cast/worker.py',
            'cast/python312.dll', 'cast/python312._pth', 'cast/python312.zip')) {
        if (-not (Test-Path -LiteralPath "$stage/$name" -PathType Leaf)) { throw "Missing preview file: $name" }
    }
    'Local T99 development preview. Qt 6.11.2 is dynamically linked. License and source distribution review pending.' |
        Set-Content -LiteralPath "$stage/DEVELOPMENT_BUILD.txt" -Encoding utf8
    $apps + @('cast/worker.py', 'cast/python312.dll') | ForEach-Object {
        $hash = (Get-FileHash -LiteralPath "$stage/$_" -Algorithm SHA256).Hash
        "$hash  $_"
    } | Set-Content -LiteralPath "$stage/SHA256.txt" -Encoding ascii
    [IO.Directory]::Move($stage, $target)
} catch {
    throw "Preview packaging failed in $stage. $($_.Exception.Message)"
}
Write-Output "Package=$target"
