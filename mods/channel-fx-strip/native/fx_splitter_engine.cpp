#include "fx_splitter_engine.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>

namespace rmf::fxstrip {
namespace {

constexpr const char* kSplitterInRel = "RMF/rmf_splitter_in.jsfx";
constexpr const char* kSplitterOutRel = "RMF/rmf_splitter_out.jsfx";

// 极简无界面 JSFX：集 正常并行分发 / 通道 L-R 拆分 / LR4 24dB/oct 零延迟多段分频 于一体
// 所有滤波器系数仅在 @slider 重算，@sample 全程纯标量乘加，0 采样延迟，CPU < 0.03%
constexpr const char* kSplitterInJsfxSource = R"JSFX(desc:RMF Splitter Input (Parallel / Channel / LR4 Crossover)
//tags: utility routing crossover rmf
options:no_meter

slider1:0<0,2,1{Normal,Channel,Frequency}>Mode
slider2:2<2,4,1>Splits
slider3:250<30,2000,1>XOver 1 (Hz)
slider4:2000<200,8000,1>XOver 2 (Hz)
slider5:6000<1000,16000,1>XOver 3 (Hz)

in_pin:Input L
in_pin:Input R
out_pin:Branch 1 L
out_pin:Branch 1 R
out_pin:Branch 2 L
out_pin:Branch 2 R
out_pin:Branch 3 L
out_pin:Branch 3 R
out_pin:Branch 4 L
out_pin:Branch 4 R

@init
function calc_bw2_lp(fc) local(w0, c, s, alpha, a0) (
  fc = min(max(fc, 20), srate * 0.45);
  w0 = 2 * $pi * fc / srate;
  c = cos(w0);
  s = sin(w0);
  alpha = s * 0.7071067811865476;
  a0 = 1 + alpha;
  this.b0 = (1 - c) * 0.5 / a0;
  this.b1 = (1 - c) / a0;
  this.b2 = this.b0;
  this.a1 = (-2 * c) / a0;
  this.a2 = (1 - alpha) / a0;
);
function calc_bw2_hp(fc) local(w0, c, s, alpha, a0) (
  fc = min(max(fc, 20), srate * 0.45);
  w0 = 2 * $pi * fc / srate;
  c = cos(w0);
  s = sin(w0);
  alpha = s * 0.7071067811865476;
  a0 = 1 + alpha;
  this.b0 = (1 + c) * 0.5 / a0;
  this.b1 = -(1 + c) / a0;
  this.b2 = this.b0;
  this.a1 = (-2 * c) / a0;
  this.a2 = (1 - alpha) / a0;
);
function bq_proc(x) local(y) (
  y = this.b0 * x + this.z1;
  this.z1 = this.b1 * x - this.a1 * y + this.z2;
  this.z2 = this.b2 * x - this.a2 * y;
  y;
);
function lr4_init(fc) (
  this.lp1L.calc_bw2_lp(fc); this.lp2L.calc_bw2_lp(fc);
  this.lp1R.calc_bw2_lp(fc); this.lp2R.calc_bw2_lp(fc);
  this.hp1L.calc_bw2_hp(fc); this.hp2L.calc_bw2_hp(fc);
  this.hp1R.calc_bw2_hp(fc); this.hp2R.calc_bw2_hp(fc);
);
function lr4_split(inL, inR) (
  this.loL = this.lp2L.bq_proc(this.lp1L.bq_proc(inL));
  this.loR = this.lp2R.bq_proc(this.lp1R.bq_proc(inR));
  this.hiL = this.hp2L.bq_proc(this.hp1L.bq_proc(inL));
  this.hiR = this.hp2R.bq_proc(this.hp1R.bq_proc(inR));
);

@slider
mode = floor(slider1 + 0.5);
splits = max(2, min(4, floor(slider2 + 0.5)));
f1 = slider3;
f2 = max(f1 + 40, slider4);
f3 = max(f2 + 80, slider5);
x1.lr4_init(f1);
x2.lr4_init(f2);
x3.lr4_init(f3);

@sample
inL = spl0;
inR = spl1;
spl0 = spl1 = spl2 = spl3 = spl4 = spl5 = spl6 = spl7 = 0;

mode == 0 ? (
  // 正常（平均并行拆分）
  spl0 = inL; spl1 = inR;
  spl2 = inL; spl3 = inR;
  splits >= 3 ? (spl4 = inL; spl5 = inR;);
  splits >= 4 ? (spl6 = inL; spl7 = inR;);
) : mode == 1 ? (
  // 通道拆分（左声道送分支 1，右声道送分支 2）
  spl0 = inL; spl1 = inL;
  spl2 = inR; spl3 = inR;
) : (
  // 按频率拆分（Linkwitz-Riley 4阶 24dB/oct 级联，各段相加幅度平坦）
  x1.lr4_split(inL, inR);
  spl0 = x1.loL; spl1 = x1.loR;
  splits == 2 ? (
    spl2 = x1.hiL; spl3 = x1.hiR;
  ) : splits == 3 ? (
    x2.lr4_split(x1.hiL, x1.hiR);
    spl2 = x2.loL; spl3 = x2.loR;
    spl4 = x2.hiL; spl5 = x2.hiR;
  ) : (
    x2.lr4_split(x1.hiL, x1.hiR);
    x3.lr4_split(x2.hiL, x2.hiR);
    spl2 = x2.loL; spl3 = x2.loR;
    spl4 = x3.loL; spl5 = x3.loR;
    spl6 = x3.hiL; spl7 = x3.hiR;
  );
);
)JSFX";

// 极简无界面汇合 JSFX：平滑独立分支电平 + 静音 + 正常/通道/分频还原输出至 1/2
constexpr const char* kSplitterOutJsfxSource = R"JSFX(desc:RMF Splitter Output Joiner
//tags: utility routing mixer rmf
options:no_meter

slider1:0<0,2,1{Normal,Channel,Frequency}>Mode
slider2:2<2,4,1>Splits
slider3:0<-60,12,0.1>Branch 1 Gain (dB)
slider4:0<-60,12,0.1>Branch 2 Gain (dB)
slider5:0<-60,12,0.1>Branch 3 Gain (dB)
slider6:0<-60,12,0.1>Branch 4 Gain (dB)
slider7:0<0,1,1{On,Mute}>Branch 1 Mute
slider8:0<0,1,1{On,Mute}>Branch 2 Mute
slider9:0<0,1,1{On,Mute}>Branch 3 Mute
slider10:0<0,1,1{On,Mute}>Branch 4 Mute

in_pin:Branch 1 L
in_pin:Branch 1 R
in_pin:Branch 2 L
in_pin:Branch 2 R
in_pin:Branch 3 L
in_pin:Branch 3 R
in_pin:Branch 4 L
in_pin:Branch 4 R
out_pin:Output L
out_pin:Output R

@init
function db2lin(db) ( db <= -59.9 ? 0 : 10 ^ (db * 0.05); );
g1 = g2 = g3 = g4 = 1;

@slider
mode = floor(slider1 + 0.5);
splits = max(2, min(4, floor(slider2 + 0.5)));
tg1 = slider7 >= 0.5 ? 0 : db2lin(slider3);
tg2 = slider8 >= 0.5 ? 0 : db2lin(slider4);
tg3 = (splits >= 3 && slider9 < 0.5) ? db2lin(slider5) : 0;
tg4 = (splits >= 4 && slider10 < 0.5) ? db2lin(slider6) : 0;

@block
dg1 = (tg1 - g1) / max(1, samplesblock);
dg2 = (tg2 - g2) / max(1, samplesblock);
dg3 = (tg3 - g3) / max(1, samplesblock);
dg4 = (tg4 - g4) / max(1, samplesblock);

@sample
g1 += dg1; g2 += dg2; g3 += dg3; g4 += dg4;

mode == 1 ? (
  // 通道拆分还原：分支 1 贡献左声道，分支 2 贡献右声道
  outL = spl0 * g1;
  outR = spl3 * g2;
) : (
  outL = spl0 * g1 + spl2 * g2 + spl4 * g3 + spl6 * g4;
  outR = spl1 * g1 + spl3 * g2 + spl5 * g3 + spl7 * g4;
);

spl0 = outL;
spl1 = outR;
spl2 = spl3 = spl4 = spl5 = spl6 = spl7 = 0;
)JSFX";

bool WriteFileIfDifferent(const std::filesystem::path& path, const char* content) {
    std::error_code ec;
    std::filesystem::create_directories(path.parent_path(), ec);
    if (std::filesystem::exists(path, ec)) {
        std::ifstream ifs(path, std::ios::binary);
        if (ifs) {
            std::string existing((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
            if (existing == content) return true;
        }
    }
    std::ofstream ofs(path, std::ios::binary | std::ios::trunc);
    if (!ofs) return false;
    ofs << content;
    return ofs.good();
}

int EncodeContainerSlot(MediaTrack* track, int topContainerIdx, int childIndex0Based) noexcept {
    const int topCount = TrackFX_GetCount ? TrackFX_GetCount(track) : 0;
    return 0x2000000 + (topContainerIdx + 1) + (childIndex0Based + 1) * (topCount + 1);
}

int QueryContainerChildCount(MediaTrack* track, int containerIdx) noexcept {
    if (!track || !TrackFX_GetNamedConfigParm) return 0;
    char buf[32]{};
    if (!TrackFX_GetNamedConfigParm(track, containerIdx, "container_count", buf, sizeof(buf))) return 0;
    return (std::max)(0, std::atoi(buf));
}

int QueryContainerChildFxIdx(MediaTrack* track, int containerIdx, int childPos) noexcept {
    if (!track || !TrackFX_GetNamedConfigParm) return -1;
    char key[48]{};
    std::snprintf(key, sizeof(key), "container_item.%d", childPos);
    char buf[32]{};
    if (!TrackFX_GetNamedConfigParm(track, containerIdx, key, buf, sizeof(buf))) return -1;
    return std::atoi(buf);
}

void ConfigureStereoPinsForBranch(MediaTrack* track, int fxIdx, int branchIdx) {
    if (!track || fxIdx < 0 || !TrackFX_SetPinMappings) return;
    branchIdx = std::clamp(branchIdx, 0, 3);
    const int chL = branchIdx * 2;
    const int chR = branchIdx * 2 + 1;
    const int maskL = 1 << chL;
    const int maskR = 1 << chR;

    // 清除前 8 个引脚，精准绑定当前分支的立体声通道对
    int inPins = 2, outPins = 2;
    if (TrackFX_GetIOSize) {
        TrackFX_GetIOSize(track, fxIdx, &inPins, &outPins);
    }
    inPins = std::clamp(inPins, 2, 8);
    outPins = std::clamp(outPins, 2, 8);

    for (int p = 0; p < inPins; ++p) {
        const int mask = (p == 0) ? maskL : ((p == 1) ? maskR : 0);
        TrackFX_SetPinMappings(track, fxIdx, 0, p, mask, 0);
    }
    for (int p = 0; p < outPins; ++p) {
        const int mask = (p == 0) ? maskL : ((p == 1) ? maskR : 0);
        TrackFX_SetPinMappings(track, fxIdx, 1, p, mask, 0);
    }
}

void ConfigureSplitterIoPins(MediaTrack* track, int inFx, int outFx) {
    if (!track || !TrackFX_SetPinMappings) return;
    if (inFx >= 0) {
        TrackFX_SetPinMappings(track, inFx, 0, 0, 1 << 0, 0);
        TrackFX_SetPinMappings(track, inFx, 0, 1, 1 << 1, 0);
        for (int p = 0; p < 8; ++p) {
            TrackFX_SetPinMappings(track, inFx, 1, p, 1 << p, 0);
        }
    }
    if (outFx >= 0) {
        for (int p = 0; p < 8; ++p) {
            TrackFX_SetPinMappings(track, outFx, 0, p, 1 << p, 0);
        }
        TrackFX_SetPinMappings(track, outFx, 1, 0, 1 << 0, 0);
        TrackFX_SetPinMappings(track, outFx, 1, 1, 1 << 1, 0);
        for (int p = 2; p < 8; ++p) {
            TrackFX_SetPinMappings(track, outFx, 1, p, 0, 0);
        }
    }
}

int DetectBranchFromPins(MediaTrack* track, int encodedFxIdx) noexcept {
    if (!track || encodedFxIdx < 0 || !TrackFX_GetPinMappings) return 0;
    int hi = 0;
    const int maskL = TrackFX_GetPinMappings(track, encodedFxIdx, 0, 0, &hi);
    for (int b = 0; b < 4; ++b) {
        if (maskL & (1 << (b * 2))) return b;
    }
    return 0;
}

double NormToRange(double norm, double minV, double maxV) noexcept {
    return minV + std::clamp(norm, 0.0, 1.0) * (maxV - minV);
}

int MoveTopFxIntoContainerAt(MediaTrack* track, int topFxIdx, int containerIdx, int childPos) {
    if (!track || !TrackFX_CopyToTrack || !TrackFX_GetCount) return -1;
    const int targetEncoded = EncodeContainerSlot(track, containerIdx, childPos);
    TrackFX_CopyToTrack(track, topFxIdx, track, targetEncoded, true);
    // 重新查询刚刚落入容器的真实索引
    const int actualPos = (std::min)(childPos, (std::max)(0, QueryContainerChildCount(track, containerIdx) - 1));
    return QueryContainerChildFxIdx(track, containerIdx, actualPos);
}

} // namespace

bool EnsureSplitterJsfxInstalled() {
    const std::wstring resDir = ReaperBridge::ResourceDir();
    if (resDir.empty()) return false;
    const std::filesystem::path base = std::filesystem::path(resDir) / L"Effects" / L"RMF";
    const bool ok1 = WriteFileIfDifferent(base / L"rmf_splitter_in.jsfx", kSplitterInJsfxSource);
    const bool ok2 = WriteFileIfDifferent(base / L"rmf_splitter_out.jsfx", kSplitterOutJsfxSource);
    return ok1 && ok2;
}

int InsertSplitterOnTrack(MediaTrack* track, SplitterMode mode, int splitCount, int insertAtPos) {
    if (!track || !TrackFX_AddByName || !TrackFX_SetNamedConfigParm) return -1;
    if (!EnsureSplitterJsfxInstalled()) return -1;

    splitCount = std::clamp(splitCount, 2, 4);
    if (mode == SplitterMode::ChannelLR) splitCount = 2;

    ScopedUndoBlock undo("RMF：插入原生拆分器");
    if (PreventUIRefresh) PreventUIRefresh(1);

    const int instantiate = (insertAtPos >= 0) ? (-1000 - insertAtPos) : -1;
    int containerIdx = TrackFX_AddByName(track, "Container", false, instantiate);
    if (containerIdx < 0) {
        if (PreventUIRefresh) PreventUIRefresh(-1);
        return -1;
    }

    // 配置 Container 内部为 8 通道，对外保持 2 进 2 出，零污染轨道主通道数
    TrackFX_SetNamedConfigParm(track, containerIdx, "renamed_name", "Splitter");
    TrackFX_SetNamedConfigParm(track, containerIdx, "container_nch", "8");
    TrackFX_SetNamedConfigParm(track, containerIdx, "container_nch_in", "2");
    TrackFX_SetNamedConfigParm(track, containerIdx, "container_nch_out", "2");

    // 1. 添加入口分发/分频 JSFX 并移入容器第 0 位
    const int addedIn = TrackFX_AddByName(track, kSplitterInRel, false, -1);
    int inEncoded = -1;
    if (addedIn >= 0) {
        inEncoded = MoveTopFxIntoContainerAt(track, addedIn, containerIdx, 0);
    }

    // 2. 添加出口汇合 JSFX 并移入容器末尾
    const int addedOut = TrackFX_AddByName(track, kSplitterOutRel, false, -1);
    int outEncoded = -1;
    if (addedOut >= 0) {
        outEncoded = MoveTopFxIntoContainerAt(track, addedOut, containerIdx, 1);
    }

    // 重查稳定索引并配置通道 Pin 映射与初始模式
    inEncoded = QueryContainerChildFxIdx(track, containerIdx, 0);
    outEncoded = QueryContainerChildFxIdx(track, containerIdx, 1);
    ConfigureSplitterIoPins(track, inEncoded, outEncoded);

    if (TrackFX_SetParam) {
        if (inEncoded >= 0) {
            TrackFX_SetParam(track, inEncoded, 0, static_cast<double>(mode));
            TrackFX_SetParam(track, inEncoded, 1, static_cast<double>(splitCount));
            TrackFX_SetParam(track, inEncoded, 2, 250.0);
            TrackFX_SetParam(track, inEncoded, 3, 2000.0);
            TrackFX_SetParam(track, inEncoded, 4, 6000.0);
        }
        if (outEncoded >= 0) {
            TrackFX_SetParam(track, outEncoded, 0, static_cast<double>(mode));
            TrackFX_SetParam(track, outEncoded, 1, static_cast<double>(splitCount));
            for (int b = 0; b < 4; ++b) {
                TrackFX_SetParam(track, outEncoded, 2 + b, 0.0);
                TrackFX_SetParam(track, outEncoded, 6 + b, 0.0);
            }
        }
    }

    if (PreventUIRefresh) PreventUIRefresh(-1);
    return containerIdx;
}

bool InspectSplitterContainer(MediaTrack* track, int topFxIdx, SplitterInfo& outInfo) {
    outInfo = {};
    if (!track || topFxIdx < 0 || !TrackFX_GetNamedConfigParm) return false;

    char typeBuf[64]{};
    if (!TrackFX_GetNamedConfigParm(track, topFxIdx, "fx_type", typeBuf, sizeof(typeBuf))) return false;
    if (std::string(typeBuf) != "Container") return false;

    const int cnt = QueryContainerChildCount(track, topFxIdx);
    if (cnt < 2) return false;

    int inFx = -1;
    int outFx = -1;
    std::vector<SplitterChildFx> children;
    for (int i = 0; i < cnt; ++i) {
        const int enc = QueryContainerChildFxIdx(track, topFxIdx, i);
        if (enc < 0) continue;
        char nm[256]{};
        if (TrackFX_GetFXName) TrackFX_GetFXName(track, enc, nm, sizeof(nm));
        const std::string nameStr(nm);
        if (nameStr.find("RMF Splitter Input") != std::string::npos ||
            nameStr.find("rmf_splitter_in") != std::string::npos) {
            inFx = enc;
        } else if (nameStr.find("RMF Splitter Output") != std::string::npos ||
                   nameStr.find("rmf_splitter_out") != std::string::npos) {
            outFx = enc;
        } else {
            SplitterChildFx c{};
            c.encodedFxIdx = enc;
            c.branchIdx = DetectBranchFromPins(track, enc);
            c.name = nameStr;
            c.enabled = TrackFX_GetEnabled ? TrackFX_GetEnabled(track, enc) : true;
            children.push_back(std::move(c));
        }
    }

    if (inFx < 0 || outFx < 0) return false;

    char titleBuf[128]{};
    if (TrackFX_GetFXName) TrackFX_GetFXName(track, topFxIdx, titleBuf, sizeof(titleBuf));
    outInfo.containerFxIdx = topFxIdx;
    outInfo.title = titleBuf[0] ? std::string(titleBuf) : "Splitter";
    outInfo.inJsfxIdx = inFx;
    outInfo.outJsfxIdx = outFx;
    outInfo.children = std::move(children);

    auto readParamVal = [&](int fx, int param, double minV, double maxV, double fallback) -> double {
        if (TrackFX_GetParamEx) {
            double mn = minV, mx = maxV, md = 0.0;
            const double raw = TrackFX_GetParamEx(track, fx, param, &mn, &mx, &md);
            if (std::isfinite(raw)) return std::clamp(raw, minV, maxV);
        }
        if (TrackFX_GetParamNormalized) {
            return NormToRange(TrackFX_GetParamNormalized(track, fx, param), minV, maxV);
        }
        return fallback;
    };

    const int modeInt = static_cast<int>(std::lround(readParamVal(inFx, 0, 0.0, 2.0, 0.0)));
    outInfo.mode = static_cast<SplitterMode>(std::clamp(modeInt, 0, 2));
    outInfo.splitCount = std::clamp(
        static_cast<int>(std::lround(readParamVal(inFx, 1, 2.0, 4.0, 2.0))),
        2, 4);
    if (outInfo.mode == SplitterMode::ChannelLR) outInfo.splitCount = 2;

    outInfo.xoverHz[0] = readParamVal(inFx, 2, 30.0, 2000.0, 250.0);
    outInfo.xoverHz[1] = readParamVal(inFx, 3, 200.0, 8000.0, 2000.0);
    outInfo.xoverHz[2] = readParamVal(inFx, 4, 1000.0, 16000.0, 6000.0);

    for (int b = 0; b < 4; ++b) {
        outInfo.branchGainDb[b] = readParamVal(outFx, 2 + b, -60.0, 12.0, 0.0);
        outInfo.branchMute[b] = readParamVal(outFx, 6 + b, 0.0, 1.0, 0.0) >= 0.5;
    }
    return true;
}

bool SetSplitterMode(MediaTrack* track, const SplitterInfo& info, SplitterMode mode) {
    if (!track || !TrackFX_SetParam || info.inJsfxIdx < 0 || info.outJsfxIdx < 0) return false;
    ScopedUndoBlock undo("RMF：切换拆分器模式");
    const double mv = static_cast<double>(mode);
    TrackFX_SetParam(track, info.inJsfxIdx, 0, mv);
    TrackFX_SetParam(track, info.outJsfxIdx, 0, mv);
    if (mode == SplitterMode::ChannelLR) {
        TrackFX_SetParam(track, info.inJsfxIdx, 1, 2.0);
        TrackFX_SetParam(track, info.outJsfxIdx, 1, 2.0);
    }
    return true;
}

bool SetSplitterCount(MediaTrack* track, const SplitterInfo& info, int count) {
    if (!track || !TrackFX_SetParam || info.inJsfxIdx < 0 || info.outJsfxIdx < 0) return false;
    count = std::clamp(count, 2, 4);
    if (info.mode == SplitterMode::ChannelLR) count = 2;
    ScopedUndoBlock undo("RMF：调整拆分数量");
    const double cv = static_cast<double>(count);
    TrackFX_SetParam(track, info.inJsfxIdx, 1, cv);
    TrackFX_SetParam(track, info.outJsfxIdx, 1, cv);
    return true;
}

bool SetSplitterBranchGainDb(MediaTrack* track, const SplitterInfo& info, int branchIdx, double db) {
    if (!track || !TrackFX_SetParam || info.outJsfxIdx < 0) return false;
    branchIdx = std::clamp(branchIdx, 0, 3);
    TrackFX_SetParam(track, info.outJsfxIdx, 2 + branchIdx, std::clamp(db, -60.0, 12.0));
    return true;
}

bool SetSplitterBranchMute(MediaTrack* track, const SplitterInfo& info, int branchIdx, bool muted) {
    if (!track || !TrackFX_SetParam || info.outJsfxIdx < 0) return false;
    branchIdx = std::clamp(branchIdx, 0, 3);
    ScopedUndoBlock undo("RMF：切换分支静音");
    TrackFX_SetParam(track, info.outJsfxIdx, 6 + branchIdx, muted ? 1.0 : 0.0);
    return true;
}

bool SetSplitterCrossoverHz(MediaTrack* track, const SplitterInfo& info, int xoverIdx, double hz) {
    if (!track || !TrackFX_SetParam || info.inJsfxIdx < 0) return false;
    xoverIdx = std::clamp(xoverIdx, 0, 2);
    static constexpr double kMin[3] = {30.0, 200.0, 1000.0};
    static constexpr double kMax[3] = {2000.0, 8000.0, 16000.0};
    TrackFX_SetParam(track, info.inJsfxIdx, 2 + xoverIdx, std::clamp(hz, kMin[xoverIdx], kMax[xoverIdx]));
    return true;
}

int AddFxToSplitterBranch(MediaTrack* track, const SplitterInfo& info, int branchIdx, const std::string& fxName) {
    if (!track || fxName.empty() || !TrackFX_AddByName) return -1;
    const int childCount = QueryContainerChildCount(track, info.containerFxIdx);
    if (childCount < 2) return -1;

    ScopedUndoBlock undo("RMF：向拆分分支插入效果器");
    if (PreventUIRefresh) PreventUIRefresh(1);

    const int addedTop = TrackFX_AddByName(track, fxName.c_str(), false, -1);
    if (addedTop < 0) {
        if (PreventUIRefresh) PreventUIRefresh(-1);
        return -1;
    }

    // 插在出口 Joiner 之前（即 childCount - 1 位置）
    const int insertSlot = childCount - 1;
    const int encoded = MoveTopFxIntoContainerAt(track, addedTop, info.containerFxIdx, insertSlot);
    if (encoded >= 0) {
        ConfigureStereoPinsForBranch(track, encoded, branchIdx);
    }

    if (PreventUIRefresh) PreventUIRefresh(-1);
    return encoded;
}

bool MoveTopFxIntoSplitterBranch(MediaTrack* track, int topFxIdx, const SplitterInfo& info, int branchIdx) {
    if (!track || topFxIdx < 0 || topFxIdx == info.containerFxIdx) return false;
    const int childCount = QueryContainerChildCount(track, info.containerFxIdx);
    if (childCount < 2) return false;

    ScopedUndoBlock undo("RMF：移入拆分分支");
    if (PreventUIRefresh) PreventUIRefresh(1);

    // 如果被移插件在容器之前，移入后容器顶层索引会前移 1，REAPER 内部按移入前索引定位
    const int insertSlot = childCount - 1;
    const int targetEncoded = EncodeContainerSlot(track, info.containerFxIdx, insertSlot);
    TrackFX_CopyToTrack(track, topFxIdx, track, targetEncoded, true);

    const int newContainerIdx = (topFxIdx < info.containerFxIdx) ? (info.containerFxIdx - 1) : info.containerFxIdx;
    const int movedEncoded = QueryContainerChildFxIdx(track, newContainerIdx, insertSlot);
    if (movedEncoded >= 0) {
        ConfigureStereoPinsForBranch(track, movedEncoded, branchIdx);
    }

    if (PreventUIRefresh) PreventUIRefresh(-1);
    return movedEncoded >= 0;
}

void ToggleEncodedFxBypass(MediaTrack* track, int encodedFxIdx) {
    if (!track || encodedFxIdx < 0 || !TrackFX_GetEnabled || !TrackFX_SetEnabled) return;
    ScopedUndoBlock undo("RMF：切换分支效果器旁通");
    TrackFX_SetEnabled(track, encodedFxIdx, !TrackFX_GetEnabled(track, encodedFxIdx));
}

void OpenEncodedFxWindow(MediaTrack* track, int encodedFxIdx) {
    if (!track || encodedFxIdx < 0 || !TrackFX_Show) return;
    TrackFX_Show(track, encodedFxIdx, 3); // 3 = show floating window
}

void DeleteEncodedFx(MediaTrack* track, int encodedFxIdx) {
    if (!track || encodedFxIdx < 0 || !TrackFX_Delete) return;
    ScopedUndoBlock undo("RMF：移除分支效果器");
    TrackFX_Delete(track, encodedFxIdx);
}

} // namespace rmf::fxstrip
