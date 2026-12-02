#Requires -Version 5.1
param(
    [string]$Version = "1.1.0",
    [ValidateSet("msvc-release", "mingw-release")]
    [string]$Preset = "msvc-release",
    [switch]$SkipCleanBuild
)

$ErrorActionPreference = 'Stop'
$RepoRoot = Split-Path -Parent $PSScriptRoot
Set-Location $RepoRoot

if ($Preset -eq "msvc-release" -and -not (Get-Command cl.exe -ErrorAction SilentlyContinue)) {
    $vswhere = Join-Path ${env:ProgramFiles(x86)} "Microsoft Visual Studio\Installer\vswhere.exe"
    if (-not (Test-Path $vswhere)) {
        throw "cl.exe not found on PATH and vswhere.exe not found at $vswhere"
    }
    $vsPath = & $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath | Select-Object -First 1
    if (-not $vsPath) {
        throw "Visual Studio C++ x64 build tools installation not found via vswhere"
    }
    $vcvars = Join-Path $vsPath "VC\Auxiliary\Build\vcvars64.bat"
    if (-not (Test-Path $vcvars)) {
        throw "vcvars64.bat not found at $vcvars"
    }
    Write-Host "=== Initializing MSVC x64 toolchain from $vcvars ==="
    $envDump = cmd /c "`"$vcvars`" >nul && set"
    if ($LASTEXITCODE -ne 0) {
        throw "Failed to initialize MSVC x64 environment via vcvars64.bat"
    }
    foreach ($line in $envDump) {
        if ($line -match '^([^=]+)=(.*)$') {
            [System.Environment]::SetEnvironmentVariable($matches[1], $matches[2], 'Process')
        }
    }
}

Write-Host "=== [1/5] Configure & Build GeekDeskCpp ($Preset) ==="
cmake --preset $Preset | Out-Host
if ($LASTEXITCODE -ne 0) {
    throw "cmake configure failed for preset $Preset (exit $LASTEXITCODE)"
}
if ($SkipCleanBuild) {
    cmake --build --preset $Preset | Out-Host
} else {
    cmake --build --preset $Preset --clean-first | Out-Host
}
if ($LASTEXITCODE -ne 0) {
    throw "cmake build failed for preset $Preset (exit $LASTEXITCODE)"
}

Write-Host "=== [2/5] Run Automated Unit Tests (ctest) ==="
ctest --preset $Preset --output-on-failure | Out-Host
if ($LASTEXITCODE -ne 0) {
    throw "ctest failed for preset $Preset (exit $LASTEXITCODE)"
}

$exePath = Join-Path $RepoRoot "build\$Preset\GeekDeskCpp.exe"
if (-not (Test-Path $exePath)) {
    throw "Executable not found: $exePath"
}

Write-Host "=== [3/5] Audit Binary Import Table ==="
$dllLines = @()
if (Get-Command dumpbin.exe -ErrorAction SilentlyContinue) {
    $rawImports = & dumpbin.exe /dependents $exePath
    if ($LASTEXITCODE -ne 0) {
        throw "dumpbin /dependents failed (exit $LASTEXITCODE)"
    }
    $dllLines = @(
        $rawImports |
        Where-Object { $_ -match '^\s+([A-Za-z0-9._-]+\.dll)\s*$' } |
        ForEach-Object { "DLL Name: $($matches[1])" }
    )
} elseif (Get-Command objdump.exe -ErrorAction SilentlyContinue) {
    $dllLines = @(
        & objdump.exe -p $exePath |
        Select-String "DLL Name" |
        ForEach-Object { $_.Line.Trim() }
    )
} else {
    throw "Neither dumpbin.exe nor objdump.exe found on PATH for import table audit"
}

if ($dllLines.Count -eq 0) {
    throw "No imported DLLs parsed from $exePath"
}
$dllLines | Out-Host

foreach ($forbidden in @('vcruntime', 'msvcp', 'concrt', 'libstdc++', 'libgcc', 'libwinpthread', 'd3d11', 'dxgi', 'everything')) {
    if ($dllLines -match [regex]::Escape($forbidden)) {
        throw "Forbidden DLL dependency found in import table: $forbidden"
    }
}

Write-Host "=== [4/5] Run 200-Cycle Headless UI Soak & Leak Check ==="
$soakData = Join-Path $env:TEMP ("gdcpp_release_soak_" + $PID)
New-Item -ItemType Directory -Force -Path $soakData | Out-Null
try {
    & $exePath --soak-test 200 --data-dir $soakData | Out-Host
    if ($LASTEXITCODE -ne 0) {
        throw "Soak test failed with exit code $LASTEXITCODE"
    }
} finally {
    Remove-Item -Recurse -Force $soakData -ErrorAction SilentlyContinue
}

Write-Host "=== [5/5] Stage Portable Package & SHA-256 ==="
$pkgName = "GeekDeskCpp-v$Version-win64-portable"
$distRoot = Join-Path $RepoRoot "dist"
$stageDir = Join-Path $distRoot $pkgName
$zipPath = Join-Path $distRoot "$pkgName.zip"
$hashPath = Join-Path $distRoot "$pkgName.zip.sha256"

Remove-Item -Recurse -Force $stageDir -ErrorAction SilentlyContinue
Remove-Item -Force $zipPath, $hashPath -ErrorAction SilentlyContinue
New-Item -ItemType Directory -Force -Path $stageDir | Out-Null

Copy-Item -Path $exePath -Destination (Join-Path $stageDir "GeekDeskCpp.exe") -Force

$readmeText = @"
GeekDeskCpp v$Version (Windows 10/11 x64 便携版)
================================================

简介
----
GeekDeskCpp 是基于原生 C++20 + Win32 + DWM + Direct2D Software（Mode A）构建的极简桌面启动器：
- 单文件绿色运行（MSVC /MT 静态构建 < 1 MB），零 .NET / VCRUNTIME / WebView2 / GPU UMD / Everything 外部依赖
- 兼容 GeekDeskNext Schema v1 数据目录（settings.json + catalog.json）
- 内置离线汉字全拼/首字母搜索，支持多屏混合 DPI 光标左上角对齐呼出
- 桌面拖放自动归纳（Move to Archive）、零轮询 NTFS File ID 改名追回与缺失文件引导
- 默认双击启动图标（可在设置中切换为单击），分离对象与空白区右键菜单
- 原子写入 + 每日快照 + 启动损坏自动恢复 + .gdbackup 单文件备份/恢复与 pre-restore-* 回滚保护

快速使用
--------
1. 请先解压到独立文件夹（如 D:\Tools\GeekDeskCpp\），直接双击 GeekDeskCpp.exe 即可在同级自动创建 data\ 并启动（默认热键 Ctrl+Q，鼠标中键可呼出/隐藏）。
2. 如需从 GeekDeskNext 迁移：退出原程序后，将原 data\ 文件夹完整复制到 GeekDeskCpp.exe 同级的 data\ 目录即可无缝接管。
3. 命令行参数：
   - --version                输出当前版本号与 Git 构建号
   - --data-dir <目录>        指定自定义数据目录
   - --verify-data <目录>     只读校验 settings.json / catalog.json 兼容性
   - --smoke-ui               执行一次快速渲染与内存检查
   - --soak-test [N]          执行 N 轮压测并核验 GDI/USER/句柄稳定性
"@
[System.IO.File]::WriteAllText((Join-Path $stageDir "README.txt"), $readmeText, (New-Object System.Text.UTF8Encoding($false)))

Compress-Archive -Path (Join-Path $stageDir "*") -DestinationPath $zipPath -CompressionLevel Optimal
$sha = (Get-FileHash -Path $zipPath -Algorithm SHA256).Hash.ToLowerInvariant()
[System.IO.File]::WriteAllText($hashPath, "$sha  $pkgName.zip`r`n", (New-Object System.Text.UTF8Encoding($false)))

Write-Host "Package ready:"
Write-Host "  EXE : $stageDir\GeekDeskCpp.exe ($((Get-Item $exePath).Length) bytes)"
Write-Host "  ZIP : $zipPath ($((Get-Item $zipPath).Length) bytes)"
Write-Host "  SHA : $sha"
