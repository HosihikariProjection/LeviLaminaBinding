param(
    [string]$LeviLaminaRoot = "",
    [string]$GeneratorRoot = "",
    [string]$LlvmRoot = "$env:LOCALAPPDATA\Temp\hosihikari-llvm\clang+llvm-23.1.0-x86_64-pc-windows-msvc",
    [string]$FmtLib = "",
    [string]$Output = "artifacts/native"
)
if ([string]::IsNullOrWhiteSpace($LeviLaminaRoot)) {
    $LeviLaminaRoot = Join-Path $PSScriptRoot "..\..\..\Third\LeviLamina"
}

$ErrorActionPreference = "Stop"

$RepoRoot = (Resolve-Path (Join-Path $PSScriptRoot "..\..")).Path
if ([string]::IsNullOrWhiteSpace($GeneratorRoot)) {
    $GeneratorRoot = (Resolve-Path (Join-Path $RepoRoot "..\Binding.Generator")).Path
} else {
    $GeneratorRoot = (Resolve-Path $GeneratorRoot).Path
}
$LeviLaminaRoot = (Resolve-Path $LeviLaminaRoot).Path
$Output = if ([System.IO.Path]::IsPathRooted($Output)) { $Output } else { Join-Path $RepoRoot $Output }
New-Item -ItemType Directory -Force -Path $Output | Out-Null

$ShimDirectory = Join-Path $PSScriptRoot "generated\win-x64-server\levilamina"
if (-not (Test-Path (Join-Path $ShimDirectory "binding_table.cpp"))) {
    throw "Generated BindingShim sources are missing under $ShimDirectory."
}

$CarrierImportLibrary = Join-Path $LeviLaminaRoot "build\windows\x64\release\LeviLamina.lib"
if (-not (Test-Path $CarrierImportLibrary)) {
    throw "LeviLamina.lib was not found at $CarrierImportLibrary."
}

if ([string]::IsNullOrWhiteSpace($FmtLib)) {
    # The carrier pins the fmt version; match that pin instead of taking whichever package
    # the directory walk reaches first.
    $CarrierLuaForFmt = Join-Path $LeviLaminaRoot "xmake.lua"
    if (-not (Test-Path $CarrierLuaForFmt)) {
        throw "$CarrierLuaForFmt was not found, so the pinned fmt version is unknown; pass -FmtLib explicitly."
    }
    $FmtPinMatch = Select-String -Path $CarrierLuaForFmt -Pattern 'add_requires\("fmt\s+([0-9][^\s"]*)"\)' | Select-Object -First 1
    if (-not $FmtPinMatch) {
        throw "$CarrierLuaForFmt does not pin fmt; pass -FmtLib explicitly."
    }
    $FmtVersion = $FmtPinMatch.Matches[0].Groups[1].Value
    # Filter the candidates the same way as the runtime data, so a package directory carrying
    # a "+sha" suffix still matches; a pin that itself names build metadata settles on its base.
    $FmtBaseVersion = ($FmtVersion -split '\+')[0]
    $FmtPinnedPattern = [regex]::Escape($FmtBaseVersion) + '(?:[+]|' + [regex]::Escape([string][IO.Path]::DirectorySeparatorChar) + ')'
    $Fmt = Get-ChildItem "$env:LOCALAPPDATA\.xmake\packages\f\fmt" -Recurse -Filter fmt.lib -ErrorAction SilentlyContinue |
        Where-Object { $_.FullName -match $FmtPinnedPattern } |
        Select-Object -First 1
    if (-not $Fmt) {
        throw "fmt $FmtVersion is pinned by the carrier but fmt.lib is not installed; pass -FmtLib explicitly."
    }

    $FmtLib = $Fmt.FullName
} else {
    $FmtLib = (Resolve-Path $FmtLib).Path
}

$LlvmRoot = (Resolve-Path $LlvmRoot).Path
$ClangCl = Join-Path $LlvmRoot "bin\clang-cl.exe"
if (-not (Test-Path $ClangCl)) {
    throw "clang-cl was not found at $ClangCl."
}

# The generated carrier-linked table is compiled through the generator script, while the
# hand-written detour bridge and its inline-hook helper are compiled beside it. Both objects go
# through the same prelink and link step so the shim stays one DLL.
$OutputDll = Join-Path $Output "Hosihikari.Binding.LeviLamina.Shim.dll"
$TableObject = Join-Path $Output "Hosihikari.Binding.LeviLamina.Shim.table.obj"
$DropObject = Join-Path $Output "Hosihikari.Binding.LeviLamina.Shim.drop_bridge.obj"
$EntityObject = Join-Path $Output "Hosihikari.Binding.LeviLamina.Shim.entity_bridge.obj"
$InlineHookObject = Join-Path $Output "Hosihikari.Binding.LeviLamina.Shim.inline_hook.obj"
$DelayLoadObject = Join-Path $Output "Hosihikari.Binding.LeviLamina.Shim.delay_load.obj"

& (Join-Path $GeneratorRoot "frontend\build-shim.ps1") `
    -ShimDirectory $ShimDirectory `
    -OutputDll $TableObject `
    -LlvmRoot $LlvmRoot `
    -LeviLaminaRoot $LeviLaminaRoot `
    -CompileOnly
if ($LASTEXITCODE -ne 0) {
    throw "the generated table failed to compile with exit code $LASTEXITCODE"
}

$ExtraFlags = @(
    "/nologo", "/c", "/std:c++20", "/EHsc", "/MD", "/O2", "/utf-8",
    "/D_AMD64_", "/DWIN32_LEAN_AND_MEAN", "/D_HAS_CXX23=1"
)
& $ClangCl @ExtraFlags (Join-Path $PSScriptRoot "inline_hook.cpp") "/Fo:$InlineHookObject"
if ($LASTEXITCODE -ne 0) {
    throw "clang-cl could not compile inline_hook.cpp (exit $LASTEXITCODE)"
}
& $ClangCl @ExtraFlags (Join-Path $PSScriptRoot "drop_bridge.cpp") "/Fo:$DropObject"
if ($LASTEXITCODE -ne 0) {
    throw "clang-cl could not compile drop_bridge.cpp (exit $LASTEXITCODE)"
}
& $ClangCl @ExtraFlags (Join-Path $PSScriptRoot "delay_load.cpp") "/Fo:$DelayLoadObject"
if ($LASTEXITCODE -ne 0) {
    throw "clang-cl could not compile delay_load.cpp (exit $LASTEXITCODE)"
}

# entity_bridge.cpp includes the carrier headers for the actor/block types it reads, so it
# reuses the include arguments from the carrier's own compile database.
$VsWhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
$VsRoot = & $VsWhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
if (-not $VsRoot) { throw "Visual Studio with the C++ toolchain was not found." }
$Msvc = Get-ChildItem (Join-Path $VsRoot "VC\Tools\MSVC") | Sort-Object Name | Select-Object -Last 1
$SdkRoot = "C:\Program Files (x86)\Windows Kits\10\Include"
$Sdk = Get-ChildItem $SdkRoot | Sort-Object Name | Select-Object -Last 1
$CompileCommands = Get-Content (Join-Path $LeviLaminaRoot "compile_commands.json") -Raw | ConvertFrom-Json
$CompileEntry = $CompileCommands | Where-Object { $_.file -match 'll[\\/]api' } | Select-Object -First 1
if (-not $CompileEntry) {
    throw "No ll/api entry found in $LeviLaminaRoot\compile_commands.json."
}
$EntityArgs = @()
$RawArgs = @($CompileEntry.arguments)
for ($i = 0; $i -lt $RawArgs.Count; $i++) {
    $arg = [string]$RawArgs[$i]
    if ($i -eq 0) { continue }
    if ($arg -in @("-c", "-Zi", "-FS", "-Qunused-arguments", "-DLL_EXPORT")) { continue }
    if ($arg -like "-Fd*" -or $arg -like "-Yu*" -or $arg -like "-FI*" -or $arg -like "-Fo*") { continue }
    if ($arg -like "/Fd*" -or $arg -like "/Yu*" -or $arg -like "/FI*" -or $arg -like "/Fo*") { continue }
    if ($arg -ieq $CompileEntry.file) { continue }
    if ($arg -ieq "-x") { $i++; continue }
    $EntityArgs += $arg
}
if (Test-Path (Join-Path $LeviLaminaRoot "src\common\common")) {
    $EntityArgs += @("-I", (Join-Path $LeviLaminaRoot "src"))
}
$EntityArgs += @(
    "-imsvc", (Join-Path $Msvc.FullName "include"),
    "-imsvc", (Join-Path $SdkRoot "$($Sdk.Name)\ucrt"),
    "-imsvc", (Join-Path $SdkRoot "$($Sdk.Name)\shared"),
    "-imsvc", (Join-Path $SdkRoot "$($Sdk.Name)\um"),
    "-MD", "/c", "/Fo:$EntityObject"
)
Push-Location $LeviLaminaRoot
try {
    & $ClangCl @EntityArgs (Join-Path $PSScriptRoot "entity_bridge.cpp")
    if ($LASTEXITCODE -ne 0) {
        throw "clang-cl could not compile entity_bridge.cpp (exit $LASTEXITCODE)"
    }
} finally {
    Pop-Location
}

# The carrier pins one bedrockdata revision and prelink needs that exact runtime data, as in
# build-carrier-shim.ps1; the prelink output is also what scripts/check-unexported.ps1 reads.
$DataCandidates = Get-ChildItem "$env:LOCALAPPDATA\.xmake\packages\b\bedrockdata" -Recurse -Filter bedrock_runtime_data -ErrorAction SilentlyContinue
$CarrierLua = Join-Path $LeviLaminaRoot "xmake.lua"
if (-not (Test-Path $CarrierLua)) {
    throw "$CarrierLua was not found, so the pinned bedrockdata revision is unknown."
}
$DataPin = Select-String -Path $CarrierLua -Pattern 'bedrockdata\s+(v[0-9.]+-server\.\d+)' | Select-Object -First 1
if (-not $DataPin) {
    throw "$CarrierLua does not pin bedrockdata."
}
$PinnedVersion = $DataPin.Matches[0].Groups[1].Value
$PinnedPattern = [regex]::Escape($PinnedVersion) + [regex]::Escape([string][IO.Path]::DirectorySeparatorChar)
$Data = $DataCandidates | Where-Object { $_.FullName -match $PinnedPattern } | Select-Object -First 1
if (-not $Data) {
    throw "bedrockdata $PinnedVersion is pinned by the carrier but not installed."
}
$BedrockRuntimeData = $Data.FullName

$Prelink = Get-ChildItem "$env:LOCALAPPDATA\.xmake\packages\p\prelink" -Recurse -Filter prelink.exe -ErrorAction SilentlyContinue |
    Sort-Object FullName -Descending |
    Select-Object -First 1
if (-not $Prelink) {
    throw "prelink.exe was not found."
}

$PrelinkDirectory = Join-Path $Output "prelink"
if (Test-Path $PrelinkDirectory) {
    Remove-Item $PrelinkDirectory -Recurse -Force
}
$PrelinkLibDirectory = Join-Path $PrelinkDirectory "lib"
New-Item -ItemType Directory -Force -Path $PrelinkLibDirectory | Out-Null

$Objects = @($TableObject, $InlineHookObject, $DropObject, $EntityObject, $DelayLoadObject)
$PrelinkInputs = $Objects + @($CarrierImportLibrary, $FmtLib)
& $Prelink.FullName "server-windows-x64" $PrelinkDirectory $BedrockRuntimeData @PrelinkInputs
if ($LASTEXITCODE -ne 0) {
    throw "prelink exited with $LASTEXITCODE"
}

$BedrockRuntimeLibrary = Join-Path $PrelinkLibDirectory "bedrock_runtime_api.lib"
if (-not (Test-Path $BedrockRuntimeLibrary)) {
    throw "prelink did not produce $BedrockRuntimeLibrary."
}

& $ClangCl /LD /MD @Objects $CarrierImportLibrary $FmtLib $BedrockRuntimeLibrary "/Fe:$OutputDll" `
    /link /DELAYLOAD:bedrock_runtime.dll delayimp.lib /ERRORLIMIT:0
if ($LASTEXITCODE -ne 0) {
    throw "clang-cl exited with $LASTEXITCODE"
}
if (-not (Test-Path $OutputDll)) {
    throw "The carrier BindingShim DLL was not produced at $OutputDll."
}

Remove-Item $TableObject, $DropObject, $EntityObject, $InlineHookObject, $DelayLoadObject -Force -ErrorAction SilentlyContinue
Write-Output "Built $OutputDll"
