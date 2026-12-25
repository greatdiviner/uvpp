#!/usr/bin/env pwsh
# uvpp 跨平台交叉编译脚本
#
# 用途：在本地机器上为所有受支持平台配置并构建 uvpp。
# 前提：需安装 CMake 3.20+，并根据目标平台安装对应编译器 / SDK / NDK。
#
# 支持的平台：
#   windows-msvc   Windows x64 (MSVC, Visual Studio 17 2022)
#   linux-x64      Linux x86_64 (Ninja, gcc/clang)
#   macos-arm64    macOS arm64 (Ninja, Xcode Command Line Tools)
#   android-arm64  Android arm64-v8a (NDK, API 30+)
#   ios-arm64      iOS arm64 (Xcode, deployment target 14.0+)
#
# 参数：
#   -p <platform> | --platform <platform>     平台 (必填)
#     windows-msvc, linux-x64, macos-arm64, android-arm64, ios-arm64, all
#   -a <arch> | --arch <arch>                 架构 (可选)
#     x86_64, arm64 (默认根据平台自动设置)
#   -t <type> | --type <type>                 库类型 (可选)
#     static (默认), shared (动态库 Windows .dll / Linux .so / macOS .dylib)
#   -c <config> | --config <config>           构建配置 (可选)
#     Debug (默认), Release
#   -android-ndk <path>                       Android NDK 路径 (用于 android 平台)
#   -tg | --tests                             构建测试 (默认开启)
#   -ex | --examples                          构建示例 (默认开启)
#
# 示例：
#   .\\scripts\\build\\build-all.ps1 -p windows-mvc
#   .\\scripts\\build\\build-all.ps1 -p windows-msvc -t shared
#   .\\scripts\\build\\build-all.ps1 -p all -t static -c Release
#   .\\scripts\\build\\build-all.ps1 -p android-arm64 -a arm64 -android-ndk "C:\\Android\\ndk"
#   .\\scripts\\build\\build-all.ps1 -p android-arm64 -t shared -android-ndk "C:\\Android\\ndk"

[CmdletBinding()]
param(
  [Parameter(Mandatory = $true)]
  [ValidateSet("windows-msvc", "linux-x64", "macos-arm64", "android-arm64", "ios-arm64", "all")]
  [string]$platform,

  [string]$arch,

  [ValidateSet("static", "shared")]
  [string]$type = "static",

  [string]$config = "Debug",

  [string]$android_ndk,

  [switch]$tests = $true,

  [switch]$examples = $true
)

$sharedValue = if ($type -eq "shared") { "ON" } else { "OFF" }

# 根据平台自动设置架构
switch -regex ($platform) {
  "windows-msvc" {
    if (-not $arch) { $arch = "x64" }
  }
  "linux-x64" {
    if (-not $arch) { $arch = "x86_64" }
  }
  "macos-arm64" {
    if (-not $arch) { $arch = "arm64" }
  }
  "android-arm64" {
    if (-not $arch) { $arch = "arm64-v8a" }
  }
  "ios-arm64" {
    if (-not $arch) { $arch = "arm64" }
  }
}

# Windows preset 不接受 -A 参数（已固定）
$cmakeArch = ""
if ($platform -ne "windows-msvc") {
  $cmakeArch = "-A $arch"
}

$ErrorActionPreference = "Stop"
$ScriptDir = Split-Path -Parent $MyInvocation.MyCommand.Definition
$RepoRoot = Resolve-Path (Join-Path $ScriptDir "..")

function Require-Command {
  param([string]$Name, [string]$Hint)
  if (-not (Get-Command $Name -ErrorAction SilentlyContinue)) {
    Write-Error "缺少必要命令 '$Name'。$Hint"
  }
}

function Require-EnvVar {
  param([string]$Name, [string]$Hint)
  $value = [Environment]::GetEnvironmentVariable($Name)
  if (-not $value) {
    Write-Error "环境变量 '$Name' 未设置。$Hint"
  }
  return $value
}

function Cmd-Configure {
  param([string]$Preset, [hashtable]$Vars)
  Write-Host "=== 配置: $Preset (Type=$type, Config=$config) ===" -ForegroundColor Cyan
  $args = @("--preset", $Preset)
  foreach ($k in $Vars.Keys) {
    $args += "-D$k=$($Vars[$k])"
  }
  if ($cmakeArch) { $args += $cmakeArch }
  & cmake @args
  if ($LASTEXITCODE -ne 0) { Write-Error "CMake 配置失败: $Preset" }
}

function Cmd-Build {
  param([string]$Preset, [string]$Config, [string[]]$Targets)
  Write-Host "=== 构建: $Preset ($config) ===" -ForegroundColor Cyan
  $args = @("--build", "--preset", $Preset, "--config", $Config)
  if ($Targets -and $Targets.Count -gt 0) {
    $args += "--target"
    $args += $Targets
  }
  & cmake @args
  if ($LASTEXITCODE -ne 0) { Write-Error "CMake 构建失败: $Preset" }
}

function Cmd-Test {
  param([string]$Preset, [string]$Config)
  Write-Host "=== 测试: $Preset ===" -ForegroundColor Cyan
  & ctest --test-dir (Join-Path $RepoRoot "build" $Preset) -C $Config --output-on-failure
  if ($LASTEXITCODE -ne 0) { Write-Warning "测试失败: $Preset" }
}

function Build-Windows {
  Require-Command "cmake" "请安装 CMake 3.20+"
  $vars = @{
    "UVPP_BUILD_TESTS" = if ($tests) { "ON" } else { "OFF" };
    "UVPP_BUILD_EXAMPLES" = if ($examples) { "ON" } else { "OFF" };
    "UVPP_BUILD_SHARED" = $sharedValue;
    "BUILD_SHARED_LIBS" = $sharedValue
  }
  Cmd-Configure -Preset "windows-msvc" -Vars $vars
  Cmd-Build -Preset "windows-msvc" -Config $config
  if ($tests) { Cmd-Test -Preset "windows-msvc" -Config $config }
}

function Build-Linux {
  Require-Command "cmake" "请安装 CMake 3.20+"
  Require-Command "gcc"   "请安装 gcc"
  Require-Command "ninja" "请安装 Ninja"
  $vars = @{
    "UVPP_BUILD_TESTS" = if ($tests) { "ON" } else { "OFF" };
    "UVPP_BUILD_EXAMPLES" = if ($examples) { "ON" } else { "OFF" };
    "UVPP_BUILD_SHARED" = $sharedValue;
    "BUILD_SHARED_LIBS" = $sharedValue
  }
  Cmd-Configure -Preset "linux-x64" -Vars $vars
  Cmd-Build -Preset "linux-x64" -Config $config
  if ($tests) { Cmd-Test -Preset "linux-x64" -Config $config }
}

function Build-MacOS {
  Require-Command "cmake" "请安装 CMake 3.20+"
  Require-Command "ninja" "请安装 Ninja"
  $vars = @{
    "UVPP_BUILD_TESTS" = if ($tests) { "ON" } else { "OFF" };
    "UVPP_BUILD_EXAMPLES" = if ($examples) { "ON" } else { "OFF" };
    "UVPP_BUILD_SHARED" = $sharedValue;
    "BUILD_SHARED_LIBS" = $sharedValue
  }
  Cmd-Configure -Preset "macos-arm64" -Vars $vars
  Cmd-Build -Preset "macos-arm64" -Config $config
  if ($tests) { Cmd-Test -Preset "macos-arm64" -Config $config }
}

function Build-Android {
  Require-Command "cmake" "请安装 CMake 3.20+"
  Require-Command "ninja" "请安装 Ninja"
  if (-not $android_ndk) { Write-Error "未指定 Android NDK。请通过 -android-ndk 参数或设置 ANDROID_NDK 环境变量。" }
  Require-EnvVar "ANDROID_NDK" "请设置 ANDROID_NDK 指向 NDK 根目录"
  $vars = @{
    "ANDROID_NDK" = $android_ndk;
    "UVPP_BUILD_TESTS" = "OFF";
    "UVPP_BUILD_EXAMPLES" = "OFF";
    "UVPP_BUILD_SHARED" = $sharedValue;
    "BUILD_SHARED_LIBS" = $sharedValue
  }
  Cmd-Configure -Preset "android-arm64" -Vars $vars
  Cmd-Build -Preset "android-arm64" -Config $config -Targets @("uvpp")
}

function Build-iOS {
  Require-Command "cmake" "请安装 CMake 3.20+"
  $vars = @{
    "UVPP_BUILD_TESTS" = "OFF";
    "UVPP_BUILD_EXAMPLES" = "OFF";
    "UVPP_BUILD_SHARED" = $sharedValue;
    "BUILD_SHARED_LIBS" = $sharedValue
  }
  Cmd-Configure -Preset "ios-arm64" -Vars $vars
  Cmd-Build -Preset "ios-arm64" -Config $config -Targets @("uvpp")
}

# ---------- 主入口 ----------

$shouldBuildWindows = ($platform -eq "windows-msvc") -or ($platform -eq "all")
$shouldBuildLinux   = ($platform -eq "linux-x64")   -or ($platform -eq "all")
$shouldBuildMacOS   = ($platform -eq "macos-arm64") -or ($platform -eq "all")
$shouldBuildAndroid = ($platform -eq "android-arm64") -or ($platform -eq "all")
$shouldBuildIOS     = ($platform -eq "ios-arm64")     -or ($platform -eq "all")

if ($shouldBuildWindows) { Build-Windows }
if ($shouldBuildLinux)   { Build-Linux }
if ($shouldBuildMacOS)   { Build-MacOS }
if ($shouldBuildAndroid) { Build-Android }
if ($shouldBuildIOS)     { Build-iOS }

$typeStr = if ($type -eq "static") { "静态库" } else { "动态库" }
Write-Host "`n=== 全部完成: $platform ($typeStr, Config=$config) ===" -ForegroundColor Green
