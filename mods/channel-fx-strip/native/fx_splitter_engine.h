#pragma once

#include "rmf/reaper_bridge.h"

#include <string>
#include <vector>

namespace rmf::fxstrip {

enum class SplitterMode : int {
    NormalParallel = 0, // 正常（平均拆分）
    ChannelLR = 1,      // 通道拆分（L / R）
    FrequencyBands = 2, // 按频率拆分（LR4 24dB/oct 零延迟分频）
};

struct SplitterChildFx {
    int encodedFxIdx = -1; // REAPER Container 子项编码索引
    int branchIdx = 0;     // 所属分支 0..3
    std::string name;
    bool enabled = true;
};

struct SplitterInfo {
    int containerFxIdx = -1; // 顶层 FX 索引
    std::string title;
    int inJsfxIdx = -1;      // 入口分发/分频 JSFX 编码索引
    int outJsfxIdx = -1;     // 出口汇合 JSFX 编码索引

    SplitterMode mode = SplitterMode::NormalParallel;
    int splitCount = 2;      // 2..4
    double branchGainDb[4] = {0.0, 0.0, 0.0, 0.0};
    bool branchMute[4] = {false, false, false, false};
    double xoverHz[3] = {250.0, 2000.0, 6000.0};

    std::vector<SplitterChildFx> children;
};

// 确保内置极简无界面 JSFX 已安装至 <ResourceDir>/Effects/RMF/
bool EnsureSplitterJsfxInstalled();

// 在选中轨道上插入一个新的原生 FX Container 拆分器，返回顶层 FX 索引（失败返回 -1）
int InsertSplitterOnTrack(MediaTrack* track,
                          SplitterMode mode = SplitterMode::NormalParallel,
                          int splitCount = 2,
                          int insertAtPos = -1);

// 识别某个顶层 FX 是否为 RMF 拆分器容器并解析全部状态与分支子插件
bool InspectSplitterContainer(MediaTrack* track, int topFxIdx, SplitterInfo& outInfo);

// 实时控制拆分器参数（全部包裹撤销块或平滑更新）
bool SetSplitterMode(MediaTrack* track, const SplitterInfo& info, SplitterMode mode);
bool SetSplitterCount(MediaTrack* track, const SplitterInfo& info, int count);
bool SetSplitterBranchGainDb(MediaTrack* track, const SplitterInfo& info, int branchIdx, double db);
bool SetSplitterBranchMute(MediaTrack* track, const SplitterInfo& info, int branchIdx, bool muted);
bool SetSplitterCrossoverHz(MediaTrack* track, const SplitterInfo& info, int xoverIdx, double hz);

// 向指定拆分器分支插入效果器（自动配置通道 Pin 映射至对应分支立体声通道）
int AddFxToSplitterBranch(MediaTrack* track, const SplitterInfo& info, int branchIdx, const std::string& fxName);

// 将轨道上已有顶层效果器移入指定拆分器分支
bool MoveTopFxIntoSplitterBranch(MediaTrack* track, int topFxIdx, const SplitterInfo& info, int branchIdx);

// 切换/打开/删除容器内子效果器
void ToggleEncodedFxBypass(MediaTrack* track, int encodedFxIdx);
void OpenEncodedFxWindow(MediaTrack* track, int encodedFxIdx);
void DeleteEncodedFx(MediaTrack* track, int encodedFxIdx);

} // namespace rmf::fxstrip
