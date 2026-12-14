#pragma once

#include <windows.h>

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace rmf {

struct ModuleSection {
    const uint8_t* base = nullptr;
    size_t size = 0;
};

struct BytePattern {
    std::vector<uint8_t> bytes;
    std::vector<uint8_t> mask; // 1 = exact match, 0 = wildcard (??)

    static BytePattern Parse(const char* idaPattern);
    bool Empty() const noexcept { return bytes.empty(); }
};

// 通用 PE .text 段 AOB 特征码与 ABI 偏移解析器（拒绝硬编码地址与结构体偏移）
class SignatureResolver {
public:
    static bool GetTextSection(HMODULE mod, ModuleSection& outSection) noexcept;

    // 在区间内查找所有匹配地址；若超出 maxMatches 立即停止
    static std::vector<const uint8_t*> FindAll(
        const uint8_t* start,
        size_t size,
        const BytePattern& pat,
        size_t maxMatches = 8) noexcept;

    // 在模块 .text 中查找唯一匹配，若数量 != 1 返回 nullptr（拒绝模糊命中）
    static const uint8_t* FindUniqueInText(HMODULE mod, const char* idaPattern) noexcept;

    // 在指定字节窗口内查找首个匹配
    static const uint8_t* FindFirstInRange(
        const uint8_t* start,
        size_t size,
        const char* idaPattern) noexcept;

    // 在 [anchor - maxBack .. anchor] 反向搜索最近的函数入口模式
    static const uint8_t* FindLastBefore(
        const uint8_t* anchor,
        size_t maxBack,
        const char* idaPattern) noexcept;

    static int32_t ReadI32(const uint8_t* p) noexcept;
    static int8_t ReadI8(const uint8_t* p) noexcept;
    static const uint8_t* ResolveRel32(const uint8_t* insnAfterDisp, int32_t disp) noexcept;
};

} // namespace rmf
