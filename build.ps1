# QRcodeAnalyzer ビルドスクリプト (MSYS2 UCRT64 の g++ / OpenCV を使用)
$ErrorActionPreference = 'Stop'
$root   = $PSScriptRoot
$msys   = 'C:\msys64\ucrt64'
$dist   = Join-Path $root 'dist\QRcodeAnalyzer'
$env:PATH = "$msys\bin;C:\msys64\usr\bin;$env:PATH"

New-Item -ItemType Directory -Force $dist | Out-Null

& "$msys\bin\g++.exe" -std=c++17 -O2 -municode -mwindows `
    "$root\src\main.cpp" -o "$dist\QRcodeAnalyzer.exe" `
    -I"$msys\include\opencv4" `
    -lopencv_wechat_qrcode -lopencv_objdetect -lopencv_videoio -lopencv_imgcodecs -lopencv_imgproc -lopencv_core `
    -lcomdlg32 -lcomctl32 -lshell32 -lgdi32 -luser32 `
    -static-libgcc -static-libstdc++
if ($LASTEXITCODE -ne 0) { throw 'compile failed' }

# 依存DLLを exe の隣にコピー (MSYS2 由来のものだけ)
$dlls = & ldd "$dist\QRcodeAnalyzer.exe" | ForEach-Object {
    if ($_ -match '=>\s+(/ucrt64/bin/\S+)') { $Matches[1] }
} | Sort-Object -Unique
foreach ($d in $dlls) {
    $win = 'C:\msys64' + ($d -replace '/', '\')
    Copy-Item $win $dist -Force
}
Write-Host "Built: $dist\QRcodeAnalyzer.exe  ($($dlls.Count) DLLs copied)"
