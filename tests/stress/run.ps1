# Builds the small games and runs every line of cases.txt. In a prompt that has Visual C++ (vcvars64), on Windows 10 or later:
#   ./run.ps1 -Dll path\OptiScaler.dll [-Only name] [-Part 1 -Parts 3]
param([Parameter(Mandatory)][string]$Dll, [string]$Only = "", [int]$Part = 1, [int]$Parts = 1, [string]$Out = "$PSScriptRoot\results")
$ErrorActionPreference = "Stop"
$Dll = (Resolve-Path $Dll).Path; $here = "$PSScriptRoot\run"
New-Item -ItemType Directory -Force $here, "$here\D3D12", $Out | Out-Null
Set-Location $here

# Microsoft's own check of every call. Without it the runs still say whether anything crashes.
try {
    Invoke-WebRequest "https://www.nuget.org/api/v2/package/microsoft.direct3d.d3d12/1.616.1" -OutFile agility.zip
    Expand-Archive agility.zip agility -Force
    Copy-Item agility\build\native\bin\x64\D3D12Core.dll, agility\build\native\bin\x64\d3d12SDKLayers.dll D3D12
} catch { Write-Host "no debug layer: $_" }

$flags = "/nologo", "/std:c++latest", "/EHsc", "/O2", "/MT"
$agility = if (Test-Path D3D12\d3d12SDKLayers.dll) { "/DSTRESS_AGILITY=616" } else { "/DSTRESS_PLAIN" }
cl @flags /LD "$PSScriptRoot\fake_core.cpp" /Fe:_nvngx.dll | Out-Host
cl @flags /LD "$PSScriptRoot\fake_model.cpp" /Fe:nvngx.dll_dlssnr.dll d3d12.lib dxguid.lib | Out-Host
cl @flags $agility "$PSScriptRoot\game.cpp" /Fe:game.exe d3d12.lib dxgi.lib dxguid.lib user32.lib winmm.lib psapi.lib | Out-Host
cl @flags "$PSScriptRoot\game11.cpp" /Fe:game11.exe d3d11.lib dxgi.lib dxguid.lib user32.lib winmm.lib | Out-Host
Copy-Item $Dll winmm.dll -Force
"a stand-in" | Out-File nvngx_dlssnr.dll

$failed = @()
$number = 0

foreach ($line in Get-Content "$PSScriptRoot\cases.txt") {
    if (!$line -or $line.StartsWith("#")) { continue }
    $name, $frames, $steps, $settings, $environment = $line -split '\|'
    if ($Only -and $name -notlike $Only) { continue }

    # On several machines at once. Those that are held against one another stay together.
    $mine = if ($name -like "picture-*") { 1 } else { $number++ % $Parts + 1 }
    if ($mine -ne $Part) { continue }

    @("[Upscalers]", "Dx12Upscaler=fsr21", "Dx11Upscaler=fsr21_12", "[DlssNr]", "Enabled=true", "TestTools=true") + ($settings -split ';;') +
        @("[Menu]", "DisableSplash=true", "[Log]", "LogToFile=true", "LogLevel=2", "[Hotfix]", "CheckForUpdate=false") | Out-File OptiScaler.ini -Encoding ascii
    Remove-Item OptiScaler.log, said.txt, faults.txt, last.raw, dlssnr-set.txt -ErrorAction SilentlyContinue

    $set = @{ STRESS_WARP = "1"; STRESS_DEBUG = "1"; STRESS_WIDTH = "320" }
    if ($environment -match "NODEBUG") { $set.Remove("STRESS_DEBUG") }
    foreach ($pair in ($environment -split ' ')) { if ($pair) { $k, $v = $pair -split '='; $set[$k] = $v } }
    foreach ($k in $set.Keys) { Set-Item "env:$k" $set[$k] }

    $given = @($frames); if ($steps) { $given += $steps }
    $program = if ($name -like "x-dx11*") { ".\game11.exe" } else { ".\game.exe" }
    $p = Start-Process $program -ArgumentList $given -PassThru -NoNewWindow
    $null = $p.Handle
    $code = if ($p.WaitForExit(90000 + 400 * [int]$frames)) { $p.ExitCode } else { $p.Kill(); "never came back" }
    foreach ($k in $set.Keys) { Remove-Item "env:$k" }

    Copy-Item said.txt "$Out\$name.txt" -ErrorAction SilentlyContinue

    if ($name -like "picture-*") {
        Copy-Item last.raw "$name.raw" -Force -ErrorAction SilentlyContinue
        $p = Start-Process .\game.exe -ArgumentList "alike", "picture-off.raw", "$name.raw" -PassThru -NoNewWindow -Wait
        Get-Content said.txt | Add-Content "$Out\$name.txt"
        if ($code -eq 0 -and $p.ExitCode -ne 0) { $code = "another picture" }
    }

    Copy-Item OptiScaler.log "$Out\$name.log" -ErrorAction SilentlyContinue
    "code $code" | Add-Content "$Out\$name.txt"
    $ok = $code -eq 0
    Write-Host ("{0,-18} {1}" -f $name, $(if ($ok) { "ok" } else { "FAILED ($code)" }))
    if (!$ok) { $failed += $name; Get-Content said.txt -Tail 30 -ErrorAction SilentlyContinue | Out-Host }
}

Write-Host ""
if ($failed.Count) { Write-Host "$($failed.Count) failed: $($failed -join ', ')"; exit 1 }
Write-Host "all of them ran"
