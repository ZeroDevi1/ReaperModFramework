#pragma once

#include "rmf/reaper_bridge.h"

#include <cstdint>
#include <string>
#include <vector>

namespace rmf::fxstrip {

enum class FxCategory : uint8_t {
    Generic = 0,
    Eq = 1,
    Compressor = 2,
    ExpanderGate = 3,
    Limiter = 4,
    Reverb = 5,
    Delay = 6,
    Saturation = 7,
    Modulation = 8,
    VocalPitch = 9,
    SplitterContainer = 10,
};

struct FxKnobSlot {
    int paramIdx = -1;
    std::string label;     // 精简显示标签（如 Threshold / Ratio / Mix）
    std::string semantic;  // 语义角色（thresh / ratio / attack / release / makeup / mix / decay / size / ...）
    uint32_t accentRgb = 0x56A8FF;
};

struct EqBandBinding {
    int bandIndex = 0;
    int bandType = 2; // 0=LP, 1=HP, 2=Peak, 3=LowShelf, 4=HighShelf, 5=Notch
    int reaEqRawType = -1;
    int freqParam = -1;
    int gainParam = -1;
    int qParam = -1;
    int usedParam = -1;
    int enableParam = -1;
    bool enableIsBypass = false;
    int shapeParam = -1;
    bool isReaEq = false;
    uint32_t colorRgb = 0x52C4FF;
};

struct FxSemanticProfile {
    std::string fxGuid;
    std::string fxName;
    std::string shortTitle;
    std::string fxIdent;
    std::string vendorTag;
    FxCategory category = FxCategory::Generic;
    bool isReaEq = false;
    bool isContainer = false;
    bool hasGainReduction = false;

    std::vector<FxKnobSlot> knobs;
    std::vector<EqBandBinding> eqBands;

    // 快速索引（用于动态/混响/延迟图形绘制与直接拖拽）
    int idxThresh = -1;
    int idxCeiling = -1;
    int idxRatio = -1;
    int idxAttack = -1;
    int idxRelease = -1;
    int idxMakeup = -1;
    int idxRange = -1;
    int idxMix = -1;
    int idxDecay = -1;
    int idxSize = -1;
    int idxDamping = -1;
    int idxPreDelay = -1;
    int idxFeedback = -1;
    int idxTime = -1;
};

// 分析轨道上第 fxIdx 个插件的语义画像（按 GUID 缓存，热路径 O(1)）
const FxSemanticProfile& AnalyzeTrackFxCached(MediaTrack* track, int fxIdx);
void InvalidateProfileCache();

// 钉选/重置用户自定义参数映射（持久化至 StateStore）
bool PinLastTouchedParamToFx(MediaTrack* track, int fxIdx);
void ClearPinnedParamsForFx(MediaTrack* track, int fxIdx);

// 辅助：格式化参数当前显示文本、提取数值、计算分类标签
std::string FormatFxParamValue(MediaTrack* track, int fxIdx, int paramIdx);
double ParseLeadingNumber(const std::string& formatted, double fallback = 0.0) noexcept;
const char* CategoryBadgeText(FxCategory cat) noexcept;
uint32_t CategoryAccentRgb(FxCategory cat) noexcept;

// 读取实时增益衰减（dB，<= 0；若插件不支持则返回 0）
double QueryFxGainReductionDb(MediaTrack* track, int fxIdx) noexcept;

} // namespace rmf::fxstrip
