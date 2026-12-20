# 在当前 PowerShell 会话中导入 MSVC x64 开发环境（cl.exe / INCLUDE / LIB / Windows SDK）。
#
# 用法（注意前面的点号，dot-source 才能在当前会话生效）：
#   . .\scripts\env\activate-msvc.ps1
#
# 随后可直接：
#   cmake --preset windows-msvc
#   cmake --build --preset windows-msvc
#
# 说明：
#   - 通过 vswhere 定位最新一个带 MSVC x64 工具链的 Visual Studio 实例，避免硬编码 VS 版本目录；
#   - 优先使用 VS 自带的 Microsoft.VisualStudio.DevShell.dll（Enter-VsDevShell，纯 PowerShell，无需 cmd 子进程）；
#   - 老版本无 DevShell 时回退到 vcvars64.bat + `set` 回灌；
#   - 本脚本不写入任何文件，也不修改注册表。

$ErrorActionPreference = 'Stop'

$vswhere = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio\Installer\vswhere.exe'
if (-not (Test-Path $vswhere)) {
  throw '未找到 vswhere.exe：请先安装 Visual Studio（勾选“使用 C++ 的桌面开发”工作负载）。'
}

$vsPath = & $vswhere -latest -products * `
  -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 `
  -property installationPath
if (-not $vsPath) {
  throw '未找到带 MSVC x64 工具链的 Visual Studio 实例：请在安装器中补装 MSVC x64/x86 生成工具。'
}

$devShell = Join-Path $vsPath 'Common7\Tools\Microsoft.VisualStudio.DevShell.dll'
if (Test-Path $devShell) {
  Import-Module $devShell
  Enter-VsDevShell -VsInstallPath $vsPath -SkipAutomaticLocation `
    -DevCmdArguments '-arch=x64 -host_arch=x64' | Out-Null
} else {
  $vcvars = Join-Path $vsPath 'VC\Auxiliary\Build\vcvars64.bat'
  if (-not (Test-Path $vcvars)) {
    throw "既没有 DevShell.dll，也没有 vcvars64.bat：$vsPath"
  }
  $envLines = & cmd.exe /c "call `"$vcvars`" >nul 2>&1 && set"
  if ($LASTEXITCODE -ne 0) {
    throw "vcvars64.bat 执行失败（exit $LASTEXITCODE）：$vcvars"
  }
  foreach ($line in $envLines) {
    $idx = $line.IndexOf('=')
    if ($idx -lt 1) { continue }
    Set-Item -Path ('Env:' + $line.Substring(0, $idx)) -Value $line.Substring($idx + 1)
  }
}

$clSource = (Get-Command cl.exe -ErrorAction SilentlyContinue).Source
Write-Host "MSVC 环境已导入：$vsPath"
Write-Host "  cl.exe      -> $clSource"
Write-Host "  Windows SDK -> $env:WindowsSdkDir"
