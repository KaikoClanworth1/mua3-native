# Builds the Android runtime (android/CMakeLists.txt) with the NDK, under the shared build lock, on CPUs 8-15 at
# below-normal priority, with no window.   scripts\android\build.ps1 [-Target main] [-Jobs 4] [-KeepGoing]
# -VersionName 0.4.14: the version a release build shows (default: git describe, read again at every build).
param([string]$Target = 'main', [int]$Jobs = 4, [switch]$KeepGoing, [string]$Config = 'RelWithDebInfo', [string]$VersionName = '')
$ErrorActionPreference = 'Stop'
$repo = (Resolve-Path "$PSScriptRoot\..\..").Path
$sdk = if ($env:ANDROID_HOME) { $env:ANDROID_HOME } else { 'D:\Android\sdk' }
$ndk = Join-Path $sdk 'ndk\30.0.16248370'
$cmakeBin = Join-Path $sdk 'cmake\3.31.6\bin'
$out = Join-Path $repo 'build\android'
New-Item -ItemType Directory -Force $out | Out-Null
$log = Join-Path $out 'build.log'

# The build lock is the main checkout's (worktrees share it): ...\MUA 3\build\locks\build
$main = $repo
if ($repo -match '^(.*)\\\.claude\\worktrees\\[^\\]+$') { $main = $Matches[1] }
$lock = Join-Path $main 'build\locks\build'
$token = "android chat $(Get-Date -Format s) $PID $([guid]::NewGuid())"
function Test-Mine { (Test-Path "$lock\owner.txt") -and ((Get-Content "$lock\owner.txt" -Raw).Trim() -eq $token) }
while ($true) {
    try {
        New-Item -ItemType Directory -Force (Split-Path $lock) | Out-Null
        if (Test-Path $lock) { Start-Sleep -Seconds 30; continue } # another chat's: wait, never touch it
        [IO.Directory]::CreateDirectory($lock) | Out-Null
        $f = [IO.File]::Open("$lock\owner.txt", [IO.FileMode]::CreateNew, [IO.FileAccess]::Write)
        $b = [Text.Encoding]::UTF8.GetBytes($token); $f.Write($b, 0, $b.Length); $f.Close()
        break
    } catch [IO.IOException] { Start-Sleep -Seconds 30 }
}
try {
    function Invoke-Hidden([string]$exe, [string]$arguments) {
        $psi = New-Object Diagnostics.ProcessStartInfo
        $psi.FileName = $exe; $psi.Arguments = $arguments; $psi.WorkingDirectory = $out
        $psi.UseShellExecute = $false; $psi.CreateNoWindow = $true
        $psi.RedirectStandardOutput = $true; $psi.RedirectStandardError = $true
        $psi.EnvironmentVariables['PATH'] = "$cmakeBin;" + $env:PATH
        $p = New-Object Diagnostics.Process
        $p.StartInfo = $psi
        $sink = [IO.StreamWriter]::new($log, $true)
        $handler = { if ($null -ne $EventArgs.Data) { $Event.MessageData.WriteLine($EventArgs.Data) } }
        $e1 = Register-ObjectEvent $p OutputDataReceived -Action $handler -MessageData $sink
        $e2 = Register-ObjectEvent $p ErrorDataReceived -Action $handler -MessageData $sink
        [void]$p.Start()
        $p.ProcessorAffinity = [IntPtr]0xFF00
        $p.PriorityClass = 'BelowNormal'
        $p.BeginOutputReadLine(); $p.BeginErrorReadLine()
        while (-not $p.WaitForExit(500)) { }
        $p.WaitForExit()
        Start-Sleep -Milliseconds 200
        Unregister-Event $e1.Name; Unregister-Event $e2.Name
        $sink.Close()
        return $p.ExitCode
    }
    Set-Content $log "build $(Get-Date -Format s)" -Encoding utf8
    $code = 0
    if ($true) { # (every time: the configure step reads the version)
        $toolchain = (Join-Path $ndk 'build\cmake\android.toolchain.cmake') -replace '\\', '/'
        $code = Invoke-Hidden "$cmakeBin\cmake.exe" ("-S `"$repo\android`" -B `"$out`" -G Ninja -DCMAKE_TOOLCHAIN_FILE=`"$toolchain`" " +
            "-DANDROID_ABI=arm64-v8a -DANDROID_PLATFORM=android-29 -DANDROID_STL=c++_shared -DCMAKE_BUILD_TYPE=$Config " +
            "-DCMAKE_MAKE_PROGRAM=`"$cmakeBin\ninja.exe`" -DMUA3_VERSION_NAME=`"$VersionName`"")
    }
    if ($code -eq 0) {
        $k = if ($KeepGoing) { '-k 0' } else { '' }
        $code = Invoke-Hidden "$cmakeBin\ninja.exe" "-C `"$out`" -j $Jobs $k $Target"
    }
    "exit $code" | Add-Content $log -Encoding utf8
    exit $code
} finally {
    if (Test-Mine) { Remove-Item -Recurse -Force $lock }
}
