# Pictures of the on-screen controls without a phone: builds tests\android\touch_preview.cpp for the PC (clang++ from
# LLVM, under the build lock) and writes one PNG per screen shape into build\touch_preview.
#   scripts\android\touch_preview.ps1 [-NoBuild]
param([switch]$NoBuild)
$ErrorActionPreference = 'Stop'
$repo = (Resolve-Path "$PSScriptRoot\..\..").Path
$main = $repo
if ($repo -match '^(.*)\\\.claude\\worktrees\\[^\\]+$') { $main = $Matches[1] }
$out = Join-Path $repo 'build\touch_preview'
New-Item -ItemType Directory -Force $out | Out-Null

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
    $token = "android chat touch_preview $(Get-Date -Format s) $PID $([guid]::NewGuid())"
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
            "-I `"$repo\src`" -I `"$main\external\dynarmic\externals\fmt\include`" -I `"$main\external\SDL\include`" -I `"$main\external\imgui`" " +
            "`"$repo\tests\android\touch_preview.cpp`" `"$repo\src\android\touch.cpp`" -o `"$out\touch_preview.exe`"")
        if ($r.Code -ne 0) { ($r.Err -split "`n" | Select-String 'error' | Select-Object -First 30); exit 1 }
    } finally {
        if ((Test-Path "$lock\owner.txt") -and ((Get-Content "$lock\owner.txt" -Raw).Trim() -eq $token)) { Remove-Item -Recurse -Force $lock }
    }
}
$font = Join-Path $repo 'third_party\fonts\exo2\Exo2-ExtraBoldItalic.ttf'
# The Fold 7's cover screen and inner screen (landscape), and a common 20:9 phone.
foreach ($s in @(@('cover', 2520, 1080, ''), @('cover_pressed', 2520, 1080, 'stick A ZR camera'), @('inner', 2184, 1968, ''),
                 @('inner_pressed', 2184, 1968, 'stick A left'), @('phone', 2400, 1080, ''))) {
    $r = Invoke-Hidden "$out\touch_preview.exe" "`"$font`" $($s[1]) $($s[2]) `"$out\$($s[0]).png`" $($s[3])"
    "$($s[0]): " + $r.Out.Trim() + $r.Err.Trim()
}
