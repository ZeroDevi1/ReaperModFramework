#pragma once

#include "rmf/mod_api.h"
#include "score_model.h"

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace rmf::score {

enum class VerticalScoreLayout : uint8_t {
    PagedDorico = 0,     // A4 分页垂直总谱（MuseScore 4 出版纸页与页码）
    ContinuousFlow = 1,  // 垂直连续长页总谱（无分页断点）
};

enum class VerticalScoreTheme : uint8_t {
    LightPaper = 0,      // MuseScore 4 纸白高对比出版级配色
    DarkStudio = 1,      // 暗色护眼配色
};

struct VerticalScorePrefs {
    bool enabled = true;
    VerticalScoreLayout layout = VerticalScoreLayout::PagedDorico;
    VerticalScoreTheme theme = VerticalScoreTheme::LightPaper;
    bool followEditorTrackList = true;
    bool followPlayback = true;
    bool showChords = true;
    bool showLyrics = true;
    bool showDynamics = true;
    bool showPedals = true;
    bool showFingerings = true;
    double zoom = 1.0;
};

// 将 REAPER 原生 MIDI 编辑器乐谱模式 (Mode: Notation) 就地 Hook 为 MuseScore 4 出版级风格实时垂直多轨总谱
class NativeNotationVerticalHook {
public:
    static void Initialize();
    static void Shutdown(bool isProcessTerminating);

    static bool IsEnabled() noexcept;
    static void SetEnabled(bool enabled);

    static VerticalScorePrefs GetPrefs();
    static void SetPrefs(const VerticalScorePrefs& prefs);

    // 外部导入或和弦变更后主动触发刷新
    static void RequestRebuild();
    static void SyncNow();
    static void SetImportCallback(std::function<void()> cb);

    // 直读原谱（.mscz/.mscx/.musicxml/.mxl）渲染联动：零 PDF、零外部进程，实时同步 REAPER 播放轴
    static void NotifyScoreImported(const std::wstring& sourcePath);
    static void LinkSourceScoreFile(const std::wstring& sourcePath);
    static void PickAndLinkSourceScoreFile();
    static void ClearSourceScoreLink();

    // 标记接下来短时间内为显式乐谱打开（避免被默认钢琴卷帘保护逻辑回切）
    static void AllowNextNotationOpen(uint64_t durationMs = 1500) noexcept;
};

} // namespace rmf::score
