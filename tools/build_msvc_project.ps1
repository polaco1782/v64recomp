param(
    [Parameter(Mandatory = $true)][string]$Game,
    [ValidateSet('Release', 'Debug')][string]$Configuration = 'Release',
    [ValidateSet('Configure', 'Build', 'Rebuild', 'Clean')][string]$Action = 'Build'
)
$ErrorActionPreference = 'Stop'
$repo = Split-Path $PSScriptRoot -Parent
if ($Game -notmatch '^[a-z0-9][a-z0-9-]*$') { throw "Invalid game ID: $Game" }
if ($Game -ne 'none' -and !(Test-Path (Join-Path $repo "games\$Game\CMakeLists.txt"))) {
    throw "Unknown game: $Game"
}
$mode = $Configuration.ToLowerInvariant()
$buildDirectory = Join-Path $repo "build\msvc\$mode"
$targets = if ($Game -eq 'none') {
    @('recomp_runtime', 'recomp_jpeg', 'recomp_audio', 'recomp_renderer')
} else { @($Game) }
function Invoke-Checked([string]$Program, [string[]]$Arguments) {
    & $Program @Arguments
    if ($LASTEXITCODE -ne 0) { throw "$Program failed with exit code $LASTEXITCODE" }
}
$vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
$vs = & $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
if (!$vs) { throw 'Visual Studio C++ x64 tools were not found.' }
$cmake = Join-Path $vs 'Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe'
if (!(Test-Path $cmake)) { $cmake = (Get-Command cmake -ErrorAction Stop).Source }
function Clear-ProjectOutputs {
    $msbuild = Join-Path $vs 'MSBuild\Current\Bin\MSBuild.exe'
    foreach ($target in $targets) {
        $project = if ($Game -eq 'none') { "$buildDirectory\$target.vcxproj" } else {
            "$buildDirectory\games\$Game\$target.vcxproj"
        }
        if (Test-Path -LiteralPath $project) {
            Invoke-Checked $msbuild @($project, '/nologo', '/v:minimal', '/t:Clean',
                "/p:Configuration=$Configuration", '/p:Platform=x64', '/p:BuildProjectReferences=false')
        }
    }
}
if ($Action -eq 'Clean' -and !(Test-Path -LiteralPath $buildDirectory)) { return }
$major = (& $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationVersion).Split('.')[0]
$generator = switch ($major) {
    '18' { 'Visual Studio 18 2026' }
    '17' { 'Visual Studio 17 2022' }
    default { throw 'Visual Studio 2022 or newer is required.' }
}

# Solution builds can dispatch several projects concurrently into this CMake tree.
$parent = New-Item -ItemType Directory -Force (Split-Path $buildDirectory -Parent)
$lockPath = Join-Path $parent.FullName "$mode.lock"
$lock = $null
while (!$lock) {
    try {
        $lock = [IO.File]::Open($lockPath, 'OpenOrCreate', 'ReadWrite', 'None')
    } catch [IO.IOException] {
        if (($_.Exception.HResult -band 0xffff) -ne 32) { throw }
        Start-Sleep -Milliseconds 250
    }
}
try {
    if ($Action -eq 'Clean') {
        Clear-ProjectOutputs
        return
    }
    if (!$env:VCPKG_ROOT) {
        $env:VCPKG_ROOT = Join-Path $vs 'VC\vcpkg'
        if (!(Test-Path "$env:VCPKG_ROOT\vcpkg.exe")) {
            $env:VCPKG_ROOT = Join-Path $repo 'build\deps\vcpkg'
        }
    }
    if (!(Test-Path "$env:VCPKG_ROOT\scripts\buildsystems\vcpkg.cmake") -or
        !(Test-Path "$repo\build\vcpkg_installed\x64-windows\share\PThreads4W\PThreads4WConfig.cmake")) {
        throw 'Run .\tools\setup_windows.ps1 first to install the Windows dependencies.'
    }
    Push-Location $repo
    try {
        Invoke-Checked $cmake @('--preset', "windows-msvc-$mode", '-G', $generator, "-DRECOMP_GAME=$Game")
        if ($Action -eq 'Configure') { return }
        if ($Action -eq 'Rebuild') { Clear-ProjectOutputs }
        Invoke-Checked $cmake (@('--build', '--preset', "windows-msvc-$mode", '--target') + $targets)
    } finally {
        Pop-Location
    }
} finally {
    $lock.Dispose()
}
