#pragma once

#include "rmf/mod_api.h"
#include "score_model.h"

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace rmf::score {

enum class ScoreRenderEngine : uint8_t {
    MuseScorePdf = 0,    // MuseScore 4 出版级 PDF 矢量渲染（默认，后台导出期间/无 MuseScore 时自动回退实时引擎）
    BuiltinLive = 1,     // 内置 Direct2D 实时渲染（编辑 MIDI/和弦时即时可见）
};

enum class VerticalScoreLayout : uint8_t {
    PagedDorico = 0,     // Dorico / forScore 分页垂直总谱（带纸页边界与页码）
    ContinuousFlow = 1,  // 垂直连续长页总谱（无分页断点）
};

enum class VerticalScoreTheme : uint8_t {
    LightPaper = 0,      // 纸白高对比出版级配色
    DarkStudio = 1,      // 暗色护眼配色
};

struct VerticalScorePrefs {
    bool enabled = true;
    ScoreRenderEngine renderEngine = ScoreRenderEngine::MuseScorePdf;
    VerticalScoreLayout layout = VerticalScoreLayout::PagedDorico;
    VerticalScoreTheme theme = VerticalScoreTheme::LightPaper;
    bool followEditorTrackList = true;
    bool followPlayback = true;
    bool showChords = true;
    bool showLyrics = true;
    bool showDynamics = true;
    bool showPedals = true;
    double zoom = 1.0;
};

// 将 REAPER 原生 MIDI 编辑器乐谱模式 (Mode: Notation) 就地 Hook 为出版级/实时双模垂直多轨总谱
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

    // 出版级 MuseScore 4 渲染联动：原谱导入绑定、已有工程关联原谱、从 REAPER MIDI 反导出 MusicXML 重排
    static void NotifyScoreImported(const std::wstring& sourcePath);
    static void LinkSourceScoreFile(const std::wstring& sourcePath);
    static void PickAndLinkSourceScoreFile();
    static void RerenderFromReaperMidi(bool forceRerender = true);
    static void RefreshPublicationScore(bool forceRerender = true);

    // 标记接下来短时间内为显式乐谱打开（避免被默认钢琴卷帘保护逻辑回切）
    static void AllowNextNotationOpen(uint64_t durationMs = 1500) noexcept;
};

} // namespace rmf::score
