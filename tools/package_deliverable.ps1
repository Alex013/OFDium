param(
    [string]$Configuration = "Release",
    [string]$Version = "",
    [string]$BuildDir = "build/release",
    [string]$OutRoot = "out/deliverables",
    [string]$CMake = ""
)

# OFDium deliverable packaging script (D-44, D-55).
# Design constraints:
# - Version comes only from numeric macros in include/ofdium/ofdium.h; -Version must match.
# - Stage via cmake --install so install layout and package content stay identical.
# - Never delete unverified directories; stage/zip in unique temp paths, then replace safely.
# - Package only /MD release configurations; /MDd Debug CRT is not redistributable and is refused.
# - Inspect real PE imports and required VC++ runtime presence; never install or redistribute CRT/MuPDF.
# Note: ASCII-only comments keep Windows PowerShell 5.1 parsing safe for UTF-8 without BOM files.

$ErrorActionPreference = "Stop"
$root = Split-Path -Parent (Split-Path -Parent $MyInvocation.MyCommand.Path)

function Get-PublicHeaderVersion {
    param([string]$HeaderPath)
    if (-not (Test-Path -LiteralPath $HeaderPath -PathType Leaf)) {
        throw "Public header not found: $HeaderPath"
    }
    $text = [System.IO.File]::ReadAllText($HeaderPath, [System.Text.Encoding]::UTF8)
    $values = @{}
    foreach ($part in @("MAJOR", "MINOR", "PATCH")) {
        $m = [regex]::Match($text, "#define\s+OFDIUM_VERSION_$part\s+([0-9]+)u?")
        if (-not $m.Success) { throw "OFDIUM_VERSION_$part macro not found in $HeaderPath" }
        $values[$part] = [int]$m.Groups[1].Value
    }
    $ms = [regex]::Match($text, '#define\s+OFDIUM_VERSION_STRING\s+"([^"]+)"')
    if (-not $ms.Success) { throw "OFDIUM_VERSION_STRING macro not found in $HeaderPath" }
    $derived = "$($values['MAJOR']).$($values['MINOR']).$($values['PATCH'])"
    $declared = $ms.Groups[1].Value
    if ($declared -ne $derived) {
        throw "OFDIUM_VERSION_STRING ($declared) mismatches numeric macros ($derived)"
    }
    return @{
        Major = [int]$values['MAJOR']
        Minor = [int]$values['MINOR']
        Patch = [int]$values['PATCH']
        Version = $derived
        Quad = "$derived.0"
        Comma = "$($values['MAJOR']),$($values['MINOR']),$($values['PATCH']),0"
    }
}

function Resolve-FromRoot {
    param([string]$PathValue, [string]$RootPath)
    if ([System.IO.Path]::IsPathRooted($PathValue)) {
        return [System.IO.Path]::GetFullPath($PathValue)
    }
    return [System.IO.Path]::GetFullPath((Join-Path $RootPath $PathValue))
}

function Assert-SafeChildPath {
    param([string]$PathValue, [string]$ParentExpected, [string]$LeafExpected)
    $full = [System.IO.Path]::GetFullPath($PathValue)
    $parent = [System.IO.Path]::GetDirectoryName($full)
    $leaf = [System.IO.Path]::GetFileName($full)
    $expectedParent = [System.IO.Path]::GetFullPath($ParentExpected)
    if (-not [string]::Equals($parent, $expectedParent, [System.StringComparison]::OrdinalIgnoreCase)) {
        throw "Unsafe path outside expected parent: $full (expected parent: $expectedParent)"
    }
    if (-not [string]::Equals($leaf, $LeafExpected, [System.StringComparison]::OrdinalIgnoreCase)) {
        throw "Unsafe path leaf: $full (expected leaf: $LeafExpected)"
    }
    return $full
}

function Get-CacheValue {
    param([string]$CachePath, [string]$Name)
    if (-not (Test-Path -LiteralPath $CachePath -PathType Leaf)) { return $null }
    $pattern = "^" + [regex]::Escape($Name) + ":[^=]*=(.*)$"
    $hit = Select-String -LiteralPath $CachePath -Pattern $pattern | Select-Object -First 1
    if ($null -eq $hit) { return $null }
    return $hit.Matches[0].Groups[1].Value.Trim()
}

function Get-DumpbinPath {
    param([string]$BuildDirFull)
    $linker = Get-CacheValue (Join-Path $BuildDirFull "CMakeCache.txt") "CMAKE_LINKER"
    if ($linker -and ($linker -notmatch "NOTFOUND$")) {
        $linkerFull = [System.IO.Path]::GetFullPath($linker)
        $candidate = Join-Path ([System.IO.Path]::GetDirectoryName($linkerFull)) "dumpbin.exe"
        if (Test-Path -LiteralPath $candidate -PathType Leaf) { return $candidate }
    }
    $cmd = Get-Command dumpbin.exe -ErrorAction SilentlyContinue
    if ($null -ne $cmd) { return $cmd.Source }
    throw "dumpbin.exe not found; cannot verify runtime dependencies of packaged binaries"
}

function Get-PeImports {
    param([string]$Dumpbin, [string]$BinaryPath)
    $output = & $Dumpbin /nologo /dependents $BinaryPath 2>&1
    if ($LASTEXITCODE -ne 0) {
        throw "dumpbin /dependents failed for $BinaryPath (exit $LASTEXITCODE)"
    }
    $imports = @()
    $inDeps = $false
    foreach ($line in $output) {
        $s = [string]$line
        if ($s -match "Image has the following dependencies:") { $inDeps = $true; continue }
        if ($inDeps) {
            if ($s -match "^\s*Summary\s*$") { $inDeps = $false; continue }
            $m = [regex]::Match($s, "^\s+([A-Za-z0-9_.-]+\.dll)\s*$", [System.Text.RegularExpressions.RegexOptions]::IgnoreCase)
            if ($m.Success) { $imports += $m.Groups[1].Value.ToLowerInvariant() }
        }
    }
    if ($imports.Count -eq 0) { throw "No PE imports parsed from $BinaryPath" }
    return $imports
}

function Test-BinaryDependencies {
    param([string]$Dumpbin, [string]$BinaryPath, [string[]]$AllowedLocalDlls)
    $imports = Get-PeImports $Dumpbin $BinaryPath
    $systemDlls = @(
        "advapi32.dll", "bcrypt.dll", "comdlg32.dll", "crypt32.dll", "gdi32.dll",
        "kernel32.dll", "msvcrt.dll", "ncrypt.dll", "ole32.dll", "oleaut32.dll",
        "psapi.dll", "rpcrt4.dll", "shell32.dll", "shlwapi.dll", "ucrtbase.dll",
        "user32.dll", "winmm.dll", "ws2_32.dll"
    )
    $runtime = @()
    $resolved = @()
    foreach ($name in $imports) {
        if ($AllowedLocalDlls -contains $name) {
            $resolved += $name
            continue
        }
        if ($name -like "api-ms-win-*") {
            $resolved += $name
            continue
        }
        if ($systemDlls -contains $name) {
            $resolved += $name
            continue
        }
        if ($name -match "^(msvcp140|vcruntime140|vcruntime140_1|concrt140)\.dll$") {
            $runtime += $name
            $resolved += $name
            continue
        }
        if ($name -match "^(msvcp140d|vcruntime140d|vcruntime140_1d|concrt140d|ucrtbased)\.dll$") {
            throw "Unsupported debug CRT dependency $name in $BinaryPath; /MDd Debug binaries cannot be redistributed"
        }
        if ($name -match "(^|[-_])mupdf|libthirdparty") {
            throw "Unexpected MuPDF DLL dependency $name in $BinaryPath; MuPDF must remain statically linked"
        }
        throw "Unexpected runtime dependency $name in $BinaryPath; script does not redistribute third-party DLLs"
    }
    $sys32 = Join-Path $env:SystemRoot "System32"
    if (-not (Test-Path -LiteralPath $sys32 -PathType Container)) {
        throw "Windows System32 directory not found: $sys32"
    }
    $missing = @()
    foreach ($name in $runtime) {
        if (-not (Test-Path -LiteralPath (Join-Path $sys32 $name) -PathType Leaf)) { $missing += $name }
    }
    if (-not (Test-Path -LiteralPath (Join-Path $sys32 "ucrtbase.dll") -PathType Leaf)) {
        $missing += "ucrtbase.dll"
    }
    if ($missing.Count -gt 0) {
        throw ("Missing required runtime DLL(s) in " + $sys32 + ": " + ($missing -join ", ") +
               ". Install Microsoft Visual C++ 2016-2022 Redistributable (x64) manually; " +
               "this script does not install system components or redistribute runtime files.")
    }
    return @{ Imports = $resolved; Runtime = $runtime }
}

# 1) Validate parameters, version and inputs before deleting or moving anything.
if ($Configuration -eq "Debug") {
    throw "Refusing to package Debug configuration: it uses /MDd debug CRT, which is not redistributable"
}
if (@("Release", "RelWithDebInfo", "MinSizeRel") -notcontains $Configuration) {
    throw "Unsupported Configuration: $Configuration"
}
$headerPath = Join-Path $root "include/ofdium/ofdium.h"
$hv = Get-PublicHeaderVersion $headerPath
if ([string]::IsNullOrWhiteSpace($Version)) {
    $Version = $hv.Version
}
if ($Version -notmatch "^[0-9]+\.[0-9]+\.[0-9]+$") {
    throw "Version must be MAJOR.MINOR.PATCH (got: $Version)"
}
if ($Version -ne $hv.Version) {
    throw "Version $Version does not match public header version $($hv.Version)"
}

$buildDirFull = Resolve-FromRoot $BuildDir $root
if (-not (Test-Path -LiteralPath $buildDirFull -PathType Container)) {
    throw "Build directory not found: $buildDirFull"
}
$cachePath = Join-Path $buildDirFull "CMakeCache.txt"
if (-not (Test-Path -LiteralPath $cachePath -PathType Leaf)) {
    throw "CMakeCache.txt not found under build directory: $buildDirFull"
}
$asanEnabled = Get-CacheValue $cachePath "OFDIUM_ENABLE_ASAN"
if ($asanEnabled -and ($asanEnabled.ToUpperInvariant() -eq "ON" -or $asanEnabled -eq "1" -or $asanEnabled.ToUpperInvariant() -eq "TRUE")) {
    throw "Refusing to package AddressSanitizer build: ASan runtime is not a deliverable dependency"
}
$binDir = Join-Path $buildDirFull ("bin/" + $Configuration)
$dll = Join-Path $binDir "OFDium.dll"
$cli = Join-Path $binDir "ofdium-cli.exe"
if (-not (Test-Path -LiteralPath $dll -PathType Leaf)) { throw "Missing build artifact: $dll" }
if (-not (Test-Path -LiteralPath $cli -PathType Leaf)) { throw "Missing build artifact: $cli" }

if ([string]::IsNullOrWhiteSpace($CMake)) {
    $CMake = Get-CacheValue $cachePath "CMAKE_COMMAND"
}
if ([string]::IsNullOrWhiteSpace($CMake) -or ($CMake -match "NOTFOUND$")) {
    $cmd = Get-Command cmake.exe -ErrorAction SilentlyContinue
    if ($null -ne $cmd) { $CMake = $cmd.Source }
}
if ([string]::IsNullOrWhiteSpace($CMake) -or -not (Test-Path -LiteralPath $CMake -PathType Leaf)) {
    throw "CMake executable not found; pass -CMake or ensure CMAKE_COMMAND is recorded in CMakeCache.txt"
}
$dumpbin = Get-DumpbinPath $buildDirFull

$outRootFull = Resolve-FromRoot $OutRoot $root
$outRootTrimmed = $outRootFull.TrimEnd([char[]]@('\', '/'))
if ($outRootTrimmed.Length -le 3) {
    throw "OutRoot must not be a drive or filesystem root: $outRootFull"
}
$stageName = "OFDium-$Version-win-x64"
if ($stageName -notmatch "^OFDium-[0-9]+\.[0-9]+\.[0-9]+-win-x64$") {
    throw "Invalid stage name derived from version: $stageName"
}
$stage = Assert-SafeChildPath (Join-Path $outRootFull $stageName) $outRootFull $stageName
$zipName = $stageName + ".zip"
$zip = Assert-SafeChildPath (Join-Path $outRootFull $zipName) $outRootFull $zipName
# Existing deliverable paths are never overwritten or deleted, even if the name matches this version.
if (Test-Path -LiteralPath $stage) {
    throw "Refusing to overwrite existing deliverable directory: $stage; choose a new -OutRoot"
}
if (Test-Path -LiteralPath $zip) {
    throw "Refusing to overwrite existing archive: $zip; choose a new -OutRoot"
}
New-Item -ItemType Directory -Force -Path $outRootFull | Out-Null
$token = [Guid]::NewGuid().ToString("N")
$tmpRootName = ".stage-" + $token
$zipTmpName = ".zip-" + $token + ".zip"
$tmpRoot = Assert-SafeChildPath (Join-Path $outRootFull $tmpRootName) $outRootFull $tmpRootName
$stageTmp = Assert-SafeChildPath (Join-Path $tmpRoot $stageName) $tmpRoot $stageName
$zipTmp = Assert-SafeChildPath (Join-Path $outRootFull $zipTmpName) $outRootFull $zipTmpName

# 2) Install into a fresh unique staging directory; failures never touch existing stage/zip.
New-Item -ItemType Directory -Path $stageTmp -Force | Out-Null
try {
    & $CMake --install $buildDirFull --config $Configuration --prefix $stageTmp
    if ($LASTEXITCODE -ne 0) {
        throw "cmake --install failed with exit code $LASTEXITCODE"
    }

    $requiredFiles = @(
        "bin/OFDium.dll",
        "bin/ofdium-cli.exe",
        "lib/OFDium.lib",
        "include/ofdium/ofdium.h",
        "share/doc/ofdium/README.md",
        "share/doc/ofdium/third-party-notices.md",
        "share/doc/ofdium/zlib-LICENSE.txt"
    )
    foreach ($rel in $requiredFiles) {
        $full = Join-Path $stageTmp $rel
        if (-not (Test-Path -LiteralPath $full -PathType Leaf)) {
            throw "Installed layout incomplete; missing: $rel"
        }
    }

    $stagedHeader = Get-PublicHeaderVersion (Join-Path $stageTmp "include/ofdium/ofdium.h")
    if ($stagedHeader.Version -ne $Version) {
        throw "Installed header version $($stagedHeader.Version) does not match requested $Version"
    }

    # 3) DLL version resource must match public header numeric macros.
    $vi = (Get-Item -LiteralPath (Join-Path $stageTmp "bin/OFDium.dll")).VersionInfo
    $fileRaw = $vi.FileVersionRaw.ToString()
    $prodRaw = $vi.ProductVersionRaw.ToString()
    if ($fileRaw -ne $hv.Quad -or $prodRaw -ne $hv.Quad) {
        throw "DLL version resource mismatch: FileVersionRaw=$fileRaw ProductVersionRaw=$prodRaw expected=$($hv.Quad)"
    }

    # 4) Check real PE imports: MuPDF stays static; VC++ runtime must exist, never copied or installed.
    $dllDeps = Test-BinaryDependencies $dumpbin (Join-Path $stageTmp "bin/OFDium.dll") @()
    $cliDeps = Test-BinaryDependencies $dumpbin (Join-Path $stageTmp "bin/ofdium-cli.exe") @("ofdium.dll")
    $allRuntime = @($dllDeps.Runtime + $cliDeps.Runtime) | Sort-Object -Unique

    # 5) Build zip (root folder = versioned stage name), then publish only to verified-absent paths.
    Compress-Archive -LiteralPath $stageTmp -DestinationPath $zipTmp
    if (-not (Test-Path -LiteralPath $zipTmp -PathType Leaf)) {
        throw "Failed to create archive: $zipTmp"
    }
    if (Test-Path -LiteralPath $stage) {
        throw "Refusing to overwrite existing deliverable directory: $stage"
    }
    if (Test-Path -LiteralPath $zip) {
        throw "Refusing to overwrite existing archive: $zip"
    }
    # Directory.Move/File.Move never merge or overwrite an existing target (no Move-Item merge semantics).
    [System.IO.Directory]::Move($stageTmp, $stage)
    try {
        [System.IO.File]::Move($zipTmp, $zip)
    } catch {
        try { [System.IO.Directory]::Move($stage, $stageTmp) } catch { }
        throw
    }

    Write-Output "runtime dependencies:"
    Write-Output ("  OFDium.dll: " + ($dllDeps.Imports -join ", "))
    Write-Output ("  ofdium-cli.exe: " + ($cliDeps.Imports -join ", "))
    Write-Output ("  required VC++ x64 runtime (verified in System32, NOT redistributed): " + ($allRuntime -join ", "))
    Write-Output "  No MuPDF DLL dependency in OFDium.dll or ofdium-cli.exe (MuPDF 1.28.7 and zlib 1.3.2 statically linked)"
    Write-Output "deliverable: $stage"
    Write-Output "archive:     $zip"
    Get-ChildItem -LiteralPath $stage -Recurse -File | ForEach-Object {
        Write-Output ("  " + $_.FullName.Substring($stage.Length + 1) + " (" + $_.Length + " B)")
    }
} finally {
    # Only this invocation's unique temp paths are cleaned up; pre-existing stage/zip are never touched.
    if ($zipTmp -and (Test-Path -LiteralPath $zipTmp)) {
        Remove-Item -LiteralPath $zipTmp -Force
    }
    if ($tmpRoot -and (Test-Path -LiteralPath $tmpRoot)) {
        Remove-Item -LiteralPath $tmpRoot -Recurse -Force
    }
}
