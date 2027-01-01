#include "rmf/mod_api.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <functional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace rmf::mods {
namespace {

constexpr int kMainCmdOpenInMidiEditor = 40153;   // Item: Open in built-in MIDI editor
constexpr int kMainCmdSplitAtCursor = 40012;      // Item: Split items at edit or play cursor
constexpr int kMainCmdSplitAtEditNoSel = 40757;   // Item: Split items at edit cursor (no change selection)
constexpr int kMainCmdToggleGrouping = 1156;      // Options: Toggle item grouping enabled
constexpr int kMidiSectionId = 32060;
constexpr char kFolderGroupExtKey[] = "P_EXT:RMF_FOLDER_GROUP_EDIT";
constexpr char kScoreTrackExtKey[] = "P_EXT:RMF_SCORE_TRACK";

using TrackPopupMenuFn = BOOL(WINAPI*)(HMENU, UINT, int, int, int, HWND, const RECT*);

struct MultiTrackState {
    std::atomic<bool> enabled{true};
    bool clickNoteSwitchesPart = true;
    bool syncMainTrackOnPartSwitch = true;
    bool itemAutoSelectTrack = true;
    bool autoScopeOnMultiOpen = true;

    // 40153 多选打开追踪
    std::vector<MediaItem*> pendingMultiOpenItems;
    ULONGLONG pendingMultiOpenMs = 0;

    // 钢琴卷帘点击他轨音符切活动轨防重指纹
    MediaItem_Take* lastPromotedTake = nullptr;
    int lastPromotedFirstNote = -1;
    int lastPromotedSelCount = -1;
    MediaTrack* lastSyncedEditorTrack = nullptr;

    // Cubase Solo Editor 状态
    bool soloEditorActive = false;
    ReaProject* soloProject = nullptr;
    std::unordered_map<MediaTrack*, double> savedSoloStates;

    // 编排视图点选片段跟选轨道防递归与变更检测
    bool inOwnTrackSync = false;
    bool arrangeSelInitialized = false;
    ReaProject* lastArrangeProj = nullptr;
    uint64_t lastItemSelectionVersion = 0;

    // 文件夹分组联动编辑维护
    bool inFolderSync = false;
    uint64_t folderTask = 0;
    uint64_t arrangeTask = 0;
    uint64_t trackTask = 0;
    int cmdToggleFolderGroup = 0;

    // 钩子与生命周期
    bool preCmdHookRegistered = false;
    bool postCmdHookRegistered = false;
};

MultiTrackState g_mt;
HookHandle g_folderTcpMenuHook;

bool IsScoreImportedTrack(MediaTrack* tr) noexcept {
    if (!tr || !GetSetMediaTrackInfo_String) return false;
    char buf[16] = {};
    return GetSetMediaTrackInfo_String(tr, kScoreTrackExtKey, buf, false) && buf[0] == '1';
}

bool IsFolderGroupEnabled(MediaTrack* tr) noexcept {
    if (!tr || !GetSetMediaTrackInfo_String) return false;
    char buf[16] = {};
    return GetSetMediaTrackInfo_String(tr, kFolderGroupExtKey, buf, false) && buf[0] == '1';
}

void SetFolderGroupEnabledTag(MediaTrack* tr, bool on) {
    if (!tr || !GetSetMediaTrackInfo_String) return;
    char val[8] = {};
    val[0] = on ? '1' : '0';
    GetSetMediaTrackInfo_String(tr, kFolderGroupExtKey, val, true);
}

int TrackIndexInProject(ReaProject* proj, MediaTrack* target) noexcept {
    if (!target || !CountTracks || !GetTrack) return -1;
    const int n = CountTracks(proj);
    for (int i = 0; i < n; ++i) {
        if (GetTrack(proj, i) == target) return i;
    }
    return -1;
}

MediaTrack* FindTargetFolderTrack(MediaTrack* tr) noexcept {
    if (!tr || !GetMediaTrackInfo_Value) return nullptr;
    if (GetMediaTrackInfo_Value(tr, "I_FOLDERDEPTH") > 0.5) return tr;
    // 优先命中已开启分组联动的祖先文件夹，否则返回直接父文件夹
    MediaTrack* immediateParent = GetParentTrack ? GetParentTrack(tr) : nullptr;
    MediaTrack* cur = immediateParent;
    for (int depth = 0; depth < 16 && cur; ++depth) {
        if (IsFolderGroupEnabled(cur)) return cur;
        cur = GetParentTrack ? GetParentTrack(cur) : nullptr;
    }
    return immediateParent;
}

std::vector<MediaTrack*> CollectFolderDescendants(ReaProject* proj, MediaTrack* folderTrack) {
    std::vector<MediaTrack*> out;
    if (!folderTrack || !CountTracks || !GetTrack || !GetMediaTrackInfo_Value) return out;
    const int startIdx = TrackIndexInProject(proj, folderTrack);
    if (startIdx < 0) return out;
    int depth = static_cast<int>(std::lround(GetMediaTrackInfo_Value(folderTrack, "I_FOLDERDEPTH")));
    if (depth <= 0) return out;

    const int n = CountTracks(proj);
    for (int i = startIdx + 1; i < n && depth > 0; ++i) {
        MediaTrack* tr = GetTrack(proj, i);
        if (!tr) continue;
        out.push_back(tr);
        depth += static_cast<int>(std::lround(GetMediaTrackInfo_Value(tr, "I_FOLDERDEPTH")));
    }
    return out;
}

int FindMaxProjectGroupId(ReaProject* proj) noexcept {
    if (!CountTracks || !GetTrack || !CountTrackMediaItems || !GetTrackMediaItem || !GetMediaItemInfo_Value) return 0;
    int maxId = 0;
    const int tc = CountTracks(proj);
    for (int ti = 0; ti < tc; ++ti) {
        MediaTrack* tr = GetTrack(proj, ti);
        if (!tr) continue;
        const int ic = CountTrackMediaItems(tr);
        for (int ii = 0; ii < ic; ++ii) {
            if (MediaItem* it = GetTrackMediaItem(tr, ii)) {
                const int gid = static_cast<int>(std::lround(GetMediaItemInfo_Value(it, "I_GROUPID")));
                if (gid > maxId) maxId = gid;
            }
        }
    }
    return maxId;
}

// ============================================================================
// 1. Cubase 文件夹分组联动编辑（原生 I_GROUPID 同步对齐 + 同步剪断）
// ============================================================================
void EnsureNativeGroupingEnabled(ReaProject* proj) {
    if (GetToggleCommandState && GetToggleCommandState(kMainCmdToggleGrouping) == 0 && Main_OnCommandEx) {
        Main_OnCommandEx(kMainCmdToggleGrouping, 0, proj);
    }
}

bool SyncFolderItemGroups(ReaProject* proj, MediaTrack* folderTrack, bool createUndo) {
    if (!folderTrack || !IsFolderGroupEnabled(folderTrack)) return false;
    if (!CountTrackMediaItems || !GetTrackMediaItem || !GetMediaItemInfo_Value || !SetMediaItemInfo_Value) return false;
    if (g_mt.inFolderSync) return false;

    const auto children = CollectFolderDescendants(proj, folderTrack);
    if (children.size() < 2) return false;

    struct ItemSpan {
        MediaItem* item = nullptr;
        MediaTrack* track = nullptr;
        double start = 0.0;
        double end = 0.0;
        int groupId = 0;
    };
    std::vector<ItemSpan> spans;
    for (MediaTrack* tr : children) {
        const int ic = CountTrackMediaItems(tr);
        for (int ii = 0; ii < ic; ++ii) {
            MediaItem* it = GetTrackMediaItem(tr, ii);
            if (!it) continue;
            const double pos = GetMediaItemInfo_Value(it, "D_POSITION");
            const double len = (std::max)(0.001, GetMediaItemInfo_Value(it, "D_LENGTH"));
            const int gid = static_cast<int>(std::lround(GetMediaItemInfo_Value(it, "I_GROUPID")));
            spans.push_back(ItemSpan{it, tr, pos, pos + len, gid});
        }
    }
    if (spans.size() < 2) return false;

    // 按起始时间聚类成重叠/对齐的多轨时间簇
    std::sort(spans.begin(), spans.end(), [](const ItemSpan& a, const ItemSpan& b) {
        if (std::fabs(a.start - b.start) > 1e-4) return a.start < b.start;
        return a.end < b.end;
    });

    constexpr double kAlignTolSec = 0.025;
    std::vector<std::vector<size_t>> clusters;
    size_t i = 0;
    while (i < spans.size()) {
        std::vector<size_t> cl;
        cl.push_back(i);
        double curStart = spans[i].start;
        double curEnd = spans[i].end;
        size_t j = i + 1;
        while (j < spans.size()) {
            const bool alignedStart = std::fabs(spans[j].start - curStart) <= kAlignTolSec;
            const bool overlaps = (spans[j].start < curEnd - 0.005);
            if (alignedStart || overlaps) {
                cl.push_back(j);
                if (spans[j].end > curEnd) curEnd = spans[j].end;
                ++j;
            } else {
                break;
            }
        }
        clusters.push_back(std::move(cl));
        i = j;
    }

    // 检查是否真正需要修改任意 I_GROUPID（无变化时零写入、零撤销污染）
    bool anyChangeNeeded = false;
    int nextGid = FindMaxProjectGroupId(proj) + 1;
    std::vector<std::pair<MediaItem*, int>> pendingUpdates;

    for (const auto& cl : clusters) {
        if (cl.size() < 2) continue;
        // 仅跨 >= 2 条轨道的簇需要多轨联动
        std::unordered_set<MediaTrack*> clTracks;
        int chosenGid = 0;
        bool allSameNonZero = true;
        for (size_t idx : cl) {
            clTracks.insert(spans[idx].track);
            if (spans[idx].groupId > 0 && chosenGid == 0) chosenGid = spans[idx].groupId;
        }
        if (clTracks.size() < 2) continue;
        if (chosenGid <= 0) {
            chosenGid = nextGid++;
            allSameNonZero = false;
        } else {
            for (size_t idx : cl) {
                if (spans[idx].groupId != chosenGid) {
                    allSameNonZero = false;
                    break;
                }
            }
        }
        if (allSameNonZero) continue;
        anyChangeNeeded = true;
        for (size_t idx : cl) {
            if (spans[idx].groupId != chosenGid) {
                pendingUpdates.emplace_back(spans[idx].item, chosenGid);
            }
        }
    }

    if (!anyChangeNeeded) return false;

    g_mt.inFolderSync = true;
    EnsureNativeGroupingEnabled(proj);
    auto apply = [&]() {
        for (const auto& [it, gid] : pendingUpdates) {
            SetMediaItemInfo_Value(it, "I_GROUPID", static_cast<double>(gid));
        }
        if (UpdateArrange) UpdateArrange();
    };
    if (createUndo) {
        ScopedUndoBlock undo("同步文件夹多轨分组", proj);
        apply();
    } else {
        apply();
    }
    g_mt.inFolderSync = false;
    return true;
}

void ToggleFolderGroupEditOnSelectedTrack(MediaTrack* explicitTrack = nullptr) {
    ReaProject* proj = EnumProjects ? EnumProjects(-1, nullptr, 0) : nullptr;
    MediaTrack* selTr = explicitTrack;
    if (!selTr) {
        selTr = (CountSelectedTracks && GetSelectedTrack && CountSelectedTracks(proj) > 0)
                    ? GetSelectedTrack(proj, 0)
                    : ProjectContext::Snapshot().activeTrack;
    }
    MediaTrack* folder = FindTargetFolderTrack(selTr);
    if (!folder) return;

    const bool nextOn = !IsFolderGroupEnabled(folder);
    ScopedUndoBlock undo(nextOn ? "启用文件夹分组联动编辑" : "关闭文件夹分组联动编辑", proj);
    SetFolderGroupEnabledTag(folder, nextOn);
    if (nextOn) {
        SyncFolderItemGroups(proj, folder, false);
    } else if (CountTrackMediaItems && GetTrackMediaItem && SetMediaItemInfo_Value) {
        const auto children = CollectFolderDescendants(proj, folder);
        for (MediaTrack* tr : children) {
            const int ic = CountTrackMediaItems(tr);
            for (int ii = 0; ii < ic; ++ii) {
                if (MediaItem* it = GetTrackMediaItem(tr, ii)) {
                    SetMediaItemInfo_Value(it, "I_GROUPID", 0.0);
                }
            }
        }
        if (UpdateArrange) UpdateArrange();
    }
}

bool TryHandleFolderGroupSplit(ReaProject* proj, int command) {
    if (!CountSelectedMediaItems || !GetSelectedMediaItem || !GetMediaItem_Track ||
        !SplitMediaItem || !GetMediaItemInfo_Value || !SetMediaItemInfo_Value) {
        return false;
    }
    const int selCnt = CountSelectedMediaItems(proj);
    if (selCnt <= 0) return false;

    std::vector<MediaTrack*> activeFolders;
    for (int i = 0; i < selCnt; ++i) {
        MediaItem* it = GetSelectedMediaItem(proj, i);
        MediaTrack* tr = it ? GetMediaItem_Track(it) : nullptr;
        MediaTrack* cur = tr;
        for (int d = 0; d < 16 && cur; ++d) {
            if (IsFolderGroupEnabled(cur)) {
                if (std::find(activeFolders.begin(), activeFolders.end(), cur) == activeFolders.end()) {
                    activeFolders.push_back(cur);
                }
                break;
            }
            cur = GetParentTrack ? GetParentTrack(cur) : nullptr;
        }
    }
    if (activeFolders.empty()) return false;

    double splitSec = GetCursorPositionEx ? GetCursorPositionEx(proj) : 0.0;
    if (command == kMainCmdSplitAtCursor && GetPlayStateEx && GetPlayPositionEx) {
        const int ps = GetPlayStateEx(proj);
        if ((ps & 1) != 0) splitSec = GetPlayPositionEx(proj);
    }

    // 收集受影响文件夹中跨越 splitSec 的所有子轨片段
    struct SplitTarget {
        MediaTrack* folder = nullptr;
        MediaItem* item = nullptr;
    };
    std::vector<SplitTarget> targets;
    std::unordered_set<MediaItem*> seen;
    for (MediaTrack* f : activeFolders) {
        for (MediaTrack* tr : CollectFolderDescendants(proj, f)) {
            const int ic = CountTrackMediaItems ? CountTrackMediaItems(tr) : 0;
            for (int ii = 0; ii < ic; ++ii) {
                MediaItem* it = GetTrackMediaItem(tr, ii);
                if (!it || seen.count(it) > 0) continue;
                const double pos = GetMediaItemInfo_Value(it, "D_POSITION");
                const double len = GetMediaItemInfo_Value(it, "D_LENGTH");
                if (pos + 0.002 < splitSec && pos + len - 0.002 > splitSec) {
                    targets.push_back(SplitTarget{f, it});
                    seen.insert(it);
                }
            }
        }
    }
    if (targets.size() < 2) return false;

    g_mt.inFolderSync = true;
    EnsureNativeGroupingEnabled(proj);
    ScopedUndoBlock undo("文件夹分组联动剪断", proj);
    int nextGid = FindMaxProjectGroupId(proj) + 1;
    std::unordered_map<MediaTrack*, std::pair<int, int>> folderNewGids;
    for (MediaTrack* f : activeFolders) {
        folderNewGids[f] = {nextGid, nextGid + 1};
        nextGid += 2;
    }

    for (const auto& t : targets) {
        if (MediaItem* rightHalf = SplitMediaItem(t.item, splitSec)) {
            const auto [lGid, rGid] = folderNewGids[t.folder];
            SetMediaItemInfo_Value(t.item, "I_GROUPID", static_cast<double>(lGid));
            SetMediaItemInfo_Value(rightHalf, "I_GROUPID", static_cast<double>(rGid));
            if (command == kMainCmdSplitAtCursor && SetMediaItemSelected) {
                SetMediaItemSelected(t.item, false);
                SetMediaItemSelected(rightHalf, true);
            }
        }
    }
    if (UpdateArrange) UpdateArrange();
    g_mt.inFolderSync = false;
    return true;
}

void MaintainAllEnabledFolders(ReaProject* proj) {
    if (!CountTracks || !GetTrack || g_mt.inFolderSync) return;
    const int tc = CountTracks(proj);
    for (int ti = 0; ti < tc; ++ti) {
        MediaTrack* tr = GetTrack(proj, ti);
        if (tr && IsFolderGroupEnabled(tr)) {
            SyncFolderItemGroups(proj, tr, false);
        }
    }
}

// ============================================================================
// 2. TCP 右键菜单原生注入（仅在文件夹或子轨显示，与 chord-track 链式共存）
// ============================================================================
BOOL WINAPI Hook_FolderGroupTcpMenu(
    HMENU hMenu, UINT uFlags, int x, int y, int nReserved, HWND hWnd, const RECT* prcRect) {
    ScopedHookCall guard(g_folderTcpMenuHook);
    auto orig = g_folderTcpMenuHook.Next<TrackPopupMenuFn>();
    if (!orig) return FALSE;

    if (!guard.ShouldRun() || !g_mt.enabled.load(std::memory_order_acquire) || !hMenu || !hWnd || g_mt.cmdToggleFolderGroup <= 0) {
        return orig(hMenu, uFlags, x, y, nReserved, hWnd, prcRect);
    }

    HWND mainHwnd = ReaperBridge::MainHwnd();
    if (!mainHwnd || (hWnd != mainHwnd && GetAncestor(hWnd, GA_ROOT) != mainHwnd)) {
        return orig(hMenu, uFlags, x, y, nReserved, hWnd, prcRect);
    }

    const bool hasInsertTrack = (GetMenuState(hMenu, 40001, MF_BYCOMMAND) != static_cast<UINT>(-1));
    const bool hasTrackOps = (GetMenuState(hMenu, 40005, MF_BYCOMMAND) != static_cast<UINT>(-1)) ||
                             (GetMenuState(hMenu, 40062, MF_BYCOMMAND) != static_cast<UINT>(-1));
    if (!hasInsertTrack && !hasTrackOps) {
        return orig(hMenu, uFlags, x, y, nReserved, hWnd, prcRect);
    }

    ReaProject* proj = EnumProjects ? EnumProjects(-1, nullptr, 0) : nullptr;
    MediaTrack* hitTr = GetTrackFromPoint ? GetTrackFromPoint(x, y, nullptr) : nullptr;
    MediaTrack* selTr = hitTr ? hitTr
                              : ((CountSelectedTracks && GetSelectedTrack && CountSelectedTracks(proj) > 0)
                                     ? GetSelectedTrack(proj, 0)
                                     : nullptr);
    MediaTrack* folder = FindTargetFolderTrack(selTr);
    if (!folder) {
        return orig(hMenu, uFlags, x, y, nReserved, hWnd, prcRect);
    }

    if (GetMenuState(hMenu, static_cast<UINT>(g_mt.cmdToggleFolderGroup), MF_BYCOMMAND) == static_cast<UINT>(-1)) {
        UINT insertPos = 0;
        const int itemCnt = GetMenuItemCount(hMenu);
        for (int i = 0; i < itemCnt; ++i) {
            if (GetMenuItemID(hMenu, i) == 40001) {
                insertPos = static_cast<UINT>(i + 1);
                break;
            }
        }
        const UINT checked = IsFolderGroupEnabled(folder) ? MF_CHECKED : 0;
        InsertMenuW(hMenu, insertPos, MF_BYPOSITION | MF_STRING | checked,
                    static_cast<UINT_PTR>(g_mt.cmdToggleFolderGroup), L"🔗  文件夹分组联动编辑");
        NativeUi::PreparePopup(hWnd, hMenu);
    }

    const BOOL ret = orig(hMenu, uFlags, x, y, nReserved, hWnd, prcRect);
    if ((uFlags & TPM_RETURNCMD) != 0 && static_cast<int>(ret) == g_mt.cmdToggleFolderGroup) {
        ToggleFolderGroupEditOnSelectedTrack(folder);
        return 0;
    }
    return ret;
}

// ============================================================================
// 3. Cubase 钢琴卷帘多轨共编：多选打开 / 点音符切轨 / 切轨循环 / 独奏打开轨
// ============================================================================
std::vector<MediaItem*> CollectSelectedMidiItems(ReaProject* proj) {
    std::vector<MediaItem*> out;
    if (!CountSelectedMediaItems || !GetSelectedMediaItem || !GetActiveTake || !TakeIsMIDI) return out;
    const int n = CountSelectedMediaItems(proj);
    out.reserve(static_cast<size_t>((std::max)(0, n)));
    for (int i = 0; i < n; ++i) {
        MediaItem* it = GetSelectedMediaItem(proj, i);
        if (!it) continue;
        MediaItem_Take* tk = GetActiveTake(it);
        if (!tk || !TakeIsMIDI(tk)) continue;
        out.push_back(it);
    }
    return out;
}

void ApplyCubaseMultiOpen(const std::vector<MediaItem*>& selectedMidiItems) {
    if (!g_mt.enabled.load() || selectedMidiItems.empty()) return;
    if (ValidatePtr2 && std::any_of(selectedMidiItems.begin(), selectedMidiItems.end(),
        [](auto* item) { return !ValidatePtr2(nullptr, item, "MediaItem*"); })) {
        MidiEditorContext::SetExplicitMultiItemSession(false);
        return;
    }
    HWND ed = MIDIEditor_GetActive ? MIDIEditor_GetActive() : MidiEditorContext::ActiveEditorHwnd();
    if (!ed || !IsWindow(ed)) return;

    // 尊重乐谱模式，绝不干扰 score-sync 乐谱视图
    const MidiEditorSnapshot ms = MidiEditorContext::Snapshot();
    if (ms.mode == MidiViewMode::Notation) return;

    if (selectedMidiItems.size() >= 2) {
        // Cubase 核心逻辑：框选多轨打开钢琴卷帘 -> 仅显示所选多轨，并在共编模式下全部立即可编辑
        MidiEditorContext::SetExplicitMultiItemSession(true);
        MidiEditorContext::SyncVisibleItems(ed, selectedMidiItems);
        if (!MidiEditorContext::IsActiveItemOnlyFocus()) {
            MidiEditorContext::UnlockAllVisibleEditable(ed);
        } else {
            MidiEditorContext::LockOtherTracksReadOnly(ed, true);
        }
    } else {
        MidiEditorContext::SetExplicitMultiItemSession(false);
        if (!MidiEditorContext::IsGhostNotesEnabled()) {
            MidiEditorContext::SyncVisibleItems(ed, selectedMidiItems);
        }
    }
}

void OpenSelectedItemsInCubaseCoEdit() {
    ReaProject* proj = EnumProjects ? EnumProjects(-1, nullptr, 0) : nullptr;
    const auto items = CollectSelectedMidiItems(proj);
    if (items.empty()) return;
    if (Main_OnCommandEx) {
        Main_OnCommandEx(kMainCmdOpenInMidiEditor, 0, proj);
    }
    MidiEditorContext::RefreshNow();
    ApplyCubaseMultiOpen(items);
}

void CycleVisiblePartInEditor(int delta) {
    HWND ed = MidiEditorContext::ActiveEditorHwnd();
    if (!ed || !IsWindow(ed) || !MIDIEditor_EnumTakes || !GetMediaItemTake_Track || !GetMediaItemTake_Item) return;

    ReaProject* proj = EnumProjects ? EnumProjects(-1, nullptr, 0) : nullptr;
    const MidiEditorSnapshot ms = MidiEditorContext::Snapshot();
    if (ms.mode != MidiViewMode::PianoRoll && ms.mode != MidiViewMode::NamedNotes) return;

    struct PartCandidate {
        int trackOrder = 0;
        MediaTrack* track = nullptr;
        MediaItem* item = nullptr;
    };
    std::vector<PartCandidate> parts;
    std::unordered_set<MediaTrack*> seen;
    const double curSec = GetCursorPositionEx ? GetCursorPositionEx(proj) : 0.0;

    for (int i = 0; i < 256; ++i) {
        MediaItem_Take* tk = MIDIEditor_EnumTakes(ed, i, false);
        if (!tk) break;
        MediaTrack* tr = GetMediaItemTake_Track(tk);
        MediaItem* it = GetMediaItemTake_Item(tk);
        if (!tr || !it) continue;
        if (seen.count(tr) > 0) {
            // 同轨多片段优先选离光标最近的一个
            for (auto& pc : parts) {
                if (pc.track != tr) continue;
                const double pOld = GetMediaItemInfo_Value ? GetMediaItemInfo_Value(pc.item, "D_POSITION") : 0.0;
                const double lOld = GetMediaItemInfo_Value ? GetMediaItemInfo_Value(pc.item, "D_LENGTH") : 0.0;
                const double pNew = GetMediaItemInfo_Value ? GetMediaItemInfo_Value(it, "D_POSITION") : 0.0;
                const double lNew = GetMediaItemInfo_Value ? GetMediaItemInfo_Value(it, "D_LENGTH") : 0.0;
                const double dOld = (curSec < pOld) ? (pOld - curSec) : (curSec > pOld + lOld ? curSec - (pOld + lOld) : 0.0);
                const double dNew = (curSec < pNew) ? (pNew - curSec) : (curSec > pNew + lNew ? curSec - (pNew + lNew) : 0.0);
                if (dNew < dOld) pc.item = it;
            }
            continue;
        }
        seen.insert(tr);
        parts.push_back(PartCandidate{TrackIndexInProject(proj, tr), tr, it});
    }
    if (parts.size() < 2) return;

    std::sort(parts.begin(), parts.end(), [](const PartCandidate& a, const PartCandidate& b) {
        return a.trackOrder < b.trackOrder;
    });

    int curIdx = 0;
    for (size_t i = 0; i < parts.size(); ++i) {
        if (parts[i].track == ms.activeTrack) {
            curIdx = static_cast<int>(i);
            break;
        }
    }
    const int n = static_cast<int>(parts.size());
    const int nextIdx = ((curIdx + delta) % n + n) % n;
    MidiEditorContext::ActivateItemInEditor(ed, parts[static_cast<size_t>(nextIdx)].item,
                                            !MidiEditorContext::IsActiveItemOnlyFocus());
    if (IsWindow(ed)) SetFocus(ed);
}

void RestoreSoloEditorState() {
    if (!g_mt.soloEditorActive) return;
    g_mt.soloEditorActive = false;
    ReaProject* proj = g_mt.soloProject;
    g_mt.soloProject = nullptr;
    if ((proj && !ValidatePtr2(nullptr, proj, "ReaProject*")) ||
        !CountTracks || !GetTrack || !SetMediaTrackInfo_Value) {
        g_mt.savedSoloStates.clear();
        return;
    }
    ScopedUndoBlock undo("RMF：恢复独奏状态", proj);
    const int tc = CountTracks(proj);
    for (int ti = 0; ti < tc; ++ti) {
        MediaTrack* tr = GetTrack(proj, ti);
        if (!tr) continue;
        auto it = g_mt.savedSoloStates.find(tr);
        if (it != g_mt.savedSoloStates.end()) SetMediaTrackInfo_Value(tr, "I_SOLO", it->second);
    }
    g_mt.savedSoloStates.clear();
}

void ApplySoloEditorTargets() {
    if (!g_mt.soloEditorActive) return;
    HWND ed = MidiEditorContext::ActiveEditorHwnd();
    if (!ed || !IsWindow(ed)) {
        RestoreSoloEditorState();
        return;
    }
    if (!CountTracks || !GetTrack || !SetMediaTrackInfo_Value) return;

    std::unordered_set<MediaTrack*> targetTracks;
    const MidiEditorSnapshot ms = MidiEditorContext::Snapshot();
    if (MidiEditorContext::IsActiveItemOnlyFocus() && ms.activeTrack) {
        targetTracks.insert(ms.activeTrack);
    } else if (MIDIEditor_EnumTakes && GetMediaItemTake_Track) {
        for (int i = 0; i < 256; ++i) {
            MediaItem_Take* tk = MIDIEditor_EnumTakes(ed, i, false);
            if (!tk) break;
            if (MediaTrack* tr = GetMediaItemTake_Track(tk)) targetTracks.insert(tr);
        }
    }
    if (ms.activeTrack) targetTracks.insert(ms.activeTrack);
    if (targetTracks.empty()) return;

    ReaProject* proj = EnumProjects ? EnumProjects(-1, nullptr, 0) : nullptr;
    if (proj != g_mt.soloProject) return;
    ScopedUndoBlock undo("RMF：独奏编辑器轨道", proj);
    const int tc = CountTracks(proj);
    for (int ti = 0; ti < tc; ++ti) {
        MediaTrack* tr = GetTrack(proj, ti);
        if (!tr) continue;
        if (!g_mt.savedSoloStates.contains(tr) && GetMediaTrackInfo_Value)
            g_mt.savedSoloStates.emplace(tr, GetMediaTrackInfo_Value(tr, "I_SOLO"));
        SetMediaTrackInfo_Value(tr, "I_SOLO", targetTracks.count(tr) > 0 ? 2.0 : 0.0);
    }
}

void ToggleSoloEditor() {
    if (g_mt.soloEditorActive) {
        RestoreSoloEditorState();
        return;
    }
    HWND ed = MidiEditorContext::ActiveEditorHwnd();
    if (!ed || !IsWindow(ed) || !CountTracks || !GetTrack || !GetMediaTrackInfo_Value) return;

    ReaProject* proj = EnumProjects ? EnumProjects(-1, nullptr, 0) : nullptr;
    g_mt.soloProject = proj;
    g_mt.savedSoloStates.clear();
    const int tc = CountTracks(proj);
    for (int ti = 0; ti < tc; ++ti) {
        if (MediaTrack* tr = GetTrack(proj, ti)) {
            g_mt.savedSoloStates[tr] = GetMediaTrackInfo_Value(tr, "I_SOLO");
        }
    }
    g_mt.soloEditorActive = true;
    ApplySoloEditorTargets();
}

// 点击另一条可编辑轨的音符（鼠标释放后）自动切换为 Active Part + 同步主轨选中
void FollowNoteSelection(const ProjectSnapshot& project) {
    if (!g_mt.clickNoteSwitchesPart || MidiEditorContext::IsActiveItemOnlyFocus() || MidiEditorContext::IsInInternalSync()) {
        return;
    }

    const MidiEditorSnapshot ms = MidiEditorContext::Snapshot();
    if (!ms.editorHwnd || !IsWindow(ms.editorHwnd) || ms.mode != MidiViewMode::PianoRoll) {
        g_mt.lastPromotedTake = nullptr;
        return;
    }
    if (!MIDI_EnumSelNotes || !GetMediaItemTake_Item) return;

    MediaItem_Take* soleSelectedTake = nullptr;
    int soleFirstNote = -1;
    int selectedTakeCount = 0;
    if (ms.editableTakeCount < 2) {
        g_mt.lastPromotedTake = nullptr;
        return;
    }
    if (ms.projectVersion != project.version || !ProjectContext::IsCurrent(project)) return;
    for (MediaItem_Take* tk : MidiEditorContext::EditableTakes()) {
        const int firstSel = MIDI_EnumSelNotes(tk, -1);
        if (firstSel >= 0) {
            ++selectedTakeCount;
            if (selectedTakeCount == 1) {
                soleSelectedTake = tk;
                soleFirstNote = firstSel;
            } else {
                // 多选结束后重新单选同一音符时，应允许再次激活。
                g_mt.lastPromotedTake = nullptr;
                return;
            }
        }
    }

    if (selectedTakeCount == 0 || soleSelectedTake == ms.activeTake) {
        g_mt.lastPromotedTake = nullptr;
        g_mt.lastPromotedFirstNote = -1;
        g_mt.lastPromotedSelCount = -1;
        return;
    }

    if (soleSelectedTake && soleSelectedTake != ms.activeTake) {
        int selCnt = 0;
        for (int ni = soleFirstNote; ni >= 0 && selCnt < 64; ni = MIDI_EnumSelNotes(soleSelectedTake, ni)) {
            ++selCnt;
        }
        if (soleSelectedTake == g_mt.lastPromotedTake &&
            soleFirstNote == g_mt.lastPromotedFirstNote &&
            selCnt == g_mt.lastPromotedSelCount) {
            return;
        }
        if (MediaItem* targetItem = GetMediaItemTake_Item(soleSelectedTake)) {
            ScopedUndoBlock undo("RMF：跟随选中音符切换片段", project.project);
            if (MidiEditorContext::ActivateItemInEditor(ms.editorHwnd, targetItem, true)) {
                g_mt.lastPromotedTake = soleSelectedTake;
                g_mt.lastPromotedFirstNote = soleFirstNote;
                g_mt.lastPromotedSelCount = selCnt;
                g_mt.lastSyncedEditorTrack = MidiEditorContext::Snapshot().activeTrack;
            }
        }
    }
}

// 编排视图点选片段自动跟随选中对应轨道（不影响直接点击 TCP/MCP 选轨）
void FollowArrangeItemSelection(const ProjectSnapshot& project) {
    if (!g_mt.itemAutoSelectTrack || g_mt.inOwnTrackSync || g_mt.inFolderSync || MidiEditorContext::IsInInternalSync()) {
        return;
    }
    if (!GetMediaItem_Track || !CountSelectedTracks || !GetSelectedTrack) return;
    if (g_mt.arrangeSelInitialized && project.itemSelectionVersion == g_mt.lastItemSelectionVersion) return;
    ReaProject* proj = project.project;
    const bool initialize = !g_mt.arrangeSelInitialized || proj != g_mt.lastArrangeProj;
    g_mt.arrangeSelInitialized = true;
    g_mt.lastArrangeProj = proj;
    g_mt.lastItemSelectionVersion = project.itemSelectionVersion;
    if (initialize) return;

    std::vector<MediaTrack*> owningTracks;
    std::unordered_set<MediaTrack*> want;
    for (MediaItem* item : ProjectContext::SelectedItems()) {
        if (auto* tr = GetMediaItem_Track(item); tr && want.insert(tr).second) owningTracks.push_back(tr);
    }
    if (owningTracks.empty()) return;
    const auto current = ProjectContext::SelectedTracks(proj);
    if (current.size() == want.size() &&
        std::all_of(current.begin(), current.end(), [&](auto* tr) { return want.contains(tr); })) return;

    g_mt.inOwnTrackSync = true;
    {
        ScopedUndoBlock undo("RMF：跟随片段选择轨道", proj);
        if (owningTracks.size() == 1 && SetOnlyTrackSelected) {
            SetOnlyTrackSelected(owningTracks.front());
        } else if (SetTrackSelected) {
            for (auto* tr : current) {
                if (!want.contains(tr)) SetTrackSelected(tr, false);
            }
            for (auto* tr : owningTracks) SetTrackSelected(tr, true);
        }
    }
    g_mt.inOwnTrackSync = false;
}

bool OnPreCommand2(KbdSectionInfo* sec, int command, int /*val*/, int /*val2*/, int /*relmode*/, HWND /*hwnd*/) {
    if (!g_mt.enabled.load(std::memory_order_acquire) || MidiEditorContext::IsInInternalSync()) return false;
    const int secId = sec ? sec->uniqueID : 0;
    if (secId != 0) return false;

    ReaProject* proj = EnumProjects ? EnumProjects(-1, nullptr, 0) : nullptr;
    if (command == kMainCmdOpenInMidiEditor && g_mt.autoScopeOnMultiOpen) {
        auto items = CollectSelectedMidiItems(proj);
        bool anyScore = false;
        for (MediaItem* it : items) {
            if (GetMediaItem_Track && IsScoreImportedTrack(GetMediaItem_Track(it))) {
                anyScore = true;
                break;
            }
        }
        if (!anyScore && !items.empty()) {
            g_mt.pendingMultiOpenItems = std::move(items);
            g_mt.pendingMultiOpenMs = GetTickCount64();
        } else {
            g_mt.pendingMultiOpenItems.clear();
        }
        return false;
    }

    if (command == kMainCmdSplitAtCursor || command == kMainCmdSplitAtEditNoSel) {
        return TryHandleFolderGroupSplit(proj, command);
    }
    return false;
}

void OnPostCommand2(
    KbdSectionInfo* sec,
    int command,
    int /*val*/,
    int /*valhw*/,
    int /*relmode*/,
    HWND /*hwnd*/,
    ReaProject* /*proj*/) {
    if (!g_mt.enabled.load(std::memory_order_acquire) || MidiEditorContext::IsInInternalSync()) return;
    const int secId = sec ? sec->uniqueID : 0;
    if (secId == 0 && command == kMainCmdOpenInMidiEditor && !g_mt.pendingMultiOpenItems.empty()) {
        auto items = std::move(g_mt.pendingMultiOpenItems);
        g_mt.pendingMultiOpenItems.clear();
        if (GetTickCount64() - g_mt.pendingMultiOpenMs <= 1200ULL) {
            MidiEditorContext::SetExplicitMultiItemSession(items.size() >= 2);
            ReaperBridge::PostUiTask([items = std::move(items)]() {
                MidiEditorContext::RefreshNow();
                ApplyCubaseMultiOpen(items);
            });
        }
    }
}

void InstallFolderMenu() {
    if (HMODULE user32 = GetModuleHandleW(L"user32.dll")) {
        if (void* tpmAddr = reinterpret_cast<void*>(GetProcAddress(user32, "TrackPopupMenu"))) {
            if (HookRegistry::RegisterHook(
                    "cubase-multitrack", "TrackPopupMenu_FolderGroup", tpmAddr,
                    reinterpret_cast<void*>(&Hook_FolderGroupTcpMenu),
                    g_folderTcpMenuHook, HookPolicy::Chainable, false)) {
                HookRegistry::EnableModHooksBatched("cubase-multitrack");
            }
        }
    }
}

void QueueArrangeSelection() {
    if (!g_mt.enabled.load() || !g_mt.itemAutoSelectTrack || g_mt.arrangeTask) return;
    g_mt.arrangeTask = ReaperBridge::ScheduleUiTask(1, [] {
        g_mt.arrangeTask = 0;
        if (!g_mt.enabled.load() || !g_mt.itemAutoSelectTrack) return;
        const auto project = ProjectContext::Snapshot();
        if ((GetAsyncKeyState(VK_LBUTTON) & 0x8000) || MidiEditorContext::IsInInternalSync() ||
            !ProjectContext::IsCurrent(project)) {
            QueueArrangeSelection();
            return;
        }
        FollowArrangeItemSelection(project);
    });
}

void QueueFolderSync() {
    if (!g_mt.enabled.load() || g_mt.folderTask) return;
    g_mt.folderTask = ReaperBridge::ScheduleUiTask(100, [] {
        g_mt.folderTask = 0;
        const auto project = ProjectContext::Snapshot();
        if (g_mt.enabled.load() && ProjectContext::IsCurrent(project)) MaintainAllEnabledFolders(project.project);
    });
}

void CancelSelectionTasks() {
    ReaperBridge::RemoveTimerCallback(g_mt.folderTask);
    ReaperBridge::RemoveTimerCallback(g_mt.arrangeTask);
    ReaperBridge::RemoveTimerCallback(g_mt.trackTask);
    g_mt.folderTask = g_mt.arrangeTask = g_mt.trackTask = 0;
    g_mt.pendingMultiOpenItems.clear();
    g_mt.lastPromotedTake = nullptr;
    g_mt.lastSyncedEditorTrack = nullptr;
}

class CubaseMultiTrackMod final : public IMod {
public:
    const char* Id() const noexcept override { return "cubase-multitrack"; }
    const char* DisplayName() const noexcept override { return "Cubase 多轨编辑"; }
    ModDomain Domain() const noexcept override { return ModDomain::Workflow; }
    int Priority() const noexcept override { return 31; }

    ModActivationResult Activate(const ModContext& /*ctx*/) override {
        ModActivationResult res{};
        int actions = 0;
        hookTask_ = ReaperBridge::ScheduleUiTask(950, InstallFolderMenu);

        g_mt.clickNoteSwitchesPart = StateStore::GetBool("cmt_click_note_switches_part", true);
        g_mt.syncMainTrackOnPartSwitch = StateStore::GetBool("cmt_sync_main_track", true);
        g_mt.itemAutoSelectTrack = StateStore::GetBool("cmt_item_auto_select_track", true);
        g_mt.autoScopeOnMultiOpen = StateStore::GetBool("cmt_auto_scope_multi_open", true);

        auto regDual = [&](const char* id, const char* desc, std::function<void()> cb,
                           const char* menuLbl, std::function<int()> toggleFn = nullptr) {
            if (CommandRegistry::Register(Domain(), id, desc, cb, menuLbl, "🎛️  多轨编辑", 0, toggleFn) > 0) {
                ++actions;
            }
            std::string midiId = std::string(id) + "_MIDI";
            if (CommandRegistry::Register(Domain(), midiId, desc, std::move(cb), {}, {}, kMidiSectionId, std::move(toggleFn)) > 0) {
                ++actions;
            }
        };

        regDual(
            "RMF_CMT_TOGGLE_ACTIVE_ONLY",
            "RMF：切换仅编辑活动轨 / 多轨共编",
            []() { MidiEditorContext::SetActiveItemOnlyFocus(!MidiEditorContext::IsActiveItemOnlyFocus(), true); },
            "🎯  仅编辑活动轨",
            []() -> int { return MidiEditorContext::IsActiveItemOnlyFocus() ? 1 : 0; });

        regDual(
            "RMF_CMT_NEXT_PART",
            "RMF：钢琴卷帘切换下一可见轨",
            []() { CycleVisiblePartInEditor(+1); },
            "⬇️  下一可见轨");

        regDual(
            "RMF_CMT_PREV_PART",
            "RMF：钢琴卷帘切换上一可见轨",
            []() { CycleVisiblePartInEditor(-1); },
            "⬆️  上一可见轨");

        regDual(
            "RMF_CMT_SOLO_EDITOR",
            "RMF：独奏卷帘打开的轨道",
            []() { ToggleSoloEditor(); },
            "🎧  独奏卷帘打开轨",
            []() -> int { return g_mt.soloEditorActive ? 1 : 0; });

        if (CommandRegistry::Register(
                Domain(),
                "RMF_CMT_OPEN_SELECTED_MULTI",
                "RMF：多轨共编打开选中 MIDI 片段",
                []() { OpenSelectedItemsInCubaseCoEdit(); },
                "🎹  多轨共编打开选中片段",
                "🎛️  多轨编辑") > 0) {
            ++actions;
        }

        if (CommandRegistry::Register(
                Domain(),
                "RMF_CMT_CLICK_NOTE_SWITCH",
                "RMF：点击他轨音符自动切活动轨",
                []() {
                    g_mt.clickNoteSwitchesPart = !g_mt.clickNoteSwitchesPart;
                    StateStore::SetBool("cmt_click_note_switches_part", g_mt.clickNoteSwitchesPart, true);
                },
                "🖱️  点音符自动切活动轨",
                "🎛️  多轨编辑",
                0,
                []() -> int { return g_mt.clickNoteSwitchesPart ? 1 : 0; }) > 0) {
            ++actions;
        }

        if (CommandRegistry::Register(
                Domain(),
                "RMF_CMT_ITEM_AUTO_TRACK",
                "RMF：编排视图点选片段跟随选轨",
                []() {
                    g_mt.itemAutoSelectTrack = !g_mt.itemAutoSelectTrack;
                    StateStore::SetBool("cmt_item_auto_select_track", g_mt.itemAutoSelectTrack, true);
                    if (g_mt.itemAutoSelectTrack) QueueArrangeSelection();
                },
                "📍  点选片段跟随选轨",
                "🎛️  多轨编辑",
                0,
                []() -> int { return g_mt.itemAutoSelectTrack ? 1 : 0; }) > 0) {
            ++actions;
        }

        g_mt.cmdToggleFolderGroup = CommandRegistry::Register(
            Domain(),
            "RMF_CMT_TOGGLE_FOLDER_GROUP",
            "RMF：开关文件夹分组联动编辑",
            []() { ToggleFolderGroupEditOnSelectedTrack(); },
            "🔗  文件夹分组联动编辑",
            "🎛️  多轨编辑",
            0,
            []() -> int {
                ReaProject* proj = EnumProjects ? EnumProjects(-1, nullptr, 0) : nullptr;
                MediaTrack* selTr = (CountSelectedTracks && GetSelectedTrack && CountSelectedTracks(proj) > 0)
                                        ? GetSelectedTrack(proj, 0)
                                        : nullptr;
                MediaTrack* f = FindTargetFolderTrack(selTr);
                return (f && IsFolderGroupEnabled(f)) ? 1 : 0;
            });
        if (g_mt.cmdToggleFolderGroup > 0) ++actions;

        if (plugin_register && !g_mt.preCmdHookRegistered) {
            plugin_register("hookcommand2", reinterpret_cast<void*>(&OnPreCommand2));
            g_mt.preCmdHookRegistered = true;
        }
        if (plugin_register && !g_mt.postCmdHookRegistered) {
            plugin_register("hookpostcommand2", reinterpret_cast<void*>(&OnPostCommand2));
            g_mt.postCmdHookRegistered = true;
        }

        evMidiChanged_ = EventBus::Subscribe("midi_editor.changed", [](const EventPayload&) {
            if (!g_mt.enabled.load(std::memory_order_acquire)) return;
            const MidiEditorSnapshot ms = MidiEditorContext::Snapshot();
            if (!ms.editorHwnd) {
                g_mt.lastSyncedEditorTrack = nullptr;
                if (g_mt.soloEditorActive) {
                    ReaperBridge::PostUiTask([]() { RestoreSoloEditorState(); });
                }
                return;
            }
            if (g_mt.syncMainTrackOnPartSwitch && ms.activeTrack &&
                ms.activeTrack != g_mt.lastSyncedEditorTrack &&
                !MidiEditorContext::IsInInternalSync()) {
                // 切轨与删轨可能发生在同一帧，执行时再读当前 Take 所在轨。
                ReaperBridge::RemoveTimerCallback(g_mt.trackTask);
                g_mt.trackTask = ReaperBridge::ScheduleUiTask(1, [] {
                    g_mt.trackTask = 0;
                    const auto current = MidiEditorContext::Snapshot();
                    const auto project = ProjectContext::Snapshot();
                    if (!g_mt.enabled.load() || !current.activeTrack || current.projectVersion != project.version ||
                        MidiEditorContext::IsInInternalSync() || !ProjectContext::IsCurrent(project)) return;
                    g_mt.lastSyncedEditorTrack = current.activeTrack;
                    if (SetOnlyTrackSelected && (project.selectedTrackCount != 1 || project.activeTrack != current.activeTrack)) {
                        g_mt.inOwnTrackSync = true;
                        ScopedUndoBlock undo("RMF：跟随 MIDI 活动轨道", project.project);
                        SetOnlyTrackSelected(current.activeTrack);
                        g_mt.inOwnTrackSync = false;
                    }
                    if (g_mt.soloEditorActive) ApplySoloEditorTargets();
                });
            }
        });

        evFocusChanged_ = EventBus::Subscribe("midi_editor.focus_mode_changed", [](const EventPayload&) {
            if (g_mt.soloEditorActive) {
                ReaperBridge::PostUiTask([]() { ApplySoloEditorTargets(); });
            }
        });

        evNotes_ = EventBus::Subscribe("midi_editor.selection_invalidated", [](const EventPayload&) {
            if (g_mt.enabled.load() && g_mt.clickNoteSwitchesPart)
                FollowNoteSelection(ProjectContext::Snapshot());
        });
        evItems_ = EventBus::Subscribe("project.item_selection_changed", [](const EventPayload&) {
            QueueArrangeSelection();
        });
        evProject_ = EventBus::Subscribe("project.state_changed", [](const EventPayload& ev) {
            if (ev.GetBool("project_switched")) {
                CancelSelectionTasks();
                RestoreSoloEditorState();
                g_mt.arrangeSelInitialized = false;
            }
            QueueFolderSync();
        });
        QueueArrangeSelection();
        QueueFolderSync();

        SettingsUi::RegisterSection(SettingsSection{
            Id(),
            "Cubase 多轨编辑",
            "",
            []() { MidiEditorContext::SetActiveItemOnlyFocus(!MidiEditorContext::IsActiveItemOnlyFocus(), true); },
            "切换共编/专注",
        });

        res.status = ModHealthStatus::Active;
        res.installedHooks = 0;
        res.registeredActions = actions;
        res.detail = "Cubase multi-track co-edit, click-note part switch, solo editor & folder group editing active";
        return res;
    }

    void OnStateChanged(const StateSnapshot& state) override {
        const bool next = IsEnabledInState(state);
        const bool prev = g_mt.enabled.exchange(next, std::memory_order_acq_rel);
        if (!next) CancelSelectionTasks();
        if (!prev && next) {
            g_mt.arrangeSelInitialized = false;
            QueueArrangeSelection();
            QueueFolderSync();
        }
        if (prev && !next && g_mt.soloEditorActive) {
            ReaperBridge::PostUiTask([]() { RestoreSoloEditorState(); });
        }
    }

    void Shutdown(bool isProcessTerminating) override {
        if (!isProcessTerminating) {
            RestoreSoloEditorState();
            if (plugin_register && g_mt.preCmdHookRegistered) {
                plugin_register("-hookcommand2", reinterpret_cast<void*>(&OnPreCommand2));
                g_mt.preCmdHookRegistered = false;
            }
            if (plugin_register && g_mt.postCmdHookRegistered) {
                plugin_register("-hookpostcommand2", reinterpret_cast<void*>(&OnPostCommand2));
                g_mt.postCmdHookRegistered = false;
            }
        }
        if (evMidiChanged_) { EventBus::Unsubscribe(evMidiChanged_); evMidiChanged_ = 0; }
        if (evFocusChanged_) { EventBus::Unsubscribe(evFocusChanged_); evFocusChanged_ = 0; }
        EventBus::Unsubscribe(evNotes_);
        EventBus::Unsubscribe(evItems_);
        EventBus::Unsubscribe(evProject_);
        ReaperBridge::RemoveTimerCallback(hookTask_);
        CancelSelectionTasks();
        HookRegistry::DisableModHooks(Id(), !isProcessTerminating, 300);
    }

private:
    uint64_t hookTask_ = 0;
    EventBus::Token evNotes_ = 0, evItems_ = 0, evProject_ = 0;
    EventBus::Token evMidiChanged_ = 0;
    EventBus::Token evFocusChanged_ = 0;
};

} // namespace
} // namespace rmf::mods

RMF_REGISTER_MOD(rmf::mods::CubaseMultiTrackMod)
