param(
    [ValidateSet("Debug", "Release")]
    [string]$Variant = "Debug",
    [switch]$Install
)

$ErrorActionPreference = "Stop"

$Root = Split-Path -Parent $PSScriptRoot
$AndroidDir = Join-Path $Root "android"
$SdkDir = if ($env:ANDROID_HOME) { $env:ANDROID_HOME } elseif ($env:ANDROID_SDK_ROOT) { $env:ANDROID_SDK_ROOT } else { "$env:LOCALAPPDATA\Android\Sdk" }

if (-not $env:JAVA_HOME -and (Test-Path "C:\Program Files\Android\Android Studio\jbr")) {
    $env:JAVA_HOME = "C:\Program Files\Android\Android Studio\jbr"
}
$env:ANDROID_HOME = $SdkDir
$env:ANDROID_SDK_ROOT = $SdkDir

$LocalGradle = Join-Path $Root "third_party\gradle-9.8.1\bin\gradle.bat"
$GradleCmd = if (Test-Path $LocalGradle) { $LocalGradle } else { Join-Path $AndroidDir "gradlew.bat" }
if (-not (Test-Path $GradleCmd)) {
    throw "Gradle wrapper not found at $GradleCmd"
}

$RecompTable = Join-Path $Root "native\recomp\rf_recomp_table.cpp"
if (-not (Test-Path $RecompTable)) {
    throw "Generated AOT files not found ($RecompTable). Run: python tools/rf_recomp.py --exe <path/to/RF.exe>"
}

Write-Host "=== Building Android ARM64 APK ($Variant, Pure AOT zero-Unicorn) ===" -ForegroundColor Cyan
Push-Location $AndroidDir
try {
    & $GradleCmd ":app:assemble$Variant" --console=plain
    if ($LASTEXITCODE -ne 0) { throw "Gradle assemble$Variant failed" }
} finally {
    Pop-Location
}

$VariantLower = $Variant.ToLower()
$ApkDir = Join-Path $AndroidDir "app\build\outputs\apk\$VariantLower"
$Apk = Get-ChildItem $ApkDir -Filter "*.apk" | Select-Object -First 1
if (-not $Apk) {
    throw "APK not found in $ApkDir"
}
Write-Host ("APK ready: {0} ({1:N2} MB)" -f $Apk.FullName, ($Apk.Length / 1MB)) -ForegroundColor Green

if ($Install) {
    Write-Host "=== Installing APK via adb ===" -ForegroundColor Cyan
    & adb install -r $Apk.FullName
    if ($LASTEXITCODE -ne 0) { throw "adb install failed" }
}
