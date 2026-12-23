# Builds tests\spirv\spirv_check.cpp for the PC (clang++ from LLVM), compiles every HLSL file of a folder to SPIR-V
# with the port's own generator and validates each with spirv-val from the NDK.
#   scripts\android\spirv_check.ps1 [-Shaders <folder of *.hlsl>] [-NoBuild]
param([string]$Shaders = '', [switch]$NoBuild)
$ErrorActionPreference = 'Stop'
$repo = (Resolve-Path "$PSScriptRoot\..\..").Path
$main = $repo
if ($repo -match '^(.*)\\\.claude\\worktrees\\[^\\]+$') { $main = $Matches[1] }
if (-not $Shaders) { $Shaders = Join-Path $main 'shader_override' }
$out = Join-Path $repo 'build\spirv_check'
New-Item -ItemType Directory -Force $out | Out-Null
$tools = 'D:\Android\sdk\ndk\30.0.16248370\shader-tools\windows-x86_64'

function Invoke-Hidden([string]$exe, [string]$arguments) {
    $psi = New-Object Diagnostics.ProcessStartInfo
    $psi.FileName = $exe; $psi.Arguments = $arguments; $psi.WorkingDirectory = $out
    $psi.UseShellExecute = $false; $psi.CreateNoWindow = $true
    $psi.RedirectStandardOutput = $true; $psi.RedirectStandardError = $true
    $p = [Diagnostics.Process]::Start($psi)
    $p.ProcessorAffinity = [IntPtr]0xFF00; $p.PriorityClass = 'BelowNormal'
    $so = $p.StandardOutput.ReadToEndAsync(); $se = $p.StandardError.ReadToEndAsync()
    $p.WaitForExit()
    [pscustomobject]@{ Code = $p.ExitCode; Out = $so.Result; Err = $se.Result }
}

if (-not $NoBuild) {
    $lock = Join-Path $main 'build\locks\build'
    $token = "android chat spirv_check $(Get-Date -Format s) $PID $([guid]::NewGuid())"
    while ($true) {
        try {
            if (Test-Path $lock) { Start-Sleep -Seconds 20; continue }
            [IO.Directory]::CreateDirectory($lock) | Out-Null
            $f = [IO.File]::Open("$lock\owner.txt", [IO.FileMode]::CreateNew, [IO.FileAccess]::Write)
            $b = [Text.Encoding]::UTF8.GetBytes($token); $f.Write($b, 0, $b.Length); $f.Close()
            break
        } catch [IO.IOException] { Start-Sleep -Seconds 20 }
    }
    try {
        $r = Invoke-Hidden 'C:\Program Files\LLVM\bin\clang++.exe' ("-std=c++20 -O1 -DFMT_HEADER_ONLY -DNOMINMAX -D_CRT_SECURE_NO_WARNINGS -Wno-everything " +
            "-I `"$repo\src`" -I `"$main\external\dynarmic\externals\fmt\include`" `"$repo\tests\spirv\spirv_check.cpp`" " +
            "`"$repo\src\gpu\dxbc\spirv.cpp`" -o `"$out\spirv_check.exe`"")
        if ($r.Code -ne 0) { ($r.Err -split "`n" | Select-String 'error' | Select-Object -First 30); exit 1 }
    } finally {
        if ((Test-Path "$lock\owner.txt") -and ((Get-Content "$lock\owner.txt" -Raw).Trim() -eq $token)) { Remove-Item -Recurse -Force $lock }
    }
}
Get-ChildItem $out -Filter *.spv | Remove-Item
$files = (Get-ChildItem $Shaders -Filter *.hlsl | ForEach-Object { "`"$($_.FullName)`"" }) -join ' '
$r = Invoke-Hidden "$out\spirv_check.exe" "`"$out`" $files"
$r.Out.TrimEnd()
$bad = 0
foreach ($spv in Get-ChildItem $out -Filter *.spv) {
    $v = Invoke-Hidden "$tools\spirv-val.exe" "--target-env vulkan1.1 `"$($spv.FullName)`""
    if ($v.Code -ne 0) { $bad++; "$($spv.Name): " + (($v.Err + $v.Out) -split "`n" | Select-Object -First 3 | ForEach-Object { $_.Trim() }) -join ' | ' }
}
"$((Get-ChildItem $out -Filter *.spv).Count) modules, $bad not valid"
