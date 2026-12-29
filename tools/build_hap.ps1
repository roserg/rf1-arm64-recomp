param(
    [switch]$Install,
    [string]$Product = "default",
    [string]$BuildMode = "debug"
)

$ErrorActionPreference = "Stop"

$Root = Split-Path -Parent $PSScriptRoot
$Proj = Join-Path $Root "harmony"
$DevEco = if ($env:DEVECO_HOME) { $env:DEVECO_HOME } else { "C:\Program Files\Huawei\DevEco Studio" }

if (-not (Test-Path $DevEco)) {
    throw "DevEco Studio not found at $DevEco. Set DEVECO_HOME to your DevEco Studio installation path."
}

$RecompTable = Join-Path $Root "native\recomp\rf_recomp_table.cpp"
if (-not (Test-Path $RecompTable)) {
    throw "Generated AOT files not found ($RecompTable). Run: python tools/rf_recomp.py --exe <path/to/RF.exe>"
}

$env:DEVECO_SDK_HOME = "$DevEco\sdk"
$env:JAVA_HOME = "$DevEco\jbr"
$env:PATH = "$DevEco\tools\node;$DevEco\tools\hvigor\bin;$DevEco\tools\ohpm\bin;$DevEco\jbr\bin;$DevEco\sdk\default\openharmony\toolchains;$env:PATH"

Push-Location $Proj
try {
    & "$DevEco\tools\ohpm\bin\ohpm.bat" install --all
    if ($LASTEXITCODE -ne 0) { throw "ohpm install failed ($LASTEXITCODE)" }

    & "$DevEco\tools\hvigor\bin\hvigorw.bat" --mode module -p "module=entry@default" -p "product=$Product" -p "buildMode=$BuildMode" assembleHap --no-daemon
    if ($LASTEXITCODE -ne 0) { throw "hvigorw assembleHap failed ($LASTEXITCODE)" }

    $outDir = Join-Path $Proj "entry\build\default\outputs\default"
    Get-ChildItem $outDir -Filter "*.hap" | Select-Object Name, Length, LastWriteTime | Format-Table -AutoSize

    if ($Install) {
        $signed = Join-Path $outDir "entry-default-signed.hap"
        if (-not (Test-Path $signed)) {
            throw "Signed HAP not found at $signed. Open $Proj in DevEco Studio and configure Signing Configs first."
        }
        & hdc install -r $signed
        if ($LASTEXITCODE -ne 0) { throw "hdc install failed ($LASTEXITCODE)" }
    }
} finally {
    Pop-Location
}
