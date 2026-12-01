param(
    [Parameter(Mandatory = $true)]
    [string]$IrDirectory,
    [string]$LeviLaminaRoot = "",
    [string]$GeneratorRoot = "",
    [string]$Output = "artifacts/regenerated",
    [string]$AbiRoot = "",
    # The check relinks, which is slow; a surface that is knowingly mid-change can skip it.
    [switch]$SkipUnexportedCheck,
    # Raise the regression floor to the surface just generated. Deliberate, not automatic:
    # the floor is what a later drop is measured against.
    [switch]$UpdateBaseline
)
if ([string]::IsNullOrWhiteSpace($LeviLaminaRoot)) {
    $LeviLaminaRoot = Join-Path $PSScriptRoot "..\..\Third\LeviLamina"
}

$ErrorActionPreference = "Stop"

# Windows refuses to remove a directory that is any process's working directory, and an
# idle shell or MSBuild node sitting in Generated/ is enough. Regeneration only needs the
# directory to end up holding exactly the new files, so fall back to emptying it.
function Reset-GeneratedDirectory([string]$Path) {
    if (-not (Test-Path $Path)) {
        New-Item -ItemType Directory -Force -Path $Path | Out-Null
        return
    }

    try {
        Remove-Item $Path -Recurse -Force -ErrorAction Stop
        New-Item -ItemType Directory -Force -Path $Path | Out-Null
        return
    } catch {
        Write-Warning "could not remove $Path (a process is using it); emptying it instead"
    }

    Get-ChildItem $Path -Force | Remove-Item -Recurse -Force
}

$RepoRoot = (Resolve-Path (Join-Path $PSScriptRoot "..")).Path
$IrDirectory = (Resolve-Path $IrDirectory).Path
if ([string]::IsNullOrWhiteSpace($GeneratorRoot)) {
    $GeneratorRoot = (Resolve-Path (Join-Path $RepoRoot "..\Binding.Generator")).Path
} else {
    $GeneratorRoot = (Resolve-Path $GeneratorRoot).Path
}
$LeviLaminaRoot = (Resolve-Path $LeviLaminaRoot).Path
$Output = if ([System.IO.Path]::IsPathRooted($Output)) { $Output } else { Join-Path $RepoRoot $Output }

$Manifest = Join-Path $IrDirectory "ir-manifest.json"
if (-not (Test-Path $Manifest)) {
    throw "ir-manifest.json was not found under $IrDirectory."
}

$AbiRoot = if ([string]::IsNullOrWhiteSpace($AbiRoot)) {
    Join-Path (Split-Path $RepoRoot -Parent) "Binding.Abi"
} else {
    (Resolve-Path $AbiRoot).Path
}
$AbiHeader = Join-Path $AbiRoot "native\hosihikari_abi.h"
if (-not (Test-Path $AbiHeader)) {
    throw "hosihikari_abi.h was not found under $AbiRoot."
}

$GeneratorProject = Join-Path $GeneratorRoot "src\Hosihikari.Binding.Generator\Hosihikari.Binding.Generator.csproj"
dotnet run --project $GeneratorProject -c Release -- emit $Manifest $IrDirectory $Output --native-root $LeviLaminaRoot --link-carrier --ll-allocator --abi-header $AbiHeader
if ($LASTEXITCODE -ne 0) {
    throw "The generator exited with $LASTEXITCODE."
}

$InteropGenerated = Join-Path $RepoRoot "src\Hosihikari.Binding.LeviLamina.Interop\Generated"
$ShimTarget = Join-Path $RepoRoot "native\BindingShim\generated\win-x64-server\levilamina"
$CoverageTarget = Join-Path $RepoRoot "coverage"

Reset-GeneratedDirectory $InteropGenerated
Copy-Item (Join-Path $Output "interop\levilamina\*") $InteropGenerated -Recurse -Force

Reset-GeneratedDirectory $ShimTarget
Copy-Item (Join-Path $Output "shim\win-x64-server\levilamina\*") $ShimTarget -Recurse -Force

New-Item -ItemType Directory -Force -Path $CoverageTarget | Out-Null
Copy-Item (Join-Path $Output "coverage\manifest.jsonl") $CoverageTarget -Force
Copy-Item (Join-Path $Output "coverage\summary.json") $CoverageTarget -Force

$Summary = Get-Content (Join-Path $CoverageTarget "summary.json") -Raw | ConvertFrom-Json
$Header = Join-Path $ShimTarget "binding_table.h"
$Functions = (Select-String -Path $Header -Pattern '\(\*hs_' -AllMatches).Count
$CarrierCommit = (& git -C $LeviLaminaRoot rev-parse HEAD).Trim()
$GeneratorVersion = (& dotnet run --project $GeneratorProject -c Release -- version).Trim()

$Provenance = [ordered]@{
    generator = $GeneratorVersion
    irVersion = $Summary.irVersion
    irManifestSha256 = $Summary.irManifestSha256
    carrierCommit = $CarrierCommit
    surface = "levilamina"
    configuration = "win-x64-server"
    mode = "link-carrier"
    tableVersion = 1
    functions = $Functions
    coverageManifestSha256 = $Summary.manifestSha256
}
$ProvenancePath = Join-Path $CoverageTarget "provenance.json"
[System.IO.File]::WriteAllText(
    $ProvenancePath,
    ($Provenance | ConvertTo-Json),
    (New-Object System.Text.UTF8Encoding($false)))

$HashFiles = @()
$HashFiles += Get-ChildItem $InteropGenerated -Recurse -Filter "*.g.cs"
$HashFiles += Get-ChildItem $ShimTarget -File
$HashFiles += Get-Item (Join-Path $CoverageTarget "manifest.jsonl"), (Join-Path $CoverageTarget "summary.json")
$HashLines = foreach ($File in $HashFiles | Sort-Object FullName) {
    $Relative = $File.FullName.Substring($RepoRoot.Length + 1).Replace('\', '/')
    $Hash = (Get-FileHash $File.FullName -Algorithm SHA256).Hash.ToLowerInvariant()
    "$Hash  $Relative"
}
[System.IO.File]::WriteAllText(
    (Join-Path $CoverageTarget "generated.sha256"),
    (($HashLines -join "`n") + "`n"),
    (New-Object System.Text.UTF8Encoding($false)))

$Baseline = Get-Content (Join-Path $CoverageTarget "baseline.json") -Raw | ConvertFrom-Json
if ($UpdateBaseline) {
    $Baseline = [ordered]@{
        irVersion         = $Summary.irVersion
        configuration     = $Summary.configurations | Select-Object -First 1
        declarationsBound = $Summary.declarations.bound
        membersBound      = $Summary.members.bound
        functions         = $Functions
    }
    [System.IO.File]::WriteAllText(
        (Join-Path $CoverageTarget "baseline.json"),
        ($Baseline | ConvertTo-Json) + [Environment]::NewLine,
        (New-Object System.Text.UTF8Encoding($false)))
    Write-Output "Baseline raised to $Functions functions, $($Summary.declarations.bound) declarations, $($Summary.members.bound) members at IR $($Summary.irVersion)."
}
else {
    if ($Baseline.irVersion -ne $Summary.irVersion) {
        # The counts are not comparable across an IR format change, so a floor from another
        # version measures the wrong thing — say so rather than let it look like a guard.
        Write-Warning "baseline.json is from IR $($Baseline.irVersion), this run is $($Summary.irVersion); re-run with -UpdateBaseline to restore the floor."
    }
    if ($Summary.declarations.bound -lt $Baseline.declarationsBound -or
        $Summary.members.bound -lt $Baseline.membersBound -or
        $Functions -lt $Baseline.functions) {
        Write-Warning "Generated coverage is below coverage/baseline.json; review the change before updating the baseline."
    }
}

Write-Output "Regenerated: $Functions functions, $($Summary.declarations.bound) bound declarations, $($Summary.members.bound) bound members."

# The unexported list decides which members are refused. If the carrier moved under it the
# surface still emits, then fails to link — often several commits later, because the list is
# only consulted for members that reach the link. Check it here, where the emitter that could
# still be re-run sits.
if (-not $SkipUnexportedCheck) {
    & (Join-Path $PSScriptRoot "check-unexported.ps1") -LeviLaminaRoot $LeviLaminaRoot
    if ($LASTEXITCODE -ne 0) {
        throw "The unexported list is out of date; re-run with -Update to fold the link result in, then regenerate."
    }
}

Write-Output "Review the diff, then run scripts/verify_generated.py."
