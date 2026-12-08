param(
    # Not needed to relink; the runtime libraries come from the build output.
    [string]$ServerRoot = "",
    [string]$LlvmRoot = "$env:LOCALAPPDATA\Temp\hosihikari-llvm\clang+llvm-23.1.0-x86_64-pc-windows-msvc",
    [string]$LeviLaminaRoot = "",
    [switch]$Update,
    [switch]$AllowStale
)
if ([string]::IsNullOrWhiteSpace($LeviLaminaRoot)) {
    $LeviLaminaRoot = Join-Path $PSScriptRoot "..\..\Third\LeviLamina"
}

$ErrorActionPreference = "Stop"

# The export list only means something against the carrier it was taken from. A stale list
# does not fail loudly on its own: entries that no longer appear just cost unnecessary stubs,
# and a member the new carrier stopped exporting reproduces the link failure the list exists
# to prevent. This re-derives the truth from a real link and reports both directions.

$RepoRoot = (Resolve-Path (Join-Path $PSScriptRoot "..")).Path
$LeviLaminaRoot = (Resolve-Path $LeviLaminaRoot).Path
$ListPath = Join-Path $RepoRoot "..\Binding.Generator\src\Hosihikari.Binding.Generator\unexported-levilamina.txt"
$ListPath = [System.IO.Path]::GetFullPath($ListPath)

$ShimDirectory = Join-Path $RepoRoot "native\BindingShim\generated\win-x64-server\levilamina"
$Object = Join-Path $RepoRoot "artifacts\native\Hosihikari.Binding.LeviLamina.Shim.obj"

# The list describes one carrier commit. Its header records which, but until now nothing read
# it, so a carrier bump left the entries silently measuring a library that no longer exists:
# members the new carrier exports stay refused and no step complains. Compare before the link,
# which is expensive and would otherwise be the first thing to notice — and only run at this
# carrier, so the numbers mean something.
$CarrierCommit = ""
if (Test-Path (Join-Path $LeviLaminaRoot ".git")) {
    $CarrierCommit = (& git -C $LeviLaminaRoot rev-parse HEAD 2>$null | Select-Object -First 1)
}
$RecordedCarrier = ""
$carrierLine = Select-String -Path $ListPath -Pattern '^# Carrier: (\S+)' -List
if ($carrierLine) {
    $RecordedCarrier = $carrierLine.Matches[0].Groups[1].Value
}
if ($CarrierCommit -and $RecordedCarrier -and $CarrierCommit -ne $RecordedCarrier) {
    Write-Output "The list was taken against $RecordedCarrier; this carrier is $CarrierCommit."
    if (-not $Update) {
        Write-Output "Re-run with -Update to record the new carrier and refold the link result."
        if (-not $AllowStale) { exit 1 }
    }
}

$CarrierLibrary = Join-Path $LeviLaminaRoot "build\windows\x64\release\LeviLamina.lib"
if (-not (Test-Path $CarrierLibrary)) {
    throw "LeviLamina.lib was not found at $CarrierLibrary."
}

# The prelink output is what the real link resolves against; without it the runtime half of
# the carrier is missing and every game symbol looks undefined.
$RuntimeLibrary = Join-Path $RepoRoot "artifacts\native\prelink\lib\bedrock_runtime_api.lib"
if (-not (Test-Path $RuntimeLibrary)) {
    throw "bedrock_runtime_api.lib is missing; run native/BindingShim/build.ps1 first."
}

$ClangCl = Join-Path $LlvmRoot "bin\clang-cl.exe"

# build.ps1 deletes the object once it has linked, so the check compiles its own. It has to be
# the same translation unit the build compiles; a stale one would check a different surface.
if (-not (Test-Path $Object) -or (Get-Item $Object).LastWriteTime -lt (Get-Item (Join-Path $ShimDirectory "binding_table.cpp")).LastWriteTime) {
    New-Item -ItemType Directory -Force -Path (Split-Path $Object) | Out-Null
    Push-Location (Join-Path $RepoRoot "native\BindingShim")
    try {
        & (Join-Path $RepoRoot "..\Binding.Generator\frontend\build-shim.ps1") `
            -ShimDirectory $ShimDirectory `
            -OutputDll $Object `
            -LlvmRoot $LlvmRoot `
            -LeviLaminaRoot $LeviLaminaRoot `
            -CompileOnly
        if ($LASTEXITCODE -ne 0) { throw "clang-cl exited with $LASTEXITCODE." }
    } finally {
        Pop-Location
    }
}

$Log = Join-Path $RepoRoot "artifacts\native\unexported-check.log"
$FmtLib = Get-ChildItem "$env:LOCALAPPDATA\.xmake\packages\f\fmt" -Recurse -Filter fmt.lib -ErrorAction SilentlyContinue |
    Select-Object -First 1
if (-not $FmtLib) {
    throw "fmt.lib was not found; pass a carrier that pins fmt, or build first."
}

# prelink stubs only the symbols its input objects reference, so the runtime import library
# left behind by the last build names exactly what that build's surface called. An emit that
# newly binds a member produces an object the library has never heard of; linked against it,
# the member comes back undefined and the fold refuses it for good — although the real build
# would have stubbed it from the export data. Refresh the library from this object first,
# mirroring the build's own prelink step, so `Missing` means what it claims: the link would
# fail.
$PrelinkExe = Get-ChildItem "$env:LOCALAPPDATA\.xmake\packages\p\prelink" -Recurse -Filter prelink.exe -ErrorAction SilentlyContinue |
    Sort-Object FullName -Descending |
    Select-Object -First 1
if (-not $PrelinkExe) {
    throw "prelink.exe was not found; the check cannot refresh the runtime import library."
}
$CarrierLua = Join-Path $LeviLaminaRoot "xmake.lua"
if (-not (Test-Path $CarrierLua)) {
    throw "$CarrierLua was not found, so the pinned bedrockdata revision is unknown."
}
$DataPin = Select-String -Path $CarrierLua -Pattern 'bedrockdata\s+(v[0-9.]+-server\.\d+)' | Select-Object -First 1
if (-not $DataPin) {
    throw "$CarrierLua does not pin bedrockdata; the check cannot refresh the runtime import library."
}
$PinnedVersion = $DataPin.Matches[0].Groups[1].Value
# The trailing separator keeps "server.1" from matching inside "server.16".
$PinnedPattern = [regex]::Escape($PinnedVersion) + [regex]::Escape([string][IO.Path]::DirectorySeparatorChar)
$BedrockRuntimeData = Get-ChildItem "$env:LOCALAPPDATA\.xmake\packages\b\bedrockdata" -Recurse -Filter bedrock_runtime_data -ErrorAction SilentlyContinue |
    Where-Object { $_.FullName -match $PinnedPattern } |
    Select-Object -First 1
if (-not $BedrockRuntimeData) {
    throw "bedrockdata $PinnedVersion is pinned by the carrier but not installed; the check cannot refresh the runtime import library."
}
$PrelinkDirectory = Split-Path (Split-Path $RuntimeLibrary -Parent) -Parent
New-Item -ItemType Directory -Force -Path (Split-Path $RuntimeLibrary -Parent) | Out-Null
# The build removes the whole prelink directory before running, so prelink is not trusted to
# drop members an older library carried; remove at least the library itself here.
Remove-Item $RuntimeLibrary -Force -ErrorAction SilentlyContinue
& $PrelinkExe.FullName "server-windows-x64" $PrelinkDirectory $BedrockRuntimeData.FullName $Object $CarrierLibrary $FmtLib.FullName
if ($LASTEXITCODE -ne 0) { throw "prelink exited with $LASTEXITCODE." }

$PreviousPreference = $ErrorActionPreference
$ErrorActionPreference = "Continue"
& $ClangCl /LD /MD $Object $CarrierLibrary $FmtLib.FullName $RuntimeLibrary /Fe:(Join-Path $RepoRoot "artifacts\native\unexported-check.dll") /link /DELAYLOAD:bedrock_runtime.dll delayimp.lib "/ERRORLIMIT:0" 2>&1 |
    Out-File -FilePath $Log -Encoding utf8
# A failed link is the normal case here — that is what the check looks for.
$ErrorActionPreference = $PreviousPreference

# lld wraps a symbol that does not fit the console width, continuing it on the next line — and
# the continuation starts at column 0, mid-identifier, so nothing marks it. Parsing per physical
# line therefore stores half a name for anything long, the row never matches, and the member it
# was meant to refuse stays broken. Accumulate until a line that starts a new entry: a blank, a
# `>>> referenced by`, or another `lld-link:`/diagnostic line.
$Undefined = @(
    $symbols = @()
    $current = $null
    foreach ($line in Get-Content -LiteralPath $Log -Encoding UTF8) {
        if ($line -match 'undefined symbol: (.*)$') {
            if ($null -ne $current) { $symbols += $current }
            $current = $Matches[1]
            if ($current -match '(\)|\bconst)$') {
                $symbols += $current
                $current = $null
            }
        }
        elseif ($null -ne $current) {
            $current += $line
            if ($current -match '(\)|\bconst)$') {
                $symbols += $current
                $current = $null
            }
        }
    }
    if ($null -ne $current) { $symbols += $current }
    $symbols | ForEach-Object { $_.Trim() } | Where-Object { $_ } | Sort-Object -Unique
)

# Only the classes this list covers; the carrier-free fixture and third-party libraries have
# their own reasons for missing symbols.
# Which undefined symbols are ours. A hand-maintained list silently missed every class added
# later — `CommandOutputParameter` did not even match `CommandOutput`, and nothing said so. The
# shim's own `static_cast<T*>` receivers name exactly the types the surface calls through, so
# derive from those and keep the literal list as a floor for anything a cast would not show
# (a static member with no `this`, for one). Third-party types never appear as cast targets.
$Nominated = @(
    'Actor', 'Player', 'ServerPlayer', 'CommandOrigin', 'CommandOutputParameter', 'CommandOutput',
    'ExpressionNode', 'CommonResourceDefinitionMap', 'AnimationScriptsDescription',
    'ActorAnimationControllerPtr', 'ActorSkeletalAnimationPtr'
)
$CastSources = Get-Content -LiteralPath $ShimDirectory\binding_table.cpp -Encoding UTF8 -Raw
foreach ($cast in [regex]::Matches($CastSources, 'static_cast<([A-Za-z_][\w:]*)')) {
    $leaf = ($cast.Groups[1].Value -split '::')[-1]
    if ($leaf) { $Nominated += $leaf }
}
$Covered = '\b(' + (($Nominated | Sort-Object -Unique) -join '|') + ')\b'


$OnSurface = $Undefined | Where-Object { $_ -match $Covered }
$InList = @{}
foreach ($line in Get-Content -LiteralPath $ListPath -Encoding UTF8) {
    $columns = $line -split "`t"
    if ($columns.Count -lt 2) { continue }
    $InList[$columns[1]] = $columns[0]
}

$Missing = $OnSurface | Where-Object { -not $InList.ContainsKey($_) }
$Gone = $InList.Keys | Where-Object { $OnSurface -notcontains $_ }

Write-Output "undefined on the covered classes: $($OnSurface.Count)"
Write-Output "in the list: $($InList.Count)"

function Get-ShortKey([string]$symbol) {
    # Mirrors the generator's own key: the last `::` segment before the parameter list, and
    # only its leaf class — `ServerTelemetryData::operator=`, not the namespaced spelling.
    # The only parenthesis before the parameter list is a `__declspec(...)` attribute, so it
    # is stripped first; return types can carry `::` and `<...>` and must not confuse the cut.
    $text = $symbol
    while ($text.StartsWith('__declspec(')) {
        $close = $text.IndexOf(')')
        if ($close -lt 0) { break }
        $text = $text.Substring($close + 1).TrimStart()
    }
    $head = ($text -split '\(')[0]
    $separator = $head.LastIndexOf('::')
    if ($separator -le 0) { return $symbol }
    $member = $head.Substring($separator + 2)
    $classPart = $head.Substring(0, $separator)
    $leaf = [regex]::Match($classPart, '([A-Za-z_]\w*)\s*$')
    if (-not $leaf.Success) { return $symbol }
    return "$($leaf.Groups[1].Value)::$member"
}

# A clean link still has something to write when only the carrier line is stale, so the
# shortcuts below must not fire then.
$HeaderStale = [bool]($CarrierCommit -and $RecordedCarrier -and $CarrierCommit -ne $RecordedCarrier)
# Two rows sharing a key are a write too: the generator takes whichever sorts last, so the file
# carries an ambiguity that only a fold removes.
$Collapsible = [bool](
    $InList.Keys | ForEach-Object { Get-ShortKey $_ } | Group-Object | Where-Object Count -gt 1
)
$Write = $Update -and ($Missing.Count -gt 0 -or $HeaderStale -or $Collapsible)

if ($Missing.Count -eq 0 -and $Gone.Count -eq 0) {
    if (-not $Write) {
        Write-Output "The export list matches the link."
        exit 0
    }
    Write-Output "The export list matches the link."
}

# A listed member produces no reference at all — it is refused — so it can never show up as
# undefined. `Gone` therefore only means "nothing references this any more", which is normal
# for entries whose class left the surface. Only `Missing` is a hard signal: it is a member
# that reaches the link and has no entry, so the list is behind and the build would fail.
if ($Missing.Count -eq 0 -and -not $Write) {
    Write-Output "Nothing undefined outside the list; the list has $($Gone.Count) entries with no current reference."
    exit 0
}

if ($Missing.Count -gt 0) {
    Write-Output ""
    Write-Output "Not in the list ($($Missing.Count)) - the link would fail:"
    $Missing | ForEach-Object { Write-Output "  $_" }
}
if ($Gone.Count -gt 0) {
    Write-Output ""
    Write-Output "In the list but no longer undefined ($($Gone.Count)):"
    $Gone | ForEach-Object { Write-Output "  $_" }
}

if (-not $Update) {
    Write-Output ""
    Write-Output "Re-run with -Update to fold these in."
    if (-not $AllowStale) { exit 1 }
    exit 0
}

$Header = Get-Content -LiteralPath $ListPath -Encoding UTF8 | Where-Object { $_ -match '^#' -or $_ -eq "" }
if ($CarrierCommit -and $CarrierCommit -ne $RecordedCarrier) {
    $Header = @(
        $Header | ForEach-Object {
            if ($_ -match '^# Carrier: ') { "# Carrier: $CarrierCommit" } else { $_ }
        }
        if (-not ($Header -match '^# Carrier: ')) { "# Carrier: $CarrierCommit" }
    )
}
# Everything already listed stays listed. A listed member is refused, so it never reaches the
# link again — dropping the entries that are not undefined right now would empty the list on
# the first clean run.
# The generator looks the list up by `Class::member`, not by whole signature, so two overloads
# share one entry and two rows for one key mean whichever sits last in the file wins. The file is
# sorted by kind, so the winner is decided by the sort order rather than by anything true —
# `Actor::distanceTo` carried both an absent and a signature row and only worked because
# `signature` sorted second. Fold to one row per key, most permissive kind first: the link has
# already shown these members resolve.
$Rank = @{ spelling = 0; signature = 1; absent = 2 }
$ByKey = @{}
function Add-Kind([string]$symbol, [string]$kind) {
    $key = Get-ShortKey $symbol
    if (-not $ByKey.ContainsKey($key) -or $Rank[$kind] -lt $Rank[$ByKey[$key].Kind]) {
        $ByKey[$key] = [pscustomobject]@{ Kind = $kind; Symbol = $symbol }
    }
}
foreach ($pair in $InList.GetEnumerator()) { Add-Kind $pair.Key $pair.Value }
# A member that is new here has no recorded kind. Default it to absent, which refuses; the
# spelling/signature split needs the classification pass to be re-run.
foreach ($symbol in $Missing) { Add-Kind $symbol "absent" }
$Body = @{}
foreach ($entry in $ByKey.Values) { $Body[$entry.Symbol] = $entry.Kind }

$Body.GetEnumerator() |
    Sort-Object { $_.Value }, { $_.Key } |
    ForEach-Object { "$($_.Value)`t$($_.Key)" } |
    Set-Content -Path $ListPath -Encoding utf8
$Header | Set-Content -Path $ListPath -Encoding utf8
Get-Content -LiteralPath $ListPath -Encoding UTF8 | Out-Null

$Sorted = @($Header) + @($Body.GetEnumerator() | Sort-Object { $_.Value }, { $_.Key } | ForEach-Object { "$($_.Value)`t$($_.Key)" })
[System.IO.File]::WriteAllLines($ListPath, $Sorted, (New-Object System.Text.UTF8Encoding($false)))

# The generator picks the list up through a CopyToOutputDirectory rule that compares
# timestamps. Writing in place can land an older one — a `cp` that preserves mtime does it
# every time — and the next emit then reconciles against the previous copy without saying so.
(Get-Item $ListPath).LastWriteTime = Get-Date

Write-Output ""
Write-Output "Rewrote $ListPath"
Write-Output "Re-run the regenerate after this: the surface still matches the old list."
