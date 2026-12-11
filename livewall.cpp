// LiveWall - battery-first live video wallpaper for the desktop and the lock screen.
// One exe, three roles:
//   livewall.exe                         tray app + desktop wallpaper (runs as the user)
//   livewall.exe --service               SYSTEM service: on lock, launches the overlay on the lock screen
//   livewall.exe --lockscreen <video> <pauseOnBattery> <profileDir> [--preview]
//   livewall.exe --install | --uninstall (admin)
#ifndef UNICODE
#define UNICODE
#endif
#ifndef _UNICODE
#define _UNICODE
#endif
#define _WIN32_WINNT 0x0A00
#include <windows.h>
#include <shellapi.h>
#include <commdlg.h>
#include <dwmapi.h>
#include <wtsapi32.h>
#include <userenv.h>
#include <sddl.h>
#include <mfapi.h>
#include <mfidl.h>
#include <evr.h>
#include <mfplay.h>
#include <mfreadwrite.h>
#include <gdiplus.h>
#include <d3d11.h>
#include <dxgi1_6.h>
#include <dcomp.h>
#include <d3d10.h>
#include <winhttp.h>
#include <string>
#include <memory>
#include <functional>
#include <vector>
#include <map>
#include <cstdint>
#include <cwchar>
#include <algorithm>
#include <cmath>
#include <ctime>
#include <tlhelp32.h>

static const wchar_t* APP_KEY = L"Software\\LiveWall";
static const wchar_t* SVC_NAME = L"LiveWallLock";
static const wchar_t* CSP_KEY = L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\PersonalizationCSP";
static const wchar_t* PERS_POL = L"SOFTWARE\\Policies\\Microsoft\\Windows\\Personalization";
static const wchar_t* NO_PICTURE = L"none";   // lock picture path while see-through (see SeeThrough)
static const GUID GUID_POWER_SAVING_STATUS_ = {0xE00958C0, 0xC213, 0x4ACE, {0xAC, 0x77, 0xFE, 0xCC, 0xED, 0x2E, 0xEE, 0xA5}};

// ---------- small helpers ----------
static std::wstring ExePath() {
    wchar_t b[MAX_PATH]; GetModuleFileNameW(nullptr, b, MAX_PATH); return b;
}
static void Log(const wchar_t* fmt, ...) {
    wchar_t dir[MAX_PATH];
    if (!ExpandEnvironmentStringsW(L"%ProgramData%\\LiveWall", dir, MAX_PATH)) return;
    // the user app logs to LOCALAPPDATA, SYSTEM parts to ProgramData
    if (GetEnvironmentVariableW(L"LOCALAPPDATA", nullptr, 0)) ExpandEnvironmentStringsW(L"%LOCALAPPDATA%\\LiveWall", dir, MAX_PATH);
    CreateDirectoryW(dir, nullptr);
    std::wstring p = std::wstring(dir) + L"\\log.txt";
    FILE* f = _wfopen(p.c_str(), L"a, ccs=UTF-8"); if (!f) return;
    SYSTEMTIME t; GetLocalTime(&t);
    fwprintf(f, L"%04d-%02d-%02d %02d:%02d:%02d.%03d [%lu] ", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond, t.wMilliseconds, GetCurrentProcessId());
    va_list a; va_start(a, fmt); vfwprintf(f, fmt, a); va_end(a);
    fputwc(L'\n', f); fclose(f);
}
static std::wstring RegStr(HKEY root, const std::wstring& sub, const wchar_t* name, const std::wstring& def = L"") {
    wchar_t b[1024]; DWORD sz = sizeof b;
    if (RegGetValueW(root, sub.c_str(), name, RRF_RT_REG_SZ, nullptr, b, &sz) == ERROR_SUCCESS) return b;
    return def;
}
static DWORD RegDw(HKEY root, const std::wstring& sub, const wchar_t* name, DWORD def) {
    DWORD v, sz = sizeof v;
    if (RegGetValueW(root, sub.c_str(), name, RRF_RT_REG_DWORD, nullptr, &v, &sz) == ERROR_SUCCESS) return v;
    return def;
}
static void SetStr(const wchar_t* name, const std::wstring& v) {
    RegSetKeyValueW(HKEY_CURRENT_USER, APP_KEY, name, REG_SZ, v.c_str(), DWORD((v.size() + 1) * 2));
}
// Windows' own lock picture switched off (NoLockScreen, set with the see-through lock): its sign-in window sits ready
// with the password box under our lock screen, so a key press hands over at once (nothing of Windows' slides by).
static bool Curtainless() { return RegDw(HKEY_LOCAL_MACHINE, PERS_POL, L"NoLockScreen", 0) == 1; }
static void SetDw(const wchar_t* name, DWORD v) {
    RegSetKeyValueW(HKEY_CURRENT_USER, APP_KEY, name, REG_DWORD, &v, 4);
}
static RECT PrimaryRect() {
    MONITORINFO mi{sizeof mi};
    GetMonitorInfoW(MonitorFromPoint({0, 0}, MONITOR_DEFAULTTOPRIMARY), &mi);
    return mi.rcMonitor;
}
// Only the user's own "Pause on battery" choice counts: Windows Battery Saver is ignored (user's call).
static bool OnBatteryOrSaver(bool pauseOnBattery) {
    SYSTEM_POWER_STATUS s;
    return pauseOnBattery && GetSystemPowerStatus(&s) && s.ACLineStatus == 0;
}

// ---------- first frame -> JPEG: Windows shows this still instantly (boot, lock, desktop) and
// the live video starts on exactly this frame, so the hand-over is invisible ----------
static bool SaveJpeg(Gdiplus::Bitmap& b, const std::wstring& path) {
    UINT n = 0, sz = 0; Gdiplus::GetImageEncodersSize(&n, &sz);
    std::vector<BYTE> buf(sz); auto* ici = (Gdiplus::ImageCodecInfo*)buf.data();
    Gdiplus::GetImageEncoders(n, sz, ici);
    for (UINT i = 0; i < n; i++)
        if (!wcscmp(ici[i].MimeType, L"image/jpeg")) {
            ULONG q = 92;
            Gdiplus::EncoderParameters ep; ep.Count = 1;
            ep.Parameter[0] = {Gdiplus::EncoderQuality, 1, Gdiplus::EncoderParameterValueTypeLong, &q};
            return b.Save(path.c_str(), &ici[i].Clsid, &ep) == Gdiplus::Ok;
        }
    return false;
}
// One decoded frame (xRGB, top-down) at a fraction of the video's length.
// Pictures work wherever a video does (desktop, lock screen): the formats Windows' GDI+ reads.
static bool IsImageFile(const std::wstring& p) {
    size_t dot = p.find_last_of(L'.'); if (dot == std::wstring::npos) return false;
    std::wstring e = p.substr(dot); for (auto& c : e) c = towlower(c);
    for (auto x : {L".jpg", L".jpeg", L".png", L".bmp", L".gif", L".tif", L".tiff"}) if (e == x) return true;
    return false;
}
// A picture as 32-bit pixels, scaled down to at most 3840 x 2160 (a huge photo would only cost memory).
static bool ReadPicture(const std::wstring& file, std::vector<uint32_t>& px, UINT& w, UINT& h) {
    Gdiplus::Bitmap src(file.c_str());
    if (src.GetLastStatus() != Gdiplus::Ok || !src.GetWidth() || !src.GetHeight()) { Log(L"picture: cannot read %ls", file.c_str()); return false; }
    double sc = std::min(1.0, std::min(3840.0 / src.GetWidth(), 2160.0 / src.GetHeight()));
    w = std::max(1u, UINT(src.GetWidth() * sc + 0.5)); h = std::max(1u, UINT(src.GetHeight() * sc + 0.5));
    px.assign(size_t(w) * h, 0);
    Gdiplus::Bitmap dst(w, h, w * 4, PixelFormat32bppRGB, (BYTE*)px.data());
    { Gdiplus::Graphics g(&dst); g.SetInterpolationMode(Gdiplus::InterpolationModeHighQualityBicubic); g.SetPixelOffsetMode(Gdiplus::PixelOffsetModeHalf); g.DrawImage(&src, 0, 0, w, h); }
    return true;
}
static bool ReadFrame(const std::wstring& video, double frac, std::vector<uint32_t>& px, UINT& w, UINT& h) {
    if (IsImageFile(video)) return ReadPicture(video, px, w, h);
    IMFAttributes* at = nullptr; MFCreateAttributes(&at, 1);
    at->SetUINT32(MF_SOURCE_READER_ENABLE_VIDEO_PROCESSING, TRUE);
    IMFSourceReader* r = nullptr;
    HRESULT hr = MFCreateSourceReaderFromURL(video.c_str(), at, &r);
    at->Release();
    if (FAILED(hr)) { Log(L"frame: open 0x%08lx", hr); return false; }
    IMFMediaType* t = nullptr; MFCreateMediaType(&t);
    t->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video); t->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_RGB32);
    hr = r->SetCurrentMediaType(MF_SOURCE_READER_FIRST_VIDEO_STREAM, nullptr, t);
    t->Release();
    if (SUCCEEDED(hr) && frac > 0) {
        PROPVARIANT d; PropVariantInit(&d);
        if (SUCCEEDED(r->GetPresentationAttribute(MF_SOURCE_READER_MEDIASOURCE, MF_PD_DURATION, &d))) {
            PROPVARIANT p; PropVariantInit(&p); p.vt = VT_I8; p.hVal.QuadPart = LONGLONG(double(d.uhVal.QuadPart) * frac);
            r->SetCurrentPosition(GUID_NULL, p);
        }
        PropVariantClear(&d);
    }
    IMFSample* s = nullptr; DWORD flags = 0;
    for (int i = 0; SUCCEEDED(hr) && !s && i < 50 && !(flags & MF_SOURCE_READERF_ENDOFSTREAM); i++)
        hr = r->ReadSample(MF_SOURCE_READER_FIRST_VIDEO_STREAM, 0, nullptr, &flags, nullptr, &s);
    bool ok = false;
    if (s) {
        IMFMediaType* cur = nullptr; r->GetCurrentMediaType(MF_SOURCE_READER_FIRST_VIDEO_STREAM, &cur);
        UINT64 fs = 0; cur->GetUINT64(MF_MT_FRAME_SIZE, &fs);
        w = UINT32(fs >> 32); h = UINT32(fs);
        UINT32 st = w * 4; cur->GetUINT32(MF_MT_DEFAULT_STRIDE, &st);
        INT32 stride = INT32(st);
        MFVideoArea area; UINT32 asz;   // decoders pad 1080 to 1088; keep only the real picture
        if (SUCCEEDED(cur->GetBlob(MF_MT_MINIMUM_DISPLAY_APERTURE, (UINT8*)&area, sizeof area, &asz)) && area.Area.cy > 0) h = area.Area.cy;
        cur->Release();
        IMFMediaBuffer* b = nullptr; s->ConvertToContiguousBuffer(&b);
        BYTE* p = nullptr; DWORD len = 0; b->Lock(&p, nullptr, &len);
        BYTE* scan0 = stride < 0 ? p + size_t(-stride) * (h - 1) : p;
        px.resize(size_t(w) * h);
        for (UINT y = 0; y < h; y++) memcpy(&px[size_t(y) * w], scan0 + ptrdiff_t(y) * stride, w * 4);
        ok = true;
        b->Unlock(); b->Release(); s->Release();
    }
    r->Release();
    return ok;
}
static bool SaveFirstFrame(const std::wstring& video, const std::wstring& out) {
    std::vector<uint32_t> px; UINT w = 0, h = 0;
    bool ok = ReadFrame(video, 0, px, w, h);
    if (ok) { Gdiplus::Bitmap bmp(w, h, w * 4, PixelFormat32bppRGB, (BYTE*)px.data()); ok = SaveJpeg(bmp, out); }
    if (!ok) Log(L"frame: failed for %ls", video.c_str());
    return ok;
}
static bool SavePng(Gdiplus::Bitmap& b, const std::wstring& path) {
    UINT n = 0, sz = 0; Gdiplus::GetImageEncodersSize(&n, &sz);
    std::vector<BYTE> buf(sz); auto* ici = (Gdiplus::ImageCodecInfo*)buf.data();
    Gdiplus::GetImageEncoders(n, sz, ici);
    for (UINT i = 0; i < n; i++) if (!wcscmp(ici[i].MimeType, L"image/png")) return b.Save(path.c_str(), &ici[i].Clsid, nullptr) == Gdiplus::Ok;
    return false;
}

static void BoxBlur(std::vector<uint8_t>& a, int w, int h, int r);
static const wchar_t* DEPTH_VER = L"|5";   // bump when the mask method changes: existing masks are rebuilt

// ---------- depth effect: where the buildings are, so the clock can sit behind them ----------
// Works on a downscaled frame: the sky is grown from the top edge through smooth, similar-coloured pixels;
// everything else counts as foreground. Only for a still camera (compared with a frame from mid-video).
// Output: a grey PNG the size of the video (255 = foreground), with a soft edge.
static bool MakeDepthMask(const std::wstring& video, const std::wstring& out, const std::wstring& viz = L"") {
    std::vector<uint32_t> a, b; UINT w = 0, h = 0, w2 = 0, h2 = 0;
    if (!ReadFrame(video, 0, a, w, h)) return false;
    const int SW = 480, SH = int(h * 480.0 / w + 0.5);
    auto shrink = [&](const std::vector<uint32_t>& src, std::vector<float>& R, std::vector<float>& G, std::vector<float>& B) {
        R.assign(SW * SH, 0); G.assign(SW * SH, 0); B.assign(SW * SH, 0); std::vector<int> n(SW * SH, 0);
        for (UINT y = 0; y < h; y++) for (UINT x = 0; x < w; x++) {
            int i = int(y * SH / h) * SW + int(x * SW / w); uint32_t c = src[size_t(y) * w + x];
            R[i] += c >> 16 & 255; G[i] += c >> 8 & 255; B[i] += c & 255; n[i]++;
        }
        for (int i = 0; i < SW * SH; i++) if (n[i]) { R[i] /= n[i]; G[i] /= n[i]; B[i] /= n[i]; }
    };
    std::vector<float> R, G, B; shrink(a, R, G, B);
    auto lum = [&](int i) { return 0.299f * R[i] + 0.587f * G[i] + 0.114f * B[i]; };
    if (ReadFrame(video, 0.5, b, w2, h2) && w2 == w && h2 == h) {   // still camera? most pixels must match
        std::vector<float> R2, G2, B2; shrink(b, R2, G2, B2);
        int moved = 0;
        for (int i = 0; i < SW * SH; i++) if (fabsf(lum(i) - (0.299f * R2[i] + 0.587f * G2[i] + 0.114f * B2[i])) > 25) moved++;
        if (moved > SW * SH * 3 / 10) { Log(L"depth: camera moves (%d%% changed), no mask", moved * 100 / (SW * SH)); DeleteFileW(out.c_str()); return false; }
    }
    std::vector<float> L(SW * SH), Gm(SW * SH, 0);
    for (int i = 0; i < SW * SH; i++) L[i] = lum(i);
    for (int y = 1; y < SH - 1; y++) for (int x = 1; x < SW - 1; x++) {   // Sobel edge strength
        auto P = [&](int dx, int dy) { return L[(y + dy) * SW + x + dx]; };
        float gx = P(1, -1) + 2 * P(1, 0) + P(1, 1) - P(-1, -1) - 2 * P(-1, 0) - P(-1, 1);
        float gy = P(-1, 1) + 2 * P(0, 1) + P(1, 1) - P(-1, -1) - 2 * P(0, -1) - P(1, -1);
        Gm[y * SW + x] = sqrtf(gx * gx + gy * gy) / 8;
    }
    std::vector<uint8_t> sky(SW * SH, 0); std::vector<int> q;
    for (int x = 0; x < SW; x++) for (int y = 0; y < 2; y++) { int i = y * SW + x; if (Gm[i] < 6 && L[i] < 250) { sky[i] = 1; q.push_back(i); } }   // smooth = sky, day or night
    for (size_t k = 0; k < q.size(); k++) {   // grow through smooth, similar neighbours
        int i = q[k], x = i % SW, y = i / SW;
        const int nb[4][2] = {{1, 0}, {-1, 0}, {0, 1}, {0, -1}};
        for (auto& d : nb) {
            int nx = x + d[0], ny = y + d[1]; if (nx < 0 || ny < 0 || nx >= SW || ny >= SH) continue;
            int j = ny * SW + nx; if (sky[j]) continue;
            float dc = fabsf(R[i] - R[j]) + fabsf(G[i] - G[j]) + fabsf(B[i] - B[j]);
            if (Gm[j] < 10 && dc < 14 && L[j] < 250) { sky[j] = 1; q.push_back(j); }   // fog/haze/bright sky count as sky
        }
    }
    {   // Drop SMALL foreground pieces (lights, haze patches, rain streaks inside the sky): they would punch random
        // transparent spots into the clock. Buildings, hills or a subject are big connected shapes and stay.
        std::vector<int> comp(SW * SH, -1), st, members; const int minArea = std::max(150, SW * SH / 400);
        for (int s0 = 0; s0 < SW * SH; s0++) {
            if (sky[s0] || comp[s0] >= 0) continue;
            members.clear(); st.push_back(s0); comp[s0] = s0;
            while (!st.empty()) {
                int i = st.back(); st.pop_back(); members.push_back(i); int x = i % SW, y = i / SW;
                const int nb[4][2] = {{1, 0}, {-1, 0}, {0, 1}, {0, -1}};
                for (auto& d : nb) {
                    int nx = x + d[0], ny = y + d[1]; if (nx < 0 || ny < 0 || nx >= SW || ny >= SH) continue;
                    int j = ny * SW + nx; if (!sky[j] && comp[j] < 0) { comp[j] = s0; st.push_back(j); }
                }
            }
            if (int(members.size()) < minArea) for (int i : members) sky[i] = 1;
        }
    }
    {   // Skyline: a building fills everything below its top. Each column is sky down to its first foreground pixel and
        // solid below it, so dark windows and unlit walls (dark and smooth, like a night sky) leave no holes in the
        // clock. A median over 7 columns removes poles, antennas and notches that would slice through the digits.
        const int MR = 3; std::vector<int> top(SW, SH), med(SW);
        for (int x = 0; x < SW; x++) for (int y = 0; y < SH; y++) if (!sky[y * SW + x]) { top[x] = y; break; }
        for (int x = 0; x < SW; x++) {
            int v[2 * MR + 1], n = 0;
            for (int d = -MR; d <= MR; d++) v[n++] = top[std::clamp(x + d, 0, SW - 1)];
            std::nth_element(v, v + MR, v + n); med[x] = v[MR];
        }
        for (int x = 0; x < SW; x++) for (int y = 0; y < SH; y++) sky[y * SW + x] = y < med[x];
    }
    // Safety: no clear sky along the top, or foreground covering most of where the clock goes -> no depth effect
    // (better a normal clock than one that disappears behind a wrongly-masked wall).
    int topSky = 0, band = 0, bandFg = 0;
    for (int x = 0; x < SW; x++) topSky += sky[x];
    for (int y = SH * 10 / 100; y < SH * 43 / 100; y++) for (int x = SW / 4; x < SW * 3 / 4; x++) { band++; bandFg += !sky[y * SW + x]; }
    if (topSky < SW / 4 || bandFg > band * 6 / 10) {
        Log(L"depth: skipped (sky along the top %d%%, clock area covered %d%%)", topSky * 100 / SW, bandFg * 100 / std::max(1, band));
        DeleteFileW(out.c_str()); return false;
    }
    // Full size: the coarse answer is bilinear up-sampled, then a guided filter (He et al.) with the full-size frame
    // as the guide snaps its edge onto the real building outlines: crisp and in the right place, not a blurred staircase.
    const size_t N = size_t(w) * h;
    std::vector<float> P(N), I(N);
    for (UINT y = 0; y < h; y++) for (UINT x = 0; x < w; x++) {
        float fx = std::min(float(SW - 1), std::max(0.f, (x + 0.5f) * SW / w - 0.5f)), fy = std::min(float(SH - 1), std::max(0.f, (y + 0.5f) * SH / h - 0.5f));
        int x0 = int(fx), y0 = int(fy), x1 = std::min(x0 + 1, SW - 1), y1 = std::min(y0 + 1, SH - 1); float tx = fx - x0, ty = fy - y0;
        auto F = [&](int xx, int yy) { return sky[yy * SW + xx] ? 0.f : 1.f; };
        size_t i = size_t(y) * w + x; uint32_t c = a[i];
        P[i] = (F(x0, y0) * (1 - tx) + F(x1, y0) * tx) * (1 - ty) + (F(x0, y1) * (1 - tx) + F(x1, y1) * tx) * ty;
        I[i] = (0.299f * (c >> 16 & 255) + 0.587f * (c >> 8 & 255) + 0.114f * (c & 255)) / 255.f;
    }
    auto boxMean = [&](const std::vector<float>& src, std::vector<float>& dst, int r) {   // mean over a (2r+1)^2 window
        std::vector<float> t(N); dst.resize(N);
        for (UINT y = 0; y < h; y++) {
            const float* s = &src[size_t(y) * w]; float* d = &t[size_t(y) * w]; double sum = 0; int n = 0;
            for (int x = 0; x <= r && x < int(w); x++) { sum += s[x]; n++; }
            for (int x = 0; x < int(w); x++) {
                d[x] = float(sum / n);
                if (x + r + 1 < int(w)) { sum += s[x + r + 1]; n++; }
                if (x - r >= 0) { sum -= s[x - r]; n--; }
            }
        }
        for (UINT x = 0; x < w; x++) {
            double sum = 0; int n = 0;
            for (int y = 0; y <= r && y < int(h); y++) { sum += t[size_t(y) * w + x]; n++; }
            for (int y = 0; y < int(h); y++) {
                dst[size_t(y) * w + x] = float(sum / n);
                if (y + r + 1 < int(h)) { sum += t[size_t(y + r + 1) * w + x]; n++; }
                if (y - r >= 0) { sum -= t[size_t(y - r) * w + x]; n--; }
            }
        }
    };
    const int GR = 8; const float EPS = 1e-4f;
    std::vector<float> mI, mP, mII, mIP, tmp(N);
    boxMean(I, mI, GR); boxMean(P, mP, GR);
    for (size_t i = 0; i < N; i++) tmp[i] = I[i] * I[i];
    boxMean(tmp, mII, GR);
    for (size_t i = 0; i < N; i++) tmp[i] = I[i] * P[i];
    boxMean(tmp, mIP, GR);
    for (size_t i = 0; i < N; i++) {   // reuse: mII <- A, mIP <- B
        float A = (mIP[i] - mI[i] * mP[i]) / (mII[i] - mI[i] * mI[i] + EPS);
        mII[i] = A; mIP[i] = mP[i] - A * mI[i];
    }
    boxMean(mII, mI, GR); boxMean(mIP, mP, GR);
    std::vector<uint8_t> fg(N);
    for (size_t i = 0; i < N; i++) {
        float q = std::clamp((mI[i] * I[i] + mP[i] - 0.35f) / 0.3f, 0.f, 1.f);   // solid or clear, only a thin
        q = q * q * (3 - 2 * q);                                                // anti-aliased edge: no faint spots
        fg[i] = uint8_t(q * 255 + 0.5f);
    }
    std::vector<uint32_t> o(size_t(w) * h);
    for (size_t i = 0; i < o.size(); i++) o[i] = 0xFF000000u | fg[i] * 0x010101u;
    Gdiplus::Bitmap mb(w, h, w * 4, PixelFormat32bppRGB, (BYTE*)o.data());
    bool ok = SavePng(mb, out);
    if (!viz.empty()) {   // diagnostics: the frame with the foreground tinted red
        for (size_t i = 0; i < o.size(); i++) {
            uint32_t c = a[i]; int f = fg[i];
            int r = (c >> 16 & 255) + (255 - (c >> 16 & 255)) * f / 2 / 255, g = (c >> 8 & 255) * (255 - f / 2) / 255, bl = (c & 255) * (255 - f / 2) / 255;
            o[i] = 0xFF000000u | r << 16 | g << 8 | bl;
        }
        Gdiplus::Bitmap vb(w, h, w * 4, PixelFormat32bppRGB, (BYTE*)o.data()); SavePng(vb, viz);
    }
    Log(L"depth: mask %ls", ok ? out.c_str() : L"save failed");
    return ok;
}
// Fill-crop draw (same crop the video uses), for the still shown before the decoder is ready.
static void DrawFill(HDC dc, Gdiplus::Bitmap* b, const RECT& rc) {
    double W = rc.right - rc.left, H = rc.bottom - rc.top, w = b->GetWidth(), h = b->GetHeight();
    if (W < 1 || H < 1 || w < 1 || h < 1) return;
    double sc = std::max(W / w, H / h), sw = W / sc, sh = H / sc;
    Gdiplus::Graphics g(dc);
    g.SetInterpolationMode(Gdiplus::InterpolationModeHighQualityBilinear);
    g.DrawImage(b, Gdiplus::RectF(rc.left, rc.top, W, H), (w - sw) / 2, (h - sh) / 2, sw, sh, Gdiplus::UnitPixel);
}

// ---------- video player: Media Foundation MFPlay (hardware decode via DXVA, renders straight into a window) ----------
typedef HRESULT (WINAPI* PFN_MFPCreate)(LPCWSTR, BOOL, MFP_CREATION_OPTIONS, IMFPMediaPlayerCallback*, HWND, IMFPMediaPlayer**);

static const IID kIID_Callback = {0x766c8ffb, 0x5fdb, 0x4fea, {0xa2, 0x8d, 0xb9, 0x12, 0x99, 0x6f, 0x51, 0xbd}};
struct Player : IMFPMediaPlayerCallback {
    IMFPMediaPlayer* mp = nullptr;
    HWND hwnd = nullptr;
    bool ready = false, wantPlay = false;
    Gdiplus::Bitmap* poster = nullptr;   // still frame shown until the decoder delivers
    std::wstring path;
    LONGLONG resumeAt = 0;               // position to continue from after an unload
    DWORD pausedAt = 0;

    // Free the whole decode pipeline (~150-230 MB of video buffers). The window keeps showing the
    // last frame, and Reload() continues from the same position.
    void Unload() {
        if (!mp) return;
        PROPVARIANT v; PropVariantInit(&v);
        if (SUCCEEDED(mp->GetPosition(GUID_NULL, &v)) && v.vt == VT_I8) resumeAt = v.hVal.QuadPart;
        PropVariantClear(&v);
        Close();
        CoFreeUnusedLibrariesEx(0, 0);                     // drop the decoder/driver DLLs too
        HeapCompact(GetProcessHeap(), 0);
        SetProcessWorkingSetSizeEx(GetCurrentProcess(), (SIZE_T)-1, (SIZE_T)-1, 0);
        Log(L"unloaded video (resume at %lld ms)", resumeAt / 10000);
    }
    void Reload() { if (!mp && !path.empty()) Open(hwnd, path); }

    void SetPoster(const std::wstring& jpg) {
        delete poster; poster = nullptr;
        if (jpg.empty()) return;
        poster = Gdiplus::Bitmap::FromFile(jpg.c_str());
        if (poster && poster->GetLastStatus() != Gdiplus::Ok) { delete poster; poster = nullptr; }
    }
    void Paint(HWND h) {
        PAINTSTRUCT ps; HDC dc = BeginPaint(h, &ps);
        if (ready && mp) mp->UpdateVideo();
        else if (poster) { RECT rc; GetClientRect(h, &rc); DrawFill(dc, poster, rc); }   // else keep the last frame on screen
        EndPaint(h, &ps);
    }

    STDMETHODIMP QueryInterface(REFIID r, void** p) override {
        if (r == IID_IUnknown || r == kIID_Callback) { *p = this; return S_OK; }
        *p = nullptr; return E_NOINTERFACE;
    }
    STDMETHODIMP_(ULONG) AddRef() override { return 2; }   // static lifetime
    STDMETHODIMP_(ULONG) Release() override { return 1; }

    void STDMETHODCALLTYPE OnMediaPlayerEvent(MFP_EVENT_HEADER* e) override {
        if (FAILED(e->hrEvent)) { Log(L"player event %d failed 0x%08lx", e->eEventType, e->hrEvent); return; }
        if (e->eEventType == MFP_EVENT_TYPE_MF) {   // which Media Foundation event is behind it
            auto* m = (MFP_MF_EVENT*)e; HRESULT st = S_OK; if (m->pMFMediaEvent) m->pMFMediaEvent->GetStatus(&st);
            Log(L"player event 9: MF event %lu status 0x%08lx", (unsigned long)m->MFEventType, st);
        } else if (e->eEventType != MFP_EVENT_TYPE_POSITION_SET) Log(L"player event %d", e->eEventType);
        switch (e->eEventType) {
        case MFP_EVENT_TYPE_MEDIAITEM_SET:
            ready = true; Fit();
            if (resumeAt) { PROPVARIANT v; PropVariantInit(&v); v.vt = VT_I8; v.hVal.QuadPart = resumeAt; mp->SetPosition(GUID_NULL, &v); resumeAt = 0; }
            mp->Play(); break;                                                       // play once so a frame shows
        case MFP_EVENT_TYPE_PLAY: if (!wantPlay) mp->Pause(); delete poster; poster = nullptr; break; // ...then rest on that frame
        case MFP_EVENT_TYPE_PLAYBACK_ENDED: {                                       // loop
            PROPVARIANT v; PropVariantInit(&v); v.vt = VT_I8; v.hVal.QuadPart = 0;
            mp->SetPosition(GUID_NULL /* MFP_POSITIONTYPE_100NS */, &v);
            if (wantPlay) mp->Play();
            break; }
        default: break;
        }
    }
    bool Open(HWND h, const std::wstring& file) {
        Close(); hwnd = h; path = file;
        static PFN_MFPCreate create = (PFN_MFPCreate)GetProcAddress(LoadLibraryW(L"mfplay.dll"), "MFPCreateMediaPlayer");
        if (!create || path.empty()) return false;
        HRESULT hr = create(nullptr, FALSE, 0, this, h, &mp);
        if (FAILED(hr)) { Log(L"MFPCreateMediaPlayer 0x%08lx", hr); mp = nullptr; return false; }
        IMFPMediaItem* item = nullptr;
        hr = mp->CreateMediaItemFromURL(path.c_str(), TRUE, 0, &item);
        if (FAILED(hr)) { Log(L"open '%ls' 0x%08lx", path.c_str(), hr); Close(); return false; }
        DWORD n = 0; item->GetNumberOfStreams(&n);
        for (DWORD i = 0; i < n; i++) {   // decode video only: audio decoding is wasted power
            PROPVARIANT v; PropVariantInit(&v);
            if (SUCCEEDED(item->GetStreamAttribute(i, MF_MT_MAJOR_TYPE, &v)) && v.vt == VT_CLSID && *v.puuid != MFMediaType_Video)
                item->SetStreamSelection(i, FALSE);
            PropVariantClear(&v);
        }
        mp->SetMute(TRUE);
        hr = mp->SetMediaItem(item);
        item->Release();
        return SUCCEEDED(hr);
    }
    void Fit() {   // crop to fill (like "Fill" wallpaper mode)
        if (!mp || !ready) return;
        SIZE v{}, ar{};
        if (FAILED(mp->GetNativeVideoSize(&v, &ar)) || !v.cx || !v.cy) return;
        RECT rc; GetClientRect(hwnd, &rc);
        double W = rc.right, H = rc.bottom; if (W < 1 || H < 1) return;
        double va = double(v.cx) / v.cy, wa = W / H;
        MFVideoNormalizedRect r{0, 0, 1, 1};
        if (va > wa) { float f = float(wa / va); r.left = (1 - f) / 2; r.right = 1 - r.left; }
        else         { float f = float(va / wa); r.top = (1 - f) / 2; r.bottom = 1 - r.top; }
        mp->SetAspectRatioMode(MFVideoARMode_None);
        mp->SetVideoSourceRect(&r);
        mp->UpdateVideo();
    }
    void Set(bool play) {
        if (play) pausedAt = 0; else if (!pausedAt) pausedAt = GetTickCount();
        if (play == wantPlay) return;
        wantPlay = play;
        if (mp && ready) { if (play) mp->Play(); else mp->Pause(); }
    }
    void Close() {
        if (mp) { mp->Shutdown(); mp->Release(); mp = nullptr; }
        ready = false;
    }
};

// ---------- lock screen video: hardware decode on a D3D11 device, frames presented by us to a flip swap chain ----------
// MFPlay can't do the lock screen: its EVR renderer (Direct3D 9) loses its output when the lock desktop takes the screen
// and needs ~5 s and two format renegotiations to come back. D3D11 devices survive desktop switches.
static const GUID kMF_SOURCE_READER_ENABLE_ADVANCED_VIDEO_PROCESSING = {0x0f81da2c, 0xb537, 0x4672, {0xa8, 0xb2, 0xa6, 0x81, 0xb1, 0x73, 0x07, 0xa3}};
static const GUID kMF_READWRITE_ENABLE_HARDWARE_TRANSFORMS = {0xa634a91c, 0x822b, 0x41b9, {0xa4, 0x94, 0x4d, 0xe4, 0x64, 0x36, 0x12, 0xb0}};

struct D3DPlayer {
    HWND hwnd = nullptr;
    std::wstring path;
    volatile bool ready = false, wantPlay = false;   // ready: a frame is on screen
    DWORD pausedAt = 0;
    Gdiplus::Bitmap* poster = nullptr;
    ID3D11Device* dev = nullptr; ID3D11DeviceContext* ctx = nullptr; IDXGISwapChain1* sc = nullptr;
    IMFDXGIDeviceManager* mgr = nullptr; IMFSourceReader* rd = nullptr;
    HANDLE thread = nullptr, wake = nullptr; volatile bool quit = false;
    D3D11_BOX crop{};
    LONG winW = 0, winH = 0;   // window size the crop was made for
    // Lock screen: present through DirectComposition into a layered, click-through window. Windows pushes ordinary
    // opaque windows below its active sign-in UI (Windows Hello) but lets click-through ones stay on top.
    bool comp = false;
    IDCompositionDevice* dcd = nullptr; IDCompositionTarget* dct = nullptr; IDCompositionVisual* dcv = nullptr;
    LONGLONG pos = 0;   // last shown frame (100 ns): continue from here after an Unload
    ULONG frames = 0;

    bool Fail(const wchar_t* what, HRESULT hr) { Log(L"video: %ls failed 0x%08lx", what, hr); Close(); return false; }
    bool Open(HWND h, const std::wstring& file) {
        Close(); hwnd = h; path = file;
        // Always the minimum-power GPU (Intel on this hybrid laptop), whatever the per-app graphics settings say or
        // which account runs us (the lock screen runs as SYSTEM): the wallpaper must never wake the NVIDIA card.
        IDXGIAdapter1* lp = nullptr; IDXGIFactory6* f6 = nullptr;
        if (SUCCEEDED(CreateDXGIFactory1(__uuidof(IDXGIFactory6), (void**)&f6))) {
            f6->EnumAdapterByGpuPreference(0, DXGI_GPU_PREFERENCE_MINIMUM_POWER, __uuidof(IDXGIAdapter1), (void**)&lp); f6->Release(); }
        wchar_t gpu[128] = L"default GPU";
        if (lp) { DXGI_ADAPTER_DESC1 dd; if (SUCCEEDED(lp->GetDesc1(&dd))) wcsncpy(gpu, dd.Description, 127); }
        HRESULT hr = D3D11CreateDevice(lp, lp ? D3D_DRIVER_TYPE_UNKNOWN : D3D_DRIVER_TYPE_HARDWARE, nullptr,
                                       D3D11_CREATE_DEVICE_VIDEO_SUPPORT | D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0, D3D11_SDK_VERSION, &dev, nullptr, &ctx);
        if (lp) lp->Release();
        if (FAILED(hr)) return Fail(L"D3D11CreateDevice", hr);
        ID3D10Multithread* mt = nullptr;   // the decoder uses the device from its own threads
        if (SUCCEEDED(dev->QueryInterface(__uuidof(ID3D10Multithread), (void**)&mt))) { mt->SetMultithreadProtected(TRUE); mt->Release(); }
        UINT token = 0;
        if (FAILED(hr = MFCreateDXGIDeviceManager(&token, &mgr)) || FAILED(hr = mgr->ResetDevice(dev, token))) return Fail(L"device manager", hr);
        IMFAttributes* at = nullptr; MFCreateAttributes(&at, 3);
        at->SetUnknown(MF_SOURCE_READER_D3D_MANAGER, mgr);
        at->SetUINT32(kMF_SOURCE_READER_ENABLE_ADVANCED_VIDEO_PROCESSING, TRUE);   // NV12 -> BGRA on the GPU
        at->SetUINT32(kMF_READWRITE_ENABLE_HARDWARE_TRANSFORMS, TRUE);
        hr = MFCreateSourceReaderFromURL(path.c_str(), at, &rd); at->Release();
        if (FAILED(hr)) return Fail(L"open", hr);
        rd->SetStreamSelection(MF_SOURCE_READER_ALL_STREAMS, FALSE);       // video only: audio decoding is wasted power
        rd->SetStreamSelection(MF_SOURCE_READER_FIRST_VIDEO_STREAM, TRUE);
        IMFMediaType* t = nullptr; MFCreateMediaType(&t);
        t->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video); t->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_ARGB32);
        hr = rd->SetCurrentMediaType(MF_SOURCE_READER_FIRST_VIDEO_STREAM, nullptr, t); t->Release();
        if (FAILED(hr)) return Fail(L"BGRA output", hr);
        IMFMediaType* cur = nullptr; rd->GetCurrentMediaType(MF_SOURCE_READER_FIRST_VIDEO_STREAM, &cur);
        UINT64 fs = 0; cur->GetUINT64(MF_MT_FRAME_SIZE, &fs);
        UINT vw = UINT(fs >> 32), vh = UINT(fs);
        MFVideoArea area; UINT32 asz;   // decoders pad 1080 to 1088: use only the real picture
        if (SUCCEEDED(cur->GetBlob(MF_MT_MINIMUM_DISPLAY_APERTURE, (UINT8*)&area, sizeof area, &asz)) && area.Area.cy > 0) { vw = area.Area.cx; vh = area.Area.cy; }
        cur->Release();
        // The decoder's video processor also RESIZES on the GPU: ask for frames that just cover the window (fill),
        // so we copy a window-sized centre crop 1:1. Cheaper for 4K sources, and no scaling step afterwards.
        RECT rc; GetClientRect(hwnd, &rc); winW = std::max(1L, rc.right); winH = std::max(1L, rc.bottom);
        double sc0 = std::max(double(winW) / vw, double(winH) / vh);
        UINT ow = (UINT(vw * sc0 + 0.5) + 1) & ~1u, oh = (UINT(vh * sc0 + 0.5) + 1) & ~1u;
        ow = std::max<UINT>(ow, UINT(winW)); oh = std::max<UINT>(oh, UINT(winH));
        IMFMediaType* t2 = nullptr; MFCreateMediaType(&t2);
        t2->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video); t2->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_ARGB32);
        MFSetAttributeSize(t2, MF_MT_FRAME_SIZE, ow, oh);
        MFSetAttributeRatio(t2, MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
        bool scaled = SUCCEEDED(rd->SetCurrentMediaType(MF_SOURCE_READER_FIRST_VIDEO_STREAM, nullptr, t2)); t2->Release();
        if (!scaled) { ow = vw; oh = vh; }   // decoder can't resize: native size, centre crop (the HWND path still stretches)
        UINT cw = std::min<UINT>(ow, scaled ? UINT(winW) : ow), ch = std::min<UINT>(oh, scaled ? UINT(winH) : oh);
        if (!scaled) { double va = double(vw) / vh, wa = double(winW) / winH; if (va > wa) cw = UINT(vh * wa + 0.5); else ch = UINT(vw / wa + 0.5); }
        crop = {(ow - cw) / 2, (oh - ch) / 2, 0, (ow - cw) / 2 + cw, (oh - ch) / 2 + ch, 1};
        IDXGIDevice* dd = nullptr; IDXGIAdapter* ad = nullptr; IDXGIFactory2* fac = nullptr;
        dev->QueryInterface(__uuidof(IDXGIDevice), (void**)&dd); dd->GetAdapter(&ad); ad->GetParent(__uuidof(IDXGIFactory2), (void**)&fac);
        DXGI_SWAP_CHAIN_DESC1 d{}; d.Width = cw; d.Height = ch; d.Format = DXGI_FORMAT_B8G8R8A8_UNORM; d.SampleDesc.Count = 1;
        // Flip model. (Blt model was tried to rule out independent flip: 11-12% CPU vs 2.9%, so not an option.)
        d.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT; d.BufferCount = 2; d.Scaling = DXGI_SCALING_STRETCH;
        d.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD; d.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
        if (comp) {   // 1:1, no DComp transforms (GCC and MSVC disagree on the vtable order of their overloads: crash)
            hr = fac ? fac->CreateSwapChainForComposition(dev, &d, nullptr, &sc) : E_FAIL;
            if (SUCCEEDED(hr) && !dcd) hr = Attach(hwnd);
            if (SUCCEEDED(hr)) hr = dcv->SetContent(sc);
            if (SUCCEEDED(hr)) hr = dcd->Commit();
        } else hr = fac ? fac->CreateSwapChainForHwnd(dev, hwnd, &d, nullptr, nullptr, &sc) : E_FAIL;
        if (fac) fac->Release(); if (ad) ad->Release(); if (dd) dd->Release();
        if (FAILED(hr)) return Fail(L"swap chain", hr);
        if (pos) { PROPVARIANT v; PropVariantInit(&v); v.vt = VT_I8; v.hVal.QuadPart = pos; rd->SetCurrentPosition(GUID_NULL, v); }
        quit = false; wake = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        thread = CreateThread(nullptr, 0, [](LPVOID p) -> DWORD { ((D3DPlayer*)p)->Run(); return 0; }, this, 0, nullptr);
        Log(L"video: %ux%u decoded at %ux%u, shown %ux%u, D3D11 on %ls%ls", vw, vh, ow, oh, cw, ch, gpu, comp ? L" (composition)" : L"");
        return true;
    }
    // Decode thread: shows the first frame, then sleeps on 'wake' while paused (no CPU, no decoding).
    // While playing, each frame is shown at its own timestamp.
    void Run() {
        LARGE_INTEGER f; QueryPerformanceFrequency(&f);
        LONGLONG base = 0; bool running = false;
        while (!quit) {
            if (ready && !wantPlay) { running = false; WaitForSingleObject(wake, INFINITE); continue; }
            DWORD si = 0, flags = 0; LONGLONG ts = 0; IMFSample* s = nullptr;
            HRESULT hr = rd->ReadSample(MF_SOURCE_READER_FIRST_VIDEO_STREAM, 0, &si, &flags, &ts, &s);
            if (FAILED(hr)) { Log(L"video: ReadSample 0x%08lx", hr); WaitForSingleObject(wake, 1000); continue; }
            if (flags & MF_SOURCE_READERF_ENDOFSTREAM) {   // loop
                PROPVARIANT v; PropVariantInit(&v); v.vt = VT_I8; v.hVal.QuadPart = 0; rd->SetCurrentPosition(GUID_NULL, v);
                running = false; continue;
            }
            if (!s) continue;
            LARGE_INTEGER now; QueryPerformanceCounter(&now);
            LONGLONG at = ts * f.QuadPart / 10000000;
            if (!running) { base = now.QuadPart - at; running = true; }
            LONGLONG wait = (base + at - now.QuadPart) * 1000 / f.QuadPart;
            if (wait > 0) WaitForSingleObject(wake, DWORD(std::min(wait, 1000LL)));   // a pause/stop cuts it short
            pos = ts; Show(s); s->Release();
        }
    }
    void Show(IMFSample* s) {
        IMFMediaBuffer* b = nullptr; IMFDXGIBuffer* db = nullptr; ID3D11Texture2D* tex = nullptr, *bb = nullptr; UINT sub = 0;
        if (SUCCEEDED(s->GetBufferByIndex(0, &b)) && SUCCEEDED(b->QueryInterface(__uuidof(IMFDXGIBuffer), (void**)&db)) &&
            SUCCEEDED(db->GetResource(__uuidof(ID3D11Texture2D), (void**)&tex)) && SUCCEEDED(sc->GetBuffer(0, __uuidof(ID3D11Texture2D), (void**)&bb))) {
            db->GetSubresourceIndex(&sub);
            ctx->CopySubresourceRegion(bb, 0, 0, 0, 0, tex, sub, &crop);
            HRESULT hr = sc->Present(1, 0);
            ready = true;
            if (!frames++) Log(L"video: first frame presented (0x%08lx)", hr);   // owner may drop its still
        }
        if (bb) bb->Release(); if (tex) tex->Release(); if (db) db->Release(); if (b) b->Release();
    }
    void Set(bool play) {
        if (play) pausedAt = 0; else if (!pausedAt) pausedAt = GetTickCount();
        if (play == wantPlay) return;
        wantPlay = play;
        if (wake) SetEvent(wake);
    }
    void Close() {
        if (thread) {
            quit = true; SetEvent(wake);
            if (WaitForSingleObject(thread, 3000) != WAIT_OBJECT_0) { Log(L"video: decode thread stuck, leaking it"); thread = nullptr; return; }
            CloseHandle(thread); thread = nullptr;
        }
        if (wake) { CloseHandle(wake); wake = nullptr; }
        if (rd) { rd->Release(); rd = nullptr; }
        if (dcv) { dcv->SetContent(nullptr); dcd->Commit(); }   // the composition target itself stays: see Attach
        if (sc) { sc->Release(); sc = nullptr; }
        if (mgr) { mgr->Release(); mgr = nullptr; }
        if (ctx) { ctx->Release(); ctx = nullptr; }
        if (dev) { dev->Release(); dev = nullptr; }
        ready = false;
    }
    void Unload() {   // display off: free decoder + GPU memory; the window keeps the last frame
        if (!dev) return;
        Close();
        SetProcessWorkingSetSizeEx(GetCurrentProcess(), (SIZE_T)-1, (SIZE_T)-1, 0);
        Log(L"video: unloaded (resume at %lld ms)", pos / 10000);
    }
    void Reload() { if (!dev && !path.empty()) Open(hwnd, path); }
    // Lock: the composition target goes on the window while it is parked, so the lock only sets the video's swap chain
    // as its content. No rendering device needed for the target itself: a few hundred KB.
    HRESULT Attach(HWND h) {
        comp = true; hwnd = h;
        HRESULT hr = DCompositionCreateDevice(nullptr, __uuidof(IDCompositionDevice), (void**)&dcd);
        if (SUCCEEDED(hr)) hr = dcd->CreateTargetForHwnd(h, TRUE, &dct);
        if (SUCCEEDED(hr)) hr = dcd->CreateVisual(&dcv);
        if (SUCCEEDED(hr)) hr = dct->SetRoot(dcv);
        if (SUCCEEDED(hr)) hr = dcd->Commit();
        Log(L"video: composition target on the window (0x%08lx)", hr);
        return hr;
    }
    void Fit() {   // window resized (display change): new crop + swap chain, same position
        RECT rc; if (!dev || !GetClientRect(hwnd, &rc) || (rc.right == winW && rc.bottom == winH)) return;
        Open(hwnd, path);
    }
    void SetPoster(const std::wstring& jpg) {
        delete poster; poster = nullptr;
        if (jpg.empty()) return;
        poster = Gdiplus::Bitmap::FromFile(jpg.c_str());
        if (poster && poster->GetLastStatus() != Gdiplus::Ok) { delete poster; poster = nullptr; }
    }
    void Paint(HWND h) {   // until the first frame: the still (same picture); after that the swap chain owns the window
        PAINTSTRUCT ps; HDC dc = BeginPaint(h, &ps);
        if (!ready && poster) { RECT rc; GetClientRect(h, &rc); DrawFill(dc, poster, rc); }
        EndPaint(h, &ps);
    }
};

// =====================================================================================
// Desktop wallpaper + tray
// =====================================================================================
static HWND gMsg, gHost;
static D3DPlayer gDesk;   // D3D11: the old EVR player froze for seconds after its window had been covered
static NOTIFYICONDATAW gNid{};
static UINT WM_TASKBARCREATED;
static bool gManualPause, gLocked, gDisplayOff, gCovered;
enum { WM_TRAY = WM_APP + 1, WM_APP_SETTINGS = WM_APP + 20, T_CHECK = 1, T_SOON = 2, T_LATE = 3, T_TRIM = 4, T_SVCCHECK = 5 };
static std::wstring gLastVideo; static bool gLastWork, gLastOn;   // what the settings watch compares against
enum { C_VIDEO = 1, C_LOCKVIDEO, C_PAUSE, C_BATTERY, C_KEEP, C_WORK, C_DEPTH, C_AUTOSTART, C_PREVIEW, C_LOCKON, C_SERVICE, C_EXIT };

// The desktop counts as covered when none of a grid of points over the work area hits it.
// Handles maximised, full-screen and snapped layouts alike; ~24 cheap hit-tests every 2 s.
static bool DesktopCovered() {
    MONITORINFO mi{sizeof mi};
    GetMonitorInfoW(MonitorFromPoint({0, 0}, MONITOR_DEFAULTTOPRIMARY), &mi);
    RECT w = mi.rcWork;
    for (int iy = 0; iy < 4; iy++)
        for (int ix = 0; ix < 6; ix++) {
            POINT p{w.left + (w.right - w.left) * (2 * ix + 1) / 12, w.top + (w.bottom - w.top) * (2 * iy + 1) / 8};
            HWND h = GetAncestor(WindowFromPoint(p), GA_ROOT);
            wchar_t cls[64] = L""; if (h) GetClassNameW(h, cls, 64);
            if (!h || !wcscmp(cls, L"Progman") || !wcscmp(cls, L"WorkerW") || !wcscmp(cls, L"RainmeterMeterWindow")) return false;
        }
    return true;
}
static const wchar_t* gTrigger = L"start";   // what noticed the change (log only)
// Work mode: no video at all, so the user can get the memory back without quitting. The player, its GPU pipeline
// and the wallpaper window go; Windows shows its own wallpaper (already the video's first frame).
static bool WorkMode() { return RegDw(HKEY_CURRENT_USER, APP_KEY, L"WorkMode", 0) != 0; }
static bool DesktopOn() { return RegDw(HKEY_CURRENT_USER, APP_KEY, L"DesktopEnabled", 1) != 0; }   // LiveWall Settings: "Live wallpaper"

// The user's own Windows wallpaper (Settings > Personalization) is remembered before LiveWall sets one of its own
// (a video's still, or a picture), and put back when the live desktop is switched off.
static const wchar_t* DESK_KEY = L"Control Panel\\Desktop";
static void RememberWindowsWallpaper() {
    std::wstring cur = RegStr(HKEY_CURRENT_USER, DESK_KEY, L"WallPaper");
    if (cur.empty() || !_wcsicmp(cur.c_str(), RegStr(HKEY_CURRENT_USER, APP_KEY, L"SetWallpaper").c_str())) return;   // ours
    SetStr(L"WinWallpaper", cur);
    SetStr(L"WinWallpaperStyle", RegStr(HKEY_CURRENT_USER, DESK_KEY, L"WallpaperStyle", L"10"));
    SetStr(L"WinWallpaperTile", RegStr(HKEY_CURRENT_USER, DESK_KEY, L"TileWallpaper", L"0"));
}
static void SetWindowsWallpaper(const std::wstring& path, const std::wstring& style, const std::wstring& tile, bool ours) {
    RegSetKeyValueW(HKEY_CURRENT_USER, DESK_KEY, L"WallpaperStyle", REG_SZ, style.c_str(), DWORD((style.size() + 1) * 2));
    RegSetKeyValueW(HKEY_CURRENT_USER, DESK_KEY, L"TileWallpaper", REG_SZ, tile.c_str(), DWORD((tile.size() + 1) * 2));
    SystemParametersInfoW(SPI_SETDESKWALLPAPER, 0, (PVOID)path.c_str(), SPIF_UPDATEINIFILE | SPIF_SENDCHANGE);
    SetStr(L"SetWallpaper", ours ? path : L"");
}
static void RestoreWindowsWallpaper() {
    std::wstring p = RegStr(HKEY_CURRENT_USER, APP_KEY, L"WinWallpaper"), ours = RegStr(HKEY_CURRENT_USER, APP_KEY, L"SetWallpaper");
    if (p.empty() || GetFileAttributesW(p.c_str()) == INVALID_FILE_ATTRIBUTES)   // never remembered: Windows' own history, newest first
        for (int i = 0; i < 5 && (p.empty() || GetFileAttributesW(p.c_str()) == INVALID_FILE_ATTRIBUTES); i++) {
            std::wstring h = RegStr(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\Wallpapers", (L"BackgroundHistoryPath" + std::to_wstring(i)).c_str());
            std::wstring lo = h; for (auto& c : lo) c = towlower(c);
            p = h.empty() || lo.find(L"\\livewall\\") != std::wstring::npos || !_wcsicmp(h.c_str(), ours.c_str()) ? L"" : h;
        }
    if (p.empty()) return;
    if (_wcsicmp(RegStr(HKEY_CURRENT_USER, DESK_KEY, L"WallPaper").c_str(), p.c_str()))
        SetWindowsWallpaper(p, RegStr(HKEY_CURRENT_USER, APP_KEY, L"WinWallpaperStyle", L"10"), RegStr(HKEY_CURRENT_USER, APP_KEY, L"WinWallpaperTile", L"0"), false);
    else SetStr(L"SetWallpaper", L"");
    SetStr(L"FrameFor", L"");   // switched on again later: the video's still goes back in
    Log(L"desktop: off, Windows wallpaper restored (%ls)", p.c_str());
}
static void StopDesktop() {
    gDesk.Close(); gDesk.SetPoster(L"");
    if (gHost && IsWindow(gHost)) DestroyWindow(gHost);
    gHost = nullptr;
    CoFreeUnusedLibrariesEx(0, 0); HeapCompact(GetProcessHeap(), 0);
    SetProcessWorkingSetSizeEx(GetCurrentProcess(), (SIZE_T)-1, (SIZE_T)-1, 0);
    Log(L"desktop video unloaded");
}
static void Update() {
    if (!gHost) return;   // work mode
    bool pob = RegDw(HKEY_CURRENT_USER, APP_KEY, L"PauseOnBattery", 0);
    bool keep = RegDw(HKEY_CURRENT_USER, APP_KEY, L"KeepPlaying", 0);   // "Keep playing when covered" (costs a little battery)
    bool play = !gManualPause && !gLocked && !gDisplayOff && (!gCovered || keep) && !OnBatteryOrSaver(pob);
    if (play != gDesk.wantPlay) {
        Log(L"desktop %ls via %ls (covered=%d locked=%d displayOff=%d manual=%d)", play ? L"play" : L"pause", gTrigger, gCovered, gLocked, gDisplayOff, gManualPause);
        if (!play) SetTimer(gMsg, T_TRIM, 3000, nullptr);
    }
    if (play) gDesk.Reload();
    gDesk.Set(play);
}

// Instant cover/uncover: re-check as soon as a window minimises, restores, changes foreground (Win+D too), ends a
// move/resize or gets cloaked, plus once more after the animation. The 2 s poll stays as a backstop.
static void CALLBACK WinEvt(HWINEVENTHOOK, DWORD ev, HWND hwnd, LONG obj, LONG, DWORD, DWORD) {
    if ((ev == EVENT_OBJECT_CLOAKED || ev == EVENT_OBJECT_UNCLOAKED) && (obj != OBJID_WINDOW || !hwnd || GetAncestor(hwnd, GA_ROOT) != hwnd)) return;
    SetTimer(gMsg, T_SOON, 30, nullptr);    // re-arming debounces bursts
    SetTimer(gMsg, T_LATE, 350, nullptr);   // minimise/restore animations
}

// Put gHost behind the desktop icons. Two shell layouts exist:
//  - 24H2+ ("raised desktop"): WorkerW and SHELLDLL_DefView are children of Progman -> be a child of Progman between them.
//  - older: after 0x052C the icons move to a top-level WorkerW; the WorkerW behind it is ours.
static bool Attach() {
    HWND progman = FindWindowW(L"Progman", nullptr);
    if (!progman) return false;
    DWORD_PTR r;
    SendMessageTimeoutW(progman, 0x052C, 0xD, 0x1, SMTO_NORMAL, 1000, &r);
    SendMessageTimeoutW(progman, 0x052C, 0, 0, SMTO_NORMAL, 1000, &r);
    RECT m = PrimaryRect();
    int vx = GetSystemMetrics(SM_XVIRTUALSCREEN), vy = GetSystemMetrics(SM_YVIRTUALSCREEN);
    HWND worker = FindWindowExW(progman, nullptr, L"WorkerW", nullptr);
    HWND defView = FindWindowExW(progman, nullptr, L"SHELLDLL_DefView", nullptr);
    SetWindowLongPtrW(gHost, GWL_STYLE, WS_CHILD | WS_VISIBLE | WS_CLIPSIBLINGS);
    if (worker && defView) {
        SetParent(gHost, progman);
        SetWindowPos(gHost, defView, m.left - vx, m.top - vy, m.right - m.left, m.bottom - m.top, SWP_NOACTIVATE | SWP_SHOWWINDOW);
        SetWindowPos(worker, gHost, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
        Log(L"attached (raised desktop) progman=%p worker=%p defview=%p", progman, worker, defView);
    } else {
        HWND target = nullptr;
        EnumWindows([](HWND h, LPARAM p) -> BOOL {
            if (FindWindowExW(h, nullptr, L"SHELLDLL_DefView", nullptr)) {
                *(HWND*)p = FindWindowExW(nullptr, h, L"WorkerW", nullptr); return FALSE;
            }
            return TRUE;
        }, (LPARAM)&target);
        if (!target) { Log(L"attach failed: no WorkerW"); return false; }
        SetParent(gHost, target);
        SetWindowPos(gHost, HWND_TOP, m.left - vx, m.top - vy, m.right - m.left, m.bottom - m.top, SWP_NOACTIVATE | SWP_SHOWWINDOW);
        Log(L"attached (legacy) workerw=%p", target);
    }
    return true;
}

static LRESULT CALLBACK HostProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    switch (m) {
    case WM_ERASEBKGND: return 1;
    case WM_PAINT: gDesk.Paint(h); return 0;
    case WM_SIZE: gDesk.Fit(); return 0;
    }
    return DefWindowProcW(h, m, w, l);
}

// Make the real Windows wallpaper the video's first frame, so the desktop is right from the
// first instant after sign-in, before this app has even started.
static std::wstring DesktopFrame(const std::wstring& v) {
    if (v.empty()) return L"";
    wchar_t dir[MAX_PATH]; ExpandEnvironmentStringsW(L"%LOCALAPPDATA%\\LiveWall", dir, MAX_PATH);
    CreateDirectoryW(dir, nullptr);
    std::wstring jpg = std::wstring(dir) + L"\\frame.jpg";
    WIN32_FILE_ATTRIBUTE_DATA fa{};
    if (!GetFileAttributesExW(v.c_str(), GetFileExInfoStandard, &fa)) return L"";
    wchar_t stamp[600]; swprintf(stamp, 600, L"%lu-%lu-%ls", fa.nFileSizeLow, fa.ftLastWriteTime.dwLowDateTime, v.c_str());
    if (RegStr(HKEY_CURRENT_USER, APP_KEY, L"FrameFor") == stamp && GetFileAttributesW(jpg.c_str()) != INVALID_FILE_ATTRIBUTES) return jpg;
    if (!SaveFirstFrame(v, jpg)) return L"";
    RememberWindowsWallpaper();
    SetWindowsWallpaper(jpg, L"10", L"0", true);   // Fill
    SetStr(L"FrameFor", stamp);
    Log(L"desktop still frame set from %ls", v.c_str());
    return jpg;
}

static void StartDesktop() {
    if (!DesktopOn()) { StopDesktop(); RestoreWindowsWallpaper(); return; }   // Windows' own wallpaper, at once
    if (WorkMode()) { StopDesktop(); return; }
    std::wstring pic = RegStr(HKEY_CURRENT_USER, APP_KEY, L"Video");
    if (IsImageFile(pic)) {   // a picture: Windows shows it itself, nothing plays
        StopDesktop();
        if (_wcsicmp(RegStr(HKEY_CURRENT_USER, DESK_KEY, L"WallPaper").c_str(), pic.c_str())) { RememberWindowsWallpaper(); SetWindowsWallpaper(pic, L"10", L"0", true); }
        SetStr(L"FrameFor", L"");
        Log(L"desktop: picture %ls", pic.c_str());
        return;
    }
    if (gHost && IsWindow(gHost)) { gDesk.Close(); DestroyWindow(gHost); }
    gHost = CreateWindowExW(WS_EX_NOACTIVATE, L"LiveWallHost", L"", WS_POPUP, 0, 0, 1, 1, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
    std::wstring v = RegStr(HKEY_CURRENT_USER, APP_KEY, L"Video");
    gDesk.SetPoster(DesktopFrame(v));
    if (!Attach()) return;
    if (!v.empty() && !gDesk.Open(gHost, v)) Log(L"desktop video failed to open");
    gDesk.wantPlay = false;
    Update();
}

static std::wstring PickVideo(HWND owner, const wchar_t* title) {
    wchar_t file[MAX_PATH] = L"";
    OPENFILENAMEW o{sizeof o};
    o.hwndOwner = owner; o.lpstrTitle = title;
    o.lpstrFilter = L"Videos\0*.mp4;*.mkv;*.mov;*.wmv;*.avi;*.webm;*.m4v\0All files\0*.*\0";
    o.lpstrFile = file; o.nMaxFile = MAX_PATH; o.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST;
    return GetOpenFileNameW(&o) ? file : L"";
}

static bool ServiceInstalled() {
    SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
    if (!scm) return false;
    SC_HANDLE s = OpenServiceW(scm, SVC_NAME, SERVICE_QUERY_STATUS);
    if (s) CloseServiceHandle(s);
    CloseServiceHandle(scm);
    return s != nullptr;
}

// Lock screen clock styles (tray "Lock clock style"), matched against the user's reference pictures. Sizes are layout
// units of a 1080-tall screen; the rest are fractions of the digits' cap height. stretch: digits made this much taller
// the way Apple's tall clock does it, by lengthening their straight middle parts (a "0" becomes a stadium with long
// straight sides; the curved tops, bottoms and stroke weights stay as designed). width: horizontal scale in %.
// bold: a square-cornered outline of this width around every digit (heavier, corners stay crisp); round: the same
// with rounded corners. tone: 0 white, 1 solid tint, 2 light tint,
// 3 see-through tint (tints take the wallpaper's colour).
struct ClockLook {
    const wchar_t* name; int width, weight; double cap, top, stretch, bold, round, track, dot; bool colon, left, dateBelow; int tone;
};
static const ClockLook kLooks[] = {
    {L"Tall",           100, FW_BOLD,   400, 118, 1.70, 0.022, 0.003, 0.010, 0.155, true,  false, false, 1},
    {L"Rounded",        100, FW_MEDIUM, 150, 112, 1.00, 0.000, 0.042, 0.035, 0.17,  true,  false, true,  2},
    {L"Compressed",     100, FW_BOLD,   560, 118, 1.65, 0.016, 0.003, 0.030, 0.00,  false, false, false, 3},
    {L"Classic (left)", 100, FW_NORMAL, 112, 410, 1.00, 0.000, 0.014, 0.030, 0.13,  true,  true,  false, 0},
};

// LiveWall Settings (the WPF app in app\, next to this exe) holds every setting; the tray keeps quick actions.
static void OpenSettings(const wchar_t* args = nullptr) {   // args: e.g. "--page Lock"
    std::wstring exe = ExePath(), app = exe.substr(0, exe.find_last_of(L'\\')) + L"\\app\\LiveWallSettings.exe";
    if (GetFileAttributesW(app.c_str()) == INVALID_FILE_ATTRIBUTES) { Log(L"settings app missing: %ls", app.c_str()); return; }
    ShellExecuteW(nullptr, nullptr, app.c_str(), args, nullptr, SW_SHOWNORMAL);
}
enum { C_OPEN = 100 };
static void ShowMenu(HWND h) {
    HMENU m = CreatePopupMenu();
    AppendMenuW(m, MF_STRING, C_OPEN, L"Open LiveWall");
    SetMenuDefaultItem(m, C_OPEN, FALSE);
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(m, MF_STRING | (gManualPause ? MF_CHECKED : 0), C_PAUSE, L"Pause");
    bool work = WorkMode();
    AppendMenuW(m, MF_STRING | (work ? MF_CHECKED : 0), C_WORK, L"Work mode (free memory)");
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(m, MF_STRING, C_EXIT, L"Exit");
    POINT p; GetCursorPos(&p);
    SetForegroundWindow(h);
    int cmd = TrackPopupMenu(m, TPM_RETURNCMD | TPM_RIGHTBUTTON, p.x, p.y, 0, h, nullptr);
    DestroyMenu(m);
    switch (cmd) {
    case C_OPEN: OpenSettings(); break;
    case C_PAUSE: gManualPause = !gManualPause; Update(); break;
    case C_WORK: SetDw(L"WorkMode", !work); break;   // applied by the settings watch, like a change from the app
    case C_EXIT: DestroyWindow(h); break;
    }
}

static LRESULT CALLBACK MsgProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    if (m == WM_TASKBARCREATED) {   // explorer restarted: our child window died with it
        Shell_NotifyIconW(NIM_ADD, &gNid);
        StartDesktop();
        return 0;
    }
    switch (m) {
    case WM_TRAY:
        if (LOWORD(l) == WM_LBUTTONUP) OpenSettings();
        else if (LOWORD(l) == NIN_BALLOONUSERCLICK) OpenSettings(L"--page Lock");   // "the lock screen is off"
        else if (LOWORD(l) == WM_RBUTTONUP) ShowMenu(h);
        return 0;
    case WM_TIMER: {
        if (w == T_SVCCHECK) {   // a while after sign-in: is the lock screen service still there?
            KillTimer(h, T_SVCCHECK);
            // Gone (an antivirus removing it, say) while LiveWall's lock screen is set up (the key the install makes is
            // still there) and switched on: say so, rather than the lock screen quietly being Windows' own.
            HKEY lk = nullptr; const bool setUp = RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\LiveWall", 0, KEY_READ, &lk) == ERROR_SUCCESS;
            if (lk) RegCloseKey(lk);
            if (setUp && RegDw(HKEY_CURRENT_USER, L"Software\\LiveWall", L"LockEnabled", 1) && !ServiceInstalled()) {
                Log(L"desktop: the lock screen service is missing");
                gNid.uFlags |= NIF_INFO; gNid.dwInfoFlags = NIIF_WARNING;
                wcscpy(gNid.szInfoTitle, L"LiveWall's lock screen is off");
                wcscpy(gNid.szInfo, L"Its service was removed, perhaps by an antivirus. Click here to open LiveWall and install it again.");
                Shell_NotifyIconW(NIM_MODIFY, &gNid);
                gNid.uFlags &= ~NIF_INFO;
            }
            return 0;
        }
        if (w == T_TRIM) {   // paused: the video stays loaded (instant resume) but Windows may page its memory out
            KillTimer(h, T_TRIM);
            if (!gDesk.wantPlay) SetProcessWorkingSetSizeEx(GetCurrentProcess(), (SIZE_T)-1, (SIZE_T)-1, 0);
            return 0;
        }
        if (w == T_SOON || w == T_LATE) KillTimer(h, UINT_PTR(w));
        if (!gHost) return 0;   // work mode: nothing to pause or play
        gTrigger = w == T_CHECK ? L"poll" : L"window event";
        bool c = DesktopCovered();
        if (c != gCovered) { gCovered = c; Update(); }
        return 0; }
    case WM_APP_SETTINGS: {   // LiveWall Settings (or the tray) changed HKCU\Software\LiveWall: apply it now
        std::wstring v = RegStr(HKEY_CURRENT_USER, APP_KEY, L"Video"); bool wk = WorkMode(), on = DesktopOn();
        if (wk != gLastWork || on != gLastOn || v != gLastVideo) StartDesktop();   // it sorts out off, work mode, picture or video
        gLastVideo = v; gLastWork = wk; gLastOn = on;
        Update(); return 0; }
    case WM_WTSSESSION_CHANGE:
        if (w == WTS_SESSION_LOCK) gLocked = true;
        if (w == WTS_SESSION_UNLOCK) gLocked = false;
        Update(); return 0;
    case WM_POWERBROADCAST:
        if (w == PBT_POWERSETTINGCHANGE) {
            auto* s = (POWERBROADCAST_SETTING*)l;
            if (IsEqualGUID(s->PowerSetting, GUID_CONSOLE_DISPLAY_STATE)) gDisplayOff = *(DWORD*)s->Data == 0;
        }
        Update(); return TRUE;
    case WM_DISPLAYCHANGE: if (gHost) { Attach(); gDesk.Fit(); } return 0;
    case WM_DESTROY:
        Shell_NotifyIconW(NIM_DELETE, &gNid);
        gDesk.Close();
        if (gHost) DestroyWindow(gHost);
        PostQuitMessage(0); return 0;
    }
    return DefWindowProcW(h, m, w, l);
}

static int RunDesktop(HINSTANCE hi) {
    HANDLE mtx = CreateMutexW(nullptr, TRUE, L"Local\\LiveWall.Desktop");
    if (GetLastError() == ERROR_ALREADY_EXISTS) return 0;
    (void)mtx;
    // Ask Windows to run us on the power-saving GPU (Intel iGPU on hybrid laptops).
    std::wstring exe = ExePath();
    RegSetKeyValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\DirectX\\UserGpuPreferences", exe.c_str(), REG_SZ, L"GpuPreference=1;", 34);

    WNDCLASSW wc{}; wc.hInstance = hi; wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hIcon = LoadIconW(hi, MAKEINTRESOURCEW(1));
    wc.lpfnWndProc = HostProc; wc.lpszClassName = L"LiveWallHost"; wc.hbrBackground = (HBRUSH)GetStockObject(BLACK_BRUSH);
    RegisterClassW(&wc);
    wc.lpfnWndProc = MsgProc; wc.lpszClassName = L"LiveWallMsg"; wc.hbrBackground = nullptr;
    RegisterClassW(&wc);
    WM_TASKBARCREATED = RegisterWindowMessageW(L"TaskbarCreated");
    gMsg = CreateWindowExW(WS_EX_TOOLWINDOW, L"LiveWallMsg", L"LiveWall", WS_POPUP, 0, 0, 0, 0, nullptr, nullptr, hi, nullptr);

    gNid.cbSize = sizeof gNid; gNid.hWnd = gMsg; gNid.uID = 1;
    gNid.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP; gNid.uCallbackMessage = WM_TRAY;
    int ics = GetSystemMetricsForDpi(SM_CXSMICON, GetDpiForSystem());   // tray size, so the icon isn't scaled down blurry
    gNid.hIcon = (HICON)LoadImageW(hi, MAKEINTRESOURCEW(1), IMAGE_ICON, ics, ics, 0);
    if (!gNid.hIcon) gNid.hIcon = LoadIconW(nullptr, IDI_APPLICATION);
    wcscpy(gNid.szTip, L"LiveWall");
    Shell_NotifyIconW(NIM_ADD, &gNid);
    SetTimer(gMsg, T_SVCCHECK, 45000, nullptr);   // the lock screen service still there? (after Windows has settled)

    WTSRegisterSessionNotification(gMsg, NOTIFY_FOR_THIS_SESSION);
    const DWORD hf = WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS;
    SetWinEventHook(EVENT_SYSTEM_FOREGROUND, EVENT_SYSTEM_FOREGROUND, nullptr, WinEvt, 0, 0, hf);
    SetWinEventHook(EVENT_SYSTEM_MOVESIZEEND, EVENT_SYSTEM_MOVESIZEEND, nullptr, WinEvt, 0, 0, hf);
    SetWinEventHook(EVENT_SYSTEM_MINIMIZESTART, EVENT_SYSTEM_MINIMIZEEND, nullptr, WinEvt, 0, 0, hf);
    SetWinEventHook(EVENT_OBJECT_CLOAKED, EVENT_OBJECT_UNCLOAKED, nullptr, WinEvt, 0, 0, hf);
    RegisterPowerSettingNotification(gMsg, &GUID_CONSOLE_DISPLAY_STATE, DEVICE_NOTIFY_WINDOW_HANDLE);
    RegisterPowerSettingNotification(gMsg, &GUID_ACDC_POWER_SOURCE, DEVICE_NOTIFY_WINDOW_HANDLE);
    RegisterPowerSettingNotification(gMsg, &GUID_POWER_SAVING_STATUS_, DEVICE_NOTIFY_WINDOW_HANDLE);
    // Cheap covered-desktop poll; coalescable so Windows can batch the wake-up with others.
    SetCoalescableTimer(gMsg, T_CHECK, 2000, nullptr, 1000);

    if (RegStr(HKEY_CURRENT_USER, APP_KEY, L"Video").empty()) {
        auto v = PickVideo(gMsg, L"Choose your wallpaper video");
        if (!v.empty()) SetStr(L"Video", v);
    }
    StartDesktop();
    gLastVideo = RegStr(HKEY_CURRENT_USER, APP_KEY, L"Video"); gLastWork = WorkMode(); gLastOn = DesktopOn();
    // LiveWall Settings finds this exe here (lock screen preview, service install), and its changes reach us at once
    RegSetKeyValueW(HKEY_CURRENT_USER, APP_KEY, L"ExePath", REG_SZ, exe.c_str(), DWORD((exe.size() + 1) * 2));
    CloseHandle(CreateThread(nullptr, 0, [](LPVOID) -> DWORD {
        HKEY k; if (RegOpenKeyExW(HKEY_CURRENT_USER, APP_KEY, 0, KEY_NOTIFY, &k) != ERROR_SUCCESS) return 0;
        HANDLE e = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        while (RegNotifyChangeKeyValue(k, FALSE, REG_NOTIFY_CHANGE_LAST_SET, e, TRUE) == ERROR_SUCCESS) {
            WaitForSingleObject(e, INFINITE);
            Sleep(150);   // a save writes several values: handle them together
            PostMessageW(gMsg, WM_APP_SETTINGS, 0, 0);
        }
        return 0; }, nullptr, 0, nullptr));

    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) { TranslateMessage(&msg); DispatchMessageW(&msg); }
    return 0;
}

// =====================================================================================
// Lock screen overlay: video + our own clock + calendar, click-through, hides on input
// =====================================================================================
struct Dib {
    HDC dc = nullptr; HBITMAP bmp = nullptr, old = nullptr; uint32_t* px = nullptr; int w = 0, h = 0;
    Dib(int W, int H) : w(W), h(H) {
        BITMAPINFO bi{}; bi.bmiHeader = {sizeof(BITMAPINFOHEADER), W, -H, 1, 32, BI_RGB};
        dc = CreateCompatibleDC(nullptr);
        bmp = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, (void**)&px, nullptr, 0);
        old = (HBITMAP)SelectObject(dc, bmp);
    }
    ~Dib() { SelectObject(dc, old); DeleteObject(bmp); DeleteDC(dc); }
    void Clear() { memset(px, 0, size_t(w) * h * 4); }
};

// Blend a white-on-black coverage mask into the premultiplied output in one colour.
static void Composite(Dib& out, const Dib& mask, COLORREF c, int alpha) {
    int r = GetRValue(c), g = GetGValue(c), b = GetBValue(c);
    size_t n = size_t(out.w) * out.h;
    for (size_t i = 0; i < n; i++) {
        int m = (mask.px[i] >> 8) & 0xFF;
        if (!m) continue;
        int a = m * alpha / 255, ia = 255 - a;
        uint32_t d = out.px[i];
        int da = d >> 24, dr = (d >> 16) & 0xFF, dg = (d >> 8) & 0xFF, db = d & 0xFF;
        out.px[i] = uint32_t((a + da * ia / 255) << 24 | (r * a / 255 + dr * ia / 255) << 16 |
                             (g * a / 255 + dg * ia / 255) << 8 | (b * a / 255 + db * ia / 255));
    }
}

static bool FontExists(const wchar_t* face) {
    LOGFONTW lf{}; lf.lfCharSet = DEFAULT_CHARSET; wcsncpy(lf.lfFaceName, face, LF_FACESIZE - 1);
    HDC dc = GetDC(nullptr); bool found = false;
    EnumFontFamiliesExW(dc, &lf, [](const LOGFONTW*, const TEXTMETRICW*, DWORD, LPARAM p) -> int { *(bool*)p = true; return 0; }, (LPARAM)&found, 0);
    ReleaseDC(nullptr, dc);
    return found;
}

struct Lock {
    HWND video = nullptr, over = nullptr;
    D3DPlayer player;
    RECT mon{};
    bool preview = false, pob = false, shown = true, displayOff = false, signin = false, fading = false, fadeIn = false;
    bool swapping = false; DWORD swapStart = 0; std::vector<uint8_t> lg0, lgPrev;   // waiting for LogonUI's password screen
    DWORD inputAt = 0, startTick = 0, fadeAt = 0;
    std::wstring mask;            // the building mask's file
    std::vector<uint8_t> depth;   // building mask at screen size (255 = in front of the clock); empty = no depth effect
    int todayX = 0, todayY = 0;   // calendar: centre of today's circle (set while laying out the text)
    COLORREF tint = RGB(60, 80, 120); double tintL = 0.3;
    std::wstring profile;   // the user's profile folder (image widget: AppData\Local\LiveWall\widget-image.png)   // the wallpaper's colour behind the clock (SceneTint)
    std::wstring faceBold = L"Segoe UI Variable Display", faceText = L"Segoe UI Variable Text", faceSemi = L"Segoe UI Variable Display Semib";
    int fwBold = FW_SEMIBOLD, fwSemi = FW_NORMAL;
} gL;

// The tinted clock styles take the wallpaper's most vivid colour (like iPadOS: the sunset on the buildings, not the
// grey sky): hue and saturation averaged over the whole still, weighted by how saturated each spot is. Whether the
// clock goes dark or light depends on how light the scene is where the clock sits (upper middle).
static void SceneTint(Gdiplus::Bitmap* b) {
    if (!b || b->GetLastStatus() != Gdiplus::Ok) return;
    Dib d(64, 36); { Gdiplus::Graphics g(d.dc); g.DrawImage(b, 0, 0, 64, 36); } GdiFlush();
    const int NH = 36; double hw[NH] = {}, hs[NH] = {}, lsum = 0; int ln = 0;   // hue histogram (10 degree bins)
    for (int y = 0; y < 36; y++) for (int x = 0; x < 64; x++) {
        uint32_t c = d.px[y * 64 + x]; double r = (c >> 16 & 255) / 255.0, g = (c >> 8 & 255) / 255.0, bl = (c & 255) / 255.0;
        double mx = std::max({r, g, bl}), mn = std::min({r, g, bl}), l = (mx + mn) / 2, dd = mx - mn;
        if (y < 18 && x >= 16 && x < 48) { lsum += l; ln++; }
        if (dd < 1e-6) continue;
        double s = dd / (1 - fabs(2 * l - 1) + 1e-9), h = mx == r ? fmod((g - bl) / dd + 6, 6.0) : mx == g ? (bl - r) / dd + 2 : (r - g) / dd + 4;
        double w = s * s * std::clamp(std::min(l, 1 - l) / 0.15, 0.0, 1.0);   // vivid, and not near black or white
        int k = int(h / 6 * NH) % NH; hw[k] += w; hs[k] += s * w;
    }
    gL.tintL = ln ? lsum / ln : 0.3;
    int best = 0; double bestW = 0;   // the strongest colour (a peak, so opposite colours don't average into a third one)
    for (int k = 0; k < NH; k++) { double v = hw[(k + NH - 1) % NH] + hw[k] + hw[(k + 1) % NH]; if (v > bestW) { bestW = v; best = k; } }
    double sw = hw[(best + NH - 1) % NH] + hw[best] + hw[(best + 1) % NH], sv = hs[(best + NH - 1) % NH] + hs[best] + hs[(best + 1) % NH];
    double h = bestW > 0 ? (best + 0.5) * 6.0 / NH : 3.6, s = sw > 0 ? sv / sw : 0;   // grey scene: grey
    double c = s, x = c * (1 - fabs(fmod(h, 2.0) - 1)), m = 0.5 - c / 2, rr = 0, gg = 0, bb = 0;   // HSL(h, s, 0.5)
    switch (int(h) % 6) { case 0: rr = c; gg = x; break; case 1: rr = x; gg = c; break; case 2: gg = c; bb = x; break;
                          case 3: gg = x; bb = c; break; case 4: rr = x; bb = c; break; default: rr = c; bb = x; }
    gL.tint = RGB(int((rr + m) * 255 + 0.5), int((gg + m) * 255 + 0.5), int((bb + m) * 255 + 0.5));
}
// The tint at lightness L (0..1): its hue, saturation lifted into [s0, s1] (a grey scene stays nearly grey).
static COLORREF Tone(double L, double s0, double s1) {
    double r = GetRValue(gL.tint) / 255.0, g = GetGValue(gL.tint) / 255.0, b = GetBValue(gL.tint) / 255.0;
    double mx = std::max({r, g, b}), mn = std::min({r, g, b}), l = (mx + mn) / 2, d = mx - mn, h = 0, s = 0;
    if (d > 1e-6) {
        s = d / (1 - fabs(2 * l - 1) + 1e-9);
        h = mx == r ? fmod((g - b) / d + 6, 6.0) : mx == g ? (b - r) / d + 2 : (r - g) / d + 4;
    }
    s = std::min(s1, std::max(s * 1.4, std::min(s0, s * 4)));
    double c = (1 - fabs(2 * L - 1)) * s, x = c * (1 - fabs(fmod(h, 2.0) - 1)), m = L - c / 2, rr = 0, gg = 0, bb = 0;
    switch (int(h) % 6) { case 0: rr = c; gg = x; break; case 1: rr = x; gg = c; break; case 2: gg = c; bb = x; break;
                          case 3: gg = x; bb = c; break; case 4: rr = x; bb = c; break; default: rr = c; bb = x; }
    return RGB(int((rr + m) * 255 + 0.5), int((gg + m) * 255 + 0.5), int((bb + m) * 255 + 0.5));
}

static bool FontExists(const wchar_t* face);
static HFONT MakeFont(std::wstring face, int px, int weight) {
    static const bool fluent = FontExists(L"Segoe Fluent Icons");   // Windows 11; Windows 10 has the same glyphs in MDL2 Assets
    if (!fluent && face == L"Segoe Fluent Icons") face = L"Segoe MDL2 Assets";
    return CreateFontW(-px, 0, 0, 0, weight, 0, 0, 0, DEFAULT_CHARSET, OUT_TT_PRECIS, CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY, DEFAULT_PITCH, face.c_str());
}
// The height of the selected font's capitals and digits, from the H itself: otmsCapEmHeight is only right for some
// fonts (SF Pro 705 of 1000, true; the Segoe fonts report 500 but are 700, which made the clock too tall and cut it off).
static int CapHeight(HDC dc) {
    GLYPHMETRICS gm; MAT2 id{{0, 1}, {0, 0}, {0, 0}, {0, 1}};
    if (GetGlyphOutlineW(dc, L'H', GGO_METRICS, &gm, 0, nullptr, &id) != GDI_ERROR && gm.gmptGlyphOrigin.y > 0) return gm.gmptGlyphOrigin.y;
    TEXTMETRICW tm{}; GetTextMetricsW(dc, &tm); return int((tm.tmHeight - tm.tmInternalLeading) * 0.7);
}
static void Text(HDC dc, HFONT f, int x, int y, int w, int h, const wchar_t* s, UINT align) {
    HGDIOBJ o = SelectObject(dc, f);
    RECT r{x, y, x + w, y + h};
    DrawTextW(dc, s, -1, &r, align | DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX);
    SelectObject(dc, o);
}

// ---- overlay drawing: everything is drawn as white-on-black coverage masks, then tinted in ----
static void BoxBlur(std::vector<uint8_t>& a, int w, int h, int r) {   // 2 separable box passes ~ gaussian
    if (r < 1) return;
    std::vector<uint8_t> t(a.size());
    for (int it = 0; it < 2; it++) {
        for (int y = 0; y < h; y++) {
            const uint8_t* s = &a[size_t(y) * w]; uint8_t* d = &t[size_t(y) * w]; int sum = 0;
            for (int x = -r; x <= r; x++) sum += s[std::clamp(x, 0, w - 1)];
            for (int x = 0; x < w; x++) { d[x] = uint8_t(sum / (2 * r + 1)); sum += s[std::min(x + r + 1, w - 1)] - s[std::max(x - r, 0)]; }
        }
        for (int x = 0; x < w; x++) {
            int sum = 0;
            for (int y = -r; y <= r; y++) sum += t[size_t(std::clamp(y, 0, h - 1)) * w + x];
            for (int y = 0; y < h; y++) { a[size_t(y) * w + x] = uint8_t(sum / (2 * r + 1)); sum += t[size_t(std::min(y + r + 1, h - 1)) * w + x] - t[size_t(std::max(y - r, 0)) * w + x]; }
        }
    }
}
static inline void Blend(uint32_t& d, int r, int g, int b, int a) {
    if (a <= 0) return; if (a > 255) a = 255;
    int ia = 255 - a;
    d = uint32_t((a + (d >> 24) * ia / 255) << 24 | (r * a / 255 + ((d >> 16) & 0xFF) * ia / 255) << 16 |
                 (g * a / 255 + ((d >> 8) & 0xFF) * ia / 255) << 8 | (b * a / 255 + (d & 0xFF) * ia / 255));
}
static std::vector<uint8_t> Grab(const Dib& m) {   // coverage out of a mask DIB
    std::vector<uint8_t> a(size_t(m.w) * m.h);
    for (size_t i = 0; i < a.size(); i++) a[i] = uint8_t(m.px[i] >> 8);
    return a;
}
// Soft shadow under a coverage mask, so white text reads on any frame of the video.
static void Shadow(Dib& out, std::vector<uint8_t> a, int blur, int dy, int alpha) {
    BoxBlur(a, out.w, out.h, blur);
    for (int y = out.h - 1; y >= 0; y--)
        for (int x = 0; x < out.w; x++) {
            int sy = y - dy; if (sy < 0) continue;
            int v = a[size_t(sy) * out.w + x]; if (v) Blend(out.px[size_t(y) * out.w + x], 0, 0, 0, v * alpha / 255);
        }
}

// =====================================================================================
// Lock widgets, iPadOS 26 style. Data is read whenever the overlay redraws (once a minute): the user's
// Pulse helper values, LiveWall's own caches (weather, AI limits) and the Spotify window title.
// =====================================================================================
static const wchar_t* LW_HKLM = L"SOFTWARE\\LiveWall";
static std::wstring gWeatherLocal, gAILocal;   // --render runs without admin rights: keeps data here instead of HKLM

static std::wstring RegAny(HKEY root, const std::wstring& sub, const wchar_t* name) {   // string or number, as text
    BYTE b[2048]; DWORD sz = sizeof b - 2, type = 0;
    if (RegGetValueW(root, sub.c_str(), name, RRF_RT_REG_SZ | RRF_RT_REG_DWORD | RRF_RT_REG_QWORD, &type, b, &sz) != ERROR_SUCCESS) return L"";
    if (type == REG_DWORD) return std::to_wstring(*(DWORD*)b);
    if (type == REG_QWORD) return std::to_wstring(*(ULONGLONG*)b);
    return (wchar_t*)b;
}
// The signed-in user's Pulse values: HKU\<sid> from the SYSTEM overlay, HKCU when run as the user (--render).
static std::wstring PulseStr(const wchar_t* name) {
    std::wstring sid = RegStr(HKEY_LOCAL_MACHINE, LW_HKLM, L"UserSid"), v;
    if (!sid.empty()) v = RegAny(HKEY_USERS, sid + L"\\Software\\Pulse", name);
    if (v.empty()) v = RegAny(HKEY_CURRENT_USER, L"Software\\Pulse", name);
    return v;
}

// The user's lock settings (tray). The lock screen runs as SYSTEM and reads them from the user's own registry
// (HKU\<sid>, live). Before they have signed in (boot) that isn't loaded, so the service keeps a copy in
// HKLM\SOFTWARE\LiveWall\User (MirrorUserSettings). --render (no service yet): HKCU.
static const wchar_t* USER_COPY = L"SOFTWARE\\LiveWall\\User";
static bool UserHiveLoaded(const std::wstring& sid) {
    HKEY k; if (RegOpenKeyExW(HKEY_USERS, sid.c_str(), 0, KEY_READ, &k) != ERROR_SUCCESS) return false;
    RegCloseKey(k); return true;
}
// LiveWall Settings previews changes before they're saved: it passes them to --render as LW_SET_<name>
// (empty = the setting removed, i.e. its default).
static const wchar_t* PreviewValue(const wchar_t* name) { return _wgetenv((std::wstring(L"LW_SET_") + name).c_str()); }
static DWORD UserSetting(const wchar_t* name, DWORD def) {
    if (const wchar_t* e = PreviewValue(name)) return *e ? DWORD(wcstoul(e, nullptr, 10)) : def;
    std::wstring sid = RegStr(HKEY_LOCAL_MACHINE, LW_HKLM, L"UserSid");
    if (sid.empty()) return RegDw(HKEY_CURRENT_USER, L"Software\\LiveWall", name, def);
    if (UserHiveLoaded(sid)) return RegDw(HKEY_USERS, sid + L"\\Software\\LiveWall", name, def);
    return RegDw(HKEY_LOCAL_MACHINE, USER_COPY, name, def);
}
static std::wstring UserStr(const wchar_t* name, const wchar_t* def) {
    if (const wchar_t* e = PreviewValue(name)) return *e ? std::wstring(e) : std::wstring(def);
    std::wstring sid = RegStr(HKEY_LOCAL_MACHINE, LW_HKLM, L"UserSid");
    if (sid.empty()) return RegStr(HKEY_CURRENT_USER, L"Software\\LiveWall", name, def);
    if (UserHiveLoaded(sid)) return RegStr(HKEY_USERS, sid + L"\\Software\\LiveWall", name, def);
    return RegStr(HKEY_LOCAL_MACHINE, USER_COPY, name, def);
}
static void MirrorUserSettings(const std::wstring& sid) {
    if (sid.empty() || !UserHiveLoaded(sid)) return;
    static const wchar_t* names[] = {L"ClockStyle", L"ClockColor", L"Widgets", L"WidgetsRight", L"DepthEffect", L"PauseOnBattery", L"WorkMode", L"ImageSlideMinutes", L"AnalogFace",
                                    L"ImageSlideMinutes2", L"ImageSlideMinutes3", L"ImageSlideMinutes4", L"WidgetRows", L"WidgetColorMode", L"WidgetColor",
                                    L"ClockFormat", L"Greeting", L"GreetingSize", L"WidgetsSide", L"WidgetBg", L"WidgetBgColor", L"CountdownIcon",
                                    L"WidgetBorder", L"WidgetBorderColor", L"ClockAnim", L"DrawPattern"};
    std::wstring uk = sid + L"\\Software\\LiveWall";
    for (auto n : names) {
        DWORD v = 0, sz = sizeof v;
        if (RegGetValueW(HKEY_USERS, uk.c_str(), n, RRF_RT_REG_DWORD, nullptr, &v, &sz) == ERROR_SUCCESS)
            RegSetKeyValueW(HKEY_LOCAL_MACHINE, USER_COPY, n, REG_DWORD, &v, sizeof v);
        else RegDeleteKeyValueW(HKEY_LOCAL_MACHINE, USER_COPY, n);   // not set: the default applies
    }
    // HomelabKey too: a read-only key to the same summary the lock screen already caches in HKLM
    for (auto n : {L"WidgetOrder", L"GitHubUser", L"GreetingName", L"WeatherLat", L"WeatherLon", L"WeatherCity", L"HomelabUrl", L"HomelabKey",
                   L"CountdownName", L"CountdownDate", L"CountdownFrom", L"ClockFont", L"GreetingFont"}) {
        std::wstring v = RegStr(HKEY_USERS, uk, n);
        if (!v.empty()) RegSetKeyValueW(HKEY_LOCAL_MACHINE, USER_COPY, n, REG_SZ, v.c_str(), DWORD((v.size() + 1) * 2));
        else RegDeleteKeyValueW(HKEY_LOCAL_MACHINE, USER_COPY, n);
    }
    std::wstring t = RegStr(HKEY_USERS, sid + L"\\Control Panel\\International", L"sShortTime");
    if (!t.empty()) RegSetKeyValueW(HKEY_LOCAL_MACHINE, USER_COPY, L"sShortTime", REG_SZ, t.c_str(), DWORD((t.size() + 1) * 2));
}
// The user's "Pause on battery" choice, read live (a parked overlay can run for hours after it was started).
static bool LockPob() { return UserSetting(L"PauseOnBattery", gL.pob) != 0; }

// Work mode (tray): the lock screen keeps its clock and widgets on the still frame, with no video loaded.
static bool OverlayWorkMode() { return UserSetting(L"WorkMode", 0) != 0; }

// Tray switch "Depth effect": the automatic mask only really understands outdoor scenes with sky, so the user can
// turn it off for a video where the cut looks wrong. HKU\<sid> from the SYSTEM overlay, HKCU for --render.
static bool DepthEnabled() { return UserSetting(L"DepthEffect", 1) != 0; }

// The tray's clock style, and whether the user's Windows shows a 24-hour clock (the SYSTEM overlay's own locale is
// not the user's).
static int ClockStyle() {
    DWORD v = UserSetting(L"ClockStyle", 0);
    if (const char* e = getenv("LW_STYLE")) v = DWORD(atoi(e));   // --render tests
    return int(std::min<DWORD>(v, 3));
}
// Tray "Lock clock colour": CLR_INVALID = match the wallpaper (tint), else a colour the user picked.
static COLORREF ClockColorSetting() { return UserSetting(L"ClockColor", CLR_INVALID); }
// Lock screen widgets before the ordered list (WidgetOrder): one bit each, calendar, weather, ai, music, battery, analog.
static DWORD WidgetMask() { return UserSetting(L"Widgets", 0x3F); }
// Tray "Lock screen widgets > Right side": the widget column on the right edge instead of the left.
static bool WidgetsRight() { return UserSetting(L"WidgetsRight", 0) != 0; }
static int WidgetSide() {   // 0 left, 1 right, 2 top, 3 bottom; before that setting existed, WidgetsRight
    const DWORD v = UserSetting(L"WidgetsSide", 99);
    return v <= 3 ? int(v) : WidgetsRight() ? 1 : 0;
}
static std::wstring UserShortTime() {   // LiveWall's 12/24-hour choice, else the user's Windows format
    switch (UserSetting(L"ClockFormat", 0)) { case 1: return L"h:mm tt"; case 2: return L"HH:mm"; }
    std::wstring sid = RegStr(HKEY_LOCAL_MACHINE, LW_HKLM, L"UserSid");
    if (sid.empty()) return RegStr(HKEY_CURRENT_USER, L"Control Panel\\International", L"sShortTime", L"HH:mm");
    if (UserHiveLoaded(sid)) return RegStr(HKEY_USERS, sid + L"\\Control Panel\\International", L"sShortTime", L"HH:mm");
    return RegStr(HKEY_LOCAL_MACHINE, USER_COPY, L"sShortTime", L"HH:mm");
}

struct LockInfo {
    bool wx = false; int temp = 0, code = 0, hi = 0, lo = 0, dCode[4]{}, dHi[4]{}, dLo[4]{};
    struct Row { std::wstring name; int pct, trend; std::wstring acct; int five = -1; long long fiveAt = 0, weekAt = 0; bool active = false; };   // trend: 1 ahead of pace, -1 behind
    std::vector<Row> ai;
    struct Dev { wchar_t glyph; int level; bool charging; };
    std::vector<Dev> dev;
    std::wstring song, artist;
};

// "Artist - Song" from the Spotify window title (it shows just "Spotify..." when paused).
static void NowPlaying(std::wstring& song, std::wstring& artist) {
    std::wstring t;
    auto cb = [](HWND h, LPARAM p) -> BOOL {
        wchar_t cls[64]; GetClassNameW(h, cls, 64);
        if (wcsncmp(cls, L"Chrome_WidgetWin_", 17)) return TRUE;
        DWORD pid = 0; GetWindowThreadProcessId(h, &pid);
        HANDLE pr = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid); if (!pr) return TRUE;
        wchar_t path[MAX_PATH]; DWORD n = MAX_PATH; bool sp = QueryFullProcessImageNameW(pr, 0, path, &n) && wcsstr(_wcslwr(path), L"\\spotify.exe");
        CloseHandle(pr);
        wchar_t title[256] = L""; if (sp) GetWindowTextW(h, title, 256);
        if (sp && wcsstr(title, L" - ")) { *(std::wstring*)p = title; return FALSE; }
        return TRUE;
    };
    if (HDESK d = OpenDesktopW(L"Default", 0, FALSE, DESKTOP_READOBJECTS | DESKTOP_ENUMERATE)) { EnumDesktopWindows(d, cb, (LPARAM)&t); CloseDesktop(d); }
    else EnumWindows(cb, (LPARAM)&t);
    size_t k = t.find(L" - ");
    if (k != std::wstring::npos) { artist = t.substr(0, k); song = t.substr(k + 3); }
}

static void GatherInfo(LockInfo& in) {
    std::wstring w = gWeatherLocal; if (w.empty()) w = RegStr(HKEY_LOCAL_MACHINE, LW_HKLM, L"Weather");   // --render: its own fresh reading
    if (swscanf(w.c_str(), L"%d,%d,%d,%d;%d,%d,%d;%d,%d,%d;%d,%d,%d;%d,%d,%d", &in.temp, &in.code, &in.hi, &in.lo,
                &in.dCode[0], &in.dHi[0], &in.dLo[0], &in.dCode[1], &in.dHi[1], &in.dLo[1], &in.dCode[2], &in.dHi[2], &in.dLo[2],
                &in.dCode[3], &in.dHi[3], &in.dLo[3]) == 16) in.wx = true;
    std::wstring a = gAILocal; if (a.empty()) a = RegStr(HKEY_LOCAL_MACHINE, LW_HKLM, L"AIRows");   // --render: its own fresh reading
    for (size_t p = 0; p < a.size();) {   // name \x1F pct \x1F trend \x1E ...
        size_t e = a.find(L'\x1E', p); if (e == std::wstring::npos) e = a.size();
        std::wstring r = a.substr(p, e - p); p = e + 1;
        size_t f1 = r.find(L'\x1F'), f2 = f1 == std::wstring::npos ? f1 : r.find(L'\x1F', f1 + 1);
        if (f2 == std::wstring::npos) continue;
        LockInfo::Row row{r.substr(0, f1), _wtoi(r.c_str() + f1 + 1), _wtoi(r.c_str() + f2 + 1)};
        std::vector<std::wstring> x;   // the newer fields, when there
        for (size_t q = r.find(L'\x1F', f2 + 1); q != std::wstring::npos;) { size_t q2 = r.find(L'\x1F', q + 1); x.push_back(r.substr(q + 1, q2 == std::wstring::npos ? std::wstring::npos : q2 - q - 1)); q = q2; }
        if (x.size() >= 5) { row.acct = x[0]; row.five = _wtoi(x[1].c_str()); row.fiveAt = _wtoi64(x[2].c_str()); row.weekAt = _wtoi64(x[3].c_str()); row.active = x[4] == L"1"; }
        else if (row.name.rfind(L"Claude ", 0) == 0) { row.acct = row.name.substr(7); row.name = L"Claude"; }
        in.ai.push_back(row);
    }
    std::wstring cx = PulseStr(L"CodexWeek"); if (!cx.empty()) in.ai.push_back({L"Codex", _wtoi(cx.c_str()), 0});
    if (in.ai.size() > 3) in.ai.resize(3);
    SYSTEM_POWER_STATUS ps;
    if (GetSystemPowerStatus(&ps) && ps.BatteryLifePercent <= 100) in.dev.push_back({0xE7F8, ps.BatteryLifePercent, ps.ACLineStatus == 1});
    std::wstring d = PulseStr(L"Devices");   // name|level|kind|charging;...
    if (const wchar_t* e = _wgetenv(L"LW_DEVICES")) d = e;   // --render tests
    for (size_t p = 0; p < d.size() && in.dev.size() < 4;) {
        size_t e = d.find(L';', p); if (e == std::wstring::npos) e = d.size();
        std::wstring r = d.substr(p, e - p); p = e + 1;
        size_t b1 = r.find(L'|'), b2 = b1 == std::wstring::npos ? b1 : r.find(L'|', b1 + 1), b3 = b2 == std::wstring::npos ? b2 : r.find(L'|', b2 + 1);
        if (b3 == std::wstring::npos) continue;
        std::wstring kind = r.substr(b2 + 1, b3 - b2 - 1);
        wchar_t g = kind == L"phone" ? 0xE8EA : kind == L"mouse" ? 0xE962 : kind == L"keyboard" ? 0xE765 : (kind == L"earbuds" || kind == L"headphones" || kind == L"headset") ? 0xE7F6 : 0xE772;
        in.dev.push_back({g, _wtoi(r.c_str() + b1 + 1), r.substr(b3 + 1) == L"1"});
    }
    NowPlaying(in.song, in.artist);
}

// ---------- weather: Open-Meteo (same source as the Pulse widget), cached 30 min ----------
static std::string HttpGet(const wchar_t* host, const std::wstring& path) {
    std::string body;
    HINTERNET s = WinHttpOpen(L"LiveWall", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!s) return body;
    WinHttpSetTimeouts(s, 5000, 5000, 5000, 8000);
    if (HINTERNET c = WinHttpConnect(s, host, INTERNET_DEFAULT_HTTPS_PORT, 0)) {
        if (HINTERNET r = WinHttpOpenRequest(c, L"GET", path.c_str(), nullptr, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE)) {
            if (WinHttpSendRequest(r, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) && WinHttpReceiveResponse(r, nullptr)) {
                char buf[8192]; DWORD n = 0;
                while (WinHttpReadData(r, buf, sizeof buf, &n) && n) body.append(buf, n);
            }
            WinHttpCloseHandle(r);
        }
        WinHttpCloseHandle(c);
    }
    WinHttpCloseHandle(s);
    return body;
}
static size_t JsonKey(const std::string& js, const char* key, size_t from) {   // position of the value after "key":
    size_t p = js.find(std::string("\"") + key + "\"", from);
    if (p == std::string::npos) return p;
    p += strlen(key) + 2;
    while (p < js.size() && (js[p] == ' ' || js[p] == ':')) p++;
    return p;
}
static std::vector<double> JsonNums(const std::string& js, const char* key, size_t from) {   // "key": n  or  "key": [n, n, ...]
    std::vector<double> v; size_t p = JsonKey(js, key, from);
    if (p == std::string::npos) return v;
    bool arr = js[p] == '['; if (arr) p++;
    const char* s = js.c_str();
    while (p < js.size()) {
        while (js[p] == ' ') p++;
        char* e; double d = strtod(s + p, &e);
        if (e == s + p) break;
        v.push_back(d); p = e - s;
        if (!arr || p >= js.size() || js[p] != ',') break;
        p++;
    }
    return v;
}
// Where the weather is for: the place chosen in LiveWall Settings, else the Pulse desktop widgets' location.
static bool WeatherPlace(std::wstring& lat, std::wstring& lon) {
    lat = UserStr(L"WeatherLat", L""); lon = UserStr(L"WeatherLon", L"");
    if (lat.empty() || lon.empty()) { lat = PulseStr(L"Lat"); lon = PulseStr(L"Lon"); }
    for (const auto* v : {&lat, &lon}) for (wchar_t c : *v) if (!iswdigit(c) && c != L'.' && c != L'-') return false;   // numbers only go in the URL
    return !lat.empty() && !lon.empty();
}
static bool WeatherStale() {   // older than 30 minutes, or for another place
    std::wstring at = RegStr(HKEY_LOCAL_MACHINE, LW_HKLM, L"WeatherAt"), lat, lon;
    if (WeatherPlace(lat, lon) && RegStr(HKEY_LOCAL_MACHINE, LW_HKLM, L"WeatherFor") != lat + L"," + lon) return true;
    return gWeatherLocal.empty() && (at.empty() || time(nullptr) - _wtoi64(at.c_str()) > 1800);
}
static bool WeatherFetch() {
    std::wstring lat, lon;
    if (!WeatherPlace(lat, lon)) return false;
    std::string js = HttpGet(L"api.open-meteo.com", L"/v1/forecast?latitude=" + lat + L"&longitude=" + lon +
        L"&current=temperature_2m,weather_code&daily=weather_code,temperature_2m_max,temperature_2m_min&timezone=auto&forecast_days=5");
    size_t cur = js.find("\"current\":{"), day = js.find("\"daily\":{");
    if (cur == std::string::npos || day == std::string::npos) { Log(L"weather: no data (%u bytes)", (unsigned)js.size()); return false; }
    auto t = JsonNums(js, "temperature_2m", cur), c = JsonNums(js, "weather_code", cur);
    auto dc = JsonNums(js, "weather_code", day), hi = JsonNums(js, "temperature_2m_max", day), lo = JsonNums(js, "temperature_2m_min", day);
    if (t.empty() || c.empty() || dc.size() < 5 || hi.size() < 5 || lo.size() < 5) return false;
    wchar_t buf[256]; int n = swprintf(buf, 256, L"%d,%d,%d,%d", int(lround(t[0])), int(c[0]), int(lround(hi[0])), int(lround(lo[0])));
    for (int i = 1; i < 5; i++) n += swprintf(buf + n, 256 - n, L";%d,%d,%d", int(dc[i]), int(lround(hi[i])), int(lround(lo[i])));
    std::wstring at = std::to_wstring(time(nullptr));
    if (RegSetKeyValueW(HKEY_LOCAL_MACHINE, LW_HKLM, L"Weather", REG_SZ, buf, DWORD((wcslen(buf) + 1) * 2)) != ERROR_SUCCESS) gWeatherLocal = buf;
    else {
        RegSetKeyValueW(HKEY_LOCAL_MACHINE, LW_HKLM, L"WeatherAt", REG_SZ, at.c_str(), DWORD((at.size() + 1) * 2));
        const std::wstring place = lat + L"," + lon;
        RegSetKeyValueW(HKEY_LOCAL_MACHINE, LW_HKLM, L"WeatherFor", REG_SZ, place.c_str(), DWORD((place.size() + 1) * 2));
    }
    return true;
}
// ---------- GitHub: the last 13 weeks of public contributions (the profile's calendar page, as the Pulse card), 1 h ----------
static std::wstring gGitHubLocal;
struct GitHubInfo { bool ok = false; std::wstring levels; int weeks = 0, sum = 0, best = 0, year = 0, repos = -1; };   // sum, best: the last 13 weeks   // levels[day * weeks + week]
static bool GitHubStale() {
    std::wstring at = RegStr(HKEY_LOCAL_MACHINE, LW_HKLM, L"GitHubAt");
    return gGitHubLocal.empty() && (at.empty() || time(nullptr) - _wtoi64(at.c_str()) > 3600);
}
static bool GitHubFetch() {
    std::wstring user = UserStr(L"GitHubUser", L"");
    for (wchar_t c : user) if (!iswalnum(c) && c != L'-') return false;   // a GitHub login, nothing else goes into the URL
    if (user.empty()) return false;
    std::string h = HttpGet(L"github.com", L"/users/" + user + L"/contributions");
    // days: <td ... data-date="2026-12-05" id="contribution-day-component-ROW-COL" data-level="0..4">, counts in
    // <tool-tip for="contribution-day-component-ROW-COL">N contributions on ...</tool-tip>
    auto attr = [](const std::string& tag, const char* name) {
        size_t p = tag.find(std::string(name) + "=\""); if (p == std::string::npos) return std::string();
        p += strlen(name) + 2; return tag.substr(p, tag.find('"', p) - p);
    };
    std::map<std::string, int> count;
    for (size_t p = 0; (p = h.find("<tool-tip", p)) != std::string::npos; p++) {
        size_t e = h.find('>', p), c = h.find("</tool-tip>", e); if (e == std::string::npos || c == std::string::npos) break;
        std::string forId = attr(h.substr(p, e - p), "for"), text = h.substr(e + 1, c - e - 1);
        count[forId] = isdigit((unsigned char)text[0]) ? atoi(text.c_str()) : 0;
    }
    struct Day { int r, c, lv; std::string id; }; std::vector<Day> days; int maxC = -1;
    for (size_t p = 0; (p = h.find("<td", p)) != std::string::npos; p++) {
        size_t e = h.find('>', p); if (e == std::string::npos) break;
        std::string tag = h.substr(p, e - p), id = attr(tag, "id"), lv = attr(tag, "data-level");
        int r, c; if (lv.empty() || sscanf(id.c_str(), "contribution-day-component-%d-%d", &r, &c) != 2) continue;
        days.push_back({r, c, atoi(lv.c_str()), id}); maxC = std::max(maxC, c);
    }
    if (days.empty()) { Log(L"github: no calendar for %ls (%u bytes)", user.c_str(), (unsigned)h.size()); return false; }
    const int NW = maxC + 1;   // weeks, oldest first (about 53: the last year)
    std::wstring levels(size_t(7) * NW, L' '); int sum = 0, best = 0;
    for (auto& d : days) {
        int col = d.c; if (col < 0 || d.r < 0 || d.r > 6) continue;
        levels[size_t(d.r) * NW + col] = wchar_t(L'0' + std::clamp(d.lv, 0, 4));
        int n = count.count(d.id) ? count[d.id] : 0; if (col >= NW - 13) { sum += n; best = std::max(best, n); }
    }
    int year = 0; size_t y = h.find("in the last year");
    if (y != std::string::npos) { size_t q = h.rfind("contribution", y); size_t s0 = h.find_last_of("0123456789", q);
        if (s0 != std::string::npos) { size_t s1 = s0; while (s1 > 0 && (isdigit((unsigned char)h[s1 - 1]) || h[s1 - 1] == ',')) s1--;
            std::string num; for (size_t i = s1; i <= s0; i++) if (h[i] != ',') num += h[i]; year = atoi(num.c_str()); } }
    int repos = -1; std::string u = HttpGet(L"api.github.com", L"/users/" + user);
    size_t rp = u.find("\"public_repos\":"); if (rp != std::string::npos) repos = atoi(u.c_str() + rp + 15);
    std::wstring v = levels + L"|" + std::to_wstring(sum) + L"|" + std::to_wstring(best) + L"|" + std::to_wstring(year) + L"|" + std::to_wstring(repos);
    std::wstring at = std::to_wstring(time(nullptr));
    if (RegSetKeyValueW(HKEY_LOCAL_MACHINE, LW_HKLM, L"GitHub", REG_SZ, v.c_str(), DWORD((v.size() + 1) * 2)) != ERROR_SUCCESS) gGitHubLocal = v;
    else RegSetKeyValueW(HKEY_LOCAL_MACHINE, LW_HKLM, L"GitHubAt", REG_SZ, at.c_str(), DWORD((at.size() + 1) * 2));
    return true;
}
static GitHubInfo GitHubData() {
    GitHubInfo g; std::wstring v = gGitHubLocal; if (v.empty()) v = RegStr(HKEY_LOCAL_MACHINE, LW_HKLM, L"GitHub");
    size_t bar = v.find(L'|');   // levels (7 rows x weeks), then |sum|best|year
    if (bar == std::wstring::npos || bar < 7 * 8 || bar % 7 || UserStr(L"GitHubUser", L"").empty()) return g;
    g.levels = v.substr(0, bar); g.weeks = int(bar / 7);
    swscanf(v.c_str() + bar, L"|%d|%d|%d|%d", &g.sum, &g.best, &g.year, &g.repos);
    g.ok = true; return g;
}

// ---------- Homelab: the home server's summary from the homelab dashboard (read-only widget key), every 2 min ----------
// HTTP inside the Tailscale network, or HTTPS on a public address (Cloudflare Tunnel, with a Bypass for /api/widget);
// the key goes in an Authorization header.
static std::wstring gHomelabLocal;
struct HomelabInfo { bool set = false, have = false, down = false, nokey = false, ok = false;
                     int appsUp = 0, appsTotal = 0, sessions = 0, freeMb = 0, totalMb = 0, usedPct = 0, tempC = 0, diskPct = 0, attention = 0;
                     std::wstring status, backup, alert, uptime;
                     std::vector<std::pair<std::wstring, std::wstring>> apps;   // name, state (running / unhealthy / stopped)
                     std::vector<std::pair<std::wstring, std::wstring>> alerts; }; // text ("!" first: needs attention), how long ago
static bool HomelabTarget(std::wstring& host, INTERNET_PORT& port, std::wstring& key, bool& secure) {   // "http(s)://name[:port]" and a key, checked
    std::wstring url = UserStr(L"HomelabUrl", L""); key = UserStr(L"HomelabKey", L"");
    secure = url.rfind(L"https://", 0) == 0;
    if (secure) url = url.substr(8); else if (url.rfind(L"http://", 0) == 0) url = url.substr(7);
    while (!url.empty() && url.back() == L'/') url.pop_back();
    size_t c = url.find(L':'); host = url.substr(0, c); port = secure ? 443 : 80;
    if (c != std::wstring::npos) { port = INTERNET_PORT(_wtoi(url.c_str() + c + 1)); if (!port) return false; }
    for (wchar_t ch : host) if (!iswalnum(ch) && ch != L'.' && ch != L'-') return false;   // a host name or address, nothing else
    for (wchar_t ch : key) if (!iswalnum(ch) && ch != L'.' && ch != L'_' && ch != L'-') return false;
    return !host.empty() && !key.empty();
}
static std::string HttpGetPlain(const std::wstring& host, INTERNET_PORT port, bool secure, const std::wstring& path, const std::wstring& header, bool& reached) {
    std::string body; reached = false;
    HINTERNET s = WinHttpOpen(L"LiveWall", WINHTTP_ACCESS_TYPE_NO_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!s) return body;
    WinHttpSetTimeouts(s, 5000, 5000, 5000, 8000);
    if (HINTERNET c = WinHttpConnect(s, host.c_str(), port, 0)) {
        if (HINTERNET r = WinHttpOpenRequest(c, L"GET", path.c_str(), nullptr, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, secure ? WINHTTP_FLAG_SECURE : 0)) {
            if (WinHttpSendRequest(r, header.c_str(), DWORD(-1L), WINHTTP_NO_REQUEST_DATA, 0, 0, 0) && WinHttpReceiveResponse(r, nullptr)) {
                reached = true;
                char buf[8192]; DWORD n = 0;
                while (WinHttpReadData(r, buf, sizeof buf, &n) && n) body.append(buf, n);
            }
            WinHttpCloseHandle(r);
        }
        WinHttpCloseHandle(c);
    }
    WinHttpCloseHandle(s);
    return body;
}
static std::wstring JsonText(const std::string& js, const char* key) {   // "key":"text" (simple escapes), as UTF-16; '|' kept out
    size_t p = JsonKey(js, key, 0); std::string v;
    if (p == std::string::npos || js[p] != '"') return L"";
    for (p++; p < js.size() && js[p] != '"'; p++) {
        if (js[p] == '\\' && p + 1 < js.size()) { p++; if (js[p] == 'u') { p += 4; v += '?'; continue; } }
        v += js[p] == '|' ? '/' : js[p];
    }
    int n = MultiByteToWideChar(CP_UTF8, 0, v.data(), int(v.size()), nullptr, 0);
    std::wstring w(size_t(n), L' '); MultiByteToWideChar(CP_UTF8, 0, v.data(), int(v.size()), w.data(), n);
    return w;
}
static bool HomelabStale() {
    std::wstring at = RegStr(HKEY_LOCAL_MACHINE, LW_HKLM, L"HomelabAt");
    return gHomelabLocal.empty() && (at.empty() || time(nullptr) - _wtoi64(at.c_str()) > 120);
}
static bool HomelabFetch() {
    std::wstring host, key; INTERNET_PORT port; bool secure;
    if (!HomelabTarget(host, port, key, secure)) return false;
    bool reached; std::string js = HttpGetPlain(host, port, secure, L"/api/widget", L"Authorization: Bearer " + key, reached);
    std::wstring v;
    if (!reached) v = L"down";                                          // no answer: the Pi, Tailscale or the dashboard is down
    else if (js.find("\"status\":") == std::string::npos) v = L"nokey"; // an answer, but not the summary: the key is wrong or expired
    else {
        auto num = [&](const char* k) { auto n = JsonNums(js, k, 0); return std::to_wstring(n.empty() ? 0 : int(lround(n[0]))); };
        const bool ok = js.find("\"ok\":true") != std::string::npos;
        v = L"ok|" + JsonText(js, "status") + L"|" + (ok ? L"1" : L"0") + L"|" + num("appsUp") + L"|" + num("appsTotal") + L"|" + num("sessions") +
            L"|" + num("freeMb") + L"|" + num("totalMb") + L"|" + num("usedPct") + L"|" + num("tempC") + L"|" + num("diskUsedPct") +
            L"|" + JsonText(js, "backupAgo") + L"|" + num("attention") + L"|" + JsonText(js, "alert") +
            L"|" + JsonText(js, "uptime") + L"|" + JsonText(js, "apps") + L"|" + JsonText(js, "alerts");
    }
    if (v != L"ok" && v.rfind(L"ok|", 0) != 0) Log(L"homelab: %ls", v.c_str());
    std::wstring at = std::to_wstring(time(nullptr));
    if (RegSetKeyValueW(HKEY_LOCAL_MACHINE, LW_HKLM, L"Homelab", REG_SZ, v.c_str(), DWORD((v.size() + 1) * 2)) != ERROR_SUCCESS) gHomelabLocal = v;
    else RegSetKeyValueW(HKEY_LOCAL_MACHINE, LW_HKLM, L"HomelabAt", REG_SZ, at.c_str(), DWORD((at.size() + 1) * 2));
    return true;
}
static HomelabInfo HomelabData() {
    HomelabInfo h; std::wstring host, key; INTERNET_PORT port; bool secure;
    h.set = HomelabTarget(host, port, key, secure);
    if (!h.set) return h;
    std::wstring v = gHomelabLocal; if (v.empty()) v = RegStr(HKEY_LOCAL_MACHINE, LW_HKLM, L"Homelab");
    if (v == L"down") { h.down = true; return h; }
    if (v == L"nokey") { h.nokey = true; return h; }
    std::vector<std::wstring> f;
    for (size_t q = 0;;) { size_t c = v.find(L'|', q); f.push_back(v.substr(q, c == std::wstring::npos ? std::wstring::npos : c - q)); if (c == std::wstring::npos) break; q = c + 1; }
    if (f.size() < 14 || f[0] != L"ok") return h;
    h.have = true; h.status = f[1]; h.ok = f[2] == L"1"; h.appsUp = _wtoi(f[3].c_str()); h.appsTotal = _wtoi(f[4].c_str());
    h.sessions = _wtoi(f[5].c_str()); h.freeMb = _wtoi(f[6].c_str()); h.totalMb = _wtoi(f[7].c_str()); h.usedPct = _wtoi(f[8].c_str());
    h.tempC = _wtoi(f[9].c_str()); h.diskPct = _wtoi(f[10].c_str()); h.backup = f[11]; h.attention = _wtoi(f[12].c_str()); h.alert = f[13];
    auto pairs = [](const std::wstring& list) {   // "a=b;c=d" -> {a, b}, {c, d}
        std::vector<std::pair<std::wstring, std::wstring>> out;
        for (size_t q = 0; q < list.size();) {
            size_t e = list.find(L';', q); if (e == std::wstring::npos) e = list.size();
            std::wstring it = list.substr(q, e - q); q = e + 1;
            size_t eq = it.rfind(L'='); if (eq != std::wstring::npos) out.push_back({it.substr(0, eq), it.substr(eq + 1)});
        }
        return out;
    };
    if (f.size() >= 17) { h.uptime = f[14]; h.apps = pairs(f[15]); h.alerts = pairs(f[16]); }
    // apps that aren't running first, so the five rows never hide one behind "+N more"
    std::stable_partition(h.apps.begin(), h.apps.end(), [](const auto& a) { return a.second != L"running"; });
    return h;
}

static const wchar_t* WeatherGlyph(int code) {   // WMO code -> Segoe UI Symbol
    if (code == 0) return L"\x2600";                          // sun
    if (code <= 2) return L"\x26C5";                          // sun behind cloud
    if (code == 3 || code == 45 || code == 48) return L"\x2601";
    if ((code >= 71 && code <= 77) || code == 85 || code == 86) return L"\x2744";
    if (code >= 95) return L"\x26C8";                         // thunder
    return L"\x2602";                                         // drizzle / rain / showers
}

static const wchar_t* WeatherText(int code) {   // WMO code -> a word or two
    if (code == 0) return L"Clear";
    if (code <= 2) return L"Partly cloudy";
    if (code == 3) return L"Cloudy";
    if (code == 45 || code == 48) return L"Fog";
    if ((code >= 71 && code <= 77) || code == 85 || code == 86) return L"Snow";
    if (code >= 95) return L"Thunderstorm";
    if (code >= 51 && code <= 57) return L"Drizzle";
    return L"Rain";
}

// ---------- AI limits: Claude accounts from cswap (run as the user by the service) ----------
// "2026-12-06T05:10:00.27+05:30" -> Unix time; 0 when unreadable
static long long IsoEpoch(const std::string& s) {
    int Y, M, D, h, mi, sec; if (sscanf(s.c_str(), "%d-%d-%dT%d:%d:%d", &Y, &M, &D, &h, &mi, &sec) != 6) return 0;
    tm t{}; t.tm_year = Y - 1900; t.tm_mon = M - 1; t.tm_mday = D; t.tm_hour = h; t.tm_min = mi; t.tm_sec = sec;
    long long e = _mkgmtime(&t); if (e < 0) return 0;
    size_t z = s.find_first_of("Z+-", 19);   // the zone, after the seconds
    if (z != std::string::npos && s[z] != 'Z') { int oh = 0, om = 0; sscanf(s.c_str() + z + 1, "%d:%d", &oh, &om); e -= (s[z] == '-' ? -1 : 1) * (oh * 3600LL + om * 60); }
    return e;
}
static std::wstring AiRowsFromCswap(const std::string& js) {
    std::wstring rows;
    for (size_t p = JsonKey(js, "email", 0); p != std::string::npos; ) {
        size_t next = JsonKey(js, "email", p);
        size_t q = js.find('"', p + 1); std::string email = js.substr(p + 1, q == std::string::npos ? 0 : q - p - 1);
        std::wstring acct;   // "binoli.shah@..." -> "binoli.shah", as the Pulse card shows it
        for (char ch : email) { if (ch == '@') break; acct += wchar_t((unsigned char)ch); }
        auto in = [&](size_t k) { return k != std::string::npos && (next == std::string::npos || k < next); };
        auto str = [&](size_t k) { size_t e = js.find('"', k + 1); return in(k) && e != std::string::npos ? js.substr(k + 1, e - k - 1) : std::string(); };
        size_t act = JsonKey(js, "active", p), fh = JsonKey(js, "fiveHour", p), sev = JsonKey(js, "sevenDay", p);
        if (in(sev)) {
            auto pct = JsonNums(js, "pct", sev);
            size_t ah = JsonKey(js, "aheadOfPace", sev);
            int trend = in(ah) ? (js.compare(ah, 4, "true") ? -1 : 1) : 0;
            int five = -1; long long fiveAt = 0;
            if (in(fh)) { auto fp = JsonNums(js, "pct", fh); if (!fp.empty()) five = int(lround(fp[0])); fiveAt = IsoEpoch(str(JsonKey(js, "resetsAt", fh))); }
            long long weekAt = IsoEpoch(str(JsonKey(js, "resetsAt", sev)));
            // Claude \x1F week % \x1F pace \x1F account \x1F 5-hour % \x1F its reset \x1F week reset \x1F active
            if (!pct.empty()) rows += L"Claude\x1F" + std::to_wstring(int(lround(pct[0]))) + L"\x1F" + std::to_wstring(trend) + L"\x1F" + acct + L"\x1F" +
                                      std::to_wstring(five) + L"\x1F" + std::to_wstring(fiveAt) + L"\x1F" + std::to_wstring(weekAt) + L"\x1F" +
                                      (in(act) && !js.compare(act, 4, "true") ? L"1" : L"0") + L"\x1E";
        }
        p = next;
    }
    return rows;
}

// Run a console program hidden and return what it prints. With a token it runs as that user (the SYSTEM
// service uses this for cswap, which reads the user's own Claude logins); without, as the caller.
static std::string RunCapture(HANDLE userTok, std::wstring cmd) {
    SECURITY_ATTRIBUTES sa{sizeof sa, nullptr, TRUE}; HANDLE rd = nullptr, wr = nullptr;
    if (!CreatePipe(&rd, &wr, &sa, 0)) return "";
    SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);
    STARTUPINFOW si{sizeof si}; si.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW; si.wShowWindow = SW_HIDE;
    si.hStdOutput = wr; si.hStdError = wr; si.lpDesktop = (LPWSTR)L"winsta0\\default";
    PROCESS_INFORMATION pi{}; void* env = nullptr; BOOL ok;
    if (userTok) {
        CreateEnvironmentBlock(&env, userTok, FALSE);
        ok = CreateProcessAsUserW(userTok, nullptr, &cmd[0], nullptr, nullptr, TRUE, CREATE_NO_WINDOW | CREATE_UNICODE_ENVIRONMENT, env, nullptr, &si, &pi);
    } else ok = CreateProcessW(nullptr, &cmd[0], nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi);
    CloseHandle(wr);
    std::string out;
    if (ok) {
        char buf[4096]; DWORD n;
        while (ReadFile(rd, buf, sizeof buf, &n, nullptr) && n) out.append(buf, n);
        WaitForSingleObject(pi.hProcess, 10000); CloseHandle(pi.hThread); CloseHandle(pi.hProcess);
    }
    CloseHandle(rd); if (env) DestroyEnvironmentBlock(env);
    return out;
}

static std::wstring MaskFor(const std::wstring& still) {   // lock3.jpg -> lock3-mask.png
    size_t dot = still.find_last_of(L'.');
    return (dot == std::wstring::npos ? still : still.substr(0, dot)) + L"-mask.png";
}
static void LoadDepth(const std::wstring& png, int W, int H) {   // building mask scaled to the screen
    gL.depth.clear();
    if (png.empty() || GetFileAttributesW(png.c_str()) == INVALID_FILE_ATTRIBUTES) return;
    Gdiplus::Bitmap src(png.c_str());
    if (src.GetLastStatus() != Gdiplus::Ok) return;
    Dib d(W, H);
    { Gdiplus::Graphics g(d.dc); g.SetInterpolationMode(Gdiplus::InterpolationModeHighQualityBilinear); g.DrawImage(&src, 0, 0, W, H); }
    gL.depth.resize(size_t(W) * H);
    for (size_t i = 0; i < gL.depth.size(); i++) gL.depth[i] = uint8_t(d.px[i] >> 8);
}

// How a digit grows taller (clock styles with stretch > 1): only at heights crossed by upright or slanted strokes, so
// horizontal strokes (the bar of a 4, the middle of a 3) and the curved tops and bottoms keep their shape and weight,
// and a "0" becomes a stadium with long straight sides. Returns the extra height (in cap heights) reached at each
// height 0..1 of the digit (NB+1 steps); total growth is the same for every digit, so they all end at one height.
static std::vector<float> GrowProfile(HDC dc, wchar_t ch, double capPx, double stemPx, double total) {
    const int NB = 200; std::vector<float> w(NB, 0.f), out(NB + 1, 0.f);
    GLYPHMETRICS gm; MAT2 id{{0, 1}, {0, 0}, {0, 0}, {0, 1}};
    DWORD n = GetGlyphOutlineW(dc, ch, GGO_GRAY8_BITMAP, &gm, 0, nullptr, &id);
    if (n != GDI_ERROR && n > 0 && capPx > 0) {
        std::vector<BYTE> bm(n); GetGlyphOutlineW(dc, ch, GGO_GRAY8_BITMAP, &gm, n, bm.data(), &id);
        const int pitch = (gm.gmBlackBoxX + 3) & ~3, R = int(gm.gmBlackBoxY);
        std::vector<int> L(R, -1), Rt(R, -1), widest(R, 0);   // outer edges and widest ink run of each row
        for (int r = 0; r < R; r++) {
            int run = 0;
            for (UINT x = 0; x <= gm.gmBlackBoxX; x++) {
                bool on = x < gm.gmBlackBoxX && bm[r * pitch + x] > 32;
                if (on) { if (L[r] < 0) L[r] = int(x); Rt[r] = int(x); run++; } else { widest[r] = std::max(widest[r], run); run = 0; }
            }
        }
        for (int r = 2; r + 2 < R; r++) {
            double t = (gm.gmptGlyphOrigin.y - r - 0.5) / capPx; if (t < 0.07 || t > 0.93) continue;
            if (L[r] < 0 || L[r - 2] < 0 || L[r + 2] < 0 || widest[r] > 1.45 * stemPx) continue;   // no ink, or a horizontal stroke
            // Grow most where the outline runs straight up (the sides of a 0), less where it slants (the flag of a 1)
            auto upright = [](double slope) { return std::clamp((0.5 - slope) / 0.4, 0.0, 1.0); };
            double v = (upright(abs(L[r + 2] - L[r - 2]) / 4.0) + upright(abs(Rt[r + 2] - Rt[r - 2]) / 4.0)) / 2;
            float& cell = w[std::min(NB - 1, int(t * NB))]; cell = std::max(cell, float(std::max(0.15, v * v)));
        }
    }
    std::vector<float> sm(NB, 0.f);   // soften the edges of each band a little: no kinks where a curve meets one
    for (int i = 0; i < NB; i++) { float a = 0; int c = 0; for (int d = -3; d <= 3; d++) if (i + d >= 0 && i + d < NB) { a += w[i + d]; c++; } sm[i] = a / c; }
    float sum = 0; for (float v : sm) sum += v;
    if (sum <= 0) { for (int i = 0; i < NB; i++) sm[i] = 1; sum = float(NB); }   // nothing upright: grow evenly
    for (int i = 0; i < NB; i++) out[i + 1] = out[i] + float(total) * sm[i] / sum;
    return out;
}

// A rounded rectangle with Apple-style continuous corners (the iOS 7 curve: each corner spans 1.52866 radii), the
// same shape as the Pulse desktop widgets (Squircle.lua).
static void Squircle(Gdiplus::GraphicsPath& p, const Gdiplus::RectF& rc, float r) {
    using Gdiplus::PointF;
    r = std::min(r, std::min(rc.Width, rc.Height) / 2 / 1.52866483f);
    struct Seg { bool curve; float a[6]; };
    static const Seg C[] = {
        {false, {1.52866483f, 0}},
        {true, {0.66993427f, 0.06549600f, 1.08849296f, 0, 0.86840694f, 0}},
        {false, {0.63149399f, 0.07491100f}},
        {true, {0.07491100f, 0.63149399f, 0.37282392f, 0.16905899f, 0.16905899f, 0.37282392f}},
        {false, {0.06549600f, 0.66993427f}},
        {true, {0, 1.52866483f, 0, 0.86840694f, 0, 1.08849296f}},
    };
    const float L = rc.X, T = rc.Y, R = rc.X + rc.Width, B = rc.Y + rc.Height;
    const float corners[4][6] = {{R, T, 1, 0, 0, 1}, {R, B, 0, 1, -1, 0}, {L, B, -1, 0, 0, -1}, {L, T, 0, -1, 1, 0}};
    auto pt = [&](const float* c, float a, float b) { return PointF(c[0] - a * r * c[2] + b * r * c[4], c[1] - a * r * c[3] + b * r * c[5]); };
    PointF cur(L + 1.52866483f * r, T);
    for (auto& c : corners)
        for (auto& sg : C) {
            if (!sg.curve) { PointF n = pt(c, sg.a[0], sg.a[1]); p.AddLine(cur, n); cur = n; }
            else { PointF e = pt(c, sg.a[0], sg.a[1]), c1 = pt(c, sg.a[2], sg.a[3]), c2 = pt(c, sg.a[4], sg.a[5]); p.AddBezier(cur, c1, c2, e); cur = e; }
        }
    p.CloseFigure();
}

// The user's font for the clock or the greeting (LiveWall Settings: ClockFont, GreetingFont), if Windows has it, else
// def. Fonts installed for one user only are invisible to SYSTEM (the lock screen): they're loaded privately, once.
static std::wstring ChosenFont(const wchar_t* setting, const std::wstring& def) {
    const std::wstring f = UserStr(setting, L"");
    if (f.empty() || f.size() >= LF_FACESIZE) return def;
    if (FontExists(f.c_str())) return f;
    static bool loaded;
    if (loaded || gL.profile.empty()) return def;
    loaded = true;
    const std::wstring dir = gL.profile + L"\\AppData\\Local\\Microsoft\\Windows\\Fonts\\";
    WIN32_FIND_DATAW fd; HANDLE h = FindFirstFileW((dir + L"*").c_str(), &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            const wchar_t* ext = wcsrchr(fd.cFileName, L'.');
            if (!(fd.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) && ext &&
                (!_wcsicmp(ext, L".ttf") || !_wcsicmp(ext, L".otf") || !_wcsicmp(ext, L".ttc")))
                AddFontResourceExW((dir + fd.cFileName).c_str(), FR_PRIVATE, nullptr);
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }
    return FontExists(f.c_str()) ? f : def;
}

// The big clock as last drawn, for its animations (LiveWall Settings: ClockAnim). Filled only when asked (gWantClk),
// so the parked overlay keeps none of it.
struct ClockShape {
    std::wstring digs;                                                 // "1141"
    std::vector<RECT> cells;                                           // each digit's box, screen pixels
    std::vector<std::vector<std::vector<Gdiplus::PointF>>> figs;       // each digit's outline, flattened: its figures
    std::vector<uint32_t> base; int baseY0 = 0, baseY1 = 0;            // the picture before the digits went on (full rows)
    COLORREF col = 0; int top = 0, capH = 0;
};
static ClockShape gClk; static bool gWantClk;
static int gMinuteShift;   // draw the clock this many minutes off (the flip's demo in the preview)

// ---------- drawing ----------
static void DrawOverlay(Dib& out) {
    using namespace Gdiplus;
    const int W = out.w, H = out.h;
    const double k = H / 1080.0;   // layout units: a 1080-tall screen
    auto K = [&](double v) { return int(lround(v * k)); };
    out.Clear();
    LockInfo in; GatherInfo(in);
    SYSTEMTIME st; GetLocalTime(&st);
    if (const char* ft = getenv("LW_TIME")) { st.wHour = WORD(atoi(ft) / 100); st.wMinute = WORD(atoi(ft) % 100); }   // --render tests: HHMM
    if (gMinuteShift) {
        FILETIME ft; SystemTimeToFileTime(&st, &ft);
        ULARGE_INTEGER u{{ft.dwLowDateTime, ft.dwHighDateTime}}; u.QuadPart += ULONGLONG(LONGLONG(gMinuteShift) * 600000000LL);
        ft = {u.LowPart, u.HighPart}; FileTimeToSystemTime(&ft, &st);
    }
    Dib m(W, H); SetBkMode(m.dc, TRANSPARENT); SetTextColor(m.dc, RGB(255, 255, 255));
    // ---------- widget layout: the user's widgets in the user's order (LiveWall Settings). A column that runs out of
    // height continues in a second one beside it. Layout units (a 1080-tall screen). ----------
    enum { W_CAL, W_WX, W_AI, W_MUSIC, W_BATT, W_ANALOG, W_GITHUB, W_IMAGE, W_IMAGE2, W_IMAGE3, W_IMAGE4, W_QUOTE, W_HOMELAB, W_COUNTDOWN, W_COUNT };
    static const wchar_t* wNames[W_COUNT] = {L"calendar", L"weather", L"ai", L"music", L"battery", L"analog", L"github", L"image", L"image2", L"image3", L"image4", L"quote", L"homelab", L"countdown"};
    auto isImage = [](int id) { return id >= W_IMAGE && id <= W_IMAGE4; };
    struct Want { int id, cw, rh, rgb = -1; };   // a shown widget, its size in grid cells (columns x rows), its own colour (0xRRGGBB)
    std::vector<Want> order;           // first to last
    {
        std::wstring spec = UserStr(L"WidgetOrder", L"");   // "github:1:2x1,calendar:0:1x1,...": every widget in order, 1 = shown, its size
        if (spec.empty()) { DWORD mask = WidgetMask(); for (int b = 0; b < 6; b++) if (mask >> b & 1) order.push_back({b, 1, 1}); }   // tray-era bits
        for (size_t p = 0; p < spec.size();) {
            size_t e = spec.find(L',', p); if (e == std::wstring::npos) e = spec.size();
            std::wstring it = spec.substr(p, e - p); p = e + 1;
            std::vector<std::wstring> f;
            for (size_t q = 0;;) { size_t c = it.find(L':', q); f.push_back(it.substr(q, c == std::wstring::npos ? std::wstring::npos : c - q)); if (c == std::wstring::npos) break; q = c + 1; }
            if (f.size() > 1 && f[1] == L"0") continue;
            int cw = 1, rh = 1;
            if (f.size() > 2 && f[2].size() == 3) { cw = std::clamp(f[2][0] - L'0', 1, 2); rh = std::clamp(f[2][2] - L'0', 1, 2); }
            int rgb = -1; if (f.size() > 3 && f[3].size() == 6) rgb = int(wcstoul(f[3].c_str(), nullptr, 16));
            for (int b = 0; b < W_COUNT; b++) if (f[0] == wNames[b]) order.push_back({b, cw, rh, rgb});
        }
    }
    const GitHubInfo gh = GitHubData();
    const HomelabInfo hl = HomelabData();
    // Countdown (LiveWall Settings): the days to the user's event, its name and icon; the ring fills from the day it was set
    struct { bool ok = false; std::wstring name; SYSTEMTIME when{}; long long days = 0; int pct = -1; wchar_t glyph = 0xE787; } cd;
    {
        auto dayNo = [](const std::wstring& s, SYSTEMTIME* out) -> long long {   // "yyyy-MM-dd" -> a day number, -1 if not a date
            SYSTEMTIME d{}; FILETIME ft;
            if (swscanf(s.c_str(), L"%4hu-%2hu-%2hu", &d.wYear, &d.wMonth, &d.wDay) != 3 || !SystemTimeToFileTime(&d, &ft)) return -1;
            if (out) FileTimeToSystemTime(&ft, out);   // with its weekday
            return (long long)((ULONGLONG(ft.dwHighDateTime) << 32 | ft.dwLowDateTime) / 864000000000ULL);
        };
        wchar_t today[16]; swprintf(today, 16, L"%04u-%02u-%02u", st.wYear, st.wMonth, st.wDay);
        const long long now = dayNo(today, nullptr), at = dayNo(UserStr(L"CountdownDate", L""), &cd.when), from = dayNo(UserStr(L"CountdownFrom", L""), nullptr);
        cd.ok = at >= 0 && now >= 0; cd.days = at - now; cd.name = UserStr(L"CountdownName", L"");
        if (cd.days <= 0) cd.pct = 100;
        else if (from >= 0 && from < at) cd.pct = int(std::clamp((now - from) * 100 / (at - from), 0LL, 100LL));
        const DWORD g = UserSetting(L"CountdownIcon", 0xE787); if (g >= 0xE700 && g <= 0xF8FF) cd.glyph = wchar_t(g);
    }
    // Image widgets (up to four): each shows the pictures added for it in LiveWall Settings (framed, in slides\,
    // slides2\, ...): the first only, or in turn, one per interval of local time (ImageSlideMinutes<n>, the hour by
    // default; 0 = keep to the first). The first widget, before any were added: widget-image.png.
    std::wstring imgPaths[4];
    for (int n = 0; n < 4 && !gL.profile.empty(); n++) {
        const std::wstring sfx = n ? std::to_wstring(n + 1) : L"", dir = gL.profile + L"\\AppData\\Local\\LiveWall\\slides" + sfx + L"\\";
        std::vector<std::wstring> slides; WIN32_FIND_DATAW fd;
        HANDLE fh = FindFirstFileW((dir + L"*.png").c_str(), &fd);
        if (fh != INVALID_HANDLE_VALUE) { do slides.push_back(dir + fd.cFileName); while (FindNextFileW(fh, &fd)); FindClose(fh); }
        std::sort(slides.begin(), slides.end(), [](const std::wstring& a, const std::wstring& b) { return _wcsicmp(a.c_str(), b.c_str()) < 0; });
        if (slides.empty()) {
            const std::wstring old = gL.profile + L"\\AppData\\Local\\LiveWall\\widget-image.png";
            if (!n && GetFileAttributesW(old.c_str()) != INVALID_FILE_ATTRIBUTES) imgPaths[n] = old;
            continue;
        }
        const DWORD every = UserSetting((L"ImageSlideMinutes" + sfx).c_str(), 60);
        FILETIME lt; SystemTimeToFileTime(&st, &lt);   // st: local time now
        const ULONGLONG minutes = ULARGE_INTEGER{{lt.dwLowDateTime, lt.dwHighDateTime}}.QuadPart / 600000000ULL;
        imgPaths[n] = every ? slides[size_t((minutes / every) % slides.size())] : slides[0];
    }    
    // Where the widgets go (LiveWall Settings): left or right, in columns two cells wide and 5 or 6 rows tall, a
    // full column continuing in another beside it; or top or bottom, in a band two rows tall across the screen,
    // centred. Every widget is whole cells (1x1, 2x1, 1x2, 2x2), so two of one size are always exactly the same size;
    // each goes in the first free place that fits, in the user's order. Layout units.
    const int side = WidgetSide();
    const bool right = side == 1, band = side >= 2;
    const int ROWS = UserSetting(L"WidgetRows", 5) == 6 ? 6 : 5, MAXG = 3;   // 5 or 6 rows in the same height: all scales
    const double span5 = 5 * 170 + 4 * 16, U = span5 / (ROWS + (ROWS - 1) * 16.0 / 170), G = U * 16 / 170;
    const double margin = 60, top0 = 84, pad = 16 * U / 170, groupW = 2 * U + G, bandH = 2 * U + G;
    auto has = [&](int b) {   // widgets with nothing to show take no place
        switch (b) {
        case W_AI: return !in.ai.empty();
        case W_BATT: return !in.dev.empty();
        case W_GITHUB: return gh.ok;
        case W_HOMELAB: return hl.set;   // set up: shown, also while the server is down
        case W_COUNTDOWN: return cd.ok;  // a date set
        case W_IMAGE: case W_IMAGE2: case W_IMAGE3: case W_IMAGE4: return !imgPaths[b - W_IMAGE].empty();
        }
        return true;
    };
    struct Placed { int id; double x, y, w, h; int cw, rh, rgb, g; };   // its card (layout units), size in cells, own colour, column
    std::vector<Placed> lay; int groups = 0; double shiftY = 0;          // shiftY: a band at the top moves the clock down
    {
        const int RR = band ? 2 : ROWS, CC = band ? std::max(2, int((W / k - 2 * margin + G) / (U + G))) : 2, GG = band ? 1 : MAXG;
        std::vector<char> occ(size_t(GG) * RR * CC, 0);
        auto at = [&](int g, int r, int c) -> char& { return occ[(size_t(g) * RR + r) * CC + c]; };
        for (auto& wt : order) {
            if (!has(wt.id)) continue;
            bool done = false;
            for (int g = 0; g < GG && !done; g++)
                for (int a = 0; a < (band ? CC : RR) && !done; a++)        // a band fills column by column, a column row by row
                    for (int b = 0; b < (band ? RR : CC) && !done; b++) {
                        const int r = band ? b : a, c = band ? a : b;
                        if (r + wt.rh > RR || c + wt.cw > CC) continue;
                        bool free = true;
                        for (int dr = 0; dr < wt.rh; dr++) for (int dc = 0; dc < wt.cw; dc++) free = free && !at(g, r + dr, c + dc);
                        if (!free) continue;
                        for (int dr = 0; dr < wt.rh; dr++) for (int dc = 0; dc < wt.cw; dc++) at(g, r + dr, c + dc) = 1;
                        lay.push_back({wt.id, double(c), double(r), wt.cw * U + (wt.cw - 1) * G, wt.rh * U + (wt.rh - 1) * G, wt.cw, wt.rh, wt.rgb, g});
                        groups = std::max(groups, g + 1); done = true;
                    }
        }
        int usedC = 0; for (auto& p : lay) usedC = std::max(usedC, int(p.x) + p.cw);
        const double bandW = usedC * U + (usedC - 1) * G, bx = (W / k - bandW) / 2, by = side == 2 ? top0 : H / k - 40 - bandH;
        for (auto& p : lay) {   // cells -> places
            const double gx = band ? bx : right ? W / k - margin - groupW - p.g * (groupW + G) : margin + p.g * (groupW + G);
            p.x = gx + p.x * (U + G); p.y = (band ? by : top0) + p.y * (U + G);
        }
        // a band at the top moves the clock down under it, unless the clock is the left-aligned one and the band
        // (centred) starts clear of it
        const bool leftClock = kLooks[ClockStyle()].left;
        if (band && side == 2 && !lay.empty() && (!leftClock || bx < 540)) shiftY = bandH + G;
    }
    const double span = !band && groups ? groups * groupW + (groups - 1) * G : 0;   // the columns' width
    if (!lay.empty()) {   // a soft dark fade from the widgets' edge (the cards themselves carry the contrast)
        if (band) {
            const int sy = K(top0 + bandH + 260), flat = K(top0 + bandH * 0.6);
            for (int yy = 0; yy < std::min(sy, H); yy++) {
                const double fa = yy < flat ? 1.0 : 1.0 - double(yy - flat) / (sy - flat); const int a = int(60 * pow(fa, 1.3));
                uint32_t* row = out.px + size_t(side == 2 ? yy : H - 1 - yy) * W;
                for (int x = 0; x < W; x++) Blend(row[x], 0, 0, 0, a);
            }
        } else {
            const int sx = K(margin + span + 300), flat = K(margin + span * 0.6);
            for (int x = 0; x < std::min(sx, W); x++) {
                const double fa = x < flat ? 1.0 : 1.0 - double(x - flat) / (sx - flat); const int a = int(60 * pow(fa, 1.3));
                const int px = right ? W - 1 - x : x;
                for (int y = 0; y < H; y++) Blend(out.px[size_t(y) * W + px], 0, 0, 0, a);
            }
        }
    }
    std::vector<HFONT> fonts;
    auto F = [&](double px, int weight, const wchar_t* face = nullptr) {
        HFONT f = MakeFont(face ? face : gL.faceText.c_str(), std::max(1, K(px)), weight); fonts.push_back(f); return f; };
    // text items: ink 0 = white, 1 = muted white, 2 = black (on white shapes). align: TA_LEFT/RIGHT/CENTER on the
    // baseline, or BOX = centred in a box around (x, y) (icon glyphs)
    const UINT BOX = 0xFFFF;
    struct T { HFONT f; std::wstring s; int x, y; UINT align; int ink; uint32_t rgb; bool card; };   // ink 3: its own colour (rgb); card: on a widget
    std::vector<T> texts; bool onCard = false;
    auto Tx = [&](HFONT f, const std::wstring& s, int x, int y, UINT al, int ink = 0, uint32_t rgb = 0) { texts.push_back({f, s, x, y, al, ink, rgb, onCard}); };
    auto Fit = [&](HFONT f, std::wstring s, int maxw) {
        HGDIOBJ o = SelectObject(m.dc, f); SIZE z;
        auto wid = [&](const std::wstring& t) { GetTextExtentPoint32W(m.dc, t.c_str(), int(t.size()), &z); return int(z.cx); };
        if (wid(s) > maxw) { while (s.size() > 1 && wid(s + L"\x2026") > maxw) s.pop_back(); s += L"\x2026"; }
        SelectObject(m.dc, o); return s; };
    auto drawTexts = [&](int ink, uint32_t rgb = 0, int card = -1) {   // ink -1: all but black (the shadow); 3: in colour rgb; card: 0 off, 1 on widgets
        for (auto& t : texts) {
            if (ink < 0 ? t.ink == 2 : t.ink != ink || (ink == 3 && t.rgb != rgb)) continue;
            if (card >= 0 && t.card != (card == 1)) continue;
            HGDIOBJ o = SelectObject(m.dc, t.f);
            int x = t.x, y = t.y; UINT al = t.align;
            if (al == BOX) {   // centre the actual ink on (x, y): one glyph by its black box, digits by width + cap height
                SIZE z; GetTextExtentPoint32W(m.dc, t.s.c_str(), int(t.s.size()), &z);
                x = t.x - z.cx / 2; y = t.y + CapHeight(m.dc) / 2;
                GLYPHMETRICS gm; MAT2 id{{0, 1}, {0, 0}, {0, 0}, {0, 1}};
                if (t.s.size() == 1 && GetGlyphOutlineW(m.dc, t.s[0], GGO_METRICS, &gm, 0, nullptr, &id) != GDI_ERROR) {
                    x = t.x - gm.gmptGlyphOrigin.x - int(gm.gmBlackBoxX) / 2;
                    y = t.y + gm.gmptGlyphOrigin.y - int(gm.gmBlackBoxY) / 2;
                }
                al = TA_LEFT;
            }
            SetTextAlign(m.dc, al | TA_BASELINE); TextOutW(m.dc, x, y, t.s.c_str(), int(t.s.size()));
            SelectObject(m.dc, o);
        }
    };
    auto pass = [&](auto draw, int r, int g, int b, int a) {   // draw white coverage into m, blend it in one colour
        m.Clear(); draw(); GdiFlush();
        size_t n = size_t(W) * H;
        for (size_t i = 0; i < n; i++) { int c = m.px[i] >> 8 & 255; if (c) Blend(out.px[i], r, g, b, c * a / 255); }
    };

    // ---------- the big clock: one of the tray's styles, cut by the buildings (depth effect) ----------
    ClockLook LK = kLooks[ClockStyle()];   // a copy: cap shrinks when the clock wouldn't fit
    int clockX = 0, clockCx = W / 2;   // left edge of the digits (left-aligned style); the middle of the others, their date and greeting
    double minX = 1e9, maxX = 0, minY = 1e9;   // the widgets' extent
    for (auto& p : lay) { minX = std::min(minX, p.x); maxX = std::max(maxX, p.x + p.w); minY = std::min(minY, p.y); }
    const double leftStart = side != 0 || !groups ? 110 : margin + span + 76;   // the left-aligned style: clear of the widgets
    {
        const std::wstring cface = ChosenFont(L"ClockFont", gL.faceBold);   // the user's font, or the style's own (SF Pro)
        HFONT probe = MakeFont(cface, 1000, LK.weight);
        HGDIOBJ o = SelectObject(m.dc, probe);
        const int cap = std::max(1, CapHeight(m.dc)); int adv = 0;
        for (wchar_t c = L'0'; c <= L'9'; c++) { SIZE z{}; GetTextExtentPoint32W(m.dc, &c, 1, &z); adv = std::max(adv, int(z.cx)); }
        TEXTMETRICW tm; GetTextMetricsW(m.dc, &tm);
        SelectObject(m.dc, o); DeleteObject(probe);
        {   // Room: screens differ in shape (16:9, 16:10, 3:2) and in widgets. The widest time (so it never changes size
            // from minute to minute) stays in the middle of the screen if it clears the widgets there, else it moves to the
            // middle of the free part, and gets smaller only if that isn't enough either.
            const double wide = K(LK.cap) * (4.0 * adv / cap / LK.stretch + 2 * LK.track + 2 * std::max(LK.bold, LK.round) +
                                             (LK.colon ? LK.dot + 2 * std::max(LK.track, 0.07) : 0.10));
            const int l = side == 0 && !lay.empty() ? K(maxX + 24) : K(40), r = side == 1 && !lay.empty() ? K(minX - 24) : W - K(40);
            double room = r - K(leftStart);
            if (!LK.left) {
                if (W / 2 - wide / 2 < l || W / 2 + wide / 2 > r) clockCx = (l + r) / 2;
                room = r - l;
            }
            if (wide > room) LK.cap *= std::max(0.3, room / wide);
        }
        const int top = K(LK.top + shiftY), capH = K(LK.cap);
        const double natCap = capH / LK.stretch;   // the font's own cap height; the stretch makes up the rest
        int em = int(natCap * 1000 / cap + 0.5);
        // GDI text at this size has rough edges: take the glyph OUTLINES instead (traced at 4x for sub-pixel
        // precision) and fill them with GDI+ anti-aliasing, so the digits are smooth and sharp
        const int SS = 4;
        HFONT fc = CreateFontW(-em * SS, LK.width == 100 ? 0 : tm.tmAveCharWidth * em / 1000 * LK.width / 100 * SS, 0, 0, LK.weight, 0, 0, 0,
                               DEFAULT_CHARSET, OUT_TT_PRECIS, CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY, DEFAULT_PITCH, cface.c_str());
        std::wstring fmt = getenv("LW_H24") ? L"HH:mm" : UserShortTime(); bool h24 = fmt.find(L'H') != std::wstring::npos, pad = fmt.find(h24 ? L"HH" : L"hh") != std::wstring::npos;
        int hour = h24 ? st.wHour : (st.wHour % 12 ? st.wHour % 12 : 12);
        wchar_t hh[8], mm[8]; swprintf(hh, 8, pad ? L"%02d" : L"%d", hour); swprintf(mm, 8, L"%02d", st.wMinute);
        const float track = capH * float(LK.track), dotD = capH * float(LK.dot), round = capH * float(LK.round), bold = capH * float(LK.bold);
        const float colonGap = LK.colon ? dotD + 2 * std::max(track, capH * 0.07f) : capH * 0.10f;
        m.Clear();
        o = SelectObject(m.dc, fc); SetTextAlign(m.dc, TA_LEFT | TA_BASELINE); SetTextCharacterExtra(m.dc, int(track * SS));
        SIZE sh{}, sm{}; GetTextExtentPoint32W(m.dc, hh, int(wcslen(hh)), &sh); GetTextExtentPoint32W(m.dc, mm, 2, &sm);
        float wh = sh.cx / float(SS) - track, wm = sm.cx / float(SS) - track;   // no tracking after the last digit
        float x0 = LK.left ? float(K(leftStart)) : clockCx - (wh + colonGap + wm) / 2;
        clockX = int(x0);
        std::wstring digs = std::wstring(hh) + mm; const int nH = int(wcslen(hh));
        std::vector<int> gx;   // left edge of each digit (4x units): which digit a path point belongs to
        BeginPath(m.dc);
        for (int i = 0; i < int(digs.size()); i++) {
            int x = int((i < nH ? x0 : x0 + wh + colonGap) * SS); SIZE z{};
            if (i != 0 && i != nH) { GetTextExtentPoint32W(m.dc, digs.c_str() + (i < nH ? 0 : nH), i < nH ? i : i - nH, &z); x += z.cx; }
            gx.push_back(x); TextOutW(m.dc, x, (top + capH) * SS, &digs[i], 1);
        }
        EndPath(m.dc);
        SetTextCharacterExtra(m.dc, 0); SelectObject(m.dc, o); DeleteObject(fc);
        std::vector<std::vector<float>> prof(digs.size());   // each digit's growth (stretch > 1)
        if (LK.stretch > 1.001) {
            HFONT fa = CreateFontW(-em, LK.width == 100 ? 0 : tm.tmAveCharWidth * em / 1000 * LK.width / 100, 0, 0, LK.weight, 0, 0, 0,
                                   DEFAULT_CHARSET, OUT_TT_PRECIS, CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY, DEFAULT_PITCH, cface.c_str());
            HGDIOBJ oa = SelectObject(m.dc, fa);
            GLYPHMETRICS g1; MAT2 id{{0, 1}, {0, 0}, {0, 0}, {0, 1}}; double stem = natCap * 0.18;   // fallback
            DWORD n1 = GetGlyphOutlineW(m.dc, L'1', GGO_GRAY8_BITMAP, &g1, 0, nullptr, &id);
            if (n1 != GDI_ERROR && n1) {   // stem width: the 1's widest ink run a third of the way up
                std::vector<BYTE> bm(n1); GetGlyphOutlineW(m.dc, L'1', GGO_GRAY8_BITMAP, &g1, n1, bm.data(), &id);
                int r = g1.gmptGlyphOrigin.y - int(natCap * 0.33), pitch = (g1.gmBlackBoxX + 3) & ~3, c = 0;
                if (r >= 0 && r < int(g1.gmBlackBoxY)) { for (UINT x = 0; x < g1.gmBlackBoxX; x++) c += bm[r * pitch + x] > 32; if (c) stem = c; }
            }
            for (size_t i = 0; i < digs.size(); i++) prof[i] = GrowProfile(m.dc, digs[i], natCap, stem, LK.stretch - 1);
            SelectObject(m.dc, oa); DeleteObject(fa);
        }
        int np = GetPath(m.dc, nullptr, nullptr, 0);
        if (np > 0) {
            std::vector<POINT> pt(np); std::vector<BYTE> ty(np); GetPath(m.dc, pt.data(), ty.data(), np);
            std::vector<PointF> gp(np); std::vector<BYTE> gt(np);
            const double base = (top + capH) * double(SS), unit = natCap * SS;
            for (int i = 0; i < np; i++) {
                double h = (base - pt[i].y) / unit, add = 0;   // height in the font's cap heights
                int gi = 0; while (gi + 1 < int(gx.size()) && pt[i].x >= gx[gi + 1]) gi++;
                const auto& P = prof[gi];
                if (!P.empty() && h > 0) { double u = std::min(h, 1.0) * (P.size() - 1); int k = int(u); add = k + 1 < int(P.size()) ? P[k] + (P[k + 1] - P[k]) * (u - k) : P.back(); }
                gp[i] = PointF(pt[i].x / float(SS), float((base - (h + add) * unit) / SS));
                BYTE t = ty[i] & ~PT_CLOSEFIGURE;
                gt[i] = BYTE(t == PT_MOVETO ? PathPointTypeStart : t == PT_LINETO ? PathPointTypeLine : PathPointTypeBezier) |
                        BYTE(ty[i] & PT_CLOSEFIGURE ? PathPointTypeCloseSubpath : 0);
            }
            GraphicsPath path(gp.data(), gt.data(), np, FillModeWinding);
            if (gWantClk) {   // for the animations: each digit's box and its outline as lines
                gClk = ClockShape{}; gClk.digs = digs; gClk.top = top; gClk.capH = capH;
                gClk.figs.assign(digs.size(), {});
                std::vector<RECT> cell(digs.size(), RECT{INT_MAX, INT_MAX, INT_MIN, INT_MIN});
                auto digitAt = [&](float x) { int gi = 0; while (gi + 1 < int(gx.size()) && x * SS >= gx[gi + 1]) gi++; return gi; };
                std::unique_ptr<GraphicsPath> fp(path.Clone()); fp->Flatten(nullptr, 0.35f);
                PathData pd; fp->GetPathData(&pd);
                int d = 0; std::vector<PointF>* cur = nullptr;
                for (int i = 0; i < pd.Count; i++) {
                    const PointF p = pd.Points[i]; const BYTE t = pd.Types[i];
                    if ((t & PathPointTypePathTypeMask) == PathPointTypeStart) { d = digitAt(p.X); gClk.figs[d].emplace_back(); cur = &gClk.figs[d].back(); }
                    if (!cur) continue;
                    cur->push_back(p);
                    if (t & PathPointTypeCloseSubpath) cur->push_back(cur->front());
                    RECT& r = cell[d];
                    r.left = std::min<LONG>(r.left, LONG(floorf(p.X))); r.right = std::max<LONG>(r.right, LONG(ceilf(p.X)));
                    r.top = std::min<LONG>(r.top, LONG(floorf(p.Y))); r.bottom = std::max<LONG>(r.bottom, LONG(ceilf(p.Y)));
                }
                const int mg = int(bold + round) + 3;   // the heavier outline and the anti-aliasing
                for (RECT r : cell) {
                    if (r.left > r.right) r = RECT{0, 0, 0, 0};
                    else r = RECT{std::max(0L, r.left - mg), std::max(0L, r.top - mg), std::min<LONG>(W, r.right + mg), std::min<LONG>(H, r.bottom + mg)};
                    gClk.cells.push_back(r);
                }
            }
            SolidBrush wb(Color(255, 255, 255, 255));
            {
                Graphics g(m.dc); g.SetSmoothingMode(SmoothingModeAntiAlias); g.SetPixelOffsetMode(PixelOffsetModeHalf); g.FillPath(&wb, &path);
                if (bold > 0) { Pen bp(&wb, 2 * bold); bp.SetLineJoin(LineJoinMiter); bp.SetMiterLimit(2.5f); g.DrawPath(&bp, &path); }   // heavier, crisp corners
                if (round > 0) { Pen rp(&wb, 2 * round); rp.SetLineJoin(LineJoinRound); g.DrawPath(&rp, &path); }   // rounded corners, heavier
            }
            GdiFlush();
            Graphics g(m.dc); g.SetSmoothingMode(SmoothingModeAntiAlias); g.SetPixelOffsetMode(PixelOffsetModeHalf);
            float cx = x0 + wh + colonGap / 2;
            if (LK.colon) for (float fy : {0.28f, 0.72f}) g.FillEllipse(&wb, cx - dotD / 2, top + capH * fy - dotD / 2, dotD, dotD);
        }
        AbortPath(m.dc); GdiFlush();
        if (LK.dateBelow) {   // "Sat, 5 Dec  [weather] 31°" under the digits, in the clock's colour
            wchar_t d[48]; GetDateFormatEx(LOCALE_NAME_USER_DEFAULT, 0, &st, L"ddd, d MMM", d, 48, nullptr);
            HFONT fd = MakeFont(gL.faceBold, K(30), FW_MEDIUM), fw = MakeFont(L"Segoe UI Symbol", K(28), FW_NORMAL);
            std::wstring a = d, wx = in.wx ? WeatherGlyph(in.code) : L"", t = in.wx ? std::to_wstring(in.temp) + L"\x00B0" : L"";
            const int gap = K(14), by = top + capH + K(58);
            SIZE za{}, zw{}, zt{};
            HGDIOBJ oo = SelectObject(m.dc, fd); GetTextExtentPoint32W(m.dc, a.c_str(), int(a.size()), &za); GetTextExtentPoint32W(m.dc, t.c_str(), int(t.size()), &zt);
            SelectObject(m.dc, fw); GetTextExtentPoint32W(m.dc, wx.c_str(), int(wx.size()), &zw);
            int x = clockCx - (za.cx + (in.wx ? gap * 2 + zw.cx + K(6) + zt.cx : 0)) / 2;
            SetTextAlign(m.dc, TA_LEFT | TA_BASELINE);
            SelectObject(m.dc, fd); TextOutW(m.dc, x, by, a.c_str(), int(a.size()));
            if (in.wx) {
                x += za.cx + gap * 2; SelectObject(m.dc, fw); TextOutW(m.dc, x, by, wx.c_str(), int(wx.size()));
                x += zw.cx + K(6); SelectObject(m.dc, fd); TextOutW(m.dc, x, by, t.c_str(), int(t.size()));
            }
            SelectObject(m.dc, oo); DeleteObject(fd); DeleteObject(fw); GdiFlush();
        }
        bool dep = gL.depth.size() == size_t(W) * H && DepthEnabled();
        const int y0 = std::max(0, top - K(30)), y1 = std::min(H, top + capH + K(LK.dateBelow ? 80 : 30)), BH = std::max(0, y1 - y0);
        std::vector<uint8_t> cov(size_t(W) * BH);   // what shows of the digits once the scenery is in front
        for (int y = y0; y < y1; y++) for (int x = 0; x < W; x++) {
            size_t i = size_t(y) * W + x; int c = m.px[i] >> 8 & 255;
            cov[size_t(y - y0) * W + x] = uint8_t(dep ? c * (255 - gL.depth[i]) / 255 : c);
        }
        if (dep) {   // a bit of a digit cut off by the scenery, much smaller than the digit, reads as a stray spot: drop it
            auto label = [&](auto val, std::vector<int>& id, std::vector<double>& area) {   // 8-connected pieces
                id.assign(cov.size(), -1); area.clear(); std::vector<int> st;
                for (int s = 0; s < int(cov.size()); s++) {
                    if (id[s] >= 0 || !val(s)) continue;
                    int lb = int(area.size()); area.push_back(0); id[s] = lb; st.push_back(s);
                    while (!st.empty()) {
                        int i = st.back(); st.pop_back(); area[lb] += val(i); int x = i % W, y = i / W;
                        for (int dy = -1; dy <= 1; dy++) for (int dx = -1; dx <= 1; dx++) {
                            int nx = x + dx, ny = y + dy; if (nx < 0 || ny < 0 || nx >= W || ny >= BH) continue;
                            int j = ny * W + nx; if (id[j] < 0 && val(j)) { id[j] = lb; st.push_back(j); }
                        }
                    }
                }
            };
            std::vector<int> gid, pid; std::vector<double> gArea, pArea;
            label([&](int i) { return int(m.px[size_t(i / W + y0) * W + i % W] >> 8 & 255); }, gid, gArea);   // whole glyphs
            label([&](int i) { return int(cov[i]); }, pid, pArea);                                         // visible pieces
            std::vector<int> glyphOf(pArea.size(), -1);
            for (size_t i = 0; i < cov.size(); i++) if (pid[i] >= 0 && glyphOf[pid[i]] < 0) glyphOf[pid[i]] = gid[i];
            for (size_t i = 0; i < cov.size(); i++)
                if (pid[i] >= 0 && pArea[pid[i]] < 0.15 * gArea[glyphOf[pid[i]]]) cov[i] = 0;
        }
        // Colour: tints follow the wallpaper, dark on a mid or bright scene and light on a dark one (like iPadOS).
        COLORREF col = RGB(244, 245, 248); int alpha = 255, tone = LK.tone;
        COLORREF pick = ClockColorSetting();
        if (pick != CLR_INVALID) { col = pick; tone = tone == 3 ? -1 : -2; }   // the user's colour (the see-through style stays see-through)
        if (tone == -1) alpha = 165;
        else if (tone == 1) col = gL.tintL > 0.30 ? Tone(0.10, 0.40, 0.60) : Tone(0.82, 0.30, 0.60);
        else if (tone == 2) col = gL.tintL > 0.70 ? Tone(0.22, 0.35, 0.65) : Tone(0.85, 0.45, 0.75);
        else if (tone == 3) { col = gL.tintL > 0.30 ? Tone(0.17, 0.35, 0.55) : Tone(0.78, 0.25, 0.45); alpha = 165; }
        if (gWantClk && !gClk.cells.empty()) {   // the animations start from what's under the digits
            int a = H, b = 0; for (const RECT& r : gClk.cells) if (r.bottom > r.top) { a = std::min<int>(a, r.top); b = std::max<int>(b, r.bottom); }
            gClk.baseY0 = std::max(0, a - K(40)); gClk.baseY1 = std::min(H, std::max(a, b) + K(40));   // room for an old digit a bit larger
            gClk.base.assign(out.px + size_t(gClk.baseY0) * W, out.px + size_t(gClk.baseY1) * W);
            gClk.col = col;
        }
        for (int y = y0; y < y1; y++)
            for (int x = 0; x < W; x++) {
                int c = cov[size_t(y - y0) * W + x]; if (!c) continue;
                Blend(out.px[size_t(y) * W + x], GetRValue(col), GetGValue(col), GetBValue(col), c * alpha / 255);
            }
    }
    // ---------- header: lock + short date (styles with their own date place it themselves) ----------
    wchar_t ds[48]; GetDateFormatEx(LOCALE_NAME_USER_DEFAULT, 0, &st, L"ddd MMM d", ds, 48, nullptr);
    Tx(F(17, FW_NORMAL, L"Segoe Fluent Icons"), L"\xE72E", W / 2, K(44), BOX);
    if (!LK.left && !LK.dateBelow) Tx(F(20, FW_BOLD), ds, clockCx, K(91 + shiftY), TA_CENTER);
    if (LK.left) {
        wchar_t dl[64]; GetDateFormatEx(LOCALE_NAME_USER_DEFAULT, 0, &st, L"dddd d MMMM", dl, 64, nullptr); _wcsupr(dl);
        Tx(F(16, FW_BOLD), dl, clockX + K(4), K(LK.top + LK.cap + 34 + shiftY), TA_LEFT);   // under the digits
    }
    // ---------- a greeting under the clock: for the time of day, put a different way each day ----------
    if (UserSetting(L"Greeting", 1)) {
        std::wstring name = UserStr(L"GreetingName", L"");   // else the first name on the user's profile folder
        if (name.empty() && !gL.profile.empty()) { name = gL.profile.substr(gL.profile.find_last_of(L'\\') + 1); name = name.substr(0, name.find(L' ')); }
        static const wchar_t* GR[6][4] = {
            {L"Still up, {n}? Don't forget to rest.", L"Burning the midnight oil, {n}?", L"The world's asleep, {n}. Make it count, then get some rest.", L"Late one tonight, {n}. Go easy on yourself."},
            {L"Up with the sun, {n}. Good morning.", L"Good morning, {n}. A fresh start awaits.", L"Rise and shine, {n}. Today's a blank page.", L"Early start, {n}? The quiet hours are yours."},
            {L"Good morning, {n}. Hope today treats you well.", L"Welcome back, {n}. Let's make this morning count.", L"Morning, {n}. Coffee first, then conquer.", L"Hello again, {n}. Here's to a productive morning."},
            {L"Welcome back, {n}. Hope you're having a great afternoon.", L"Good afternoon, {n}. Keep the momentum going.", L"Afternoon, {n}. You're halfway there.", L"Hey {n}, hope your afternoon is going smoothly."},
            {L"Good evening, {n}. Time to slow down a little.", L"Welcome back, {n}. Hope your evening is a calm one.", L"Evening, {n}. You've earned a break.", L"Good evening, {n}. How did today go?"},
            {L"Good night, {n}. Rest well when you're done.", L"Welcome back, {n}. The day's nearly done.", L"Night, {n}. Tomorrow's another good one.", L"Winding down, {n}? You did well today."},
        };
        const int hr = st.wHour, part = hr < 5 ? 0 : hr < 8 ? 1 : hr < 12 ? 2 : hr < 17 ? 3 : hr < 21 ? 4 : 5;
        FILETIME lt; SystemTimeToFileTime(&st, &lt);
        const ULONGLONG dayNo = ULARGE_INTEGER{{lt.dwLowDateTime, lt.dwHighDateTime}}.QuadPart / 864000000000ULL;
        std::wstring g = GR[part][(dayNo + part) % 4];
        const size_t at = g.find(L"{n}");
        if (at != std::wstring::npos) {
            if (!name.empty()) g.replace(at, 3, name);
            else { size_t from = at; while (from > 0 && g[from - 1] == L' ') from--; g.erase(from, at + 3 - from); }   // no name: "Good morning."
        }
        // Large: its letters up to 56% of the clock's height, a sentence to a line, as big as the room allows: from
        // the clock (left-aligned style) or the middle (the others) to the widgets, and down to a band at the bottom.
        const int rightLim = lay.empty() || side != 1 ? W - K(60) : K(minX - 50), leftLim = lay.empty() || side != 0 ? K(60) : K(maxX + 50);
        const int gx = LK.left ? clockX + K(4) : clockCx;
        const int availW = LK.left ? rightLim - gx : 2 * std::min(clockCx - leftLim, rightLim - clockCx);
        const int gTop = LK.left ? K(LK.top + LK.cap + 34 + shiftY) + K(26) : LK.dateBelow ? K(LK.top + shiftY) + K(LK.cap) + K(58 + 26) : K(LK.top + LK.cap + shiftY) + K(36);
        const int gBottom = !lay.empty() && side == 3 ? K(minY - 30) : H - K(40);
        std::vector<std::wstring> sentences;   // "Late one tonight, Archit." | "Go easy on yourself."
        for (size_t p = 0; p < g.size();) {
            size_t e = g.find_first_of(L".?!", p);
            while (e != std::wstring::npos && e + 1 < g.size() && g[e + 1] != L' ') e = g.find_first_of(L".?!", e + 1);
            e = e == std::wstring::npos ? g.size() : e + 1;
            std::wstring snt = g.substr(p, e - p); while (!snt.empty() && snt[0] == L' ') snt.erase(0, 1);
            if (!snt.empty()) sentences.push_back(snt);
            p = e;
        }
        HFONT fg = nullptr; std::vector<std::wstring> lines; int em = 0;
        auto width = [&](HFONT fo, const std::wstring& t) { HGDIOBJ o = SelectObject(m.dc, fo); SIZE z{}; GetTextExtentPoint32W(m.dc, t.c_str(), int(t.size()), &z); SelectObject(m.dc, o); return int(z.cx); };
        static const int SIZE_PCT[] = {70, 100, 130, 160};   // Settings: small, medium, large, extra large; still cut down to what fits
        const int sizePct = SIZE_PCT[std::min<DWORD>(UserSetting(L"GreetingSize", 1), 3)];
        const std::wstring gface = ChosenFont(L"GreetingFont", gL.faceText);   // the user's font, or the lock screen's own
        double capEm = 0.70;   // its capitals' height in em (SF Pro's 0.70), so any font comes out the same size
        { HFONT pf = MakeFont(gface, 1000, FW_NORMAL); HGDIOBJ po = SelectObject(m.dc, pf); capEm = std::clamp(CapHeight(m.dc) / 1000.0, 0.4, 0.9); SelectObject(m.dc, po); DeleteObject(pf); }
        for (em = std::max(K(20), int(K(LK.cap) * 0.476 / capEm * sizePct / 100)); ; em = int(em * 0.95)) {   // capitals 47.6% of the clock's
            if (fg) DeleteObject(fg);
            fg = MakeFont(gface, em, FW_NORMAL); lines.clear();
            for (auto& snt : sentences) {   // each sentence on its own line(s), wrapped by words
                std::wstring cur;
                for (size_t p = 0; p < snt.size();) {
                    size_t e = snt.find(L' ', p); if (e == std::wstring::npos) e = snt.size();
                    const std::wstring w = snt.substr(p, e - p), two = cur.empty() ? w : cur + L" " + w; p = e + 1;
                    if (!cur.empty() && width(fg, two) > availW) { lines.push_back(cur); cur = w; } else cur = two;
                }
                if (!cur.empty()) lines.push_back(cur);
            }
            bool fits = gTop + int(lines.size() * em * 1.12) <= gBottom && lines.size() <= 2;
            for (auto& l : lines) fits = fits && width(fg, l) <= availW;
            if (fits || em <= K(20)) break;
        }
        fonts.push_back(fg);
        for (size_t i = 0; i < lines.size(); i++)
            Tx(fg, lines[i], gx, gTop + int(em * (0.82 + 1.12 * i)), LK.left ? TA_LEFT : TA_CENTER);
    }
    // ---------- widgets: each draws itself for its size. Inside a card everything follows the Pulse desktop widgets:
    // their fonts, colours, rings and the places of things within the card, in Pulse's own units (a 1x1 card is 120
    // there, a 2x1 251 wide), so a 2x1 calendar or a 2x2 AI card is the desktop card, larger. Sizes the desktop doesn't
    // have are built from the same parts. Where the cards go is the lock screen's own grid (above). ----------
    const double f = U / 120.0;                                      // a Pulse unit in layout units
    const double cardR = 17 * f;
    const wchar_t* SYM = L"Segoe UI Symbol"; const wchar_t* ICO = L"Segoe Fluent Icons";
    // Colours (LiveWall Settings): colourful (each widget its own: Pulse's colours, or one the user picked), black and
    // white, or one colour for every widget. Every coloured part goes through paint: one pass per colour.
    // The cards' background (LiveWall Settings): Pulse's black, a dark shade of the wallpaper's colour, or the user's
    // colour. On a light one the widgets' text and lines turn dark.
    const DWORD bgMode = UserSetting(L"WidgetBg", 0);
    const COLORREF bgRef = bgMode == 1 ? Tone(0.13, 0.30, 0.55) : bgMode == 2 ? COLORREF(UserSetting(L"WidgetBgColor", 0x202020)) : RGB(0, 0, 0);
    const bool lightCard = (GetRValue(bgRef) * 299 + GetGValue(bgRef) * 587 + GetBValue(bgRef) * 114) / 1000 > 150;
    const uint32_t cardInk = lightCard ? 0x1C1C1E : 0xEDEEF0, cardMuted = lightCard ? 0x5A5E66 : 0x969BA4, cardLine = lightCard ? 0x000000 : 0xFFFFFF;
    auto R8 = [](uint32_t c) { return int(c >> 16 & 255); }; auto G8 = [](uint32_t c) { return int(c >> 8 & 255); }; auto B8 = [](uint32_t c) { return int(c & 255); };
    struct Paint { int mode; uint32_t rgb; };                        // 0 Pulse's colours, 1 the card's ink, 2 this colour (0xRRGGBB)
    const DWORD cmode = UserSetting(L"WidgetColorMode", 0);          // 0 colourful, 1 black and white, 2 one colour
    const DWORD cref = UserSetting(L"WidgetColor", 0xFF840A);        // a COLORREF (0x00BBGGRR), like the clock's
    const uint32_t solid = (cref & 255) << 16 | (cref >> 8 & 255) << 8 | (cref >> 16 & 255);
    auto paintOf = [&](const Placed& pl) -> Paint {
        if (cmode == 1) return {1, cardInk};   // black and white: white on dark cards, near-black on light ones
        if (cmode == 2) return {2, solid};
        if (pl.rgb >= 0) return {2, uint32_t(pl.rgb)};
        return {0, 0};
    };
    auto accentOf = [&](const Placed& pl) { Paint p = paintOf(pl); return p.mode ? p.rgb : 0x0A84FFu; };   // Pulse blue
    auto onColour = [](uint32_t rgb) { return ((rgb >> 16) * 299 + (rgb >> 8 & 255) * 587 + (rgb & 255) * 114) / 1000 > 165 ? 2 : 0; };   // text on it: black or white
    std::map<uint32_t, std::vector<std::function<void(Graphics&)>>> paint;   // 0xAARRGGBB -> shapes in that colour
    auto add = [&](uint32_t rgb, int alpha, std::function<void(Graphics&)> fn) { paint[uint32_t(alpha) << 24 | (rgb & 0xFFFFFF)].push_back(std::move(fn)); };
    auto disc = [&](uint32_t rgb, int x, int y, int r) { add(rgb, 255, [=](Graphics& g) { SolidBrush b(Color(255, 255, 255, 255)); g.FillEllipse(&b, x - r, y - r, 2 * r, 2 * r); }); };
    auto arc = [&](uint32_t rgb, int x, int y, int r, float sw, int pct) {
        add(rgb, 255, [=](Graphics& g) { Pen p(Color(255, 255, 255, 255), sw); p.SetStartCap(LineCapRound); p.SetEndCap(LineCapRound);
                                         g.DrawArc(&p, float(x - r), float(y - r), float(2 * r), float(2 * r), -90.f, std::max(1.5f, float(std::min(100, pct)) * 3.6f)); });
    };
    struct Circle { int cx, cy, r; float sw; }; std::vector<Circle> tracks;   // ring tracks and empty battery places
    std::vector<RectF> barTrack, barFill, hair, ghEmpty;                       // bars; hairlines; GitHub's empty days
    std::vector<std::pair<PointF, PointF>> drops;                              // rain under the weather cloud
    float ghR = 2.f;
    bool music = false, analog = false, aMinNums = false;
    std::vector<std::pair<RectF, std::wstring>> pics;   // image widgets: card, picture
    int tcx = 0, tcy = 0, tcr = 0, acx = 0, acy = 0, ar = 0, aFace = 0; uint32_t aAccent = 0xFF9F0A, aAccent2 = 0xFF3B26;
    auto aFace0 = [&] { return UserSetting(L"AnalogFace", 0) == 1; };
    auto TW = [&](HFONT fo, const std::wstring& t) { HGDIOBJ o = SelectObject(m.dc, fo); SIZE z{}; GetTextExtentPoint32W(m.dc, t.c_str(), int(t.size()), &z); SelectObject(m.dc, o); return int(z.cx); };
    auto wrap = [&](HFONT fo, const std::wstring& t, int maxw) {   // into lines no wider than maxw, by words
        std::vector<std::wstring> lines; std::wstring cur;
        for (size_t p = 0; p < t.size();) {
            size_t e = t.find(L' ', p); if (e == std::wstring::npos) e = t.size();
            const std::wstring w = t.substr(p, e - p); p = e + 1;
            const std::wstring two = cur.empty() ? w : cur + L" " + w;
            if (!cur.empty() && TW(fo, two) > maxw) { lines.push_back(cur); cur = w; } else cur = two;
        }
        if (!cur.empty()) lines.push_back(cur);
        return lines;
    };
    auto bar = [&](double x, double y, double w, double h, double from, double to) {   // layout units; from/to: 0..1 along it
        from = std::clamp(from, 0.0, 1.0); to = std::clamp(to, from, 1.0);
        const double fw = std::max(w * (to - from), h);   // at least a dot
        barTrack.push_back(RectF(float(K(x)), float(K(y)), float(K(w)), float(std::max(1, K(h)))));
        barFill.push_back(RectF(float(K(x + std::min(w * from, w - fw))), float(K(y)), float(K(fw)), float(std::max(1, K(h)))));
    };
    auto dayName = [&](int ahead) {   // "Mon" for the day `ahead` days from today
        SYSTEMTIME dd = st; FILETIME ft; SystemTimeToFileTime(&dd, &ft);
        ULARGE_INTEGER u{{ft.dwLowDateTime, ft.dwHighDateTime}}; u.QuadPart += ULONGLONG(ahead) * 864000000000ULL;
        ft = {u.LowPart, u.HighPart}; FileTimeToSystemTime(&ft, &dd);
        wchar_t dn[32]; GetDateFormatEx(LOCALE_NAME_USER_DEFAULT, 0, &dd, L"ddd", dn, 32, nullptr); return std::wstring(dn);
    };
    auto deg = [](int t) { return std::to_wstring(t) + L"\x00B0"; };
    auto thousands = [](int n) { std::wstring r = std::to_wstring(n); for (int i = int(r.size()) - 3; i > 0; i -= 3) r.insert(size_t(i), L","); return r; };
    auto left = [](long long at) -> std::wstring {   // time to a reset: "3h 31m", "1d 3h", "45m"; a dash when unknown or past
        const long long sec = at - (long long)time(nullptr); if (at <= 0 || sec <= 0) return L"\x2014";
        const long long d = sec / 86400, h = sec % 86400 / 3600, mi = sec % 3600 / 60;
        return d ? std::to_wstring(d) + L"d " + std::to_wstring(h) + L"h" : h ? std::to_wstring(h) + L"h " + std::to_wstring(mi) + L"m" : std::to_wstring(std::max(1LL, mi)) + L"m";
    };
    std::wstring city = UserStr(L"WeatherCity", L"");   // the place chosen in LiveWall Settings, else the Pulse weather card's
    if (city.empty() && !gL.profile.empty()) {
        wchar_t c[64] = L"";
        GetPrivateProfileStringW(L"Variables", L"City", L"", c, 64, (gL.profile + L"\\Documents\\Rainmeter\\Skins\\Pulse\\Weather\\Weather.ini").c_str());
        city = c;
    }
    onCard = true;
    for (auto& pl : lay) {
        const double cx = pl.x + pad, cy = pl.y + pad, cw = pl.w - 2 * pad, ch = pl.h - 2 * pad;   // the content box (clock, music)
        const bool wide = pl.cw == 2, tall = pl.rh == 2;
        const double LW = pl.w / f;                                                                // the card's width in Pulse units
        auto X = [&](double v) { return K(cx + v); };
        auto Y = [&](double v) { return K(cy + v); };
        auto DX = [&](double v) { return K(pl.x + v * f); };                                        // Pulse units, from the card's corner
        auto DY = [&](double v) { return K(pl.y + v * f); };
        auto DP = [&](double pt, int w, const wchar_t* face = nullptr) { return F(pt * 4.0 / 3.0 * f, w, face); };   // a Pulse font size
        auto DT = [&](double top, double pt) { return DY(top + 1.27 * pt); };    // a Pulse text's top -> its baseline
        auto DM = [&](double mid, double pt) { return DY(mid + 0.467 * pt); };   // a line centred on mid -> its baseline
        auto hairAt = [&](double y) { hair.push_back(RectF(float(DX(14)), float(DY(y)), float(K((LW - 28) * f)), float(std::max(1.0, k)))); };
        const int xr = K(cx + cw);
        const Paint pt = paintOf(pl); const uint32_t accent = accentOf(pl);
        switch (pl.id) {
        case W_CAL: {   // Pulse calendar: the weekday in blue, the date big and bold, month and year; a month on the bigger sizes
            wchar_t wd[32], my[48];
            GetDateFormatEx(LOCALE_NAME_USER_DEFAULT, 0, &st, L"dddd", wd, 32, nullptr);
            GetDateFormatEx(LOCALE_NAME_USER_DEFAULT, 0, &st, L"MMMM yyyy", my, 48, nullptr);
            auto grid = [&](double x0, double px, double yHead, double y0, double py, double hPt, double dPt, double dotR) {   // centres
                DWORD fdw = 6; GetLocaleInfoEx(LOCALE_NAME_USER_DEFAULT, LOCALE_IFIRSTDAYOFWEEK | LOCALE_RETURN_NUMBER, (LPWSTR)&fdw, 2);
                const int first = (fdw + 1) % 7;   // LOCALE: 0=Mon..6=Sun -> 0=Sun..6=Sat
                SYSTEMTIME d1 = st; d1.wDay = 1; FILETIME ft; SystemTimeToFileTime(&d1, &ft); FileTimeToSystemTime(&ft, &d1);
                const int startCol = (d1.wDayOfWeek - first + 7) % 7;
                static const int mdays[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
                const int days = mdays[st.wMonth - 1] + (st.wMonth == 2 && (st.wYear % 4 == 0 && (st.wYear % 100 || st.wYear % 400 == 0)));
                HFONT fH = DP(hPt, FW_MEDIUM), fD = DP(dPt, FW_MEDIUM);
                for (int i = 0; i < 7; i++) {
                    const int dow = (first + i) % 7;
                    wchar_t nm[16]; GetLocaleInfoEx(LOCALE_NAME_USER_DEFAULT, LOCALE_SSHORTESTDAYNAME1 + (dow + 6) % 7, nm, 16); nm[1] = 0;
                    Tx(fH, nm, DX(x0 + px * i), DY(yHead), BOX, 1);
                }
                for (int d = 1; d <= days; d++) {
                    const int idx = startCol + d - 1, col = idx % 7, row = idx / 7, dow = (first + col) % 7;
                    const int x = DX(x0 + px * col), y = DY(y0 + py * row);
                    if (d == st.wDay) disc(accent, x, y, K(dotR * f));
                    if (d == st.wDay) Tx(fD, std::to_wstring(d), x, y, BOX, 3, onColour(accent) == 2 ? 0x000000u : 0xFFFFFFu);   // on the dot
                    else Tx(fD, std::to_wstring(d), x, y, BOX, dow == 0 || dow == 6 ? 1 : 0);
                }
            };
            Tx(DP(8, FW_MEDIUM), wd, DX(14), DT(12, 8), TA_LEFT, 3, accent);
            Tx(DP(36, FW_BOLD), std::to_wstring(st.wDay), DX(10), DT(23.1, 36), TA_LEFT);
            if (wide && tall) {                                              // Pulse "Large"
                Tx(DP(8, FW_NORMAL), my, DX(LW - 13), DT(12, 8), TA_RIGHT, 1);
                grid(30, 32, 96, 118, 22, 7, 8.5, 9.5);
            } else {
                Tx(DP(8, FW_NORMAL), my, DX(14), DT(90, 8), TA_LEFT, 1);
                if (wide) grid(121, 18, 17, 34, 14.5, 6.5, 7, 7);           // Pulse "Small"
                else if (tall) grid(17, 14.3, 124, 143, 17, 6.5, 7, 6.5);
            }
            break; }
        case W_WX: {   // Pulse weather: the place, an icon, the temperature big and bold, the condition, high and low
            if (!in.wx) { Tx(DP(7.5, FW_NORMAL), L"Weather unavailable", DX(14), DT(12, 7.5), TA_LEFT, 1); break; }
            const bool day = st.wHour >= 6 && st.wHour < 18;
            auto icon = [&](int code, double x, double y, double size, bool now) {   // Segoe Fluent: sun or moon, a cloud; bolt, snow or drops under it
                const wchar_t* sun = now && !day ? L"\xE708" : L"\xE706";
                if (code == 0) { Tx(DP(size, FW_NORMAL, ICO), sun, DX(x), DY(y), BOX); return; }
                if (code <= 2) Tx(DP(size * 0.55, FW_NORMAL, ICO), sun, DX(x + size * 0.42), DY(y - size * 0.38), BOX);
                Tx(DP(size, FW_NORMAL, ICO), L"\xE753", DX(x), DY(y), BOX);
                const double under = y + size * 0.78;
                if (code >= 95) Tx(DP(size * 0.5, FW_NORMAL, ICO), L"\xE945", DX(x), DY(under), BOX);
                else if ((code >= 71 && code <= 77) || code == 85 || code == 86) Tx(DP(size * 0.5, FW_NORMAL, SYM), L"\x2744", DX(x), DY(under), BOX);
                else if (code >= 51)
                    for (int i = -1; i <= 1; i++) {
                        const double dx = x + i * size * 0.32, d0 = under - size * 0.18;
                        drops.push_back({PointF(float(DX(dx + size * 0.06)), float(DY(d0))), PointF(float(DX(dx - size * 0.06)), float(DY(d0 + size * 0.36)))});
                    }
            };
            auto now = [&](double iconX) {
                if (!city.empty()) Tx(DP(8, FW_MEDIUM), city, DX(14), DT(12, 8), TA_LEFT, 1);
                icon(in.code, iconX, 31, 18, true);
                Tx(DP(26, FW_BOLD), deg(in.temp), DX(11), DT(25.6, 26), TA_LEFT);
                Tx(DP(7.5, FW_NORMAL), WeatherText(in.code), DX(14), DT(70, 7.5), TA_LEFT, 1);
                HFONT fh = DP(8, FW_MEDIUM); int x = DX(14); const int y = DT(90, 8);
                const std::pair<std::wstring, int> hl[] = {{L"H ", 1}, {deg(in.hi) + L"   ", 0}, {L"L ", 1}, {deg(in.lo), 0}};
                for (auto& part : hl) { Tx(fh, part.first, x, y, TA_LEFT, part.second); x += TW(fh, part.first); }
            };
            HFONT fDay = DP(7, FW_MEDIUM), fHi = DP(8, FW_MEDIUM), fLo = DP(7.5, FW_NORMAL);
            if (wide && !tall) {                                             // now, then four days in columns
                now(93);
                for (int i = 0; i < 4; i++) {
                    const double x = 145 + 27 * i;
                    Tx(fDay, dayName(i + 1), DX(x), DM(17, 7), TA_CENTER, 1);
                    icon(in.dCode[i], x, 46, 11, false);
                    Tx(fHi, deg(in.dHi[i]), DX(x), DM(76, 8), TA_CENTER);
                    Tx(fLo, deg(in.dLo[i]), DX(x), DM(93, 7.5), TA_CENTER, 1);
                }
            } else if (tall) {                                               // now, then four days in rows (2x2: with their ranges)
                now(wide ? LW - 27 : 93);
                hairAt(112);
                int mn = in.dLo[0], mx = in.dHi[0];
                for (int i = 0; i < 4; i++) { mn = std::min(mn, in.dLo[i]); mx = std::max(mx, in.dHi[i]); }
                for (int i = 0; i < 4; i++) {
                    const double mid = 133 + 31 * i;
                    Tx(fHi, dayName(i + 1), DX(14), DM(mid, 8), TA_LEFT, 1);
                    icon(in.dCode[i], wide ? 62 : 58, mid, 10, false);
                    if (wide) {
                        Tx(fLo, deg(in.dLo[i]), DX(100), DM(mid, 7.5), TA_RIGHT, 1);
                        bar(pl.x + 108 * f, pl.y + (mid - 2) * f, (LW - 108 - 46) * f, 4 * f,
                            double(in.dLo[i] - mn) / std::max(1, mx - mn), double(in.dHi[i] - mn) / std::max(1, mx - mn));
                    } else Tx(fLo, deg(in.dLo[i]), DX(84), DM(mid, 7.5), TA_RIGHT, 1);
                    Tx(fHi, deg(in.dHi[i]), DX(LW - 14), DM(mid, 8), TA_RIGHT);
                }
            } else now(93);
            break; }
        case W_AI: {   // AI limits: per account, two rings in one, the outer the 5-hour limit, the inner the weekly one
                       // (Pulse's colours: blue, yellow from 60 %, red towards 100); the active account has a blue dot
            const size_t n = std::min<size_t>(in.ai.size(), 3);
            auto usage = [&](int pct) -> uint32_t {
                if (pt.mode) return pt.rgb;
                if (pct < 60) return 0x0A84FF;
                const double t = std::clamp((pct - 85) / 15.0, 0.0, 1.0);
                return 0xFF0000u | uint32_t(204 + (69 - 204) * t) << 8 | uint32_t(58 * t);
            };
            auto dual = [&](const LockInfo::Row& a, double x, double y, double r, double sw) {   // outer 5-hour, inner weekly
                const double ri = r - sw * 1.5; const float w = float(sw * f * k);
                tracks.push_back({DX(x), DY(y), K(r * f), w}); tracks.push_back({DX(x), DY(y), K(ri * f), w});
                if (a.five >= 0) arc(usage(a.five), DX(x), DY(y), K(r * f), w, a.five);
                arc(usage(a.pct), DX(x), DY(y), K(ri * f), w, a.pct);
            };
            auto pc = [](int p) { return p >= 0 ? std::to_wstring(p) + L"%" : std::wstring(L"\x2014"); };
            auto label = [](const LockInfo::Row& a, bool shortName) {   // "binoli.shah", or just "Binoli"
                std::wstring l = a.acct.empty() ? a.name : a.acct;
                if (shortName) { size_t e = l.find_first_of(L".@0123456789"); if (e != std::wstring::npos && e > 0) l = l.substr(0, e); if (!l.empty()) l[0] = towupper(l[0]); }
                return l;
            };
            auto who = [&](const LockInfo::Row& a, double x, double base, double size, int maxPx, int ink, bool shortName) {   // the account; a dot when active
                HFONT fo = DP(size, FW_NORMAL); int tx = DX(x);
                if (a.active) { disc(accent, DX(x + 3.5), DY(base - 0.467 * size), std::max(2, K(3.5 * f))); tx = DX(x + 11); }
                Tx(fo, Fit(fo, label(a, shortName), maxPx - (tx - DX(x))), tx, DY(base), TA_LEFT, ink);
            };
            if (wide && tall) {                                              // 2x2: rings, the account, both limits and their resets
                const double x5 = 178, xw = 224;
                Tx(DP(7.5, FW_MEDIUM), L"5-hour", DX(x5), DY(15), BOX, 1);
                Tx(DP(7.5, FW_MEDIUM), L"Weekly", DX(xw), DY(15), BOX, 1);
                for (size_t i = 0; i < n; i++) {
                    const auto& a = in.ai[i]; const double c = 56 + 71.5 * double(i);
                    dual(a, 37, c, 23, 5);
                    Tx(DP(10.5, FW_MEDIUM), a.name, DX(72), DT(c - 18, 10.5), TA_LEFT);
                    who(a, 72, c + 2 + 1.27 * 8.5, 8.5, K((x5 - 22 - 72) * f), 1, false);
                    HFONT fp = DP(12, FW_BOLD), fr = DP(7.5, FW_MEDIUM);
                    Tx(fp, pc(a.five), DX(x5), DM(c - 4, 12), TA_CENTER, a.five >= 0 ? 0 : 1);
                    Tx(fp, pc(a.pct), DX(xw), DM(c - 4, 12), TA_CENTER);
                    Tx(fr, a.five >= 0 ? left(a.fiveAt) : L"", DX(x5), DM(c + 14, 7.5), TA_CENTER, 1);
                    Tx(fr, left(a.weekAt), DX(xw), DM(c + 14, 7.5), TA_CENTER, 1);
                    if (i + 1 < n) hairAt(c + 36);
                }
            } else if (wide) {                                               // 2x1: a row each: rings, the account, both limits
                const double x5 = 186, xw = 228;
                Tx(DP(6.5, FW_MEDIUM), L"5-hour", DX(x5), DY(11), BOX, 1);
                Tx(DP(6.5, FW_MEDIUM), L"Weekly", DX(xw), DY(11), BOX, 1);
                for (size_t i = 0; i < n; i++) {
                    const auto& a = in.ai[i]; const double c = 38 + 29 * double(i);
                    dual(a, 25, c, 11.5, 2.8);
                    who(a, 44, c + 0.467 * 8.5, 8.5, K((x5 - 20 - 44) * f), 0, false);
                    HFONT fp = DP(8.5, FW_BOLD);
                    Tx(fp, pc(a.five), DX(x5), DM(c, 8.5), TA_CENTER, a.five >= 0 ? 0 : 1);
                    Tx(fp, pc(a.pct), DX(xw), DM(c, 8.5), TA_CENTER);
                }
            } else if (tall) {                                               // 1x2: the account; rings beside both limits and resets
                for (size_t i = 0; i < n; i++) {
                    const auto& a = in.ai[i]; const double ry = 12 + 79 * double(i), cy = ry + 46;
                    who(a, 12, ry + 14, 8, K(96 * f), 0, false);
                    dual(a, 30, cy, 18, 4.2);
                    HFONT fl = DP(6.5, FW_MEDIUM), fp = DP(9, FW_BOLD), fr = DP(6.5, FW_MEDIUM);
                    Tx(fl, L"5h", DX(57), DM(cy - 13, 6.5), TA_LEFT, 1); Tx(fp, pc(a.five), DX(108), DM(cy - 13, 9), TA_RIGHT, a.five >= 0 ? 0 : 1);
                    Tx(fr, a.five >= 0 ? left(a.fiveAt) : L"", DX(108), DM(cy - 2, 6.5), TA_RIGHT, 1);
                    Tx(fl, L"Wk", DX(57), DM(cy + 11, 6.5), TA_LEFT, 1); Tx(fp, pc(a.pct), DX(108), DM(cy + 11, 9), TA_RIGHT);
                    Tx(fr, left(a.weekAt), DX(108), DM(cy + 22, 6.5), TA_RIGHT, 1);
                    if (i + 1 < n) hairAt(ry + 79);
                }
            } else {                                                         // 1x1: a row each: rings, the name, both numbers
                Tx(DP(6.5, FW_MEDIUM), L"5h / week", DX(106), DM(12, 6.5), TA_RIGHT, 1);
                for (size_t i = 0; i < n; i++) {
                    const auto& a = in.ai[i]; const double c = 37 + 29 * double(i);
                    dual(a, 21, c, 9.5, 2.4);
                    HFONT fv = DP(7, FW_BOLD);
                    const std::wstring v = (a.five >= 0 ? std::to_wstring(a.five) : std::wstring(L"\x2014")) + L"/" + std::to_wstring(a.pct);
                    Tx(fv, v, DX(106), DM(c, 7), TA_RIGHT);
                    who(a, 35, c + 0.467 * 7.5, 7.5, DX(106) - DX(35) - TW(fv, v) - K(4 * f), 0, true);
                }
            }
            break; }        case W_HOMELAB: {   // the home server: a state dot, memory in use as a Pulse ring and number, apps and temperature;
                            // wider and taller sizes add sessions, disk, the last backup and the newest alert
            const uint32_t green = 0x30D158, amber = 0xFFCC00, red = 0xFF453A;
            const uint32_t dotRgb = pt.mode ? pt.rgb : hl.down ? red : (hl.nokey || !hl.have || !hl.ok || hl.attention) ? amber : green;
            disc(dotRgb, DX(17), DY(18.6), std::max(2, K(2.6 * f)));
            Tx(DP(8, FW_MEDIUM), L"Homelab", DX(23), DT(12, 8), TA_LEFT, 1);
            if (wide && tall && hl.have && !hl.uptime.empty()) Tx(DP(7.5, FW_NORMAL), L"Up " + hl.uptime, DX(LW - 14), DT(12.5, 7.5), TA_RIGHT, 1);
            const int pct = hl.have ? std::clamp(hl.usedPct, 0, 100) : 0;
            auto usage = [&](int p) -> uint32_t {   // Pulse's ring colours: blue, yellow from 60 %, red towards 100
                if (pt.mode) return pt.rgb;
                if (p < 60) return 0x0A84FF;
                const double t = std::clamp((p - 85) / 15.0, 0.0, 1.0);
                return 0xFF0000u | uint32_t(204 + (69 - 204) * t) << 8 | uint32_t(58 * t);
            };
            const float rw = float(3.5 * f * k);
            tracks.push_back({DX(93), DY(27), K(12 * f), rw});
            if (hl.have) arc(usage(pct), DX(93), DY(27), K(12 * f), rw, pct);
            Tx(DP(22, FW_BOLD), hl.have ? std::to_wstring(pct) + L"%" : std::wstring(L"\x2014"), DX(11), DT(26.9, 22), TA_LEFT);
            const std::wstring detail = hl.down ? L"Server down" : hl.nokey ? L"Check the widget key" : !hl.have ? L"Connecting"
                : std::to_wstring(hl.appsUp) + L"/" + std::to_wstring(hl.appsTotal) + L" apps  \x00B7  " + deg(hl.tempC);
            HFONT fd = DP(7.5, FW_NORMAL);
            Tx(fd, Fit(fd, detail, K(96 * f)), DX(14), DT(66, 7.5), TA_LEFT, 1);
            HFONT fs = DP(7.5, FW_MEDIUM);
            const std::wstring status = hl.have ? hl.status : hl.down ? L"No answer from the Pi" : hl.nokey ? L"Make a key on Widgets" : L"";
            Tx(fs, Fit(fs, status, K(96 * f)), DX(14), DT(88, 7.5), TA_LEFT);
            // more rows: label on the left, value on the right
            struct RowV { std::wstring label, value; };
            std::vector<RowV> rows;
            if (hl.have) {
                if (wide && !tall && !hl.uptime.empty()) rows.push_back({L"Uptime", hl.uptime});   // 2x1: no room in the header
                else rows.push_back({L"Sessions", std::to_wstring(hl.sessions) + L" running"});
                rows.push_back({L"Memory free", hl.freeMb >= 1000 ? std::to_wstring(hl.freeMb / 1024) + L"." + std::to_wstring(hl.freeMb % 1024 * 10 / 1024) + L" GB" : std::to_wstring(hl.freeMb) + L" MB"});
                rows.push_back({L"Storage", std::to_wstring(hl.diskPct) + L"% used"});
                rows.push_back({L"Backup", hl.backup});
            }
            HFONT fl = DP(7.5, FW_NORMAL), fv = DP(7.5, FW_MEDIUM);
            if (wide && !tall) {                                             // 2x1: the rows in a second column
                for (size_t i = 0; i < rows.size(); i++) {
                    const double y = 22 + 22 * double(i);
                    Tx(fl, rows[i].label, DX(132), DM(y, 7.5), TA_LEFT, 1);
                    Tx(fv, Fit(fv, rows[i].value, K((LW - 14 - 175) * f)), DX(LW - 14), DM(y, 7.5), TA_RIGHT);
                }
            } else if (tall) {                                               // 1x2 and 2x2: each app and its state, then the newest alert
                hairAt(112);
                if (wide && hl.have) {                                       // 2x2: memory free, storage and the backup in the header's space
                    Tx(fl, L"Storage " + std::to_wstring(hl.diskPct) + L"%", DX(LW - 14), DM(40, 7.5), TA_RIGHT, 1);
                    Tx(fl, rows.size() > 1 ? L"Free " + rows[1].value : L"", DX(LW - 14), DM(58, 7.5), TA_RIGHT, 1);
                    Tx(fl, L"Backup " + hl.backup, DX(LW - 14), DM(76, 7.5), TA_RIGHT, 1);
                }
                const size_t shown = std::min<size_t>(hl.apps.size(), 5);
                for (size_t i = 0; i < shown; i++) {
                    const auto& a = hl.apps[i]; const double y = 128 + 17 * double(i);
                    if (i == 4 && hl.apps.size() > 5) { Tx(fl, L"+" + std::to_wstring(hl.apps.size() - 4) + L" more", DX(25), DM(y, 7.5), TA_LEFT, 1); break; }
                    const bool up = a.second == L"running", sick = a.second == L"unhealthy";
                    disc(pt.mode ? pt.rgb : up ? green : sick ? amber : red, DX(17), DY(y), std::max(2, K(2.4 * f)));
                    HFONT fn = DP(7.5, FW_MEDIUM);
                    std::wstring state = a.second; if (!state.empty()) state[0] = towupper(state[0]);
                    if (!wide && up) state.clear();   // 1x2: the green dot says running; the space goes to the name
                    const int room = K((LW - 14 - 25) * f) - (state.empty() ? 0 : TW(fl, state) + K(6 * f));   // the name never meets the state
                    Tx(fn, Fit(fn, a.first, room), DX(25), DM(y, 7.5), TA_LEFT);
                    Tx(fl, state, DX(LW - 14), DM(y, 7.5), TA_RIGHT, up ? 1 : 3, pt.mode ? pt.rgb : sick ? amber : red);
                }
                if (hl.have) {
                    hairAt(216);
                    HFONT fa = DP(7.5, FW_NORMAL);
                    const bool any = !hl.alerts.empty();
                    std::wstring text = any ? hl.alerts[0].first : L"No alerts in the last 14 days";
                    const bool warn = any && !text.empty() && text[0] == L'!'; if (warn) text = text.substr(1);
                    const std::wstring when = any ? hl.alerts[0].second : L"";
                    Tx(fa, Fit(fa, text, K((LW - 28) * f) - (when.empty() ? 0 : TW(fa, when) + K(8 * f))), DX(14), DM(230, 7.5), TA_LEFT, warn ? 3 : 1, pt.mode ? pt.rgb : amber);
                    if (!when.empty()) Tx(fa, when, DX(LW - 14), DM(230, 7.5), TA_RIGHT, 1);
                }
            }
            break; }
        case W_COUNTDOWN: {   // A calm, modern card: the event's icon in a soft circle of its colour, the days in large
                              // type with a small unit, the name under them (wrapped, never cut). 2x1 puts the days on the
                              // right; 1x2 adds the date and a slim progress bar; 2x2 the date and a thin ring round the days.
                              // Progress: how much of the wait has passed since the date was set.
            const double LH = pl.h / f;
            const long long n = cd.days < 0 ? -cd.days : cd.days;
            const std::wstring big = cd.days == 0 ? std::wstring(L"Today") : std::to_wstring(n);
            const std::wstring unit = cd.days == 0 ? std::wstring() : std::wstring(n == 1 ? L"day" : L"days") + (cd.days < 0 ? L" ago" : L"");
            wchar_t ds[64] = L"";
            GetDateFormatEx(LOCALE_NAME_USER_DEFAULT, 0, &cd.when, cd.when.wYear == st.wYear ? L"d MMM" : L"d MMM yyyy", ds, 64, nullptr);
            const std::wstring name = cd.name.empty() ? std::wstring(L"Countdown") : cd.name;
            auto cap = [](double pt) { return pt * 4.0 / 3.0 * 0.70; };   // the height of a font's digits, Pulse units
            auto px2u = [&](int px) { return px / (f * k); };              // pixels -> Pulse units
            auto chip = [&](double x, double y, double r) {                // the icon in a faint circle of the widget's colour
                const int cx = DX(x), cy = DY(y), rr = K(r * f);
                add(accent, 60, [=](Graphics& g) { SolidBrush b(Color(255, 255, 255, 255)); g.FillEllipse(&b, cx - rr, cy - rr, 2 * rr, 2 * rr); });
                Tx(DP(r * 0.9, FW_NORMAL, ICO), std::wstring(1, cd.glyph), cx, cy, BOX, 3, accent);
            };
            HFONT fdate = DP(7.5, FW_MEDIUM);
            // The days: the number as large as pt (smaller if it must be, to fit room) and the unit, either beside it on
            // its baseline or under it.
            HFONT fb = nullptr, fu = nullptr;
            auto daysFonts = [&](double pt, double room, bool under) {
                fu = DP(under ? 9 : std::max(8.0, pt * 0.3), FW_MEDIUM);
                const double uw = unit.empty() || under ? 0 : px2u(TW(fu, unit)) + 4;
                for (fb = DP(pt, FW_BOLD); pt > 12 && px2u(TW(fb, big)) > room - uw; ) fb = DP(pt -= 1, FW_BOLD);
                return pt;
            };
            // The name: two lines at most, a little smaller if two lines aren't enough; its last line on lastBase.
            double npt = 9; std::vector<std::wstring> nl; HFONT fn = nullptr;
            auto nameFit = [&](double pt0, double room) {
                for (npt = pt0; ; npt -= 0.5) {
                    fn = DP(npt, FW_MEDIUM); nl = wrap(fn, name, K(room * f));
                    bool ok = nl.size() <= 2; for (auto& l : nl) ok = ok && TW(fn, l) <= K(room * f);
                    if (ok || npt <= 6) break;
                }
                while (nl.size() > 2) { nl[1] += L" " + nl.back(); nl.pop_back(); }   // past ~40 letters even at 6 pt
                for (auto& l : nl) l = Fit(fn, l, K(room * f));
            };
            auto nameUp = [&](double x, double lastBase, UINT al) {   // returns the top of its first line
                const double h = npt * 1.4;
                for (size_t i = 0; i < nl.size(); i++) Tx(fn, nl[i], DX(x), DY(lastBase - (nl.size() - 1 - i) * h), al);
                return lastBase - (nl.size() - 1) * h - cap(npt);
            };
            if (!wide && !tall) {                                            // 1x1: icon; the days; the name
                chip(24, 24, 10);
                nameFit(8.5, LW - 28);
                const double top = nameUp(14, LH - 14, TA_LEFT);
                daysFonts(34, LW - 26, false);
                const double base = top - 11;
                Tx(fb, big, DX(12), DY(base), TA_LEFT);
                if (!unit.empty()) Tx(fu, unit, DX(12) + TW(fb, big) + K(4 * f), DY(base), TA_LEFT, 1);
            } else if (wide && !tall) {                                      // 2x1: icon, name and date on the left; the days on the right
                chip(24, 24, 10);
                daysFonts(44, 120, true);
                const int nx = DX(LW - 14);
                Tx(fb, big, nx, DY(70), TA_RIGHT);
                if (!unit.empty()) Tx(fu, unit, nx, DY(91), TA_RIGHT, 1);
                Tx(fdate, ds, DX(14), DY(LH - 14), TA_LEFT, 1);
                nameFit(9.5, px2u(nx - TW(fb, big) - DX(14)) - 16);
                nameUp(14, LH - 28, TA_LEFT);
            } else if (tall && !wide) {                                      // 1x2: icon and date; the days, the progress; the name
                chip(24, 24, 10);
                Tx(fdate, ds, DX(LW - 14), DM(24, 7.5), TA_RIGHT, 1);
                daysFonts(48, LW - 26, true);
                Tx(fb, big, DX(12), DY(132), TA_LEFT);
                if (!unit.empty()) Tx(fu, unit, DX(14), DY(152), TA_LEFT, 1);
                const double bx = 14, by = 168, bw = LW - 28, bh = 3.5;      // the progress: a slim pill
                barTrack.push_back(RectF(float(DX(bx)), float(DY(by)), float(K(bw * f)), float(std::max(1, K(bh * f)))));
                if (cd.pct > 0) {
                    const float y = float(DY(by + bh / 2)), x0 = float(DX(bx + bh / 2)), x1 = float(DX(bx + bh / 2 + (bw - bh) * cd.pct / 100)), w = float(std::max(1.0, bh * f * k));
                    add(accent, 255, [=](Graphics& g) { Pen p(Color(255, 255, 255, 255), w); p.SetStartCap(LineCapRound); p.SetEndCap(LineCapRound); g.DrawLine(&p, x0, y, std::max(x1, x0 + 0.1f), y); });
                }
                nameFit(9.5, LW - 28);
                nameUp(14, LH - 14, TA_LEFT);
            } else {                                                         // 2x2: icon and date; the days in a thin ring; the name
                chip(24, 24, 11);
                Tx(fdate, ds, DX(LW - 14), DM(24, 7.5), TA_RIGHT, 1);
                const double cx = LW / 2, cy = 114, r = 64; const float sw = float(5 * f * k);
                tracks.push_back({DX(cx), DY(cy), K(r * f), sw});
                if (cd.pct >= 0) arc(accent, DX(cx), DY(cy), K(r * f), sw, cd.pct);
                const double pt = daysFonts(40, 2 * r - 34, true);
                const double nb = cy + cap(pt) / 2 - (unit.empty() ? 0 : 8);   // centred in the ring, a little up when the unit goes under
                Tx(fb, big, DX(cx), DY(nb), TA_CENTER);
                if (!unit.empty()) Tx(fu, unit, DX(cx), DY(nb + 19), TA_CENTER, 1);
                nameFit(10, LW - 40);
                nameUp(cx, LH - 16, TA_CENTER);
            }
            break; }
        case W_MUSIC: {   // a white disc with a note, the song and the artist (Spotify)
            music = true;
            const bool playing = !in.song.empty();
            const std::wstring song = playing ? in.song : L"Not playing", artist = playing ? in.artist : L"Spotify";
            double r, tx, ty;
            if (wide && !tall) {
                r = 36; tx = r; ty = ch / 2;
                HFONT fS = F(15, FW_BOLD), fA = F(13, FW_NORMAL); const double t0 = 2 * r + 18;
                Tx(fS, Fit(fS, song, K(cw - t0)), X(t0), Y(ch / 2 - 3), TA_LEFT, playing ? 0 : 1);
                Tx(fA, Fit(fA, artist, K(cw - t0)), X(t0), Y(ch / 2 + 17), TA_LEFT, 1);
            } else if (tall) {
                r = wide ? 78 : 50; tx = cw / 2; ty = wide ? 118 : 98;
                HFONT fS = F(wide ? 18 : 15, FW_BOLD), fA = F(wide ? 15 : 13, FW_NORMAL);
                Tx(fS, Fit(fS, song, K(cw)), X(cw / 2), Y(ch - 30), TA_CENTER, playing ? 0 : 1);
                Tx(fA, Fit(fA, artist, K(cw)), X(cw / 2), Y(ch - 6), TA_CENTER, 1);
            } else {
                r = 24; tx = r; ty = r;
                HFONT fS = F(13, FW_BOLD), fA = F(12, FW_NORMAL);
                Tx(fS, Fit(fS, song, K(cw)), X(0), Y(ch - 22), TA_LEFT, playing ? 0 : 1);
                Tx(fA, Fit(fA, artist, K(cw)), X(0), Y(ch - 3), TA_LEFT, 1);
            }
            tcx = X(tx); tcy = Y(ty); tcr = K(r);
            Tx(F(r * 0.78, FW_NORMAL, ICO), L"\xE8D6", tcx, tcy, BOX, 2);
            break; }
        case W_BATT: {   // battery: four places, a ring for each device (green, yellow at 20 %, red at 10 %) with its icon in the
                         // middle, empty places as outlines; 2x1 a row, 1x2 a column, 1x1 and 2x2 a 2x2 grid, evenly spread
            const size_t n = std::min<size_t>(in.dev.size(), 4);
            const double LH = pl.h / f;
            const int cols = wide && !tall ? 4 : tall && !wide ? 1 : 2, rows = 4 / cols;
            const double inset = 12, cellW = (LW - 2 * inset) / cols, cellH = (LH - 2 * inset) / rows, r = std::min(cellW, cellH) / 2 * 0.8, sw = r * 0.2;
            for (int i = 0; i < 4; i++) {
                const double x = inset + cellW * (i % cols + 0.5), y = inset + cellH * (i / cols + 0.5);
                tracks.push_back({DX(x), DY(y), K(r * f), float(sw * f * k)});
                if (size_t(i) >= n) continue;   // an empty place: just its outline
                const auto& d = in.dev[size_t(i)];
                const uint32_t c = pt.mode ? pt.rgb : d.charging || d.level > 20 ? 0x34C759u : d.level > 10 ? 0xFFCC00u : 0xFF453Au;
                if (d.level > 0) arc(c, DX(x), DY(y), K(r * f), float(sw * f * k), d.level);
                Tx(DP(r * 0.55, FW_NORMAL, ICO), std::wstring(1, d.glyph), DX(x), DY(y), BOX);
            }
            break; }        case W_ANALOG: {   // a watch face like iPadOS: hour numerals, minute ticks (minute numbers when it's big), white hands
            analog = true; { Paint pt = paintOf(pl); aAccent = pt.mode ? pt.rgb : (aFace0() ? 0xFF4F00u : 0xFF9F0Au); aAccent2 = pt.mode ? pt.rgb : 0xFF3B26u; }
            const double side = std::min(pl.w, pl.h), R = side / 2 - 9;
            const double fcx = pl.x + (wide && !tall ? side / 2 : pl.w / 2), fcy = pl.y + (tall && !wide ? side / 2 : pl.h / 2);
            acx = K(fcx); acy = K(fcy); ar = K(R); aMinNums = R * k >= 110;
            aFace = int(std::min<DWORD>(1, UserSetting(L"AnalogFace", 0)));   // 0 classic (iPadOS), 1 sport
            if (aFace == 1) {   // small grey 12 3 6 9
                HFONT fq = F(R * 0.12, FW_MEDIUM);
                for (int n = 3; n <= 12; n += 3) {
                    const double ang = (n * 30 - 90) * 3.14159265 / 180;
                    Tx(fq, std::to_wstring(n), acx + int(cos(ang) * ar * 0.80), acy + int(sin(ang) * ar * 0.80), BOX, 1);
                }
            } else {
                HFONT fH = F(R * (aMinNums ? 0.27 : 0.235), FW_NORMAL);
                for (int n = 1; n <= 12; n++) {
                    const double ang = (n * 30 - 90) * 3.14159265 / 180, at = aMinNums ? 0.66 : 0.64;
                    Tx(fH, std::to_wstring(n), acx + int(cos(ang) * ar * at), acy + int(sin(ang) * ar * at), BOX);
                }
            }
            if (aMinNums && aFace == 0) {
                HFONT fM = F(R * 0.085, FW_MEDIUM);
                for (int n = 5; n <= 60; n += 5) {
                    const double ang = (n * 6 - 90) * 3.14159265 / 180; wchar_t b[4]; swprintf(b, 4, L"%02d", n);
                    Tx(fM, b, acx + int(cos(ang) * ar * 0.885), acy + int(sin(ang) * ar * 0.885), BOX);
                }
            }
            if (wide != tall) {   // 2x1 and 1x2: the time and date in words beside or under the face
                wchar_t tm[32], dl[48], wdn[32];
                GetTimeFormatEx(LOCALE_NAME_USER_DEFAULT, 0, &st, (getenv("LW_H24") ? std::wstring(L"HH:mm") : UserShortTime()).c_str(), tm, 32);
                GetDateFormatEx(LOCALE_NAME_USER_DEFAULT, 0, &st, L"d MMMM", dl, 48, nullptr);
                GetDateFormatEx(LOCALE_NAME_USER_DEFAULT, 0, &st, L"dddd", wdn, 32, nullptr);
                if (wide) {
                    const double tx = side + 8 - pad;
                    Tx(F(13, FW_BOLD), wdn, X(tx + 2), Y(ch / 2 - 24), TA_LEFT, 3, accentOf(pl));
                    Tx(F(30, FW_MEDIUM), tm, X(tx), Y(ch / 2 + 10), TA_LEFT);
                    Tx(F(13, FW_MEDIUM), dl, X(tx + 2), Y(ch / 2 + 32), TA_LEFT, 1);
                } else {
                    const double ty = side - pad;
                    Tx(F(13, FW_BOLD), wdn, X(cw / 2), Y(ty + 48), TA_CENTER, 3, accentOf(pl));
                    Tx(F(30, FW_MEDIUM), tm, X(cw / 2), Y(ty + 86), TA_CENTER);
                    Tx(F(13, FW_MEDIUM), dl, X(cw / 2), Y(ty + 110), TA_CENTER, 1);
                }
            }
            break; }        case W_GITHUB: {   // Pulse GitHub: you, the year's total, the last weeks day by day; 2x2 adds the 13 weeks' total,
                           // public repos and the best day
            const int NW = gh.weeks;
            static const uint32_t greens[5] = {0, 0x0E4429, 0x006D32, 0x26A641, 0x39D353};   // GitHub's dark-theme greens
            static const int shade[5] = {0, 90, 140, 200, 255};                               // one colour: by strength
            auto cells = [&](double x0, double y0, double pitch, double cell, int weeks, bool down) {   // down: weeks run down
                weeks = std::min(weeks, NW);
                for (int w = 0; w < weeks; w++) for (int d = 0; d < 7; d++) {
                    const wchar_t lv = gh.levels[size_t(d) * NW + size_t(NW - weeks + w)]; if (lv < L'0' || lv > L'4') continue;
                    const double x = down ? x0 + d * pitch : x0 + w * pitch, y = down ? y0 + w * pitch : y0 + d * pitch;
                    const RectF rc(float(DX(x)), float(DY(y)), float(K(cell * f)), float(K(cell * f)));
                    const int l = lv - L'0'; const float rad = float(cell * 0.21 * f * k);
                    if (!l) { ghEmpty.push_back(rc); continue; }
                    add(pt.mode ? pt.rgb : greens[l], pt.mode ? shade[l] : 255, [=](Graphics& g) {
                        SolidBrush b(Color(255, 255, 255, 255)); GraphicsPath p; const float dd = std::min(rad * 2, rc.Width);
                        p.AddArc(rc.X, rc.Y, dd, dd, 180, 90); p.AddArc(rc.X + rc.Width - dd, rc.Y, dd, dd, 270, 90);
                        p.AddArc(rc.X + rc.Width - dd, rc.Y + rc.Height - dd, dd, dd, 0, 90); p.AddArc(rc.X, rc.Y + rc.Height - dd, dd, dd, 90, 90);
                        p.CloseFigure(); g.FillPath(&b, &p); });
                }
                ghR = float(cell * 0.21 * f * k);
            };
            const std::wstring user = UserStr(L"GitHubUser", L"GitHub"), total = thousands(gh.year ? gh.year : gh.sum);
            HFONT fU = DP(8.5, FW_MEDIUM), fT = DP(7.5, FW_NORMAL);
            if (wide && tall) {                                              // Pulse: exactly
                Tx(fU, user, DX(15), DT(11, 8.5), TA_LEFT);
                Tx(fT, total + L" in the last year", DX(236), DT(12, 7.5), TA_RIGHT, 1);
                cells(18.05, 44, 16.9, 14, 13, false);
                hairAt(167);
                const std::wstring nums[3] = {thousands(gh.sum), gh.repos >= 0 ? std::to_wstring(gh.repos) : L"\x2014", std::to_wstring(gh.best)};
                const wchar_t* labels[3] = {L"contributions", L"repos", L"best day"};
                for (int i = 0; i < 3; i++) {
                    Tx(DP(17, FW_BOLD), nums[i], DX(42 + 84 * i), DT(178, 17), TA_CENTER);
                    Tx(fT, labels[i], DX(42 + 84 * i), DT(208, 7.5), TA_CENTER, 1);
                }
            } else if (tall) {                                               // 1x2: weeks run down, the numbers under them
                Tx(fU, Fit(fU, user, K(92 * f)), DX(14), DT(11, 8.5), TA_LEFT);
                Tx(fT, Fit(fT, total + L" in the last year", K(92 * f)), DX(14), DT(25, 7.5), TA_LEFT, 1);
                cells(14, 46, 13.1, 10.9, 8, true);
                hairAt(161);
                const std::wstring nums[3] = {thousands(gh.sum), gh.repos >= 0 ? std::to_wstring(gh.repos) : L"\x2014", std::to_wstring(gh.best)};
                const wchar_t* labels[3] = {L"13 weeks", L"repos", L"best day"};
                for (int i = 0; i < 3; i++) {
                    const double mid = 180 + 26 * i;
                    Tx(DP(13, FW_BOLD), nums[i], DX(14), DM(mid, 13), TA_LEFT);
                    Tx(fT, labels[i], DX(106), DM(mid, 7.5), TA_RIGHT, 1);
                }
            } else {                                                         // 1x1, 2x1: as many recent weeks as fit
                Tx(fU, Fit(fU, user, K((wide ? 130 : 92) * f)), DX(14), DT(11, 8.5), TA_LEFT);
                if (wide) Tx(fT, total + L" in the last year", DX(LW - 14), DT(12, 7.5), TA_RIGHT, 1);
                const double pitch = 11, cell = 9.2;
                const int weeks = std::min(NW, int((LW - 28 - cell) / pitch) + 1);
                cells((LW - (weeks - 1) * pitch - cell) / 2, 32, pitch, cell, weeks, false);
            }
            break; }
        case W_IMAGE: case W_IMAGE2: case W_IMAGE3: case W_IMAGE4:
            pics.push_back({RectF(float(K(pl.x)), float(K(pl.y)), float(K(pl.w)), float(K(pl.h))), imgPaths[pl.id - W_IMAGE]}); break;
        case W_QUOTE: {   // a wise quote, a new one each day: as large as fits, the author under it
            static const wchar_t* Q[][2] = {
                {L"The happiness of your life depends upon the quality of your thoughts.", L"Marcus Aurelius"},
                {L"Waste no more time arguing what a good man should be. Be one.", L"Marcus Aurelius"},
                {L"What stands in the way becomes the way.", L"Marcus Aurelius"},
                {L"Very little is needed to make a happy life.", L"Marcus Aurelius"},
                {L"If it is not right, do not do it; if it is not true, do not say it.", L"Marcus Aurelius"},
                {L"The best revenge is not to be like your enemy.", L"Marcus Aurelius"},
                {L"Dwell on the beauty of life. Watch the stars, and see yourself running with them.", L"Marcus Aurelius"},
                {L"We suffer more often in imagination than in reality.", L"Seneca"},
                {L"While we are postponing, life speeds by.", L"Seneca"},
                {L"It is not that we have a short time to live, but that we waste a lot of it.", L"Seneca"},
                {L"Difficulties strengthen the mind, as labour does the body.", L"Seneca"},
                {L"He who is brave is free.", L"Seneca"},
                {L"First say to yourself what you would be; and then do what you have to do.", L"Epictetus"},
                {L"No man is free who is not master of himself.", L"Epictetus"},
                {L"Make the best use of what is in your power, and take the rest as it happens.", L"Epictetus"},
                {L"Wealth consists not in having great possessions, but in having few wants.", L"Epictetus"},
                {L"The journey of a thousand miles begins with one step.", L"Lao Tzu"},
                {L"Knowing others is intelligence; knowing yourself is true wisdom.", L"Lao Tzu"},
                {L"Nature does not hurry, yet everything is accomplished.", L"Lao Tzu"},
                {L"Real knowledge is to know the extent of one's ignorance.", L"Confucius"},
                {L"To know what you know and what you do not know, that is true knowledge.", L"Confucius"},
                {L"Everything has beauty, but not everyone sees it.", L"Confucius"},
                {L"The unexamined life is not worth living.", L"Socrates"},
                {L"Philosophy begins in wonder.", L"Plato"},
                {L"Well begun is half done.", L"Aristotle"},
                {L"Happiness depends upon ourselves.", L"Aristotle"},
                {L"We are what we repeatedly do. Excellence, then, is not an act, but a habit.", L"Will Durant"},
                {L"No man ever steps in the same river twice.", L"Heraclitus"},
                {L"Well done is better than well said.", L"Benjamin Franklin"},
                {L"An investment in knowledge pays the best interest.", L"Benjamin Franklin"},
                {L"Lost time is never found again.", L"Benjamin Franklin"},
                {L"Energy and persistence conquer all things.", L"Benjamin Franklin"},
                {L"He who has a why to live can bear almost any how.", L"Friedrich Nietzsche"},
                {L"Life can only be understood backwards; but it must be lived forwards.", L"S\x00F8ren Kierkegaard"},
                {L"Act as if what you do makes a difference. It does.", L"William James"},
                {L"Do what you can, with what you have, where you are.", L"Theodore Roosevelt"},
                {L"Not all those who wander are lost.", L"J. R. R. Tolkien"},
                {L"Courage is grace under pressure.", L"Ernest Hemingway"},
                {L"Imagination is more important than knowledge.", L"Albert Einstein"},
                {L"Life is like riding a bicycle. To keep your balance you must keep moving.", L"Albert Einstein"},
                {L"The only way to make sense out of change is to plunge into it, move with it, and join the dance.", L"Alan Watts"},
                {L"Go confidently in the direction of your dreams.", L"Henry David Thoreau"},
                {L"Patience is bitter, but its fruit is sweet.", L"Jean-Jacques Rousseau"},
                {L"I think, therefore I am.", L"Ren\x00E9 Descartes"},
                {L"The best time to plant a tree was twenty years ago. The second best time is now.", L"Chinese proverb"},
                {L"Fall seven times, stand up eight.", L"Japanese proverb"},
                {L"Little by little, one goes far.", L"Spanish proverb"},
            };
            const int nq = int(sizeof Q / sizeof Q[0]);
            FILETIME lt; SystemTimeToFileTime(&st, &lt);
            const ULONGLONG dayNo = ULARGE_INTEGER{{lt.dwLowDateTime, lt.dwHighDateTime}}.QuadPart / 864000000000ULL;
            const auto& q = Q[(dayNo * 17) % nq];   // a stride: neighbouring days aren't neighbouring quotes
            const double LH = pl.h / f, boxW = LW - 28, top = 38, boxH = LH - top - 30;
            Tx(DP(wide || tall ? 30 : 24, FW_BOLD), L"\x201C", DX(12), DT(wide || tall ? -6 : -4, wide || tall ? 30 : 24), TA_LEFT, 3, accent);
            double size = wide && tall ? 15 : wide || tall ? 11 : 8.5; std::vector<std::wstring> lines; HFONT fq = nullptr;
            for (; size >= 6; size -= 0.5) {   // the largest size at which it fits
                fq = DP(size, FW_MEDIUM); lines = wrap(fq, q[0], K(boxW * f));
                if (lines.size() * size * 1.75 <= boxH) break;
            }
            for (size_t i = 0; i < lines.size(); i++) Tx(fq, lines[i], DX(14), DT(top + i * size * 1.75, size), TA_LEFT);
            Tx(DP(7.5, FW_NORMAL), L"\x2014 " + std::wstring(q[1]), DX(14), DT(LH - 22, 7.5), TA_LEFT, 1);
            break; }        }
    }
    onCard = false;
    auto roundRect = [](GraphicsPath& p, const RectF& r, float rad) {
        float d = std::min(rad * 2, std::min(r.Width, r.Height));
        if (d < 1) { p.AddRectangle(r); return; }
        p.AddArc(r.X, r.Y, d, d, 180, 90); p.AddArc(r.X + r.Width - d, r.Y, d, d, 270, 90);
        p.AddArc(r.X + r.Width - d, r.Y + r.Height - d, d, d, 0, 90); p.AddArc(r.X, r.Y + r.Height - d, d, d, 90, 90); p.CloseFigure();
    };
    auto cardOf = [&](const Placed& pl) { return RectF(float(K(pl.x)), float(K(pl.y)), float(K(pl.w)), float(K(pl.h))); };
    const float cardRadius = float(K(17 * f));   // Pulse's corner (Radius 17)

    // ---------- passes (back to front) ----------
    pass([&] { Graphics g(m.dc); g.SetSmoothingMode(SmoothingModeAntiAlias); SolidBrush b(Color(255, 255, 255, 255));
               for (auto& pl : lay) if (!isImage(pl.id)) { GraphicsPath p; Squircle(p, cardOf(pl), cardRadius); g.FillPath(&b, &p); } },
         GetRValue(bgRef), GetGValue(bgRef), GetBValue(bgRef), 225);                                       // the card: Pulse's black, or the chosen background
    for (auto& pc : pics) {   // the user's pictures (framed by LiveWall Settings), each filling its card
        const RectF imgRect = pc.first; Bitmap src(pc.second.c_str());
        if (src.GetLastStatus() == Ok) {
            const int ix = int(imgRect.X), iy = int(imgRect.Y), iw = int(imgRect.Width), ih = int(imgRect.Height);
            Dib pic(iw, ih); RECT prc{0, 0, iw, ih}; DrawFill(pic.dc, &src, prc); GdiFlush();   // cover: any shape of picture fills it
            m.Clear();
            { Graphics g(m.dc); g.SetSmoothingMode(SmoothingModeAntiAlias); SolidBrush b(Color(255, 255, 255, 255)); GraphicsPath p; Squircle(p, imgRect, cardRadius); g.FillPath(&b, &p); }
            GdiFlush();
            for (int y = 0; y < ih; y++) for (int x = 0; x < iw; x++) {
                const int sx = ix + x, sy = iy + y; if (sx < 0 || sy < 0 || sx >= W || sy >= H) continue;
                const int cov = m.px[size_t(sy) * W + sx] >> 8 & 255; if (!cov) continue;
                const uint32_t c = pic.px[size_t(y) * iw + x];
                Blend(out.px[size_t(sy) * W + sx], c >> 16 & 255, c >> 8 & 255, c & 255, cov);
            }
        }
    }
    // its edge: Pulse's grey, or a coloured border (LiveWall Settings): each widget's colour, the wallpaper's, or one picked
    const DWORD border = UserSetting(L"WidgetBorder", 0);
    auto edgeOf = [&](const Placed& pl) -> uint32_t {
        COLORREF c;
        switch (border) {
        case 1:   // its colour: picked, or (colourful) the one it's drawn in
            if (paintOf(pl).mode) return paintOf(pl).rgb;
            return pl.id == W_ANALOG ? (aFace0() ? 0xFF4F00u : 0xFF9F0Au) : pl.id == W_BATT ? 0x34C759u : pl.id == W_GITHUB ? 0x39D353u : accentOf(pl);
        case 2: c = Tone(0.62, 0.55, 0.85); break;
        case 3: c = COLORREF(UserSetting(L"WidgetBorderColor", 0xFF840A)); break;
        default: return 0x46484E;   // 70, 72, 78
        }
        return uint32_t(GetRValue(c)) << 16 | uint32_t(GetGValue(c)) << 8 | GetBValue(c);
    };
    const float edgeW = float(border ? std::max(1.5, 2 * k) : std::max(1.0, k));
    std::map<uint32_t, std::vector<RectF>> edges;   // one pass per colour
    for (auto& pl : lay) { RectF r = cardOf(pl); r.Inflate(-edgeW / 2, -edgeW / 2); edges[edgeOf(pl)].push_back(r); }
    for (auto& [rgb, rects] : edges)
        pass([&] { Graphics g(m.dc); g.SetSmoothingMode(SmoothingModeAntiAlias); Pen e(Color(255, 255, 255, 255), edgeW);
                   for (auto& r : rects) { GraphicsPath p; Squircle(p, r, cardRadius); g.DrawPath(&e, &p); } },
             R8(rgb), G8(rgb), B8(rgb), 255);
    if (analog) {
        pass([&] { Graphics g(m.dc); g.SetSmoothingMode(SmoothingModeAntiAlias); SolidBrush b(Color(255, 255, 255, 255));
                   g.FillEllipse(&b, acx - ar, acy - ar, 2 * ar, 2 * ar); }, 0, 0, 0, 228);                       // the face: black
        auto ticks = [&](bool hours) {   // minute ticks round the edge; without minute numbers the hours' are longer
            Graphics g(m.dc); g.SetSmoothingMode(SmoothingModeAntiAlias);
            Pen p(Color(255, 255, 255, 255), float(std::max(1.0, ar * (hours ? 0.022 : 0.012))));
            for (int i = 0; i < 60; i++) {
                const bool h = i % 5 == 0; if (h != hours || (h && aMinNums)) continue;
                const double ang = (i * 6 - 90) * 3.14159265 / 180, r0 = h ? 0.875 : 0.93;
                g.DrawLine(&p, float(acx + cos(ang) * ar * r0), float(acy + sin(ang) * ar * r0), float(acx + cos(ang) * ar * 0.985), float(acy + sin(ang) * ar * 0.985));
            }
        };
        if (aFace == 1) {   // sport: crosshair and an inner circle, minute ticks (red for the minutes gone this hour), an orange ring
            pass([&] { Graphics g(m.dc); g.SetSmoothingMode(SmoothingModeAntiAlias); Pen p(Color(255, 255, 255, 255), float(std::max(1.0, ar * 0.008)));
                       const float e = float(ar * 0.9), c0 = float(ar * 0.2);
                       g.DrawLine(&p, acx - e, float(acy), acx + e, float(acy)); g.DrawLine(&p, float(acx), acy - e, float(acx), acy + e);
                       g.DrawEllipse(&p, acx - c0, acy - c0, 2 * c0, 2 * c0); }, 255, 255, 255, 70);
            auto sticks = [&](bool gone) {
                Graphics g(m.dc); g.SetSmoothingMode(SmoothingModeAntiAlias);
                for (int i = 0; i < 60; i++) {
                    if ((i <= st.wMinute) != gone) continue;
                    const bool h = i % 5 == 0; const double ang = (i * 6 - 90) * 3.14159265 / 180, r0 = h ? 0.87 : 0.92;
                    Pen p(Color(255, 255, 255, 255), float(std::max(1.0, ar * (h ? 0.016 : 0.011))));
                    g.DrawLine(&p, float(acx + cos(ang) * ar * r0), float(acy + sin(ang) * ar * r0), float(acx + cos(ang) * ar * 0.98), float(acy + sin(ang) * ar * 0.98));
                }
            };
            pass([&] { sticks(false); }, 255, 255, 255, 110);
            pass([&] { sticks(true); }, int(aAccent2 >> 16), int(aAccent2 >> 8 & 255), int(aAccent2 & 255), 255);
            pass([&] { Graphics g(m.dc); g.SetSmoothingMode(SmoothingModeAntiAlias); Pen p(Color(255, 255, 255, 255), float(std::max(1.5, ar * 0.045)));
                       const float rr0 = float(ar * 0.6); g.DrawEllipse(&p, acx - rr0, acy - rr0, 2 * rr0, 2 * rr0); }, int(aAccent >> 16), int(aAccent >> 8 & 255), int(aAccent & 255), 255);
        } else {
            pass([&] { ticks(false); }, 255, 255, 255, 120);
            pass([&] { ticks(true); }, 255, 255, 255, 238);
        }
    }
    if (!tracks.empty())
        pass([&] { Graphics g(m.dc); g.SetSmoothingMode(SmoothingModeAntiAlias);
                   for (auto& t : tracks) { Pen p(Color(255, 255, 255, 255), t.sw); g.DrawEllipse(&p, float(t.cx - t.r), float(t.cy - t.r), float(2 * t.r), float(2 * t.r)); } },
             R8(cardLine), G8(cardLine), B8(cardLine), 26);                                                // ring tracks, empty places
    auto pills = [&](const std::vector<RectF>& v) { Graphics g(m.dc); g.SetSmoothingMode(SmoothingModeAntiAlias); SolidBrush b(Color(255, 255, 255, 255));
                                                    for (auto& r : v) { GraphicsPath p; roundRect(p, r, r.Height / 2); g.FillPath(&b, &p); } };
    if (!hair.empty()) pass([&] { Graphics g(m.dc); SolidBrush b(Color(255, 255, 255, 255)); for (auto& r : hair) g.FillRectangle(&b, r); }, R8(cardLine), G8(cardLine), B8(cardLine), 20);
    if (!barTrack.empty()) pass([&] { pills(barTrack); }, R8(cardLine), G8(cardLine), B8(cardLine), 26);
    if (!ghEmpty.empty()) pass([&] { Graphics g(m.dc); g.SetSmoothingMode(SmoothingModeAntiAlias); SolidBrush b(Color(255, 255, 255, 255));
                                     for (auto& r : ghEmpty) { GraphicsPath p; roundRect(p, r, ghR); g.FillPath(&b, &p); } }, R8(cardLine), G8(cardLine), B8(cardLine), 18);
    { m.Clear(); drawTexts(-1, 0, lightCard ? 0 : -1); GdiFlush(); Shadow(out, Grab(m), std::max(1, K(2)), std::max(1, K(1)), 90); }   // tight text shadow
    pass([&] {                                                                                          // ink: bars, the music disc, rain
        if (!barFill.empty()) pills(barFill);
        Graphics g(m.dc); g.SetSmoothingMode(SmoothingModeAntiAlias); SolidBrush b(Color(255, 255, 255, 255));
        if (music) g.FillEllipse(&b, float(tcx - tcr), float(tcy - tcr), float(2 * tcr), float(2 * tcr));
        Pen rp(Color(255, 255, 255, 255), float(std::max(1.0, 1.6 * f * k))); rp.SetStartCap(LineCapRound); rp.SetEndCap(LineCapRound);
        for (auto& d : drops) g.DrawLine(&rp, d.first, d.second);
    }, R8(cardInk), G8(cardInk), B8(cardInk), 255);
    for (auto& kv : paint) {                                                                            // every coloured part, a colour at a time
        const uint32_t c = kv.first; auto& fns = kv.second;
        pass([&] { Graphics g(m.dc); g.SetSmoothingMode(SmoothingModeAntiAlias); for (auto& fn : fns) fn(g); }, int(c >> 16 & 255), int(c >> 8 & 255), int(c & 255), int(c >> 24));
    }
    if (lightCard) {   // dark text on light cards; the clock's and greeting's stay light
        pass([&] { drawTexts(0, 0, 0); }, 237, 238, 240, 255); pass([&] { drawTexts(0, 0, 1); }, R8(cardInk), G8(cardInk), B8(cardInk), 255);
        pass([&] { drawTexts(1, 0, 0); }, 150, 155, 164, 255); pass([&] { drawTexts(1, 0, 1); }, R8(cardMuted), G8(cardMuted), B8(cardMuted), 255);
    } else {
        pass([&] { drawTexts(0); }, 237, 238, 240, 255);   // Pulse ink
        pass([&] { drawTexts(1); }, 150, 155, 164, 255);   // Pulse muted
    }
    std::vector<uint32_t> tints; for (auto& t : texts) if (t.ink == 3 && std::find(tints.begin(), tints.end(), t.rgb) == tints.end()) tints.push_back(t.rgb);
    for (uint32_t c : tints) pass([&] { drawTexts(3, c); }, int(c >> 16), int(c >> 8 & 255), int(c & 255), 255);   // coloured text
    pass([&] { drawTexts(2); }, 0, 0, 0, 255);    if (analog) {   // the hands: a thin stem from the centre, then a thick rounded blade; a soft shadow; an orange centre
        auto hands = [&] {
            Graphics g(m.dc); g.SetSmoothingMode(SmoothingModeAntiAlias);
            auto hand = [&](double dg, double len) {
                const double r = dg * 3.14159265 / 180, c = cos(r), sn = sin(r), s0 = 0.17;
                Pen stem(Color(255, 255, 255, 255), float(std::max(1.0, ar * 0.035))); stem.SetStartCap(LineCapRound); stem.SetEndCap(LineCapRound);
                g.DrawLine(&stem, float(acx), float(acy), float(acx + c * ar * s0), float(acy + sn * ar * s0));
                Pen blade(Color(255, 255, 255, 255), float(ar * 0.078)); blade.SetStartCap(LineCapRound); blade.SetEndCap(LineCapRound);
                g.DrawLine(&blade, float(acx + c * ar * s0), float(acy + sn * ar * s0), float(acx + c * ar * len), float(acy + sn * ar * len));
            };
            hand(((st.wHour % 12) + st.wMinute / 60.0) * 30 - 90, 0.52);
            hand(st.wMinute * 6 - 90, 0.86);
        };
        auto dot = [&](double f) { return [&, f] { Graphics g(m.dc); g.SetSmoothingMode(SmoothingModeAntiAlias); SolidBrush b(Color(255, 255, 255, 255));
                                                   const float r = float(std::max(1.5, ar * f)); g.FillEllipse(&b, acx - r, acy - r, 2 * r, 2 * r); }; };
        if (aFace == 1) {   // sport: a thin line, then a hollow sword blade
            auto swords = [&](bool fill) {
                Graphics g(m.dc); g.SetSmoothingMode(SmoothingModeAntiAlias);
                Pen line(Color(255, 255, 255, 255), float(std::max(1.0, ar * 0.016))); line.SetLineJoin(LineJoinRound);
                SolidBrush b(Color(255, 255, 255, 255));
                auto sword = [&](double dg, double l0, double l1) {
                    const double r = dg * 3.14159265 / 180, c = cos(r), sn = sin(r), w = ar * 0.034;
                    auto P = [&](double along, double side) { return PointF(float(acx + c * ar * along - sn * side), float(acy + sn * ar * along + c * side)); };
                    PointF pts[6] = {P(l0, 0), P(l0 + 0.04, w), P(l1 - 0.05, w), P(l1, 0), P(l1 - 0.05, -w), P(l0 + 0.04, -w)};
                    if (fill) { g.FillPolygon(&b, pts, 6); return; }
                    g.DrawLine(&line, float(acx), float(acy), pts[0].X, pts[0].Y);
                    g.DrawPolygon(&line, pts, 6);
                };
                sword(((st.wHour % 12) + st.wMinute / 60.0) * 30 - 90, 0.36, 0.58);
                sword(st.wMinute * 6 - 90, 0.56, 0.88);
            };
            pass([&] { swords(true); }, 0, 0, 0, 255);      // hollow: black inside
            pass([&] { swords(false); }, 255, 255, 255, 245);
            pass(dot(0.05), 255, 255, 255, 255);
            pass(dot(0.022), 0, 0, 0, 255);
        } else {
            { m.Clear(); hands(); GdiFlush(); Shadow(out, Grab(m), std::max(1, int(ar * 0.04)), std::max(1, int(ar * 0.02)), 150); }
            pass(hands, 255, 255, 255, 250);
            pass(dot(0.06), 255, 159, 10, 255);   // orange centre
            pass(dot(0.028), 0, 0, 0, 255);       // its pin
        }
    }
    for (HFONT f : fonts) DeleteObject(f);
}

static void ShowLayer(Dib& d, BYTE alpha) {   // a premultiplied picture into the overlay window
    POINT pt{gL.mon.left, gL.mon.top}, zero{0, 0}; SIZE sz{d.w, d.h};
    BLENDFUNCTION bf{AC_SRC_OVER, 0, alpha, AC_SRC_ALPHA};
    HDC scr = GetDC(nullptr);
    UpdateLayeredWindow(gL.over, scr, &pt, &sz, d.dc, &zero, 0, &bf, ULW_ALPHA);
    ReleaseDC(nullptr, scr);
}
// The lock video window's own picture: the still, shown the moment the lock comes up. The video, drawn over it by
// DirectComposition, covers it from its first frame, and the still shows again whenever the video is unloaded.
static void StillLayer(HWND h, RECT m, Gdiplus::Bitmap* still) {
    Dib d(m.right - m.left, m.bottom - m.top); d.Clear();
    if (still) {
        RECT rc{0, 0, d.w, d.h}; DrawFill(d.dc, still, rc); GdiFlush();
        for (size_t i = 0, n = size_t(d.w) * d.h; i < n; i++) d.px[i] |= 0xFF000000u;
    }
    POINT pt{m.left, m.top}, zero{0, 0}; SIZE sz{d.w, d.h}; BLENDFUNCTION bf{AC_SRC_OVER, 0, 255, AC_SRC_ALPHA};
    UpdateLayeredWindow(h, nullptr, &pt, &sz, d.dc, &zero, 0, &bf, ULW_ALPHA);
}
// The resolution or the main monitor changed (perhaps while parked): both windows, the still, the mask and the video
// take the new size. Physical pixels throughout, so Windows' display scaling (100%, 125%, ...) changes nothing.
static void FitScreen() {
    RECT m = PrimaryRect(); if (IsRectEmpty(&m) || EqualRect(&m, &gL.mon)) return;
    Log(L"lock: screen is now %ldx%ld (was %ldx%ld)", m.right - m.left, m.bottom - m.top, gL.mon.right - gL.mon.left, gL.mon.bottom - gL.mon.top);
    gL.mon = m;
    for (HWND w : {gL.video, gL.over}) SetWindowPos(w, nullptr, m.left, m.top, m.right - m.left, m.bottom - m.top, SWP_NOZORDER | SWP_NOACTIVATE);
    LoadDepth(gL.mask, m.right - m.left, m.bottom - m.top);
    if (!gL.preview) StillLayer(gL.video, m, gL.player.poster);
    gL.player.Fit();
}
static Dib* gOverlay;   // the clock and widgets as last drawn, kept only while the lock screen is up (the fade starts from it)

// ---------- clock animations (LiveWall Settings: ClockAnim 1 flip, 2 draw-in), only while the lock screen is up ----------
// Played in the overlay picture itself, over the changing digits only (the window is told just that part changed),
// ~60 frames a second for about a second. Flip: when the minute changes, each changed digit's top half falls over
// like a split-flap clock's and the new bottom half settles. Draw-in: when the lock screen comes up (and for the
// digits that change), a pen traces the digits' outlines and they fill in as it lifts.
enum { T_ANIM = 16 };
static struct ClockAnim {
    int kind = 0; DWORD ms = 0;
    RECT box{}; std::vector<RECT> cells;                               // where it plays; each animated digit's box
    std::vector<uint32_t> o, n, b;                                     // the box: old picture, new picture, no digits
    int hinge = 0;                                                     // flip: the fold, half-way down the digits
    std::vector<std::vector<Gdiplus::PointF>> figs;                    // draw-in: the outlines being traced
    std::vector<std::vector<float>> lens;                              //   their length so far at each point
    COLORREF col = 0; float penW = 2; std::unique_ptr<Dib> ink;        //   the pen: the clock's colour, width; what it drew
    bool depth = false;                                                //   behind the buildings, like the digits
    int pattern = 0; std::vector<int> figCell;                         //   DrawPattern; each outline's cell
    // Its clock runs on frames actually shown: it starts at the first one, and a stall (the lock transition, the video
    // loading at the lock) moves it on by one frame's time at most, so no part of it is skipped.
    bool started = false; DWORD last = 0, played = 0, begun = 0; int frames = 0; double drawMs = 0;
} gAnim;
static std::vector<uint32_t> CutBox(const uint32_t* px, int W, const RECT& r, int y0 = 0) {   // rows of px start at y0
    std::vector<uint32_t> v; v.reserve(size_t(r.right - r.left) * (r.bottom - r.top));
    for (int y = r.top; y < r.bottom; y++) v.insert(v.end(), px + size_t(y - y0) * W + r.left, px + size_t(y - y0) * W + r.right);
    return v;
}
static void ShowPart(Dib& d, RECT r) {   // the overlay window: only r changed
    POINT zero{0, 0}; SIZE sz{d.w, d.h}; BLENDFUNCTION bf{AC_SRC_OVER, 0, 255, AC_SRC_ALPHA};
    UPDATELAYEREDWINDOWINFO u{sizeof(UPDATELAYEREDWINDOWINFO), nullptr, nullptr, &sz, d.dc, &zero, 0, &bf, ULW_ALPHA, &r};
    if (!UpdateLayeredWindowIndirect(gL.over, &u)) ShowLayer(d, 255);
}
static void AnimEnd() {   // the final picture back in place (not shown: the caller does that)
    if (!gAnim.kind) return;
    KillTimer(gL.video, T_ANIM);
    const RECT& B = gAnim.box; const int bw = B.right - B.left;
    if (gOverlay && gAnim.n.size() == size_t(bw) * (B.bottom - B.top))
        for (int y = B.top; y < B.bottom; y++) memcpy(gOverlay->px + size_t(y) * gOverlay->w + B.left, &gAnim.n[size_t(y - B.top) * bw], size_t(bw) * 4);
    gAnim = ClockAnim{};
}
static void AnimDraw(double t) {   // frame t (0..1) into the overlay picture
    using namespace Gdiplus;
    Dib& d = *gOverlay; const int W = d.w; const RECT B = gAnim.box; const int bw = B.right - B.left;
    auto at = [&](const std::vector<uint32_t>& v, int x, int y) { return v[size_t(y - B.top) * bw + (x - B.left)]; };
    auto dark = [](uint32_t p, int s) {   // premultiplied: darker, same coverage
        const int k = 255 - s; return (p & 0xFF000000u) | ((p >> 16 & 255) * k / 255) << 16 | ((p >> 8 & 255) * k / 255) << 8 | (p & 255) * k / 255;
    };
    if (gAnim.kind == 1) {
        for (const RECT& c : gAnim.cells) {
            const int y0 = c.top, y1 = c.bottom, hm = std::clamp(gAnim.hinge, y0 + 1, y1 - 1);
            const bool falling = t < 0.5;
            double q = falling ? t / 0.5 : (t - 0.5) / 0.5;
            q = falling ? q * q : 1 - (1 - q) * (1 - q);                  // falls faster and faster, then settles
            const double edge = falling ? hm - (hm - y0) * (1 - q) : hm + (y1 - hm) * q;   // the flap's far edge
            const int shade = int(120 * (falling ? q : 1 - q));           // darkest when edge-on
            for (int y = y0; y < y1; y++) {
                uint32_t* row = d.px + size_t(y) * W;
                for (int x = c.left; x < c.right; x++) {
                    uint32_t p;
                    if (falling) {
                        if (y >= hm) p = at(gAnim.o, x, y);                // the old bottom half, still there
                        else if (y < edge) p = at(gAnim.n, x, y);          // the new top half, behind the falling flap
                        else p = dark(at(gAnim.o, x, std::clamp(int(hm - (hm - y) * (hm - y0) / std::max(1.0, hm - edge)), y0, hm - 1)), shade);
                    } else {
                        if (y < hm) p = at(gAnim.n, x, y);
                        else if (y < edge) p = dark(at(gAnim.n, x, std::clamp(int(hm + (y - hm) * (y1 - hm) / std::max(1.0, edge - hm)), hm, y1 - 1)), shade);
                        else p = at(gAnim.o, x, y);
                    }
                    row[x] = p;
                }
            }
        }
        return;
    }
    // Draw-in, in one of the patterns (LiveWall Settings: DrawPattern). Each animated digit has a box (cell) and its
    // own progress u: all together, or one after another for Write. The pen patterns (trace, write, neon; liquid's
    // glass) draw the outlines into `ink`; the digit fills in as the pen lifts, or shows through a mask (liquid, brush,
    // dissolve).
    enum { TRACE, WRITE, NEON, LIQUID, BRUSH, DISSOLVE };
    const int pat = gAnim.pattern; const size_t K = gAnim.cells.size();
    auto ease = [](double v) { v = std::clamp(v, 0.0, 1.0); return v * v * (3 - 2 * v); };
    const double stag = pat == WRITE && K > 1 ? 0.5 / K : 0;   // Write: each digit starts this much after the one before
    auto uOf = [&](size_t c) { return std::clamp((t - c * stag) / (1 - (K - 1) * stag), 0.0, 1.0); };
    const bool pen = pat == TRACE || pat == WRITE || pat == NEON || pat == LIQUID;
    if (pen) {
        Dib& ink = *gAnim.ink; ink.Clear();
        Graphics g(ink.dc); g.SetSmoothingMode(SmoothingModeAntiAlias); g.TranslateTransform(-float(B.left), -float(B.top));
        auto mkPen = [](float w, int a) { auto* p = new Pen(Color(BYTE(a), 255, 255, 255), w); p->SetLineJoin(LineJoinRound); p->SetStartCap(LineCapRound); p->SetEndCap(LineCapRound); return std::unique_ptr<Pen>(p); };
        auto core = mkPen(pat == NEON ? gAnim.penW * 0.8f : pat == LIQUID ? gAnim.penW * 0.6f : gAnim.penW, 255);
        auto glow = mkPen(gAnim.penW * 4.f, 70), glow2 = mkPen(gAnim.penW * 2.2f, 110);   // neon: soft light round the line
        std::vector<PointF> part;
        for (size_t i = 0; i < gAnim.figs.size(); i++) {
            const auto& P = gAnim.figs[i]; const auto& L = gAnim.lens[i];
            if (P.size() < 2) continue;
            const double u = uOf(size_t(gAnim.figCell[i]));
            const float upto = float(pat == LIQUID ? ease(u / 0.35) : ease(u / 0.7)) * L.back();   // liquid: the glass first, quickly
            part.clear(); part.push_back(P[0]);
            for (size_t j = 1; j < P.size(); j++) {
                if (L[j] <= upto) { part.push_back(P[j]); continue; }
                const float w = (upto - L[j - 1]) / std::max(1e-3f, L[j] - L[j - 1]);
                part.push_back(PointF(P[j - 1].X + (P[j].X - P[j - 1].X) * w, P[j - 1].Y + (P[j].Y - P[j - 1].Y) * w));
                break;
            }
            if (part.size() < 2) continue;
            if (pat == NEON) { g.DrawLines(glow.get(), part.data(), int(part.size())); g.DrawLines(glow2.get(), part.data(), int(part.size())); }
            g.DrawLines(core.get(), part.data(), int(part.size()));
        }
    }
    GdiFlush();
    const bool dep = gAnim.depth && gL.depth.size() == size_t(W) * d.h;
    int R = GetRValue(gAnim.col), G = GetGValue(gAnim.col), Bl = GetBValue(gAnim.col);
    if (pat == NEON) { R += (255 - R) * 2 / 5; G += (255 - G) * 2 / 5; Bl += (255 - Bl) * 2 / 5; }   // a lit tube: brighter
    auto mix = [](uint32_t pb, uint32_t pn, double m) {   // premultiplied, m of the way from pb to pn
        uint32_t p = 0;
        for (int s = 0; s < 32; s += 8) { const int cb = pb >> s & 255, cn = pn >> s & 255; p |= uint32_t(cb + int((cn - cb) * m)) << s; }
        return p;
    };
    auto grain = [](int x, int y) {   // a fixed random number for each 2x2 block, 0..1
        uint32_t h = uint32_t(x >> 1) * 73856093u ^ uint32_t(y >> 1) * 19349663u; h ^= h >> 13; h *= 0x5bd1e995u; h ^= h >> 15;
        return (h & 0xFFFF) / 65535.0;
    };
    for (size_t ci = 0; ci < K; ci++) {
        const RECT& c = gAnim.cells[ci]; const double u = uOf(ci), e = ease(u);
        const double fill = ease((u - 0.55) / 0.45);                     // pen patterns: the digit fills as the pen lifts
        const double cw = std::max(1L, c.right - c.left), chh = std::max(1L, c.bottom - c.top);
        // liquid: a wavy surface rising from the bottom (higher than the top at the end, so all of it is under)
        const double A = gClk.capH * 0.035 * (1 - 0.6 * e), lam = std::max(8.0, gClk.capH * 0.45), level0 = c.bottom - (chh + 2 * A) * e;
        const double outline = pat == LIQUID ? 0.55 * (1 - ease((u - 0.8) / 0.2)) : 1 - fill;   // how much of the pen shows
        std::vector<double> surface;   // liquid: the surface's height in each column (the wave only changes across)
        if (pat == LIQUID) for (int x = c.left; x < c.right; x++) surface.push_back(level0 + A * sin(x * 6.2832 / lam + u * 9));
        for (int y = c.top; y < c.bottom; y++) {
            uint32_t* row = d.px + size_t(y) * W;
            for (int x = c.left; x < c.right; x++) {
                double m;
                switch (pat) {
                case LIQUID: m = std::clamp((y - surface[size_t(x - c.left)]) / 3 + 0.5, 0.0, 1.0); break;
                case BRUSH: { const double s = (x - c.left) / cw * 0.8 + (y - c.top) / chh * 0.2, E = -0.15 + 1.3 * e; m = std::clamp((E - s) / 0.15, 0.0, 1.0); break; }
                case DISSOLVE: m = std::clamp((e * 1.25 - grain(x, y)) / 0.25, 0.0, 1.0); break;
                default: m = fill;
                }
                uint32_t p = mix(at(gAnim.b, x, y), at(gAnim.n, x, y), m);
                if (pen && outline > 0) {
                    int cov = gAnim.ink->px[size_t(y - B.top) * bw + (x - B.left)] >> 8 & 255;
                    if (cov && dep) cov = cov * (255 - gL.depth[size_t(y) * W + x]) / 255;   // behind the buildings, like the digits
                    if (cov) Blend(p, R, G, Bl, int(cov * outline));
                }
                row[x] = p;
            }
        }
    }
}
// After a redraw: animate the digits that changed since `was` (all of them on a fresh lock screen, for draw-in).
static void AnimBegin(int kind, bool fresh, const std::vector<uint32_t>& prev, const ClockShape& was) {
    if (!gOverlay || gClk.cells.empty() || gClk.base.empty()) return;
    Dib& d = *gOverlay; const int W = d.w;
    const bool same = was.digs.size() == gClk.digs.size() && was.cells.size() == gClk.cells.size();
    if (kind == 1 && (prev.size() != size_t(W) * d.h || was.cells.empty())) return;   // a flip needs the old picture
    std::vector<int> which;
    for (int i = 0; i < int(gClk.digs.size()); i++) if ((kind == 2 && fresh) || !same || was.digs[i] != gClk.digs[i]) which.push_back(i);
    if (which.empty()) return;
    auto clampRow = [&](RECT r) { r.top = std::max<LONG>(r.top, gClk.baseY0); r.bottom = std::min<LONG>(r.bottom, gClk.baseY1); return r; };
    std::vector<RECT> cells;
    if (kind == 1 && !same) {   // a digit more or fewer (9:59 -> 10:00): the whole clock flips as one
        RECT u{}; for (const ClockShape* s : {&was, (const ClockShape*)&gClk}) for (const RECT& r : s->cells) UnionRect(&u, &u, &r);
        cells.push_back(clampRow(u));
    } else for (int i : which) { RECT r = gClk.cells[i]; if (same) UnionRect(&r, &r, &was.cells[i]); cells.push_back(clampRow(r)); }
    RECT box{}; for (const RECT& r : cells) UnionRect(&box, &box, &r);
    if (IsRectEmpty(&box)) return;
    gAnim = ClockAnim{};
    gAnim.kind = kind; gAnim.box = box; gAnim.cells = cells;
    gAnim.n = CutBox(d.px, W, box);
    gAnim.b = CutBox(gClk.base.data(), W, box, gClk.baseY0);
    if (kind == 1) { gAnim.o = CutBox(prev.data(), W, box); gAnim.hinge = gClk.top + gClk.capH / 2; gAnim.ms = 800; }
    else {
        gAnim.pattern = int(std::min<DWORD>(UserSetting(L"DrawPattern", 0), 5));
        for (size_t c = 0; c < which.size(); c++) for (auto& fg : gClk.figs[which[c]]) {   // cells are in digit order: left to right
            std::vector<float> L(fg.size(), 0.f);
            for (size_t j = 1; j < fg.size(); j++) L[j] = L[j - 1] + std::hypot(fg[j].X - fg[j - 1].X, fg[j].Y - fg[j - 1].Y);
            gAnim.figs.push_back(fg); gAnim.lens.push_back(std::move(L)); gAnim.figCell.push_back(int(c));
        }
        gAnim.col = gClk.col; gAnim.penW = std::max(1.5f, gClk.capH * 0.014f); gAnim.depth = DepthEnabled();
        gAnim.ink.reset(new Dib(box.right - box.left, box.bottom - box.top));
        static const DWORD MS[6] = {2000, 2000, 2200, 2200, 1400, 1500};   // trace, write, neon, liquid, brush, dissolve
        gAnim.ms = MS[gAnim.pattern] + (gAnim.pattern == 1 ? 250 * DWORD(which.size() - 1) : 0);
        if (!fresh) gAnim.ms = gAnim.ms * 4 / 5;   // a changing digit: a little quicker
    }
    gAnim.begun = GetTickCount();
    AnimDraw(0);   // its first frame: the caller shows it
    SetTimer(gL.video, T_ANIM, 15, nullptr);
}
static int gAnimMinute = -1; static bool gRedrawAfterAnim;   // the minute the playing animation shows; a redraw waiting for it
static void RenderOverlay();
static void AnimTick() {
    if (!gAnim.kind || !gOverlay) { KillTimer(gL.video, T_ANIM); gAnim = ClockAnim{}; return; }
    const DWORD now = GetTickCount();
    if (!gAnim.started) { gAnim.started = true; gAnim.last = now; }
    gAnim.played += std::min<DWORD>(now - gAnim.last, 40); gAnim.last = now;
    const double t = gAnim.played / double(gAnim.ms);
    const RECT box = gAnim.box;
    if (t >= 1) {
        static const wchar_t* NAMES[] = {L"trace", L"write", L"neon", L"liquid", L"brush", L"dissolve"};
        Log(L"clock anim: %ls, %zu digit(s), %d frames, %.1f ms to draw one, played in %lu ms (%lu ms after it began)",
            gAnim.kind == 1 ? L"flip" : NAMES[gAnim.pattern], gAnim.cells.size(), gAnim.frames, gAnim.frames ? gAnim.drawMs / gAnim.frames : 0.0,
            gAnim.played, now - gAnim.begun);
        AnimEnd();
        if (gRedrawAfterAnim) { gRedrawAfterAnim = false; RenderOverlay(); return; }   // the data that came in meanwhile
    } else {
        LARGE_INTEGER q0, q1, qf; QueryPerformanceFrequency(&qf); QueryPerformanceCounter(&q0);
        AnimDraw(t);
        QueryPerformanceCounter(&q1); gAnim.drawMs += (q1.QuadPart - q0.QuadPart) * 1000.0 / qf.QuadPart; gAnim.frames++;
    }
    ShowPart(*gOverlay, box);
}

static bool gShowAnim;   // the lock screen just came up: draw-in plays for the whole clock
static int MinuteNow() { SYSTEMTIME s; GetLocalTime(&s); return s.wHour * 60 + s.wMinute; }
static void RenderOverlay() {
    FitScreen();
    const int w = gL.mon.right - gL.mon.left, h = gL.mon.bottom - gL.mon.top;
    const bool fresh = gShowAnim; gShowAnim = false;
    if (!gL.shown) {   // parked all day: draw, hand it to the window, keep nothing
        AnimEnd(); gRedrawAfterAnim = false; delete gOverlay; gOverlay = nullptr; gClk = ClockShape{};
        Dib out(w, h); DrawOverlay(out); ShowLayer(out, 255); return;
    }
    // New widget data (weather, GitHub, the home server: fetched as the lock comes up) during an animation: the redraw
    // waits for it to finish, else the animation would be cut short. A new minute doesn't wait: its digits animate next.
    if (gAnim.kind && !fresh && MinuteNow() == gAnimMinute) {
        if (!gRedrawAfterAnim) Log(L"clock anim: a redraw waits for it to finish");
        gRedrawAfterAnim = true; return;
    }
    AnimEnd(); gRedrawAfterAnim = false;   // a redraw during one: it ends where it was going
    if (!gOverlay || gOverlay->w != w || gOverlay->h != h) { delete gOverlay; gOverlay = new Dib(w, h); gClk = ClockShape{}; }
    const int anim = gL.signin || gL.fading ? 0 : int(std::min<DWORD>(UserSetting(L"ClockAnim", 0), 2));
    if (!anim) gClk = ClockShape{};   // nothing to compare with when one is switched on
    std::vector<uint32_t> prev; ClockShape was;
    if (anim) {
        if (anim == 1 && fresh && gL.preview) {   // the preview: show the flip at once, from the minute before
            gWantClk = true; gMinuteShift = -1; DrawOverlay(*gOverlay); gMinuteShift = 0;
        }
        if (!gClk.cells.empty()) {
            was.digs = gClk.digs; was.cells = gClk.cells;
            if (anim == 1) prev.assign(gOverlay->px, gOverlay->px + size_t(w) * h);
        }
    }
    gWantClk = anim != 0;
    DrawOverlay(*gOverlay);
    gWantClk = false;
    if (anim) AnimBegin(anim, fresh, prev, was);
    if (gAnim.kind) gAnimMinute = MinuteNow();
    gClk.base.clear(); gClk.base.shrink_to_fit(); gClk.figs.clear(); gClk.figs.shrink_to_fit();   // kept: the digits and their boxes
    ShowLayer(*gOverlay, 255);
}
// The lock curtain: our video and clock above LogonUI. Windows won't raise our video window above LogonUI's window
// (it rewrites the request to "below it"), and that window draws Windows' own lock picture and clock. So LogonUI's
// window goes below ours instead. Keyboard focus stays with LogonUI; the sign-in layout puts it back on top.
static void CurtainOrder() {
    SetWindowPos(gL.video, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    SetWindowPos(gL.over, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    if (gL.preview) return;
    HWND logon = FindWindowW(L"LogonUI Logon Window", nullptr);
    BOOL ok = logon && SetWindowPos(logon, gL.video, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    static bool said; if (!said) { said = true; Log(L"lock: LogonUI window %p below the video -> %d (error %lu)", logon, ok, GetLastError()); }
}
static void LockShow(bool show) {
    gL.shown = show;
    if (!show) { AnimEnd(); delete gOverlay; gOverlay = nullptr; gClk = ClockShape{}; }
    ShowWindow(gL.video, show ? SW_SHOWNOACTIVATE : SW_HIDE);
    ShowWindow(gL.over, show ? SW_SHOWNOACTIVATE : SW_HIDE);
    if (show) {
        CurtainOrder();
        gShowAnim = true;   // draw-in: the clock is drawn in as the lock screen comes up
        RenderOverlay();
    }
    gL.player.Set(show && !gL.displayOff && !OnBatteryOrSaver(LockPob()));
}

enum { T_MINUTE = 10, T_INPUT = 11, T_FADE = 13, T_SWAP = 14, WM_APP_INPUT = WM_APP + 7, WM_APP_REDRAW = WM_APP + 9 };
// Weather refresh in the background while the lock screen is up (cache older than 30 min), then redraw.
static volatile LONG gWxBusy;
static void WeatherRefresh() {
    if (WeatherStale() && !InterlockedExchange(&gWxBusy, 1))
        CloseHandle(CreateThread(nullptr, 0, [](LPVOID) -> DWORD {
            if (WeatherFetch()) PostMessageW(gL.video, WM_APP_REDRAW, 0, 0);
            InterlockedExchange(&gWxBusy, 0); return 0; }, nullptr, 0, nullptr));
    static volatile LONG ghBusy;   // GitHub too, hourly
    if (GitHubStale() && !InterlockedExchange(&ghBusy, 1))
        CloseHandle(CreateThread(nullptr, 0, [](LPVOID) -> DWORD {
            if (GitHubFetch()) PostMessageW(gL.video, WM_APP_REDRAW, 0, 0);
            InterlockedExchange(&ghBusy, 0); return 0; }, nullptr, 0, nullptr));
    static volatile LONG hlBusy;   // the home server, every 2 minutes
    if (HomelabStale() && !InterlockedExchange(&hlBusy, 1))
        CloseHandle(CreateThread(nullptr, 0, [](LPVOID) -> DWORD {
            if (HomelabFetch()) PostMessageW(gL.video, WM_APP_REDRAW, 0, 0);
            InterlockedExchange(&hlBusy, 0); return 0; }, nullptr, 0, nullptr));
}

// Cross-fades between the curtain (video + clock above everything) and the sign-in screen. The overlay window takes a
// frozen copy of the current frame with the clock on it, so it can fade over LogonUI while the live video sits behind it.
static bool Snapshot(Dib& out) {
    if (!PrintWindow(gL.video, out.dc, 2 /* PW_RENDERFULLCONTENT: includes the decoder's DirectX frame */)) return false;
    size_t n = size_t(out.w) * out.h; uint32_t any = 0;
    for (size_t i = 0; i < n; i += 61) any |= out.px[i] & 0xFFFFFF;
    if (!any) return false;                                    // came back black: better no fade than a fade from black
    std::unique_ptr<Dib> own; Dib* clock = gOverlay;            // the layer on screen; drawn now only if there is none
    if (!clock || clock->w != out.w || clock->h != out.h) { own.reset(new Dib(out.w, out.h)); DrawOverlay(*own); clock = own.get(); }
    for (size_t i = 0; i < n; i++) {                            // clock (premultiplied) over the opaque frame
        uint32_t c = clock->px[i], d = out.px[i], ia = 255 - (c >> 24);
        auto ch = [&](int s) { return ((c >> s & 0xFF) + (d >> s & 0xFF) * ia / 255) << s; };
        out.px[i] = 0xFF000000u | ch(16) | ch(8) | ch(0);
    }
    return true;
}
// What LogonUI's window shows, as a coarse grey thumbnail (64 x 36): to see when its own transition has finished.
static bool LogonLook(HWND logon, std::vector<uint8_t>& out) {
    RECT r; if (!GetWindowRect(logon, &r) || r.right - r.left < 64 || r.bottom - r.top < 36) return false;
    Dib d(r.right - r.left, r.bottom - r.top);
    if (!PrintWindow(logon, d.dc, 2 /* PW_RENDERFULLCONTENT */)) return false;
    GdiFlush(); out.assign(64 * 36, 0);
    for (int y = 0; y < 36; y++) for (int x = 0; x < 64; x++) {
        uint32_t c = d.px[size_t(y * d.h / 36) * d.w + x * d.w / 64];
        out[y * 64 + x] = uint8_t(((c >> 16 & 255) * 3 + (c >> 8 & 255) * 6 + (c & 255)) / 10);
    }
    return true;
}
static double LookDiff(const std::vector<uint8_t>& a, const std::vector<uint8_t>& b) {
    if (a.size() != b.size() || a.empty()) return 0;
    double s = 0; for (size_t i = 0; i < a.size(); i++) s += abs(int(a[i]) - int(b[i]));
    return s / a.size();
}
static void StartFade(bool in);
// Hand the screen to LogonUI's password box: the curtain (a frozen copy of the screen) fades out over it, the video
// stays behind it.
static void SignInSwap() {
    if (gAnim.kind) { AnimEnd(); if (gOverlay) ShowLayer(*gOverlay, 255); }   // the clock as it ends, for the screen grab
    gL.swapping = false; gL.signin = true;
    Dib snap(gL.mon.right - gL.mon.left, gL.mon.bottom - gL.mon.top);
    bool fade = false;   // frozen copy of the screen as it is (video + clock): swapping it in looks like no change
    if (HDC scr = GetDC(nullptr)) {   // one grab of the screen (~15 ms); a redraw of the clock would take ~150 ms
        BitBlt(snap.dc, 0, 0, snap.w, snap.h, scr, gL.mon.left, gL.mon.top, SRCCOPY | CAPTUREBLT); ReleaseDC(nullptr, scr); GdiFlush();
        uint32_t any = 0; size_t n = size_t(snap.w) * snap.h;
        for (size_t i = 0; i < n; i++) snap.px[i] |= 0xFF000000u;
        for (size_t i = 0; i < n; i += 61) any |= snap.px[i] & 0xFFFFFF;
        fade = any != 0;
    }
    if (!fade) fade = Snapshot(snap);
    if (fade) ShowLayer(snap, 255); else ShowWindow(gL.over, SW_HIDE);
    // Sit directly BEHIND the sign-in window. See-through mode: LogonUI paints no backdrop, so the video keeps
    // playing behind the password box. Otherwise (boot) its backdrop is opaque: don't decode what nobody sees.
    bool see = RegStr(HKEY_LOCAL_MACHINE, CSP_KEY, L"LockScreenImagePath") == NO_PICTURE;
    HWND logon = FindWindowW(L"LogonUI Logon Window", nullptr);
    if (logon) SetWindowPos(logon, HWND_TOP, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);   // its password box back on top
    SetWindowPos(gL.video, HWND_NOTOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    if (logon) SetWindowPos(gL.video, logon, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    gL.player.Set(see && !gL.displayOff && !OnBatteryOrSaver(LockPob()));
    if (fade) StartFade(false);
    Log(L"sign-in layout: curtain %ls, video %ls behind LogonUI (%p)", fade ? L"fading out" : L"hidden (no snapshot)", see ? L"playing" : L"paused", logon);
}
static void StartFade(bool in) {
    gL.fading = true; gL.fadeIn = in; gL.fadeAt = GetTickCount();
    SetTimer(gL.video, T_FADE, 15, nullptr);
}
// Low-level hooks see real hardware input only (injected events are flagged), unlike GetLastInputInfo,
// which other apps can bump with synthetic cursor nudges. Mouse counts after ~40 px of travel.
static POINT gAnchor; static bool gAnchorSet;
static LRESULT CALLBACK KbHook(int code, WPARAM w, LPARAM l) {
    auto* k = (KBDLLHOOKSTRUCT*)l;
    if (code == HC_ACTION && (w == WM_KEYDOWN || w == WM_SYSKEYDOWN) && !(k->flags & LLKHF_INJECTED)) {
        PostMessageW(gL.video, WM_APP_INPUT, 0, k->vkCode);
        // With Windows' lock picture off, the password box already has the keyboard: the key that only wakes the
        // sign-in (space, Enter, Esc) must not land in it. Letters do, as on a normal Windows lock screen.
        bool wake = k->vkCode == VK_SPACE || k->vkCode == VK_RETURN || k->vkCode == VK_ESCAPE;
        if (wake && gL.shown && !gL.signin && !gL.swapping && !gL.preview && GetTickCount() - gL.startTick >= 1500 && Curtainless()) return 1;
    }
    return CallNextHookEx(nullptr, code, w, l);
}
static LRESULT CALLBACK MsHook(int code, WPARAM w, LPARAM l) {
    auto* m = (MSLLHOOKSTRUCT*)l;
    if (code == HC_ACTION && !(m->flags & LLMHF_INJECTED)) {
        if (w != WM_MOUSEMOVE) PostMessageW(gL.video, WM_APP_INPUT, 2, w);
        else if (!gAnchorSet) { gAnchor = m->pt; gAnchorSet = true; }
        // mouse movement alone no longer hides the overlay: only a key press or a click does
    }
    return CallNextHookEx(nullptr, code, w, l);
}
static void ArmMinute(HWND h) {
    SYSTEMTIME st; GetLocalTime(&st);
    SetTimer(h, T_MINUTE, (60 - st.wSecond) * 1000 - st.wMilliseconds + 50, nullptr);
}

static LRESULT CALLBACK LockProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    switch (m) {
    case WM_ERASEBKGND: return 1;
    case WM_DISPLAYCHANGE: if (h == gL.video && IsWindowVisible(gL.over) && !gL.fading && !gL.signin) RenderOverlay(); return 0;
    case WM_PAINT: if (h == gL.video) gL.player.Paint(h); else { PAINTSTRUCT ps; BeginPaint(h, &ps); EndPaint(h, &ps); } return 0;
    case WM_TIMER:
        if (w == T_ANIM) { AnimTick(); return 0; }
        if (w == T_SWAP) {   // waiting for LogonUI's password screen (key pressed on the curtain)
            HWND logon = FindWindowW(L"LogonUI Logon Window", nullptr); std::vector<uint8_t> cur;
            DWORD el = GetTickCount() - gL.swapStart;
            bool ok = gL.swapping && logon && LogonLook(logon, cur);
            double moved = ok ? LookDiff(cur, gL.lg0) : 0, step = ok ? LookDiff(cur, gL.lgPrev) : 0;
            if (ok) gL.lgPrev = cur;
            if (!ok || (moved > 8 && step < 1.0) || el > 900) {   // changed, then still for one look; or give up waiting
                KillTimer(h, T_SWAP);
                if (gL.swapping) { Log(L"sign-in: LogonUI ready after %lu ms (changed %.1f, last step %.1f)", el, moved, step); SignInSwap(); }
            }
            return 0;
        }
        if (w == T_FADE) {
            DWORD el = GetTickCount() - gL.fadeAt;
            double t = std::min(1.0, el / 250.0); t = t * t * (3 - 2 * t);   // 250 ms, eased
            BLENDFUNCTION bf{AC_SRC_OVER, 0, BYTE(255 * (gL.fadeIn ? t : 1 - t) + 0.5), AC_SRC_ALPHA};
            UpdateLayeredWindow(gL.over, nullptr, nullptr, nullptr, nullptr, nullptr, 0, &bf, ULW_ALPHA);
            if (el >= 250) {
                KillTimer(h, T_FADE); gL.fading = false;
                if (!gL.fadeIn) ShowWindow(gL.over, SW_HIDE);
                else {   // the frozen curtain is opaque now: live video back on top, clock-only layer over it
                    CurtainOrder();
                    RenderOverlay();
                }
            }
            return 0;
        }
        if (w == T_MINUTE) {   // parked clock stays current too; weather is only fetched while locked
            if (gL.shown) WeatherRefresh();
            if (IsWindowVisible(gL.over) && !gL.fading && !gL.signin && (gL.shown || !OverlayWorkMode())) RenderOverlay();
            ArmMinute(h);
        }
        if (w == T_INPUT && gL.shown && !gL.preview && !gL.signin && !gL.fading) CurtainOrder();   // LogonUI reorders itself: stay above it
        if (w == T_INPUT && gL.signin && !gL.fading && GetTickCount() - gL.inputAt > 60000) {   // idle: the curtain fades back in
            gL.signin = false;
            gL.player.Set(!gL.displayOff && !OnBatteryOrSaver(LockPob()));
            Dib snap(gL.mon.right - gL.mon.left, gL.mon.bottom - gL.mon.top);
            bool fade = Snapshot(snap);
            if (fade) ShowLayer(snap, 0); else RenderOverlay();
            ShowWindow(gL.over, SW_SHOWNOACTIVATE);
            if (fade) { SetWindowPos(gL.over, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE); StartFade(true); }
            else CurtainOrder();
            Log(L"back to lock layout after idle (%ls)", fade ? L"fade" : L"instant: no snapshot");
        }
        if (w == T_INPUT && !gL.shown && GetTickCount() - gL.inputAt > 60000) {
            gAnchorSet = false;
            LockShow(true);                            // a minute without real input: back to the live lock screen
            Log(L"overlay shown again after idle");
        }
        return 0;
    case WM_APP_REDRAW:                                // fresh weather / AI limits
        if (IsWindowVisible(gL.over) && !gL.fading && !gL.signin) RenderOverlay();
        return 0;
    case WM_APP_INPUT: {                               // real (non-injected) key, click or mouse travel
        if (GetTickCount() - gL.startTick < 1500) return 0;   // ignore the tail of Win+L itself
        gL.inputAt = GetTickCount();
        if (gL.preview) { PostQuitMessage(0); return 0; }
        if (gL.shown && !gL.signin && !gL.swapping) {
            // The password box is coming. LogonUI first slides its own lock picture away (Windows' cached, possibly
            // old picture): keep our curtain on top until LogonUI's window has changed and settled, then swap.
            HWND logon = FindWindowW(L"LogonUI Logon Window", nullptr);
            gL.swapping = true; gL.swapStart = GetTickCount();
            if (!Curtainless() && logon && LogonLook(logon, gL.lg0)) { gL.lgPrev = gL.lg0; SetTimer(h, T_SWAP, 40, nullptr); }
            else SignInSwap();
            return 0;
        }
        return 0; }
    case WM_POWERBROADCAST:
        if (w == PBT_POWERSETTINGCHANGE) {
            auto* s = (POWERBROADCAST_SETTING*)l;
            if (IsEqualGUID(s->PowerSetting, GUID_CONSOLE_DISPLAY_STATE)) gL.displayOff = *(DWORD*)s->Data == 0;
        }
        if (gL.displayOff && gL.shown) gL.player.Unload(); else if (gL.shown && !OverlayWorkMode()) gL.player.Reload();   // standby keeps it loaded (already paused)
        gL.player.Set(gL.shown && !gL.displayOff && !OnBatteryOrSaver(LockPob()));
        return TRUE;
    case WM_LBUTTONDOWN: case WM_KEYDOWN: if (gL.preview) PostQuitMessage(0); return 0;
    case WM_DESTROY: PostQuitMessage(0); return 0;
    }
    return DefWindowProcW(h, m, w, l);
}

// SF Pro if the user has it. Per-user fonts are invisible to SYSTEM, so load them privately then.
static void SetupFonts(const std::wstring& profile) {
    if (getenv("LW_NOSF")) return;   // --render tests: a PC without SF Pro
    if (!FontExists(L"SF Pro Display") && !profile.empty()) {
        std::wstring dir = profile + L"\\AppData\\Local\\Microsoft\\Windows\\Fonts\\";
        WIN32_FIND_DATAW fd; HANDLE f = FindFirstFileW((dir + L"SFPRODISPLAY*.OTF").c_str(), &fd);
        if (f != INVALID_HANDLE_VALUE) {
            do if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)) AddFontResourceExW((dir + fd.cFileName).c_str(), FR_PRIVATE, nullptr);
            while (FindNextFileW(f, &fd));
            FindClose(f);
        }
    }
    if (FontExists(L"SF Pro Display")) {
        gL.faceBold = L"SF Pro Display"; gL.fwBold = FW_BOLD; gL.faceText = L"SF Pro Display";
        gL.faceSemi = L"SF Pro Display"; gL.fwSemi = FW_MEDIUM;
    } else if (!FontExists(L"Segoe UI Variable Display")) gL.faceBold = gL.faceText = gL.faceSemi = L"Segoe UI";   // Windows 10
}

// The service sets this when the session locks; a standby overlay (started while unlocked) waits on it.
static std::wstring LockEventName(DWORD sess) { return L"Global\\LiveWallLock" + std::to_wstring(sess); }
// ...and this one when it has new widget data (Claude limits) for the overlay to redraw.
static std::wstring RedrawEventName(DWORD sess) { return L"Global\\LiveWallRedraw" + std::to_wstring(sess); }

// The lock. The parked overlay already shows the still frame + clock; the video loads now (the user's choice: no
// video in RAM while unlocked) and starts from that same frame. Raising above the sign-in UI comes first.
static void Activate() {
    gL.startTick = GetTickCount();
    gL.shown = true;
    gL.player.Set(!gL.displayOff && !OnBatteryOrSaver(LockPob()));
    Log(L"lock: play");
    WeatherRefresh();
    LockShow(true);
    Log(L"lock: raised above sign-in");
    if (!OverlayWorkMode()) { gL.player.Reload(); Log(L"lock: video loaded"); }
    ArmMinute(gL.video);
    HINSTANCE hi = GetModuleHandleW(nullptr);
    SetWindowsHookExW(WH_KEYBOARD_LL, KbHook, hi, 0);
    SetWindowsHookExW(WH_MOUSE_LL, MsHook, hi, 0);
    SetTimer(gL.video, T_INPUT, 400, nullptr);
    Log(L"lock overlay up (preview=%d)", gL.preview);
}

static int RunLock(HINSTANCE hi, const std::wstring& videoPath, bool pob, const std::wstring& profile, const std::wstring& frame, bool preview, bool standby) {
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    gL.preview = preview; gL.pob = pob; gL.mon = PrimaryRect(); gL.startTick = GetTickCount(); gL.profile = profile;
    const bool picture = IsImageFile(videoPath);   // a picture: its still is the lock screen, no video to load
    SetupFonts(profile);
    WNDCLASSW wc{}; wc.hInstance = hi; wc.lpfnWndProc = LockProc; wc.lpszClassName = L"LiveWallLock";
    wc.hbrBackground = (HBRUSH)GetStockObject(BLACK_BRUSH); wc.hCursor = LoadCursorW(nullptr, IDC_ARROW); wc.hIcon = LoadIconW(hi, MAKEINTRESOURCEW(1));
    RegisterClassW(&wc);
    RECT m = gL.mon;
    // Lock: click-through layered window holding the still (StillLayer), the video over it via DirectComposition
    gL.player.comp = !preview;
    gL.video = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | (preview ? 0 : WS_EX_LAYERED | WS_EX_TRANSPARENT),
                               L"LiveWallLock", L"", WS_POPUP,
                               m.left, m.top, m.right - m.left, m.bottom - m.top, nullptr, nullptr, hi, nullptr);
    if (!preview) gL.player.Attach(gL.video);
    gL.over = CreateWindowExW(WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, L"LiveWallLock", L"",
                              WS_POPUP, m.left, m.top, m.right - m.left, m.bottom - m.top, nullptr, nullptr, hi, nullptr);   // not owned by the
    // video: dropping an owner to non-topmost drags its owned windows down too, and the fade layer must stay above LogonUI
    RegisterPowerSettingNotification(gL.video, &GUID_CONSOLE_DISPLAY_STATE, DEVICE_NOTIFY_WINDOW_HANDLE);
    RegisterPowerSettingNotification(gL.video, &GUID_ACDC_POWER_SOURCE, DEVICE_NOTIFY_WINDOW_HANDLE);
    if (frame != L"-") { gL.player.SetPoster(frame); gL.mask = MaskFor(frame); LoadDepth(gL.mask, m.right - m.left, m.bottom - m.top); SceneTint(gL.player.poster); }   // still + building mask + clock tint
    if (!preview) StillLayer(gL.video, m, gL.player.poster);
    if (!standby) ShowWindow(gL.video, SW_SHOWNOACTIVATE);   // standby stays hidden: UAC prompts use this desktop too
    if (preview) SetForegroundWindow(gL.video);

    // Standby: started while unlocked and parked VISIBLE at the bottom of the lock desktop with the still frame and
    // clock, but WITHOUT the video (only seen on a lock, so not worth ~200 MB all day): it loads at the lock.
    // Whatever Windows opens on this desktop later (UAC, Ctrl+Alt+Del) is created above us.
    DWORD sess = 0; ProcessIdToSessionId(GetCurrentProcessId(), &sess);
    HANDLE lockEvt = standby ? CreateEventW(nullptr, FALSE, FALSE, LockEventName(sess).c_str()) : nullptr;
    if (lockEvt) {
        gL.shown = false; gL.player.hwnd = gL.video; gL.player.path = picture ? L"" : videoPath;   // Reload() opens it at the lock
        for (HWND w : {gL.video, gL.over}) SetWindowPos(w, HWND_NOTOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
        for (HWND w : {gL.over, gL.video}) SetWindowPos(w, HWND_BOTTOM, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);   // video lowest, clock just above
        RenderOverlay(); ArmMinute(gL.video);
        SetProcessWorkingSetSizeEx(GetCurrentProcess(), (SIZE_T)-1, (SIZE_T)-1, 0);
        Log(L"lock: parked until session %lu locks (no video loaded)", sess);
    } else {
        gL.player.hwnd = gL.video; gL.player.path = picture ? L"" : videoPath;
        if (!picture && !OverlayWorkMode() && !gL.player.Open(gL.video, videoPath)) Log(L"lock video failed: %ls", videoPath.c_str());
        Activate();
    }

    HANDLE redraw = preview ? nullptr : CreateEventW(nullptr, FALSE, FALSE, RedrawEventName(sess).c_str());   // service: new widget data
    // Watch the user's LiveWall settings so Work mode unloads / reloads the video the moment it is switched
    HKEY uk = nullptr; HANDLE regEvt = nullptr;
    std::wstring usid = RegStr(HKEY_LOCAL_MACHINE, LW_HKLM, L"UserSid");
    if (!preview && !usid.empty() && RegOpenKeyExW(HKEY_USERS, (usid + L"\\Software\\LiveWall").c_str(), 0, KEY_NOTIFY | KEY_READ, &uk) == ERROR_SUCCESS) {
        regEvt = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        RegNotifyChangeKeyValue(uk, FALSE, REG_NOTIFY_CHANGE_LAST_SET, regEvt, TRUE);
    }
    MSG msg;
    for (;;) {
        HANDLE hs[3]; DWORD nh = 0;
        if (lockEvt) hs[nh++] = lockEvt;
        if (redraw) hs[nh++] = redraw;
        if (regEvt) hs[nh++] = regEvt;
        DWORD r = MsgWaitForMultipleObjects(nh, hs, FALSE, INFINITE, QS_ALLINPUT);
        if (r < WAIT_OBJECT_0 + nh) {
            HANDLE hit = hs[r - WAIT_OBJECT_0];
            if (hit == lockEvt) { CloseHandle(lockEvt); lockEvt = nullptr; Activate(); }
            else if (hit == regEvt) {
                RegNotifyChangeKeyValue(uk, FALSE, REG_NOTIFY_CHANGE_LAST_SET, regEvt, TRUE);
                bool wm = OverlayWorkMode();
                if (wm && gL.player.dev) { gL.player.Unload(); Log(L"work mode: lock video unloaded"); }
                else if (!wm && !gL.player.dev && gL.shown && !gL.displayOff) { gL.player.Reload(); Log(L"work mode off: lock video loaded"); }
                PostMessageW(gL.video, WM_APP_REDRAW, 0, 0);   // clock style, depth effect
            }
            else PostMessageW(gL.video, WM_APP_REDRAW, 0, 0);
            continue;
        }
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            if (msg.message == WM_QUIT) { gL.player.Close(); return 0; }
            TranslateMessage(&msg); DispatchMessageW(&msg);
        }
    }
}

// =====================================================================================
// SYSTEM service: launch the overlay on the lock screen of the session that locked
// =====================================================================================
static SERVICE_STATUS_HANDLE gSvc;
static SERVICE_STATUS gSt{SERVICE_WIN32_OWN_PROCESS};
static HANDLE gStop;
static SRWLOCK gProcLock = SRWLOCK_INIT;
// One overlay per session. Launches run on their own threads and can take 20 s (a new video's still and depth mask),
// so they finish out of order. Every session event (lock, unlock, sign-in/out, video change) takes the next ticket;
// a launch that finishes after a later event is out of date and its process is closed (it must not replace the lock
// screen that is up, or park a waiting one while the session is locked).
struct Overlay { HANDLE h; LONG gen; };
static std::map<DWORD, Overlay> gProcs;
static volatile LONG gGen;

static void KillOverlay(DWORD sess) {
    AcquireSRWLockExclusive(&gProcLock);
    auto it = gProcs.find(sess);
    if (it != gProcs.end()) { TerminateProcess(it->second.h, 0); CloseHandle(it->second.h); gProcs.erase(it); }
    ReleaseSRWLockExclusive(&gProcLock);
}

static const wchar_t* HKLM_KEY = L"SOFTWARE\\LiveWall";
static const wchar_t* POL_KEY = L"SOFTWARE\\Policies\\Microsoft\\Windows\\System";

static std::wstring MakeDir(const wchar_t* envPath, const wchar_t* sddl) {
    wchar_t dir[MAX_PATH]; ExpandEnvironmentStringsW(envPath, dir, MAX_PATH);
    PSECURITY_DESCRIPTOR sd = nullptr;
    ConvertStringSecurityDescriptorToSecurityDescriptorW(sddl, SDDL_REVISION_1, &sd, nullptr);
    SECURITY_ATTRIBUTES sa{sizeof sa, sd, FALSE};
    CreateDirectoryW(dir, &sa);
    LocalFree(sd);
    return dir;
}
// SYSTEM + admins only: the cached video the SYSTEM overlay plays.
static std::wstring CacheDir() { return MakeDir(L"%ProgramData%\\LiveWall", L"D:P(A;OICI;FA;;;SY)(A;OICI;FA;;;BA)"); }
// Readable by everyone incl. the lock screen app container: the still frame Windows shows.
static std::wstring PublicDir() {
    CacheDir();
    return MakeDir(L"%ProgramData%\\LiveWall\\public", L"D:P(A;OICI;FA;;;SY)(A;OICI;FA;;;BA)(A;OICI;GR;;;BU)(A;OICI;GR;;;AC)");
}

// Copy the user's chosen video into the SYSTEM-only cache, reading it AS THE USER, so the
// SYSTEM overlay never opens a user-controlled path (no network/UNC tricks with machine creds).
static std::wstring CacheVideo(HANDLE userTok, const std::wstring& src, bool& changed) {
    changed = false;
    const wchar_t* exts[] = {L".mp4", L".mkv", L".mov", L".wmv", L".avi", L".webm", L".m4v", L".jpg", L".jpeg", L".png", L".bmp", L".gif", L".tif", L".tiff"};
    size_t dot = src.find_last_of(L'.');
    std::wstring ext = dot == std::wstring::npos ? L"" : src.substr(dot);
    for (auto& ch : ext) ch = towlower(ch);
    bool ok = false; for (auto e : exts) if (ext == e) ok = true;
    if (!ok) return L"";
    std::wstring dst = CacheDir() + L"\\lock" + ext;

    if (!ImpersonateLoggedOnUser(userTok)) return L"";
    HANDLE in = CreateFileW(src.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    RevertToSelf();
    if (in == INVALID_HANDLE_VALUE) { Log(L"svc: cannot read %ls (%lu)", src.c_str(), GetLastError()); return L""; }

    BY_HANDLE_FILE_INFORMATION fi; GetFileInformationByHandle(in, &fi);
    wchar_t stamp[600]; swprintf(stamp, 600, L"%lu-%lu-%lu-%ls", fi.nFileSizeLow, fi.ftLastWriteTime.dwLowDateTime, fi.ftLastWriteTime.dwHighDateTime, src.c_str());
    if (RegStr(HKEY_LOCAL_MACHINE, HKLM_KEY, L"CacheStamp") != stamp || GetFileAttributesW(dst.c_str()) == INVALID_FILE_ATTRIBUTES) {
        HANDLE out = CreateFileW(dst.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
        if (out == INVALID_HANDLE_VALUE) { CloseHandle(in); return L""; }
        std::vector<char> buf(1 << 20); DWORD rd, wr;
        while (ReadFile(in, buf.data(), DWORD(buf.size()), &rd, nullptr) && rd) WriteFile(out, buf.data(), rd, &wr, nullptr);
        CloseHandle(out);
        RegSetKeyValueW(HKEY_LOCAL_MACHINE, HKLM_KEY, L"CacheStamp", REG_SZ, stamp, DWORD((wcslen(stamp) + 1) * 2));
        changed = true;
        Log(L"svc: cached %ls", src.c_str());
    }
    CloseHandle(in);
    return dst;
}

// Frame 0 of the video becomes the real Windows lock screen picture (MDM PersonalizationCSP policy,
// which also covers the boot/sign-in screen), so Windows shows it instantly with no app running.
static void SetLockImage(const std::wstring& video) {
    DWORD n = RegDw(HKEY_LOCAL_MACHINE, HKLM_KEY, L"FrameN", 0) + 1;   // new name each time: no stale cache
    std::wstring img = PublicDir() + L"\\lock" + std::to_wstring(n) + L".jpg";
    if (!SaveFirstFrame(video, img)) return;
    std::wstring old = RegStr(HKEY_LOCAL_MACHINE, HKLM_KEY, L"LockImage");
    if (!old.empty() && old != img) { DeleteFileW(old.c_str()); DeleteFileW(MaskFor(old).c_str()); }
    auto put = [](const wchar_t* key, const wchar_t* name, const std::wstring& v) {
        RegSetKeyValueW(HKEY_LOCAL_MACHINE, key, name, REG_SZ, v.c_str(), DWORD((v.size() + 1) * 2)); };
    put(HKLM_KEY, L"LockImage", img);
    MakeDepthMask(video, MaskFor(img));   // clock behind the buildings (only if the camera doesn't move)
    put(HKLM_KEY, L"DepthTried", img + DEPTH_VER);
    RegSetKeyValueW(HKEY_LOCAL_MACHINE, HKLM_KEY, L"FrameN", REG_DWORD, &n, 4);
    if (RegStr(HKEY_LOCAL_MACHINE, CSP_KEY, L"LockScreenImagePath") != NO_PICTURE) put(CSP_KEY, L"LockScreenImagePath", img);
    put(CSP_KEY, L"LockScreenImageUrl", img);
    DWORD one = 1; RegSetKeyValueW(HKEY_LOCAL_MACHINE, CSP_KEY, L"LockScreenImageStatus", REG_DWORD, &one, 4);
    Log(L"svc: lock screen still = %ls", img.c_str());
}

// Aura's trick: with a lock picture that doesn't exist and DisableLogonBackgroundImage set, LogonUI paints
// no backdrop, so our video under its sign-in window stays visible behind the password box. LogonUI reads
// this when it starts (each lock), so it is switched on while a user is signed in. At boot nothing of ours
// runs yet, so sign-out/shutdown/stop put the real still back for an instant boot screen.
// Windows' own lock screen app: renamed away while LiveWall shows the lock screen (it would flash and respawn),
// back when the live lock screen is off or LiveWall is removed.
static void LockAppFolder(bool on) {
    wchar_t win[MAX_PATH]; GetWindowsDirectoryW(win, MAX_PATH);
    std::wstring dir = std::wstring(win) + L"\\SystemApps\\Microsoft.LockApp_cw5n1h2txyewy", off = dir + L".disabled-by-LiveWall";
    const std::wstring& from = on ? off : dir; const std::wstring& to = on ? dir : off;
    if (GetFileAttributesW(from.c_str()) == INVALID_FILE_ATTRIBUTES || GetFileAttributesW(to.c_str()) != INVALID_FILE_ATTRIBUTES) return;
    if (MoveFileExW(from.c_str(), to.c_str(), 0)) Log(L"svc: Windows lock screen app %ls", on ? L"restored" : L"set aside");
    else Log(L"svc: Windows lock screen app %ls failed (%lu)", on ? L"restore" : L"set-aside", GetLastError());
}
static void SeeThrough(bool on) {
    if (!RegDw(HKEY_LOCAL_MACHINE, HKLM_KEY, L"Enabled", 1)) {   // live lock screen off: Settings' own picture and lock screen
        for (auto v : {L"LockScreenImagePath", L"LockScreenImageUrl", L"LockScreenImageStatus"}) RegDeleteKeyValueW(HKEY_LOCAL_MACHINE, CSP_KEY, v);
        RegDeleteKeyValueW(HKEY_LOCAL_MACHINE, POL_KEY, L"DisableLogonBackgroundImage");
        RegDeleteKeyValueW(HKEY_LOCAL_MACHINE, PERS_POL, L"NoLockScreen");
        Log(L"svc: lock screen is Windows' own");
        return;
    }
    std::wstring video = RegStr(HKEY_LOCAL_MACHINE, HKLM_KEY, L"Video");
    on = on && RegDw(HKEY_LOCAL_MACHINE, HKLM_KEY, L"Enabled", 1) && !video.empty() && GetFileAttributesW(video.c_str()) != INVALID_FILE_ATTRIBUTES;
    std::wstring img = on ? NO_PICTURE : RegStr(HKEY_LOCAL_MACHINE, HKLM_KEY, L"LockImage");
    if (!img.empty()) RegSetKeyValueW(HKEY_LOCAL_MACHINE, CSP_KEY, L"LockScreenImagePath", REG_SZ, img.c_str(), DWORD((img.size() + 1) * 2));
    DWORD one = 1;
    if (on) {
        RegSetKeyValueW(HKEY_LOCAL_MACHINE, POL_KEY, L"DisableLogonBackgroundImage", REG_DWORD, &one, 4);
        RegSetKeyValueW(HKEY_LOCAL_MACHINE, PERS_POL, L"NoLockScreen", REG_DWORD, &one, 4);   // see Curtainless
    } else {
        RegDeleteKeyValueW(HKEY_LOCAL_MACHINE, POL_KEY, L"DisableLogonBackgroundImage");
        RegDeleteKeyValueW(HKEY_LOCAL_MACHINE, PERS_POL, L"NoLockScreen");
    }
    Log(L"svc: lock screen %ls", on ? L"see-through (video behind sign-in)" : L"still picture");
}

// Claude usage for the lock widgets: cswap reads the user's own logins, so it runs as the user (~0.3 s).
// Refreshed when the overlay is parked (unlock) and again at each lock; the overlay is told to redraw.
static void UpdateAiRows(HANDLE ut, DWORD sess) {
    wchar_t prof[MAX_PATH]; DWORD pl = MAX_PATH;
    if (!GetUserProfileDirectoryW(ut, prof, &pl)) return;
    std::wstring exe = std::wstring(prof) + L"\\.local\\bin\\cswap.exe";
    if (GetFileAttributesW(exe.c_str()) == INVALID_FILE_ATTRIBUTES) return;
    std::wstring rows = AiRowsFromCswap(RunCapture(ut, L"\"" + exe + L"\" list --json"));
    if (rows.empty()) return;
    RegSetKeyValueW(HKEY_LOCAL_MACHINE, HKLM_KEY, L"AIRows", REG_SZ, rows.c_str(), DWORD((rows.size() + 1) * 2));
    if (HANDLE e = OpenEventW(EVENT_MODIFY_STATE, FALSE, RedrawEventName(sess).c_str())) { SetEvent(e); CloseHandle(e); }
}

// AllowLockScreen=0: at Win+L Windows goes straight to the sign-in screen (which our overlay covers) instead of
// starting LockApp, which otherwise respawns ~20 times while we kill it. Windows resets it at sign-in.
static void SkipLockApp(DWORD sess, bool skip) {
    std::wstring k = L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Authentication\\LogonUI\\SessionData\\" + std::to_wstring(sess);
    DWORD zero = 0;
    if (skip) RegSetKeyValueW(HKEY_LOCAL_MACHINE, k.c_str(), L"AllowLockScreen", REG_DWORD, &zero, 4);
    else RegDeleteKeyValueW(HKEY_LOCAL_MACHINE, k.c_str(), L"AllowLockScreen");
}

// Read the signed-in user's settings, refresh the cache + still, and remember in HKLM what the
// boot screen needs (there is no user to ask before sign-in).
static void PrepareFromUser(HANDLE ut) {
    BYTE tub[256]; DWORD len; LPWSTR sidStr = nullptr;
    if (!GetTokenInformation(ut, TokenUser, tub, sizeof tub, &len) || !ConvertSidToStringSidW(((TOKEN_USER*)tub)->User.Sid, &sidStr)) return;
    std::wstring key = std::wstring(sidStr) + L"\\" + APP_KEY;
    RegSetKeyValueW(HKEY_LOCAL_MACHINE, HKLM_KEY, L"UserSid", REG_SZ, sidStr, DWORD((wcslen(sidStr) + 1) * 2));   // lock widgets read the user's Pulse values
    MirrorUserSettings(sidStr);   // the boot sign-in screen can't read the user's own registry
    LocalFree(sidStr);
    DWORD enabled = RegDw(HKEY_USERS, key, L"LockEnabled", 1);
    RegSetKeyValueW(HKEY_LOCAL_MACHINE, HKLM_KEY, L"Enabled", REG_DWORD, &enabled, 4);
    if (!enabled) return;
    std::wstring src = RegStr(HKEY_USERS, key, L"LockVideo", RegStr(HKEY_USERS, key, L"Video"));
    if (src.empty()) return;
    bool changed;
    std::wstring video = CacheVideo(ut, src, changed);
    if (video.empty()) return;
    std::wstring img = RegStr(HKEY_LOCAL_MACHINE, HKLM_KEY, L"LockImage");
    if (changed || img.empty() || GetFileAttributesW(img.c_str()) == INVALID_FILE_ATTRIBUTES) SetLockImage(video);
    else if (RegStr(HKEY_LOCAL_MACHINE, HKLM_KEY, L"DepthTried") != img + DEPTH_VER) {   // no mask yet, or made by an older method
        MakeDepthMask(video, MaskFor(img));
        std::wstring t = img + DEPTH_VER;
        RegSetKeyValueW(HKEY_LOCAL_MACHINE, HKLM_KEY, L"DepthTried", REG_SZ, t.c_str(), DWORD((t.size() + 1) * 2));
    }
    DWORD pob = RegDw(HKEY_USERS, key, L"PauseOnBattery", 0), defDesk = RegDw(HKEY_USERS, key, L"LockDesktopDefault", 0);
    wchar_t prof[MAX_PATH]; DWORD pl = MAX_PATH; if (!GetUserProfileDirectoryW(ut, prof, &pl)) prof[0] = 0;
    RegSetKeyValueW(HKEY_LOCAL_MACHINE, HKLM_KEY, L"Video", REG_SZ, video.c_str(), DWORD((video.size() + 1) * 2));
    RegSetKeyValueW(HKEY_LOCAL_MACHINE, HKLM_KEY, L"Source", REG_SZ, src.c_str(), DWORD((src.size() + 1) * 2));   // for VideoWatch
    RegSetKeyValueW(HKEY_LOCAL_MACHINE, HKLM_KEY, L"Profile", REG_SZ, prof, DWORD((wcslen(prof) + 1) * 2));
    RegSetKeyValueW(HKEY_LOCAL_MACHINE, HKLM_KEY, L"PauseOnBattery", REG_DWORD, &pob, 4);
    RegSetKeyValueW(HKEY_LOCAL_MACHINE, HKLM_KEY, L"LockDesktopDefault", REG_DWORD, &defDesk, 4);
}

// Windows 11 draws the lock screen with LockApp.exe on the normal desktop, in a protected top layer no
// ordinary window can sit above. Closing it makes Windows show the Winlogon desktop, where our overlay is.
static void KillLockApp(DWORD sess) {
    for (int i = 0; i < 300; i++) {   // ~3 s at 10 ms: catch it before it draws its (black, pictureless) screen
        HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
        PROCESSENTRY32W pe{sizeof pe};
        if (snap != INVALID_HANDLE_VALUE) {
            for (BOOL ok = Process32FirstW(snap, &pe); ok; ok = Process32NextW(snap, &pe)) {
                DWORD ps = 0;
                if (_wcsicmp(pe.szExeFile, L"LockApp.exe") || !ProcessIdToSessionId(pe.th32ProcessID, &ps) || ps != sess) continue;
                if (HANDLE h = OpenProcess(PROCESS_TERMINATE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pe.th32ProcessID)) {
                    FILETIME c{}, x, k, u, now; GetProcessTimes(h, &c, &x, &k, &u); GetSystemTimeAsFileTime(&now);
                    auto q = [](FILETIME f) { return ULONGLONG(f.dwHighDateTime) << 32 | f.dwLowDateTime; };
                    TerminateProcess(h, 0); CloseHandle(h);
                    Log(L"svc: closed LockApp.exe, %llu ms old", (q(now) - q(c)) / 10000);
                }
            }
            CloseHandle(snap);
        }
        Sleep(10);
    }
}
static void StartKillLockApp(DWORD sess) {
    CloseHandle(CreateThread(nullptr, 0, [](LPVOID s) -> DWORD { KillLockApp((DWORD)(UINT_PTR)s); return 0; }, (LPVOID)(UINT_PTR)sess, 0, nullptr));
}

// Wake the standby overlay of a session that just locked. False if there is none (not started yet, or died).
static bool SignalLock(DWORD sess) {
    HANDLE e = OpenEventW(EVENT_MODIFY_STATE, FALSE, LockEventName(sess).c_str());
    if (!e) return false;
    SetEvent(e); CloseHandle(e);
    Log(L"svc: session %lu locked: standby overlay woken", sess);
    return true;
}

// p = session << 1 | standby. Standby: the user is signed in and unlocked; start the overlay hidden and
// paused so the next lock is instant (Aura keeps its lock window alive the same way).
// p = ticket << 32 | session << 1 | standby (LaunchArg). The previous overlay stays until this one replaces it: a lock
// during a slow launch then still wakes the parked one.
static DWORD WINAPI LaunchOverlay(LPVOID p) {
    LONG gen = LONG((UINT_PTR)p >> 32);
    DWORD sess = DWORD(((UINT_PTR)p >> 1) & 0x7FFFFFFF);
    bool standby = (UINT_PTR)p & 1;
    Log(L"svc: %ls overlay for session %lu", standby ? L"standby" : L"immediate", sess);
    HANDLE ut = nullptr;
    bool user = WTSQueryUserToken(sess, &ut);
    if (user) { PrepareFromUser(ut); if (standby) UpdateAiRows(ut, sess); CloseHandle(ut); }
    std::wstring video = RegStr(HKEY_LOCAL_MACHINE, HKLM_KEY, L"Video");
    if (!RegDw(HKEY_LOCAL_MACHINE, HKLM_KEY, L"Enabled", 1) || video.empty() || GetFileAttributesW(video.c_str()) == INVALID_FILE_ATTRIBUTES) {
        Log(L"svc: live lock screen off or no video cached: leaving Windows' own");
        if (gen == gGen) KillOverlay(sess);
        SeeThrough(false); SkipLockApp(sess, false);
        if (!RegDw(HKEY_LOCAL_MACHINE, HKLM_KEY, L"Enabled", 1)) LockAppFolder(true);
        return 0;
    }
    if (standby) { SeeThrough(true); SkipLockApp(sess, true); LockAppFolder(false); }   // ready for the next lock
    else if (user) StartKillLockApp(sess);      // locked with no standby overlay: cold start
    std::wstring frame = RegStr(HKEY_LOCAL_MACHINE, HKLM_KEY, L"LockImage", L"-");
    std::wstring prof = RegStr(HKEY_LOCAL_MACHINE, HKLM_KEY, L"Profile");
    bool pob = RegDw(HKEY_LOCAL_MACHINE, HKLM_KEY, L"PauseOnBattery", 0);
    std::wstring desk = user && RegDw(HKEY_LOCAL_MACHINE, HKLM_KEY, L"LockDesktopDefault", 0) ? L"winsta0\\default" : L"winsta0\\winlogon";

    HANDLE self = nullptr, tok = nullptr;
    OpenProcessToken(GetCurrentProcess(), TOKEN_ALL_ACCESS, &self);
    DuplicateTokenEx(self, MAXIMUM_ALLOWED, nullptr, SecurityImpersonation, TokenPrimary, &tok);
    CloseHandle(self);
    SetTokenInformation(tok, TokenSessionId, &sess, sizeof sess);
    std::wstring cmd = L"\"" + ExePath() + L"\" --lockscreen \"" + video + L"\" " + (pob ? L"1" : L"0") + L" \"" + prof + L"\" \"" + frame + L"\"" + (standby ? L" --standby" : L"");
    STARTUPINFOW si{sizeof si}; si.lpDesktop = (LPWSTR)desk.c_str();
    PROCESS_INFORMATION pi{};
    if (CreateProcessAsUserW(tok, nullptr, &cmd[0], nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) {
        CloseHandle(pi.hThread);
        AcquireSRWLockExclusive(&gProcLock);
        auto it = gProcs.find(sess); bool stale = gen != gGen;
        if (stale) TerminateProcess(pi.hProcess, 0);   // something happened since this launch began: out of date
        else {
            if (it != gProcs.end()) { TerminateProcess(it->second.h, 0); CloseHandle(it->second.h); }   // an older one that raced us
            gProcs[sess] = {pi.hProcess, gen};
        }
        ReleaseSRWLockExclusive(&gProcLock);
        if (stale) CloseHandle(pi.hProcess);
        Log(L"svc: overlay pid %lu on %ls, session %lu (%ls)%ls", pi.dwProcessId, desk.c_str(), sess, standby ? L"standby" : user ? L"locked" : L"sign-in screen",
            stale ? L": out of date, closed" : L"");
    } else Log(L"svc: CreateProcessAsUser failed %lu", GetLastError());
    CloseHandle(tok);
    return 0;
}
static LPVOID LaunchArg(DWORD sess, bool standby) {   // takes the ticket for this event
    LONG g = InterlockedIncrement(&gGen);
    return (LPVOID)((UINT_PTR)(ULONG)g << 32 | UINT_PTR(sess) << 1 | UINT_PTR(standby));
}
static void Launch(DWORD sess, bool standby) { CloseHandle(CreateThread(nullptr, 0, LaunchOverlay, LaunchArg(sess, standby), 0, nullptr)); }

static DWORD WINAPI SvcHandler(DWORD ctrl, DWORD type, LPVOID data, LPVOID) {
    if (ctrl == SERVICE_CONTROL_STOP || ctrl == SERVICE_CONTROL_SHUTDOWN) {
        gSt.dwCurrentState = SERVICE_STOP_PENDING; SetServiceStatus(gSvc, &gSt); SetEvent(gStop); return NO_ERROR;
    }
    if (ctrl == SERVICE_CONTROL_SESSIONCHANGE) {
        DWORD sess = ((WTSSESSION_NOTIFICATION*)data)->dwSessionId;
        HANDLE ut = nullptr;
        switch (type) {
        case WTS_SESSION_LOCK:   // with AllowLockScreen=0 LockApp still starts once in the background; killing it made Windows
            if (SignalLock(sess)) InterlockedIncrement(&gGen);   // the parked one is the lock screen now: launches in flight are out of date
            else Launch(sess, false);   // switch desktops for ~0.5 s (black), so a parked overlay leaves it alone
            CloseHandle(CreateThread(nullptr, 0, [](LPVOID p) -> DWORD {   // fresh Claude limits for the widgets
                DWORD s = DWORD((UINT_PTR)p); HANDLE t = nullptr;
                if (WTSQueryUserToken(s, &t)) { UpdateAiRows(t, s); CloseHandle(t); }
                return 0; }, (LPVOID)(UINT_PTR)sess, 0, nullptr));
            break;
        case WTS_CONSOLE_CONNECT:   // e.g. the sign-in screen after a sign-out
            if (WTSQueryUserToken(sess, &ut)) CloseHandle(ut); else Launch(sess, false);
            break;
        case WTS_SESSION_UNLOCK: case WTS_SESSION_LOGON: KillOverlay(sess); Launch(sess, true); break;   // fresh standby for the next lock
        case WTS_SESSION_LOGOFF: InterlockedIncrement(&gGen); KillOverlay(sess); SeeThrough(false); break;   // next screen may be the boot one
        }
    }
    return NO_ERROR;
}

// The user picked another lock video in the tray: copy it in, make its still + depth mask and park a fresh overlay
// right away, so the very next lock already shows it (the parked overlay can't read the user's file itself).
static void UserSettingsChanged(const std::wstring& sid, const std::wstring& uk) {
    MirrorUserSettings(sid);   // a setting changed: keep the boot copy current
    if (RegDw(HKEY_USERS, uk, L"LockEnabled", 1) != RegDw(HKEY_LOCAL_MACHINE, HKLM_KEY, L"Enabled", 1)) {   // live lock screen on/off
        DWORD sess = WTSGetActiveConsoleSessionId(); HANDLE ut = nullptr;
        if (sess != 0xFFFFFFFF && WTSQueryUserToken(sess, &ut)) { CloseHandle(ut); Log(L"svc: live lock screen switched %ls", RegDw(HKEY_USERS, uk, L"LockEnabled", 1) ? L"on" : L"off"); Launch(sess, true); }
        return;
    }
    std::wstring src = RegStr(HKEY_USERS, uk, L"LockVideo", RegStr(HKEY_USERS, uk, L"Video"));
    if (src.empty() || src == RegStr(HKEY_LOCAL_MACHINE, HKLM_KEY, L"Source")) return;
    DWORD sess = WTSGetActiveConsoleSessionId(); HANDLE ut = nullptr;
    if (sess == 0xFFFFFFFF || !WTSQueryUserToken(sess, &ut)) return;
    CloseHandle(ut);
    Log(L"svc: lock video changed to %ls", src.c_str());
    Launch(sess, true);
}
static DWORD WINAPI VideoWatch(LPVOID) {
    bool changed = false;
    for (;;) {
        std::wstring sid = RegStr(HKEY_LOCAL_MACHINE, HKLM_KEY, L"UserSid"), uk = sid + L"\\Software\\LiveWall";
        HKEY k = nullptr;
        if (sid.empty() || RegOpenKeyExW(HKEY_USERS, uk.c_str(), 0, KEY_NOTIFY | KEY_READ, &k) != ERROR_SUCCESS) {
            if (WaitForSingleObject(gStop, 30000) == WAIT_OBJECT_0) return 0;
            continue;
        }
        HANDLE e = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        RegNotifyChangeKeyValue(k, FALSE, REG_NOTIFY_CHANGE_LAST_SET, e, TRUE);
        // Handled only once the next change is being watched for: LiveWall Settings' Save writes many values at once,
        // and any written while this runs signal e again instead of being missed until some later change.
        if (changed) { changed = false; UserSettingsChanged(sid, uk); }
        HANDLE hs[2] = {gStop, e};
        DWORD r = WaitForMultipleObjects(2, hs, FALSE, 600000);   // re-open now and then: another user may sign in
        RegCloseKey(k); CloseHandle(e);
        if (r == WAIT_OBJECT_0) return 0;
        changed = r == WAIT_OBJECT_0 + 1;
    }
}

// Boot: nobody is signed in and no lock event will come, so show the sign-in screen ourselves.
static DWORD WINAPI BootWatch(LPVOID) {
    for (int i = 0; i < 150; i++) {   // the console session can take a moment to exist
        DWORD sess = WTSGetActiveConsoleSessionId();
        if (sess != 0xFFFFFFFF && sess != 0) {
            HANDLE ut = nullptr;
            bool user = WTSQueryUserToken(sess, &ut);
            if (user) CloseHandle(ut);
            LaunchOverlay(LaunchArg(sess, user));   // signed in (service restart): standby for the next lock
            return 0;
        }
        Sleep(200);
    }
    return 0;
}

static void WINAPI SvcMain(DWORD, LPWSTR*) {
    gSvc = RegisterServiceCtrlHandlerExW(SVC_NAME, SvcHandler, nullptr);
    gStop = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    gSt.dwControlsAccepted = SERVICE_ACCEPT_STOP | SERVICE_ACCEPT_SHUTDOWN | SERVICE_ACCEPT_SESSIONCHANGE;
    gSt.dwCurrentState = SERVICE_RUNNING; SetServiceStatus(gSvc, &gSt);
    CloseHandle(CreateThread(nullptr, 0, BootWatch, nullptr, 0, nullptr));
    CloseHandle(CreateThread(nullptr, 0, VideoWatch, nullptr, 0, nullptr));
    WaitForSingleObject(gStop, INFINITE);
    SeeThrough(false);   // stop or shutdown: Windows must show the still on its own again
    SkipLockApp(WTSGetActiveConsoleSessionId(), false);
    AcquireSRWLockExclusive(&gProcLock);
    for (auto& pr : gProcs) { TerminateProcess(pr.second.h, 0); CloseHandle(pr.second.h); }
    gProcs.clear();
    ReleaseSRWLockExclusive(&gProcLock);
    gSt.dwCurrentState = SERVICE_STOPPED; SetServiceStatus(gSvc, &gSt);
}

// Install into Program Files (admin-only writable, so nobody can swap the exe the SYSTEM service runs).
static int Install(bool remove) {
    wchar_t pf[MAX_PATH]; ExpandEnvironmentStringsW(L"%ProgramFiles%\\LiveWall", pf, MAX_PATH);
    std::wstring dst = std::wstring(pf) + L"\\livewall.exe";
    SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_ALL_ACCESS);
    if (!scm) return 1;
    SC_HANDLE s = OpenServiceW(scm, SVC_NAME, SERVICE_ALL_ACCESS);
    if (s) { SERVICE_STATUS ss; ControlService(s, SERVICE_CONTROL_STOP, &ss); Sleep(1000); }
    if (remove) {
        if (s) { DeleteService(s); CloseServiceHandle(s); }
        CloseServiceHandle(scm);
        // hand the lock screen picture back to Settings
        for (auto v : {L"LockScreenImagePath", L"LockScreenImageUrl", L"LockScreenImageStatus"}) RegDeleteKeyValueW(HKEY_LOCAL_MACHINE, CSP_KEY, v);
        RegDeleteKeyValueW(HKEY_LOCAL_MACHINE, POL_KEY, L"DisableLogonBackgroundImage");
        RegDeleteKeyValueW(HKEY_LOCAL_MACHINE, PERS_POL, L"NoLockScreen");
        LockAppFolder(true);
        RegDeleteTreeW(HKEY_LOCAL_MACHINE, HKLM_KEY);
        MoveFileExW(dst.c_str(), nullptr, MOVEFILE_DELAY_UNTIL_REBOOT);
        return 0;
    }
    CreateDirectoryW(pf, nullptr);
    if (_wcsicmp(ExePath().c_str(), dst.c_str()) && !CopyFileW(ExePath().c_str(), dst.c_str(), FALSE)) { CloseServiceHandle(scm); return 3; }
    std::wstring bin = L"\"" + dst + L"\" --service";
    // An entry whose registry key was removed behind Windows' back (an antivirus undoing the install) can't be changed
    // or started: remove it and create it afresh.
    if (s && !ChangeServiceConfigW(s, SERVICE_NO_CHANGE, SERVICE_AUTO_START, SERVICE_NO_CHANGE, bin.c_str(), nullptr, nullptr, nullptr, nullptr, nullptr, nullptr)) {
        Log(L"install: the service entry is stale (error %lu): recreating it", GetLastError());
        DeleteService(s); CloseServiceHandle(s); s = nullptr; Sleep(1000);
    }
    if (!s) s = CreateServiceW(scm, SVC_NAME, L"LiveWall lock screen", SERVICE_ALL_ACCESS, SERVICE_WIN32_OWN_PROCESS, SERVICE_AUTO_START,
                            SERVICE_ERROR_NORMAL, bin.c_str(), nullptr, nullptr, nullptr, nullptr, nullptr);
    if (!s) { CloseServiceHandle(scm); return 2; }
    SERVICE_DESCRIPTIONW desc{(LPWSTR)L"Shows the LiveWall video, clock and calendar on the lock and sign-in screens."};
    ChangeServiceConfig2W(s, SERVICE_CONFIG_DESCRIPTION, &desc);
    // We run elevated as the user here: prepare the cache and still now, so the very next boot is already live.
    HANDLE me = nullptr;
    if (OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY | TOKEN_DUPLICATE | TOKEN_IMPERSONATE, &me)) { PrepareFromUser(me); CloseHandle(me); }
    StartServiceW(s, 0, nullptr);
    CloseServiceHandle(s); CloseServiceHandle(scm);
    return 0;
}

int WINAPI wWinMain(HINSTANCE hi, HINSTANCE, LPWSTR, int) {
    int argc; LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    std::wstring a1 = argc > 1 ? argv[1] : L"";
    MFStartup(MF_VERSION, MFSTARTUP_LITE);
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    Gdiplus::GdiplusStartupInput gi; ULONG_PTR gtok; Gdiplus::GdiplusStartup(&gtok, &gi, nullptr);
    int rc = 0;
    if (a1 == L"--service") {
        SERVICE_TABLE_ENTRYW t[] = {{(LPWSTR)SVC_NAME, SvcMain}, {nullptr, nullptr}};
        StartServiceCtrlDispatcherW(t);
    } else if (a1 == L"--lockscreen" && argc >= 6) {
        rc = RunLock(hi, argv[2], argv[3][0] == L'1', argv[4], argv[5], argc > 6 && !wcscmp(argv[6], L"--preview"), argc > 6 && !wcscmp(argv[6], L"--standby"));
    } else if (a1 == L"--bench3dc" && argc >= 3) {   // diagnostics: the lock's video window type, 640x360 top-left, 6 s
        WNDCLASSW wc{}; wc.hInstance = hi; wc.lpfnWndProc = DefWindowProcW; wc.lpszClassName = L"LWBenchC"; RegisterClassW(&wc);
        HWND h = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_LAYERED | WS_EX_TRANSPARENT,
                                 L"LWBenchC", L"", WS_POPUP, 0, 0, 640, 360, nullptr, nullptr, hi, nullptr);
        StillLayer(h, {0, 0, 640, 360}, nullptr);
        ShowWindow(h, SW_SHOWNOACTIVATE);
        static D3DPlayer bc; bc.Attach(h); bc.Open(h, argv[2]); bc.Set(true);
        SetTimer(nullptr, 0, 6000, [](HWND, UINT, UINT_PTR, DWORD) { PostQuitMessage(0); });
        MSG msg; while (GetMessageW(&msg, nullptr, 0, 0) > 0) DispatchMessageW(&msg);
        bc.Close();
    } else if ((a1 == L"--bench" || a1 == L"--bench3d") && argc >= 3) {   // diagnostics: play 20 s full-screen at the bottom (MFPlay / D3D11 player)
        WNDCLASSW wc{}; wc.hInstance = hi; wc.lpfnWndProc = DefWindowProcW; wc.lpszClassName = L"LWBench"; RegisterClassW(&wc);
        RECT m = PrimaryRect();
        HWND h = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, L"LWBench", L"", WS_POPUP, m.left, m.top, m.right - m.left, m.bottom - m.top, nullptr, nullptr, hi, nullptr);
        SetWindowPos(h, HWND_BOTTOM, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
        static Player bp; static D3DPlayer bq;
        if (a1 == L"--bench") { bp.Open(h, argv[2]); bp.Set(true); } else { bq.Open(h, argv[2]); bq.Set(true); }
        SetTimer(nullptr, 0, 20000, [](HWND, UINT, UINT_PTR, DWORD) { PostQuitMessage(0); });
        MSG msg; while (GetMessageW(&msg, nullptr, 0, 0) > 0) DispatchMessageW(&msg);
    } else if (a1 == L"--render" && argc >= 4) {   // diagnostics: livewall --render <frame.jpg> <out.png> [mask.png]
        SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
        SetupFonts(L"");
        RECT m = PrimaryRect(); if (const char* z = getenv("LW_SIZE")) { m = {}; sscanf(z, "%ldx%ld", &m.right, &m.bottom); }   // tests: another screen
        Dib out(m.right - m.left, m.bottom - m.top);
        LoadDepth(argc > 4 ? argv[4] : MaskFor(argv[2]), out.w, out.h);
        if (WeatherStale()) WeatherFetch();
        GitHubFetch();
        HomelabFetch();
        wchar_t prof[MAX_PATH]; ExpandEnvironmentStringsW(L"%USERPROFILE%", prof, MAX_PATH); gL.profile = prof;
        gAILocal = AiRowsFromCswap(RunCapture(nullptr, L"\"" + std::wstring(prof) + L"\\.local\\bin\\cswap.exe\" list --json"));
        Gdiplus::Bitmap bg(argv[2]); SceneTint(&bg);
        LARGE_INTEGER q0, q1, qf; QueryPerformanceFrequency(&qf); QueryPerformanceCounter(&q0);
        DrawOverlay(out);
        QueryPerformanceCounter(&q1); Log(L"render: DrawOverlay %.1f ms", (q1.QuadPart - q0.QuadPart) * 1000.0 / qf.QuadPart);
        Gdiplus::Bitmap ov(out.w, out.h, out.w * 4, PixelFormat32bppPARGB, (BYTE*)out.px);
        Gdiplus::Bitmap res(out.w, out.h, PixelFormat32bppARGB);
        { Gdiplus::Graphics g(&res); g.DrawImage(&bg, 0, 0, out.w, out.h); g.DrawImage(&ov, 0, 0, out.w, out.h); }
        CLSID png; UINT n = 0, sz = 0; Gdiplus::GetImageEncodersSize(&n, &sz); std::vector<BYTE> b(sz); auto* ici = (Gdiplus::ImageCodecInfo*)b.data();
        Gdiplus::GetImageEncoders(n, sz, ici); for (UINT i = 0; i < n; i++) if (!wcscmp(ici[i].MimeType, L"image/png")) png = ici[i].Clsid;
        rc = res.Save(argv[3], &png, nullptr);
        if (rc) Log(L"render: save status %d, bg status %d", rc, bg.GetLastStatus());
        if (const char* af = getenv("LW_ANIMFRAMES")) {   // tests: the clock animation as 7 frames, <out>-0.png ..: 1 flip,
            const int kind = atoi(af) == 1 ? 1 : 2, fresh = atoi(af) == 2;   // 2 draw-in as the lock comes up, 3 draw-in at a minute
            gL.shown = true; gOverlay = new Dib(out.w, out.h);
            std::vector<uint32_t> prev; ClockShape was;
            gWantClk = true;
            if (!fresh) {   // from the minute before
                gMinuteShift = -1; DrawOverlay(*gOverlay); gMinuteShift = 0;
                prev.assign(gOverlay->px, gOverlay->px + size_t(out.w) * out.h); was.digs = gClk.digs; was.cells = gClk.cells;
            }
            DrawOverlay(*gOverlay); gWantClk = false;
            AnimBegin(kind, fresh, prev, was);
            for (int i = 0; i <= 6; i++) {
                if (gAnim.kind) AnimDraw(i / 6.0);
                Gdiplus::Bitmap fo(out.w, out.h, out.w * 4, PixelFormat32bppPARGB, (BYTE*)gOverlay->px), fr(out.w, out.h, PixelFormat32bppARGB);
                { Gdiplus::Graphics g(&fr); g.DrawImage(&bg, 0, 0, out.w, out.h); g.DrawImage(&fo, 0, 0, out.w, out.h); }
                std::wstring p = argv[3]; p = p.substr(0, p.size() - 4) + L"-" + std::to_wstring(i) + L".png";
                fr.Save(p.c_str(), &png, nullptr);
            }
        }
    } else if (a1 == L"--mask" && argc >= 4) {   // diagnostics: livewall --mask <video> <mask.png> [preview.png]
        rc = MakeDepthMask(argv[2], argv[3], argc > 4 ? argv[4] : L"") ? 0 : 1;
    } else if (a1 == L"--frame" && argc >= 4) {   // diagnostics: livewall --frame <video> <out.jpg>
        rc = SaveFirstFrame(argv[2], argv[3]) ? 0 : 1;
    } else if (a1 == L"--install" || a1 == L"--uninstall") {
        rc = Install(a1 == L"--uninstall");
    } else {
        SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
        rc = RunDesktop(hi);
    }
    MFShutdown();
    return rc;
}
