# QRcodeAnalyzer

QRコードを読み取ってテキストにする Windows アプリ (C++ / Win32 / OpenCV)。

## 使い方
`dist\QRcodeAnalyzer\QRcodeAnalyzer.exe` を起動 (同じフォルダの DLL が必要。配布時はフォルダごとコピー)。

- **画像を開く** / ウィンドウに **ドラッグ&ドロップ** / exe に画像をドロップ
- **貼り付け (Ctrl+V)**: スクリーンショット (Win+Shift+S) やコピーした画像を解析
- **カメラで読み取り**: Webカメラに映すと読み取った時点で停止
- 複数のQRコードを一度に検出し、プレビューに枠と番号を表示
- 文字コードは UTF-8 → Shift_JIS の順で自動判定
- **テキストをコピー** / **保存** (UTF-8)

CLI: `QRcodeAnalyzer.exe --cli image1.png image2.jpg` で標準出力に結果を出力。

## ビルド
MSYS2 UCRT64 の `g++` と `mingw-w64-ucrt-x86_64-opencv` が必要。

```powershell
.\build.ps1
```
"# QRcodeAnalyzer" 
