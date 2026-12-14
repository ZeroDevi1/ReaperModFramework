#include "rmf/signature_resolver.h"

#include <cctype>
#include <cstring>

namespace rmf {

namespace {

int HexNibble(char c) noexcept {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
    if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
    return -1;
}

} // namespace

BytePattern BytePattern::Parse(const char* idaPattern) {
    BytePattern pat;
    if (!idaPattern) return pat;
    const char* p = idaPattern;
    while (*p) {
        while (*p && std::isspace(static_cast<unsigned char>(*p))) ++p;
        if (!*p) break;
        if (*p == '?') {
            pat.bytes.push_back(0);
            pat.mask.push_back(0);
            ++p;
            if (*p == '?') ++p;
            continue;
        }
        const int hi = HexNibble(*p++);
        const int lo = (*p) ? HexNibble(*p++) : -1;
        if (hi < 0 || lo < 0) {
            pat.bytes.clear();
            pat.mask.clear();
            return pat;
        }
        pat.bytes.push_back(static_cast<uint8_t>((hi << 4) | lo));
        pat.mask.push_back(1);
    }
    return pat;
}

bool SignatureResolver::GetTextSection(HMODULE mod, ModuleSection& outSection) noexcept {
    outSection = {};
    if (!mod) return false;
    const auto* base = reinterpret_cast<const uint8_t*>(mod);
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return false;
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE) return false;

    const IMAGE_SECTION_HEADER* sec = IMAGE_FIRST_SECTION(nt);
    for (WORD i = 0; i < nt->FileHeader.NumberOfSections; ++i) {
        if (std::memcmp(sec[i].Name, ".text", 5) == 0) {
            outSection.base = base + sec[i].VirtualAddress;
            outSection.size = sec[i].Misc.VirtualSize ? sec[i].Misc.VirtualSize : sec[i].SizeOfRawData;
            return outSection.size > 0;
        }
    }
    return false;
}

std::vector<const uint8_t*> SignatureResolver::FindAll(
    const uint8_t* start,
    size_t size,
    const BytePattern& pat,
    size_t maxMatches) noexcept {
    std::vector<const uint8_t*> out;
    if (!start || pat.Empty() || size < pat.bytes.size()) return out;

    const size_t n = pat.bytes.size();
    const size_t limit = size - n;
    const uint8_t firstByte = pat.bytes[0];
    const uint8_t firstMask = pat.mask[0];

    for (size_t i = 0; i <= limit; ++i) {
        if (firstMask && start[i] != firstByte) continue;
        bool ok = true;
        for (size_t j = 1; j < n; ++j) {
            if (pat.mask[j] && start[i + j] != pat.bytes[j]) {
                ok = false;
                break;
            }
        }
        if (ok) {
            out.push_back(start + i);
            if (out.size() >= maxMatches) break;
        }
    }
    return out;
}

const uint8_t* SignatureResolver::FindUniqueInText(HMODULE mod, const char* idaPattern) noexcept {
    ModuleSection sec;
    if (!GetTextSection(mod, sec)) return nullptr;
    const BytePattern pat = BytePattern::Parse(idaPattern);
    if (pat.Empty()) return nullptr;
    const auto matches = FindAll(sec.base, sec.size, pat, 2);
    return (matches.size() == 1) ? matches[0] : nullptr;
}

const uint8_t* SignatureResolver::FindFirstInRange(
    const uint8_t* start,
    size_t size,
    const char* idaPattern) noexcept {
    const BytePattern pat = BytePattern::Parse(idaPattern);
    if (pat.Empty()) return nullptr;
    const auto matches = FindAll(start, size, pat, 1);
    return matches.empty() ? nullptr : matches[0];
}

const uint8_t* SignatureResolver::FindLastBefore(
    const uint8_t* anchor,
    size_t maxBack,
    const char* idaPattern) noexcept {
    if (!anchor || maxBack == 0) return nullptr;
    const BytePattern pat = BytePattern::Parse(idaPattern);
    if (pat.Empty() || maxBack < pat.bytes.size()) return nullptr;
    const uint8_t* start = anchor - maxBack;
    const auto matches = FindAll(start, maxBack, pat, 64);
    return matches.empty() ? nullptr : matches.back();
}

int32_t SignatureResolver::ReadI32(const uint8_t* p) noexcept {
    int32_t v = 0;
    if (p) std::memcpy(&v, p, sizeof(v));
    return v;
}

int8_t SignatureResolver::ReadI8(const uint8_t* p) noexcept {
    return p ? static_cast<int8_t>(*p) : 0;
}

const uint8_t* SignatureResolver::ResolveRel32(const uint8_t* insnAfterDisp, int32_t disp) noexcept {
    return insnAfterDisp ? (insnAfterDisp + static_cast<ptrdiff_t>(disp)) : nullptr;
}

} // namespace rmf
