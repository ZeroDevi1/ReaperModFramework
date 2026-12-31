#include "rmf/mod_api.h"
#include "rmf/native_theme.h"
#include "s3_client.h"
#include "s3_sync_engine.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <commctrl.h>
#include <cstdio>
#include <cwchar>
#include <memory>
#include <mutex>
#include <objidl.h>
#include <gdiplus.h>
#include <string>
#include <thread>
#include <vector>
#include <windowsx.h>

namespace rmf::mods {
namespace {

using namespace rmf::s3;

constexpr wchar_t kS3WndClass[] = L"RMF_S3SyncDialogClass";
constexpr UINT_PTR kEditFocusSubclassId = 0x52533345u; // 'RS3E'

enum EditId : int {
    kEdEndpoint = 2001,
    kEdRegion = 2002,
    kEdBucket = 2003,
    kEdPrefix = 2004,
    kEdAccessKey = 2005,
    kEdSecretKey = 2006,
    kEdPathRules = 2007,
};

enum class ActiveTab : int {
    Sync = 0,
    Config = 1,
};

enum class HitKind : uint8_t {
    None = 0,
    TabSync,
    TabConfig,
    BtnRefreshSlots,
    SlotCard,
    ScopePill,
    BtnRollback,
    BtnPreview,
    BtnPush,
    BtnPull,
    BtnSync,
    BtnCancel,
    BtnPathStyle,
    BtnToggleSecret,
    BtnTestConn,
    BtnSaveProfile,
    SegRetention,
    BtnUpdateMerged,
    SegShortcut,
    SegConflict,
    BtnAdaptPaths,
};

struct HitZone {
    RECT rc{};
    HitKind kind = HitKind::None;
    int arg = 0;
};

struct EditWell {
    int id = 0;
    HWND hwnd = nullptr;
    RECT wellRc{};
    bool multiline = false;
    bool enabled = true;
};

struct S3UiState {
    HWND hwnd = nullptr;
    HFONT editFont = nullptr;
    HBRUSH wellBrush = nullptr;
    HBRUSH wellDisBrush = nullptr;
    COLORREF cachedWellCol = 0;
    COLORREF cachedDisCol = 0;
    double dpi = 1.0;
    ULONG_PTR gdiplusToken = 0;

    ActiveTab tab = ActiveTab::Sync;
    SyncProfile profile;
    bool profileLoaded = false;
    bool showSecret = false;

    std::vector<CloudSlotInfo> remoteSlots;
    std::string selectedSlotKey; // 空或 "channels/merged/manifest.json" 表示多平台合并
    std::vector<PlanEntry> entries;
    int scrollRow = 0;
    RECT tableBodyRc{};

    std::string statusText = "就绪";
    bool statusIsError = false;
    bool statusIsOk = false;

    std::vector<HitZone> hits;
    int hoverIdx = -1;
    HWND focusedEdit = nullptr;
    EditWell edits[7]{};

    std::atomic<bool> busy{false};
    std::atomic<bool> shuttingDown{false};
    std::atomic<int> liveWorkers{0};
    std::mutex jobMutex;
    std::shared_ptr<S3CancelToken> activeCancel;

    std::mutex progressMutex;
    std::string pendingProgressText;
    std::atomic<bool> progressPosted{false};
    std::atomic<ULONGLONG> lastProgressPostMs{0};
};

S3UiState g_ui;
std::atomic<bool> g_modEnabled{true};

void EnsureGdiplus() noexcept {
    if (g_ui.gdiplusToken != 0) return;
    Gdiplus::GdiplusStartupInput input;
    Gdiplus::GdiplusStartup(&g_ui.gdiplusToken, &input, nullptr);
}

inline Gdiplus::Color PalCol(rmf::theme::ColorRgb c, BYTE a = 255) noexcept {
    return Gdiplus::Color(a, c.r, c.g, c.b);
}

inline RECT MakeRectF(float x, float y, float w, float h) noexcept {
    return RECT{
        static_cast<LONG>(std::lround(x)),
        static_cast<LONG>(std::lround(y)),
        static_cast<LONG>(std::lround(x + w)),
        static_cast<LONG>(std::lround(y + h)),
    };
}

void BuildRoundRectPath(Gdiplus::GraphicsPath& path, float x, float y, float w, float h, float r) {
    const float rr = (std::max)(0.5f, (std::min)(r, (std::min)(w, h) * 0.5f));
    const float d = rr * 2.0f;
    path.AddArc(x, y, d, d, 180.0f, 90.0f);
    path.AddArc(x + w - d, y, d, d, 270.0f, 90.0f);
    path.AddArc(x + w - d, y + h - d, d, d, 0.0f, 90.0f);
    path.AddArc(x, y + h - d, d, d, 90.0f, 90.0f);
    path.CloseFigure();
}

void FillRoundRect(Gdiplus::Graphics& g, float x, float y, float w, float h, float r, const Gdiplus::Brush& br) {
    Gdiplus::GraphicsPath p;
    BuildRoundRectPath(p, x, y, w, h, r);
    g.FillPath(&br, &p);
}

void DrawRoundRect(Gdiplus::Graphics& g, float x, float y, float w, float h, float r, const Gdiplus::Pen& pen) {
    Gdiplus::GraphicsPath p;
    BuildRoundRectPath(p, x, y, w, h, r);
    g.DrawPath(&pen, &p);
}

void DrawTextUtf8(Gdiplus::Graphics& g,
                  const std::string& utf8,
                  const Gdiplus::Font& font,
                  const Gdiplus::RectF& rc,
                  const Gdiplus::Brush& brush,
                  Gdiplus::StringAlignment hAlign = Gdiplus::StringAlignmentNear,
                  Gdiplus::StringAlignment vAlign = Gdiplus::StringAlignmentCenter) {
    const std::wstring w = ReaperBridge::Utf8ToWide(utf8);
    Gdiplus::StringFormat fmt(Gdiplus::StringFormatFlagsNoWrap);
    fmt.SetAlignment(hAlign);
    fmt.SetLineAlignment(vAlign);
    fmt.SetTrimming(Gdiplus::StringTrimmingEllipsisCharacter);
    g.DrawString(w.c_str(), static_cast<INT>(w.size()), &font, rc, &fmt, &brush);
}

void PushHit(const RECT& rc, HitKind kind, int arg = 0) {
    g_ui.hits.push_back(HitZone{rc, kind, arg});
}

void RepaintDialog() noexcept {
    if (g_ui.hwnd && IsWindow(g_ui.hwnd)) {
        InvalidateRect(g_ui.hwnd, nullptr, FALSE);
    }
}

void ReleaseGdi() noexcept {
    if (g_ui.editFont) { DeleteObject(g_ui.editFont); g_ui.editFont = nullptr; }
    if (g_ui.wellBrush) { DeleteObject(g_ui.wellBrush); g_ui.wellBrush = nullptr; }
    if (g_ui.wellDisBrush) { DeleteObject(g_ui.wellDisBrush); g_ui.wellDisBrush = nullptr; }
    g_ui.cachedWellCol = 0;
    g_ui.cachedDisCol = 0;
}

void EnsureThemeBrushes(const rmf::theme::NativePalette& pal) noexcept {
    const COLORREF wCol = pal.wellBg.ToColorRef();
    const COLORREF dCol = rmf::theme::MixRgb(pal.wellBg, pal.panelBg, 0.45f).ToColorRef();
    if (!g_ui.wellBrush || g_ui.cachedWellCol != wCol) {
        if (g_ui.wellBrush) DeleteObject(g_ui.wellBrush);
        g_ui.wellBrush = CreateSolidBrush(wCol);
        g_ui.cachedWellCol = wCol;
    }
    if (!g_ui.wellDisBrush || g_ui.cachedDisCol != dCol) {
        if (g_ui.wellDisBrush) DeleteObject(g_ui.wellDisBrush);
        g_ui.wellDisBrush = CreateSolidBrush(dCol);
        g_ui.cachedDisCol = dCol;
    }
}

std::string GetEditUtf8(int id) {
    for (const auto& ew : g_ui.edits) {
        if (ew.id != id || !ew.hwnd || !IsWindow(ew.hwnd)) continue;
        const int len = GetWindowTextLengthW(ew.hwnd);
        if (len <= 0) return {};
        std::wstring w(static_cast<size_t>(len) + 1, L'\0');
        const int got = GetWindowTextW(ew.hwnd, w.data(), len + 1);
        w.resize(static_cast<size_t>((std::max)(0, got)));
        return ReaperBridge::WideToUtf8(w);
    }
    return {};
}

void SetEditUtf8(int id, const std::string& utf8) {
    for (const auto& ew : g_ui.edits) {
        if (ew.id != id || !ew.hwnd || !IsWindow(ew.hwnd)) continue;
        const std::wstring w = ReaperBridge::Utf8ToWide(utf8);
        SetWindowTextW(ew.hwnd, w.c_str());
        return;
    }
}

void PullEditsIntoProfile() {
    g_ui.profile.s3.endpoint = GetEditUtf8(kEdEndpoint);
    g_ui.profile.s3.region = GetEditUtf8(kEdRegion);
    g_ui.profile.s3.bucket = GetEditUtf8(kEdBucket);
    g_ui.profile.s3.prefix = GetEditUtf8(kEdPrefix);
    g_ui.profile.s3.accessKey = GetEditUtf8(kEdAccessKey);
    g_ui.profile.s3.secretKey = GetEditUtf8(kEdSecretKey);
    g_ui.profile.pathRules = ParsePathRulesText(GetEditUtf8(kEdPathRules));
}

void PushProfileToEdits() {
    SetEditUtf8(kEdEndpoint, g_ui.profile.s3.endpoint);
    SetEditUtf8(kEdRegion, g_ui.profile.s3.region);
    SetEditUtf8(kEdBucket, g_ui.profile.s3.bucket);
    SetEditUtf8(kEdPrefix, g_ui.profile.s3.prefix);
    SetEditUtf8(kEdAccessKey, g_ui.profile.s3.accessKey);
    SetEditUtf8(kEdSecretKey, g_ui.profile.s3.secretKey);
    SetEditUtf8(kEdPathRules, FormatPathRulesText(g_ui.profile.pathRules));
}

bool IsProfileConfigured(const SyncProfile& p) noexcept {
    return !p.s3.endpoint.empty() && !p.s3.bucket.empty() && !p.s3.accessKey.empty() && !p.s3.secretKey.empty();
}

void SetStatus(const std::string& text, bool isError = false, bool isOk = false) {
    g_ui.statusText = text;
    g_ui.statusIsError = isError;
    g_ui.statusIsOk = isOk;
    RepaintDialog();
}

std::string ShortTimeLabel(const std::string& isoUtc) {
    // "2026-12-31T04:45:00Z" -> "12-31 04:45"
    if (isoUtc.size() >= 16 && isoUtc[4] == '-' && isoUtc[10] == 'T') {
        return isoUtc.substr(5, 5) + " " + isoUtc.substr(11, 5);
    }
    return isoUtc.empty() ? "-" : isoUtc;
}

std::string FormatBytesUtf8(uint64_t bytes) {
    char buf[32] = {};
    if (bytes >= 1024ULL * 1024ULL) {
        std::snprintf(buf, sizeof(buf), "%.1f MB", static_cast<double>(bytes) / (1024.0 * 1024.0));
    } else if (bytes >= 1024ULL) {
        std::snprintf(buf, sizeof(buf), "%.1f KB", static_cast<double>(bytes) / 1024.0);
    } else {
        std::snprintf(buf, sizeof(buf), "%llu B", static_cast<unsigned long long>(bytes));
    }
    return buf;
}

const char* OpLabelUtf8(SyncOpKind op) noexcept {
    switch (op) {
        case SyncOpKind::Push: return "上传";
        case SyncOpKind::Pull: return "拉取";
        case SyncOpKind::ConflictPush: return "冲突→上传";
        case SyncOpKind::ConflictPull: return "冲突→拉取";
        default: return "跳过";
    }
}

const char* CategoryLabelUtf8(const std::string& cat) noexcept {
    if (cat == "core") return "核心配置";
    if (cat == "keymaps") return "快捷键";
    if (cat == "extensions") return "扩展配置";
    if (cat == "scripts") return "脚本";
    if (cat == "templates") return "模板预设";
    if (cat == "themes") return "主题外观";
    return "其他";
}

std::string SlotTitleUtf8(const CloudSlotInfo& s) {
    if (s.slotType == "merged") return "多平台合并";
    if (s.slotType == "windows") return (s.rankInPlatform == 0) ? "Windows 最新" : "Windows 上一份";
    if (s.slotType == "macos") return (s.rankInPlatform == 0) ? "macOS 最新" : "macOS 上一份";
    return (s.rankInPlatform == 0) ? (s.slotType + " 最新") : (s.slotType + " 上一份");
}

void EnsureValidSelectedSlot() {
    if (g_ui.remoteSlots.empty()) {
        g_ui.selectedSlotKey.clear();
        return;
    }
    for (const auto& s : g_ui.remoteSlots) {
        if (s.packageKey == g_ui.selectedSlotKey) return;
    }
    g_ui.selectedSlotKey = g_ui.remoteSlots.front().packageKey;
}

void RelayoutConfigEdits() {
    if (!g_ui.hwnd || !IsWindow(g_ui.hwnd)) return;
    RECT cr{};
    GetClientRect(g_ui.hwnd, &cr);
    const float w = static_cast<float>((std::max)(480L, cr.right - cr.left));
    const float d = static_cast<float>(g_ui.dpi);
    const float pad = 16.0f * d;
    const float headerH = 44.0f * d;
    const float cardPad = 14.0f * d;
    const float cardX = pad;
    const float cardW = w - pad * 2.0f;
    const float innerX = cardX + cardPad;
    const float innerW = cardW - cardPad * 2.0f;
    const float lblW = 72.0f * d;
    const float rowH = 28.0f * d;
    const float rowGap = 10.0f * d;

    // Card 1: S3 存储
    float y = headerH + 14.0f * d + 28.0f * d; // title inside card
    // Row 1: Endpoint + Region
    const float regLblW = 54.0f * d;
    const float regEditW = 112.0f * d;
    const float epW = (std::max)(140.0f * d, innerW - lblW - regLblW - regEditW - 18.0f * d);
    g_ui.edits[0].wellRc = MakeRectF(innerX + lblW, y, epW, rowH);
    g_ui.edits[1].wellRc = MakeRectF(innerX + innerW - regEditW, y, regEditW, rowH);
    y += rowH + rowGap;

    // Row 2: Bucket + Prefix + Path-Style pill
    const float psPillW = 94.0f * d;
    const float pfxLblW = 48.0f * d;
    const float halfAvail = (std::max)(180.0f * d, innerW - lblW - pfxLblW - psPillW - 28.0f * d);
    const float bktW = std::floor(halfAvail * 0.50f);
    const float pfxW = halfAvail - bktW;
    g_ui.edits[2].wellRc = MakeRectF(innerX + lblW, y, bktW, rowH);
    g_ui.edits[3].wellRc = MakeRectF(innerX + lblW + bktW + 10.0f * d + pfxLblW, y, pfxW, rowH);
    y += rowH + rowGap;

    // Row 3: Access Key + Secret Key (with eye toggle inside right)
    const float secLblW = 72.0f * d;
    const float eyeW = 36.0f * d;
    const float keyAvail = (std::max)(180.0f * d, innerW - lblW - secLblW - eyeW - 14.0f * d);
    const float akW = std::floor(keyAvail * 0.44f);
    const float skW = keyAvail - akW;
    g_ui.edits[4].wellRc = MakeRectF(innerX + lblW, y, akW, rowH);
    g_ui.edits[5].wellRc = MakeRectF(innerX + lblW + akW + 10.0f * d + secLblW, y, skW, rowH);

    // Card 2: 同步与保留策略
    const float card1H = 28.0f * d + rowH * 3.0f + rowGap * 2.0f + 44.0f * d + 14.0f * d;
    const float card2Y = headerH + 14.0f * d + card1H + 12.0f * d;
    const float rulesY = card2Y + 28.0f * d + (rowH + rowGap) * 3.0f + 26.0f * d;
    const float bottomBarH = 34.0f * d;
    const float availH = static_cast<float>(cr.bottom - cr.top) - bottomBarH - 12.0f * d - rulesY - 12.0f * d;
    const float rulesH = std::clamp(availH, 54.0f * d, 130.0f * d);
    g_ui.edits[6].wellRc = MakeRectF(innerX + lblW, rulesY, innerW - lblW, rulesH);
    g_ui.edits[6].enabled = g_ui.profile.adaptPaths;

    const bool showEdits = (g_ui.tab == ActiveTab::Config);
    const int lineH = (std::max)(16, static_cast<int>(std::lround(17.0 * g_ui.dpi)));
    const int padX = (std::max)(6, static_cast<int>(std::lround(7.0 * g_ui.dpi)));

    for (auto& ew : g_ui.edits) {
        if (!ew.hwnd || !IsWindow(ew.hwnd)) continue;
        if (!showEdits) {
            ShowWindow(ew.hwnd, SW_HIDE);
            continue;
        }
        const int ww = (std::max)(20, static_cast<int>(ew.wellRc.right - ew.wellRc.left));
        const int wh = (std::max)(18, static_cast<int>(ew.wellRc.bottom - ew.wellRc.top));
        if (ew.multiline) {
            MoveWindow(ew.hwnd, ew.wellRc.left + padX, ew.wellRc.top + 5, ww - padX * 2, (std::max)(16, wh - 10), TRUE);
            EnableWindow(ew.hwnd, ew.enabled ? TRUE : FALSE);
        } else {
            const int ey = ew.wellRc.top + (wh - lineH) / 2;
            MoveWindow(ew.hwnd, ew.wellRc.left + padX, ey, ww - padX * 2, lineH, TRUE);
        }
        ShowWindow(ew.hwnd, SW_SHOW);
    }
}

void CancelActiveJob() noexcept {
    std::shared_ptr<S3CancelToken> tok;
    {
        std::lock_guard<std::mutex> lock(g_ui.jobMutex);
        tok = g_ui.activeCancel;
    }
    if (tok) {
        tok->Cancel();
    }
}

void PostCoalescedProgress(const std::string& line, bool force = false) {
    if (g_ui.shuttingDown.load(std::memory_order_acquire)) return;
    {
        std::lock_guard<std::mutex> lock(g_ui.progressMutex);
        g_ui.pendingProgressText = line;
    }
    const ULONGLONG now = GetTickCount64();
    const ULONGLONG prev = g_ui.lastProgressPostMs.load(std::memory_order_acquire);
    if (!force && (now - prev) < 80ULL) return;
    if (g_ui.progressPosted.exchange(true, std::memory_order_acq_rel)) return;
    g_ui.lastProgressPostMs.store(now, std::memory_order_release);

    ReaperBridge::PostUiTask([]() {
        g_ui.progressPosted.store(false, std::memory_order_release);
        if (!g_ui.busy.load(std::memory_order_acquire)) return;
        std::string msg;
        {
            std::lock_guard<std::mutex> lock(g_ui.progressMutex);
            msg = g_ui.pendingProgressText;
        }
        if (!msg.empty()) {
            SetStatus(msg, false, false);
        }
    });
}

void StartAsyncJob(std::function<void(const std::shared_ptr<S3CancelToken>&)> job) {
    if (g_ui.busy.exchange(true, std::memory_order_acq_rel)) return;

    auto cancelTok = std::make_shared<S3CancelToken>();
    {
        std::lock_guard<std::mutex> lock(g_ui.jobMutex);
        g_ui.activeCancel = cancelTok;
    }
    RepaintDialog();

    g_ui.liveWorkers.fetch_add(1, std::memory_order_acq_rel);
    std::thread([fn = std::move(job), cancelTok]() {
        try {
            fn(cancelTok);
        } catch (...) {
            if (!g_ui.shuttingDown.load(std::memory_order_acquire)) {
                ReaperBridge::PostUiTask([]() {
                    SetStatus("同步任务发生异常", true, false);
                });
            }
        }
        {
            std::lock_guard<std::mutex> lock(g_ui.jobMutex);
            if (g_ui.activeCancel == cancelTok) g_ui.activeCancel.reset();
        }
        g_ui.busy.store(false, std::memory_order_release);
        g_ui.liveWorkers.fetch_sub(1, std::memory_order_acq_rel);
        if (!g_ui.shuttingDown.load(std::memory_order_acquire)) {
            ReaperBridge::PostUiTask([]() {
                RepaintDialog();
            });
        }
    }).detach();
}

void RunRefreshSlotsAsync(const SyncProfile& profile, bool silentIfUnconfigured) {
    if (!IsProfileConfigured(profile)) {
        if (!silentIfUnconfigured) SetStatus("请先在「连接与策略」填写 S3 配置", true, false);
        return;
    }
    SetStatus("正在刷新云端版本...");
    StartAsyncJob([profile](const std::shared_ptr<S3CancelToken>& cancelTok) {
        const CloudIndexResult res = FetchRemoteSlots(profile, cancelTok.get());
        if (g_ui.shuttingDown.load(std::memory_order_acquire)) return;
        ReaperBridge::PostUiTask([res, cancelled = cancelTok->IsCancelled()]() {
            if (cancelled) {
                SetStatus("已取消", false, false);
                return;
            }
            if (!res.ok) {
                SetStatus("读取云端版本失败：" + res.error, true, false);
                return;
            }
            g_ui.remoteSlots = res.slots;
            EnsureValidSelectedSlot();
            if (g_ui.remoteSlots.empty()) {
                SetStatus("云端尚无快照，可执行上传初始化", false, true);
            } else {
                SetStatus("已载入 " + std::to_string(g_ui.remoteSlots.size()) + " 份云端配置", false, true);
            }
        });
    });
}

void RunSyncAsync(const SyncProfile& profile, SyncMode mode) {
    if (!IsProfileConfigured(profile)) {
        g_ui.tab = ActiveTab::Config;
        RelayoutConfigEdits();
        SetStatus("请先填写 S3 连接信息", true, false);
        return;
    }
    const std::wstring resDir = ReaperBridge::ResourceDir();
    const std::string targetKey = g_ui.selectedSlotKey;
    SetStatus("正在连接云端...");
    StartAsyncJob([profile, resDir, mode, targetKey](const std::shared_ptr<S3CancelToken>& cancelTok) {
        const SyncReport rep = ExecuteSync(
            profile, resDir, mode, targetKey,
            [](int done, int total, const std::string& msg) {
                std::string line = msg;
                if (total > 1 && done > 0) {
                    line = "[" + std::to_string(done) + "/" + std::to_string(total) + "] " + msg;
                }
                PostCoalescedProgress(line, done == 0 || done == total);
            },
            cancelTok.get());

        if (g_ui.shuttingDown.load(std::memory_order_acquire)) return;
        ReaperBridge::PostUiTask([rep, mode]() {
            if (!rep.remoteSlots.empty()) {
                g_ui.remoteSlots = rep.remoteSlots;
                EnsureValidSelectedSlot();
            }
            if (rep.cancelled) {
                SetStatus("同步已取消", false, false);
                return;
            }
            g_ui.entries = rep.entries;
            g_ui.scrollRow = 0;
            if (!rep.ok) {
                SetStatus("失败：" + rep.error, true, false);
                return;
            }
            if (rep.rmfIniUpdated) {
                StateStore::Reload();
                StateStore::NotifyListeners();
            }
            std::string summary;
            if (mode == SyncMode::Preview) {
                summary = rep.targetSlotLabel + " · 上传 " + std::to_string(rep.pushedCount) +
                          " · 拉取 " + std::to_string(rep.pulledCount) +
                          " · 冲突 " + std::to_string(rep.conflictCount) +
                          " · 一致 " + std::to_string(rep.skippedCount);
            } else {
                summary = "完成 · 上传 " + std::to_string(rep.pushedCount) +
                          " · 拉取 " + std::to_string(rep.pulledCount);
                if (rep.archiveBytes > 0) {
                    summary += " · 压缩包 " + FormatBytesUtf8(rep.archiveBytes);
                }
                if (rep.prunedPackages > 0) {
                    summary += " · 已清理 " + std::to_string(rep.prunedPackages) + " 旧包";
                }
                if (rep.reaperCoreUpdated) {
                    summary += " · 核心配置重启生效";
                }
            }
            SetStatus(summary, false, true);
        });
    });
}

void RunTestConnectionAsync(const SyncProfile& profile) {
    SetStatus("正在测试连接...");
    StartAsyncJob([profile](const std::shared_ptr<S3CancelToken>& cancelTok) {
        S3Client cli(profile.s3, cancelTok.get());
        const S3Response r = cli.TestConnection();
        CloudIndexResult idx;
        if (r.ok && !cancelTok->IsCancelled()) idx = FetchRemoteSlots(profile, cancelTok.get());
        if (g_ui.shuttingDown.load(std::memory_order_acquire)) return;
        ReaperBridge::PostUiTask([r, idx, cancelled = cancelTok->IsCancelled()]() {
            if (cancelled) {
                SetStatus("已取消", false, false);
                return;
            }
            if (r.ok) {
                if (idx.ok) {
                    g_ui.remoteSlots = idx.slots;
                    EnsureValidSelectedSlot();
                }
                SetStatus("连接成功 HTTP " + std::to_string(r.httpStatus) +
                              (idx.ok ? (" · 云端 " + std::to_string(idx.slots.size()) + " 份配置") : ""),
                          false, true);
            } else {
                SetStatus("连接失败：" + r.error, true, false);
            }
        });
    });
}

void PaintDialog(HWND hwnd) {
    EnsureGdiplus();
    PAINTSTRUCT ps{};
    HDC hdc = BeginPaint(hwnd, &ps);
    RECT cr{};
    GetClientRect(hwnd, &cr);
    const int w = (std::max)(1, static_cast<int>(cr.right - cr.left));
    const int h = (std::max)(1, static_cast<int>(cr.bottom - cr.top));

    const auto& pal = rmf::theme::CurrentPalette();
    EnsureThemeBrushes(pal);

    HDC memDc = CreateCompatibleDC(hdc);
    HBITMAP memBmp = CreateCompatibleBitmap(hdc, w, h);
    HGDIOBJ oldBmp = SelectObject(memDc, memBmp);

    g_ui.hits.clear();
    const float d = static_cast<float>(g_ui.dpi);
    const bool isBusy = g_ui.busy.load(std::memory_order_acquire);

    const auto accentBorder = rmf::theme::MixRgb(pal.accent, pal.border, 0.35f);
    const auto accentFill = rmf::theme::MixRgb(pal.accent, pal.btnActiveBg, 0.68f);
    const auto okCol = rmf::theme::FromRgb24(0x4CC38A);
    const auto warnCol = rmf::theme::FromRgb24(0xE0A84B);
    const auto errCol = rmf::theme::FromRgb24(0xE06C75);
    const auto pullCol = rmf::theme::FromRgb24(0x58A6FF);

    {
        Gdiplus::Graphics g(memDc);
        g.SetSmoothingMode(Gdiplus::SmoothingModeHighQuality);
        g.SetTextRenderingHint(Gdiplus::TextRenderingHintClearTypeGridFit);

        Gdiplus::FontFamily fam(L"Microsoft YaHei UI");
        Gdiplus::Font titleFont(&fam, 12.5f * d, Gdiplus::FontStyleBold, Gdiplus::UnitPixel);
        Gdiplus::Font bodyFont(&fam, 12.0f * d, Gdiplus::FontStyleRegular, Gdiplus::UnitPixel);
        Gdiplus::Font boldFont(&fam, 12.0f * d, Gdiplus::FontStyleBold, Gdiplus::UnitPixel);
        Gdiplus::Font smallFont(&fam, 11.0f * d, Gdiplus::FontStyleRegular, Gdiplus::UnitPixel);

        Gdiplus::SolidBrush rootBr(PalCol(pal.panelBg));
        Gdiplus::SolidBrush barBr(PalCol(pal.toolbarBg));
        Gdiplus::SolidBrush cardBr(PalCol(pal.surfaceBg));
        Gdiplus::SolidBrush wellBr(PalCol(pal.wellBg));
        Gdiplus::SolidBrush txtPri(PalCol(pal.textPrimary));
        Gdiplus::SolidBrush txtSec(PalCol(pal.textSecondary));
        Gdiplus::SolidBrush txtMut(PalCol(pal.textMuted));
        Gdiplus::Pen borderPen(PalCol(pal.border), 1.0f);
        Gdiplus::Pen subPen(PalCol(pal.borderSubtle), 1.0f);
        Gdiplus::Pen focusPen(PalCol(pal.borderFocus), 1.25f);
        Gdiplus::Pen accentPen(PalCol(accentBorder), 1.15f);

        g.FillRectangle(&rootBr, 0, 0, w, h);

        auto drawButton = [&](float x, float y, float bw, float bh, const std::string& label,
                              HitKind kind, int arg, bool primary, bool disabled) {
            const int idx = static_cast<int>(g_ui.hits.size());
            const bool hov = (!disabled && idx == g_ui.hoverIdx);
            const auto baseBg = primary ? accentFill : pal.btnBg;
            const auto fill = disabled ? pal.surfaceBg
                                       : (hov ? rmf::theme::AdjustLuma(baseBg, pal.isDark ? 9 : -9) : baseBg);
            Gdiplus::SolidBrush br(PalCol(fill));
            FillRoundRect(g, x, y, bw, bh, 4.0f * d, br);
            Gdiplus::Pen p(PalCol(disabled ? pal.borderSubtle : (primary ? accentBorder : (hov ? pal.borderFocus : pal.border))), 1.0f);
            DrawRoundRect(g, x, y, bw, bh, 4.0f * d, p);
            DrawTextUtf8(g, label, primary ? boldFont : bodyFont,
                         Gdiplus::RectF(x, y, bw, bh),
                         disabled ? txtMut : txtPri,
                         Gdiplus::StringAlignmentCenter, Gdiplus::StringAlignmentCenter);
            if (!disabled) PushHit(MakeRectF(x, y, bw, bh), kind, arg);
        };

        auto drawTogglePill = [&](float x, float y, float pw, float ph, const std::string& label,
                                  bool active, HitKind kind, int arg) {
            const int idx = static_cast<int>(g_ui.hits.size());
            const bool hov = (idx == g_ui.hoverIdx);
            const auto bg = active ? pal.btnActiveBg : (hov ? rmf::theme::AdjustLuma(pal.wellBg, 8) : pal.wellBg);
            Gdiplus::SolidBrush br(PalCol(bg));
            FillRoundRect(g, x, y, pw, ph, 4.0f * d, br);
            Gdiplus::Pen p(PalCol(active ? accentBorder : (hov ? pal.border : pal.borderSubtle)), 1.0f);
            DrawRoundRect(g, x, y, pw, ph, 4.0f * d, p);
            const float dotR = 3.0f * d;
            const float dotX = x + 9.0f * d;
            const float dotY = y + ph * 0.5f - dotR;
            Gdiplus::SolidBrush dotBr(PalCol(active ? pal.accent : pal.textMuted, active ? 255 : 110));
            g.FillEllipse(&dotBr, dotX, dotY, dotR * 2.0f, dotR * 2.0f);
            DrawTextUtf8(g, label, bodyFont,
                         Gdiplus::RectF(x + 18.0f * d, y, pw - 22.0f * d, ph),
                         active ? txtPri : txtSec,
                         Gdiplus::StringAlignmentNear, Gdiplus::StringAlignmentCenter);
            PushHit(MakeRectF(x, y, pw, ph), kind, arg);
        };

        auto drawSegmented = [&](float x, float y, float totalW, float sh,
                                 const std::vector<std::string>& labels, int selectedIdx,
                                 HitKind kind) {
            FillRoundRect(g, x, y, totalW, sh, 4.5f * d, wellBr);
            DrawRoundRect(g, x, y, totalW, sh, 4.5f * d, subPen);
            if (labels.empty()) return;
            const float segW = (totalW - 4.0f * d) / static_cast<float>(labels.size());
            for (int i = 0; i < static_cast<int>(labels.size()); ++i) {
                const float sx = x + 2.0f * d + segW * static_cast<float>(i);
                const float sy = y + 2.0f * d;
                const float ih = sh - 4.0f * d;
                const int hitIdx = static_cast<int>(g_ui.hits.size());
                const bool sel = (i == selectedIdx);
                const bool hov = (hitIdx == g_ui.hoverIdx);
                if (sel || hov) {
                    Gdiplus::SolidBrush sbr(PalCol(sel ? pal.btnActiveBg : rmf::theme::AdjustLuma(pal.wellBg, 7)));
                    FillRoundRect(g, sx, sy, segW, ih, 3.5f * d, sbr);
                    if (sel) {
                        DrawRoundRect(g, sx, sy, segW, ih, 3.5f * d, accentPen);
                    }
                }
                DrawTextUtf8(g, labels[static_cast<size_t>(i)], sel ? boldFont : bodyFont,
                             Gdiplus::RectF(sx, sy, segW, ih),
                             sel ? txtPri : txtSec,
                             Gdiplus::StringAlignmentCenter, Gdiplus::StringAlignmentCenter);
                PushHit(MakeRectF(sx, sy, segW, ih), kind, i);
            }
        };

        // ---- 顶栏：双标签切换 + 连接状态胶囊 ----
        const float pad = 16.0f * d;
        const float headerH = 44.0f * d;
        g.FillRectangle(&barBr, 0.0f, 0.0f, static_cast<float>(w), headerH);
        g.DrawLine(&subPen, 0.0f, headerH - 1.0f, static_cast<float>(w), headerH - 1.0f);

        const float tabRailW = 196.0f * d;
        const float tabRailH = 28.0f * d;
        const float tabRailY = (headerH - tabRailH) * 0.5f;
        FillRoundRect(g, pad, tabRailY, tabRailW, tabRailH, 5.0f * d, wellBr);
        DrawRoundRect(g, pad, tabRailY, tabRailW, tabRailH, 5.0f * d, subPen);

        auto drawTab = [&](int idx, float tx, float tw, const std::string& title, HitKind hk) {
            const bool active = (static_cast<int>(g_ui.tab) == idx);
            const int hIdx = static_cast<int>(g_ui.hits.size());
            const bool hov = (hIdx == g_ui.hoverIdx);
            if (active || hov) {
                Gdiplus::SolidBrush tb(PalCol(active ? pal.btnActiveBg : rmf::theme::AdjustLuma(pal.wellBg, 7)));
                FillRoundRect(g, tx, tabRailY + 2.0f * d, tw, tabRailH - 4.0f * d, 4.0f * d, tb);
                if (active) {
                    DrawRoundRect(g, tx, tabRailY + 2.0f * d, tw, tabRailH - 4.0f * d, 4.0f * d, borderPen);
                    Gdiplus::SolidBrush ab(PalCol(pal.accent));
                    g.FillRectangle(&ab, tx + 10.0f * d, tabRailY + tabRailH - 4.5f * d, tw - 20.0f * d, 2.0f * d);
                }
            }
            DrawTextUtf8(g, title, active ? boldFont : bodyFont,
                         Gdiplus::RectF(tx, tabRailY, tw, tabRailH),
                         active ? txtPri : txtSec,
                         Gdiplus::StringAlignmentCenter, Gdiplus::StringAlignmentCenter);
            PushHit(MakeRectF(tx, tabRailY, tw, tabRailH), hk, idx);
        };
        drawTab(0, pad + 2.0f * d, 84.0f * d, "同步", HitKind::TabSync);
        drawTab(1, pad + 86.0f * d, tabRailW - 88.0f * d, "连接与策略", HitKind::TabConfig);

        // 右上角：配置摘要徽章 + 刷新按钮
        float rx = static_cast<float>(w) - pad;
        if (g_ui.tab == ActiveTab::Sync) {
            const float refW = 54.0f * d;
            rx -= refW;
            drawButton(rx, tabRailY, refW, tabRailH, "刷新", HitKind::BtnRefreshSlots, 0, false, isBusy);
            rx -= 8.0f * d;
        }
        const bool configured = IsProfileConfigured(g_ui.profile);
        std::string badgeTxt = configured
                                   ? (g_ui.profile.s3.bucket + (g_ui.profile.s3.prefix.empty() ? "" : ("/" + g_ui.profile.s3.prefix)))
                                   : "未配置 S3";
        const float badgeW = (std::min)(240.0f * d, (std::max)(92.0f * d, rx - (pad + tabRailW + 16.0f * d)));
        if (badgeW >= 80.0f * d) {
            const float bx = rx - badgeW;
            FillRoundRect(g, bx, tabRailY + 2.0f * d, badgeW, tabRailH - 4.0f * d, 11.0f * d, wellBr);
            DrawRoundRect(g, bx, tabRailY + 2.0f * d, badgeW, tabRailH - 4.0f * d, 11.0f * d, subPen);
            Gdiplus::SolidBrush dotB(PalCol(configured ? okCol : warnCol));
            g.FillEllipse(&dotB, bx + 9.0f * d, tabRailY + tabRailH * 0.5f - 3.0f * d, 6.0f * d, 6.0f * d);
            DrawTextUtf8(g, badgeTxt, smallFont,
                         Gdiplus::RectF(bx + 20.0f * d, tabRailY, badgeW - 26.0f * d, tabRailH),
                         configured ? txtSec : txtMut,
                         Gdiplus::StringAlignmentNear, Gdiplus::StringAlignmentCenter);
        }

        if (g_ui.tab == ActiveTab::Sync) {
            // =================================================================
            // Tab 0: 同步工作台
            // =================================================================
            float y = headerH + 12.0f * d;
            const float contentW = static_cast<float>(w) - pad * 2.0f;

            // 1. 云端版本选择卡片条（合并配置 + 各平台最新 1~2 份）
            const float slotCardAreaH = 82.0f * d;
            FillRoundRect(g, pad, y, contentW, slotCardAreaH, 6.0f * d, cardBr);
            DrawRoundRect(g, pad, y, contentW, slotCardAreaH, 6.0f * d, subPen);

            DrawTextUtf8(g, "云端版本", titleFont,
                         Gdiplus::RectF(pad + 12.0f * d, y + 6.0f * d, 100.0f * d, 20.0f * d),
                         txtPri, Gdiplus::StringAlignmentNear, Gdiplus::StringAlignmentCenter);
            const std::string retBadge =
                "每平台保留 " + std::to_string(std::clamp(g_ui.profile.retentionPerPlatform, 1, 2)) + " 份 + 合并";
            DrawTextUtf8(g, retBadge, smallFont,
                         Gdiplus::RectF(pad + contentW - 190.0f * d, y + 6.0f * d, 178.0f * d, 20.0f * d),
                         txtMut, Gdiplus::StringAlignmentFar, Gdiplus::StringAlignmentCenter);

            std::vector<CloudSlotInfo> displaySlots = g_ui.remoteSlots;
            if (displaySlots.empty()) {
                displaySlots.push_back(CloudSlotInfo{
                    "merged", "merged", "packages/merged/latest.tar.gz", "", 0, "", 0, "", "", 0, 0
                });
            }
            const int nSlots = static_cast<int>((std::min)(displaySlots.size(), static_cast<size_t>(5)));
            const float sGap = 8.0f * d;
            const float sX0 = pad + 12.0f * d;
            const float sY0 = y + 29.0f * d;
            const float sH = 44.0f * d;
            const float sW = ((contentW - 24.0f * d) - sGap * static_cast<float>(nSlots - 1)) / static_cast<float>(nSlots);

            for (int i = 0; i < nSlots; ++i) {
                const auto& sl = displaySlots[static_cast<size_t>(i)];
                const float cx = sX0 + (sW + sGap) * static_cast<float>(i);
                const bool sel = (g_ui.selectedSlotKey.empty() && i == 0) || (sl.packageKey == g_ui.selectedSlotKey);
                const int hIdx = static_cast<int>(g_ui.hits.size());
                const bool hov = (hIdx == g_ui.hoverIdx);

                const auto sBg = sel ? pal.btnActiveBg : (hov ? rmf::theme::AdjustLuma(pal.wellBg, 7) : pal.wellBg);
                Gdiplus::SolidBrush sb(PalCol(sBg));
                FillRoundRect(g, cx, sY0, sW, sH, 4.5f * d, sb);
                Gdiplus::Pen sp(PalCol(sel ? pal.accent : (hov ? pal.border : pal.borderSubtle)), sel ? 1.3f : 1.0f);
                DrawRoundRect(g, cx, sY0, sW, sH, 4.5f * d, sp);

                // 顶部左侧平台标识色条
                const auto tagCol = (sl.slotType == "merged") ? pal.accent
                                    : (sl.slotType == "macos") ? okCol : pullCol;
                Gdiplus::SolidBrush stripe(PalCol(tagCol));
                FillRoundRect(g, cx + 1.0f, sY0 + 7.0f * d, 3.0f * d, sH - 14.0f * d, 1.5f * d, stripe);

                DrawTextUtf8(g, SlotTitleUtf8(sl), sel ? boldFont : bodyFont,
                             Gdiplus::RectF(cx + 10.0f * d, sY0 + 4.0f * d, sW - 14.0f * d, 18.0f * d),
                             sel ? txtPri : txtSec,
                             Gdiplus::StringAlignmentNear, Gdiplus::StringAlignmentCenter);

                const std::string meta = sl.fileCount > 0
                                             ? (ShortTimeLabel(sl.updatedAt) + " · " +
                                                (sl.packageSize > 0 ? FormatBytesUtf8(sl.packageSize) : std::to_string(sl.fileCount)))
                                             : "尚未上传";
                DrawTextUtf8(g, meta, smallFont,
                             Gdiplus::RectF(cx + 10.0f * d, sY0 + 23.0f * d, sW - 14.0f * d, 16.0f * d),
                             txtMut, Gdiplus::StringAlignmentNear, Gdiplus::StringAlignmentCenter);
                PushHit(MakeRectF(cx, sY0, sW, sH), HitKind::SlotCard, i);
            }
            y += slotCardAreaH + 10.0f * d;

            // 2. 同步范围胶囊条
            const struct ScopeDef { const char* label; bool* flag; } scopes[6] = {
                {"核心配置", &g_ui.profile.scope.core},
                {"快捷键与鼠标", &g_ui.profile.scope.keymaps},
                {"扩展配置", &g_ui.profile.scope.extensions},
                {"脚本与 JSFX", &g_ui.profile.scope.scripts},
                {"模板与预设", &g_ui.profile.scope.templates},
                {"主题外观", &g_ui.profile.scope.themes},
            };
            const float scH = 26.0f * d;
            const float scGap = 6.0f * d;
            const float scW = (contentW - scGap * 5.0f) / 6.0f;
            for (int i = 0; i < 6; ++i) {
                drawTogglePill(pad + (scW + scGap) * static_cast<float>(i), y, scW, scH,
                               scopes[i].label, *scopes[i].flag, HitKind::ScopePill, i);
            }
            y += scH + 10.0f * d;

            // 3. 自定义 GDI+ 差异/同步清单表（自适应撑满，彻底消除黑字表头）
            const float footerH = 48.0f * d;
            const float statusH = 26.0f * d;
            const float tableH = (std::max)(120.0f * d, static_cast<float>(h) - footerH - statusH - y - 8.0f * d);
            FillRoundRect(g, pad, y, contentW, tableH, 6.0f * d, wellBr);
            DrawRoundRect(g, pad, y, contentW, tableH, 6.0f * d, borderPen);

            const float hdrH = 28.0f * d;
            g.SetClip(Gdiplus::RectF(pad + 1.0f, y + 1.0f, contentW - 2.0f, tableH - 2.0f));
            g.FillRectangle(&barBr, pad + 1.0f, y + 1.0f, contentW - 2.0f, hdrH);
            g.DrawLine(&subPen, pad + 1.0f, y + hdrH, pad + contentW - 1.0f, y + hdrH);

            const float colOpW = 86.0f * d;
            const float colCatW = 86.0f * d;
            const float colSzW = 78.0f * d;
            const float scrollW = 8.0f * d;
            const float colFileW = (std::max)(100.0f * d, contentW - colOpW - colCatW - colSzW - scrollW - 16.0f * d);

            const float xOp = pad + 10.0f * d;
            const float xCat = xOp + colOpW;
            const float xFile = xCat + colCatW;
            const float xSz = xFile + colFileW;

            DrawTextUtf8(g, "操作", smallFont, Gdiplus::RectF(xOp, y + 1.0f, colOpW, hdrH), txtSec);
            DrawTextUtf8(g, "类别", smallFont, Gdiplus::RectF(xCat, y + 1.0f, colCatW, hdrH), txtSec);
            DrawTextUtf8(g, "文件", smallFont, Gdiplus::RectF(xFile, y + 1.0f, colFileW, hdrH), txtSec);
            DrawTextUtf8(g, "大小", smallFont, Gdiplus::RectF(xSz, y + 1.0f, colSzW, hdrH), txtSec,
                         Gdiplus::StringAlignmentFar, Gdiplus::StringAlignmentCenter);

            const float bodyY = y + hdrH + 1.0f;
            const float bodyH = (std::max)(20.0f * d, tableH - hdrH - 2.0f);
            g_ui.tableBodyRc = MakeRectF(pad, bodyY, contentW, bodyH);

            const float rowH = 26.0f * d;
            const int visRows = (std::max)(1, static_cast<int>(bodyH / rowH));
            const int totalRows = static_cast<int>(g_ui.entries.size());
            const int maxScroll = (std::max)(0, totalRows - visRows);
            g_ui.scrollRow = std::clamp(g_ui.scrollRow, 0, maxScroll);

            if (totalRows == 0) {
                DrawTextUtf8(g, isBusy ? "正在扫描与比对..." : "无待同步差异", bodyFont,
                             Gdiplus::RectF(pad, bodyY, contentW, bodyH), txtMut,
                             Gdiplus::StringAlignmentCenter, Gdiplus::StringAlignmentCenter);
            } else {
                Gdiplus::SolidBrush altBr(PalCol(pal.rowAltBg));
                for (int r = 0; r <= visRows && (g_ui.scrollRow + r) < totalRows; ++r) {
                    const int idx = g_ui.scrollRow + r;
                    const float ry = bodyY + static_cast<float>(r) * rowH;
                    if (ry > bodyY + bodyH) break;
                    if ((idx & 1) != 0) {
                        g.FillRectangle(&altBr, pad + 1.0f, ry, contentW - 2.0f, rowH);
                    }
                    const auto& e = g_ui.entries[static_cast<size_t>(idx)];

                    const auto badgeColor =
                        (e.op == SyncOpKind::Push) ? okCol
                        : (e.op == SyncOpKind::Pull) ? pullCol
                                                     : warnCol;
                    Gdiplus::SolidBrush opBg(PalCol(badgeColor, 38));
                    Gdiplus::SolidBrush opTxt(PalCol(badgeColor));
                    const float pillW = 68.0f * d;
                    const float pillH = 18.0f * d;
                    FillRoundRect(g, xOp, ry + (rowH - pillH) * 0.5f, pillW, pillH, 3.0f * d, opBg);
                    DrawTextUtf8(g, OpLabelUtf8(e.op), smallFont,
                                 Gdiplus::RectF(xOp, ry, pillW, rowH), opTxt,
                                 Gdiplus::StringAlignmentCenter, Gdiplus::StringAlignmentCenter);

                    DrawTextUtf8(g, CategoryLabelUtf8(e.category), smallFont,
                                 Gdiplus::RectF(xCat, ry, colCatW - 6.0f * d, rowH), txtSec);
                    DrawTextUtf8(g, e.relPath, bodyFont,
                                 Gdiplus::RectF(xFile, ry, colFileW - 8.0f * d, rowH), txtPri);
                    DrawTextUtf8(g, FormatBytesUtf8(e.size), smallFont,
                                 Gdiplus::RectF(xSz, ry, colSzW, rowH), txtMut,
                                 Gdiplus::StringAlignmentFar, Gdiplus::StringAlignmentCenter);
                }

                if (maxScroll > 0) {
                    const float sbX = pad + contentW - scrollW - 3.0f * d;
                    const float thumbRatio = static_cast<float>(visRows) / static_cast<float>(totalRows);
                    const float thumbH = (std::max)(24.0f * d, bodyH * thumbRatio);
                    const float thumbY = bodyY + (bodyH - thumbH) * (static_cast<float>(g_ui.scrollRow) / static_cast<float>(maxScroll));
                    Gdiplus::SolidBrush sbBr(PalCol(pal.border, 180));
                    FillRoundRect(g, sbX, thumbY + 2.0f, 5.0f * d, thumbH - 4.0f, 2.5f * d, sbBr);
                }
            }
            g.ResetClip();

            // 4. 底部操作按钮条
            const float fY = static_cast<float>(h) - footerH - statusH;
            const float btnH = 30.0f * d;
            const float btnY = fY + (footerH - btnH) * 0.5f;
            if (isBusy) {
                drawButton(pad, btnY, 84.0f * d, btnH, "取消", HitKind::BtnCancel, 0, false, false);
            } else {
                drawButton(pad, btnY, 84.0f * d, btnH, "回滚快照", HitKind::BtnRollback, 0, false, false);
            }

            float brx = static_cast<float>(w) - pad;
            const float syncW = 94.0f * d;
            brx -= syncW;
            drawButton(brx, btnY, syncW, btnH, "双向同步", HitKind::BtnSync, 0, true, isBusy);
            brx -= 8.0f * d;
            const float pullW = 72.0f * d;
            brx -= pullW;
            drawButton(brx, btnY, pullW, btnH, "拉取", HitKind::BtnPull, 0, false, isBusy);
            brx -= 8.0f * d;
            const float pushW = 72.0f * d;
            brx -= pushW;
            drawButton(brx, btnY, pushW, btnH, "上传", HitKind::BtnPush, 0, false, isBusy);
            brx -= 8.0f * d;
            const float prevW = 84.0f * d;
            brx -= prevW;
            drawButton(brx, btnY, prevW, btnH, "预览差异", HitKind::BtnPreview, 0, false, isBusy);
        } else {
            // =================================================================
            // Tab 1: 连接与策略（双卡片表面 + 圆角暗色输入槽 + 分段胶囊，零白框）
            // =================================================================
            const float cardPad = 14.0f * d;
            const float cardX = pad;
            const float cardW = static_cast<float>(w) - pad * 2.0f;
            const float innerX = cardX + cardPad;
            const float innerW = cardW - cardPad * 2.0f;
            const float lblW = 72.0f * d;
            const float rowH = 28.0f * d;
            const float rowGap = 10.0f * d;

            auto drawWellFrame = [&](const EditWell& ew) {
                const bool focused = (ew.hwnd && ew.hwnd == g_ui.focusedEdit);
                const float x = static_cast<float>(ew.wellRc.left);
                const float y = static_cast<float>(ew.wellRc.top);
                const float ww = static_cast<float>(ew.wellRc.right - ew.wellRc.left);
                const float wh = static_cast<float>(ew.wellRc.bottom - ew.wellRc.top);
                const auto bg = ew.enabled ? pal.wellBg : rmf::theme::MixRgb(pal.wellBg, pal.panelBg, 0.45f);
                Gdiplus::SolidBrush wb(PalCol(bg));
                FillRoundRect(g, x, y, ww, wh, 4.0f * d, wb);
                DrawRoundRect(g, x, y, ww, wh, 4.0f * d, focused ? focusPen : borderPen);
            };

            // Card 1: S3 存储
            const float card1Y = headerH + 14.0f * d;
            const float card1H = 28.0f * d + rowH * 3.0f + rowGap * 2.0f + 44.0f * d + 14.0f * d;
            FillRoundRect(g, cardX, card1Y, cardW, card1H, 6.0f * d, cardBr);
            DrawRoundRect(g, cardX, card1Y, cardW, card1H, 6.0f * d, subPen);
            DrawTextUtf8(g, "S3 存储", titleFont,
                         Gdiplus::RectF(innerX, card1Y + 6.0f * d, 120.0f * d, 20.0f * d), txtPri);

            float y = card1Y + 28.0f * d;
            // Row 1
            DrawTextUtf8(g, "Endpoint", bodyFont, Gdiplus::RectF(innerX, y, lblW, rowH), txtSec);
            drawWellFrame(g_ui.edits[0]);
            DrawTextUtf8(g, "Region", bodyFont,
                         Gdiplus::RectF(static_cast<float>(g_ui.edits[1].wellRc.left) - 54.0f * d, y, 48.0f * d, rowH),
                         txtSec, Gdiplus::StringAlignmentFar, Gdiplus::StringAlignmentCenter);
            drawWellFrame(g_ui.edits[1]);
            y += rowH + rowGap;

            // Row 2
            DrawTextUtf8(g, "Bucket", bodyFont, Gdiplus::RectF(innerX, y, lblW, rowH), txtSec);
            drawWellFrame(g_ui.edits[2]);
            DrawTextUtf8(g, "Prefix", bodyFont,
                         Gdiplus::RectF(static_cast<float>(g_ui.edits[3].wellRc.left) - 48.0f * d, y, 42.0f * d, rowH),
                         txtSec, Gdiplus::StringAlignmentFar, Gdiplus::StringAlignmentCenter);
            drawWellFrame(g_ui.edits[3]);
            drawTogglePill(innerX + innerW - 94.0f * d, y, 94.0f * d, rowH,
                           "Path-Style", g_ui.profile.s3.pathStyle, HitKind::BtnPathStyle, 0);
            y += rowH + rowGap;

            // Row 3
            DrawTextUtf8(g, "Access Key", bodyFont, Gdiplus::RectF(innerX, y, lblW, rowH), txtSec);
            drawWellFrame(g_ui.edits[4]);
            DrawTextUtf8(g, "Secret Key", bodyFont,
                         Gdiplus::RectF(static_cast<float>(g_ui.edits[5].wellRc.left) - 72.0f * d, y, 66.0f * d, rowH),
                         txtSec, Gdiplus::StringAlignmentFar, Gdiplus::StringAlignmentCenter);
            drawWellFrame(g_ui.edits[5]);
            drawButton(innerX + innerW - 36.0f * d, y, 36.0f * d, rowH,
                       g_ui.showSecret ? "隐" : "显", HitKind::BtnToggleSecret, 0, false, false);
            y += rowH + 12.0f * d;

            // Card 1 Actions
            const float btnH = 28.0f * d;
            drawButton(innerX + innerW - 86.0f * d, y, 86.0f * d, btnH, "保存配置", HitKind::BtnSaveProfile, 0, true, isBusy);
            if (isBusy) {
                drawButton(innerX + innerW - 180.0f * d, y, 86.0f * d, btnH, "取消", HitKind::BtnCancel, 0, false, false);
            } else {
                drawButton(innerX + innerW - 180.0f * d, y, 86.0f * d, btnH, "测试连接", HitKind::BtnTestConn, 0, false, false);
            }

            // Card 2: 同步与保留策略
            const float card2Y = card1Y + card1H + 12.0f * d;
            const float statusH = 26.0f * d;
            const float card2H = (std::max)(180.0f * d, static_cast<float>(h) - statusH - 10.0f * d - card2Y);
            FillRoundRect(g, cardX, card2Y, cardW, card2H, 6.0f * d, cardBr);
            DrawRoundRect(g, cardX, card2Y, cardW, card2H, 6.0f * d, subPen);
            DrawTextUtf8(g, "同步与保留策略", titleFont,
                         Gdiplus::RectF(innerX, card2Y + 6.0f * d, 160.0f * d, 20.0f * d), txtPri);

            float y2 = card2Y + 28.0f * d;
            // Row 1: 每平台保留份数 + 更新合并配置
            DrawTextUtf8(g, "每平台保留", bodyFont, Gdiplus::RectF(innerX, y2, lblW, rowH), txtSec);
            drawSegmented(innerX + lblW, y2, 164.0f * d, rowH, {"1 份", "2 份"},
                          std::clamp(g_ui.profile.retentionPerPlatform, 1, 2) - 1, HitKind::SegRetention);
            drawTogglePill(innerX + lblW + 178.0f * d, y2, 152.0f * d, rowH,
                           "上传时更新合并配置", g_ui.profile.updateMergedOnPush, HitKind::BtnUpdateMerged, 0);
            y2 += rowH + rowGap;

            // Row 2: 快捷键映射
            DrawTextUtf8(g, "快捷键映射", bodyFont, Gdiplus::RectF(innerX, y2, lblW, rowH), txtSec);
            drawSegmented(innerX + lblW, y2, 276.0f * d, rowH, {"逻辑主键", "物理键位", "保持原样"},
                          static_cast<int>(g_ui.profile.shortcutPolicy), HitKind::SegShortcut);
            y2 += rowH + rowGap;

            // Row 3: 冲突策略
            DrawTextUtf8(g, "冲突策略", bodyFont, Gdiplus::RectF(innerX, y2, lblW, rowH), txtSec);
            drawSegmented(innerX + lblW, y2, 276.0f * d, rowH, {"较新优先", "远端优先", "本地优先"},
                          static_cast<int>(g_ui.profile.conflictPolicy), HitKind::SegConflict);
            y2 += rowH + rowGap;

            // Row 4: 路径映射
            DrawTextUtf8(g, "路径映射", bodyFont, Gdiplus::RectF(innerX, y2, lblW, 22.0f * d), txtSec);
            drawTogglePill(innerX + lblW, y2 - 1.0f * d, 134.0f * d, 24.0f * d,
                           "跨平台路径映射", g_ui.profile.adaptPaths, HitKind::BtnAdaptPaths, 0);
            drawWellFrame(g_ui.edits[6]);
        }

        // ---- 底部纤细状态栏 ----
        const float statusH = 26.0f * d;
        const float sY = static_cast<float>(h) - statusH;
        g.FillRectangle(&barBr, 0.0f, sY, static_cast<float>(w), statusH);
        g.DrawLine(&subPen, 0.0f, sY, static_cast<float>(w), sY);
        const auto sDotCol = g_ui.statusIsError ? errCol : (g_ui.statusIsOk ? okCol : pal.accent);
        Gdiplus::SolidBrush sDot(PalCol(sDotCol));
        g.FillEllipse(&sDot, pad, sY + (statusH - 6.0f * d) * 0.5f, 6.0f * d, 6.0f * d);
        Gdiplus::SolidBrush sTxt(PalCol(g_ui.statusIsError ? errCol : pal.textSecondary));
        DrawTextUtf8(g, g_ui.statusText, smallFont,
                     Gdiplus::RectF(pad + 12.0f * d, sY, static_cast<float>(w) - pad * 2.0f - 12.0f * d, statusH), sTxt);
    }

    BitBlt(hdc, 0, 0, w, h, memDc, 0, 0, SRCCOPY);
    SelectObject(memDc, oldBmp);
    DeleteObject(memBmp);
    DeleteDC(memDc);
    EndPaint(hwnd, &ps);
}

LRESULT CALLBACK EditFocusSubclassProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp, UINT_PTR /*uid*/, DWORD_PTR /*ref*/) {
    if (msg == WM_SETFOCUS) {
        g_ui.focusedEdit = hwnd;
        RepaintDialog();
    } else if (msg == WM_KILLFOCUS) {
        if (g_ui.focusedEdit == hwnd) g_ui.focusedEdit = nullptr;
        RepaintDialog();
    } else if (msg == WM_KEYDOWN && wp == 'A' && (GetKeyState(VK_CONTROL) & 0x8000) != 0) {
        SendMessageW(hwnd, EM_SETSEL, 0, -1);
        return 0;
    }
    return DefSubclassProc(hwnd, msg, wp, lp);
}

void CreateChildEdits(HWND hwnd, bool autoRefreshSlots) {
    g_ui.dpi = NativeUi::GetDpiScale(hwnd);
    if (g_ui.dpi < 0.75 || g_ui.dpi > 4.0) g_ui.dpi = 1.0;

    ReleaseGdi();
    const int px = (std::max)(11, static_cast<int>(std::lround(12.5 * g_ui.dpi)));
    g_ui.editFont = CreateFontW(-px, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                                DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                                CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Microsoft YaHei UI");

    struct Def { int id; DWORD style; bool multiline; };
    const Def defs[7] = {
        {kEdEndpoint, ES_AUTOHSCROLL | WS_TABSTOP, false},
        {kEdRegion, ES_AUTOHSCROLL | WS_TABSTOP, false},
        {kEdBucket, ES_AUTOHSCROLL | WS_TABSTOP, false},
        {kEdPrefix, ES_AUTOHSCROLL | WS_TABSTOP, false},
        {kEdAccessKey, ES_AUTOHSCROLL | WS_TABSTOP, false},
        {kEdSecretKey, ES_AUTOHSCROLL | ES_PASSWORD | WS_TABSTOP, false},
        {kEdPathRules, ES_MULTILINE | ES_AUTOVSCROLL | ES_WANTRETURN | WS_VSCROLL | WS_TABSTOP, true},
    };

    for (int i = 0; i < 7; ++i) {
        HWND e = CreateWindowExW(
            0, L"EDIT", L"", WS_CHILD | defs[i].style,
            0, 0, 100, 20, hwnd,
            reinterpret_cast<HMENU>(static_cast<INT_PTR>(defs[i].id)),
            ReaperBridge::SelfInstance(), nullptr);
        if (e) {
            SendMessageW(e, WM_SETFONT, reinterpret_cast<WPARAM>(g_ui.editFont), TRUE);
            NativeUi::ApplyDarkTheme(e, L"DarkMode_Explorer");
            SetWindowSubclass(e, EditFocusSubclassProc, kEditFocusSubclassId, 0);
        }
        g_ui.edits[i] = EditWell{defs[i].id, e, {}, defs[i].multiline, true};
    }

    g_ui.profile = LoadLocalSyncProfile();
    g_ui.profileLoaded = true;
    g_ui.showSecret = false;
    g_ui.tab = IsProfileConfigured(g_ui.profile) ? ActiveTab::Sync : ActiveTab::Config;
    PushProfileToEdits();
    RelayoutConfigEdits();

    if (IsProfileConfigured(g_ui.profile)) {
        if (autoRefreshSlots) {
            RunRefreshSlotsAsync(g_ui.profile, true);
        }
    } else {
        SetStatus("配置 S3 后即可开始跨平台同步");
    }
}

void HandleHitClick(const HitZone& hz) {
    switch (hz.kind) {
        case HitKind::TabSync:
            if (g_ui.tab != ActiveTab::Sync) {
                PullEditsIntoProfile();
                g_ui.tab = ActiveTab::Sync;
                RelayoutConfigEdits();
                RepaintDialog();
            }
            return;
        case HitKind::TabConfig:
            if (g_ui.tab != ActiveTab::Config) {
                g_ui.tab = ActiveTab::Config;
                PushProfileToEdits();
                RelayoutConfigEdits();
                RepaintDialog();
            }
            return;
        case HitKind::BtnRefreshSlots:
            RunRefreshSlotsAsync(g_ui.profile, false);
            return;
        case HitKind::SlotCard: {
            if (hz.arg >= 0 && hz.arg < static_cast<int>(g_ui.remoteSlots.size())) {
                g_ui.selectedSlotKey = g_ui.remoteSlots[static_cast<size_t>(hz.arg)].packageKey;
                SetStatus("已选定：" + SlotTitleUtf8(g_ui.remoteSlots[static_cast<size_t>(hz.arg)]));
            }
            return;
        }
        case HitKind::ScopePill: {
            bool* flags[6] = {
                &g_ui.profile.scope.core,
                &g_ui.profile.scope.keymaps,
                &g_ui.profile.scope.extensions,
                &g_ui.profile.scope.scripts,
                &g_ui.profile.scope.templates,
                &g_ui.profile.scope.themes,
            };
            if (hz.arg >= 0 && hz.arg < 6) {
                *flags[hz.arg] = !*flags[hz.arg];
                SaveLocalSyncProfile(g_ui.profile);
                RepaintDialog();
            }
            return;
        }
        case HitKind::BtnPreview:
        case HitKind::BtnPush:
        case HitKind::BtnPull:
        case HitKind::BtnSync: {
            if (g_ui.tab == ActiveTab::Config) PullEditsIntoProfile();
            SaveLocalSyncProfile(g_ui.profile);
            const SyncMode m = (hz.kind == HitKind::BtnPreview) ? SyncMode::Preview
                               : (hz.kind == HitKind::BtnPush) ? SyncMode::PushOnly
                               : (hz.kind == HitKind::BtnPull) ? SyncMode::PullOnly
                                                               : SyncMode::Bidirectional;
            RunSyncAsync(g_ui.profile, m);
            return;
        }
        case HitKind::BtnCancel:
            CancelActiveJob();
            SetStatus("正在取消...");
            return;
        case HitKind::BtnRollback: {
            std::string msgOut;
            const bool ok = RollbackLatestBackup(ReaperBridge::ResourceDir(), msgOut);
            if (ok) {
                StateStore::Reload();
                StateStore::NotifyListeners();
            }
            SetStatus(msgOut, !ok, ok);
            return;
        }
        case HitKind::BtnPathStyle:
            g_ui.profile.s3.pathStyle = !g_ui.profile.s3.pathStyle;
            RepaintDialog();
            return;
        case HitKind::BtnToggleSecret:
            g_ui.showSecret = !g_ui.showSecret;
            if (g_ui.edits[5].hwnd && IsWindow(g_ui.edits[5].hwnd)) {
                SendMessageW(g_ui.edits[5].hwnd, EM_SETPASSWORDCHAR,
                             static_cast<WPARAM>(g_ui.showSecret ? 0 : 0x25CF), 0);
                InvalidateRect(g_ui.edits[5].hwnd, nullptr, TRUE);
            }
            RepaintDialog();
            return;
        case HitKind::BtnSaveProfile:
            PullEditsIntoProfile();
            if (SaveLocalSyncProfile(g_ui.profile)) {
                SetStatus("配置已保存", false, true);
            } else {
                SetStatus("保存配置失败", true, false);
            }
            return;
        case HitKind::BtnTestConn:
            PullEditsIntoProfile();
            SaveLocalSyncProfile(g_ui.profile);
            RunTestConnectionAsync(g_ui.profile);
            return;
        case HitKind::SegRetention:
            g_ui.profile.retentionPerPlatform = std::clamp(hz.arg + 1, 1, 2);
            SaveLocalSyncProfile(g_ui.profile);
            RepaintDialog();
            return;
        case HitKind::BtnUpdateMerged:
            g_ui.profile.updateMergedOnPush = !g_ui.profile.updateMergedOnPush;
            SaveLocalSyncProfile(g_ui.profile);
            RepaintDialog();
            return;
        case HitKind::SegShortcut:
            g_ui.profile.shortcutPolicy = static_cast<ShortcutPolicy>(std::clamp(hz.arg, 0, 2));
            SaveLocalSyncProfile(g_ui.profile);
            RepaintDialog();
            return;
        case HitKind::SegConflict:
            g_ui.profile.conflictPolicy = static_cast<ConflictPolicy>(std::clamp(hz.arg, 0, 2));
            SaveLocalSyncProfile(g_ui.profile);
            RepaintDialog();
            return;
        case HitKind::BtnAdaptPaths:
            g_ui.profile.adaptPaths = !g_ui.profile.adaptPaths;
            SaveLocalSyncProfile(g_ui.profile);
            RelayoutConfigEdits();
            RepaintDialog();
            return;
        default:
            return;
    }
}

LRESULT CALLBACK S3DialogWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
        case WM_ERASEBKGND:
            return 1;
        case WM_PAINT:
            PaintDialog(hwnd);
            return 0;
        case WM_SIZE:
            RelayoutConfigEdits();
            RepaintDialog();
            return 0;
        case WM_GETMINMAXINFO: {
            auto* mmi = reinterpret_cast<MINMAXINFO*>(lParam);
            if (mmi) {
                const double dpi = (g_ui.dpi >= 0.75) ? g_ui.dpi : 1.0;
                mmi->ptMinTrackSize.x = static_cast<LONG>(std::lround(600.0 * dpi));
                mmi->ptMinTrackSize.y = static_cast<LONG>(std::lround(460.0 * dpi));
            }
            return 0;
        }
        case WM_CTLCOLOREDIT:
        case WM_CTLCOLORSTATIC: {
            HDC hdc = reinterpret_cast<HDC>(wParam);
            HWND ctrl = reinterpret_cast<HWND>(lParam);
            const auto& pal = rmf::theme::CurrentPalette();
            EnsureThemeBrushes(pal);
            const bool dis = (ctrl && !IsWindowEnabled(ctrl));
            SetTextColor(hdc, (dis ? pal.textMuted : pal.textPrimary).ToColorRef());
            SetBkColor(hdc, dis ? g_ui.cachedDisCol : g_ui.cachedWellCol);
            return reinterpret_cast<LRESULT>(dis ? g_ui.wellDisBrush : g_ui.wellBrush);
        }
        case WM_MOUSEMOVE: {
            POINT pt{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
            int found = -1;
            for (int i = 0; i < static_cast<int>(g_ui.hits.size()); ++i) {
                if (PtInRect(&g_ui.hits[static_cast<size_t>(i)].rc, pt)) {
                    found = i;
                    break;
                }
            }
            if (found != g_ui.hoverIdx) {
                g_ui.hoverIdx = found;
                TRACKMOUSEEVENT tme{sizeof(tme), TME_LEAVE, hwnd, 0};
                TrackMouseEvent(&tme);
                RepaintDialog();
            }
            return 0;
        }
        case WM_MOUSELEAVE:
            if (g_ui.hoverIdx != -1) {
                g_ui.hoverIdx = -1;
                RepaintDialog();
            }
            return 0;
        case WM_SETCURSOR:
            if (LOWORD(lParam) == HTCLIENT && g_ui.hoverIdx >= 0) {
                SetCursor(LoadCursorW(nullptr, IDC_HAND));
                return TRUE;
            }
            break;
        case WM_LBUTTONDOWN: {
            POINT pt{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
            for (const auto& hz : g_ui.hits) {
                if (PtInRect(&hz.rc, pt)) {
                    SetFocus(hwnd);
                    HandleHitClick(hz);
                    return 0;
                }
            }
            SetFocus(hwnd);
            return 0;
        }
        case WM_MOUSEWHEEL: {
            if (g_ui.tab == ActiveTab::Sync && !g_ui.entries.empty()) {
                const int delta = GET_WHEEL_DELTA_WPARAM(wParam);
                const int step = (delta > 0) ? -3 : 3;
                const int next = (std::max)(0, g_ui.scrollRow + step);
                if (next != g_ui.scrollRow) {
                    g_ui.scrollRow = next;
                    RepaintDialog();
                }
                return 0;
            }
            break;
        }
        case WM_CLOSE:
            if (g_ui.tab == ActiveTab::Config) PullEditsIntoProfile();
            DestroyWindow(hwnd);
            return 0;
        case WM_DESTROY:
            for (auto& ew : g_ui.edits) {
                if (ew.hwnd && IsWindow(ew.hwnd)) {
                    RemoveWindowSubclass(ew.hwnd, EditFocusSubclassProc, kEditFocusSubclassId);
                }
                ew.hwnd = nullptr;
            }
            g_ui.focusedEdit = nullptr;
            g_ui.hoverIdx = -1;
            ReleaseGdi();
            if (g_ui.hwnd == hwnd) g_ui.hwnd = nullptr;
            return 0;
        default:
            break;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

void OpenS3SyncDialog(bool autoRefreshSlots = true) {
    if (g_ui.hwnd && IsWindow(g_ui.hwnd)) {
        ShowWindow(g_ui.hwnd, SW_SHOWNORMAL);
        SetForegroundWindow(g_ui.hwnd);
        return;
    }
    EnsureGdiplus();
    static bool registered = false;
    if (!registered) {
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = S3DialogWndProc;
        wc.hInstance = ReaperBridge::SelfInstance();
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.hIcon = NativeUi::ResolveAppIcon(false);
        wc.hIconSm = NativeUi::ResolveAppIcon(true);
        wc.lpszClassName = kS3WndClass;
        if (RegisterClassExW(&wc) || GetLastError() == ERROR_CLASS_ALREADY_EXISTS) {
            registered = true;
        }
    }

    const double dpi = NativeUi::GetDpiScale(ReaperBridge::MainHwnd());
    const int cw = static_cast<int>(std::lround(700.0 * dpi));
    const int ch = static_cast<int>(std::lround(520.0 * dpi));
    const DWORD style = WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN;
    RECT rc{0, 0, cw, ch};
    AdjustWindowRectEx(&rc, style, FALSE, 0);
    const int winW = rc.right - rc.left;
    const int winH = rc.bottom - rc.top;
    int px = CW_USEDEFAULT, py = CW_USEDEFAULT;
    if (HWND mainHwnd = ReaperBridge::MainHwnd(); mainHwnd && IsWindow(mainHwnd)) {
        RECT prc{};
        if (GetWindowRect(mainHwnd, &prc)) {
            px = prc.left + ((prc.right - prc.left) - winW) / 2;
            py = prc.top + ((prc.bottom - prc.top) - winH) / 2;
        }
    }

    HWND hwnd = CreateWindowExW(
        0, kS3WndClass, L"S3 跨平台配置同步",
        style, px, py, winW, winH,
        ReaperBridge::MainHwnd(), nullptr, ReaperBridge::SelfInstance(), nullptr);
    if (!hwnd) return;
    g_ui.hwnd = hwnd;
    SendMessageW(hwnd, WM_SETICON, ICON_SMALL, reinterpret_cast<LPARAM>(NativeUi::ResolveAppIcon(true)));
    SendMessageW(hwnd, WM_SETICON, ICON_BIG, reinterpret_cast<LPARAM>(NativeUi::ResolveAppIcon(false)));
    NativeUi::ApplyDarkTitleBar(hwnd);
    CreateChildEdits(hwnd, autoRefreshSlots);
    ShowWindow(hwnd, SW_SHOWNORMAL);
    UpdateWindow(hwnd);
}

void TriggerHeadlessSync(SyncMode mode) {
    OpenS3SyncDialog(false);
    if (!IsProfileConfigured(g_ui.profile)) {
        g_ui.tab = ActiveTab::Config;
        RelayoutConfigEdits();
        SetStatus("请先填写 S3 连接信息", true, false);
        return;
    }
    g_ui.tab = ActiveTab::Sync;
    RelayoutConfigEdits();
    RunSyncAsync(g_ui.profile, mode);
}

class S3SyncMod final : public IMod {
public:
    const char* Id() const noexcept override { return "s3-sync"; }
    const char* DisplayName() const noexcept override { return "S3 跨平台配置同步"; }
    ModDomain Domain() const noexcept override { return ModDomain::Workflow; }
    int Priority() const noexcept override { return 38; }

    ModActivationResult Activate(const ModContext& /*ctx*/) override {
        ModActivationResult res{};
        int actions = 0;
        g_ui.shuttingDown.store(false, std::memory_order_release);

        if (CommandRegistry::Register(
                Domain(),
                "RMF_S3_SYNC_OPEN",
                "RMF：打开 S3 跨平台配置同步",
                []() { OpenS3SyncDialog(); },
                "☁️  S3 跨平台同步...",
                "☁️  S3 云同步") > 0) {
            ++actions;
        }
        if (CommandRegistry::Register(
                Domain(),
                "RMF_S3_SYNC_PUSH",
                "RMF：上传 REAPER 配置到 S3",
                []() { TriggerHeadlessSync(SyncMode::PushOnly); },
                "⬆️  上传配置到 S3",
                "☁️  S3 云同步") > 0) {
            ++actions;
        }
        if (CommandRegistry::Register(
                Domain(),
                "RMF_S3_SYNC_PULL",
                "RMF：从 S3 拉取 REAPER 配置",
                []() { TriggerHeadlessSync(SyncMode::PullOnly); },
                "⬇️  从 S3 拉取配置",
                "☁️  S3 云同步") > 0) {
            ++actions;
        }
        if (CommandRegistry::Register(
                Domain(),
                "RMF_S3_SYNC_AUTO",
                "RMF：S3 双向智能同步",
                []() { TriggerHeadlessSync(SyncMode::Bidirectional); },
                "🔄  双向智能同步",
                "☁️  S3 云同步") > 0) {
            ++actions;
        }

        SettingsUi::RegisterSection(SettingsSection{
            Id(),
            "S3 跨平台配置同步",
            "",
            []() { OpenS3SyncDialog(); },
            "打开同步",
        });

        res.status = ModHealthStatus::Active;
        res.installedHooks = 0;
        res.registeredActions = actions;
        res.detail = "WinHTTP SigV4 S3 cross-platform config sync ready";
        return res;
    }

    void OnStateChanged(const StateSnapshot& state) override {
        g_modEnabled.store(IsEnabledInState(state), std::memory_order_release);
    }

    void Shutdown(bool isProcessTerminating) override {
        g_ui.shuttingDown.store(true, std::memory_order_release);
        CancelActiveJob();
        if (!isProcessTerminating && g_ui.hwnd && IsWindow(g_ui.hwnd)) {
            DestroyWindow(g_ui.hwnd);
        }
        g_ui.hwnd = nullptr;
        if (!isProcessTerminating) {
            for (int i = 0; i < 120 && g_ui.liveWorkers.load(std::memory_order_acquire) > 0; ++i) {
                Sleep(10);
            }
        }
        ReleaseGdi();
        if (!isProcessTerminating && g_ui.gdiplusToken != 0) {
            Gdiplus::GdiplusShutdown(g_ui.gdiplusToken);
            g_ui.gdiplusToken = 0;
        }
    }
};

} // namespace
} // namespace rmf::mods

RMF_REGISTER_MOD(rmf::mods::S3SyncMod)
