# The SPIR-V generator against every shader of the installed game, on the PC: builds tests\spirv\corpus_check.cpp
# (clang++ from LLVM, under the build lock), runs it on <main checkout>\game\romfs and nsodump's main.bin, then
# validates every module with spirv-val from the NDK. Work files go to build\corpus (never committed: game-derived).
#   scripts\android\corpus_check.ps1 [-NoBuild] [-NoValidate]
param([switch]$NoBuild, [switch]$NoValidate)
$ErrorActionPreference = 'Stop'
$repo = (Resolve-Path "$PSScriptRoot\..\..").Path
$main = $repo
if ($repo -match '^(.*)\\\.claude\\worktrees\\[^\\]+$') { $main = $Matches[1] }
$out = Join-Path $repo 'build\corpus'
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
    $token = "android chat corpus_check $(Get-Date -Format s) $PID $([guid]::NewGuid())"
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
        $src = @('tests\spirv\corpus_check.cpp', 'src\gpu\dxbc\spirv.cpp', 'src\gpu\shader\translator.cpp', 'src\gpu\shader\maxwell_isa.cpp',
                 'src\gpu\shader\harvest.cpp', 'src\gpu\shader\known_programs.cpp', 'src\common\common.cpp') | ForEach-Object { "`"$repo\$_`"" }
        $r = Invoke-Hidden 'C:\Program Files\LLVM\bin\clang++.exe' ("-std=c++20 -O2 -DFMT_HEADER_ONLY -DNOMINMAX -D_CRT_SECURE_NO_WARNINGS -Wno-everything " +
            "-I `"$repo\src`" -I `"$main\external\dynarmic\externals\fmt\include`" $($src -join ' ') -o `"$out\corpus_check.exe`"")
        if ($r.Code -ne 0) { ($r.Err -split "`n" | Select-String 'error' | Select-Object -First 30); exit 1 }
    } finally {
        if ((Test-Path "$lock\owner.txt") -and ((Get-Content "$lock\owner.txt" -Raw).Trim() -eq $token)) { Remove-Item -Recurse -Force $lock }
    }
}
$r = Invoke-Hidden "$out\corpus_check.exe" "`"$main\game\romfs`" `"$main\build\recomp_work\nso\main.bin`" `"$out`""
$r.Out.TrimEnd()
if ($r.Err) { $r.Err.TrimEnd() }
if (-not $NoValidate) {
    $bad = 0; $n = 0; $kinds = @{}
    foreach ($spv in Get-ChildItem "$out\spv" -Filter *.spv) {
        $n++
        $v = Invoke-Hidden "$tools\spirv-val.exe" "--target-env vulkan1.1 `"$($spv.FullName)`""
        if ($v.Code -ne 0) {
            $bad++
            $msg = (($v.Err + $v.Out) -split "`n" | Select-Object -First 1).Trim() -replace 'line \d+: ', '' -replace "'\d+\[%[^']*\]'", "'id'" -replace '<id> \S+', '<id>'
            if (-not $kinds.ContainsKey($msg)) { $kinds[$msg] = @() }
            if ($kinds[$msg].Count -lt 3) { $kinds[$msg] += $spv.Name }
        }
    }
    "$n modules validated, $bad not valid"
    foreach ($k in $kinds.Keys) { "  $k   e.g. $($kinds[$k] -join ', ')" }
}
