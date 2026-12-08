param(
    [Parameter(Mandatory = $true)]
    [string]$ServerRoot,
    [string]$GeneratorRoot = "",
    [string]$LeviLaminaRoot = "",
    [string]$LlvmRoot = "$env:LOCALAPPDATA\Temp\hosihikari-llvm\clang+llvm-23.1.0-x86_64-pc-windows-msvc",
    [int]$TimeoutSeconds = 120
)

$ErrorActionPreference = "Stop"

$RepoRoot = (Resolve-Path (Join-Path $PSScriptRoot "..")).Path
$ServerRoot = (Resolve-Path $ServerRoot).Path
if ([string]::IsNullOrWhiteSpace($GeneratorRoot)) {
    $GeneratorRoot = (Resolve-Path (Join-Path $RepoRoot "..\Binding.Generator")).Path
} else {
    $GeneratorRoot = (Resolve-Path $GeneratorRoot).Path
}
if ([string]::IsNullOrWhiteSpace($LeviLaminaRoot)) {
    $LeviLaminaRoot = (Resolve-Path (Join-Path $RepoRoot "..\Third\LeviLamina")).Path
} else {
    $LeviLaminaRoot = (Resolve-Path $LeviLaminaRoot).Path
}

$ServerExecutable = Join-Path $ServerRoot "bedrock_server_mod.exe"
if (-not (Test-Path $ServerExecutable)) {
    throw "bedrock_server_mod.exe was not found under $ServerRoot."
}

dotnet build (Join-Path $RepoRoot "Hosihikari.Binding.LeviLamina.slnx") -c Release --nologo -v:q
if ($LASTEXITCODE -ne 0) {
    throw "dotnet build failed with exit code $LASTEXITCODE."
}
& (Join-Path $RepoRoot "native\BindingShim\build.ps1") -LlvmRoot $LlvmRoot -GeneratorRoot $GeneratorRoot -LeviLaminaRoot $LeviLaminaRoot
if ($LASTEXITCODE -ne 0) {
    throw "the shim build failed with exit code $LASTEXITCODE."
}

$InteropDll = Join-Path $RepoRoot "src\Hosihikari.Binding.LeviLamina.Interop\bin\Release\net10.0\Hosihikari.Binding.LeviLamina.Interop.dll"
$AbiDll = Join-Path (Split-Path $InteropDll -Parent) "Hosihikari.Binding.Abi.dll"
$ShimDll = Join-Path $RepoRoot "artifacts\native\Hosihikari.Binding.LeviLamina.Shim.dll"
$PluginSource = Join-Path $RepoRoot "tests\runtime-smoke"
$PluginTarget = Join-Path $ServerRoot "mods\shim-smoke"
$DataTarget = Join-Path $ServerRoot "data\hosihikari\shim-smoke"

foreach ($file in @($InteropDll, $AbiDll, $ShimDll, (Join-Path $PluginSource "main.cs"), (Join-Path $PluginSource "manifest.json"), (Join-Path $PluginSource "hosihikari.json"))) {
    if (-not (Test-Path $file)) {
        throw "Runtime smoke input is missing: $file"
    }
}

if (Test-Path $PluginTarget) {
    Remove-Item $PluginTarget -Recurse -Force
}
New-Item -ItemType Directory -Force -Path $PluginTarget | Out-Null
Copy-Item (Join-Path $PluginSource "main.cs") $PluginTarget -Force
Copy-Item (Join-Path $PluginSource "manifest.json") $PluginTarget -Force
Copy-Item (Join-Path $PluginSource "hosihikari.json") $PluginTarget -Force
Copy-Item $InteropDll $PluginTarget -Force
Copy-Item $AbiDll $PluginTarget -Force
Copy-Item $ShimDll $PluginTarget -Force

# The C# host under mods/hosihikari carries its own copy of the interop and shim DLLs, and
# its carrier loads the shim from its own directory; the loader also resolves the interop
# assembly identity to the host's copy. A stale pair shadows the fresh deploy and one of the
# two table-size checks fails. Refresh the host's copies too.
$HostTarget = Join-Path $ServerRoot "mods\hosihikari"
if (Test-Path $HostTarget) {
    Copy-Item $InteropDll $HostTarget -Force
    Copy-Item $AbiDll $HostTarget -Force
    Copy-Item $ShimDll $HostTarget -Force
}

if (Test-Path $DataTarget) {
    Remove-Item $DataTarget -Recurse -Force
}

# The C# host can reuse a previously compiled assembly next to the plugin sources;
# drop it so this run compiles the main.cs copied above.
Remove-Item (Join-Path $ServerRoot "plugins\shim_smoke.dll") -Force -ErrorAction SilentlyContinue

Set-Content -Path (Join-Path $ServerRoot "eula.txt") -Value "eula=true"
$LogDirectory = Join-Path $RepoRoot "artifacts"
New-Item -ItemType Directory -Force -Path $LogDirectory | Out-Null
$StandardOutput = Join-Path $LogDirectory "runtime-smoke.out.log"
$StandardError = Join-Path $LogDirectory "runtime-smoke.err.log"
Remove-Item $StandardOutput, $StandardError -Force -ErrorAction SilentlyContinue

$Process = Start-Process `
    -FilePath $ServerExecutable `
    -WorkingDirectory $ServerRoot `
    -RedirectStandardOutput $StandardOutput `
    -RedirectStandardError $StandardError `
    -PassThru `
    -NoNewWindow

$ResultPath = Join-Path $DataTarget "shim-smoke.txt"
$Deadline = [DateTime]::UtcNow.AddSeconds($TimeoutSeconds)
while ([DateTime]::UtcNow -lt $Deadline) {
    if (Test-Path $ResultPath) {
        break
    }

    if ($Process.HasExited) {
        break
    }

    Start-Sleep -Seconds 1
}

if (-not $Process.HasExited) {
    Stop-Process -Id $Process.Id -Force
    Start-Sleep -Seconds 2
}

if (-not (Test-Path $ResultPath)) {
    Get-Content $StandardOutput -Tail 80 -ErrorAction SilentlyContinue
    Get-Content $StandardError -Tail 40 -ErrorAction SilentlyContinue
    throw "Runtime smoke did not produce $ResultPath within $TimeoutSeconds seconds."
}

$Result = Get-Content $ResultPath -Raw
Write-Output $Result
if ($Result -notmatch "(?m)^result=OK\s*$") {
    Get-Content $StandardOutput -Tail 80 -ErrorAction SilentlyContinue
    throw "Runtime smoke failed; see $ResultPath."
}

Write-Output "Runtime smoke passed."
