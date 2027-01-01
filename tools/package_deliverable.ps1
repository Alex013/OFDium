param(
    [string]$Configuration = "Release",
    [string]$Version = "0.1.0",
    [string]$BuildDir = "build/release"
)

$ErrorActionPreference = "Stop"
$root = Split-Path -Parent (Split-Path -Parent $MyInvocation.MyCommand.Path)
$binDir = Join-Path $root (Join-Path $BuildDir ("bin/" + $Configuration))
$dll = Join-Path $binDir "OFDium.dll"
if (-not (Test-Path $dll)) { throw "Missing build artifact: $dll" }

$stageName = "OFDium-$Version-win-x64"
$outRoot = Join-Path $root "out/deliverables"
$stage = Join-Path $outRoot $stageName
if (Test-Path $stage) { Remove-Item -Recurse -Force $stage }
foreach ($d in @("bin", "lib", "include/ofdium", "share/doc/ofdium")) {
    New-Item -ItemType Directory -Force -Path (Join-Path $stage $d) | Out-Null
}

$libCandidates = @(
    (Join-Path $root (Join-Path $BuildDir ($Configuration + "/OFDium.lib"))),
    (Join-Path $root (Join-Path $BuildDir ("bin/" + $Configuration + "/OFDium.lib")))
)
$lib = $libCandidates | Where-Object { Test-Path $_ } | Select-Object -First 1
if (-not $lib) { throw "Missing import library OFDium.lib under $BuildDir" }
Copy-Item (Join-Path $binDir "OFDium.dll") (Join-Path $stage "bin/OFDium.dll")
Copy-Item (Join-Path $binDir "ofdium-cli.exe") (Join-Path $stage "bin/ofdium-cli.exe")
Copy-Item $lib (Join-Path $stage "lib/OFDium.lib")
Copy-Item (Join-Path $root "include/ofdium/ofdium.h") (Join-Path $stage "include/ofdium/ofdium.h")

$docs = @(
    "README.md",
    "docs/04-ofd-writer-design.md",
    "docs/05-dll-api-design.md",
    "docs/08-integration-guide.md",
    "docs/09-limitations-and-known-issues.md",
    "docs/10-performance-comparison-report.md",
    "docs/quality-baseline.md",
    "docs/decisions.md",
    "docs/third-party-notices.md"
)
foreach ($doc in $docs) {
    $src = Join-Path $root $doc
    $name = Split-Path -Leaf $doc
    if ($name -eq "README.md") { $name = "README.md" }
    Copy-Item $src (Join-Path (Join-Path $stage "share/doc/ofdium") $name)
}
Copy-Item (Join-Path $root "third_party/zlib/LICENSE") (Join-Path $stage "share/doc/ofdium/zlib-LICENSE.txt")

$zip = Join-Path $outRoot ($stageName + ".zip")
if (Test-Path $zip) { Remove-Item -Force $zip }
Compress-Archive -Path $stage -DestinationPath $zip
Write-Output "deliverable: $stage"
Write-Output "archive:     $zip"
Get-ChildItem -Recurse -File $stage | ForEach-Object {
    Write-Output ("  " + $_.FullName.Substring($stage.Length + 1) + " (" + $_.Length + " B)")
}
