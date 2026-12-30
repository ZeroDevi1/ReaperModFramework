#pragma once

#include "score_model.h"

#include <cstdint>
#include <functional>
#include <string>
#include <utility>
#include <vector>

namespace rmf::score {

struct PdfMeasurePos {
    int measureIndex = 0;
    int page = 0;
    double rawX = 0.0;
    double rawY = 0.0;
    double rawSx = 0.0;
    double rawSy = 0.0;
    double xDip = 0.0;
    double yDip = 0.0;
    double wDip = 0.0;
    double hDip = 0.0;
    int startMs = 0;
    int endMs = 0;
};

struct PdfSegmentPos {
    int measureIndex = 0;
    int page = 0;
    double rawX = 0.0;
    double rawY = 0.0;
    double rawSx = 0.0;
    double rawSy = 0.0;
    double xDip = 0.0;
    double wDip = 0.0;
    double relU = 0.0;
    int positionMs = 0;
};

struct PdfSystemRow {
    int page = 0;
    double topDip = 0.0;
    double bottomDip = 0.0;
    int firstMeasure = 0;
    int lastMeasure = 0;
};

struct MuseScorePositionMap {
    std::vector<PdfMeasurePos> measures;
    std::vector<std::vector<PdfSegmentPos>> segmentsByMeasure;
    std::vector<PdfSystemRow> systems;
    double maxRawX = 0.0;
    double maxRawY = 0.0;
    double unitsPerDip = 150.0;

    bool Empty() const noexcept { return measures.empty(); }

    double ResolveUnitsPerDip(double firstPageWidthDip, double firstPageHeightDip) const noexcept;
    void NormalizeToPageDips(const std::vector<std::pair<float, float>>& pageSizesDip);
};

struct MuseScoreRenderResult {
    uint64_t requestId = 0;
    bool ok = false;
    bool fromCache = false;
    bool pdfOnlyPreview = false; // 两阶段秒开：已先就绪 PDF 画面，后台仍在补齐 mpos/spos 精准坐标
    std::wstring pdfPath;
    std::wstring sourcePath;
    std::string cacheKey;
    std::string sourceMode; // "file" | "reaper_midi"
    std::string error;
    MuseScorePositionMap posMap;
};

// 线程安全的纯数据快照，用于从 REAPER MIDI 反导出 MusicXML 4.0
struct MusicXmlExportNote {
    int onsetTick = 0;
    int durTick = 480;
    int midi = 60;
    int staff = 0; // 0 = 主谱/右手, 1 = 钢琴左手
    int measureIndex = 0;
    int velocity = 84;
    std::string lyric;
    std::string finger;
    bool isGrace = false;
};

struct MusicXmlExportTrack {
    std::string name;
    std::string clef = "G"; // "G", "G8vb", "G8va", "F", "F8vb", "C3", "C4", "PERC"
    bool isGrandStaff = false;
    std::vector<MusicXmlExportNote> notes;
    std::vector<std::pair<int, std::string>> dynamics;
    std::vector<std::pair<int, std::string>> articulations;
    std::vector<std::pair<int, int>> pedals; // (startTick, endTick)
};

struct MusicXmlExportMeasure {
    int index = 0;
    int startTick = 0;
    int endTick = 3840;
    int num = 4;
    int den = 4;
    double bpm = 120.0;
};

struct MusicXmlExportDoc {
    std::string title;
    int keyFifths = 0;
    double initialBpm = 120.0;
    int tpq = 960;
    std::vector<MusicXmlExportMeasure> measures;
    std::vector<MusicXmlExportTrack> tracks;
    std::vector<ScoreChordSymbol> chords;
    std::vector<ScoreMarker> markers;

    bool Empty() const noexcept { return measures.empty() || tracks.empty(); }
};

class MuseScoreBackend {
public:
    static std::wstring FindMuseScoreExe();
    static bool IsAvailable();
    static std::wstring CacheRootDir();

    static std::string ComputeFileCacheKey(const std::wstring& sourcePath);
    static std::string ComputeXmlCacheKey(const std::string& xmlUtf8, const std::string& tag);

    // 同目录伴生文件发现：.mscz/.musicxml 旁的最新 .pdf 可秒开；直接选 .pdf 时反查同目录原谱用于补齐坐标
    static std::wstring FindMatchingCompanionPdf(const std::wstring& sourcePath);
    static std::wstring FindMatchingCompanionScore(const std::wstring& pdfPath);

    static bool ParsePositionsXml(const std::string& mposXml,
                                  const std::string& sposXml,
                                  MuseScorePositionMap& outMap);

    static bool TryLoadCachedFile(const std::wstring& sourcePath, MuseScoreRenderResult& out);
    static bool TryLoadCachedByKey(const std::string& cacheKey,
                                   const std::wstring& sourcePath,
                                   const std::string& sourceMode,
                                   MuseScoreRenderResult& out);

    // 将 REAPER 实时快照反导出为高质量 MusicXML 4.0（支持多声部、和弦拼写、踏板线、指法、歌词、力度）
    static std::string BuildMusicXmlFromSnapshot(const MusicXmlExportDoc& doc);

    // 导入确认弹窗阶段的静默后台预热（用户看预览时提前启动 MuseScore 缓存，点击导入即秒开）
    static void PrewarmFile(const std::wstring& sourcePath);

    // 异步调用本机 MuseScore 4 批处理导出 PDF + mpos + spos，结果通过 ReaperBridge::PostUiTask 回调到 UI 线程
    static uint64_t RequestRenderFile(const std::wstring& sourcePath,
                                      bool forceRerender,
                                      std::function<void(MuseScoreRenderResult)> onDone);

    static uint64_t RequestRenderSnapshot(MusicXmlExportDoc doc,
                                          bool forceRerender,
                                          std::function<void(MuseScoreRenderResult)> onDone);

    static bool IsRendering() noexcept;
    static void CancelPending();
    static void Shutdown();
};

} // namespace rmf::score
