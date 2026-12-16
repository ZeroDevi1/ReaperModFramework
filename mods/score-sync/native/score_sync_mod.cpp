#include "rmf/mod_api.h"
#include "rmf/music_theory.h"
#include "score_model.h"
#include "score_parsers.h"
#include "score_renderer.h"

#include <algorithm>
#include <cmath>
#include <commctrl.h>
#include <commdlg.h>
#include <cstdio>
#include <cstdlib>
#include <dwmapi.h>
#include <filesystem>
#include <map>
#include <memory>
#include <shellapi.h>
#include <sstream>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#pragma comment(lib, "comdlg32.lib")

namespace rmf::mods {
namespace {

using namespace rmf::score;

// ============================================================================
// 基础 Win32 主题 / DPI / 字符串辅助
// ============================================================================
using SetWindowThemeFn = HRESULT(WINAPI*)(HWND, LPCWSTR, LPCWSTR);
void ApplyDarkTheme(HWND h, const wchar_t* themeName = L"DarkMode_Explorer") noexcept {
    if (!h) return;
    static SetWindowThemeFn fn = []() -> SetWindowThemeFn {
        HMODULE m = LoadLibraryW(L"uxtheme.dll");
        return m ? reinterpret_cast<SetWindowThemeFn>(GetProcAddress(m, "SetWindowTheme")) : nullptr;
    }();
    if (fn) fn(h, themeName, nullptr);
}

void ApplyDarkTitleBar(HWND hwnd) noexcept {
    if (!hwnd) return;
    const BOOL dark = TRUE;
    DwmSetWindowAttribute(hwnd, 20, &dark, sizeof(dark));
    COLORREF cap = RGB(34, 34, 36);
    COLORREF txt = RGB(230, 232, 236);
    COLORREF border = RGB(66, 68, 74);
    DwmSetWindowAttribute(hwnd, 35, &cap, sizeof(cap));
    DwmSetWindowAttribute(hwnd, 36, &txt, sizeof(txt));
    DwmSetWindowAttribute(hwnd, 34, &border, sizeof(border));
}

double GetDpiScale(HWND hwnd) noexcept {
    using GetDpiForWindowFn = UINT(WINAPI*)(HWND);
    static GetDpiForWindowFn fn = []() -> GetDpiForWindowFn {
        HMODULE m = GetModuleHandleW(L"user32.dll");
        return m ? reinterpret_cast<GetDpiForWindowFn>(GetProcAddress(m, "GetDpiForWindow")) : nullptr;
    }();
    if (fn && hwnd) {
        const UINT dpi = fn(hwnd);
        if (dpi >= 96 && dpi <= 384) return static_cast<double>(dpi) / 96.0;
    }
    return 1.0;
}

HICON ResolveAppIcon(bool smallIcon) noexcept {
    HWND mainHwnd = ReaperBridge::MainHwnd();
    if (mainHwnd && IsWindow(mainHwnd)) {
        if (auto ic = reinterpret_cast<HICON>(SendMessageW(mainHwnd, WM_GETICON, smallIcon ? ICON_SMALL : ICON_BIG, 0))) return ic;
        if (auto ic = reinterpret_cast<HICON>(GetClassLongPtrW(mainHwnd, smallIcon ? GCLP_HICONSM : GCLP_HICON))) return ic;
    }
    return LoadIconW(nullptr, IDI_APPLICATION);
}

int MakeReaperColor(uint32_t rgb) noexcept {
    const int r = static_cast<int>((rgb >> 16) & 0xFF);
    const int g = static_cast<int>((rgb >> 8) & 0xFF);
    const int b = static_cast<int>(rgb & 0xFF);
    const int native = ColorToNative ? ColorToNative(r, g, b) : static_cast<int>(RGB(r, g, b));
    return native | 0x01000000;
}

std::string FormatMmSs(double sec) {
    if (sec < 0.0) sec = 0.0;
    const int mins = static_cast<int>(sec) / 60;
    const double rem = sec - mins * 60.0;
    char buf[32] = {};
    std::snprintf(buf, sizeof(buf), "%02d:%04.1f", mins, rem);
    return buf;
}

// ============================================================================
// 一键导入乐谱到 REAPER 工程（速度/拍号 + 标记 + RMF 和弦轨 + 歌词 + 多轨 MIDI + 踏板）
// ============================================================================
struct ScoreImportOptions {
    bool importTempoAndTimeSig = true;
    bool importMidiTracks = true;
    bool importSustainPedal = true;
    bool importChords = true;
    bool openChordWorkbench = true;
    bool importMarkers = true;
    bool importLyrics = true;
    bool syncScaleKey = true;
    bool clearExistingMarkersAndTempo = false;
};

struct ScoreImportReport {
    int tempoPts = 0;
    int midiTracks = 0;
    int notes = 0;
    int pedalEvents = 0;
    int chords = 0;
    int markers = 0;
    int lyricPhrases = 0;
};

MediaTrack* InsertNamedTrack(int idx, const std::string& name, int colorNative) {
    if (!InsertTrackAtIndex || !GetTrack) return nullptr;
    InsertTrackAtIndex(idx, true);
    MediaTrack* tr = GetTrack(nullptr, idx);
    if (!tr) return nullptr;
    if (GetSetMediaTrackInfo_String) {
        std::string nm = name;
        GetSetMediaTrackInfo_String(tr, "P_NAME", nm.data(), true);
    }
    if (SetMediaTrackInfo_Value && colorNative != 0) {
        SetMediaTrackInfo_Value(tr, "I_CUSTOMCOLOR", static_cast<double>(colorNative));
    }
    return tr;
}

MediaItem* CreateTextBlockItem(MediaTrack* tr, double posSec, double lenSec, const std::string& text, int colorNative) {
    if (!tr || !AddMediaItemToTrack) return nullptr;
    MediaItem* item = AddMediaItemToTrack(tr);
    if (!item) return nullptr;
    if (SetMediaItemInfo_Value) {
        SetMediaItemInfo_Value(item, "D_POSITION", (std::max)(0.0, posSec));
        SetMediaItemInfo_Value(item, "D_LENGTH", (std::max)(0.1, lenSec));
        if (colorNative != 0) SetMediaItemInfo_Value(item, "I_CUSTOMCOLOR", static_cast<double>(colorNative));
    }
    if (GetSetMediaItemInfo_String) {
        std::string notes = text;
        GetSetMediaItemInfo_String(item, "P_NOTES", notes.data(), true);
    }
    return item;
}

MediaTrack* FindOrCreateRmfChordTrack(bool clearExistingItems) {
    if (!CountTracks || !GetTrack) return nullptr;
    MediaTrack* existing = nullptr;
    const int n = CountTracks(nullptr);
    for (int i = 0; i < n; ++i) {
        MediaTrack* tr = GetTrack(nullptr, i);
        if (!tr || !GetSetMediaTrackInfo_String) continue;
        char ext[32] = {};
        if (GetSetMediaTrackInfo_String(tr, "P_EXT:RMF_CHORD_TRACK", ext, false) && ext[0] == '1') {
            existing = tr;
            break;
        }
        char nm[128] = {};
        if (GetSetMediaTrackInfo_String(tr, "P_NAME", nm, false) &&
            (std::string(nm) == "RMF Chord Track" || std::string(nm) == "和弦轨")) {
            existing = tr;
            break;
        }
    }
    if (existing) {
        if (clearExistingItems && CountTrackMediaItems && GetTrackMediaItem && DeleteTrackMediaItem) {
            for (int i = CountTrackMediaItems(existing) - 1; i >= 0; --i) {
                if (MediaItem* it = GetTrackMediaItem(existing, i)) DeleteTrackMediaItem(existing, it);
            }
        }
        return existing;
    }
    MediaTrack* tr = InsertNamedTrack(0, "RMF Chord Track", MakeReaperColor(0x3D6E8C));
    if (tr && GetSetMediaTrackInfo_String) {
        char one[4] = "1";
        GetSetMediaTrackInfo_String(tr, "P_EXT:RMF_CHORD_TRACK", one, true);
    }
    if (tr && SetMediaTrackInfo_Value) {
        SetMediaTrackInfo_Value(tr, "B_MUTE", 1.0);
        SetMediaTrackInfo_Value(tr, "I_HEIGHTOVERRIDE", 34.0);
    }
    return tr;
}

ScoreImportReport ExecuteImportScoreIntoReaper(const ScoreDocument& doc, const ScoreImportOptions& opt) {
    ScoreImportReport rep;
    if (doc.Empty()) return rep;

    ScopedUndoBlock undo("RMF：导入乐谱 (.mscz / MusicXML)");
    const int tpq = (std::max)(1, doc.ticksPerQuarter);

    // 1. 速度与拍号
    if (opt.importTempoAndTimeSig && SetTempoTimeSigMarker) {
        if (opt.clearExistingMarkersAndTempo && CountTempoTimeSigMarkers && DeleteTempoTimeSigMarker) {
            for (int i = CountTempoTimeSigMarkers(nullptr) - 1; i >= 0; --i) {
                DeleteTempoTimeSigMarker(nullptr, i);
            }
        }
        std::map<int, std::pair<double, std::pair<int, int>>> ttByTick;
        for (const auto& t : doc.tempoPoints) {
            ttByTick[t.tick].first = t.bpm;
        }
        for (const auto& ts : doc.timeSigPoints) {
            ttByTick[ts.tick].second = {ts.beats, ts.beatType};
        }
        double curBpm = doc.tempoPoints.empty() ? 100.0 : doc.tempoPoints.front().bpm;
        for (const auto& [tk, val] : ttByTick) {
            if (val.first > 1.0) curBpm = val.first;
            const double sec = doc.TickToSec(tk);
            const int num = (val.second.first > 0) ? val.second.first : -1;
            const int den = (val.second.second > 0) ? val.second.second : -1;
            if (SetTempoTimeSigMarker(nullptr, -1, sec, -1, -1.0, curBpm, num, den, false)) {
                ++rep.tempoPts;
            }
        }
        if (UpdateTimeline) UpdateTimeline();
    }

    auto tickToProjSec = [&](int tick) -> double {
        const double qn = static_cast<double>(tick) / static_cast<double>(tpq);
        if (TimeMap2_QNToTime) return TimeMap2_QNToTime(nullptr, qn);
        return doc.TickToSec(tick);
    };

    // 2. 工程标记
    if (opt.importMarkers && AddProjectMarker2) {
        if (opt.clearExistingMarkersAndTempo && CountProjectMarkers && DeleteProjectMarkerByIndex) {
            int nm = 0, nr = 0;
            CountProjectMarkers(nullptr, &nm, &nr);
            for (int i = nm + nr - 1; i >= 0; --i) {
                DeleteProjectMarkerByIndex(nullptr, i);
            }
        }
        static constexpr uint32_t kMarkerCols[6] = {0x4C8AC4, 0x4EA37E, 0xC88A3B, 0x9B6CC4, 0xC45D6A, 0x4CA6A8};
        for (size_t i = 0; i < doc.markers.size(); ++i) {
            const auto& mk = doc.markers[i];
            AddProjectMarker2(nullptr, false, tickToProjSec(mk.tick), 0.0, mk.name.c_str(), -1,
                              MakeReaperColor(kMarkerCols[i % 6]));
            ++rep.markers;
        }
    }

    // 3. RMF 原生和弦轨（联动和弦工作台 + 音阶助理）
    std::string firstChordLabel;
    if (opt.importChords && !doc.chordSymbols.empty()) {
        const int refRoot = KeyFifthsToRootPc(doc.keyFifths);
        MediaTrack* chordTr = FindOrCreateRmfChordTrack(opt.clearExistingMarkersAndTempo);
        if (chordTr) {
            for (size_t i = 0; i < doc.chordSymbols.size(); ++i) {
                const auto& c = doc.chordSymbols[i];
                const int endTick = (i + 1 < doc.chordSymbols.size()) ? doc.chordSymbols[i + 1].tick : doc.totalTicks;
                const double s1 = tickToProjSec(c.tick);
                const double s2 = tickToProjSec((std::max)(c.tick + tpq / 2, endTick));
                const theory::ChordSpec spec = theory::ChordSpecFromSymbol(c.symbol);
                std::string lbl = spec.FormatLabel(false);
                if (lbl.empty()) lbl = c.symbol;
                if (firstChordLabel.empty()) firstChordLabel = lbl;

                const auto colInfo = theory::AnalyzeChordColor(lbl, refRoot, false);
                const int itemCol = MakeReaperColor(theory::TierBadgeRgb(colInfo.colorTier));
                MediaItem* item = CreateTextBlockItem(chordTr, s1, (std::max)(0.15, s2 - s1), lbl, itemCol);
                if (item && GetSetMediaItemInfo_String) {
                    std::string ser = spec.Serialize();
                    GetSetMediaItemInfo_String(item, "P_EXT:RMF_CHORD_DATA", ser.data(), true);
                }
                ++rep.chords;
            }
        }
    }

    int nextTrackIdx = CountTracks ? CountTracks(nullptr) : 0;

    // 4. 独立歌词轨
    if (opt.importLyrics) {
        std::vector<std::pair<int, std::string>> lyrics;
        if (doc.hasGuideMelody) {
            for (const auto& gn : doc.guideMelody.notes) {
                if (!gn.lyric.empty()) lyrics.emplace_back(gn.onsetTick, gn.lyric);
            }
        }
        if (lyrics.empty()) {
            for (const auto& pt : doc.parts) {
                for (const auto& n : pt.notes) {
                    if (!n.lyric.empty()) lyrics.emplace_back(n.onsetTick, n.lyric);
                }
            }
        }
        std::sort(lyrics.begin(), lyrics.end(), [](const auto& a, const auto& b) { return a.first < b.first; });

        if (!lyrics.empty()) {
            MediaTrack* lyrTr = InsertNamedTrack(nextTrackIdx++, "歌词", MakeReaperColor(0x488B8F));
            if (lyrTr) {
                const int itemCol = MakeReaperColor(0x5D9BA0);
                size_t i = 0;
                while (i < lyrics.size()) {
                    const int startTk = lyrics[i].first;
                    int lastTk = startTk;
                    std::string phrase = lyrics[i].second;
                    size_t j = i + 1;
                    int cnt = 1;
                    while (j < lyrics.size() && cnt < 18) {
                        const double gapQ = static_cast<double>(lyrics[j].first - lastTk) / static_cast<double>(tpq);
                        if (gapQ > 1.75) break;
                        const std::string& t = lyrics[j].second;
                        if (!phrase.empty() && !t.empty() &&
                            static_cast<unsigned char>(phrase.back()) < 0x80 &&
                            static_cast<unsigned char>(t.front()) < 0x80 &&
                            phrase.back() != '-' && phrase.back() != ' ') {
                            phrase.push_back(' ');
                        }
                        phrase += t;
                        lastTk = lyrics[j].first;
                        ++cnt;
                        ++j;
                    }
                    const int endTk = (j < lyrics.size())
                                          ? (std::min)(lastTk + static_cast<int>(tpq * 1.5), lyrics[j].first - tpq / 16)
                                          : (lastTk + tpq * 2);
                    const double s1 = tickToProjSec(startTk);
                    const double s2 = tickToProjSec((std::max)(startTk + tpq / 2, endTk));
                    CreateTextBlockItem(lyrTr, s1, (std::max)(0.2, s2 - s1), phrase, itemCol);
                    ++rep.lyricPhrases;
                    i = j;
                }
            }
        }
    }

    // 5. 导入全部乐器声部 MIDI 轨道（自动合并延音链，避免重复触发）
    if (opt.importMidiTracks && CreateNewMIDIItemInProj && GetActiveTake && MIDI_InsertNote && MIDI_GetPPQPosFromProjTime) {
        static constexpr uint32_t kTrackCols[6] = {0x4E89B8, 0x529B7B, 0xB87E4E, 0x8B66B8, 0xB85D78, 0x4E9BA0};
        const double projEndSec = tickToProjSec((std::max)(tpq * 4, doc.totalTicks));

        for (size_t pIdx = 0; pIdx < doc.parts.size(); ++pIdx) {
            const auto& pt = doc.parts[pIdx];
            if (pt.notes.empty()) continue;

            MediaTrack* rTr = InsertNamedTrack(nextTrackIdx++, pt.name, MakeReaperColor(kTrackCols[pIdx % 6]));
            if (!rTr) continue;

            MediaItem* item = CreateNewMIDIItemInProj(rTr, 0.0, (std::max)(1.0, projEndSec), nullptr);
            if (!item) continue;
            if (GetSetMediaItemTakeInfo_String) {
                if (MediaItem_Take* tk = GetActiveTake(item)) {
                    std::string tn = pt.name;
                    GetSetMediaItemTakeInfo_String(tk, "P_NAME", tn.data(), true);
                }
            }
            MediaItem_Take* take = GetActiveTake(item);
            if (!take) continue;

            // 计算每条延音链的总末端 tick
            std::unordered_map<int, int> tieEndByRoot;
            for (const auto& n : pt.notes) {
                const int rootUid = (n.tieChainRootUid >= 0) ? n.tieChainRootUid : n.uid;
                const int endT = n.onsetTick + (std::max)(tpq / 16, n.durationTick);
                auto it = tieEndByRoot.find(rootUid);
                if (it == tieEndByRoot.end() || endT > it->second) tieEndByRoot[rootUid] = endT;
            }

            bool noSort = true;
            for (const auto& n : pt.notes) {
                if (n.isTieStop) continue; // 已合并到延音链首音符，避免二次发声
                const int durTick = n.isGrace
                                        ? (std::max)(1, tpq / 8)
                                        : (tieEndByRoot.count(n.uid) ? (tieEndByRoot[n.uid] - n.onsetTick) : (std::max)(tpq / 16, n.durationTick));
                const int startTick = n.isGrace ? (std::max)(0, n.onsetTick - tpq / 8) : n.onsetTick;
                const double sSec = tickToProjSec(startTick);
                const double eSec = tickToProjSec(startTick + (std::max)(1, durTick));
                const double ppqS = MIDI_GetPPQPosFromProjTime(take, sSec);
                const double ppqE = (std::max)(ppqS + 10.0, MIDI_GetPPQPosFromProjTime(take, eSec));
                const int vel = std::clamp(n.velocity, 16, 127);
                MIDI_InsertNote(take, false, false, ppqS, ppqE, 0, std::clamp(n.midi, 0, 127), vel, &noSort);
                ++rep.notes;

                if (!n.lyric.empty() && MIDI_InsertTextSysexEvt) {
                    MIDI_InsertTextSysexEvt(take, false, false, ppqS, 5, n.lyric.c_str(), static_cast<int>(n.lyric.size()));
                }
            }

            // 写入 CC64 延音踏板
            if (opt.importSustainPedal && !pt.pedals.empty() && MIDI_InsertCC) {
                for (const auto& ped : pt.pedals) {
                    const double ppqOn = MIDI_GetPPQPosFromProjTime(take, tickToProjSec(ped.startTick));
                    const double ppqOff = MIDI_GetPPQPosFromProjTime(take, tickToProjSec(ped.endTick));
                    MIDI_InsertCC(take, false, false, ppqOn, 0xB0, 0, 64, 127);
                    MIDI_InsertCC(take, false, false, (std::max)(ppqOn + 5.0, ppqOff), 0xB0, 0, 64, 0);
                    rep.pedalEvents += 2;
                }
            }

            if (MIDI_Sort) MIDI_Sort(take);
            ++rep.midiTracks;
        }
    }

    if (TrackList_AdjustWindows) TrackList_AdjustWindows(false);
    if (UpdateArrange) UpdateArrange();
    if (UpdateTimeline) UpdateTimeline();

    if (rep.chords > 0) {
        EventBus::Publish("chord_track.refresh", {
            {"source", "score-sync"},
            {"song", doc.title},
            {"first_chord", firstChordLabel},
            {"chord_count", std::to_string(rep.chords)},
        });
        if (opt.openChordWorkbench) {
            EventBus::Publish("chord_track.open_workbench", {
                {"source", "score-sync"},
                {"first_chord", firstChordLabel},
            });
        }
    }
    if (opt.syncScaleKey) {
        EventBus::Publish("scale_assistant.lock_scale", {
            {"root", std::to_string(KeyFifthsToRootPc(doc.keyFifths))},
            {"scale_id", "major"},
        });
    }

    return rep;
}

// ============================================================================
// 导入选项确认对话框（原生 REAPER 暗色风格）
// ============================================================================
struct ImportDlgState {
    HWND hwnd = nullptr;
    bool clsReg = false;
    HFONT fontNorm = nullptr;
    HFONT fontBold = nullptr;
    HBRUSH brBg = nullptr;
    HWND lblTitle = nullptr;
    HWND lvSummary = nullptr;
    HWND chkTempo = nullptr;
    HWND chkMidi = nullptr;
    HWND chkPedal = nullptr;
    HWND chkChords = nullptr;
    HWND chkChordWb = nullptr;
    HWND chkMarkers = nullptr;
    HWND chkLyrics = nullptr;
    HWND chkScale = nullptr;
    HWND chkClearOld = nullptr;
    int footerY = 0;
};

ImportDlgState g_impDlg;

// 前向声明主窗口状态操作
void OnAfterScoreImportedToReaper(const ScoreImportReport& rep);
const ScoreDocument* GetCurrentLoadedScore() noexcept;

LRESULT CALLBACK DarkLvHeaderProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp, UINT_PTR /*uid*/, DWORD_PTR /*ref*/) {
    if (msg == WM_NOTIFY) {
        auto* nm = reinterpret_cast<NMHDR*>(lp);
        if (nm && nm->code == NM_CUSTOMDRAW && nm->hwndFrom == ListView_GetHeader(hwnd)) {
            auto* cd = reinterpret_cast<NMCUSTOMDRAW*>(lp);
            if (cd->dwDrawStage == CDDS_PREPAINT) return CDRF_NOTIFYITEMDRAW;
            if (cd->dwDrawStage == CDDS_ITEMPREPAINT) {
                HBRUSH bg = CreateSolidBrush(RGB(44, 46, 50));
                FillRect(cd->hdc, &cd->rc, bg);
                DeleteObject(bg);
                HPEN sep = CreatePen(PS_SOLID, 1, RGB(64, 66, 72));
                HGDIOBJ oldP = SelectObject(cd->hdc, sep);
                MoveToEx(cd->hdc, cd->rc.right - 1, cd->rc.top + 3, nullptr);
                LineTo(cd->hdc, cd->rc.right - 1, cd->rc.bottom - 3);
                MoveToEx(cd->hdc, cd->rc.left, cd->rc.bottom - 1, nullptr);
                LineTo(cd->hdc, cd->rc.right, cd->rc.bottom - 1);
                SelectObject(cd->hdc, oldP);
                DeleteObject(sep);

                wchar_t txt[128] = {};
                HDITEMW hdi{};
                hdi.mask = HDI_TEXT;
                hdi.pszText = txt;
                hdi.cchTextMax = 128;
                Header_GetItem(nm->hwndFrom, static_cast<int>(cd->dwItemSpec), &hdi);
                RECT tr = cd->rc;
                tr.left += 8;
                tr.right -= 6;
                SetBkMode(cd->hdc, TRANSPARENT);
                SetTextColor(cd->hdc, RGB(212, 216, 224));
                DrawTextW(cd->hdc, txt, -1, &tr, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
                return CDRF_SKIPDEFAULT;
            }
        }
    }
    return DefSubclassProc(hwnd, msg, wp, lp);
}

void PopulateImportSummary(HWND lv, const ScoreDocument& doc) {
    if (!lv || !IsWindow(lv)) return;
    ListView_DeleteAllItems(lv);

    const double bpm = doc.tempoPoints.empty() ? 100.0 : doc.tempoPoints.front().bpm;
    const int num = doc.measureTimelines.empty() ? 4 : doc.measureTimelines.front().timeBeats;
    const int den = doc.measureTimelines.empty() ? 4 : doc.measureTimelines.front().timeBeatType;
    char bpmBuf[64] = {};
    std::snprintf(bpmBuf, sizeof(bpmBuf), "%s · %d/%d · %.1f BPM · 共 %d 小节",
                  KeyFifthsToLabel(doc.keyFifths).c_str(), num, den, bpm, doc.MeasureCount());

    size_t totalNotes = 0;
    size_t totalLyrics = 0;
    std::string partNames;
    for (size_t i = 0; i < doc.parts.size(); ++i) {
        totalNotes += doc.parts[i].notes.size();
        for (const auto& n : doc.parts[i].notes) if (!n.lyric.empty()) ++totalLyrics;
        if (i < 4) {
            if (i > 0) partNames += "、";
            partNames += doc.parts[i].name;
        }
    }
    if (doc.parts.size() > 4) partNames += "...";
    if (totalLyrics == 0 && doc.hasGuideMelody) {
        for (const auto& gn : doc.guideMelody.notes) if (!gn.lyric.empty()) ++totalLyrics;
    }

    auto addRow = [&](int row, const wchar_t* k, const std::string& v) {
        LVITEMW lvi{};
        lvi.mask = LVIF_TEXT;
        lvi.iItem = row;
        lvi.pszText = const_cast<wchar_t*>(k);
        ListView_InsertItem(lv, &lvi);
        std::wstring wv = ReaperBridge::Utf8ToWide(v);
        ListView_SetItemText(lv, row, 1, wv.data());
    };

    int r = 0;
    addRow(r++, L"曲目 / 格式", doc.title + "  (." + doc.sourceFormat + ")");
    addRow(r++, L"调性 / 速度", bpmBuf);
    addRow(r++, L"声部 / 音符", std::to_string(doc.parts.size()) + " 声部 (" + partNames + ") · " + std::to_string(totalNotes) + " 音符");
    addRow(r++, L"和弦 / 标记", std::to_string(doc.chordSymbols.size()) + " 个和弦 · " + std::to_string(doc.markers.size()) + " 个段落标记");
    addRow(r++, L"歌词 / 踏板", std::to_string(totalLyrics) + " 个歌词音节 · " + std::to_string(doc.pedalIntervals.size()) + " 段延音踏板");
}

LRESULT CALLBACK ScoreImportDlgProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
        case WM_CREATE: {
            HINSTANCE hi = GetModuleHandleW(nullptr);
            const double dpi = GetDpiScale(hwnd);
            auto sc = [&](int v) noexcept -> int { return static_cast<int>(std::lround(v * dpi)); };

            g_impDlg.fontNorm = CreateFontW(-sc(13), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                                            DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                                            CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Microsoft YaHei UI");
            g_impDlg.fontBold = CreateFontW(-sc(14), 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE,
                                            DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                                            CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Microsoft YaHei UI");
            g_impDlg.brBg = CreateSolidBrush(RGB(40, 41, 44));

            auto mk = [&](const wchar_t* cls, const wchar_t* txt, DWORD style, int id, int x, int y, int w, int h, DWORD ex = 0, bool bold = false) -> HWND {
                HWND c = CreateWindowExW(ex, cls, txt, WS_CHILD | WS_VISIBLE | style,
                                         sc(x), sc(y), sc(w), sc(h), hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), hi, nullptr);
                if (c) {
                    SendMessageW(c, WM_SETFONT, reinterpret_cast<WPARAM>(bold ? g_impDlg.fontBold : g_impDlg.fontNorm), TRUE);
                    ApplyDarkTheme(c, L"DarkMode_Explorer");
                }
                return c;
            };

            g_impDlg.lblTitle = mk(L"STATIC", L"导入乐谱到当前 REAPER 工程", SS_LEFT | SS_ENDELLIPSIS, 3001, 16, 14, 488, 22, 0, true);
            g_impDlg.lvSummary = mk(WC_LISTVIEWW, L"", LVS_REPORT | LVS_SINGLESEL | LVS_NOSORTHEADER, 3002, 16, 42, 488, 134, WS_EX_CLIENTEDGE);
            ListView_SetExtendedListViewStyle(g_impDlg.lvSummary, LVS_EX_FULLROWSELECT | LVS_EX_DOUBLEBUFFER);
            ListView_SetBkColor(g_impDlg.lvSummary, RGB(30, 31, 34));
            ListView_SetTextBkColor(g_impDlg.lvSummary, RGB(30, 31, 34));
            ListView_SetTextColor(g_impDlg.lvSummary, RGB(224, 226, 232));
            if (HWND hdr = ListView_GetHeader(g_impDlg.lvSummary)) ApplyDarkTheme(hdr, L"DarkMode_ItemsView");
            SetWindowSubclass(g_impDlg.lvSummary, DarkLvHeaderProc, 0x524D5349u, 0);
            {
                LVCOLUMNW col{};
                col.mask = LVCF_TEXT | LVCF_WIDTH;
                col.pszText = const_cast<wchar_t*>(L"项目");
                col.cx = sc(104);
                ListView_InsertColumn(g_impDlg.lvSummary, 0, &col);
                col.pszText = const_cast<wchar_t*>(L"解析摘要");
                col.cx = sc(368);
                ListView_InsertColumn(g_impDlg.lvSummary, 1, &col);
            }

            auto mkChk = [&](const wchar_t* txt, int id, int x, int y, int w, bool checked) -> HWND {
                HWND c = mk(L"BUTTON", txt, BS_AUTOCHECKBOX | WS_TABSTOP, id, x, y, w, 22);
                SendMessageW(c, BM_SETCHECK, checked ? BST_CHECKED : BST_UNCHECKED, 0);
                return c;
            };
            g_impDlg.chkTempo    = mkChk(L"速度与拍号变化", 3101, 18, 188, 228, true);
            g_impDlg.chkMidi     = mkChk(L"各声部 MIDI 轨道（合并延音线）", 3102, 256, 188, 248, true);
            g_impDlg.chkChords   = mkChk(L"创建 RMF 原生和弦轨", 3103, 18, 214, 228, true);
            g_impDlg.chkPedal    = mkChk(L"写入延音踏板 (CC64)", 3104, 256, 214, 248, true);
            g_impDlg.chkMarkers  = mkChk(L"段落标记 (Rehearsal / System)", 3105, 18, 240, 228, true);
            g_impDlg.chkLyrics   = mkChk(L"生成独立歌词轨", 3106, 256, 240, 248, true);
            g_impDlg.chkChordWb  = mkChk(L"导入后打开和弦工作台", 3107, 18, 266, 228, false);
            g_impDlg.chkScale    = mkChk(L"同步锁定音阶助理调性", 3108, 256, 266, 248, true);
            g_impDlg.chkClearOld = mkChk(L"导入前清空现有标记、速度与和弦", 3109, 18, 296, 480, false);

            g_impDlg.footerY = sc(328);
            mk(L"BUTTON", L"开始导入", BS_DEFPUSHBUTTON | WS_TABSTOP, 3201, 316, 340, 96, 28, 0, true);
            mk(L"BUTTON", L"取消", BS_PUSHBUTTON | WS_TABSTOP, 3202, 420, 340, 84, 28);
            return 0;
        }
        case WM_CTLCOLORSTATIC:
        case WM_CTLCOLORBTN: {
            HDC dc = reinterpret_cast<HDC>(wp);
            SetTextColor(dc, RGB(224, 226, 232));
            SetBkColor(dc, RGB(40, 41, 44));
            return reinterpret_cast<LRESULT>(g_impDlg.brBg);
        }
        case WM_ERASEBKGND: {
            HDC dc = reinterpret_cast<HDC>(wp);
            RECT rc{};
            GetClientRect(hwnd, &rc);
            FillRect(dc, &rc, g_impDlg.brBg);
            return 1;
        }
        case WM_PAINT: {
            PAINTSTRUCT ps{};
            HDC dc = BeginPaint(hwnd, &ps);
            RECT rc{};
            GetClientRect(hwnd, &rc);
            FillRect(dc, &rc, g_impDlg.brBg);
            if (g_impDlg.footerY > 0) {
                HPEN pen = CreatePen(PS_SOLID, 1, RGB(60, 62, 68));
                HGDIOBJ oldP = SelectObject(dc, pen);
                MoveToEx(dc, 14, g_impDlg.footerY, nullptr);
                LineTo(dc, rc.right - 14, g_impDlg.footerY);
                SelectObject(dc, oldP);
                DeleteObject(pen);
            }
            EndPaint(hwnd, &ps);
            return 0;
        }
        case WM_COMMAND: {
            const int id = LOWORD(wp);
            if (id == 3201) {
                if (const ScoreDocument* doc = GetCurrentLoadedScore()) {
                    ScoreImportOptions opt;
                    opt.importTempoAndTimeSig = (SendMessageW(g_impDlg.chkTempo, BM_GETCHECK, 0, 0) == BST_CHECKED);
                    opt.importMidiTracks = (SendMessageW(g_impDlg.chkMidi, BM_GETCHECK, 0, 0) == BST_CHECKED);
                    opt.importSustainPedal = (SendMessageW(g_impDlg.chkPedal, BM_GETCHECK, 0, 0) == BST_CHECKED);
                    opt.importChords = (SendMessageW(g_impDlg.chkChords, BM_GETCHECK, 0, 0) == BST_CHECKED);
                    opt.openChordWorkbench = (SendMessageW(g_impDlg.chkChordWb, BM_GETCHECK, 0, 0) == BST_CHECKED);
                    opt.importMarkers = (SendMessageW(g_impDlg.chkMarkers, BM_GETCHECK, 0, 0) == BST_CHECKED);
                    opt.importLyrics = (SendMessageW(g_impDlg.chkLyrics, BM_GETCHECK, 0, 0) == BST_CHECKED);
                    opt.syncScaleKey = (SendMessageW(g_impDlg.chkScale, BM_GETCHECK, 0, 0) == BST_CHECKED);
                    opt.clearExistingMarkersAndTempo = (SendMessageW(g_impDlg.chkClearOld, BM_GETCHECK, 0, 0) == BST_CHECKED);
                    ShowWindow(hwnd, SW_HIDE);
                    const ScoreImportReport rep = ExecuteImportScoreIntoReaper(*doc, opt);
                    OnAfterScoreImportedToReaper(rep);
                }
                return 0;
            }
            if (id == 3202) {
                ShowWindow(hwnd, SW_HIDE);
                return 0;
            }
            break;
        }
        case WM_CLOSE:
            ShowWindow(hwnd, SW_HIDE);
            return 0;
        case WM_DESTROY:
            if (g_impDlg.fontNorm) { DeleteObject(g_impDlg.fontNorm); g_impDlg.fontNorm = nullptr; }
            if (g_impDlg.fontBold) { DeleteObject(g_impDlg.fontBold); g_impDlg.fontBold = nullptr; }
            if (g_impDlg.brBg) { DeleteObject(g_impDlg.brBg); g_impDlg.brBg = nullptr; }
            g_impDlg.hwnd = nullptr;
            return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

void ShowScoreImportDialog(HWND owner) {
    const ScoreDocument* doc = GetCurrentLoadedScore();
    if (!doc || doc->Empty()) return;

    if (!g_impDlg.hwnd || !IsWindow(g_impDlg.hwnd)) {
        HINSTANCE hi = GetModuleHandleW(nullptr);
        if (!g_impDlg.clsReg) {
            WNDCLASSEXW wc{};
            wc.cbSize = sizeof(wc);
            wc.lpfnWndProc = ScoreImportDlgProc;
            wc.hInstance = hi;
            wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
            wc.hIcon = ResolveAppIcon(false);
            wc.hIconSm = ResolveAppIcon(true);
            wc.lpszClassName = L"RMF_ScoreImportDlg";
            if (RegisterClassExW(&wc)) g_impDlg.clsReg = true;
        }
        const double dpi = GetDpiScale(owner ? owner : ReaperBridge::MainHwnd());
        RECT rc{0, 0, static_cast<LONG>(std::lround(520.0 * dpi)), static_cast<LONG>(std::lround(382.0 * dpi))};
        AdjustWindowRectEx(&rc, WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU, FALSE, 0);
        g_impDlg.hwnd = CreateWindowExW(
            0, L"RMF_ScoreImportDlg", L"导入乐谱到 REAPER 工程",
            WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_CLIPCHILDREN,
            CW_USEDEFAULT, CW_USEDEFAULT, rc.right - rc.left, rc.bottom - rc.top,
            owner ? owner : ReaperBridge::MainHwnd(), nullptr, hi, nullptr);
        if (g_impDlg.hwnd) ApplyDarkTitleBar(g_impDlg.hwnd);
    }
    if (g_impDlg.hwnd) {
        PopulateImportSummary(g_impDlg.lvSummary, *doc);
        ShowWindow(g_impDlg.hwnd, SW_SHOW);
        SetForegroundWindow(g_impDlg.hwnd);
    }
}

// ============================================================================
// 主乐谱同步窗口（自解释顶栏 + Direct2D 画布 + 底部实时状态条 + 60fps 自适应同步）
// ============================================================================
enum class SyncBasis : int {
    MusicalBeats = 0, // 按 REAPER 拍号/QN 同步（改工程 BPM / 变速 / 播放速率也严格锁定小节与音符！）
    WallSeconds = 1,  // 按纯秒数同步（适合跟随未对齐节拍网格的伴奏音频）
};

constexpr UINT_PTR kSyncTimerId = 0x5343;
constexpr int kIdBtnOpen = 1001;
constexpr int kIdBtnImport = 1002;
constexpr int kIdBtnPlay = 1003;
constexpr int kIdBtnFollow = 1004;
constexpr int kIdComboPart = 1005;
constexpr int kIdBtnSyncBasis = 1006;
constexpr int kIdBtnAlignCur = 1007;
constexpr int kIdBtnOffsetReset = 1008;
constexpr int kIdBtnZoomOut = 1009;
constexpr int kIdBtnZoomIn = 1010;
constexpr int kIdBtnTheme = 1011;

struct ScoreWindowState {
    HWND hwnd = nullptr;
    HWND canvasHwnd = nullptr;
    bool mainClassReg = false;
    bool canvasClassReg = false;
    HFONT fontUi = nullptr;
    HFONT fontUiBold = nullptr;
    HBRUSH brToolbar = nullptr;
    HBRUSH brStatus = nullptr;

    // 顶栏控件
    HWND btnOpen = nullptr;
    HWND btnImport = nullptr;
    HWND btnPlay = nullptr;
    HWND btnFollow = nullptr;
    HWND comboPart = nullptr;
    HWND btnSyncBasis = nullptr;
    HWND btnAlignCur = nullptr;
    HWND btnOffsetReset = nullptr;
    HWND btnZoomOut = nullptr;
    HWND lblZoom = nullptr;
    HWND btnZoomIn = nullptr;
    HWND btnTheme = nullptr;

    // 底栏状态文本
    HWND lblStatusLeft = nullptr;
    HWND lblStatusRight = nullptr;

    // 数据与渲染
    std::unique_ptr<ScoreDocument> doc;
    ScoreRenderer renderer;
    bool followPlayhead = true;
    SyncBasis syncBasis = SyncBasis::MusicalBeats;
    double offsetQn = 0.0;   // REAPER 起点 QN（小节对齐偏移）
    double offsetSec = 0.0;  // REAPER 起点秒数
    int partViewIdx = -1;

    // 滚动与交互状态
    float scrollX = 0.0f;
    float scrollY = 0.0f;
    bool mouseDown = false;
    bool draggingMarquee = false;
    float downClientX = 0.0f;
    float downClientY = 0.0f;
    int dragAnchorM = -1;
    int dragSelS = -1;
    int dragSelE = -1;

    // 播放同步节流状态
    UINT currentTimerMs = 0;
    bool lastPlaying = false;
    int lastSyncMeasure = -1;
    int lastSyncTick = -999999;
    double lastSyncSec = -1.0;
    std::string transientNotice;
    ULONGLONG transientNoticeUntilMs = 0;
    ReaProject* lastProj = nullptr;
};

ScoreWindowState g_win;

const ScoreDocument* GetCurrentLoadedScore() noexcept {
    return g_win.doc.get();
}

void SaveProjectScoreState() {
    if (!g_win.doc || g_win.doc->sourcePath.empty()) return;
    std::ostringstream oss;
    oss << ReaperBridge::WideToUtf8(g_win.doc->sourcePath) << "\n"
        << static_cast<int>(g_win.syncBasis) << "|"
        << g_win.offsetQn << "|"
        << g_win.offsetSec << "|"
        << g_win.partViewIdx << "|"
        << static_cast<int>(g_win.renderer.Theme()) << "|"
        << g_win.renderer.Zoom() << "|"
        << (g_win.followPlayhead ? 1 : 0);
    ReaperBridge::SetProjectExt("score_sync", oss.str());
}

void UpdateScrollBars() {
    if (!g_win.canvasHwnd || !IsWindow(g_win.canvasHwnd)) return;
    RECT rc{};
    GetClientRect(g_win.canvasHwnd, &rc);
    const int vw = (std::max)(1, static_cast<int>(rc.right - rc.left));
    const int vh = (std::max)(1, static_cast<int>(rc.bottom - rc.top));
    const int docW = static_cast<int>(std::ceil(g_win.renderer.DocWidth()));
    const int docH = static_cast<int>(std::ceil(g_win.renderer.DocHeight()));

    g_win.scrollX = std::clamp(g_win.scrollX, 0.0f, static_cast<float>((std::max)(0, docW - vw)));
    g_win.scrollY = std::clamp(g_win.scrollY, 0.0f, static_cast<float>((std::max)(0, docH - vh)));
    g_win.renderer.SetScroll(g_win.scrollX, g_win.scrollY);

    SCROLLINFO si{};
    si.cbSize = sizeof(si);
    si.fMask = SIF_RANGE | SIF_PAGE | SIF_POS;
    si.nMin = 0;
    si.nMax = (std::max)(0, docH - 1);
    si.nPage = static_cast<UINT>(vh);
    si.nPos = static_cast<int>(std::lround(g_win.scrollY));
    SetScrollInfo(g_win.canvasHwnd, SB_VERT, &si, TRUE);

    si.nMax = (std::max)(0, docW - 1);
    si.nPage = static_cast<UINT>(vw);
    si.nPos = static_cast<int>(std::lround(g_win.scrollX));
    SetScrollInfo(g_win.canvasHwnd, SB_HORZ, &si, TRUE);
}

void InvalidateCanvas() noexcept {
    if (g_win.canvasHwnd && IsWindow(g_win.canvasHwnd)) {
        InvalidateRect(g_win.canvasHwnd, nullptr, FALSE);
    }
}

void SetTransientNotice(const std::string& msg, ULONGLONG durationMs = 4200) {
    g_win.transientNotice = msg;
    g_win.transientNoticeUntilMs = GetTickCount64() + durationMs;
}

void RefreshToolbarAndStatus() {
    if (!g_win.hwnd || !IsWindow(g_win.hwnd)) return;

    const bool hasScore = (g_win.doc && !g_win.doc->Empty());
    EnableWindow(g_win.btnImport, hasScore ? TRUE : FALSE);
    EnableWindow(g_win.comboPart, hasScore ? TRUE : FALSE);
    EnableWindow(g_win.btnAlignCur, hasScore ? TRUE : FALSE);
    EnableWindow(g_win.btnOffsetReset, hasScore ? TRUE : FALSE);

    const bool playing = (GetPlayStateEx && (GetPlayStateEx(nullptr) & 1) != 0);
    SetWindowTextW(g_win.btnPlay, playing ? L"⏸ 暂停" : L"▶ 播放");
    SetWindowTextW(g_win.btnFollow, g_win.followPlayhead ? L"🔗 跟随:开" : L"🔗 跟随:关");
    SetWindowTextW(g_win.btnSyncBasis,
                   g_win.syncBasis == SyncBasis::MusicalBeats ? L"同步:按拍" : L"同步:按秒");

    if (std::abs(g_win.offsetQn) > 0.01 || std::abs(g_win.offsetSec) > 0.01) {
        wchar_t obuf[64] = {};
        if (g_win.syncBasis == SyncBasis::MusicalBeats) {
            std::swprintf(obuf, 64, L"偏移 %+.1f拍 ✕", g_win.offsetQn);
        } else {
            std::swprintf(obuf, 64, L"偏移 %+.1fs ✕", g_win.offsetSec);
        }
        SetWindowTextW(g_win.btnOffsetReset, obuf);
    } else {
        SetWindowTextW(g_win.btnOffsetReset, L"偏移 0");
    }

    wchar_t zbuf[32] = {};
    std::swprintf(zbuf, 32, L"%d%%", static_cast<int>(std::lround(g_win.renderer.Zoom() * 100.0)));
    SetWindowTextW(g_win.lblZoom, zbuf);
    SetWindowTextW(g_win.btnTheme, g_win.renderer.Theme() == ScoreTheme::LightPaper ? L"☀ 纸面" : L"🌙 暗色");

    if (hasScore) {
        const auto& d = *g_win.doc;
        const double bpm = d.tempoPoints.empty() ? 100.0 : d.tempoPoints.front().bpm;
        const int num = d.measureTimelines.front().timeBeats;
        const int den = d.measureTimelines.front().timeBeatType;
        const std::wstring fontTag = g_win.renderer.SmuflFontName().empty() ? L"矢量" : g_win.renderer.SmuflFontName();
        char lbuf[256] = {};
        std::snprintf(lbuf, sizeof(lbuf), "%s · %s · %d/%d · %.0f BPM · %d 小节",
                      d.title.c_str(), KeyFifthsToLabel(d.keyFifths).c_str(), num, den, bpm, d.MeasureCount());
        const std::wstring leftW = ReaperBridge::Utf8ToWide(lbuf) + L" · " + fontTag;
        SetWindowTextW(g_win.lblStatusLeft, leftW.c_str());

        if (!g_win.transientNotice.empty() && GetTickCount64() < g_win.transientNoticeUntilMs) {
            SetWindowTextW(g_win.lblStatusRight, ReaperBridge::Utf8ToWide(g_win.transientNotice).c_str());
        } else {
            char rbuf[160] = {};
            const int mDisp = std::clamp(g_win.lastSyncMeasure + 1, 1, d.MeasureCount());
            std::snprintf(rbuf, sizeof(rbuf), "第 %d / %d 小节 · %s · %s",
                          mDisp, d.MeasureCount(), FormatMmSs((std::max)(0.0, g_win.lastSyncSec)).c_str(),
                          playing ? "同步播放中" : "点击小节跳转 · 拖拽设循环 · 空格播停");
            SetWindowTextW(g_win.lblStatusRight, ReaperBridge::Utf8ToWide(rbuf).c_str());
        }
    } else {
        SetWindowTextW(g_win.lblStatusLeft, L"未加载乐谱（支持 .mscz / .mscx / .musicxml / .xml / .mxl）");
        SetWindowTextW(g_win.lblStatusRight, L"点击「打开乐谱」或直接拖入文件");
    }
}

void RebuildPartComboBox() {
    if (!g_win.comboPart || !IsWindow(g_win.comboPart)) return;
    SendMessageW(g_win.comboPart, CB_RESETCONTENT, 0, 0);
    if (!g_win.doc || g_win.doc->Empty()) return;

    std::wstring mainLabel = g_win.doc->hasGuideMelody ? L"总谱视图（旋律 + 钢琴）" : L"主视图（自动合并）";
    SendMessageW(g_win.comboPart, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(mainLabel.c_str()));
    for (size_t i = 0; i < g_win.doc->parts.size(); ++i) {
        const auto& pt = g_win.doc->parts[i];
        std::wstring item = L"声部 " + std::to_wstring(i + 1) + L"：" + ReaperBridge::Utf8ToWide(pt.name) +
                            L" (" + std::to_wstring(pt.notes.size()) + L" 音)";
        SendMessageW(g_win.comboPart, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(item.c_str()));
    }
    const int sel = (g_win.partViewIdx >= 0 && g_win.partViewIdx < static_cast<int>(g_win.doc->parts.size()))
                        ? (g_win.partViewIdx + 1)
                        : 0;
    SendMessageW(g_win.comboPart, CB_SETCURSEL, static_cast<WPARAM>(sel), 0);
}

// 将乐谱 tick 映射到 REAPER 工程秒数
double ScoreTickToReaperSec(int tick) noexcept {
    if (!g_win.doc || g_win.doc->Empty()) return 0.0;
    const int tpq = (std::max)(1, g_win.doc->ticksPerQuarter);
    if (g_win.syncBasis == SyncBasis::MusicalBeats && TimeMap2_QNToTime) {
        const double qn = static_cast<double>(tick) / static_cast<double>(tpq) + g_win.offsetQn;
        return (std::max)(0.0, TimeMap2_QNToTime(nullptr, (std::max)(0.0, qn)));
    }
    return (std::max)(0.0, g_win.doc->TickToSec(tick) + g_win.offsetSec);
}

// 将 REAPER 当前走带位置映射到乐谱 tick & 小节
void QueryReaperPositionInScore(bool& outPlaying, int& outMeasure, int& outTick, double& outScoreSec) noexcept {
    outPlaying = (GetPlayStateEx && (GetPlayStateEx(nullptr) & 1) != 0);
    double projSec = 0.0;
    if (outPlaying && GetPlayPositionEx) {
        projSec = GetPlayPositionEx(nullptr);
    } else if (GetCursorPositionEx) {
        projSec = GetCursorPositionEx(nullptr);
    }

    if (!g_win.doc || g_win.doc->Empty()) {
        outMeasure = 0;
        outTick = 0;
        outScoreSec = 0.0;
        return;
    }

    const int tpq = (std::max)(1, g_win.doc->ticksPerQuarter);
    if (g_win.syncBasis == SyncBasis::MusicalBeats && TimeMap2_timeToQN) {
        const double projQn = TimeMap2_timeToQN(nullptr, projSec);
        const double scoreQn = (std::max)(0.0, projQn - g_win.offsetQn);
        outTick = static_cast<int>(std::llround(scoreQn * static_cast<double>(tpq)));
        outTick = std::clamp(outTick, 0, (std::max)(0, g_win.doc->totalTicks));
        outScoreSec = g_win.doc->TickToSec(outTick);
        outMeasure = g_win.doc->FindMeasureAtTick(outTick);
    } else {
        outScoreSec = (std::max)(0.0, projSec - g_win.offsetSec);
        outTick = std::clamp(g_win.doc->SecToTick(outScoreSec), 0, (std::max)(0, g_win.doc->totalTicks));
        outMeasure = g_win.doc->FindMeasureAtTick(outTick);
    }
}

void UpdateAdaptiveTimer(bool playing) {
    if (!g_win.hwnd || !IsWindow(g_win.hwnd) || !IsWindowVisible(g_win.hwnd)) {
        if (g_win.currentTimerMs != 0 && g_win.hwnd) {
            KillTimer(g_win.hwnd, kSyncTimerId);
            g_win.currentTimerMs = 0;
        }
        return;
    }
    const UINT wantMs = (g_win.doc && !g_win.doc->Empty()) ? (playing ? 16u : 100u) : 400u;
    if (g_win.currentTimerMs != wantMs) {
        SetTimer(g_win.hwnd, kSyncTimerId, wantMs, nullptr);
        g_win.currentTimerMs = wantMs;
    }
}

void SyncPlayheadTick(bool forceRedraw = false) {
    if (!g_win.doc || g_win.doc->Empty()) return;

    bool playing = false;
    int m = 0, tk = 0;
    double scSec = 0.0;
    QueryReaperPositionInScore(playing, m, tk, scSec);
    UpdateAdaptiveTimer(playing);

    const bool playStateChanged = (playing != g_win.lastPlaying);
    const bool posChanged = (m != g_win.lastSyncMeasure || std::abs(tk - g_win.lastSyncTick) >= 8);
    if (!forceRedraw && !playStateChanged && !posChanged) return;

    const bool measureChanged = (m != g_win.lastSyncMeasure);
    g_win.lastPlaying = playing;
    g_win.lastSyncMeasure = m;
    g_win.lastSyncTick = tk;
    g_win.lastSyncSec = scSec;

    g_win.renderer.UpdatePlayhead(m, tk, true);

    if (g_win.followPlayhead && (measureChanged || forceRedraw) && g_win.canvasHwnd) {
        RECT rc{};
        GetClientRect(g_win.canvasHwnd, &rc);
        const float vh = static_cast<float>((std::max)(1L, rc.bottom - rc.top));
        const float targetY = g_win.renderer.ComputeAutoScrollTargetY(m, vh);
        if (std::abs(targetY - g_win.scrollY) > 4.0f) {
            g_win.scrollY = targetY;
            UpdateScrollBars();
        }
    }

    InvalidateCanvas();
    if (playStateChanged || measureChanged || forceRedraw) {
        RefreshToolbarAndStatus();
    }
}

void JumpReaperToScoreTick(int tick, bool startPlayingIfStopped = false) {
    if (!g_win.doc || g_win.doc->Empty()) return;
    const double targetSec = ScoreTickToReaperSec(tick);
    if (SetEditCurPos2) {
        SetEditCurPos2(nullptr, targetSec, true, true);
    }
    if (startPlayingIfStopped && Main_OnCommandEx) {
        const bool playing = (GetPlayStateEx && (GetPlayStateEx(nullptr) & 1) != 0);
        if (!playing) {
            Main_OnCommandEx(40044, 0, nullptr); // Transport: Play/stop
        }
    }
    SyncPlayheadTick(true);
}

void AlignScoreOriginToReaperCursor() {
    if (!g_win.doc || g_win.doc->Empty() || !GetCursorPositionEx) return;
    const double curSec = GetCursorPositionEx(nullptr);
    g_win.offsetSec = curSec;
    if (TimeMap2_timeToQN) {
        g_win.offsetQn = TimeMap2_timeToQN(nullptr, curSec);
    }
    SaveProjectScoreState();
    SetTransientNotice("已将乐谱第 1 小节对齐到当前 REAPER 光标位置");
    SyncPlayheadTick(true);
    RefreshToolbarAndStatus();
}

void ResetScoreOffset() {
    g_win.offsetQn = 0.0;
    g_win.offsetSec = 0.0;
    SaveProjectScoreState();
    SetTransientNotice("已复位乐谱对齐偏移至工程起点 (0)");
    SyncPlayheadTick(true);
    RefreshToolbarAndStatus();
}

void OnAfterScoreImportedToReaper(const ScoreImportReport& rep) {
    // 导入到工程起点后自动对齐 0 偏移并切至按拍号同步，即刻可按空格同步试听
    g_win.offsetQn = 0.0;
    g_win.offsetSec = 0.0;
    g_win.syncBasis = SyncBasis::MusicalBeats;
    SaveProjectScoreState();

    char msg[192] = {};
    std::snprintf(msg, sizeof(msg), "已导入：%d 轨 MIDI (%d 音符)、%d 和弦、%d 标记、%d 速度点",
                  rep.midiTracks, rep.notes, rep.chords, rep.markers, rep.tempoPts);
    SetTransientNotice(msg, 6000);
    SyncPlayheadTick(true);
    RefreshToolbarAndStatus();
}

bool LoadScoreFromPath(const std::wstring& path, bool resetOffset = true) {
    auto parsed = std::make_unique<ScoreDocument>();
    std::string err;
    if (!ParseScoreFile(path, *parsed, err)) {
        if (ShowMessageBox) ShowMessageBox(err.c_str(), "乐谱解析失败", 0);
        return false;
    }

    g_win.doc = std::move(parsed);
    g_win.partViewIdx = -1;
    if (resetOffset) {
        g_win.offsetQn = 0.0;
        g_win.offsetSec = 0.0;
    }
    g_win.scrollX = 0.0f;
    g_win.scrollY = 0.0f;
    g_win.renderer.SetScore(g_win.doc.get(), g_win.partViewIdx);
    RebuildPartComboBox();
    UpdateScrollBars();
    SaveProjectScoreState();

    if (g_win.hwnd && IsWindow(g_win.hwnd)) {
        const std::wstring title = L"乐谱同步 — " + ReaperBridge::Utf8ToWide(g_win.doc->title);
        SetWindowTextW(g_win.hwnd, title.c_str());
    }
    SetTransientNotice("乐谱加载完成，点击任意小节可立即跳转 REAPER 播放位置");
    SyncPlayheadTick(true);
    RefreshToolbarAndStatus();
    return true;
}

void OpenScoreFilePicker(HWND owner) {
    wchar_t buf[MAX_PATH * 4] = {};
    OPENFILENAMEW ofn{};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = owner ? owner : ReaperBridge::MainHwnd();
    ofn.lpstrFile = buf;
    ofn.nMaxFile = static_cast<DWORD>(std::size(buf));
    ofn.lpstrFilter =
        L"乐谱文件 (*.mscz; *.mscx; *.musicxml; *.xml; *.mxl)\0*.mscz;*.mscx;*.musicxml;*.xml;*.mxl\0"
        L"MuseScore (*.mscz; *.mscx)\0*.mscz;*.mscx\0"
        L"MusicXML (*.musicxml; *.xml; *.mxl)\0*.musicxml;*.xml;*.mxl\0"
        L"所有文件 (*.*)\0*.*\0";
    ofn.nFilterIndex = 1;
    ofn.lpstrTitle = L"打开乐谱 (MuseScore / MusicXML)";
    ofn.Flags = OFN_PATHMUSTEXIST | OFN_FILEMUSTEXIST | OFN_NOCHANGEDIR;
    if (!GetOpenFileNameW(&ofn)) return;
    LoadScoreFromPath(buf, true);
}

void TryRestoreProjectScoreState() {
    const std::string raw = ReaperBridge::GetProjectExt("score_sync");
    if (raw.empty()) return;
    const size_t nl = raw.find('\n');
    const std::string pathUtf8 = (nl == std::string::npos) ? raw : raw.substr(0, nl);
    const std::wstring pathW = ReaperBridge::Utf8ToWide(pathUtf8);
    std::error_code ec;
    if (pathW.empty() || !std::filesystem::exists(pathW, ec)) return;

    if (nl != std::string::npos) {
        std::vector<std::string> toks;
        std::istringstream iss(raw.substr(nl + 1));
        std::string tok;
        while (std::getline(iss, tok, '|')) toks.push_back(tok);
        try {
            if (toks.size() >= 1) g_win.syncBasis = (std::stoi(toks[0]) == 1) ? SyncBasis::WallSeconds : SyncBasis::MusicalBeats;
            if (toks.size() >= 2) g_win.offsetQn = std::stod(toks[1]);
            if (toks.size() >= 3) g_win.offsetSec = std::stod(toks[2]);
            if (toks.size() >= 4) g_win.partViewIdx = std::stoi(toks[3]);
            if (toks.size() >= 5) g_win.renderer.SetTheme(std::stoi(toks[4]) == 1 ? ScoreTheme::DarkStudio : ScoreTheme::LightPaper);
            if (toks.size() >= 6) g_win.renderer.SetZoom(std::stod(toks[5]));
            if (toks.size() >= 7) g_win.followPlayhead = (std::stoi(toks[6]) != 0);
        } catch (...) {
        }
    }

    if (!g_win.doc || g_win.doc->sourcePath != pathW) {
        const int savedPart = g_win.partViewIdx;
        if (LoadScoreFromPath(pathW, false) && savedPart != -1) {
            g_win.partViewIdx = savedPart;
            g_win.renderer.SetPartView(savedPart);
            RebuildPartComboBox();
            UpdateScrollBars();
            InvalidateCanvas();
        }
    }
}

void ShowCanvasContextMenu(HWND canvas, int screenX, int screenY, float clientX, float clientY) {
    HMENU menu = CreatePopupMenu();
    if (!menu) return;

    const bool hasScore = (g_win.doc && !g_win.doc->Empty());
    const ScoreHitResult hit = g_win.renderer.HitTest(clientX, clientY);
    if (hasScore && hit.hitMeasure) {
        wchar_t jumpLbl[96] = {};
        std::swprintf(jumpLbl, 96, L"▶ 从第 %d 小节开始播放", hit.measureIndex + 1);
        AppendMenuW(menu, MF_STRING, 4001, jumpLbl);
        AppendMenuW(menu, MF_STRING, 4002, L"📍 将光标跳转至此位置");
        AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    }
    if (hasScore) {
        AppendMenuW(menu, MF_STRING, 4003, L"📐 将第 1 小节对齐到当前 REAPER 光标");
        AppendMenuW(menu, MF_STRING, 4004, L"🧹 清除乐谱循环选区");
        AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(menu, MF_STRING, 4005, L"⬇ 导入到 REAPER 工程...");
    }
    AppendMenuW(menu, MF_STRING, 4006, L"📂 打开乐谱文件...");

    const int cmd = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_LEFTALIGN | TPM_TOPALIGN, screenX, screenY, 0, canvas, nullptr);
    DestroyMenu(menu);

    if (cmd == 4001 && hit.hitMeasure) {
        JumpReaperToScoreTick(hit.tick, true);
    } else if (cmd == 4002 && hit.hitMeasure) {
        JumpReaperToScoreTick(hit.tick, false);
    } else if (cmd == 4003) {
        AlignScoreOriginToReaperCursor();
    } else if (cmd == 4004) {
        g_win.renderer.SetLoopRangeMeasures(-1, -1);
        InvalidateCanvas();
    } else if (cmd == 4005) {
        ShowScoreImportDialog(g_win.hwnd);
    } else if (cmd == 4006) {
        OpenScoreFilePicker(g_win.hwnd);
    }
}

// ============================================================================
// 画布子窗口消息处理（GPU 渲染 + 滚轮缩放 + 点击跳转 + 拖拽设循环）
// ============================================================================
LRESULT CALLBACK ScoreCanvasProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
        case WM_ERASEBKGND:
            return 1; // Direct2D 全量重绘，彻底消除闪烁
        case WM_PAINT: {
            PAINTSTRUCT ps{};
            BeginPaint(hwnd, &ps);
            g_win.renderer.Render();
            EndPaint(hwnd, &ps);
            return 0;
        }
        case WM_SIZE: {
            const int w = LOWORD(lp);
            const int h = HIWORD(lp);
            g_win.renderer.Resize(w, h);
            UpdateScrollBars();
            InvalidateCanvas();
            return 0;
        }
        case WM_VSCROLL: {
            RECT rc{};
            GetClientRect(hwnd, &rc);
            const float pageH = static_cast<float>((std::max)(60L, rc.bottom - rc.top - 40));
            const int code = LOWORD(wp);
            if (code == SB_LINEUP) g_win.scrollY -= 48.0f;
            else if (code == SB_LINEDOWN) g_win.scrollY += 48.0f;
            else if (code == SB_PAGEUP) g_win.scrollY -= pageH;
            else if (code == SB_PAGEDOWN) g_win.scrollY += pageH;
            else if (code == SB_THUMBTRACK || code == SB_THUMBPOSITION) {
                SCROLLINFO si{sizeof(si), SIF_TRACKPOS};
                GetScrollInfo(hwnd, SB_VERT, &si);
                g_win.scrollY = static_cast<float>(si.nTrackPos);
            }
            UpdateScrollBars();
            InvalidateCanvas();
            return 0;
        }
        case WM_HSCROLL: {
            const int code = LOWORD(wp);
            if (code == SB_LINELEFT) g_win.scrollX -= 48.0f;
            else if (code == SB_LINERIGHT) g_win.scrollX += 48.0f;
            else if (code == SB_PAGELEFT) g_win.scrollX -= 200.0f;
            else if (code == SB_PAGERIGHT) g_win.scrollX += 200.0f;
            else if (code == SB_THUMBTRACK || code == SB_THUMBPOSITION) {
                SCROLLINFO si{sizeof(si), SIF_TRACKPOS};
                GetScrollInfo(hwnd, SB_HORZ, &si);
                g_win.scrollX = static_cast<float>(si.nTrackPos);
            }
            UpdateScrollBars();
            InvalidateCanvas();
            return 0;
        }
        case WM_MOUSEWHEEL: {
            const int delta = GET_WHEEL_DELTA_WPARAM(wp);
            if (GetKeyState(VK_CONTROL) & 0x8000) {
                const double nextZ = g_win.renderer.Zoom() + (delta > 0 ? 0.10 : -0.10);
                g_win.renderer.SetZoom(nextZ);
                UpdateScrollBars();
                RefreshToolbarAndStatus();
                InvalidateCanvas();
            } else if (GetKeyState(VK_SHIFT) & 0x8000) {
                g_win.scrollX -= static_cast<float>(delta) * 0.75f;
                UpdateScrollBars();
                InvalidateCanvas();
            } else {
                g_win.scrollY -= static_cast<float>(delta) * 0.85f;
                UpdateScrollBars();
                InvalidateCanvas();
            }
            return 0;
        }
        case WM_LBUTTONDOWN: {
            SetFocus(g_win.hwnd);
            const float x = static_cast<float>(static_cast<short>(LOWORD(lp)));
            const float y = static_cast<float>(static_cast<short>(HIWORD(lp)));
            if (!g_win.doc || g_win.doc->Empty()) {
                const ScoreHitResult hit = g_win.renderer.HitTest(x, y);
                if (hit.hitEmptyOpenBtn) OpenScoreFilePicker(g_win.hwnd);
                return 0;
            }
            g_win.mouseDown = true;
            g_win.draggingMarquee = false;
            g_win.downClientX = x;
            g_win.downClientY = y;
            g_win.dragAnchorM = g_win.renderer.FindMeasureAtClientPoint(x, y, true);
            g_win.dragSelS = g_win.dragSelE = -1;
            SetCapture(hwnd);
            return 0;
        }
        case WM_MOUSEMOVE: {
            if (!g_win.mouseDown || !g_win.doc || g_win.doc->Empty()) return 0;
            const float x = static_cast<float>(static_cast<short>(LOWORD(lp)));
            const float y = static_cast<float>(static_cast<short>(HIWORD(lp)));
            const float dist = std::hypot(x - g_win.downClientX, y - g_win.downClientY);
            if (!g_win.draggingMarquee && dist >= 10.0f) {
                g_win.draggingMarquee = true;
            }
            if (g_win.draggingMarquee) {
                const int hoverM = g_win.renderer.FindMeasureAtClientPoint(x, y, true);
                if (g_win.dragAnchorM >= 0 && hoverM >= 0) {
                    g_win.dragSelS = (std::min)(g_win.dragAnchorM, hoverM);
                    g_win.dragSelE = (std::max)(g_win.dragAnchorM, hoverM);
                }
                g_win.renderer.SetDragMarquee(true, g_win.downClientX, g_win.downClientY, x, y, g_win.dragSelS, g_win.dragSelE);
                InvalidateCanvas();
            }
            return 0;
        }
        case WM_CAPTURECHANGED: {
            if (g_win.mouseDown || g_win.draggingMarquee) {
                g_win.mouseDown = false;
                g_win.draggingMarquee = false;
                g_win.renderer.SetDragMarquee(false, 0, 0, 0, 0, -1, -1);
                InvalidateCanvas();
            }
            return 0;
        }
        case WM_LBUTTONUP: {
            if (!g_win.mouseDown) return 0;
            g_win.mouseDown = false;
            ReleaseCapture();
            const float x = static_cast<float>(static_cast<short>(LOWORD(lp)));
            const float y = static_cast<float>(static_cast<short>(HIWORD(lp)));

            if (g_win.draggingMarquee) {
                g_win.draggingMarquee = false;
                g_win.renderer.SetDragMarquee(false, 0, 0, 0, 0, -1, -1);
                if (g_win.doc && g_win.dragSelS >= 0 && g_win.dragSelE >= g_win.dragSelS &&
                    g_win.dragSelE < g_win.doc->MeasureCount()) {
                    g_win.renderer.SetLoopRangeMeasures(g_win.dragSelS, g_win.dragSelE);
                    double sSec = ScoreTickToReaperSec(g_win.doc->measureTimelines[static_cast<size_t>(g_win.dragSelS)].startTick);
                    double eSec = ScoreTickToReaperSec(g_win.doc->measureTimelines[static_cast<size_t>(g_win.dragSelE)].endTick);
                    if (GetSet_LoopTimeRange2) {
                        GetSet_LoopTimeRange2(nullptr, true, true, &sSec, &eSec, false);
                        GetSet_LoopTimeRange2(nullptr, true, false, &sSec, &eSec, false);
                    }
                    JumpReaperToScoreTick(g_win.doc->measureTimelines[static_cast<size_t>(g_win.dragSelS)].startTick, false);
                    char msg[96] = {};
                    std::snprintf(msg, sizeof(msg), "已设置 REAPER 循环区间：第 %d–%d 小节", g_win.dragSelS + 1, g_win.dragSelE + 1);
                    SetTransientNotice(msg);
                    RefreshToolbarAndStatus();
                }
                InvalidateCanvas();
            } else {
                const ScoreHitResult hit = g_win.renderer.HitTest(x, y);
                if (hit.hitMeasure) {
                    JumpReaperToScoreTick(hit.tick, false);
                }
            }
            return 0;
        }
        case WM_LBUTTONDBLCLK: {
            const float x = static_cast<float>(static_cast<short>(LOWORD(lp)));
            const float y = static_cast<float>(static_cast<short>(HIWORD(lp)));
            const ScoreHitResult hit = g_win.renderer.HitTest(x, y);
            if (hit.hitMeasure) {
                JumpReaperToScoreTick(hit.tick, true);
            }
            return 0;
        }
        case WM_RBUTTONUP: {
            const float x = static_cast<float>(static_cast<short>(LOWORD(lp)));
            const float y = static_cast<float>(static_cast<short>(HIWORD(lp)));
            POINT pt{static_cast<LONG>(x), static_cast<LONG>(y)};
            ClientToScreen(hwnd, &pt);
            ShowCanvasContextMenu(hwnd, pt.x, pt.y, x, y);
            return 0;
        }
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

// ============================================================================
// 主窗口布局与消息处理
// ============================================================================
void LayoutScoreMainWindow(HWND hwnd) {
    RECT rc{};
    GetClientRect(hwnd, &rc);
    const int cw = (std::max)(320, static_cast<int>(rc.right - rc.left));
    const int ch = (std::max)(240, static_cast<int>(rc.bottom - rc.top));
    const double dpi = GetDpiScale(hwnd);
    auto sc = [&](int v) noexcept -> int { return static_cast<int>(std::lround(v * dpi)); };

    const int topBarH = sc(40);
    const int botBarH = sc(24);
    const int pad = sc(8);
    const int gap = sc(5);
    const int btnH = sc(26);
    const int btnY = (topBarH - btnH) / 2;

    int x = pad;
    auto placeLeft = [&](HWND h, int w) {
        if (h) MoveWindow(h, x, btnY, sc(w), btnH, TRUE);
        x += sc(w) + gap;
    };

    placeLeft(g_win.btnOpen, 86);
    placeLeft(g_win.btnImport, 86);
    x += sc(4);
    placeLeft(g_win.btnPlay, 68);
    placeLeft(g_win.btnFollow, 80);
    x += sc(4);
    if (g_win.comboPart) MoveWindow(g_win.comboPart, x, btnY + sc(1), sc(170), sc(260), TRUE);
    x += sc(170) + gap + sc(4);
    placeLeft(g_win.btnSyncBasis, 78);
    placeLeft(g_win.btnAlignCur, 74);
    placeLeft(g_win.btnOffsetReset, 86);

    // 右侧缩放与主题控件右对齐
    int rx = cw - pad;
    auto placeRight = [&](HWND h, int w) {
        const int sw = sc(w);
        rx -= sw;
        if (h) MoveWindow(h, rx, btnY, sw, btnH, TRUE);
        rx -= gap;
    };
    placeRight(g_win.btnTheme, 64);
    placeRight(g_win.btnZoomIn, 26);
    placeRight(g_win.lblZoom, 44);
    placeRight(g_win.btnZoomOut, 26);

    if (g_win.canvasHwnd) {
        MoveWindow(g_win.canvasHwnd, 0, topBarH, cw, (std::max)(40, ch - topBarH - botBarH), TRUE);
    }

    const int botY = ch - botBarH + sc(4);
    const int leftW = (std::max)(120, cw / 2);
    if (g_win.lblStatusLeft) MoveWindow(g_win.lblStatusLeft, pad, botY, leftW, botBarH - sc(6), TRUE);
    if (g_win.lblStatusRight) MoveWindow(g_win.lblStatusRight, pad + leftW + sc(8), botY, (std::max)(80, cw - leftW - pad * 2 - sc(8)), botBarH - sc(6), TRUE);
}

LRESULT CALLBACK ScoreMainWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
        case WM_CREATE: {
            HINSTANCE hi = GetModuleHandleW(nullptr);
            const double dpi = GetDpiScale(hwnd);
            auto sc = [&](int v) noexcept -> int { return static_cast<int>(std::lround(v * dpi)); };

            g_win.fontUi = CreateFontW(-sc(12), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                                       DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                                       CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Microsoft YaHei UI");
            g_win.fontUiBold = CreateFontW(-sc(12), 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE,
                                           DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                                           CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Microsoft YaHei UI");
            g_win.brToolbar = CreateSolidBrush(RGB(34, 35, 38));
            g_win.brStatus = CreateSolidBrush(RGB(28, 29, 32));

            auto mkBtn = [&](const wchar_t* txt, int id, bool bold = false) -> HWND {
                HWND c = CreateWindowExW(0, L"BUTTON", txt, WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
                                         0, 0, 60, 26, hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), hi, nullptr);
                if (c) {
                    SendMessageW(c, WM_SETFONT, reinterpret_cast<WPARAM>(bold ? g_win.fontUiBold : g_win.fontUi), TRUE);
                    ApplyDarkTheme(c, L"DarkMode_Explorer");
                }
                return c;
            };

            g_win.btnOpen = mkBtn(L"📂 打开乐谱", kIdBtnOpen, true);
            g_win.btnImport = mkBtn(L"⬇ 导入工程", kIdBtnImport);
            g_win.btnPlay = mkBtn(L"▶ 播放", kIdBtnPlay, true);
            g_win.btnFollow = mkBtn(L"🔗 跟随:开", kIdBtnFollow);
            g_win.comboPart = CreateWindowExW(0, L"COMBOBOX", L"",
                                              WS_CHILD | WS_VISIBLE | CBS_DROPDOWNLIST | WS_VSCROLL,
                                              0, 0, 160, 200, hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(kIdComboPart)), hi, nullptr);
            if (g_win.comboPart) {
                SendMessageW(g_win.comboPart, WM_SETFONT, reinterpret_cast<WPARAM>(g_win.fontUi), TRUE);
                ApplyDarkTheme(g_win.comboPart, L"DarkMode_CFD");
            }
            g_win.btnSyncBasis = mkBtn(L"同步:按拍", kIdBtnSyncBasis);
            g_win.btnAlignCur = mkBtn(L"对齐光标", kIdBtnAlignCur);
            g_win.btnOffsetReset = mkBtn(L"偏移 0", kIdBtnOffsetReset);
            g_win.btnZoomOut = mkBtn(L"−", kIdBtnZoomOut);
            g_win.lblZoom = CreateWindowExW(0, L"STATIC", L"100%", WS_CHILD | WS_VISIBLE | SS_CENTER | SS_CENTERIMAGE,
                                            0, 0, 44, 24, hwnd, nullptr, hi, nullptr);
            if (g_win.lblZoom) SendMessageW(g_win.lblZoom, WM_SETFONT, reinterpret_cast<WPARAM>(g_win.fontUi), TRUE);
            g_win.btnZoomIn = mkBtn(L"+", kIdBtnZoomIn);
            g_win.btnTheme = mkBtn(L"☀ 纸面", kIdBtnTheme);

            g_win.lblStatusLeft = CreateWindowExW(0, L"STATIC", L"", WS_CHILD | WS_VISIBLE | SS_LEFT | SS_ENDELLIPSIS,
                                                  0, 0, 200, 18, hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(1901)), hi, nullptr);
            g_win.lblStatusRight = CreateWindowExW(0, L"STATIC", L"", WS_CHILD | WS_VISIBLE | SS_RIGHT | SS_ENDELLIPSIS,
                                                   0, 0, 200, 18, hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(1902)), hi, nullptr);
            if (g_win.lblStatusLeft) SendMessageW(g_win.lblStatusLeft, WM_SETFONT, reinterpret_cast<WPARAM>(g_win.fontUi), TRUE);
            if (g_win.lblStatusRight) SendMessageW(g_win.lblStatusRight, WM_SETFONT, reinterpret_cast<WPARAM>(g_win.fontUi), TRUE);

            if (!g_win.canvasClassReg) {
                WNDCLASSEXW wc{};
                wc.cbSize = sizeof(wc);
                wc.style = CS_DBLCLKS;
                wc.lpfnWndProc = ScoreCanvasProc;
                wc.hInstance = hi;
                wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
                wc.lpszClassName = L"RMF_ScoreCanvas";
                if (RegisterClassExW(&wc)) g_win.canvasClassReg = true;
            }
            g_win.canvasHwnd = CreateWindowExW(
                0, L"RMF_ScoreCanvas", L"",
                WS_CHILD | WS_VISIBLE | WS_VSCROLL | WS_HSCROLL | WS_CLIPCHILDREN,
                0, 40, 800, 600, hwnd, nullptr, hi, nullptr);
            if (g_win.canvasHwnd) {
                ApplyDarkTheme(g_win.canvasHwnd, L"DarkMode_Explorer");
                g_win.renderer.Initialize(g_win.canvasHwnd);
            }

            DragAcceptFiles(hwnd, TRUE);
            LayoutScoreMainWindow(hwnd);
            RefreshToolbarAndStatus();
            return 0;
        }
        case WM_SIZE:
            LayoutScoreMainWindow(hwnd);
            return 0;
        case WM_ERASEBKGND:
            return 1;
        case WM_PAINT: {
            PAINTSTRUCT ps{};
            HDC dc = BeginPaint(hwnd, &ps);
            RECT rc{};
            GetClientRect(hwnd, &rc);
            const double dpi = GetDpiScale(hwnd);
            const int topH = static_cast<int>(std::lround(40.0 * dpi));
            const int botH = static_cast<int>(std::lround(24.0 * dpi));

            RECT topRc{0, 0, rc.right, topH};
            FillRect(dc, &topRc, g_win.brToolbar);
            RECT botRc{0, rc.bottom - botH, rc.right, rc.bottom};
            FillRect(dc, &botRc, g_win.brStatus);

            HPEN pen = CreatePen(PS_SOLID, 1, RGB(58, 60, 66));
            HGDIOBJ oldP = SelectObject(dc, pen);
            MoveToEx(dc, 0, topH - 1, nullptr);
            LineTo(dc, rc.right, topH - 1);
            MoveToEx(dc, 0, rc.bottom - botH, nullptr);
            LineTo(dc, rc.right, rc.bottom - botH);
            SelectObject(dc, oldP);
            DeleteObject(pen);

            EndPaint(hwnd, &ps);
            return 0;
        }
        case WM_CTLCOLORSTATIC: {
            HDC dc = reinterpret_cast<HDC>(wp);
            HWND ctl = reinterpret_cast<HWND>(lp);
            if (ctl == g_win.lblStatusLeft || ctl == g_win.lblStatusRight) {
                SetTextColor(dc, RGB(176, 182, 194));
                SetBkColor(dc, RGB(28, 29, 32));
                return reinterpret_cast<LRESULT>(g_win.brStatus);
            }
            SetTextColor(dc, RGB(218, 222, 230));
            SetBkColor(dc, RGB(34, 35, 38));
            return reinterpret_cast<LRESULT>(g_win.brToolbar);
        }
        case WM_DROPFILES: {
            HDROP hDrop = reinterpret_cast<HDROP>(wp);
            wchar_t pathBuf[MAX_PATH * 4] = {};
            if (DragQueryFileW(hDrop, 0, pathBuf, static_cast<UINT>(std::size(pathBuf))) > 0) {
                LoadScoreFromPath(pathBuf, true);
            }
            DragFinish(hDrop);
            return 0;
        }
        case WM_MOUSEWHEEL: {
            if (g_win.canvasHwnd && IsWindow(g_win.canvasHwnd)) {
                return SendMessageW(g_win.canvasHwnd, WM_MOUSEWHEEL, wp, lp);
            }
            break;
        }
        case WM_KEYDOWN: {
            if (wp == VK_SPACE) {
                if (Main_OnCommandEx) Main_OnCommandEx(40044, 0, nullptr);
                SyncPlayheadTick(true);
                return 0;
            }
            if (wp == 'O' && (GetKeyState(VK_CONTROL) & 0x8000)) {
                OpenScoreFilePicker(hwnd);
                return 0;
            }
            if ((wp == VK_LEFT || wp == VK_RIGHT) && g_win.doc && !g_win.doc->Empty()) {
                const int targetM = std::clamp(g_win.lastSyncMeasure + (wp == VK_RIGHT ? 1 : -1), 0, g_win.doc->MeasureCount() - 1);
                JumpReaperToScoreTick(g_win.doc->measureTimelines[static_cast<size_t>(targetM)].startTick, false);
                return 0;
            }
            if (wp == '0' && (GetKeyState(VK_CONTROL) & 0x8000)) {
                g_win.renderer.SetZoom(1.0);
                UpdateScrollBars();
                RefreshToolbarAndStatus();
                InvalidateCanvas();
                return 0;
            }
            break;
        }
        case WM_COMMAND: {
            const int id = LOWORD(wp);
            const int code = HIWORD(wp);
            if (id == kIdBtnOpen) {
                OpenScoreFilePicker(hwnd);
                return 0;
            }
            if (id == kIdBtnImport) {
                ShowScoreImportDialog(hwnd);
                return 0;
            }
            if (id == kIdBtnPlay) {
                if (Main_OnCommandEx) Main_OnCommandEx(40044, 0, nullptr);
                SyncPlayheadTick(true);
                SetFocus(hwnd);
                return 0;
            }
            if (id == kIdBtnFollow) {
                g_win.followPlayhead = !g_win.followPlayhead;
                SaveProjectScoreState();
                RefreshToolbarAndStatus();
                if (g_win.followPlayhead) SyncPlayheadTick(true);
                SetFocus(hwnd);
                return 0;
            }
            if (id == kIdComboPart && code == CBN_SELCHANGE) {
                const int sel = static_cast<int>(SendMessageW(g_win.comboPart, CB_GETCURSEL, 0, 0));
                g_win.partViewIdx = (sel <= 0) ? -1 : (sel - 1);
                g_win.renderer.SetPartView(g_win.partViewIdx);
                UpdateScrollBars();
                SaveProjectScoreState();
                InvalidateCanvas();
                SetFocus(hwnd);
                return 0;
            }
            if (id == kIdBtnSyncBasis) {
                g_win.syncBasis = (g_win.syncBasis == SyncBasis::MusicalBeats) ? SyncBasis::WallSeconds : SyncBasis::MusicalBeats;
                SaveProjectScoreState();
                SetTransientNotice(g_win.syncBasis == SyncBasis::MusicalBeats
                                       ? "已切换为按拍号同步（自动适配 REAPER 工程速度与播放速率）"
                                       : "已切换为按秒数同步（适合跟随伴奏音频）");
                SyncPlayheadTick(true);
                RefreshToolbarAndStatus();
                SetFocus(hwnd);
                return 0;
            }
            if (id == kIdBtnAlignCur) {
                AlignScoreOriginToReaperCursor();
                SetFocus(hwnd);
                return 0;
            }
            if (id == kIdBtnOffsetReset) {
                ResetScoreOffset();
                SetFocus(hwnd);
                return 0;
            }
            if (id == kIdBtnZoomOut || id == kIdBtnZoomIn) {
                g_win.renderer.SetZoom(g_win.renderer.Zoom() + (id == kIdBtnZoomIn ? 0.10 : -0.10));
                UpdateScrollBars();
                SaveProjectScoreState();
                RefreshToolbarAndStatus();
                InvalidateCanvas();
                SetFocus(hwnd);
                return 0;
            }
            if (id == kIdBtnTheme) {
                const ScoreTheme next = (g_win.renderer.Theme() == ScoreTheme::LightPaper)
                                            ? ScoreTheme::DarkStudio
                                            : ScoreTheme::LightPaper;
                g_win.renderer.SetTheme(next);
                SaveProjectScoreState();
                RefreshToolbarAndStatus();
                InvalidateCanvas();
                SetFocus(hwnd);
                return 0;
            }
            break;
        }
        case WM_TIMER: {
            if (wp == kSyncTimerId) {
                if (EnumProjects) {
                    ReaProject* cur = EnumProjects(-1, nullptr, 0);
                    if (cur != g_win.lastProj) {
                        g_win.lastProj = cur;
                        TryRestoreProjectScoreState();
                    }
                }
                SyncPlayheadTick(false);
                return 0;
            }
            break;
        }
        case WM_SHOWWINDOW: {
            if (wp) {
                UpdateAdaptiveTimer(false);
                SyncPlayheadTick(true);
            } else if (g_win.currentTimerMs != 0) {
                KillTimer(hwnd, kSyncTimerId);
                g_win.currentTimerMs = 0;
            }
            break;
        }
        case WM_CLOSE:
            ShowWindow(hwnd, SW_HIDE);
            return 0;
        case WM_DESTROY:
            if (g_win.currentTimerMs != 0) {
                KillTimer(hwnd, kSyncTimerId);
                g_win.currentTimerMs = 0;
            }
            g_win.renderer.Shutdown();
            if (g_win.fontUi) { DeleteObject(g_win.fontUi); g_win.fontUi = nullptr; }
            if (g_win.fontUiBold) { DeleteObject(g_win.fontUiBold); g_win.fontUiBold = nullptr; }
            if (g_win.brToolbar) { DeleteObject(g_win.brToolbar); g_win.brToolbar = nullptr; }
            if (g_win.brStatus) { DeleteObject(g_win.brStatus); g_win.brStatus = nullptr; }
            g_win.canvasHwnd = nullptr;
            g_win.hwnd = nullptr;
            return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

void ShowScoreSyncWindow(bool openPickerIfEmpty = false) {
    if (!g_win.hwnd || !IsWindow(g_win.hwnd)) {
        HINSTANCE hi = GetModuleHandleW(nullptr);
        if (!g_win.mainClassReg) {
            WNDCLASSEXW wc{};
            wc.cbSize = sizeof(wc);
            wc.lpfnWndProc = ScoreMainWndProc;
            wc.hInstance = hi;
            wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
            wc.hIcon = ResolveAppIcon(false);
            wc.hIconSm = ResolveAppIcon(true);
            wc.lpszClassName = L"RMF_ScoreSyncWnd";
            if (RegisterClassExW(&wc)) g_win.mainClassReg = true;
        }
        HWND owner = ReaperBridge::MainHwnd();
        const double dpi = GetDpiScale(owner);
        const int w = static_cast<int>(std::lround(1120.0 * dpi));
        const int h = static_cast<int>(std::lround(760.0 * dpi));
        g_win.hwnd = CreateWindowExW(
            0, L"RMF_ScoreSyncWnd", L"乐谱同步 (MuseScore / MusicXML)",
            WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN,
            CW_USEDEFAULT, CW_USEDEFAULT, w, h,
            owner, nullptr, hi, nullptr);
        if (g_win.hwnd) {
            ApplyDarkTitleBar(g_win.hwnd);
        }
    }

    if (g_win.hwnd && IsWindow(g_win.hwnd)) {
        if (!g_win.doc) {
            TryRestoreProjectScoreState();
        }
        ShowWindow(g_win.hwnd, SW_SHOW);
        SetForegroundWindow(g_win.hwnd);
        UpdateAdaptiveTimer(false);
        SyncPlayheadTick(true);
        RefreshToolbarAndStatus();
        if (openPickerIfEmpty && (!g_win.doc || g_win.doc->Empty())) {
            OpenScoreFilePicker(g_win.hwnd);
        }
    }
}

void ToggleScoreSyncWindow() {
    if (g_win.hwnd && IsWindow(g_win.hwnd) && IsWindowVisible(g_win.hwnd)) {
        ShowWindow(g_win.hwnd, SW_HIDE);
    } else {
        ShowScoreSyncWindow(false);
    }
}

// ============================================================================
// Mod 类与自注册
// ============================================================================
class ScoreSyncMod final : public IMod {
public:
    const char* Id() const noexcept override { return "score-sync"; }
    const char* DisplayName() const noexcept override { return "乐谱解析与同步播放"; }
    int Priority() const noexcept override { return 34; }

    ModActivationResult Activate(const ModContext& /*ctx*/) override {
        ModActivationResult res;
        int actions = 0;

        auto regBoth = [&](const std::string& idMain,
                           const std::string& idMidi,
                           const std::string& desc,
                           std::function<void()> cb,
                           const std::string& menuLabel,
                           std::function<int()> toggle = nullptr) {
            if (ReaperBridge::RegisterAction(idMain, desc, cb, menuLabel, "🎼  乐谱同步", 0, toggle) > 0) {
                ++actions;
            }
            if (ReaperBridge::RegisterAction(idMidi, desc, cb, "", "", 32060, toggle) > 0) {
                ++actions;
            }
        };

        regBoth(
            "RMF_SCORE_SYNC_TOGGLE",
            "RMF_SCORE_SYNC_MIDI_TOGGLE",
            "RMF：乐谱同步 - 打开/隐藏乐谱视图",
            []() { ToggleScoreSyncWindow(); },
            "🎼  乐谱同步视图...",
            []() -> int {
                return (g_win.hwnd && IsWindow(g_win.hwnd) && IsWindowVisible(g_win.hwnd)) ? 1 : 0;
            });

        regBoth(
            "RMF_SCORE_SYNC_OPEN_FILE",
            "RMF_SCORE_SYNC_MIDI_OPEN_FILE",
            "RMF：乐谱同步 - 打开 MuseScore / MusicXML 文件...",
            []() {
                ShowScoreSyncWindow(false);
                OpenScoreFilePicker(g_win.hwnd);
            },
            "📂  打开乐谱 (.mscz / MusicXML)...");

        regBoth(
            "RMF_SCORE_SYNC_IMPORT_PROJECT",
            "RMF_SCORE_SYNC_MIDI_IMPORT_PROJECT",
            "RMF：乐谱同步 - 导入当前乐谱到 REAPER 工程...",
            []() {
                if (!g_win.doc || g_win.doc->Empty()) {
                    ShowScoreSyncWindow(false);
                    OpenScoreFilePicker(g_win.hwnd);
                }
                if (g_win.doc && !g_win.doc->Empty()) {
                    ShowScoreImportDialog(g_win.hwnd);
                }
            },
            "⬇  导入乐谱到工程...");

        regBoth(
            "RMF_SCORE_SYNC_ALIGN_CURSOR",
            "RMF_SCORE_SYNC_MIDI_ALIGN_CURSOR",
            "RMF：乐谱同步 - 将乐谱第 1 小节对齐到当前光标",
            []() {
                if (!g_win.doc || g_win.doc->Empty()) {
                    ShowScoreSyncWindow(false);
                } else {
                    AlignScoreOriginToReaperCursor();
                }
            },
            "📐  对齐第 1 小节到当前光标");

        SettingsUi::RegisterSection(SettingsSection{
            Id(),
            "乐谱解析与同步播放",
            "",
            []() { ShowScoreSyncWindow(false); },
            "打开乐谱视图...",
        });

        res.status = ModHealthStatus::Active;
        res.registeredActions = actions;
        res.detail = "Zero-dependency MuseScore (.mscz/.mscx) & MusicXML (.musicxml/.mxl) parser + Direct2D GPU sync viewer";
        return res;
    }

    void OnStateChanged(const StateSnapshot& state) override {
        if (!IsEnabledInState(state) && g_win.hwnd && IsWindow(g_win.hwnd)) {
            ShowWindow(g_win.hwnd, SW_HIDE);
        }
    }

    void Shutdown(bool isProcessTerminating) override {
        if (!isProcessTerminating) {
            if (g_impDlg.hwnd && IsWindow(g_impDlg.hwnd)) {
                DestroyWindow(g_impDlg.hwnd);
                g_impDlg.hwnd = nullptr;
            }
            if (g_win.hwnd && IsWindow(g_win.hwnd)) {
                DestroyWindow(g_win.hwnd);
                g_win.hwnd = nullptr;
            }
        }
        g_win.doc.reset();
    }
};

} // namespace
} // namespace rmf::mods

RMF_REGISTER_MOD(rmf::mods::ScoreSyncMod)
