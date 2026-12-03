param([string]$Fxc = '')
$ErrorActionPreference = 'Stop'
if (!$Fxc) {
    $cmd = Get-Command fxc.exe -ErrorAction SilentlyContinue
    if ($cmd) { $Fxc = $cmd.Source }
    else {
        $kits = Join-Path ${env:ProgramFiles(x86)} 'Windows Kits\10\bin'
        $candidate = Get-ChildItem -Path $kits -Filter fxc.exe -Recurse -ErrorAction SilentlyContinue | Where-Object { $_.Directory.Name -eq 'x64' } | Sort-Object FullName -Descending | Select-Object -First 1
        if ($candidate) { $Fxc = $candidate.FullName }
    }
}
if (!$Fxc -or !(Test-Path $Fxc)) { throw 'fxc.exe not found. Install the Windows SDK or supply -Fxc with its full path.' }
$dest = Join-Path (Split-Path $PSScriptRoot -Parent) 'features\ShaderBytecode.h'
$tmp = Join-Path ([IO.Path]::GetTempPath()) ([Guid]::NewGuid().ToString())
[IO.Directory]::CreateDirectory($tmp) | Out-Null
try {
    $header = New-Object System.Text.StringBuilder
    [void]$header.AppendLine('#pragma once')
    [void]$header.AppendLine('#include <windows.h>')
    $entries = @(
        @{File='VehicleMask.hlsl'; Entry='main'; Name='g_VehicleMask'; Opt='/O1'},
        @{File='MotionBlur.hlsl'; Entry='main'; Name='g_MotionBlur'; Opt='/O3'},
        @{File='CarShadowFix.hlsl'; Entry='main'; Name='g_CarShadow'; Opt='/O3'},
        @{File='TrafficShadows.hlsl'; Entry='main'; Name='g_TrafficShadow'; Opt='/O3'},
        @{File='ContactShadows.hlsl'; Entry='main'; Name='g_CSMain'; Opt='/O3'},
        @{File='ContactShadows.hlsl'; Entry='blurMain'; Name='g_CSBlur'; Opt='/O3'},
        @{File='ContactShadows.hlsl'; Entry='composeMain'; Name='g_CSCompose'; Opt='/O3'}
    )
    foreach ($item in $entries) {
        $source = Join-Path $PSScriptRoot $item.File
        $bin = Join-Path $tmp ($item.Name + '.bin')
        & $Fxc /nologo /T ps_3_0 /E $item.Entry $item.Opt /Fo $bin $source
        if ($LASTEXITCODE -ne 0) { throw "Shader compilation failed: $($item.File) / $($item.Entry)" }
        $bytes = [IO.File]::ReadAllBytes($bin)
        if (($bytes.Length % 4) -ne 0 -or $bytes.Length -lt 8 -or [BitConverter]::ToUInt32($bytes,0) -ne 4294902528) { throw 'Invalid ps_3_0 bytecode' }
        [void]$header.AppendLine(('static const DWORD {0}[] = {{' -f $item.Name))
        for ($i=0; $i -lt $bytes.Length; $i+=4) {
            [void]$header.Append(('0x{0:X8}u, ' -f [BitConverter]::ToUInt32($bytes,$i)))
            if (($i % 32) -eq 28) { [void]$header.AppendLine() }
        }
        [void]$header.AppendLine('};')
    }
    [IO.File]::WriteAllText($dest,$header.ToString(),[Text.Encoding]::ASCII)
    Write-Host "Generated $dest"
} finally { Remove-Item $tmp -Recurse -Force }
