// QR Code Analyzer - Win32 GUI + OpenCV
// 画像ファイル / ドラッグ&ドロップ / クリップボード貼り付け / カメラ からQRコードを読み取り、文字起こしする。
#ifndef UNICODE
#define UNICODE
#endif
#ifndef _UNICODE
#define _UNICODE
#endif
#include <windows.h>
#include <windowsx.h>
#include <commdlg.h>
#include <shellapi.h>
#include <commctrl.h>

#include <opencv2/core.hpp>
#include <opencv2/imgcodecs.hpp>
#include <opencv2/imgproc.hpp>
#include <opencv2/objdetect.hpp>
#include <opencv2/videoio.hpp>
#include <opencv2/wechat_qrcode.hpp>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <memory>
#include <string>
#include <thread>
#include <vector>

namespace {

constexpr int IDC_BTN_OPEN = 101;
constexpr int IDC_BTN_PASTE = 102;
constexpr int IDC_BTN_CAMERA = 103;
constexpr int IDC_BTN_COPY = 104;
constexpr int IDC_BTN_SAVE = 105;
constexpr int IDC_EDIT = 106;
constexpr int IDC_STATUS = 107;
constexpr UINT WM_APP_CAMFRAME = WM_APP + 1;
constexpr UINT WM_APP_CAMDONE = WM_APP + 2;

struct QrResult {
    std::string raw;               // 生バイト列
    std::vector<cv::Point2f> pts;  // 4頂点
};

HWND g_hwnd, g_btnOpen, g_btnPaste, g_btnCamera, g_btnCopy, g_btnSave, g_edit, g_status;
HFONT g_font, g_monoFont;
cv::Mat g_display;  // プレビュー用 (BGR, 検出枠描画済み)
CRITICAL_SECTION g_cs;
std::thread g_camThread;
std::atomic<bool> g_camRunning{false};
std::vector<QrResult> g_camResults;  // カメラスレッド→UIスレッドへの受け渡し

// ---------- 文字コード ----------
std::wstring toWide(const std::string& s, UINT cp, DWORD flags = 0) {
    if (s.empty()) return L"";
    int n = MultiByteToWideChar(cp, flags, s.data(), (int)s.size(), nullptr, 0);
    if (n <= 0) return L"";
    std::wstring w(n, L'\0');
    MultiByteToWideChar(cp, flags, s.data(), (int)s.size(), w.data(), n);
    return w;
}

std::string toUtf8(const std::wstring& w) {
    if (w.empty()) return "";
    int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    std::string s(n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), s.data(), n, nullptr, nullptr);
    return s;
}

// QRの中身はUTF-8が多いが、日本ではShift_JISも多いので両方試す
std::wstring decodeText(const std::string& raw, const wchar_t** encName) {
    std::wstring w = toWide(raw, CP_UTF8, MB_ERR_INVALID_CHARS);
    if (!w.empty() || raw.empty()) { *encName = L"UTF-8"; return w; }
    w = toWide(raw, 932, MB_ERR_INVALID_CHARS);
    if (!w.empty()) { *encName = L"Shift_JIS"; return w; }
    *encName = L"Latin-1";
    return toWide(raw, 28591);
}

// エディットコントロール用に改行を CRLF に正規化
std::wstring toCrlf(const std::wstring& in) {
    std::wstring out;
    out.reserve(in.size() + 16);
    for (size_t i = 0; i < in.size(); ++i) {
        wchar_t c = in[i];
        if (c == L'\r') {
            out += L"\r\n";
            if (i + 1 < in.size() && in[i + 1] == L'\n') ++i;
        } else if (c == L'\n') {
            out += L"\r\n";
        } else {
            out += c;
        }
    }
    return out;
}

// ---------- QR 解析 ----------
cv::wechat_qrcode::WeChatQRCode& wechat() {
    static cv::wechat_qrcode::WeChatQRCode d;  // モデル無し: 従来型検出器+ZXingデコーダ
    return d;
}

void addUnique(std::vector<QrResult>& out, const std::string& s, std::vector<cv::Point2f> pts) {
    if (s.empty()) return;
    // 同じ内容でも別の位置にあるQRは別物として扱う (位置が重なる場合のみ重複とみなす)
    auto center = [](const std::vector<cv::Point2f>& p) {
        cv::Point2f c(0, 0);
        for (auto& q : p) c += q;
        return c * (1.0f / p.size());
    };
    for (auto& r : out) {
        if (r.raw != s) continue;
        if (r.pts.size() != 4 || pts.size() != 4) return;
        float size = (float)cv::norm(r.pts[0] - r.pts[2]);
        if (cv::norm(center(r.pts) - center(pts)) < size * 0.5f) return;
    }
    out.push_back({s, std::move(pts)});
}

// all=false: 最初に見つかった検出器で終了 (カメラ用・高速)
// all=true : 全検出器の結果を統合 (静止画用・取りこぼし防止)
std::vector<QrResult> decodeOnce(const cv::Mat& bgr, bool all = false) {
    std::vector<QrResult> out;
    try {
        std::vector<cv::Mat> points;
        auto texts = wechat().detectAndDecode(bgr, points);
        for (size_t i = 0; i < texts.size(); ++i) {
            std::vector<cv::Point2f> pts;
            if (i < points.size() && points[i].rows >= 4)
                for (int k = 0; k < 4; ++k)
                    pts.emplace_back(points[i].at<float>(k, 0), points[i].at<float>(k, 1));
            addUnique(out, texts[i], pts);
        }
    } catch (const cv::Exception&) {
    }
    if (!all && !out.empty()) return out;

    // フォールバック: OpenCV 標準の検出器
    try {
        cv::QRCodeDetector det;
        std::vector<std::string> texts;
        std::vector<cv::Point2f> pts;
        if (det.detectAndDecodeMulti(bgr, texts, pts)) {
            for (size_t i = 0; i < texts.size(); ++i) {
                std::vector<cv::Point2f> p;
                if (pts.size() >= (i + 1) * 4) p.assign(pts.begin() + i * 4, pts.begin() + i * 4 + 4);
                addUnique(out, texts[i], p);
            }
        }
    } catch (const cv::Exception&) {
    }
    if (!all && !out.empty()) return out;
    try {
        cv::QRCodeDetectorAruco det;
        std::vector<std::string> texts;
        std::vector<cv::Point2f> pts;
        if (det.detectAndDecodeMulti(bgr, texts, pts)) {
            for (size_t i = 0; i < texts.size(); ++i) {
                std::vector<cv::Point2f> p;
                if (pts.size() >= (i + 1) * 4) p.assign(pts.begin() + i * 4, pts.begin() + i * 4 + 4);
                addUnique(out, texts[i], p);
            }
        }
    } catch (const cv::Exception&) {
    }
    return out;
}

// 静止画用: 全検出器 × 複数の前処理 (余白付与・拡大縮小・白黒反転・二値化) の結果を統合する
std::vector<QrResult> decodeRobust(const cv::Mat& src) {
    std::vector<QrResult> out;
    auto merge = [&](std::vector<QrResult> v, double scale, float offset) {
        for (auto& q : v) {
            for (auto& p : q.pts) p = p * (float)(1.0 / scale) - cv::Point2f(offset, offset);
            addUnique(out, q.raw, q.pts);
        }
    };
    merge(decodeOnce(src, true), 1.0, 0);
    {
        int pad = std::max(20, std::min(src.cols, src.rows) / 10);  // クワイエットゾーン不足対策
        cv::Mat padded;
        cv::copyMakeBorder(src, padded, pad, pad, pad, pad, cv::BORDER_CONSTANT, cv::Scalar(255, 255, 255));
        merge(decodeOnce(padded, true), 1.0, (float)pad);
    }
    for (double s : {2.0, 0.5, 3.0}) {
        cv::Mat scaled;
        cv::resize(src, scaled, cv::Size(), s, s, s > 1 ? cv::INTER_NEAREST : cv::INTER_AREA);
        if (scaled.cols < 50 || scaled.rows < 50 || (double)scaled.cols * scaled.rows > 25e6) continue;
        merge(decodeOnce(scaled, true), s, 0);
    }
    cv::Mat gray, inv, bin, tmp;
    cv::cvtColor(src, gray, cv::COLOR_BGR2GRAY);
    cv::bitwise_not(gray, inv);  // 白黒反転QR
    cv::cvtColor(inv, tmp, cv::COLOR_GRAY2BGR);
    merge(decodeOnce(tmp, true), 1.0, 0);
    cv::adaptiveThreshold(gray, bin, 255, cv::ADAPTIVE_THRESH_GAUSSIAN_C, cv::THRESH_BINARY, 51, 5);
    cv::cvtColor(bin, tmp, cv::COLOR_GRAY2BGR);
    merge(decodeOnce(tmp, true), 1.0, 0);
    // 画像内の位置順 (上→下, 左→右) に並べる
    std::stable_sort(out.begin(), out.end(), [](const QrResult& a, const QrResult& b) {
        if (a.pts.size() != 4 || b.pts.size() != 4) return false;
        cv::Point2f ca = (a.pts[0] + a.pts[2]) * 0.5f, cb = (b.pts[0] + b.pts[2]) * 0.5f;
        float h = (float)cv::norm(a.pts[0] - a.pts[2]) * 0.5f;
        if (std::abs(ca.y - cb.y) > h) return ca.y < cb.y;
        return ca.x < cb.x;
    });
    return out;
}

// ---------- 表示 ----------
void setStatus(const std::wstring& s) { SetWindowTextW(g_status, s.c_str()); }

cv::Mat annotate(const cv::Mat& img, const std::vector<QrResult>& res) {
    cv::Mat out = img.clone();
    int thick = std::max(2, std::min(out.cols, out.rows) / 200);
    for (size_t i = 0; i < res.size(); ++i) {
        const auto& p = res[i].pts;
        if (p.size() != 4) continue;
        std::vector<cv::Point> poly;
        for (auto& q : p) poly.emplace_back(cvRound(q.x), cvRound(q.y));
        cv::polylines(out, poly, true, cv::Scalar(0, 200, 0), thick, cv::LINE_AA);
        double fs = std::max(0.6, thick * 0.5);
        cv::putText(out, "#" + std::to_string(i + 1), poly[0] + cv::Point(0, -thick * 2),
                    cv::FONT_HERSHEY_SIMPLEX, fs, cv::Scalar(0, 0, 255), thick, cv::LINE_AA);
    }
    return out;
}

void showResults(const std::vector<QrResult>& res, const std::wstring& source) {
    std::wstring text;
    if (res.empty()) {
        text = L"";
        setStatus(L"QRコードが見つかりませんでした: " + source);
    } else {
        for (size_t i = 0; i < res.size(); ++i) {
            const wchar_t* enc = L"";
            std::wstring t = decodeText(res[i].raw, &enc);
            if (res.size() > 1) {
                text += L"===== #" + std::to_wstring(i + 1) + L" (" + enc + L") =====\r\n";
            }
            text += toCrlf(t);
            if (i + 1 < res.size()) text += L"\r\n\r\n";
        }
        const wchar_t* enc0 = L"";
        decodeText(res[0].raw, &enc0);
        setStatus(std::to_wstring(res.size()) + L" 件のQRコードを読み取りました (" +
                  (res.size() == 1 ? std::wstring(enc0) : std::wstring(L"複数")) + L")  - " + source);
    }
    SetWindowTextW(g_edit, text.c_str());
}

void analyzeImage(const cv::Mat& img, const std::wstring& source) {
    if (img.empty()) {
        setStatus(L"画像を読み込めませんでした: " + source);
        return;
    }
    cv::Mat bgr;
    if (img.channels() == 4) cv::cvtColor(img, bgr, cv::COLOR_BGRA2BGR);
    else if (img.channels() == 1) cv::cvtColor(img, bgr, cv::COLOR_GRAY2BGR);
    else bgr = img;

    setStatus(L"解析中...");
    HCURSOR old = SetCursor(LoadCursor(nullptr, IDC_WAIT));
    auto res = decodeRobust(bgr);
    SetCursor(old);
    g_display = annotate(bgr, res);
    showResults(res, source);
    InvalidateRect(g_hwnd, nullptr, FALSE);
}

cv::Mat loadImageW(const std::wstring& path) {
    FILE* f = _wfopen(path.c_str(), L"rb");
    if (!f) return {};
    std::vector<uchar> buf;
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz > 0) {
        buf.resize(sz);
        if (fread(buf.data(), 1, sz, f) != (size_t)sz) buf.clear();
    }
    fclose(f);
    if (buf.empty()) return {};
    return cv::imdecode(buf, cv::IMREAD_COLOR);
}

std::wstring baseName(const std::wstring& p) {
    auto pos = p.find_last_of(L"\\/");
    return pos == std::wstring::npos ? p : p.substr(pos + 1);
}

void openFile(const std::wstring& path) { analyzeImage(loadImageW(path), baseName(path)); }

void onOpen() {
    wchar_t file[MAX_PATH * 4] = L"";
    OPENFILENAMEW ofn{};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = g_hwnd;
    ofn.lpstrFilter =
        L"画像ファイル\0*.png;*.jpg;*.jpeg;*.bmp;*.gif;*.webp;*.tif;*.tiff;*.pbm;*.pgm;*.ppm\0すべてのファイル\0*.*\0";
    ofn.lpstrFile = file;
    ofn.nMaxFile = (DWORD)std::size(file);
    ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST;
    if (GetOpenFileNameW(&ofn)) openFile(file);
}

// クリップボード (CF_DIB / CF_DIBV5 / ファイルのコピー) から画像を取得
void onPaste() {
    if (!OpenClipboard(g_hwnd)) return;
    cv::Mat img;
    std::wstring src = L"クリップボード";
    if (HANDLE h = GetClipboardData(CF_HDROP)) {
        HDROP drop = (HDROP)h;
        wchar_t path[MAX_PATH * 4];
        if (DragQueryFileW(drop, 0, path, (UINT)std::size(path))) {
            CloseClipboard();
            openFile(path);
            return;
        }
    }
    UINT fmt = IsClipboardFormatAvailable(CF_DIBV5) ? CF_DIBV5 : CF_DIB;
    if (HANDLE h = GetClipboardData(fmt)) {
        auto* bi = (BITMAPINFOHEADER*)GlobalLock(h);
        if (bi) {
            SIZE_T total = GlobalSize(h);
            // BMPファイルヘッダを付けて imdecode に渡す
            DWORD palette = 0;
            if (bi->biBitCount <= 8) palette = (bi->biClrUsed ? bi->biClrUsed : (1u << bi->biBitCount)) * 4;
            DWORD masks = (bi->biCompression == BI_BITFIELDS && bi->biSize == sizeof(BITMAPINFOHEADER)) ? 12 : 0;
            BITMAPFILEHEADER fh{};
            fh.bfType = 0x4D42;
            fh.bfSize = (DWORD)(sizeof(fh) + total);
            fh.bfOffBits = (DWORD)(sizeof(fh) + bi->biSize + masks + palette);
            std::vector<uchar> buf(sizeof(fh) + total);
            memcpy(buf.data(), &fh, sizeof(fh));
            memcpy(buf.data() + sizeof(fh), bi, total);
            // BITFIELDS 32bit は OpenCV が苦手なので直接変換
            if (bi->biBitCount == 32 && bi->biCompression != BI_RLE8) {
                int w = bi->biWidth, hgt = std::abs(bi->biHeight);
                const uchar* pix = (const uchar*)bi + bi->biSize + masks;
                if ((SIZE_T)(bi->biSize + masks) + (SIZE_T)w * hgt * 4 <= total) {
                    cv::Mat m(hgt, w, CV_8UC4, (void*)pix);
                    cv::cvtColor(m, img, cv::COLOR_BGRA2BGR);
                    if (bi->biHeight > 0) cv::flip(img, img, 0);
                }
            }
            if (img.empty()) img = cv::imdecode(buf, cv::IMREAD_COLOR);
            GlobalUnlock(h);
        }
    }
    CloseClipboard();
    if (img.empty()) {
        setStatus(L"クリップボードに画像がありません (スクリーンショットや画像をコピーしてから貼り付けてください)");
        return;
    }
    analyzeImage(img, src);
}

// ---------- カメラ ----------
void cameraLoop() {
    cv::VideoCapture cap(0, cv::CAP_DSHOW);
    if (!cap.isOpened()) cap.open(0, cv::CAP_MSMF);
    if (!cap.isOpened()) {
        PostMessageW(g_hwnd, WM_APP_CAMDONE, 0, 0);
        return;
    }
    cap.set(cv::CAP_PROP_FRAME_WIDTH, 1280);
    cap.set(cv::CAP_PROP_FRAME_HEIGHT, 720);
    cv::Mat frame;
    int n = 0;
    while (g_camRunning) {
        if (!cap.read(frame) || frame.empty()) {
            Sleep(30);
            continue;
        }
        std::vector<QrResult> res;
        if (++n % 2 == 0) res = decodeOnce(frame);
        cv::Mat shown = annotate(frame, res);
        EnterCriticalSection(&g_cs);
        g_display = shown;
        if (!res.empty()) g_camResults = res;
        LeaveCriticalSection(&g_cs);
        PostMessageW(g_hwnd, WM_APP_CAMFRAME, res.empty() ? 0 : 1, 0);
        if (!res.empty()) break;  // 読み取れたら停止
    }
    PostMessageW(g_hwnd, WM_APP_CAMDONE, 1, 0);
}

void stopCamera() {
    g_camRunning = false;
    if (g_camThread.joinable()) g_camThread.join();
    SetWindowTextW(g_btnCamera, L"カメラで読み取り");
}

void onCamera() {
    if (g_camRunning || g_camThread.joinable()) {
        stopCamera();
        setStatus(L"カメラを停止しました");
        return;
    }
    g_camRunning = true;
    SetWindowTextW(g_btnCamera, L"カメラ停止");
    setStatus(L"カメラ起動中... QRコードをカメラに映してください");
    g_camThread = std::thread(cameraLoop);
}

// ---------- コピー / 保存 ----------
std::wstring editText() {
    int len = GetWindowTextLengthW(g_edit);
    std::wstring s(len + 1, L'\0');
    GetWindowTextW(g_edit, s.data(), len + 1);
    s.resize(len);
    return s;
}

void onCopy() {
    std::wstring s = editText();
    if (s.empty()) return;
    if (!OpenClipboard(g_hwnd)) return;
    EmptyClipboard();
    HGLOBAL h = GlobalAlloc(GMEM_MOVEABLE, (s.size() + 1) * sizeof(wchar_t));
    if (h) {
        memcpy(GlobalLock(h), s.c_str(), (s.size() + 1) * sizeof(wchar_t));
        GlobalUnlock(h);
        SetClipboardData(CF_UNICODETEXT, h);
    }
    CloseClipboard();
    setStatus(L"テキストをクリップボードにコピーしました");
}

void onSave() {
    std::wstring s = editText();
    if (s.empty()) return;
    wchar_t file[MAX_PATH * 4] = L"qr_result.txt";
    OPENFILENAMEW ofn{};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = g_hwnd;
    ofn.lpstrFilter = L"テキストファイル (UTF-8)\0*.txt\0すべてのファイル\0*.*\0";
    ofn.lpstrFile = file;
    ofn.nMaxFile = (DWORD)std::size(file);
    ofn.lpstrDefExt = L"txt";
    ofn.Flags = OFN_OVERWRITEPROMPT;
    if (!GetSaveFileNameW(&ofn)) return;
    FILE* f = _wfopen(file, L"wb");
    if (!f) { setStatus(L"保存に失敗しました"); return; }
    std::string u = toUtf8(s);
    fwrite(u.data(), 1, u.size(), f);
    fclose(f);
    setStatus(L"保存しました: " + baseName(file));
}

// ---------- レイアウト / 描画 ----------
constexpr int MARGIN = 10, BTN_H = 32, STATUS_H = 22;

RECT previewRect() {
    RECT rc;
    GetClientRect(g_hwnd, &rc);
    int w = rc.right, h = rc.bottom;
    int top = MARGIN + BTN_H + MARGIN;
    int bottom = h - MARGIN - STATUS_H - MARGIN;
    int half = (w - MARGIN * 3) / 2;
    return {MARGIN, top, MARGIN + half, bottom};
}

void layout() {
    RECT rc;
    GetClientRect(g_hwnd, &rc);
    int w = rc.right, h = rc.bottom;
    int x = MARGIN;
    auto place = [&](HWND b, int bw) {
        MoveWindow(b, x, MARGIN, bw, BTN_H, TRUE);
        x += bw + 8;
    };
    place(g_btnOpen, 130);
    place(g_btnPaste, 150);
    place(g_btnCamera, 140);
    place(g_btnCopy, 110);
    place(g_btnSave, 110);
    RECT p = previewRect();
    MoveWindow(g_edit, p.right + MARGIN, p.top, w - p.right - MARGIN * 2, p.bottom - p.top, TRUE);
    MoveWindow(g_status, MARGIN, h - MARGIN - STATUS_H, w - MARGIN * 2, STATUS_H, TRUE);
    InvalidateRect(g_hwnd, nullptr, FALSE);
}

void paint(HDC hdc) {
    RECT rc;
    GetClientRect(g_hwnd, &rc);
    RECT p = previewRect();

    // 背景 (プレビュー以外)
    HBRUSH bg = GetSysColorBrush(COLOR_BTNFACE);
    RECT r1 = {0, 0, rc.right, p.top}, r2 = {0, p.bottom, rc.right, rc.bottom}, r3 = {0, p.top, p.left, p.bottom};
    FillRect(hdc, &r1, bg);
    FillRect(hdc, &r2, bg);
    FillRect(hdc, &r3, bg);
    RECT r4 = {p.right, p.top, p.right + MARGIN, p.bottom};
    FillRect(hdc, &r4, bg);

    HBRUSH dark = CreateSolidBrush(RGB(45, 45, 48));
    FillRect(hdc, &p, dark);
    DeleteObject(dark);

    cv::Mat img;
    EnterCriticalSection(&g_cs);
    if (!g_display.empty()) img = g_display.clone();
    LeaveCriticalSection(&g_cs);

    int pw = p.right - p.left, ph = p.bottom - p.top;
    if (img.empty()) {
        SetBkMode(hdc, TRANSPARENT);
        SetTextColor(hdc, RGB(200, 200, 200));
        HFONT old = (HFONT)SelectObject(hdc, g_font);
        RECT t = p;
        DrawTextW(hdc,
                  L"ここに画像をドラッグ&ドロップ\n\nまたは「画像を開く」\n「貼り付け (Ctrl+V)」\n「カメラで読み取り」",
                  -1, &t, DT_CENTER | DT_VCENTER | DT_WORDBREAK | DT_NOPREFIX);
        // DT_VCENTER は単一行のみなので手動で中央寄せ
        SelectObject(hdc, old);
        return;
    }
    double s = std::min((double)pw / img.cols, (double)ph / img.rows);
    int dw = std::max(1, (int)(img.cols * s)), dh = std::max(1, (int)(img.rows * s));
    cv::Mat scaled;
    cv::resize(img, scaled, cv::Size(dw, dh), 0, 0, s < 1 ? cv::INTER_AREA : cv::INTER_NEAREST);
    cv::Mat bgra;
    cv::cvtColor(scaled, bgra, cv::COLOR_BGR2BGRA);
    BITMAPINFO bmi{};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = bgra.cols;
    bmi.bmiHeader.biHeight = -bgra.rows;
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;
    int ox = p.left + (pw - dw) / 2, oy = p.top + (ph - dh) / 2;
    SetDIBitsToDevice(hdc, ox, oy, dw, dh, 0, 0, 0, dh, bgra.data, &bmi, DIB_RGB_COLORS);
}

HWND makeButton(const wchar_t* text, int id) {
    HWND b = CreateWindowW(L"BUTTON", text, WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON, 0, 0, 10, 10, g_hwnd,
                           (HMENU)(INT_PTR)id, GetModuleHandleW(nullptr), nullptr);
    SendMessageW(b, WM_SETFONT, (WPARAM)g_font, TRUE);
    return b;
}

LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_CREATE: {
        g_hwnd = hwnd;
        g_font = CreateFontW(-15, 0, 0, 0, FW_NORMAL, 0, 0, 0, SHIFTJIS_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0,
                             L"Yu Gothic UI");
        g_monoFont = CreateFontW(-16, 0, 0, 0, FW_NORMAL, 0, 0, 0, SHIFTJIS_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0,
                                 L"BIZ UDGothic");
        g_btnOpen = makeButton(L"画像を開く...", IDC_BTN_OPEN);
        g_btnPaste = makeButton(L"貼り付け (Ctrl+V)", IDC_BTN_PASTE);
        g_btnCamera = makeButton(L"カメラで読み取り", IDC_BTN_CAMERA);
        g_btnCopy = makeButton(L"テキストをコピー", IDC_BTN_COPY);
        g_btnSave = makeButton(L"保存...", IDC_BTN_SAVE);
        g_edit = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", L"",
                                 WS_CHILD | WS_VISIBLE | WS_VSCROLL | ES_MULTILINE | ES_AUTOVSCROLL | ES_WANTRETURN |
                                     ES_NOHIDESEL,
                                 0, 0, 10, 10, hwnd, (HMENU)IDC_EDIT, GetModuleHandleW(nullptr), nullptr);
        SendMessageW(g_edit, WM_SETFONT, (WPARAM)g_monoFont, TRUE);
        SendMessageW(g_edit, EM_SETLIMITTEXT, 0, 0);
        g_status = CreateWindowW(L"STATIC", L"画像を読み込むとQRコードの内容がここに表示されます",
                                 WS_CHILD | WS_VISIBLE | SS_LEFTNOWORDWRAP | SS_NOPREFIX, 0, 0, 10, 10, hwnd,
                                 (HMENU)IDC_STATUS, GetModuleHandleW(nullptr), nullptr);
        SendMessageW(g_status, WM_SETFONT, (WPARAM)g_font, TRUE);
        DragAcceptFiles(hwnd, TRUE);
        layout();
        return 0;
    }
    case WM_SIZE:
        layout();
        return 0;
    case WM_GETMINMAXINFO: {
        auto* mm = (MINMAXINFO*)lp;
        mm->ptMinTrackSize = {760, 420};
        return 0;
    }
    case WM_ERASEBKGND:
        return 1;
    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC hdc = BeginPaint(hwnd, &ps);
        paint(hdc);
        EndPaint(hwnd, &ps);
        return 0;
    }
    case WM_COMMAND:
        switch (LOWORD(wp)) {
        case IDC_BTN_OPEN: onOpen(); break;
        case IDC_BTN_PASTE: onPaste(); break;
        case IDC_BTN_CAMERA: onCamera(); break;
        case IDC_BTN_COPY: onCopy(); break;
        case IDC_BTN_SAVE: onSave(); break;
        }
        return 0;
    case WM_DROPFILES: {
        HDROP drop = (HDROP)wp;
        wchar_t path[MAX_PATH * 4];
        if (DragQueryFileW(drop, 0, path, (UINT)std::size(path))) {
            if (g_camRunning || g_camThread.joinable()) stopCamera();
            openFile(path);
        }
        DragFinish(drop);
        return 0;
    }
    case WM_APP_CAMFRAME: {
        RECT p = previewRect();
        InvalidateRect(hwnd, &p, FALSE);
        if (wp == 1) {
            std::vector<QrResult> res;
            EnterCriticalSection(&g_cs);
            res = g_camResults;
            LeaveCriticalSection(&g_cs);
            showResults(res, L"カメラ");
        }
        return 0;
    }
    case WM_APP_CAMDONE:
        if (g_camThread.joinable()) g_camThread.join();
        g_camRunning = false;
        SetWindowTextW(g_btnCamera, L"カメラで読み取り");
        if (wp == 0) setStatus(L"カメラを開けませんでした");
        return 0;
    case WM_DESTROY:
        stopCamera();
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

// ---------- CLI モード: QRcodeAnalyzer.exe --cli <画像> ----------
int runCli(int argc, wchar_t** argv) {
    AttachConsole(ATTACH_PARENT_PROCESS);
    HANDLE out = GetStdHandle(STD_OUTPUT_HANDLE);
    auto write = [&](const std::wstring& w) {
        std::string u = toUtf8(w);
        DWORD n;
        WriteFile(out, u.data(), (DWORD)u.size(), &n, nullptr);
    };
    int rc = 1;
    for (int i = 2; i < argc; ++i) {
        cv::Mat img = loadImageW(argv[i]);
        if (img.empty()) { write(std::wstring(L"[ERROR] cannot read: ") + argv[i] + L"\n"); continue; }
        auto res = decodeRobust(img);
        for (auto& r : res) {
            const wchar_t* enc;
            write(decodeText(r.raw, &enc) + L"\n");
            rc = 0;
        }
        if (res.empty()) write(std::wstring(L"[NOT FOUND] ") + argv[i] + L"\n");
    }
    return rc;
}

}  // namespace

int WINAPI wWinMain(HINSTANCE hInst, HINSTANCE, PWSTR, int nCmdShow) {
    int argc = 0;
    wchar_t** argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (argc >= 3 && std::wstring(argv[1]) == L"--cli") return runCli(argc, argv);

    InitializeCriticalSection(&g_cs);
    SetProcessDPIAware();
    INITCOMMONCONTROLSEX icc{sizeof(icc), ICC_STANDARD_CLASSES};
    InitCommonControlsEx(&icc);

    WNDCLASSEXW wc{sizeof(wc)};
    wc.lpfnWndProc = WndProc;
    wc.hInstance = hInst;
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    wc.hIcon = LoadIconW(hInst, L"IDI_APP");
    if (!wc.hIcon) wc.hIcon = LoadIcon(nullptr, IDI_APPLICATION);
    wc.hbrBackground = GetSysColorBrush(COLOR_BTNFACE);
    wc.lpszClassName = L"QRcodeAnalyzerWnd";
    RegisterClassExW(&wc);

    HWND hwnd = CreateWindowExW(0, wc.lpszClassName, L"QRコード解析 - QRcodeAnalyzer", WS_OVERLAPPEDWINDOW,
                                CW_USEDEFAULT, CW_USEDEFAULT, 1100, 650, nullptr, nullptr, hInst, nullptr);
    ShowWindow(hwnd, nCmdShow);
    UpdateWindow(hwnd);

    // 起動引数に画像があれば読み込む (exeに画像をドロップした場合)
    if (argc >= 2) openFile(argv[1]);
    LocalFree(argv);

    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0)) {
        // Ctrl+V: エディット以外にフォーカスがある時は画像貼り付け
        if (msg.message == WM_KEYDOWN && msg.wParam == 'V' && (GetKeyState(VK_CONTROL) & 0x8000) &&
            msg.hwnd != g_edit) {
            onPaste();
            continue;
        }
        // エディット内でも、テキストが無く画像がある場合は画像貼り付け
        if (msg.message == WM_KEYDOWN && msg.wParam == 'V' && (GetKeyState(VK_CONTROL) & 0x8000) &&
            msg.hwnd == g_edit && !IsClipboardFormatAvailable(CF_UNICODETEXT) &&
            (IsClipboardFormatAvailable(CF_DIB) || IsClipboardFormatAvailable(CF_HDROP))) {
            onPaste();
            continue;
        }
        if (msg.message == WM_KEYDOWN && msg.wParam == 'A' && (GetKeyState(VK_CONTROL) & 0x8000) &&
            msg.hwnd == g_edit) {
            SendMessageW(g_edit, EM_SETSEL, 0, -1);
            continue;
        }
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    DeleteCriticalSection(&g_cs);
    return (int)msg.wParam;
}
