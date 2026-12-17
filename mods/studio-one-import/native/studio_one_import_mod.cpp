#include "rmf/mod_api.h"
#include "rmf/music_theory.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <commctrl.h>
#include <commdlg.h>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dwmapi.h>
#include <filesystem>
#include <fstream>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#pragma comment(lib, "comdlg32.lib")

namespace rmf::mods {
namespace {

// ============================================================================
// 基础工具：UTF-8 / 路径 / XML 反转义 / URL 解码 / REAPER 原生暗色主题
// ============================================================================
using SetWindowThemeFn = HRESULT(WINAPI*)(HWND, LPCWSTR, LPCWSTR);
void ApplyNativeDarkTheme(HWND h, const wchar_t* themeName = L"DarkMode_Explorer") noexcept {
    if (!h) return;
    static SetWindowThemeFn fn = []() -> SetWindowThemeFn {
        HMODULE m = LoadLibraryW(L"uxtheme.dll");
        return m ? reinterpret_cast<SetWindowThemeFn>(GetProcAddress(m, "SetWindowTheme")) : nullptr;
    }();
    if (fn) fn(h, themeName, nullptr);
}

std::wstring Utf8ToWide(const std::string& utf8) {
    if (utf8.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, utf8.c_str(), static_cast<int>(utf8.size()), nullptr, 0);
    if (n <= 0) return {};
    std::wstring w(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, utf8.c_str(), static_cast<int>(utf8.size()), w.data(), n);
    return w;
}

std::string WideToUtf8(const std::wstring& w) {
    if (w.empty()) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    if (n <= 0) return {};
    std::string s(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()), s.data(), n, nullptr, nullptr);
    return s;
}

std::string Trim(std::string s) {
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front()))) s.erase(s.begin());
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) s.pop_back();
    return s;
}

int HexVal(char c) noexcept {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

std::string UrlDecodeUtf8(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '%' && i + 2 < s.size()) {
            const int hi = HexVal(s[i + 1]);
            const int lo = HexVal(s[i + 2]);
            if (hi >= 0 && lo >= 0) {
                out.push_back(static_cast<char>((hi << 4) | lo));
                i += 2;
                continue;
            }
        }
        out.push_back(s[i]);
    }
    return out;
}

std::string XmlUnescape(const std::string& s) {
    if (s.find('&') == std::string::npos) return s;
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '&') {
            const size_t semi = s.find(';', i + 1);
            if (semi != std::string::npos && semi - i <= 10) {
                const std::string ent = s.substr(i + 1, semi - i - 1);
                if (ent == "amp") { out.push_back('&'); i = semi; continue; }
                if (ent == "lt") { out.push_back('<'); i = semi; continue; }
                if (ent == "gt") { out.push_back('>'); i = semi; continue; }
                if (ent == "quot") { out.push_back('"'); i = semi; continue; }
                if (ent == "apos") { out.push_back('\''); i = semi; continue; }
                if (!ent.empty() && ent[0] == '#') {
                    unsigned long cp = 0;
                    if (ent.size() > 1 && (ent[1] == 'x' || ent[1] == 'X')) {
                        cp = std::strtoul(ent.c_str() + 2, nullptr, 16);
                    } else {
                        cp = std::strtoul(ent.c_str() + 1, nullptr, 10);
                    }
                    if (cp > 0 && cp < 0x80) {
                        out.push_back(static_cast<char>(cp));
                        i = semi;
                        continue;
                    }
                }
            }
        }
        out.push_back(s[i]);
    }
    return out;
}

int ParseS1ColorToReaperNative(const std::string& rawHex, uint8_t fallbackR, uint8_t fallbackG, uint8_t fallbackB) noexcept {
    uint8_t r = fallbackR, g = fallbackG, b = fallbackB;
    std::string hexAarrggbb = rawHex;
    if (!hexAarrggbb.empty() && hexAarrggbb.front() == '#') hexAarrggbb.erase(hexAarrggbb.begin());
    if (hexAarrggbb.size() == 8) {
        const unsigned long v = std::strtoul(hexAarrggbb.c_str(), nullptr, 16);
        r = static_cast<uint8_t>((v >> 16) & 0xFF);
        g = static_cast<uint8_t>((v >> 8) & 0xFF);
        b = static_cast<uint8_t>(v & 0xFF);
    } else if (hexAarrggbb.size() == 6) {
        const unsigned long v = std::strtoul(hexAarrggbb.c_str(), nullptr, 16);
        r = static_cast<uint8_t>((v >> 16) & 0xFF);
        g = static_cast<uint8_t>((v >> 8) & 0xFF);
        b = static_cast<uint8_t>(v & 0xFF);
    }
    const int native = ColorToNative ? ColorToNative(r, g, b) : static_cast<int>(RGB(r, g, b));
    return native | 0x1000000;
}

int MakeReaperColorFromRgb(uint32_t rgb) noexcept {
    const int r = static_cast<int>((rgb >> 16) & 0xFF);
    const int g = static_cast<int>((rgb >> 8) & 0xFF);
    const int b = static_cast<int>(rgb & 0xFF);
    const int native = ColorToNative ? ColorToNative(r, g, b) : static_cast<int>(RGB(r, g, b));
    return native | 0x01000000;
}

std::string ToLowerAscii(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

std::string NormalizeHexId(const std::string& raw) {
    std::string out;
    out.reserve(raw.size());
    for (char c : raw) {
        if (std::isxdigit(static_cast<unsigned char>(c))) {
            out.push_back(static_cast<char>(std::toupper(static_cast<unsigned char>(c))));
        }
    }
    return out;
}

std::string Base64Encode(const uint8_t* data, size_t len) {
    static constexpr char kTbl[65] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve(((len + 2) / 3) * 4);
    size_t i = 0;
    while (i + 3 <= len) {
        const uint32_t n = (static_cast<uint32_t>(data[i]) << 16) |
                           (static_cast<uint32_t>(data[i + 1]) << 8) |
                           static_cast<uint32_t>(data[i + 2]);
        out.push_back(kTbl[(n >> 18) & 0x3F]);
        out.push_back(kTbl[(n >> 12) & 0x3F]);
        out.push_back(kTbl[(n >> 6) & 0x3F]);
        out.push_back(kTbl[n & 0x3F]);
        i += 3;
    }
    if (i < len) {
        const uint32_t n = (static_cast<uint32_t>(data[i]) << 16) |
                           ((i + 1 < len) ? (static_cast<uint32_t>(data[i + 1]) << 8) : 0u);
        out.push_back(kTbl[(n >> 18) & 0x3F]);
        out.push_back(kTbl[(n >> 12) & 0x3F]);
        out.push_back((i + 1 < len) ? kTbl[(n >> 6) & 0x3F] : '=');
        out.push_back('=');
    }
    return out;
}

std::wstring SanitizeFileNameW(const std::wstring& raw) {
    std::wstring out;
    out.reserve(raw.size());
    for (wchar_t ch : raw) {
        if (ch == L'<' || ch == L'>' || ch == L':' || ch == L'"' ||
            ch == L'/' || ch == L'\\' || ch == L'|' || ch == L'?' || ch == L'*' || ch < 32) {
            out.push_back(L'_');
        } else {
            out.push_back(ch);
        }
    }
    if (out.empty()) out = L"media";
    return out;
}

HICON ResolveReaperAppIcon(bool smallIcon) noexcept {
    HWND mainHwnd = ReaperBridge::MainHwnd();
    if (mainHwnd && IsWindow(mainHwnd)) {
        if (auto ic = reinterpret_cast<HICON>(SendMessageW(mainHwnd, WM_GETICON, smallIcon ? ICON_SMALL : ICON_BIG, 0))) return ic;
        if (auto ic = reinterpret_cast<HICON>(GetClassLongPtrW(mainHwnd, smallIcon ? GCLP_HICONSM : GCLP_HICON))) return ic;
    }
    if (HMODULE exeMod = GetModuleHandleW(nullptr)) {
        const int cx = GetSystemMetrics(smallIcon ? SM_CXSMICON : SM_CXICON);
        const int cy = GetSystemMetrics(smallIcon ? SM_CYSMICON : SM_CYICON);
        for (WORD id : {static_cast<WORD>(101), static_cast<WORD>(100), static_cast<WORD>(1)}) {
            if (auto ic = static_cast<HICON>(LoadImageW(exeMod, MAKEINTRESOURCEW(id), IMAGE_ICON, cx, cy, LR_DEFAULTCOLOR))) return ic;
        }
    }
    return LoadIconW(nullptr, IDI_APPLICATION);
}

// ============================================================================
// 零依赖纯 C++20 RFC 1951 DEFLATE 解压器 + ZIP 读取器（支持 UTF-8 中文路径）
// ============================================================================
namespace zip_internal {

struct BitReader {
    const uint8_t* data = nullptr;
    size_t size = 0;
    size_t pos = 0;
    uint64_t buf = 0;
    int cnt = 0;

    void Refill() noexcept {
        while (cnt <= 56 && pos < size) {
            buf |= static_cast<uint64_t>(data[pos++]) << cnt;
            cnt += 8;
        }
    }
    uint32_t ReadBits(int n) noexcept {
        if (n <= 0) return 0;
        if (cnt < n) Refill();
        if (cnt < n) return 0;
        const uint32_t v = static_cast<uint32_t>(buf & ((1ULL << n) - 1ULL));
        buf >>= n;
        cnt -= n;
        return v;
    }
    void AlignByte() noexcept {
        const int drop = cnt & 7;
        buf >>= drop;
        cnt -= drop;
    }
    bool ReadBytesRaw(uint8_t* dst, size_t n) noexcept {
        AlignByte();
        while (n > 0 && cnt >= 8) {
            *dst++ = static_cast<uint8_t>(buf & 0xFF);
            buf >>= 8;
            cnt -= 8;
            --n;
        }
        if (pos + n > size) return false;
        if (n > 0) {
            std::memcpy(dst, data + pos, n);
            pos += n;
        }
        return true;
    }
};

struct HuffTable {
    static constexpr int kMaxBits = 15;
    std::array<int, kMaxBits + 1> count{};
    std::array<int, 320> symbols{};
    int maxLen = 0;

    bool Build(const uint8_t* lengths, int numSyms) noexcept {
        count.fill(0);
        maxLen = 0;
        for (int i = 0; i < numSyms; ++i) {
            if (lengths[i] > kMaxBits) return false;
            if (lengths[i] > 0) {
                ++count[lengths[i]];
                if (lengths[i] > maxLen) maxLen = lengths[i];
            }
        }
        std::array<int, kMaxBits + 1> offs{};
        int total = 0;
        for (int b = 1; b <= kMaxBits; ++b) {
            offs[b] = total;
            total += count[b];
        }
        if (total > static_cast<int>(symbols.size())) return false;
        for (int s = 0; s < numSyms; ++s) {
            if (lengths[s] > 0) {
                symbols[static_cast<size_t>(offs[lengths[s]]++)] = s;
            }
        }
        return true;
    }

    int Decode(BitReader& br) const noexcept {
        int code = 0;
        int first = 0;
        int index = 0;
        for (int len = 1; len <= maxLen; ++len) {
            code |= static_cast<int>(br.ReadBits(1));
            const int c = count[len];
            if (code - c < first) {
                return symbols[static_cast<size_t>(index + (code - first))];
            }
            index += c;
            first = (first + c) << 1;
            code <<= 1;
        }
        return -1;
    }
};

bool InflateRaw(const uint8_t* src, size_t srcLen, std::vector<uint8_t>& out, size_t expectedSize) {
    static constexpr int kLenBase[29] = {
        3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31,
        35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258
    };
    static constexpr int kLenExtra[29] = {
        0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2,
        3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0
    };
    static constexpr int kDistBase[30] = {
        1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193,
        257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577
    };
    static constexpr int kDistExtra[30] = {
        0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6,
        7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13
    };
    static constexpr int kCodeOrder[19] = {
        16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15
    };

    out.clear();
    if (expectedSize > 0 && expectedSize < 64ULL * 1024 * 1024) {
        out.reserve(expectedSize);
    }
    BitReader br{src, srcLen, 0, 0, 0};

    uint32_t bfinal = 0;
    do {
        bfinal = br.ReadBits(1);
        const uint32_t btype = br.ReadBits(2);
        if (btype == 0) {
            uint8_t hdr[4] = {};
            if (!br.ReadBytesRaw(hdr, 4)) return false;
            const uint16_t len = static_cast<uint16_t>(hdr[0] | (hdr[1] << 8));
            const uint16_t nlen = static_cast<uint16_t>(hdr[2] | (hdr[3] << 8));
            if (static_cast<uint16_t>(~len) != nlen) return false;
            const size_t oldSz = out.size();
            out.resize(oldSz + len);
            if (len > 0 && !br.ReadBytesRaw(out.data() + oldSz, len)) return false;
        } else if (btype == 1 || btype == 2) {
            HuffTable litTable, distTable;
            if (btype == 1) {
                std::array<uint8_t, 288> ll{};
                for (int i = 0; i <= 143; ++i) ll[i] = 8;
                for (int i = 144; i <= 255; ++i) ll[i] = 9;
                for (int i = 256; i <= 279; ++i) ll[i] = 7;
                for (int i = 280; i <= 287; ++i) ll[i] = 8;
                std::array<uint8_t, 32> dl{};
                dl.fill(5);
                if (!litTable.Build(ll.data(), 288) || !distTable.Build(dl.data(), 32)) return false;
            } else {
                const int hlit = static_cast<int>(br.ReadBits(5)) + 257;
                const int hdist = static_cast<int>(br.ReadBits(5)) + 1;
                const int hclen = static_cast<int>(br.ReadBits(4)) + 4;
                if (hlit > 286 || hdist > 30) return false;

                std::array<uint8_t, 19> cl{};
                for (int i = 0; i < hclen; ++i) {
                    cl[kCodeOrder[i]] = static_cast<uint8_t>(br.ReadBits(3));
                }
                HuffTable codeTable;
                if (!codeTable.Build(cl.data(), 19)) return false;

                std::array<uint8_t, 320> lens{};
                int idx = 0;
                const int total = hlit + hdist;
                while (idx < total) {
                    const int sym = codeTable.Decode(br);
                    if (sym < 0) return false;
                    if (sym < 16) {
                        lens[static_cast<size_t>(idx++)] = static_cast<uint8_t>(sym);
                    } else if (sym == 16) {
                        if (idx == 0) return false;
                        const int rep = static_cast<int>(br.ReadBits(2)) + 3;
                        const uint8_t prev = lens[static_cast<size_t>(idx - 1)];
                        for (int r = 0; r < rep && idx < total; ++r) lens[static_cast<size_t>(idx++)] = prev;
                    } else if (sym == 17) {
                        const int rep = static_cast<int>(br.ReadBits(3)) + 3;
                        for (int r = 0; r < rep && idx < total; ++r) lens[static_cast<size_t>(idx++)] = 0;
                    } else if (sym == 18) {
                        const int rep = static_cast<int>(br.ReadBits(7)) + 11;
                        for (int r = 0; r < rep && idx < total; ++r) lens[static_cast<size_t>(idx++)] = 0;
                    } else {
                        return false;
                    }
                }
                if (!litTable.Build(lens.data(), hlit) || !distTable.Build(lens.data() + hlit, hdist)) return false;
            }

            while (true) {
                const int sym = litTable.Decode(br);
                if (sym < 0) return false;
                if (sym < 256) {
                    out.push_back(static_cast<uint8_t>(sym));
                } else if (sym == 256) {
                    break;
                } else if (sym <= 285) {
                    const int li = sym - 257;
                    const int length = kLenBase[li] + static_cast<int>(br.ReadBits(kLenExtra[li]));
                    const int dsym = distTable.Decode(br);
                    if (dsym < 0 || dsym >= 30) return false;
                    const int dist = kDistBase[dsym] + static_cast<int>(br.ReadBits(kDistExtra[dsym]));
                    if (dist <= 0 || static_cast<size_t>(dist) > out.size()) return false;
                    for (int k = 0; k < length; ++k) {
                        out.push_back(out[out.size() - static_cast<size_t>(dist)]);
                    }
                } else {
                    return false;
                }
            }
        } else {
            return false;
        }
    } while (!bfinal);

    return true;
}

uint16_t RdU16(const uint8_t* p) noexcept {
    return static_cast<uint16_t>(p[0] | (static_cast<uint16_t>(p[1]) << 8));
}
uint32_t RdU32(const uint8_t* p) noexcept {
    return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
}

struct ZipEntry {
    std::string name;
    uint16_t method = 0;
    uint32_t compSize = 0;
    uint32_t uncompSize = 0;
    uint32_t localHeaderOffset = 0;
};

class ZipArchive {
public:
    bool Open(const std::wstring& path) {
        data_.clear();
        entries_.clear();
        std::ifstream ifs(path, std::ios::binary | std::ios::ate);
        if (!ifs.is_open()) return false;
        const auto sz = ifs.tellg();
        if (sz < 22 || sz > 256LL * 1024 * 1024) return false;
        data_.resize(static_cast<size_t>(sz));
        ifs.seekg(0, std::ios::beg);
        if (!ifs.read(reinterpret_cast<char*>(data_.data()), sz)) return false;

        // 定位 EOCD (0x06054B50)
        const size_t minOff = (data_.size() > 65557) ? (data_.size() - 65557) : 0;
        size_t eocd = std::string::npos;
        for (size_t i = data_.size() - 22; ; --i) {
            if (RdU32(data_.data() + i) == 0x06054B50u) {
                eocd = i;
                break;
            }
            if (i == minOff) break;
        }
        if (eocd == std::string::npos) return false;

        const uint16_t totalEntries = RdU16(data_.data() + eocd + 10);
        const uint32_t cdOffset = RdU32(data_.data() + eocd + 16);
        size_t pos = cdOffset;
        for (uint16_t i = 0; i < totalEntries; ++i) {
            if (pos + 46 > data_.size()) break;
            if (RdU32(data_.data() + pos) != 0x02014B50u) break;
            ZipEntry e;
            e.method = RdU16(data_.data() + pos + 10);
            e.compSize = RdU32(data_.data() + pos + 20);
            e.uncompSize = RdU32(data_.data() + pos + 24);
            const uint16_t nameLen = RdU16(data_.data() + pos + 28);
            const uint16_t extraLen = RdU16(data_.data() + pos + 30);
            const uint16_t commentLen = RdU16(data_.data() + pos + 32);
            e.localHeaderOffset = RdU32(data_.data() + pos + 42);
            if (pos + 46 + nameLen > data_.size()) break;
            e.name.assign(reinterpret_cast<const char*>(data_.data() + pos + 46), nameLen);
            entries_[e.name] = e;
            pos += 46 + nameLen + extraLen + commentLen;
        }
        return !entries_.empty();
    }

    bool HasEntry(const std::string& entryName) const {
        if (entries_.find(entryName) != entries_.end()) return true;
        std::string norm = entryName;
        while (!norm.empty() && (norm.front() == '/' || norm.front() == '\\')) norm.erase(norm.begin());
        std::replace(norm.begin(), norm.end(), '\\', '/');
        if (entries_.find(norm) != entries_.end()) return true;
        const std::string low = ToLowerAscii(norm);
        for (const auto& kv : entries_) {
            if (ToLowerAscii(kv.first) == low) return true;
        }
        return false;
    }

    bool Extract(const std::string& entryName, std::vector<uint8_t>& out) const {
        auto it = entries_.find(entryName);
        if (it == entries_.end()) {
            // 兼容前置斜杠、反斜杠、URL 编码及大小写差异
            std::string norm = entryName;
            while (!norm.empty() && (norm.front() == '/' || norm.front() == '\\')) norm.erase(norm.begin());
            std::replace(norm.begin(), norm.end(), '\\', '/');
            it = entries_.find(norm);
            if (it == entries_.end()) {
                const std::string decoded = UrlDecodeUtf8(norm);
                it = entries_.find(decoded);
                if (it == entries_.end()) {
                    const std::string lowA = ToLowerAscii(norm);
                    const std::string lowB = ToLowerAscii(decoded);
                    for (auto jt = entries_.begin(); jt != entries_.end(); ++jt) {
                        const std::string lk = ToLowerAscii(jt->first);
                        if (lk == lowA || lk == lowB) {
                            it = jt;
                            break;
                        }
                    }
                    if (it == entries_.end()) return false;
                }
            }
        }
        const ZipEntry& e = it->second;
        if (e.localHeaderOffset + 30 > data_.size()) return false;
        const uint8_t* lh = data_.data() + e.localHeaderOffset;
        if (RdU32(lh) != 0x04034B50u) return false;
        const uint16_t nLen = RdU16(lh + 26);
        const uint16_t xLen = RdU16(lh + 28);
        const size_t dataOff = static_cast<size_t>(e.localHeaderOffset) + 30 + nLen + xLen;
        if (dataOff + e.compSize > data_.size()) return false;

        if (e.method == 0) {
            out.assign(data_.data() + dataOff, data_.data() + dataOff + e.compSize);
            return true;
        }
        if (e.method == 8) {
            return InflateRaw(data_.data() + dataOff, e.compSize, out, e.uncompSize);
        }
        return false;
    }

    bool ExtractString(const std::string& entryName, std::string& out) const {
        std::vector<uint8_t> bytes;
        if (!Extract(entryName, bytes)) return false;
        size_t off = 0;
        if (bytes.size() >= 3 && bytes[0] == 0xEF && bytes[1] == 0xBB && bytes[2] == 0xBF) off = 3;
        out.assign(reinterpret_cast<const char*>(bytes.data() + off), bytes.size() - off);
        return true;
    }

private:
    std::vector<uint8_t> data_;
    std::unordered_map<std::string, ZipEntry> entries_;
};

} // namespace zip_internal

// ============================================================================
// 纯 C++20 UBJSON 解码器（解析 Studio One Performances/*/*.musicx）
// ============================================================================
struct UbValue {
    enum class Kind : uint8_t { Null, Bool, Int, Double, String, Array, Object };
    Kind kind = Kind::Null;
    int64_t iVal = 0;
    double dVal = 0.0;
    std::string sVal;
    std::vector<UbValue> arr;
    std::unordered_map<std::string, UbValue> obj;

    double AsDouble(double def = 0.0) const noexcept {
        if (kind == Kind::Double) return dVal;
        if (kind == Kind::Int) return static_cast<double>(iVal);
        return def;
    }
    int64_t AsInt(int64_t def = 0) const noexcept {
        if (kind == Kind::Int) return iVal;
        if (kind == Kind::Double) return static_cast<int64_t>(std::llround(dVal));
        return def;
    }
    const UbValue* Field(const char* k) const noexcept {
        if (kind != Kind::Object) return nullptr;
        auto it = obj.find(k);
        return it == obj.end() ? nullptr : &it->second;
    }
};

class UbjsonReader {
public:
    UbjsonReader(const uint8_t* p, size_t n) noexcept : p_(p), n_(n) {}

    bool Parse(UbValue& out) {
        return ReadValue(out, 0, 0);
    }

private:
    const uint8_t* p_;
    size_t n_;
    size_t pos_ = 0;

    bool ReadBEInt(int sz, bool sign, int64_t& out) noexcept {
        if (pos_ + static_cast<size_t>(sz) > n_) return false;
        uint64_t u = 0;
        for (int i = 0; i < sz; ++i) u = (u << 8) | p_[pos_++];
        if (sign) {
            if (sz == 1) out = static_cast<int8_t>(u);
            else if (sz == 2) out = static_cast<int16_t>(u);
            else if (sz == 4) out = static_cast<int32_t>(u);
            else out = static_cast<int64_t>(u);
        } else {
            out = static_cast<int64_t>(u);
        }
        return true;
    }

    bool ReadLength(int64_t& len) {
        UbValue lv;
        if (!ReadValue(lv, 0, 1)) return false;
        if (lv.kind != UbValue::Kind::Int || lv.iVal < 0) return false;
        len = lv.iVal;
        return true;
    }

    bool ReadValue(UbValue& out, char forcedTag, int depth) {
        if (depth > 32) return false;
        char t = forcedTag;
        if (t == 0) {
            do {
                if (pos_ >= n_) return false;
                t = static_cast<char>(p_[pos_++]);
            } while (t == 'N');
        }
        out = {};
        switch (t) {
            case 'Z':
                out.kind = UbValue::Kind::Null;
                return true;
            case 'T': case 'F':
                out.kind = UbValue::Kind::Bool;
                out.iVal = (t == 'T') ? 1 : 0;
                return true;
            case 'i': out.kind = UbValue::Kind::Int; return ReadBEInt(1, true, out.iVal);
            case 'U': out.kind = UbValue::Kind::Int; return ReadBEInt(1, false, out.iVal);
            case 'I': out.kind = UbValue::Kind::Int; return ReadBEInt(2, true, out.iVal);
            case 'l': out.kind = UbValue::Kind::Int; return ReadBEInt(4, true, out.iVal);
            case 'L': out.kind = UbValue::Kind::Int; return ReadBEInt(8, true, out.iVal);
            case 'd': {
                if (pos_ + 4 > n_) return false;
                uint32_t u = (static_cast<uint32_t>(p_[pos_]) << 24) | (static_cast<uint32_t>(p_[pos_ + 1]) << 16) |
                             (static_cast<uint32_t>(p_[pos_ + 2]) << 8) | static_cast<uint32_t>(p_[pos_ + 3]);
                pos_ += 4;
                float f = 0.0f;
                std::memcpy(&f, &u, 4);
                out.kind = UbValue::Kind::Double;
                out.dVal = static_cast<double>(f);
                return true;
            }
            case 'D': {
                if (pos_ + 8 > n_) return false;
                uint64_t u = 0;
                for (int i = 0; i < 8; ++i) u = (u << 8) | p_[pos_++];
                double d = 0.0;
                std::memcpy(&d, &u, 8);
                out.kind = UbValue::Kind::Double;
                out.dVal = d;
                return true;
            }
            case 'C': {
                if (pos_ >= n_) return false;
                out.kind = UbValue::Kind::String;
                out.sVal.assign(1, static_cast<char>(p_[pos_++]));
                return true;
            }
            case 'S': case 'H': {
                int64_t len = 0;
                if (!ReadLength(len) || pos_ + static_cast<size_t>(len) > n_) return false;
                out.kind = UbValue::Kind::String;
                out.sVal.assign(reinterpret_cast<const char*>(p_ + pos_), static_cast<size_t>(len));
                pos_ += static_cast<size_t>(len);
                return true;
            }
            case '[': {
                out.kind = UbValue::Kind::Array;
                char elemTag = 0;
                int64_t count = -1;
                if (pos_ < n_ && p_[pos_] == '$') {
                    ++pos_;
                    if (pos_ >= n_) return false;
                    elemTag = static_cast<char>(p_[pos_++]);
                }
                if (pos_ < n_ && p_[pos_] == '#') {
                    ++pos_;
                    if (!ReadLength(count)) return false;
                }
                if (count >= 0) {
                    out.arr.reserve(static_cast<size_t>((std::min<int64_t>)(count, 200000)));
                    for (int64_t i = 0; i < count; ++i) {
                        UbValue elem;
                        if (!ReadValue(elem, elemTag, depth + 1)) return false;
                        out.arr.push_back(std::move(elem));
                    }
                    return true;
                }
                while (pos_ < n_ && p_[pos_] != ']') {
                    UbValue elem;
                    if (!ReadValue(elem, 0, depth + 1)) return false;
                    out.arr.push_back(std::move(elem));
                }
                if (pos_ >= n_) return false;
                ++pos_;
                return true;
            }
            case '{': {
                out.kind = UbValue::Kind::Object;
                char valTag = 0;
                int64_t count = -1;
                if (pos_ < n_ && p_[pos_] == '$') {
                    ++pos_;
                    if (pos_ >= n_) return false;
                    valTag = static_cast<char>(p_[pos_++]);
                }
                if (pos_ < n_ && p_[pos_] == '#') {
                    ++pos_;
                    if (!ReadLength(count)) return false;
                }
                if (count >= 0) {
                    for (int64_t i = 0; i < count; ++i) {
                        int64_t klen = 0;
                        if (!ReadLength(klen) || pos_ + static_cast<size_t>(klen) > n_) return false;
                        std::string key(reinterpret_cast<const char*>(p_ + pos_), static_cast<size_t>(klen));
                        pos_ += static_cast<size_t>(klen);
                        UbValue val;
                        if (!ReadValue(val, valTag, depth + 1)) return false;
                        out.obj[std::move(key)] = std::move(val);
                    }
                    return true;
                }
                while (pos_ < n_ && p_[pos_] != '}') {
                    int64_t klen = 0;
                    if (!ReadLength(klen) || pos_ + static_cast<size_t>(klen) > n_) return false;
                    std::string key(reinterpret_cast<const char*>(p_ + pos_), static_cast<size_t>(klen));
                    pos_ += static_cast<size_t>(klen);
                    UbValue val;
                    if (!ReadValue(val, 0, depth + 1)) return false;
                    out.obj[std::move(key)] = std::move(val);
                }
                if (pos_ >= n_) return false;
                ++pos_;
                return true;
            }
            default:
                return false;
        }
    }
};

// ============================================================================
// 轻量 XML DOM 解析器（专为 Studio One song.xml / mediapool.xml 优化）
// ============================================================================
struct XmlNode {
    std::string tag;
    std::string text;
    std::unordered_map<std::string, std::string> attrs;
    std::vector<XmlNode> children;

    bool HasAttr(const char* k) const noexcept {
        return attrs.find(k) != attrs.end();
    }
    std::string Attr(const char* k, const char* def = "") const {
        auto it = attrs.find(k);
        return it == attrs.end() ? std::string(def) : it->second;
    }
    double AttrDouble(const char* k, double def = 0.0) const noexcept {
        auto it = attrs.find(k);
        return (it == attrs.end() || it->second.empty()) ? def : std::strtod(it->second.c_str(), nullptr);
    }
    int AttrInt(const char* k, int def = 0) const noexcept {
        auto it = attrs.find(k);
        return (it == attrs.end() || it->second.empty()) ? def : std::atoi(it->second.c_str());
    }
    bool AttrBool(const char* k, bool def = false) const noexcept {
        auto it = attrs.find(k);
        if (it == attrs.end() || it->second.empty()) return def;
        const std::string v = ToLowerAscii(it->second);
        if (v == "true" || v == "1" || v == "yes") return true;
        if (v == "false" || v == "0" || v == "no") return false;
        return def;
    }
    const XmlNode* FindDirectChild(const char* tagName, const char* xidFilter = nullptr) const noexcept {
        for (const auto& c : children) {
            if (c.tag == tagName && (!xidFilter || c.Attr("x:id") == xidFilter)) return &c;
        }
        return nullptr;
    }
    const XmlNode* FindFirst(const char* tagName, const char* xidFilter = nullptr) const noexcept {
        for (const auto& c : children) {
            if (c.tag == tagName && (!xidFilter || c.Attr("x:id") == xidFilter)) return &c;
            if (const XmlNode* sub = c.FindFirst(tagName, xidFilter)) return sub;
        }
        return nullptr;
    }
};

bool ParseXmlDocument(const std::string& xml, XmlNode& rootOut) {
    rootOut = {};
    rootOut.tag = "__doc__";
    std::vector<XmlNode*> stack{&rootOut};

    size_t i = 0;
    const size_t n = xml.size();
    while (i < n) {
        const size_t lt = xml.find('<', i);
        if (lt == std::string::npos) {
            if (stack.size() > 1 && i < n) {
                std::string chunk = Trim(XmlUnescape(xml.substr(i)));
                if (!chunk.empty()) stack.back()->text += chunk;
            }
            break;
        }
        if (lt > i && stack.size() > 1) {
            std::string chunk = Trim(XmlUnescape(xml.substr(i, lt - i)));
            if (!chunk.empty()) {
                if (!stack.back()->text.empty()) stack.back()->text.push_back(' ');
                stack.back()->text += chunk;
            }
        }
        i = lt + 1;
        if (i >= n) break;

        if (xml[i] == '?') {
            const size_t endPi = xml.find("?>", i + 1);
            if (endPi == std::string::npos) break;
            i = endPi + 2;
            continue;
        }
        if (xml.compare(i, 3, "!--") == 0) {
            const size_t endC = xml.find("-->", i + 3);
            if (endC == std::string::npos) break;
            i = endC + 3;
            continue;
        }
        if (xml.compare(i, 8, "![CDATA[") == 0) {
            const size_t endCd = xml.find("]]>", i + 8);
            if (endCd == std::string::npos) break;
            if (stack.size() > 1) {
                stack.back()->text += xml.substr(i + 8, endCd - (i + 8));
            }
            i = endCd + 3;
            continue;
        }
        if (xml[i] == '!') {
            const size_t gt = xml.find('>', i + 1);
            if (gt == std::string::npos) break;
            i = gt + 1;
            continue;
        }
        if (xml[i] == '/') {
            const size_t gt = xml.find('>', i + 1);
            if (gt == std::string::npos) break;
            if (stack.size() > 1) stack.pop_back();
            i = gt + 1;
            continue;
        }

        // 解析开始标签名
        const size_t nameStart = i;
        while (i < n && !std::isspace(static_cast<unsigned char>(xml[i])) && xml[i] != '>' && xml[i] != '/') ++i;
        std::string tag = xml.substr(nameStart, i - nameStart);

        XmlNode node;
        node.tag = std::move(tag);
        bool selfClosing = false;

        while (i < n) {
            while (i < n && std::isspace(static_cast<unsigned char>(xml[i]))) ++i;
            if (i >= n) break;
            if (xml[i] == '/') {
                selfClosing = true;
                ++i;
                if (i < n && xml[i] == '>') ++i;
                break;
            }
            if (xml[i] == '>') {
                ++i;
                break;
            }
            const size_t aStart = i;
            while (i < n && xml[i] != '=' && !std::isspace(static_cast<unsigned char>(xml[i])) && xml[i] != '>' && xml[i] != '/') ++i;
            std::string aName = xml.substr(aStart, i - aStart);
            while (i < n && std::isspace(static_cast<unsigned char>(xml[i]))) ++i;
            std::string aVal;
            if (i < n && xml[i] == '=') {
                ++i;
                while (i < n && std::isspace(static_cast<unsigned char>(xml[i]))) ++i;
                if (i < n && (xml[i] == '"' || xml[i] == '\'')) {
                    const char q = xml[i++];
                    const size_t vStart = i;
                    const size_t vEnd = xml.find(q, vStart);
                    if (vEnd == std::string::npos) break;
                    aVal = XmlUnescape(xml.substr(vStart, vEnd - vStart));
                    i = vEnd + 1;
                }
            }
            if (!aName.empty()) node.attrs[std::move(aName)] = std::move(aVal);
        }

        XmlNode* parent = stack.back();
        parent->children.push_back(std::move(node));
        if (!selfClosing) {
            stack.push_back(&parent->children.back());
        }
    }
    return !rootOut.children.empty();
}

// ============================================================================
// Studio One 工程完整数据结构
// ============================================================================
struct S1TempoSeg {
    double startSec = 0.0;
    double endSec = 0.0;
    double secPerQn = 0.5;
    double bpm = 120.0;
};

struct S1TimeSigSeg {
    double startQn = 0.0;
    int num = 4;
    int den = 4;
};

struct S1Marker {
    double startPos = 0.0;
    int timeFormat = 2; // 2=QN, 0=秒
    int markerType = 0; // 0=普通, 2=开始, 3=结束
    bool markerStop = false;
    std::string name;
    std::string colorHex;
};

struct S1ArrangerSection {
    double startPos = 0.0;
    double lengthPos = 0.0;
    int timeFormat = 2;
    std::string name;
    std::string colorHex;
};

struct S1Chord {
    double startQn = 0.0;
    double lengthQn = 4.0;
    std::string symbol;
};

struct S1Lyric {
    double absQn = 0.0;
    std::string text;
};

struct S1Note {
    double relQn = 0.0;
    double lengthQn = 0.25;
    int pitch = 60;
    int velocity = 96;
};

struct S1Cc {
    double relQn = 0.0;
    int kind = 0; // 0=CC(0..127), 1=PitchBend(14bit), 2=Aftertouch, 3=ProgramChange
    int ccNum = 64;
    int value = 0;
};

struct S1MusicPart {
    std::string name;
    std::string clipId;
    double startPos = 0.0;
    double lengthPos = 4.0;
    double offsetPos = 0.0;
    int timeFormat = 2;
    int transpose = 0;
    std::vector<S1Note> notes;
    std::vector<S1Cc> ccs;
    std::vector<S1Lyric> lyrics;
};

enum class ProjectFormat : int {
    StudioOneSong = 0,
    DawProject = 1,
};

struct S1PluginInstance {
    std::string instanceUid;
    std::string name;
    std::string displayName;
    std::string format;        // "VST3", "VST2", "CLAP", "AU", ""
    std::string classIdHex;    // VST3: 32-char uppercase hex CID; CLAP: reverse-DNS ID
    std::string vendor;
    std::string presetZipPath;
    std::string presetType;    // "vstpreset", "fxp", "fxb", "clap-preset", "raw"
    std::vector<uint8_t> presetBytes;
    bool enabled = true;
    bool isInstrument = true;
};

struct S1AudioEvt {
    std::string name;
    std::string clipId;
    std::wstring resolvedPath;
    double startPos = 0.0;
    double lengthPos = 0.0;
    int timeFormat = 0;
    double sourceOffsetSec = 0.0;
    double speed = 1.0;
    double pitchSemis = 0.0;
};

struct S1Track {
    enum class Kind : int { Folder = 0, Music = 1, Audio = 2 };
    Kind kind = Kind::Music;
    std::string trackId;
    std::string channelId;
    std::string parentFolderId;
    std::string name;
    std::string colorHex;
    bool muted = false;
    bool hasMixParams = false;
    double volumeLinear = 1.0;
    double pan = 0.0; // -1.0 .. +1.0
    int midiChannel = 0; // 0..15
    std::vector<S1PluginInstance> instruments;
    std::vector<S1MusicPart> musicParts;
    std::vector<S1AudioEvt> audioEvents;
};

struct S1Timeline {
    std::vector<S1TempoSeg> segs;

    double QnToSec(double qn) const noexcept {
        if (segs.empty()) return qn * 0.5;
        if (qn <= 0.0) return 0.0;
        double accQn = 0.0;
        for (size_t i = 0; i < segs.size(); ++i) {
            const auto& s = segs[i];
            const double spq = (s.secPerQn > 1e-6) ? s.secPerQn : 0.5;
            if (i + 1 < segs.size()) {
                const double nextStart = segs[i + 1].startSec;
                const double segDur = (std::max)(0.0, nextStart - s.startSec);
                const double segQn = segDur / spq;
                if (qn <= accQn + segQn + 1e-9) {
                    return s.startSec + (qn - accQn) * spq;
                }
                accQn += segQn;
            } else {
                return s.startSec + (qn - accQn) * spq;
            }
        }
        return qn * 0.5;
    }

    double SecToQn(double sec) const noexcept {
        if (segs.empty()) return sec * 2.0;
        if (sec <= 0.0) return 0.0;
        double accQn = 0.0;
        for (size_t i = 0; i < segs.size(); ++i) {
            const auto& s = segs[i];
            const double spq = (s.secPerQn > 1e-6) ? s.secPerQn : 0.5;
            if (i + 1 < segs.size() && sec > segs[i + 1].startSec) {
                accQn += (std::max)(0.0, segs[i + 1].startSec - s.startSec) / spq;
            } else {
                return accQn + (std::max)(0.0, sec - s.startSec) / spq;
            }
        }
        return accQn;
    }
};

struct ParsedSong {
    ProjectFormat format = ProjectFormat::StudioOneSong;
    std::wstring songPath;
    std::string songName;
    std::string sourceApp;
    int sampleRate = 48000;
    S1Timeline timeline;
    std::vector<S1TimeSigSeg> timeSigs;
    std::vector<S1Marker> markers;
    std::vector<S1ArrangerSection> arrangerSections;
    std::vector<S1Chord> chords;
    std::vector<S1Lyric> globalLyrics;
    std::vector<S1Track> tracks;

    size_t totalNotes = 0;
    size_t totalCcs = 0;
    size_t totalLyrics = 0;
    size_t musicTrackCount = 0;
    size_t audioTrackCount = 0;
    size_t audioFilesFound = 0;
    size_t instrumentCount = 0;
    size_t presetCount = 0;
    std::vector<std::string> uniqueInstrumentNames;
};

// ============================================================================
// Studio One 五度圈和弦符号解码（实测验证：0=C, +4=E, +5=B, +6=F#, -1=F, -2=Bb）
// ============================================================================
std::string FifthToNoteName(int fifth) {
    static constexpr const char* kSharps[12] = {"C", "C#", "D", "D#", "E", "F", "F#", "G", "G#", "A", "A#", "B"};
    static constexpr const char* kFlats[12] = {"C", "Db", "D", "Eb", "E", "F", "Gb", "G", "Ab", "A", "Bb", "B"};
    const int pc = ((fifth * 7) % 12 + 12) % 12;
    return (fifth < 0) ? kFlats[pc] : kSharps[pc];
}

std::string DecodeS1ChordSymbol(int rootFifth, bool hasBass, int bassFifth, int type, const std::string& intervalsStr) {
    // 解析 12 个半音位（非零即激活）
    uint32_t mask = 0;
    std::istringstream iss(intervalsStr);
    std::string tok;
    int semi = 0;
    while (iss >> tok && semi < 12) {
        if (tok != "0" && tok != "00") {
            mask |= (1u << semi);
        }
        ++semi;
    }

    const bool has2 = (mask & (1u << 2)) != 0;
    const bool hasb3 = (mask & (1u << 3)) != 0;
    const bool has3 = (mask & (1u << 4)) != 0;
    const bool has4 = (mask & (1u << 5)) != 0;
    const bool hasb5 = (mask & (1u << 6)) != 0;
    const bool has5 = (mask & (1u << 7)) != 0;
    const bool hasAug5 = (mask & (1u << 8)) != 0;
    const bool has6 = (mask & (1u << 9)) != 0;
    const bool hasb7 = (mask & (1u << 10)) != 0;
    const bool has7 = (mask & (1u << 11)) != 0;

    std::string qual;
    if (type == 4 || (!has3 && !hasb3 && has2 && has5)) {
        qual = hasb7 ? "7sus2" : "sus2";
    } else if (type == 5 || (!has3 && !hasb3 && has4 && has5)) {
        qual = hasb7 ? "7sus4" : (has7 ? "maj7sus4" : "sus4");
    } else if (type == 2 || (hasb3 && hasb5 && !has5)) {
        if (hasb7) qual = "m7b5";
        else if (has6) qual = "dim7";
        else qual = "dim";
    } else if (type == 3 || (has3 && hasAug5 && !has5)) {
        qual = hasb7 ? "aug7" : (has7 ? "augMaj7" : "aug");
    } else if (type == 1 || (hasb3 && !has3)) {
        if (has7) qual = "mMaj7";
        else if (hasb7) qual = has2 ? "m9" : "m7";
        else if (has6) qual = "m6";
        else if (has2) qual = "madd9";
        else qual = "m";
    } else {
        if (has7) qual = has2 ? "maj9" : "maj7";
        else if (hasb7) qual = has2 ? "9" : "7";
        else if (has6) qual = has2 ? "6/9" : "6";
        else if (has2) qual = "add9";
        else qual = "";
    }

    std::string sym = FifthToNoteName(rootFifth) + qual;
    if (hasBass) {
        const int rPc = ((rootFifth * 7) % 12 + 12) % 12;
        const int bPc = ((bassFifth * 7) % 12 + 12) % 12;
        if (bPc != rPc) {
            sym += "/" + FifthToNoteName(bassFifth);
        }
    }
    return sym;
}

std::string InferPresetTypeFromPathAndBytes(const std::string& path, const std::vector<uint8_t>& bytes, const std::string& hint) {
    if (!hint.empty()) return ToLowerAscii(hint);
    const std::string low = ToLowerAscii(path);
    if (low.size() >= 10 && low.rfind(".vstpreset") == low.size() - 10) return "vstpreset";
    if (low.size() >= 11 && low.rfind(".vst3preset") == low.size() - 11) return "vstpreset";
    if (low.size() >= 4 && low.rfind(".fxp") == low.size() - 4) return "fxp";
    if (low.size() >= 4 && low.rfind(".fxb") == low.size() - 4) return "fxb";
    if (low.size() >= 12 && low.rfind(".clap-preset") == low.size() - 12) return "clap-preset";
    if (bytes.size() >= 4 && std::memcmp(bytes.data(), "VST3", 4) == 0) return "vstpreset";
    if (bytes.size() >= 4 && std::memcmp(bytes.data(), "CcnK", 4) == 0) return "fxp";
    return "raw";
}

void RecordUniqueInstrumentName(ParsedSong& out, const std::string& name) {
    if (name.empty()) return;
    if (std::find(out.uniqueInstrumentNames.begin(), out.uniqueInstrumentNames.end(), name) == out.uniqueInstrumentNames.end()) {
        out.uniqueInstrumentNames.push_back(name);
    }
}

// ============================================================================
// 解析单个 .song 工程文件
// ============================================================================
bool ParseStudioOneSongFile(const std::wstring& songPath, ParsedSong& out, std::string& errOut) {
    out = {};
    out.format = ProjectFormat::StudioOneSong;
    out.songPath = songPath;
    out.sourceApp = "Studio One";
    const std::filesystem::path fp(songPath);
    out.songName = WideToUtf8(fp.stem().wstring());

    zip_internal::ZipArchive zip;
    if (!zip.Open(songPath)) {
        errOut = "无法打开 .song 文件。";
        return false;
    }

    std::string songXmlStr, poolXmlStr;
    if (!zip.ExtractString("Song/song.xml", songXmlStr)) {
        errOut = "归档内未找到 Song/song.xml";
        return false;
    }
    zip.ExtractString("Song/mediapool.xml", poolXmlStr);

    XmlNode songDoc, poolDoc;
    if (!ParseXmlDocument(songXmlStr, songDoc)) {
        errOut = "解析 Song/song.xml 失败";
        return false;
    }

    // 0. 解析音源机架 (Devices/audiosynthfolder.xml + audiosynthsetfolder.xml) 与音乐轨通道路由 (Devices/musictrackdevice.xml)
    std::vector<S1PluginInstance> synths;
    std::unordered_map<std::string, size_t> synthByUid;
    std::unordered_map<std::string, size_t> synthByChanUid;
    std::unordered_map<std::string, size_t> synthByDisplayName;

    auto registerSynthAttrNode = [&](const XmlNode& node) {
        const XmlNode* ghost = node.FindDirectChild("Attributes", "ghostData");
        const XmlNode* devData = node.FindDirectChild("Attributes", "deviceData");
        const XmlNode* classInfo = ghost ? ghost->FindFirst("Attributes", "classInfo") : node.FindFirst("Attributes", "classInfo");
        if (!classInfo && !devData) return;

        S1PluginInstance inst;
        inst.isInstrument = true;
        inst.enabled = true;

        const XmlNode* outerUidNode = node.FindDirectChild("UID", "uniqueID");
        const XmlNode* devClassUidNode = node.FindDirectChild("UID", "deviceClassID");
        const XmlNode* devDataUidNode = devData ? devData->FindDirectChild("UID", "uniqueID") : nullptr;
        const std::string outerUid = outerUidNode ? outerUidNode->Attr("uid") : "";
        const std::string devDataUid = devDataUidNode ? devDataUidNode->Attr("uid") : "";
        const std::string devClassUid = devClassUidNode ? devClassUidNode->Attr("uid") : "";
        inst.instanceUid = !devDataUid.empty() ? devDataUid : outerUid;

        inst.name = classInfo ? classInfo->Attr("name") : "";
        inst.displayName = devData ? devData->Attr("name", inst.name.c_str()) : inst.name;
        if (inst.name.empty()) inst.name = inst.displayName;
        if (inst.name.empty()) return;

        const std::string rawCid = classInfo ? classInfo->Attr("classID", devClassUid.c_str()) : devClassUid;
        const std::string subCat = ToLowerAscii(classInfo ? classInfo->Attr("subCategory") : "");
        const std::string ghostPresetType = ToLowerAscii(ghost ? ghost->Attr("presetType") : "");

        if (const XmlNode* pNode = node.FindDirectChild("String", "presetPath")) {
            inst.presetZipPath = pNode->Attr("text");
            if (!inst.presetZipPath.empty()) {
                zip.Extract(inst.presetZipPath, inst.presetBytes);
            }
        }
        inst.presetType = InferPresetTypeFromPathAndBytes(inst.presetZipPath, inst.presetBytes, ghostPresetType);

        if (subCat.find("vst3") != std::string::npos || inst.presetType == "vstpreset") {
            inst.format = "VST3";
        } else if (subCat.find("clap") != std::string::npos || inst.presetType == "clap-preset") {
            inst.format = "CLAP";
        } else if (subCat.find("vst") != std::string::npos || inst.presetType == "fxp" || inst.presetType == "fxb") {
            inst.format = "VST2";
        } else if (subCat.find("audiounit") != std::string::npos || subCat == "au") {
            inst.format = "AU";
        }

        if (inst.format == "VST3" || inst.format.empty()) {
            inst.classIdHex = NormalizeHexId(rawCid);
            if (inst.classIdHex.size() != 32 && inst.presetBytes.size() >= 40 &&
                std::memcmp(inst.presetBytes.data(), "VST3", 4) == 0) {
                std::string hdrCid(reinterpret_cast<const char*>(inst.presetBytes.data() + 8), 32);
                const std::string normHdr = NormalizeHexId(hdrCid);
                if (normHdr.size() == 32) inst.classIdHex = normHdr;
            }
        } else {
            inst.classIdHex = rawCid;
        }

        const size_t idx = synths.size();
        synths.push_back(std::move(inst));
        if (!devDataUid.empty()) synthByUid[devDataUid] = idx;
        if (!outerUid.empty()) synthByUid[outerUid] = idx;
        if (!synths[idx].displayName.empty()) synthByDisplayName[synths[idx].displayName] = idx;
        if (const XmlNode* scList = node.FindDirectChild("List", "synthChannels")) {
            for (const auto& u : scList->children) {
                if (u.tag == "UID") {
                    const std::string scUid = u.Attr("uid");
                    if (!scUid.empty()) synthByChanUid[scUid] = idx;
                }
            }
        }
    };

    for (const char* synthXmlPath : {"Devices/audiosynthfolder.xml", "Devices/audiosynthsetfolder.xml"}) {
        std::string synthXmlStr;
        if (zip.ExtractString(synthXmlPath, synthXmlStr) && !synthXmlStr.empty()) {
            XmlNode synthDoc;
            if (ParseXmlDocument(synthXmlStr, synthDoc)) {
                auto walkSynths = [&](auto&& self, const XmlNode& n) -> void {
                    if (n.tag == "Attributes" && (n.FindDirectChild("Attributes", "ghostData") || n.FindDirectChild("Attributes", "deviceData"))) {
                        registerSynthAttrNode(n);
                    }
                    for (const auto& c : n.children) self(self, c);
                };
                walkSynths(walkSynths, synthDoc);
            }
        }
    }

    struct ChannelSynthRoute {
        size_t synthIdx = 0;
        int midiChannel = 0;
    };
    std::unordered_map<std::string, ChannelSynthRoute> channelToSynth;
    {
        std::string mtdXmlStr;
        if (zip.ExtractString("Devices/musictrackdevice.xml", mtdXmlStr) && !mtdXmlStr.empty()) {
            XmlNode mtdDoc;
            if (ParseXmlDocument(mtdXmlStr, mtdDoc)) {
                auto walkMtd = [&](auto&& self, const XmlNode& n) -> void {
                    if (n.tag == "MusicTrackChannel") {
                        const XmlNode* uidNode = n.FindDirectChild("UID", "uniqueID");
                        const XmlNode* destConn = n.FindDirectChild("Connection", "destination");
                        const XmlNode* instOutConn = n.FindDirectChild("Connection", "instrumentOut");
                        const std::string chanUid = uidNode ? uidNode->Attr("uid") : "";
                        if (!chanUid.empty() && (destConn || instOutConn)) {
                            bool matched = false;
                            size_t sIdx = 0;
                            int midiCh = 0;
                            if (destConn) {
                                const std::string objId = destConn->Attr("objectID");
                                const size_t slash = objId.find('/');
                                const std::string targetUid = (slash != std::string::npos) ? objId.substr(0, slash) : objId;
                                const std::string portName = (slash != std::string::npos) ? objId.substr(slash + 1) : "";
                                if (portName.rfind("MusicInput", 0) == 0) {
                                    midiCh = std::clamp(std::atoi(portName.c_str() + 10), 0, 15);
                                }
                                auto it = synthByUid.find(targetUid);
                                if (it != synthByUid.end()) {
                                    sIdx = it->second;
                                    matched = true;
                                }
                                if (!matched) {
                                    const std::string fn = destConn->Attr("friendlyName");
                                    const size_t fSlash = fn.find('/');
                                    const std::string devName = (fSlash != std::string::npos) ? fn.substr(0, fSlash) : fn;
                                    auto nit = synthByDisplayName.find(devName);
                                    if (nit != synthByDisplayName.end()) {
                                        sIdx = nit->second;
                                        matched = true;
                                    }
                                }
                            }
                            if (!matched && instOutConn) {
                                const std::string objId = instOutConn->Attr("objectID");
                                const size_t slash = objId.find('/');
                                const std::string scUid = (slash != std::string::npos) ? objId.substr(0, slash) : objId;
                                auto it = synthByChanUid.find(scUid);
                                if (it != synthByChanUid.end()) {
                                    sIdx = it->second;
                                    matched = true;
                                }
                            }
                            if (matched) {
                                channelToSynth[chanUid] = ChannelSynthRoute{sIdx, midiCh};
                            }
                        }
                    }
                    for (const auto& c : n.children) self(self, c);
                };
                walkMtd(walkMtd, mtdDoc);
            }
        }
    }

    // 1. 解析 mediapool.xml：clipID -> musicx 内部路径 / audio 磁盘路径
    std::unordered_map<std::string, std::string> musicClipPaths;
    std::unordered_map<std::string, std::wstring> audioClipPaths;
    if (!poolXmlStr.empty() && ParseXmlDocument(poolXmlStr, poolDoc)) {
        auto walkPool = [&](auto&& self, const XmlNode& node) -> void {
            if (node.tag == "MusicClip") {
                const std::string id = node.Attr("mediaID");
                if (const XmlNode* url = node.FindFirst("Url")) {
                    std::string u = url->Attr("url");
                    if (u.rfind("media:///", 0) == 0) u = u.substr(9);
                    if (!id.empty() && !u.empty()) musicClipPaths[id] = u;
                }
            } else if (node.tag == "AudioClip") {
                const std::string id = node.Attr("mediaID");
                if (const XmlNode* url = node.FindFirst("Url")) {
                    std::string u = url->Attr("url");
                    if (u.rfind("file:///", 0) == 0) u = UrlDecodeUtf8(u.substr(8));
                    std::replace(u.begin(), u.end(), '/', '\\');
                    if (!id.empty() && !u.empty()) {
                        std::filesystem::path ap(Utf8ToWide(u));
                        std::error_code ec;
                        if (!std::filesystem::exists(ap, ec)) {
                            // 工程整体移动后自动回溯同目录 Media/ 下同名音频
                            const auto fname = ap.filename();
                            const auto alt1 = fp.parent_path() / L"Media" / fname;
                            const auto alt2 = fp.parent_path() / fname;
                            if (std::filesystem::exists(alt1, ec)) ap = alt1;
                            else if (std::filesystem::exists(alt2, ec)) ap = alt2;
                        }
                        audioClipPaths[id] = ap.wstring();
                    }
                }
            }
            for (const auto& c : node.children) self(self, c);
        };
        walkPool(walkPool, poolDoc);
    }

    // 2. 解析 timeContext（采样率、TempoMap、TimeSignatureMap）
    if (const XmlNode* tc = songDoc.FindFirst("Attributes", "timeContext")) {
        out.sampleRate = tc->AttrInt("sampleRate", 48000);
        if (const XmlNode* tm = tc->FindFirst("TempoMap")) {
            for (const auto& c : tm->children) {
                if (c.tag == "TempoMapSegment") {
                    S1TempoSeg seg;
                    seg.startSec = c.AttrDouble("start", 0.0);
                    seg.endSec = c.AttrDouble("end", 0.0);
                    seg.secPerQn = c.AttrDouble("tempo", 0.5);
                    if (seg.secPerQn <= 1e-6) seg.secPerQn = 0.5;
                    seg.bpm = std::clamp(60.0 / seg.secPerQn, 10.0, 960.0);
                    out.timeline.segs.push_back(seg);
                }
            }
        }
        if (const XmlNode* tsm = tc->FindFirst("TimeSignatureMap")) {
            for (const auto& c : tsm->children) {
                if (c.tag == "TimeSignatureMapSegment") {
                    S1TimeSigSeg ts;
                    ts.startQn = c.AttrDouble("start", 0.0);
                    ts.num = std::clamp(c.AttrInt("numerator", 4), 1, 64);
                    ts.den = std::clamp(c.AttrInt("denominator", 4), 1, 64);
                    out.timeSigs.push_back(ts);
                }
            }
        }
    }
    if (out.timeline.segs.empty()) {
        out.timeline.segs.push_back(S1TempoSeg{0.0, 1e12, 0.5, 120.0});
    }
    std::sort(out.timeline.segs.begin(), out.timeline.segs.end(),
              [](const S1TempoSeg& a, const S1TempoSeg& b) { return a.startSec < b.startSec; });
    if (out.timeSigs.empty()) {
        out.timeSigs.push_back(S1TimeSigSeg{0.0, 4, 4});
    }
    std::sort(out.timeSigs.begin(), out.timeSigs.end(),
              [](const S1TimeSigSeg& a, const S1TimeSigSeg& b) { return a.startQn < b.startQn; });

    // 3. 解析 Tracks 列表（MarkerTrack / ChordTrack / ArrangerTrack / LyricsTrack / FolderTrack / MediaTrack）
    const XmlNode* tracksList = songDoc.FindFirst("List", "Tracks");
    if (!tracksList) {
        errOut = "Song/song.xml 中未找到 Tracks 列表";
        return false;
    }

    for (const auto& trNode : tracksList->children) {
        if (trNode.tag == "MarkerTrack") {
            for (const auto& m : trNode.children) {
                if (m.tag != "MarkerEvent") continue;
                S1Marker mk;
                mk.startPos = m.AttrDouble("start", 0.0);
                mk.timeFormat = m.AttrInt("timeFormat", 2);
                mk.markerType = m.AttrInt("markerType", 0);
                mk.markerStop = (m.AttrInt("markerStop", 0) != 0);
                mk.name = m.Attr("name", "");
                mk.colorHex = m.Attr("color", "");
                out.markers.push_back(std::move(mk));
            }
        } else if (trNode.tag == "ArrangerTrack") {
            for (const auto& s : trNode.children) {
                if (s.tag == "ArrangerSection" || s.tag == "SectionEvent" || s.tag == "ArrangerEvent") {
                    S1ArrangerSection sec;
                    sec.startPos = s.AttrDouble("start", 0.0);
                    sec.lengthPos = s.AttrDouble("length", 0.0);
                    sec.timeFormat = s.AttrInt("timeFormat", 2);
                    sec.name = s.Attr("name", "段落");
                    sec.colorHex = s.Attr("color", trNode.Attr("color", "FFCB7300").c_str());
                    if (sec.lengthPos > 0.01) out.arrangerSections.push_back(std::move(sec));
                }
            }
        } else if (trNode.tag == "ChordTrack") {
            for (const auto& ce : trNode.children) {
                if (ce.tag != "ChordEvent") continue;
                const XmlNode* ca = ce.FindFirst("Attributes", "chord");
                if (!ca) ca = ce.FindFirst("Attributes");
                if (!ca) continue;
                S1Chord ch;
                const double rawStart = ce.AttrDouble("start", 0.0);
                const double rawLen = ce.AttrDouble("length", 4.0);
                const int tf = ce.AttrInt("timeFormat", 2);
                ch.startQn = (tf == 0) ? out.timeline.SecToQn(rawStart) : rawStart;
                ch.lengthQn = (tf == 0) ? (std::max)(0.25, out.timeline.SecToQn(rawStart + rawLen) - ch.startQn) : (std::max)(0.25, rawLen);
                const int rootF = ca->AttrInt("root", 0);
                const bool hasBass = ca->attrs.find("bass") != ca->attrs.end();
                const int bassF = hasBass ? ca->AttrInt("bass", rootF) : rootF;
                const int type = ca->AttrInt("type", 0);
                ch.symbol = DecodeS1ChordSymbol(rootF, hasBass, bassF, type, ca->Attr("intervals", ""));
                out.chords.push_back(std::move(ch));
            }
        } else if (trNode.tag == "LyricsTrack") {
            auto walkLyr = [&](auto&& self, const XmlNode& n) -> void {
                if (n.tag == "LyricEvent" || n.tag == "LyricsEvent" || n.tag == "Event") {
                    const std::string txt = Trim(n.Attr("text", n.Attr("lyric", "").c_str()));
                    if (!txt.empty()) {
                        const double st = n.AttrDouble("start", 0.0);
                        const int tf = n.AttrInt("timeFormat", 2);
                        out.globalLyrics.push_back(S1Lyric{(tf == 0) ? out.timeline.SecToQn(st) : st, txt});
                    }
                }
                for (const auto& c : n.children) self(self, c);
            };
            walkLyr(walkLyr, trNode);
        } else if (trNode.tag == "FolderTrack") {
            S1Track tr;
            tr.kind = S1Track::Kind::Folder;
            tr.trackId = trNode.Attr("trackID");
            tr.parentFolderId = trNode.Attr("parentFolder");
            tr.name = trNode.Attr("name", "文件夹");
            tr.colorHex = trNode.Attr("color", "FF606878");
            tr.muted = (trNode.AttrInt("mute", 0) != 0);
            out.tracks.push_back(std::move(tr));
        } else if (trNode.tag == "MediaTrack") {
            const std::string mtype = trNode.Attr("mediaType");
            if (mtype != "Music" && mtype != "Audio") continue;

            S1Track tr;
            tr.kind = (mtype == "Music") ? S1Track::Kind::Music : S1Track::Kind::Audio;
            tr.trackId = trNode.Attr("trackID");
            tr.parentFolderId = trNode.Attr("parentFolder");
            tr.name = trNode.Attr("name", (mtype == "Music") ? "MIDI 轨" : "音频轨");
            tr.colorHex = trNode.Attr("color", "");
            tr.muted = (trNode.AttrInt("mute", 0) != 0);

            if (const XmlNode* chUidNode = trNode.FindDirectChild("UID", "channelID")) {
                tr.channelId = chUidNode->Attr("uid");
                if (tr.kind == S1Track::Kind::Music && !tr.channelId.empty()) {
                    auto rit = channelToSynth.find(tr.channelId);
                    if (rit != channelToSynth.end() && rit->second.synthIdx < synths.size()) {
                        const auto& synth = synths[rit->second.synthIdx];
                        tr.instruments.push_back(synth);
                        tr.midiChannel = rit->second.midiChannel;
                        ++out.instrumentCount;
                        if (!synth.presetBytes.empty()) ++out.presetCount;
                        RecordUniqueInstrumentName(out, synth.name);
                    }
                }
            }

            if (const XmlNode* evList = trNode.FindFirst("List", "Events")) {
                for (const auto& ev : evList->children) {
                    if (ev.tag == "MusicPart") {
                        S1MusicPart mp;
                        mp.name = ev.Attr("name", tr.name.c_str());
                        mp.clipId = ev.Attr("clipID");
                        mp.startPos = ev.AttrDouble("start", 0.0);
                        mp.lengthPos = ev.AttrDouble("length", 4.0);
                        mp.offsetPos = ev.AttrDouble("offset", 0.0);
                        mp.timeFormat = ev.AttrInt("timeFormat", 2);
                        mp.transpose = ev.AttrInt("transpose", 0);

                        const double partStartQn = (mp.timeFormat == 0) ? out.timeline.SecToQn(mp.startPos) : mp.startPos;
                        const double partLenQn = (mp.timeFormat == 0)
                                                     ? (std::max)(0.25, out.timeline.SecToQn(mp.startPos + mp.lengthPos) - partStartQn)
                                                     : (std::max)(0.25, mp.lengthPos);
                        const double offsetQn = (mp.offsetPos > 1e-6)
                                                    ? ((mp.timeFormat == 0) ? out.timeline.SecToQn(mp.offsetPos) : mp.offsetPos)
                                                    : 0.0;

                        // 解码关联的 .musicx (UBJSON)
                        auto mit = musicClipPaths.find(mp.clipId);
                        if (mit != musicClipPaths.end()) {
                            std::vector<uint8_t> mxBytes;
                            if (zip.Extract(mit->second, mxBytes) && !mxBytes.empty()) {
                                UbValue rootUb;
                                UbjsonReader ur(mxBytes.data(), mxBytes.size());
                                if (ur.Parse(rootUb)) {
                                    // 音符事件（Studio One UBJSON 会省略等于默认 0 的 start/pitch 字段，缺省必须按 0.0 处理）
                                    if (const UbValue* evArr = rootUb.Field("events"); evArr && evArr->kind == UbValue::Kind::Array) {
                                        for (const auto& ne : evArr->arr) {
                                            if (ne.kind != UbValue::Kind::Object) continue;
                                            const UbValue* vp = ne.Field("pitch");
                                            const UbValue* vs = ne.Field("start");
                                            const UbValue* vl = ne.Field("length");
                                            const UbValue* vid = ne.Field("noteId");
                                            if (!vp && !vl && !vid) continue;
                                            const double rawStart = vs ? vs->AsDouble(0.0) : 0.0;
                                            const double relQn = rawStart - offsetQn;
                                            const double lenQn = (std::max)(0.02, vl ? vl->AsDouble(0.25) : 0.25);
                                            if (offsetQn > 1e-6 && (relQn < -1e-4 || relQn >= partLenQn + 1e-4)) continue;
                                            S1Note n;
                                            n.relQn = (std::max)(0.0, relQn);
                                            n.lengthQn = lenQn;
                                            n.pitch = std::clamp(static_cast<int>(vp ? vp->AsInt(0) : 0) + mp.transpose, 0, 127);
                                            const double vNorm = ne.Field("velocity") ? ne.Field("velocity")->AsDouble(0.75) : 0.75;
                                            n.velocity = std::clamp(static_cast<int>(std::lround(vNorm * 127.0)), 1, 127);
                                            mp.notes.push_back(n);
                                        }
                                        out.totalNotes += mp.notes.size();
                                    }
                                    // 控制器包络（CC64 延音踏板 / CC1 / CC11 / 弯音 / PC）
                                    if (const UbValue* envArr = rootUb.Field("envelopes"); envArr && envArr->kind == UbValue::Kind::Array) {
                                        for (const auto& env : envArr->arr) {
                                            const UbValue* idv = env.Field("identity");
                                            const UbValue* pts = env.Field("events");
                                            if (!idv || idv->kind != UbValue::Kind::String || !pts || pts->kind != UbValue::Kind::Array) continue;
                                            if (idv->sVal.rfind("Control/", 0) != 0) continue;
                                            const int ctrlId = std::atoi(idv->sVal.c_str() + 8);
                                            for (const auto& pt : pts->arr) {
                                                const double rawRel = pt.Field("start") ? pt.Field("start")->AsDouble(0.0) : 0.0;
                                                const double rel = rawRel - offsetQn;
                                                if (offsetQn > 1e-6 && (rel < -1e-4 || rel > partLenQn + 1e-4)) continue;
                                                const double val = pt.Field("value") ? pt.Field("value")->AsDouble(0.0) : 0.0;
                                                S1Cc cc;
                                                cc.relQn = (std::max)(0.0, rel);
                                                if (ctrlId >= 0 && ctrlId <= 127) {
                                                    cc.kind = 0;
                                                    cc.ccNum = ctrlId;
                                                    cc.value = std::clamp(static_cast<int>(std::lround(val * 127.0)), 0, 127);
                                                } else if (ctrlId == 128) {
                                                    cc.kind = 1;
                                                    cc.value = std::clamp(static_cast<int>(std::lround(val * 16383.0)), 0, 16383);
                                                } else if (ctrlId == 129) {
                                                    cc.kind = 2;
                                                    cc.value = std::clamp(static_cast<int>(std::lround(val * 127.0)), 0, 127);
                                                } else if (ctrlId == 130) {
                                                    cc.kind = 3;
                                                    cc.value = std::clamp(static_cast<int>(std::lround(val * 127.0)), 0, 127);
                                                } else {
                                                    continue;
                                                }
                                                mp.ccs.push_back(cc);
                                            }
                                        }
                                        out.totalCcs += mp.ccs.size();
                                    }
                                    // 内嵌歌词事件（旋律轨 .musicx 内的 lyrics.events）
                                    if (const UbValue* lyrObj = rootUb.Field("lyrics")) {
                                        const UbValue* lyrArr = (lyrObj->kind == UbValue::Kind::Array)
                                                                    ? lyrObj
                                                                    : lyrObj->Field("events");
                                        if (lyrArr && lyrArr->kind == UbValue::Kind::Array) {
                                            for (const auto& le : lyrArr->arr) {
                                                const UbValue* tv = le.Field("text");
                                                if (!tv || tv->kind != UbValue::Kind::String || tv->sVal.empty()) continue;
                                                const double rawRel = le.Field("start") ? le.Field("start")->AsDouble(0.0) : 0.0;
                                                const double rel = rawRel - offsetQn;
                                                if (offsetQn > 1e-6 && (rel < -1e-4 || rel > partLenQn + 1e-4)) continue;
                                                mp.lyrics.push_back(S1Lyric{partStartQn + (std::max)(0.0, rel), tv->sVal});
                                            }
                                        }
                                    }
                                }
                            }
                        }
                        tr.musicParts.push_back(std::move(mp));
                    } else if (ev.tag == "AudioEvent") {
                        S1AudioEvt ae;
                        ae.name = ev.Attr("name", tr.name.c_str());
                        ae.clipId = ev.Attr("clipID");
                        ae.startPos = ev.AttrDouble("start", 0.0);
                        ae.lengthPos = ev.AttrDouble("length", 0.0);
                        ae.timeFormat = ev.AttrInt("timeFormat", 0);
                        ae.speed = (std::max)(0.05, ev.AttrDouble("speed", 1.0));
                        ae.pitchSemis = ev.AttrDouble("transpose", 0.0) + ev.AttrDouble("tune", 0.0) / 100.0;
                        auto ait = audioClipPaths.find(ae.clipId);
                        if (ait != audioClipPaths.end()) {
                            ae.resolvedPath = ait->second;
                            std::error_code ec;
                            if (std::filesystem::exists(ae.resolvedPath, ec)) ++out.audioFilesFound;
                        }
                        tr.audioEvents.push_back(std::move(ae));
                    }
                }
            }

            if (tr.kind == S1Track::Kind::Music) ++out.musicTrackCount;
            else if (tr.kind == S1Track::Kind::Audio) ++out.audioTrackCount;
            out.tracks.push_back(std::move(tr));
        }
    }

    std::sort(out.chords.begin(), out.chords.end(), [](const S1Chord& a, const S1Chord& b) { return a.startQn < b.startQn; });
    std::sort(out.markers.begin(), out.markers.end(), [](const S1Marker& a, const S1Marker& b) { return a.startPos < b.startPos; });

    out.totalLyrics = out.globalLyrics.size();
    for (const auto& t : out.tracks) {
        for (const auto& mp : t.musicParts) out.totalLyrics += mp.lyrics.size();
    }

    return true;
}

// ============================================================================
// 解析开放标准 .dawproject 工程文件（Bitwig / Studio One / Cubase 互通规范 v1.0）
// ============================================================================
bool ParseDawProjectFile(const std::wstring& projPath, ParsedSong& out, std::string& errOut) {
    out = {};
    out.format = ProjectFormat::DawProject;
    out.songPath = projPath;
    out.sourceApp = "DAWproject";
    const std::filesystem::path fp(projPath);
    out.songName = WideToUtf8(fp.stem().wstring());

    zip_internal::ZipArchive zip;
    if (!zip.Open(projPath)) {
        errOut = "无法打开 .dawproject 文件。";
        return false;
    }

    std::string projXmlStr, metaXmlStr;
    if (!zip.ExtractString("project.xml", projXmlStr)) {
        errOut = "未找到 project.xml。";
        return false;
    }
    zip.ExtractString("metadata.xml", metaXmlStr);

    if (!metaXmlStr.empty()) {
        XmlNode metaDoc;
        if (ParseXmlDocument(metaXmlStr, metaDoc)) {
            if (const XmlNode* title = metaDoc.FindFirst("Title")) {
                const std::string t = Trim(title->text);
                if (!t.empty()) out.songName = t;
            }
        }
    }

    XmlNode projDoc;
    if (!ParseXmlDocument(projXmlStr, projDoc)) {
        errOut = "解析 project.xml 失败";
        return false;
    }

    const XmlNode* projRoot = projDoc.FindFirst("Project");
    if (!projRoot) projRoot = &projDoc;

    if (const XmlNode* appNode = projRoot->FindFirst("Application")) {
        const std::string appName = appNode->Attr("name");
        const std::string appVer = appNode->Attr("version");
        if (!appName.empty()) {
            out.sourceApp = appVer.empty() ? appName : (appName + " " + appVer);
        }
    }

    // 1. 解析初始速度与拍号 (Transport) 及速度/拍号自动化 (Arrangement)
    double initBpm = 120.0;
    int initNum = 4, initDen = 4;
    if (const XmlNode* trsp = projRoot->FindFirst("Transport")) {
        if (const XmlNode* tempo = trsp->FindFirst("Tempo")) {
            const double v = tempo->AttrDouble("value", 120.0);
            if (v > 1.0) initBpm = std::clamp(v, 10.0, 960.0);
        }
        if (const XmlNode* ts = trsp->FindFirst("TimeSignature")) {
            initNum = std::clamp(ts->AttrInt("numerator", 4), 1, 64);
            initDen = std::clamp(ts->AttrInt("denominator", 4), 1, 64);
        }
    }

    const XmlNode* arrangement = projRoot->FindDirectChild("Arrangement");
    if (!arrangement) arrangement = projRoot->FindFirst("Arrangement");
    const std::string arrTimeUnit = arrangement ? ToLowerAscii(arrangement->Attr("timeUnit", "beats")) : "beats";

    if (arrangement) {
        if (const XmlNode* ta = arrangement->FindFirst("TempoAutomation")) {
            const std::string tu = ToLowerAscii(ta->Attr("timeUnit", arrTimeUnit.c_str()));
            struct RawTempoPt {
                double t = 0.0;
                double bpm = 120.0;
            };
            std::vector<RawTempoPt> pts;
            for (const auto& c : ta->children) {
                if (c.tag == "RealPoint" || c.tag == "Point") {
                    const double t = c.AttrDouble("time", 0.0);
                    const double v = c.AttrDouble("value", initBpm);
                    if (v > 1.0) pts.push_back(RawTempoPt{(std::max)(0.0, t), std::clamp(v, 10.0, 960.0)});
                }
            }
            std::sort(pts.begin(), pts.end(), [](const RawTempoPt& a, const RawTempoPt& b) { return a.t < b.t; });
            if (!pts.empty()) {
                if (pts.front().t > 1e-4) {
                    pts.insert(pts.begin(), RawTempoPt{0.0, initBpm});
                }
                if (tu == "seconds") {
                    for (const auto& p : pts) {
                        out.timeline.segs.push_back(S1TempoSeg{p.t, 0.0, 60.0 / p.bpm, p.bpm});
                    }
                } else {
                    double curSec = 0.0;
                    double prevBeat = 0.0;
                    double prevSpq = 60.0 / pts.front().bpm;
                    for (size_t i = 0; i < pts.size(); ++i) {
                        if (i > 0) {
                            curSec += (std::max)(0.0, pts[i].t - prevBeat) * prevSpq;
                        }
                        const double spq = 60.0 / pts[i].bpm;
                        out.timeline.segs.push_back(S1TempoSeg{curSec, 0.0, spq, pts[i].bpm});
                        prevBeat = pts[i].t;
                        prevSpq = spq;
                    }
                }
            }
        }
    }
    if (out.timeline.segs.empty()) {
        out.timeline.segs.push_back(S1TempoSeg{0.0, 1e12, 60.0 / initBpm, initBpm});
    }
    std::sort(out.timeline.segs.begin(), out.timeline.segs.end(),
              [](const S1TempoSeg& a, const S1TempoSeg& b) { return a.startSec < b.startSec; });

    if (arrangement) {
        if (const XmlNode* tsa = arrangement->FindFirst("TimeSignatureAutomation")) {
            const std::string tu = ToLowerAscii(tsa->Attr("timeUnit", arrTimeUnit.c_str()));
            for (const auto& c : tsa->children) {
                if (c.tag == "TimeSignaturePoint") {
                    const double rawT = (std::max)(0.0, c.AttrDouble("time", 0.0));
                    const double qn = (tu == "seconds") ? out.timeline.SecToQn(rawT) : rawT;
                    S1TimeSigSeg ts;
                    ts.startQn = qn;
                    ts.num = std::clamp(c.AttrInt("numerator", initNum), 1, 64);
                    ts.den = std::clamp(c.AttrInt("denominator", initDen), 1, 64);
                    out.timeSigs.push_back(ts);
                }
            }
        }
    }
    if (out.timeSigs.empty()) {
        out.timeSigs.push_back(S1TimeSigSeg{0.0, initNum, initDen});
    }
    std::sort(out.timeSigs.begin(), out.timeSigs.end(),
              [](const S1TimeSigSeg& a, const S1TimeSigSeg& b) { return a.startQn < b.startQn; });

    auto collectMarkersNode = [&](const XmlNode& mkNode, const std::string& fallbackTu) {
        const std::string tu = ToLowerAscii(mkNode.Attr("timeUnit", fallbackTu.c_str()));
        const int tf = (tu == "seconds") ? 0 : 2;
        for (const auto& m : mkNode.children) {
            if (m.tag != "Marker") continue;
            S1Marker mk;
            mk.startPos = (std::max)(0.0, m.AttrDouble("time", 0.0));
            mk.timeFormat = tf;
            mk.name = m.Attr("name", "");
            mk.colorHex = m.Attr("color", "");
            out.markers.push_back(std::move(mk));
        }
    };

    if (arrangement) {
        if (const XmlNode* mkNode = arrangement->FindDirectChild("Markers")) {
            collectMarkersNode(*mkNode, arrTimeUnit);
        }
        // 兼容部分 DAW 扩展写入的 <Chords><Chord .../></Chords>
        if (const XmlNode* chNode = arrangement->FindFirst("Chords")) {
            const std::string tu = ToLowerAscii(chNode->Attr("timeUnit", arrTimeUnit.c_str()));
            for (const auto& c : chNode->children) {
                if (c.tag != "Chord") continue;
                const std::string sym = Trim(c.Attr("symbol", c.Attr("name", "").c_str()));
                if (sym.empty()) continue;
                const double rawSt = (std::max)(0.0, c.AttrDouble("time", 0.0));
                const double rawDur = c.AttrDouble("duration", 4.0);
                S1Chord ch;
                ch.startQn = (tu == "seconds") ? out.timeline.SecToQn(rawSt) : rawSt;
                ch.lengthQn = (tu == "seconds")
                                  ? (std::max)(0.25, out.timeline.SecToQn(rawSt + (std::max)(0.05, rawDur)) - ch.startQn)
                                  : (std::max)(0.25, rawDur);
                ch.symbol = sym;
                out.chords.push_back(std::move(ch));
            }
        }
    }

    // 2. 解析轨道结构、混音参数与 VST3/VST2/CLAP 乐器插件 (Structure)
    std::unordered_map<std::string, size_t> trackIdToIndex;
    std::unordered_map<std::string, size_t> channelIdToTrackIndex;

    auto parseDeviceNode = [&](const XmlNode& dev, bool trackIsNotes, S1PluginInstance& instOut) -> bool {
        if (dev.tag == "Vst3Plugin") instOut.format = "VST3";
        else if (dev.tag == "Vst2Plugin") instOut.format = "VST2";
        else if (dev.tag == "ClapPlugin") instOut.format = "CLAP";
        else if (dev.tag == "AuPlugin") instOut.format = "AU";
        else return false;

        const std::string role = ToLowerAscii(dev.Attr("deviceRole", ""));
        const bool isInst = (role == "instrument") || (role.empty() && trackIsNotes);
        if (!isInst) return false;

        instOut.isInstrument = true;
        instOut.instanceUid = dev.Attr("id");
        instOut.name = dev.Attr("deviceName", dev.Attr("name", "").c_str());
        instOut.displayName = dev.Attr("name", instOut.name.c_str());
        instOut.vendor = dev.Attr("deviceVendor", "");
        if (instOut.name.empty()) return false;

        const std::string rawId = dev.Attr("deviceID");
        if (instOut.format == "VST3") {
            instOut.classIdHex = NormalizeHexId(rawId);
        } else {
            instOut.classIdHex = rawId;
        }

        if (const XmlNode* en = dev.FindDirectChild("Enabled")) {
            instOut.enabled = en->AttrBool("value", true);
        }
        if (const XmlNode* st = dev.FindDirectChild("State")) {
            const std::string stPath = st->Attr("path", st->Attr("file", "").c_str());
            const bool isExt = st->AttrBool("external", false);
            instOut.presetZipPath = stPath;
            if (!stPath.empty()) {
                if (!isExt) {
                    zip.Extract(stPath, instOut.presetBytes);
                } else {
                    std::filesystem::path ep(Utf8ToWide(UrlDecodeUtf8(stPath)));
                    if (ep.is_relative()) ep = fp.parent_path() / ep;
                    std::ifstream ifs(ep, std::ios::binary | std::ios::ate);
                    if (ifs.is_open()) {
                        const auto sz = ifs.tellg();
                        if (sz > 0 && sz < 64LL * 1024 * 1024) {
                            instOut.presetBytes.resize(static_cast<size_t>(sz));
                            ifs.seekg(0, std::ios::beg);
                            if (!ifs.read(reinterpret_cast<char*>(instOut.presetBytes.data()), sz)) {
                                instOut.presetBytes.clear();
                            }
                        }
                    }
                }
            }
        }
        instOut.presetType = InferPresetTypeFromPathAndBytes(instOut.presetZipPath, instOut.presetBytes, "");
        if (instOut.format == "VST3" && instOut.classIdHex.size() != 32 &&
            instOut.presetBytes.size() >= 40 && std::memcmp(instOut.presetBytes.data(), "VST3", 4) == 0) {
            std::string hdrCid(reinterpret_cast<const char*>(instOut.presetBytes.data() + 8), 32);
            const std::string normHdr = NormalizeHexId(hdrCid);
            if (normHdr.size() == 32) instOut.classIdHex = normHdr;
        }
        return true;
    };

    if (const XmlNode* structure = projRoot->FindDirectChild("Structure")) {
        auto walkTracks = [&](auto&& self, const XmlNode& parentNode, const std::string& parentFolderId) -> void {
            for (const auto& c : parentNode.children) {
                if (c.tag != "Track") continue;
                const XmlNode* chNode = c.FindDirectChild("Channel");
                if (chNode && ToLowerAscii(chNode->Attr("role")) == "master") {
                    continue; // REAPER 自带主输出轨，跳过 Master
                }

                const std::string ct = ToLowerAscii(c.Attr("contentType", ""));
                bool hasChildTracks = false;
                for (const auto& sub : c.children) {
                    if (sub.tag == "Track") { hasChildTracks = true; break; }
                }
                const bool isFolder = hasChildTracks || (ct.find("tracks") != std::string::npos);
                const bool isAudioHint = (ct.find("audio") != std::string::npos) && (ct.find("notes") == std::string::npos);
                const bool isNotesHint = (ct.find("notes") != std::string::npos) || (!isFolder && !isAudioHint);

                S1Track tr;
                tr.kind = isFolder ? S1Track::Kind::Folder : (isAudioHint ? S1Track::Kind::Audio : S1Track::Kind::Music);
                tr.trackId = c.Attr("id");
                if (tr.trackId.empty()) tr.trackId = "dp_tr_" + std::to_string(out.tracks.size());
                tr.parentFolderId = parentFolderId;
                tr.name = c.Attr("name", isFolder ? "文件夹" : (isAudioHint ? "音频轨" : "乐器轨"));
                tr.colorHex = c.Attr("color", "");

                if (chNode) {
                    tr.channelId = chNode->Attr("id");
                    if (const XmlNode* mute = chNode->FindDirectChild("Mute")) {
                        tr.muted = mute->AttrBool("value", false);
                    }
                    if (const XmlNode* vol = chNode->FindDirectChild("Volume")) {
                        const double v = vol->AttrDouble("value", 1.0);
                        const std::string unit = ToLowerAscii(vol->Attr("unit", "linear"));
                        tr.volumeLinear = (unit == "decibel") ? std::pow(10.0, v / 20.0) : v;
                        tr.volumeLinear = std::clamp(tr.volumeLinear, 0.0, 4.0);
                        tr.hasMixParams = true;
                    }
                    if (const XmlNode* pan = chNode->FindDirectChild("Pan")) {
                        const double v = pan->AttrDouble("value", 0.5);
                        const std::string unit = ToLowerAscii(pan->Attr("unit", "normalized"));
                        if (pan->HasAttr("min") && pan->HasAttr("max")) {
                            const double mn = pan->AttrDouble("min", 0.0);
                            const double mx = pan->AttrDouble("max", 1.0);
                            tr.pan = (mx > mn + 1e-6) ? std::clamp(2.0 * (v - mn) / (mx - mn) - 1.0, -1.0, 1.0) : 0.0;
                        } else if (unit == "normalized" && v >= 0.0 && v <= 1.0) {
                            tr.pan = std::clamp(v * 2.0 - 1.0, -1.0, 1.0);
                        } else {
                            tr.pan = std::clamp(v, -1.0, 1.0);
                        }
                        tr.hasMixParams = true;
                    }
                    if (const XmlNode* devs = chNode->FindDirectChild("Devices")) {
                        for (const auto& d : devs->children) {
                            S1PluginInstance inst;
                            if (parseDeviceNode(d, isNotesHint, inst)) {
                                ++out.instrumentCount;
                                if (!inst.presetBytes.empty()) ++out.presetCount;
                                RecordUniqueInstrumentName(out, inst.name);
                                tr.instruments.push_back(std::move(inst));
                            }
                        }
                    }
                }

                const size_t idx = out.tracks.size();
                trackIdToIndex[tr.trackId] = idx;
                if (!tr.channelId.empty()) channelIdToTrackIndex[tr.channelId] = idx;
                out.tracks.push_back(std::move(tr));

                if (hasChildTracks) {
                    self(self, c, out.tracks[idx].trackId);
                }
            }
        };
        walkTracks(walkTracks, *structure, "");
    }

    // 3. 解析时间轴内容 (Arrangement -> Lanes -> Clips / Notes / Audio / Warps / Points)
    std::filesystem::path extractedMediaDir;
    std::unordered_map<std::string, std::wstring> extractedMediaCache;

    auto resolveAudioFilePath = [&](const std::string& rawPath, bool isExternal) -> std::wstring {
        if (rawPath.empty()) return {};
        const std::string decoded = UrlDecodeUtf8(rawPath);
        if (isExternal) {
            std::string u = decoded;
            if (u.rfind("file:///", 0) == 0) u = u.substr(8);
            std::replace(u.begin(), u.end(), '/', '\\');
            std::filesystem::path ap(Utf8ToWide(u));
            if (ap.is_relative()) ap = fp.parent_path() / ap;
            std::error_code ec;
            if (!std::filesystem::exists(ap, ec)) {
                const auto alt = fp.parent_path() / ap.filename();
                if (std::filesystem::exists(alt, ec)) ap = alt;
            }
            return ap.wstring();
        }
        auto cit = extractedMediaCache.find(rawPath);
        if (cit != extractedMediaCache.end()) return cit->second;

        std::vector<uint8_t> bytes;
        if (!zip.Extract(rawPath, bytes) || bytes.empty()) return {};

        if (extractedMediaDir.empty()) {
            std::error_code ec;
            const std::wstring dirName = SanitizeFileNameW(Utf8ToWide(out.songName)) + L"_Media";
            extractedMediaDir = fp.parent_path() / dirName;
            std::filesystem::create_directories(extractedMediaDir, ec);
            if (ec) {
                wchar_t tmpBuf[MAX_PATH] = {};
                GetTempPathW(MAX_PATH, tmpBuf);
                extractedMediaDir = std::filesystem::path(tmpBuf) / L"RMF_DawProject_Media" / dirName;
                std::filesystem::create_directories(extractedMediaDir, ec);
            }
        }
        std::filesystem::path rel(Utf8ToWide(decoded));
        std::wstring fname = SanitizeFileNameW(rel.filename().wstring());
        std::filesystem::path dst = extractedMediaDir / fname;
        // 若同名文件已存在但大小不同，附加序号避免覆盖冲突
        std::error_code ec;
        if (std::filesystem::exists(dst, ec) && std::filesystem::file_size(dst, ec) != bytes.size()) {
            const std::wstring stem = dst.stem().wstring();
            const std::wstring ext = dst.extension().wstring();
            for (int k = 1; k < 999; ++k) {
                auto cand = extractedMediaDir / (stem + L"_" + std::to_wstring(k) + ext);
                if (!std::filesystem::exists(cand, ec)) { dst = cand; break; }
            }
        }
        if (!std::filesystem::exists(dst, ec)) {
            std::ofstream ofs(dst, std::ios::binary | std::ios::trunc);
            if (ofs.is_open()) {
                ofs.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
            }
        }
        extractedMediaCache[rawPath] = dst.wstring();
        return dst.wstring();
    };

    auto toQn = [&](double val, bool isSec) -> double {
        return isSec ? out.timeline.SecToQn(val) : val;
    };

    auto collectNotesAndCcInSubtree = [&](const XmlNode& root,
                                          double clipStartQn,
                                          double playStartVal,
                                          double clipDurQn,
                                          bool contentIsSec,
                                          double loopStartVal,
                                          double loopEndVal,
                                          S1MusicPart& mp) {
        const double clipStartSec = out.timeline.QnToSec(clipStartQn);
        const double playStartQn = contentIsSec ? out.timeline.SecToQn(playStartVal) : playStartVal;
        const double loopStartQn = contentIsSec ? out.timeline.SecToQn(loopStartVal) : loopStartVal;
        const double loopEndQn = contentIsSec ? out.timeline.SecToQn(loopEndVal) : loopEndVal;
        const bool hasLoop = (loopEndQn > loopStartQn + 0.05) && (clipDurQn > (loopEndQn - loopStartQn) + 0.05);
        const double loopLenQn = hasLoop ? (loopEndQn - loopStartQn) : 0.0;

        auto walkContent = [&](auto&& self, const XmlNode& n, bool curSec) -> void {
            const std::string tu = ToLowerAscii(n.Attr("timeUnit", ""));
            if (tu == "seconds") curSec = true;
            else if (tu == "beats") curSec = false;

            if (n.tag == "Note") {
                const double rawT = n.AttrDouble("time", 0.0);
                const double rawD = n.AttrDouble("duration", 0.25);
                const int key = std::clamp(n.AttrInt("key", 60), 0, 127);
                const double velRaw = n.AttrDouble("vel", 0.78);
                const int vel = (velRaw <= 1.001)
                                    ? std::clamp(static_cast<int>(std::lround(velRaw * 127.0)), 1, 127)
                                    : std::clamp(static_cast<int>(std::lround(velRaw)), 1, 127);

                double noteQn = curSec ? (out.timeline.SecToQn(clipStartSec + rawT) - clipStartQn) : rawT;
                double durQn = curSec ? (std::max)(0.02, out.timeline.SecToQn(clipStartSec + rawT + rawD) - out.timeline.SecToQn(clipStartSec + rawT)) : (std::max)(0.02, rawD);

                if (hasLoop && noteQn >= loopStartQn - 1e-4 && noteQn < loopEndQn + 1e-4) {
                    const double firstRel = noteQn - playStartQn;
                    for (int rep = 0; rep < 256; ++rep) {
                        const double rel = firstRel + rep * loopLenQn;
                        if (rel >= clipDurQn - 1e-4) break;
                        if (rel + durQn > 1e-4) {
                            const double clStart = (std::max)(0.0, rel);
                            const double clEnd = (std::min)(clipDurQn, rel + durQn);
                            if (clEnd > clStart + 0.01) {
                                mp.notes.push_back(S1Note{clStart, clEnd - clStart, key, vel});
                            }
                        }
                    }
                } else {
                    const double rel = noteQn - playStartQn;
                    if (clipDurQn <= 0.0 || (rel < clipDurQn + 1e-4 && rel + durQn > -1e-4)) {
                        const double clStart = (std::max)(0.0, rel);
                        const double clEnd = (clipDurQn > 0.0) ? (std::min)(clipDurQn, rel + durQn) : (rel + durQn);
                        if (clEnd > clStart + 0.01) {
                            mp.notes.push_back(S1Note{clStart, clEnd - clStart, key, vel});
                        }
                    }
                }
                return;
            }
            if (n.tag == "Points") {
                if (const XmlNode* tgt = n.FindDirectChild("Target")) {
                    const std::string expr = ToLowerAscii(tgt->Attr("expression"));
                    const int ctrl = tgt->AttrInt("controller", -1);
                    if (expr == "channelcontroller" && ctrl >= 0 && ctrl <= 127) {
                        for (const auto& pt : n.children) {
                            if (pt.tag != "RealPoint" && pt.tag != "Point" && pt.tag != "IntegerPoint") continue;
                            const double rawT = pt.AttrDouble("time", 0.0);
                            const double rawV = pt.AttrDouble("value", 0.0);
                            const double relQn = (curSec ? (out.timeline.SecToQn(clipStartSec + rawT) - clipStartQn) : rawT) - playStartQn;
                            if (relQn < -1e-4 || (clipDurQn > 0.0 && relQn > clipDurQn + 1e-4)) continue;
                            const int v127 = (rawV <= 1.001)
                                                 ? std::clamp(static_cast<int>(std::lround(rawV * 127.0)), 0, 127)
                                                 : std::clamp(static_cast<int>(std::lround(rawV)), 0, 127);
                            mp.ccs.push_back(S1Cc{(std::max)(0.0, relQn), 0, ctrl, v127});
                        }
                    } else if (expr == "channelpressure") {
                        for (const auto& pt : n.children) {
                            if (pt.tag != "RealPoint" && pt.tag != "Point") continue;
                            const double rawT = pt.AttrDouble("time", 0.0);
                            const double rawV = pt.AttrDouble("value", 0.0);
                            const double relQn = (curSec ? (out.timeline.SecToQn(clipStartSec + rawT) - clipStartQn) : rawT) - playStartQn;
                            if (relQn < -1e-4 || (clipDurQn > 0.0 && relQn > clipDurQn + 1e-4)) continue;
                            const int v127 = std::clamp(static_cast<int>(std::lround(rawV * 127.0)), 0, 127);
                            mp.ccs.push_back(S1Cc{(std::max)(0.0, relQn), 2, 0, v127});
                        }
                    }
                }
                return;
            }
            for (const auto& c : n.children) self(self, c, curSec);
        };
        walkContent(walkContent, root, contentIsSec);
    };

    if (arrangement) {
        auto walkLanes = [&](auto&& self, const XmlNode& node, int curTrackIdx, const std::string& curTimeUnit) -> void {
            int trIdx = curTrackIdx;
            const std::string trRef = node.Attr("track");
            if (!trRef.empty()) {
                auto it = trackIdToIndex.find(trRef);
                if (it != trackIdToIndex.end()) trIdx = static_cast<int>(it->second);
                else {
                    auto cit = channelIdToTrackIndex.find(trRef);
                    if (cit != channelIdToTrackIndex.end()) trIdx = static_cast<int>(cit->second);
                }
            }
            std::string tu = curTimeUnit;
            const std::string ownTu = ToLowerAscii(node.Attr("timeUnit", ""));
            if (ownTu == "beats" || ownTu == "seconds") tu = ownTu;
            const bool isSec = (tu == "seconds");

            if (node.tag == "Markers") {
                collectMarkersNode(node, tu);
                return;
            }

            if (node.tag == "Clips" && trIdx >= 0 && static_cast<size_t>(trIdx) < out.tracks.size()) {
                S1Track& tr = out.tracks[static_cast<size_t>(trIdx)];
                for (const auto& clip : node.children) {
                    if (clip.tag != "Clip") continue;
                    const double clipTime = (std::max)(0.0, clip.AttrDouble("time", 0.0));
                    const double clipDur = clip.AttrDouble("duration", 0.0);
                    const double playStart = clip.AttrDouble("playStart", 0.0);
                    const double loopStart = clip.AttrDouble("loopStart", 0.0);
                    const double loopEnd = clip.AttrDouble("loopEnd", 0.0);
                    const std::string clipName = clip.Attr("name", tr.name.c_str());
                    const std::string contentTu = ToLowerAscii(clip.Attr("contentTimeUnit", tu.c_str()));
                    const bool contentIsSec = (contentTu == "seconds");

                    const double clipStartQn = toQn(clipTime, isSec);
                    const double clipDurQn = (clipDur > 0.0)
                                                 ? (isSec ? (std::max)(0.05, out.timeline.SecToQn(clipTime + clipDur) - clipStartQn) : clipDur)
                                                 : 0.0;

                    const XmlNode* notesNode = clip.FindFirst("Notes");
                    const XmlNode* audioNode = clip.FindFirst("Audio");

                    if (notesNode) {
                        S1MusicPart mp;
                        mp.name = clipName;
                        mp.startPos = clipTime;
                        mp.lengthPos = clipDur;
                        mp.timeFormat = isSec ? 0 : 2;
                        collectNotesAndCcInSubtree(clip, clipStartQn, playStart, clipDurQn, contentIsSec, loopStart, loopEnd, mp);
                        if (!mp.notes.empty() || !mp.ccs.empty()) {
                            if (mp.lengthPos <= 0.01) {
                                double maxEnd = 1.0;
                                for (const auto& n : mp.notes) maxEnd = (std::max)(maxEnd, n.relQn + n.lengthQn);
                                mp.lengthPos = isSec ? (out.timeline.QnToSec(clipStartQn + maxEnd) - clipTime) : maxEnd;
                            }
                            out.totalNotes += mp.notes.size();
                            out.totalCcs += mp.ccs.size();
                            tr.musicParts.push_back(std::move(mp));
                        }
                    }

                    if (audioNode) {
                        if (const XmlNode* fileNode = audioNode->FindDirectChild("File")) {
                            const std::string fpath = fileNode->Attr("path");
                            const bool isExt = fileNode->AttrBool("external", false);
                            const std::wstring resolved = resolveAudioFilePath(fpath, isExt);
                            if (!resolved.empty()) {
                                S1AudioEvt ae;
                                ae.name = clipName;
                                ae.resolvedPath = resolved;
                                ae.startPos = clipTime;
                                ae.lengthPos = (clipDur > 0.0) ? clipDur : audioNode->AttrDouble("duration", 0.0);
                                ae.timeFormat = isSec ? 0 : 2;
                                if (playStart > 0.0) {
                                    ae.sourceOffsetSec = contentIsSec ? playStart : out.timeline.QnToSec(playStart);
                                }
                                if (const XmlNode* warps = clip.FindFirst("Warps")) {
                                    std::vector<std::pair<double, double>> wpts;
                                    for (const auto& w : warps->children) {
                                        if (w.tag == "Warp") {
                                            wpts.emplace_back(w.AttrDouble("time", 0.0), w.AttrDouble("contentTime", 0.0));
                                        }
                                    }
                                    if (wpts.size() >= 2) {
                                        const double dProj = wpts.back().first - wpts.front().first;
                                        const double dSrc = wpts.back().second - wpts.front().second;
                                        const bool warpProjSec = (ToLowerAscii(warps->Attr("timeUnit", contentTu.c_str())) == "seconds");
                                        const double dProjSec = warpProjSec ? dProj : (out.timeline.QnToSec(clipStartQn + dProj) - out.timeline.QnToSec(clipStartQn));
                                        if (dProjSec > 1e-4 && dSrc > 1e-4) {
                                            ae.speed = std::clamp(dSrc / dProjSec, 0.1, 10.0);
                                        }
                                    }
                                }
                                std::error_code ec;
                                if (std::filesystem::exists(ae.resolvedPath, ec)) ++out.audioFilesFound;
                                tr.audioEvents.push_back(std::move(ae));
                            }
                        }
                    }
                }
                return;
            }

            if (node.tag == "Notes" && trIdx >= 0 && static_cast<size_t>(trIdx) < out.tracks.size()) {
                S1Track& tr = out.tracks[static_cast<size_t>(trIdx)];
                S1MusicPart mp;
                mp.name = tr.name;
                mp.startPos = 0.0;
                mp.timeFormat = 2;
                collectNotesAndCcInSubtree(node, 0.0, 0.0, 0.0, isSec, 0.0, 0.0, mp);
                if (!mp.notes.empty()) {
                    double minQn = 1e18, maxQn = 0.0;
                    for (const auto& n : mp.notes) {
                        minQn = (std::min)(minQn, n.relQn);
                        maxQn = (std::max)(maxQn, n.relQn + n.lengthQn);
                    }
                    mp.startPos = (std::max)(0.0, minQn);
                    mp.lengthPos = (std::max)(0.25, maxQn - mp.startPos);
                    for (auto& n : mp.notes) n.relQn -= mp.startPos;
                    out.totalNotes += mp.notes.size();
                    tr.musicParts.push_back(std::move(mp));
                }
                return;
            }

            for (const auto& c : node.children) {
                self(self, c, trIdx, tu);
            }
        };

        if (const XmlNode* rootLanes = arrangement->FindDirectChild("Lanes")) {
            walkLanes(walkLanes, *rootLanes, -1, arrTimeUnit);
        }
    }

    // 4. 按实际轨道内容校正轨道类型并汇总统计
    for (auto& tr : out.tracks) {
        if (tr.kind == S1Track::Kind::Folder) continue;
        if (!tr.audioEvents.empty() && tr.musicParts.empty() && tr.instruments.empty()) {
            tr.kind = S1Track::Kind::Audio;
        } else if (!tr.musicParts.empty() || !tr.instruments.empty()) {
            tr.kind = S1Track::Kind::Music;
        }
        if (tr.kind == S1Track::Kind::Music) ++out.musicTrackCount;
        else if (tr.kind == S1Track::Kind::Audio) ++out.audioTrackCount;
    }

    std::sort(out.chords.begin(), out.chords.end(), [](const S1Chord& a, const S1Chord& b) { return a.startQn < b.startQn; });
    std::sort(out.markers.begin(), out.markers.end(), [](const S1Marker& a, const S1Marker& b) { return a.startPos < b.startPos; });

    return true;
}

void TryExtractChordsFromMidiTrackIfEmpty(ParsedSong& out) {
    if (!out.chords.empty()) return;
    const S1Track* chordMidiTr = nullptr;
    for (const auto& tr : out.tracks) {
        if (tr.kind != S1Track::Kind::Music || tr.musicParts.empty()) continue;
        const std::string low = ToLowerAscii(tr.name);
        if (low.find("chord") != std::string::npos || tr.name.find("和弦") != std::string::npos) {
            chordMidiTr = &tr;
            break;
        }
    }
    if (!chordMidiTr) return;

    struct AbsNote {
        double startQn = 0.0;
        double endQn = 0.0;
        int pitch = 60;
    };
    std::vector<AbsNote> notes;
    for (const auto& mp : chordMidiTr->musicParts) {
        const double baseQn = (mp.timeFormat == 0) ? out.timeline.SecToQn(mp.startPos) : mp.startPos;
        for (const auto& n : mp.notes) {
            notes.push_back(AbsNote{baseQn + n.relQn, baseQn + n.relQn + n.lengthQn, n.pitch});
        }
    }
    if (notes.size() < 2) return;
    std::sort(notes.begin(), notes.end(), [](const AbsNote& a, const AbsNote& b) { return a.startQn < b.startQn; });

    size_t i = 0;
    while (i < notes.size()) {
        const double groupStart = notes[i].startQn;
        double groupEnd = notes[i].endQn;
        std::vector<int> pitches{notes[i].pitch};
        size_t j = i + 1;
        while (j < notes.size() && notes[j].startQn - groupStart <= 0.12) {
            pitches.push_back(notes[j].pitch);
            groupEnd = (std::max)(groupEnd, notes[j].endQn);
            ++j;
        }
        theory::ChordSpec spec;
        if (pitches.size() >= 2 && theory::DetectChordFromPitches(pitches, spec)) {
            const std::string sym = spec.FormatLabel(false);
            if (!sym.empty()) {
                double lenQn = (std::max)(0.25, groupEnd - groupStart);
                if (j < notes.size() && notes[j].startQn > groupStart + 0.12) {
                    lenQn = (std::min)(lenQn, notes[j].startQn - groupStart);
                }
                out.chords.push_back(S1Chord{groupStart, (std::max)(0.25, lenQn), sym});
            }
        }
        i = j;
    }
}

bool ParseProjectFile(const std::wstring& path, ParsedSong& out, std::string& errOut) {
    const std::string ext = ToLowerAscii(WideToUtf8(std::filesystem::path(path).extension().wstring()));
    bool ok = false;
    if (ext == ".dawproject" || ext == ".dawprojects") {
        ok = ParseDawProjectFile(path, out, errOut);
    } else if (ext == ".song") {
        ok = ParseStudioOneSongFile(path, out, errOut);
    } else {
        // 兜底：按 ZIP 内部标记文件自动识别
        zip_internal::ZipArchive probe;
        if (probe.Open(path)) {
            if (probe.HasEntry("project.xml")) ok = ParseDawProjectFile(path, out, errOut);
            else if (probe.HasEntry("Song/song.xml")) ok = ParseStudioOneSongFile(path, out, errOut);
            else errOut = "不支持的工程格式。";
        } else {
            errOut = "不支持的工程格式。";
        }
    }
    if (ok) {
        TryExtractChordsFromMidiTrackIfEmpty(out);
    }
    return ok;
}

// ============================================================================
// REAPER 插件目录索引与 VST3/VST2/CLAP 乐器加载 + 预设状态恢复
// ============================================================================
struct ReaperPluginEntry {
    std::string fileName;
    std::string displayName;
    std::string baseNameLower;
    std::string format;   // "VST3", "VST2", "CLAP"
    std::string cidHex;   // VST3 32-char uppercase hex CID
    std::string clapId;   // CLAP reverse-DNS ID
    bool isVsti = false;
};

std::string StripPluginVendorSuffix(const std::string& displayName) {
    std::string s = displayName;
    const size_t p = s.find(" (");
    if (p != std::string::npos && p > 0) {
        s = s.substr(0, p);
    }
    return ToLowerAscii(Trim(s));
}

class ReaperPluginCatalog {
public:
    void Load() {
        entries_.clear();
        vst3ByCid_.clear();
        vst3Compat_.clear();
        clapById_.clear();
        if (!GetResourcePath) return;
        const char* res = GetResourcePath();
        if (!res || !*res) return;
        const std::filesystem::path resDir(Utf8ToWide(res));

        LoadVstIni(resDir / L"reaper-vstplugins64.ini");
        if (entries_.empty()) LoadVstIni(resDir / L"reaper-vstplugins.ini");
        LoadClapIni(resDir / L"reaper-clap-win64.ini");
    }

    const ReaperPluginEntry* FindByVst3Cid(const std::string& cidHex) const {
        if (cidHex.size() != 32) return nullptr;
        std::string cur = cidHex;
        for (int hop = 0; hop < 4; ++hop) {
            auto it = vst3ByCid_.find(cur);
            if (it != vst3ByCid_.end()) return &entries_[it->second];
            auto cit = vst3Compat_.find(cur);
            if (cit == vst3Compat_.end() || cit->second == cur) break;
            cur = cit->second;
        }
        return nullptr;
    }

    const ReaperPluginEntry* FindByClapId(const std::string& clapId) const {
        if (clapId.empty()) return nullptr;
        auto it = clapById_.find(clapId);
        return (it != clapById_.end()) ? &entries_[it->second] : nullptr;
    }

    const ReaperPluginEntry* FindByName(const std::string& name, const std::string& preferFmt, bool wantInst) const {
        const std::string target = ToLowerAscii(Trim(name));
        if (target.empty()) return nullptr;
        const ReaperPluginEntry* best = nullptr;
        int bestScore = -1;
        for (const auto& e : entries_) {
            int score = 0;
            if (e.baseNameLower == target) {
                score = 100;
            } else if (!e.baseNameLower.empty() &&
                       (e.baseNameLower.find(target) != std::string::npos || target.find(e.baseNameLower) != std::string::npos)) {
                score = 50;
            } else {
                continue;
            }
            if (!preferFmt.empty() && e.format == preferFmt) score += 25;
            if (wantInst && e.isVsti) score += 20;
            if (score > bestScore) {
                bestScore = score;
                best = &e;
            }
        }
        return best;
    }

private:
    void LoadVstIni(const std::filesystem::path& p) {
        std::ifstream ifs(p);
        if (!ifs.is_open()) return;
        std::string line;
        while (std::getline(ifs, line)) {
            if (!line.empty() && line.back() == '\r') line.pop_back();
            if (line.empty() || line[0] == '[' || line[0] == ';') continue;
            const size_t eq = line.find('=');
            if (eq == std::string::npos || eq == 0) continue;
            const std::string key = line.substr(0, eq);
            const std::string val = line.substr(eq + 1);

            // IPluginCompatibility 映射行：<old32Hex>=<new32Hex> - ...
            if (key.size() == 32 && val.size() >= 32) {
                const std::string kHex = NormalizeHexId(key);
                const std::string vHex = NormalizeHexId(val.substr(0, 32));
                if (kHex.size() == 32 && vHex.size() == 32) {
                    vst3Compat_[kHex] = vHex;
                    continue;
                }
            }

            const size_t c1 = val.find(',');
            if (c1 == std::string::npos) continue;
            const size_t c2 = val.find(',', c1 + 1);
            if (c2 == std::string::npos) continue;

            const std::string idPart = val.substr(c1 + 1, c2 - c1 - 1);
            std::string namePart = val.substr(c2 + 1);
            if (namePart.empty()) continue;

            ReaperPluginEntry e;
            e.fileName = key;
            const size_t bang = namePart.find("!!!");
            if (bang != std::string::npos) {
                const std::string tag = ToLowerAscii(namePart.substr(bang + 3));
                e.isVsti = (tag.find("vsti") != std::string::npos);
                namePart = namePart.substr(0, bang);
            }
            e.displayName = Trim(namePart);
            e.baseNameLower = StripPluginVendorSuffix(e.displayName);

            const size_t brace = idPart.find('{');
            const std::string keyLow = ToLowerAscii(key);
            if (brace != std::string::npos) {
                e.format = "VST3";
                e.cidHex = NormalizeHexId(idPart.substr(brace + 1));
            } else if (keyLow.size() >= 5 && keyLow.rfind(".vst3") == keyLow.size() - 5) {
                e.format = "VST3";
            } else {
                e.format = "VST2";
            }

            const size_t idx = entries_.size();
            entries_.push_back(std::move(e));
            if (entries_[idx].cidHex.size() == 32 && vst3ByCid_.find(entries_[idx].cidHex) == vst3ByCid_.end()) {
                vst3ByCid_[entries_[idx].cidHex] = idx;
            }
        }
    }

    void LoadClapIni(const std::filesystem::path& p) {
        std::ifstream ifs(p);
        if (!ifs.is_open()) return;
        std::string line, curFile;
        while (std::getline(ifs, line)) {
            if (!line.empty() && line.back() == '\r') line.pop_back();
            if (line.empty() || line[0] == ';') continue;
            if (line.front() == '[' && line.back() == ']') {
                curFile = line.substr(1, line.size() - 2);
                continue;
            }
            const size_t eq = line.find('=');
            if (eq == std::string::npos || eq == 0) continue;
            const std::string key = line.substr(0, eq);
            if (key == "_") continue;
            const std::string val = line.substr(eq + 1);
            const size_t bar = val.find('|');
            if (bar == std::string::npos) continue;

            ReaperPluginEntry e;
            e.fileName = curFile;
            e.format = "CLAP";
            e.clapId = key;
            e.isVsti = (val.substr(0, bar) == "1");
            e.displayName = Trim(val.substr(bar + 1));
            e.baseNameLower = StripPluginVendorSuffix(e.displayName);
            const size_t idx = entries_.size();
            entries_.push_back(std::move(e));
            if (!entries_[idx].clapId.empty()) clapById_[entries_[idx].clapId] = idx;
        }
    }

    std::vector<ReaperPluginEntry> entries_;
    std::unordered_map<std::string, size_t> vst3ByCid_;
    std::unordered_map<std::string, std::string> vst3Compat_;
    std::unordered_map<std::string, size_t> clapById_;
};

// 从标准 Steinberg .vstpreset 二进制中提取 Comp 状态块（TrackFX_SetPreset 失败时的兜底）
bool ExtractVst3CompChunk(const std::vector<uint8_t>& preset, std::vector<uint8_t>& outChunk) {
    if (preset.size() < 48 || std::memcmp(preset.data(), "VST3", 4) != 0) return false;
    int64_t listOff = 0;
    std::memcpy(&listOff, preset.data() + 40, sizeof(int64_t));
    if (listOff < 48 || static_cast<size_t>(listOff) + 8 > preset.size()) return false;
    // list header: "List" (4 bytes) + entryCount (int32 LE)
    size_t pos = static_cast<size_t>(listOff);
    if (std::memcmp(preset.data() + pos, "List", 4) != 0) return false;
    pos += 4;
    int32_t count = 0;
    std::memcpy(&count, preset.data() + pos, sizeof(int32_t));
    pos += 4;
    if (count <= 0 || count > 64) return false;
    for (int32_t i = 0; i < count; ++i) {
        if (pos + 20 > preset.size()) break;
        const char* id = reinterpret_cast<const char*>(preset.data() + pos);
        int64_t off = 0, sz = 0;
        std::memcpy(&off, preset.data() + pos + 4, sizeof(int64_t));
        std::memcpy(&sz, preset.data() + pos + 12, sizeof(int64_t));
        pos += 20;
        if (std::memcmp(id, "Comp", 4) == 0 && off >= 48 && sz > 0 &&
            static_cast<size_t>(off) + static_cast<size_t>(sz) <= preset.size()) {
            outChunk.assign(preset.begin() + static_cast<ptrdiff_t>(off),
                            preset.begin() + static_cast<ptrdiff_t>(off + sz));
            return true;
        }
    }
    return false;
}

bool ExtractVst2FxpChunk(const std::vector<uint8_t>& preset, std::vector<uint8_t>& outChunk) {
    if (preset.size() < 60 || std::memcmp(preset.data(), "CcnK", 4) != 0) return false;
    auto rdBe32 = [&](size_t off) noexcept -> uint32_t {
        return (static_cast<uint32_t>(preset[off]) << 24) |
               (static_cast<uint32_t>(preset[off + 1]) << 16) |
               (static_cast<uint32_t>(preset[off + 2]) << 8) |
               static_cast<uint32_t>(preset[off + 3]);
    };
    if (std::memcmp(preset.data() + 8, "FPCh", 4) == 0) {
        const uint32_t len = rdBe32(56);
        if (len > 0 && 60ULL + len <= preset.size()) {
            outChunk.assign(preset.begin() + 60, preset.begin() + 60 + static_cast<ptrdiff_t>(len));
            return true;
        }
    } else if (std::memcmp(preset.data() + 8, "FBCh", 4) == 0 && preset.size() >= 160) {
        const uint32_t len = rdBe32(156);
        if (len > 0 && 160ULL + len <= preset.size()) {
            outChunk.assign(preset.begin() + 160, preset.begin() + 160 + static_cast<ptrdiff_t>(len));
            return true;
        }
    }
    return false;
}

int LoadInstrumentOnTrack(MediaTrack* rTr,
                          const S1PluginInstance& inst,
                          const ReaperPluginCatalog& catalog,
                          bool& outPresetRestored) {
    outPresetRestored = false;
    if (!rTr || !TrackFX_AddByName || inst.name.empty()) return -1;

    std::vector<std::string> candidates;
    auto addCand = [&](const std::string& s) {
        if (s.empty()) return;
        if (std::find(candidates.begin(), candidates.end(), s) == candidates.end()) {
            candidates.push_back(s);
        }
    };
    auto addCatalogEntry = [&](const ReaperPluginEntry* e) {
        if (!e) return;
        if (e->format == "VST3") {
            if (e->isVsti) addCand("VST3i: " + e->displayName);
            addCand("VST3: " + e->displayName);
            if (!e->fileName.empty()) {
                addCand("VST3: " + e->fileName);
                addCand(e->fileName);
            }
        } else if (e->format == "CLAP") {
            if (e->isVsti) addCand("CLAPi: " + e->displayName);
            addCand("CLAP: " + e->displayName);
        } else {
            if (e->isVsti) addCand("VSTi: " + e->displayName);
            addCand("VST: " + e->displayName);
            if (!e->fileName.empty()) addCand("VST: " + e->fileName);
        }
    };

    // 1. 最高优先级：按精确 VST3 CID（含 IPluginCompatibility 升级映射）或 CLAP ID 匹配
    if (inst.format == "VST3" || inst.classIdHex.size() == 32) {
        addCatalogEntry(catalog.FindByVst3Cid(inst.classIdHex));
    }
    if (inst.format == "CLAP") {
        addCatalogEntry(catalog.FindByClapId(inst.classIdHex));
    }
    // 2. 按已安装插件目录名匹配
    addCatalogEntry(catalog.FindByName(inst.name, inst.format, inst.isInstrument));

    // 3. 直接按插件名与格式前缀尝试（兜底）
    const std::string nameWithVendor = (!inst.vendor.empty() && inst.name.find('(') == std::string::npos)
                                           ? (inst.name + " (" + inst.vendor + ")")
                                           : std::string();
    if (inst.format == "VST3") {
        addCand("VST3i: " + inst.name);
        if (!nameWithVendor.empty()) addCand("VST3i: " + nameWithVendor);
        addCand("VST3: " + inst.name);
        if (!nameWithVendor.empty()) addCand("VST3: " + nameWithVendor);
        addCand("VSTi: " + inst.name);
        addCand("VST: " + inst.name);
        addCand(inst.name);
    } else if (inst.format == "CLAP") {
        addCand("CLAPi: " + inst.name);
        if (!nameWithVendor.empty()) addCand("CLAPi: " + nameWithVendor);
        addCand("CLAP: " + inst.name);
        addCand("VST3i: " + inst.name);
        addCand(inst.name);
    } else if (inst.format == "VST2") {
        addCand("VSTi: " + inst.name);
        if (!nameWithVendor.empty()) addCand("VSTi: " + nameWithVendor);
        addCand("VST: " + inst.name);
        addCand("VST3i: " + inst.name);
        addCand("VST3: " + inst.name);
        addCand(inst.name);
    } else {
        addCand("VST3i: " + inst.name);
        addCand("VSTi: " + inst.name);
        addCand("CLAPi: " + inst.name);
        addCand("VST3: " + inst.name);
        addCand(inst.name);
    }

    int fxIdx = -1;
    for (const auto& cand : candidates) {
        fxIdx = TrackFX_AddByName(rTr, cand.c_str(), false, -1);
        if (fxIdx >= 0) break;
    }
    if (fxIdx < 0) return -1;

    // 恢复插件预设/二进制状态
    if (!inst.presetBytes.empty()) {
        const bool isVst3Preset = (inst.presetType == "vstpreset") ||
                                  (inst.presetBytes.size() >= 4 && std::memcmp(inst.presetBytes.data(), "VST3", 4) == 0);
        const bool isFxp = (inst.presetType == "fxp" || inst.presetType == "fxb") ||
                           (inst.presetBytes.size() >= 4 && std::memcmp(inst.presetBytes.data(), "CcnK", 4) == 0);

        if (isVst3Preset) {
            if (TrackFX_SetPreset) {
                static uint64_t s_presetSeq = 0;
                wchar_t tmpDirBuf[MAX_PATH] = {};
                GetTempPathW(MAX_PATH, tmpDirBuf);
                std::error_code ec;
                const std::filesystem::path dir = std::filesystem::path(tmpDirBuf) / L"RMF_ImportPresets";
                std::filesystem::create_directories(dir, ec);
                const std::wstring fname = SanitizeFileNameW(Utf8ToWide(inst.name)) + L"_" + std::to_wstring(++s_presetSeq) + L".vstpreset";
                const std::filesystem::path tmpFile = dir / fname;
                {
                    std::ofstream ofs(tmpFile, std::ios::binary | std::ios::trunc);
                    if (ofs.is_open()) {
                        ofs.write(reinterpret_cast<const char*>(inst.presetBytes.data()),
                                  static_cast<std::streamsize>(inst.presetBytes.size()));
                    }
                }
                if (std::filesystem::exists(tmpFile, ec)) {
                    const std::string utf8Tmp = WideToUtf8(tmpFile.wstring());
                    if (TrackFX_SetPreset(rTr, fxIdx, utf8Tmp.c_str())) {
                        outPresetRestored = true;
                    }
                    std::filesystem::remove(tmpFile, ec);
                }
            }
            if (!outPresetRestored && TrackFX_SetNamedConfigParm) {
                std::vector<uint8_t> compChunk;
                if (ExtractVst3CompChunk(inst.presetBytes, compChunk) && !compChunk.empty()) {
                    const std::string b64 = Base64Encode(compChunk.data(), compChunk.size());
                    if (TrackFX_SetNamedConfigParm(rTr, fxIdx, "vst_chunk", b64.c_str())) {
                        outPresetRestored = true;
                    }
                }
            }
        } else if (isFxp && TrackFX_SetNamedConfigParm) {
            std::vector<uint8_t> rawChunk;
            if (ExtractVst2FxpChunk(inst.presetBytes, rawChunk) && !rawChunk.empty()) {
                const std::string b64 = Base64Encode(rawChunk.data(), rawChunk.size());
                if (TrackFX_SetNamedConfigParm(rTr, fxIdx, "vst_chunk", b64.c_str()) ||
                    TrackFX_SetNamedConfigParm(rTr, fxIdx, "vst_chunk_program", b64.c_str())) {
                    outPresetRestored = true;
                }
            }
        } else if (inst.format == "CLAP" && TrackFX_SetNamedConfigParm) {
            const std::string b64 = Base64Encode(inst.presetBytes.data(), inst.presetBytes.size());
            if (TrackFX_SetNamedConfigParm(rTr, fxIdx, "clap_chunk", b64.c_str())) {
                outPresetRestored = true;
            }
        } else if (TrackFX_SetNamedConfigParm) {
            const std::string b64 = Base64Encode(inst.presetBytes.data(), inst.presetBytes.size());
            if (TrackFX_SetNamedConfigParm(rTr, fxIdx, "vst_chunk", b64.c_str())) {
                outPresetRestored = true;
            }
        }
    }

    if (!inst.enabled && TrackFX_SetEnabled) {
        TrackFX_SetEnabled(rTr, fxIdx, false);
    }
    return fxIdx;
}

// 查找或创建受 RMF 和弦工作台托管的标准和弦轨 (P_EXT:RMF_CHORD_TRACK = "1")
MediaTrack* FindOrCreateRmfChordTrack(bool clearExistingItems) {
    static constexpr char kChordTrackTagKey[] = "P_EXT:RMF_CHORD_TRACK";
    MediaTrack* chordTr = nullptr;
    if (CountTracks && GetTrack && GetSetMediaTrackInfo_String) {
        const int n = CountTracks(nullptr);
        char buf[512] = {};
        for (int i = 0; i < n; ++i) {
            MediaTrack* tr = GetTrack(nullptr, i);
            if (!tr) continue;
            buf[0] = '\0';
            if (GetSetMediaTrackInfo_String(tr, kChordTrackTagKey, buf, false) && std::string(buf) == "1") {
                chordTr = tr;
                break;
            }
            buf[0] = '\0';
            if (GetSetMediaTrackInfo_String(tr, "P_NAME", buf, false)) {
                const std::string nm(buf);
                if (nm == "RMF Chord Track" || nm == "和弦轨 (RMF Chord Track)") {
                    chordTr = tr;
                    break;
                }
            }
        }
    }

    if (!chordTr) {
        if (!InsertTrackAtIndex || !GetTrack) return nullptr;
        InsertTrackAtIndex(0, false);
        chordTr = GetTrack(nullptr, 0);
        if (!chordTr) return nullptr;
    } else if (clearExistingItems && CountTrackMediaItems && GetTrackMediaItem && DeleteTrackMediaItem) {
        const int cnt = CountTrackMediaItems(chordTr);
        for (int i = cnt - 1; i >= 0; --i) {
            if (MediaItem* it = GetTrackMediaItem(chordTr, i)) {
                DeleteTrackMediaItem(chordTr, it);
            }
        }
    }

    if (GetSetMediaTrackInfo_String) {
        char nameBuf[] = "RMF Chord Track";
        GetSetMediaTrackInfo_String(chordTr, "P_NAME", nameBuf, true);
        char tagVal[] = "1";
        GetSetMediaTrackInfo_String(chordTr, kChordTrackTagKey, tagVal, true);
    }
    if (SetMediaTrackInfo_Value) {
        SetMediaTrackInfo_Value(chordTr, "B_MUTE", 1.0);
        SetMediaTrackInfo_Value(chordTr, "I_HEIGHTOVERRIDE", 48.0);
        SetMediaTrackInfo_Value(chordTr, "I_CUSTOMCOLOR", static_cast<double>(MakeReaperColorFromRgb(0xD99B38)));
    }
    return chordTr;
}

// ============================================================================
// 将解析完成的工程（.song / .dawproject）写入 REAPER 当前工程（单次可撤销原子块）
// ============================================================================
struct ImportOptions {
    bool importTempoAndTimeSig = true;
    bool importChords = true;
    bool openChordWorkbench = true;
    bool importMarkersAndSuperRegions = true;
    bool importLyrics = true;
    bool importMidiTracks = true;
    bool importInstruments = true;
    bool importAudioTracks = true;
    bool clearExistingMarkersAndTempo = false;
};

struct ImportReport {
    int tempoMarkers = 0;
    int chords = 0;
    int markers = 0;
    int regions = 0;
    int lyricPhrases = 0;
    int midiLyrics = 0;
    int midiTracks = 0;
    int audioTracks = 0;
    int totalNotes = 0;
    int totalCcs = 0;
    int instrumentsLoaded = 0;
    int presetsRestored = 0;
    int midiRoutedTracks = 0;
    std::vector<std::string> missingPlugins;
};

int SectionColorForIndex(int idx) noexcept {
    static constexpr uint8_t kCols[8][3] = {
        {74, 144, 214},  // 前奏 蓝
        {78, 172, 134},  // 主歌 翡翠绿
        {126, 178, 86},  // 主歌展开 草绿
        {214, 152, 62},  // 预副歌 琥珀橙
        {216, 86, 108},  // 副歌 莓红
        {158, 98, 206},  // 间奏/桥段 紫
        {68, 178, 192},  // 尾声 湖青
        {160, 146, 118}, // 其他 暖灰
    };
    const auto& c = kCols[static_cast<size_t>(idx) % 8];
    const int nat = ColorToNative ? ColorToNative(c[0], c[1], c[2]) : static_cast<int>(RGB(c[0], c[1], c[2]));
    return nat | 0x1000000;
}

MediaTrack* InsertNamedTrack(int idx, const std::string& name, int colorNative, bool muted) {
    if (!InsertTrackAtIndex || !GetTrack) return nullptr;
    InsertTrackAtIndex(idx, false);
    MediaTrack* tr = GetTrack(nullptr, idx);
    if (!tr) return nullptr;
    if (GetSetMediaTrackInfo_String) {
        std::string tmp = name;
        GetSetMediaTrackInfo_String(tr, "P_NAME", tmp.data(), true);
    }
    if (SetMediaTrackInfo_Value) {
        if (colorNative != 0) SetMediaTrackInfo_Value(tr, "I_CUSTOMCOLOR", static_cast<double>(colorNative));
        if (muted) SetMediaTrackInfo_Value(tr, "B_MUTE", 1.0);
    }
    return tr;
}

MediaItem* CreateTextBlockItem(MediaTrack* tr, double posSec, double lenSec, const std::string& text, int colorNative) {
    if (!tr || !AddMediaItemToTrack || !SetMediaItemInfo_Value) return nullptr;
    MediaItem* item = AddMediaItemToTrack(tr);
    if (!item) return nullptr;
    SetMediaItemInfo_Value(item, "D_POSITION", (std::max)(0.0, posSec));
    SetMediaItemInfo_Value(item, "D_LENGTH", (std::max)(0.05, lenSec));
    if (colorNative != 0) SetMediaItemInfo_Value(item, "I_CUSTOMCOLOR", static_cast<double>(colorNative));
    if (GetSetMediaItemInfo_String) {
        std::string noteStr = text;
        GetSetMediaItemInfo_String(item, "P_NOTES", noteStr.data(), true);
    }
    if (UpdateItemInProject) UpdateItemInProject(item);
    return item;
}

bool EnsureSparseCcJsfxFilesInstalled() {
    static constexpr const char* kVersionTag = "// rmf-sparse-cc-v2";
    if (!GetResourcePath) return false;
    const char* resPath = GetResourcePath();
    if (!resPath || !*resPath) return false;

    std::error_code ec;
    const std::filesystem::path dir = std::filesystem::path(Utf8ToWide(resPath)) / L"Effects" / L"RMF";
    std::filesystem::create_directories(dir, ec);

    auto writeOne = [&](const std::filesystem::path& p, int ccBase) -> bool {
        if (std::filesystem::exists(p, ec) && std::filesystem::file_size(p, ec) > 800) {
            std::ifstream ifs(p, std::ios::binary);
            std::string head(256, '\0');
            ifs.read(head.data(), static_cast<std::streamsize>(head.size()));
            if (head.find(kVersionTag) != std::string::npos) return true;
        }
        std::ofstream ofs(p, std::ios::binary | std::ios::trunc);
        if (!ofs.is_open()) return false;
        const char* bankTag = (ccBase == 0) ? "Lo (CC0-CC63)" : "Hi (CC64-CC127)";
        ofs << "desc:RMF Sparse CC Bridge " << bankTag << "\n";
        ofs << kVersionTag << "\n";
        ofs << "options:no_meter\n";
        for (int k = 0; k < 64; ++k) {
            const int cc = ccBase + k;
            const char* suffix = "";
            switch (cc) {
                case 0: suffix = " Bank Select MSB"; break;
                case 1: suffix = " Mod Wheel"; break;
                case 2: suffix = " Breath"; break;
                case 4: suffix = " Foot Pedal"; break;
                case 5: suffix = " Portamento Time"; break;
                case 7: suffix = " Volume"; break;
                case 10: suffix = " Pan"; break;
                case 11: suffix = " Expression"; break;
                case 32: suffix = " Bank Select LSB"; break;
                case 64: suffix = " Sustain"; break;
                case 65: suffix = " Portamento"; break;
                case 66: suffix = " Sostenuto"; break;
                case 67: suffix = " Soft Pedal"; break;
                case 68: suffix = " Legato"; break;
                case 69: suffix = " Hold 2"; break;
                case 71: suffix = " Resonance"; break;
                case 72: suffix = " Release"; break;
                case 73: suffix = " Attack"; break;
                case 74: suffix = " Cutoff"; break;
                case 91: suffix = " Reverb"; break;
                case 93: suffix = " Chorus"; break;
                default: break;
            }
            ofs << "slider" << (k + 1) << ":0<0,127,1>CC" << cc << suffix << "\n";
        }
        ofs << "\n@init\nlast_play = -1;\nlast_pos = -100;\ni = 0;\nloop(64, prev[i] = -1; i += 1;);\n\n";
        ofs << "@block\nwhile (midirecv(offset, msg1, msg2, msg3)) ( midisend(offset, msg1, msg2, msg3); );\n";
        ofs << "playing = (play_state & 1);\n";
        ofs << "seeked = (playing && (last_play != 1 || abs(play_position - last_pos) > 0.15));\n";
        ofs << "stopped = (!playing && last_play == 1);\n";
        ofs << "last_play = playing;\nlast_pos = play_position;\ni = 0;\nloop(64,\n";
        ofs << "  v = max(0, min(127, floor(slider(i + 1) + 0.5)));\n";
        ofs << "  cc = " << ccBase << " + i;\n";
        ofs << "  stopped && cc >= 64 && cc <= 69 && prev[i] >= 64 ? ( midisend(0, $xB0, cc, 0); prev[i] = 0; )\n";
        ofs << "  : prev[i] < 0 ? ( v > 0 ? midisend(0, $xB0, cc, v); prev[i] = v; )\n";
        ofs << "  : (v != prev[i] || (seeked && v > 0)) ? ( midisend(0, $xB0, cc, v); prev[i] = v; );\n";
        ofs << "  i += 1;\n);\n";
        ofs.flush();
        return ofs.good();
    };

    return writeOne(dir / L"RMF_SparseCC_Lo.jsfx", 0) && writeOne(dir / L"RMF_SparseCC_Hi.jsfx", 64);
}

TrackEnvelope* EnsureSparseCcEnvelopeOnTrack(MediaTrack* tr, int ccNum, double& outMinVal, double& outMaxVal) {
    outMinVal = 0.0;
    outMaxVal = 127.0;
    if (!tr || ccNum < 0 || ccNum > 127 || !GetFXEnvelope || !TrackFX_GetCount || !TrackFX_GetFXName || !TrackFX_AddByName) {
        return nullptr;
    }
    EnsureSparseCcJsfxFilesInstalled();

    const bool hiBank = (ccNum >= 64);
    const int jsParamIdx = hiBank ? (ccNum - 64) : ccNum;
    const char* matchA = hiBank ? "RMF Sparse CC Bridge Hi" : "RMF Sparse CC Bridge Lo";
    const char* matchB = hiBank ? "RMF_SparseCC_Hi" : "RMF_SparseCC_Lo";
    const char* relName = hiBank ? "RMF/RMF_SparseCC_Hi.jsfx" : "RMF/RMF_SparseCC_Lo.jsfx";
    const char* jsName = hiBank ? "JS:RMF/RMF_SparseCC_Hi.jsfx" : "JS:RMF/RMF_SparseCC_Lo.jsfx";

    int jsFx = -1;
    const int fxCnt = TrackFX_GetCount(tr);
    for (int i = 0; i < fxCnt; ++i) {
        char nm[256] = {};
        if (TrackFX_GetFXName(tr, i, nm, static_cast<int>(sizeof(nm)))) {
            if (std::strstr(nm, matchA) != nullptr || std::strstr(nm, matchB) != nullptr) {
                jsFx = i;
                break;
            }
        }
    }
    if (jsFx < 0) {
        jsFx = TrackFX_AddByName(tr, relName, false, -1000);
        if (jsFx < 0) jsFx = TrackFX_AddByName(tr, jsName, false, -1000);
    }
    if (jsFx < 0) return nullptr;

    // 若轨道已挂 VSTi 音源，强制把 CC 桥接 JSFX 移至音源之前
    if (TrackFX_GetInstrument && TrackFX_CopyToTrack) {
        const int instIdx = TrackFX_GetInstrument(tr);
        if (instIdx >= 0 && jsFx > instIdx) {
            TrackFX_CopyToTrack(tr, jsFx, tr, instIdx, true);
            jsFx = instIdx;
        }
    }
    if (TrackFX_GetParamEx) {
        double mn = 0.0, mx = 127.0, md = 64.0;
        TrackFX_GetParamEx(tr, jsFx, jsParamIdx, &mn, &mx, &md);
        if (mx > mn + 1e-6) {
            outMinVal = mn;
            outMaxVal = mx;
        }
    }
    return GetFXEnvelope(tr, jsFx, jsParamIdx, true);
}

ImportReport ExecuteImportIntoReaper(const ParsedSong& song, const ImportOptions& opt) {
    ImportReport rep;
    const std::string fmtLabel = (song.format == ProjectFormat::DawProject) ? "DAWproject" : "Studio One";
    ScopedUndoBlock undo(("RMF: 导入 " + fmtLabel + " 工程 - " + song.songName).c_str());

    ReaperPluginCatalog pluginCatalog;
    if (opt.importInstruments && song.instrumentCount > 0) {
        pluginCatalog.Load();
    }

    auto posToSec = [&](double val, int timeFormat) -> double {
        if (timeFormat == 0) return (std::max)(0.0, val);
        if (TimeMap2_QNToTime) return (std::max)(0.0, TimeMap2_QNToTime(nullptr, val));
        return (std::max)(0.0, song.timeline.QnToSec(val));
    };

    // 1. 速度图与拍号变化（最先写入，确保后续全部 QN -> 秒 精确对齐！）
    if (opt.importTempoAndTimeSig && SetTempoTimeSigMarker) {
        if (opt.clearExistingMarkersAndTempo && CountTempoTimeSigMarkers && DeleteTempoTimeSigMarker) {
            const int cnt = CountTempoTimeSigMarkers(nullptr);
            for (int i = cnt - 1; i >= 0; --i) DeleteTempoTimeSigMarker(nullptr, i);
        }
        struct MergedPoint {
            double sec = 0.0;
            double bpm = -1.0;
            int num = -1;
            int den = -1;
        };
        std::vector<MergedPoint> pts;
        for (const auto& t : song.timeline.segs) {
            pts.push_back(MergedPoint{t.startSec, t.bpm, -1, -1});
        }
        for (const auto& ts : song.timeSigs) {
            const double sec = song.timeline.QnToSec(ts.startQn);
            pts.push_back(MergedPoint{sec, -1.0, ts.num, ts.den});
        }
        std::sort(pts.begin(), pts.end(), [](const MergedPoint& a, const MergedPoint& b) { return a.sec < b.sec; });

        std::vector<MergedPoint> merged;
        for (const auto& p : pts) {
            if (!merged.empty() && std::abs(merged.back().sec - p.sec) < 1e-3) {
                if (p.bpm > 0.0) merged.back().bpm = p.bpm;
                if (p.num > 0) { merged.back().num = p.num; merged.back().den = p.den; }
            } else {
                merged.push_back(p);
            }
        }
        double curBpm = song.timeline.segs.empty() ? 120.0 : song.timeline.segs.front().bpm;
        for (const auto& m : merged) {
            if (m.bpm > 0.0) curBpm = m.bpm;
            SetTempoTimeSigMarker(nullptr, -1, m.sec, -1, -1, curBpm, m.num, m.den, false);
            ++rep.tempoMarkers;
        }
        if (UpdateTimeline) UpdateTimeline();
    }

    // 2. 标记轨与超标记编排区间（Markers + Arranger Regions）
    if (opt.importMarkersAndSuperRegions && AddProjectMarker2) {
        if (opt.clearExistingMarkersAndTempo && CountProjectMarkers && DeleteProjectMarkerByIndex) {
            int numM = 0, numR = 0;
            CountProjectMarkers(nullptr, &numM, &numR);
            for (int i = numM + numR - 1; i >= 0; --i) DeleteProjectMarkerByIndex(nullptr, i);
        }

        // 2A. 写入全部工程标记
        struct SectionAnchor {
            double sec;
            std::string name;
            int markerType;
        };
        std::vector<SectionAnchor> sectionAnchors;
        int mkIdx = 0;
        for (const auto& m : song.markers) {
            const double sec = posToSec(m.startPos, m.timeFormat);
            std::string label = m.name;
            if (m.markerStop && !label.empty()) label += " [停]";
            if (label.empty()) label = "标记 " + std::to_string(mkIdx + 1);
            const int col = !m.colorHex.empty()
                                ? ParseS1ColorToReaperNative(m.colorHex, 90, 168, 240)
                                : SectionColorForIndex(mkIdx);
            AddProjectMarker2(nullptr, false, sec, 0.0, label.c_str(), -1, col);
            ++rep.markers;
            ++mkIdx;
            sectionAnchors.push_back(SectionAnchor{sec, m.name, m.markerType});
        }

        // 2B. 写入编排轨段落（超标记区间）；若编排轨为空，则自动将歌曲段落标记转为彩色超标记 Region 区间
        if (!song.arrangerSections.empty()) {
            int rIdx = 0;
            for (const auto& s : song.arrangerSections) {
                const double s1 = posToSec(s.startPos, s.timeFormat);
                const double s2 = posToSec(s.startPos + s.lengthPos, s.timeFormat);
                if (s2 > s1 + 0.05) {
                    const int col = !s.colorHex.empty()
                                        ? ParseS1ColorToReaperNative(s.colorHex, 203, 115, 0)
                                        : SectionColorForIndex(rIdx);
                    AddProjectMarker2(nullptr, true, s1, s2, s.name.c_str(), -1, col);
                    ++rep.regions;
                    ++rIdx;
                }
            }
        } else if (sectionAnchors.size() >= 2) {
            std::sort(sectionAnchors.begin(), sectionAnchors.end(),
                      [](const SectionAnchor& a, const SectionAnchor& b) { return a.sec < b.sec; });
            int rIdx = 0;
            for (size_t i = 0; i + 1 < sectionAnchors.size(); ++i) {
                const auto& cur = sectionAnchors[i];
                const auto& nxt = sectionAnchors[i + 1];
                // 跳过纯工程起止锚点（开始/结束），仅把真实段落标记生成彩色超标记区间
                if (cur.markerType == 2 || cur.markerType == 3) continue;
                if (cur.name.empty() || cur.name == "开始" || cur.name == "Start") continue;
                if (nxt.sec > cur.sec + 0.1) {
                    AddProjectMarker2(nullptr, true, cur.sec, nxt.sec, cur.name.c_str(), -1, SectionColorForIndex(rIdx));
                    ++rep.regions;
                    ++rIdx;
                }
            }
        }
    }

    // 3. 和弦轨道 → 创建/复用标准 RMF 受管和弦轨（写入 P_EXT:RMF_CHORD_TRACK + P_EXT:RMF_CHORD_DATA + 色彩和声着色，双击直达工作台！）
    std::string firstImportedChordLabel;
    if (opt.importChords && !song.chords.empty()) {
        int refKeyRoot = 0;
        bool refIsMinor = false;
        for (const auto& c : song.chords) {
            theory::ParsedChord pc;
            if (theory::ParseChordSymbol(c.symbol, pc)) {
                refKeyRoot = pc.root;
                refIsMinor = pc.isMinor;
                break;
            }
        }

        MediaTrack* chordTr = FindOrCreateRmfChordTrack(opt.clearExistingMarkersAndTempo);
        if (chordTr) {
            for (const auto& c : song.chords) {
                const double s1 = posToSec(c.startQn, 2);
                const double s2 = posToSec(c.startQn + c.lengthQn, 2);
                const theory::ChordSpec spec = theory::ChordSpecFromSymbol(c.symbol);
                std::string label = spec.FormatLabel(false);
                if (label.empty()) label = c.symbol;
                if (firstImportedChordLabel.empty()) firstImportedChordLabel = label;

                const auto colInfo = theory::AnalyzeChordColor(label, refKeyRoot, refIsMinor);
                const int itemColor = MakeReaperColorFromRgb(theory::TierBadgeRgb(colInfo.colorTier));
                MediaItem* chItem = CreateTextBlockItem(chordTr, s1, (std::max)(0.1, s2 - s1), label, itemColor);
                if (chItem && GetSetMediaItemInfo_String) {
                    std::string serialized = spec.Serialize();
                    GetSetMediaItemInfo_String(chItem, "P_EXT:RMF_CHORD_DATA", serialized.data(), true);
                }
                ++rep.chords;
            }
        }
    }

    int nextTrackIdx = CountTracks ? CountTracks(nullptr) : 0;

    // 4. 独立歌词轨道（汇集全局 LyricsTrack + 所有 .musicx 旋律内嵌歌词，按短句智能合并显示）
    if (opt.importLyrics) {
        std::vector<S1Lyric> allLyrics = song.globalLyrics;
        for (const auto& t : song.tracks) {
            for (const auto& mp : t.musicParts) {
                allLyrics.insert(allLyrics.end(), mp.lyrics.begin(), mp.lyrics.end());
            }
        }
        std::sort(allLyrics.begin(), allLyrics.end(), [](const S1Lyric& a, const S1Lyric& b) { return a.absQn < b.absQn; });

        if (!allLyrics.empty()) {
            const int lyrTrackCol = ParseS1ColorToReaperNative("FF488B8F", 72, 139, 143);
            const int lyrItemCol = ParseS1ColorToReaperNative("FF5D9BA0", 93, 155, 160);
            MediaTrack* lyrTr = InsertNamedTrack(nextTrackIdx++, "歌词", lyrTrackCol, false);
            if (lyrTr) {
                size_t i = 0;
                while (i < allLyrics.size()) {
                    const double startQn = allLyrics[i].absQn;
                    double lastQn = startQn;
                    std::string phrase = allLyrics[i].text;
                    size_t j = i + 1;
                    int chars = 1;
                    while (j < allLyrics.size() && chars < 18) {
                        const double gap = allLyrics[j].absQn - lastQn;
                        if (gap > 1.75) break;
                        const std::string& t = allLyrics[j].text;
                        // 遇到 ASCII 单词间加空格，中日韩音节直接连写
                        if (!phrase.empty() && !t.empty() &&
                            static_cast<unsigned char>(phrase.back()) < 0x80 &&
                            static_cast<unsigned char>(t.front()) < 0x80 &&
                            phrase.back() != '-' && phrase.back() != ' ') {
                            phrase.push_back(' ');
                        }
                        phrase += t;
                        lastQn = allLyrics[j].absQn;
                        ++chars;
                        ++j;
                    }
                    const double endQn = (j < allLyrics.size())
                                             ? (std::min)(lastQn + 1.5, allLyrics[j].absQn - 0.05)
                                             : (lastQn + 2.0);
                    const double s1 = posToSec(startQn, 2);
                    const double s2 = posToSec((std::max)(startQn + 0.5, endQn), 2);
                    CreateTextBlockItem(lyrTr, s1, (std::max)(0.2, s2 - s1), phrase, lyrItemCol);
                    ++rep.lyricPhrases;
                    i = j;
                }
            }
        }
    }

    // 5. 导入文件夹轨、MIDI 轨（音符 + 延音/CC + 歌词 Meta）与音频轨
    // 先构建最终要创建的有序轨道列表，以便准确计算每个文件夹的 I_FOLDERDEPTH (+1 / -1)
    std::vector<const S1Track*> toCreate;
    std::unordered_map<std::string, int> folderChildCount;
    for (const auto& t : song.tracks) {
        if (t.kind == S1Track::Kind::Music && !opt.importMidiTracks) continue;
        if (t.kind == S1Track::Kind::Audio && !opt.importAudioTracks) continue;
        if (t.kind != S1Track::Kind::Folder && !t.parentFolderId.empty()) {
            ++folderChildCount[t.parentFolderId];
        }
    }
    for (const auto& t : song.tracks) {
        if (t.kind == S1Track::Kind::Folder) {
            if (folderChildCount[t.trackId] > 0) toCreate.push_back(&t);
        } else if (t.kind == S1Track::Kind::Music && opt.importMidiTracks) {
            toCreate.push_back(&t);
        } else if (t.kind == S1Track::Kind::Audio && opt.importAudioTracks) {
            toCreate.push_back(&t);
        }
    }

    std::unordered_map<std::string, int> remainingInFolder = folderChildCount;
    std::unordered_map<std::string, MediaTrack*> synthHostTracks;

    auto importAudioEventsOnTrack = [&](MediaTrack* rTr, const std::vector<S1AudioEvt>& evts) {
        for (const auto& ae : evts) {
            if (ae.resolvedPath.empty()) continue;
            std::error_code ec;
            if (!std::filesystem::exists(ae.resolvedPath, ec)) continue;
            if (!AddMediaItemToTrack || !AddTakeToMediaItem || !PCM_Source_CreateFromFile || !SetMediaItemTake_Source) continue;

            const std::string utf8Path = WideToUtf8(ae.resolvedPath);
            PCM_source* src = PCM_Source_CreateFromFile(utf8Path.c_str());
            if (!src) continue;

            MediaItem* item = AddMediaItemToTrack(rTr);
            if (!item) continue;
            MediaItem_Take* take = AddTakeToMediaItem(item);
            if (!take) continue;

            SetMediaItemTake_Source(take, src);
            const double s1 = posToSec(ae.startPos, ae.timeFormat);
            const double s2 = (ae.lengthPos > 0.01) ? posToSec(ae.startPos + ae.lengthPos, ae.timeFormat) : (s1 + 10.0);
            if (SetMediaItemInfo_Value) {
                SetMediaItemInfo_Value(item, "D_POSITION", s1);
                if (ae.lengthPos > 0.01) SetMediaItemInfo_Value(item, "D_LENGTH", (std::max)(0.05, s2 - s1));
                // 导入音频默认启用节拍时间基准与变速自动拉伸，修改工程速度时自动同步
                SetMediaItemInfo_Value(item, "C_BEATATTACHMODE", 1.0);
                SetMediaItemInfo_Value(item, "C_AUTOSTRETCH", 1.0);
            }
            if (SetMediaItemTakeInfo_Value) {
                if (ae.sourceOffsetSec > 1e-4) SetMediaItemTakeInfo_Value(take, "D_STARTOFFS", ae.sourceOffsetSec);
                if (std::abs(ae.speed - 1.0) > 1e-4) SetMediaItemTakeInfo_Value(take, "D_PLAYRATE", ae.speed);
                if (std::abs(ae.pitchSemis) > 1e-4) SetMediaItemTakeInfo_Value(take, "D_PITCH", ae.pitchSemis);
                SetMediaItemTakeInfo_Value(take, "B_PPITCH", 1.0);
            }
            if (GetSetMediaItemTakeInfo_String && !ae.name.empty()) {
                std::string tn = ae.name;
                GetSetMediaItemTakeInfo_String(take, "P_NAME", tn.data(), true);
            }
            if (UpdateItemInProject) UpdateItemInProject(item);
        }
    };

    for (const S1Track* st : toCreate) {
        const int trCol = ParseS1ColorToReaperNative(st->colorHex, 96, 118, 148);
        MediaTrack* rTr = InsertNamedTrack(nextTrackIdx++, st->name, trCol, st->muted);
        if (!rTr) continue;

        if (st->hasMixParams && SetMediaTrackInfo_Value) {
            SetMediaTrackInfo_Value(rTr, "D_VOL", st->volumeLinear);
            SetMediaTrackInfo_Value(rTr, "D_PAN", st->pan);
        }

        if (st->kind == S1Track::Kind::Folder) {
            if (SetMediaTrackInfo_Value) SetMediaTrackInfo_Value(rTr, "I_FOLDERDEPTH", 1.0);
            continue;
        }

        if (st->kind == S1Track::Kind::Music) {
            ++rep.midiTracks;

            // 5A. 先加载 VST/VST3/CLAP 乐器及音色预设（确保后续 RMF_SparseCC 自动排在音源之前）
            if (opt.importInstruments && !st->instruments.empty()) {
                for (const auto& inst : st->instruments) {
                    if (!inst.instanceUid.empty()) {
                        auto hit = synthHostTracks.find(inst.instanceUid);
                        if (hit != synthHostTracks.end() && hit->second && hit->second != rTr) {
                            // 多轨共用同一音源实例（如多通道 Kontakt）：建立纯 MIDI Send，避免重复占用大量内存
                            if (CreateTrackSend && SetTrackSendInfo_Value) {
                                const int sIdx = CreateTrackSend(rTr, hit->second);
                                if (sIdx >= 0) {
                                    SetTrackSendInfo_Value(rTr, 0, sIdx, "I_SRCCHAN", -1.0);
                                    const int dstMidiCh = std::clamp(st->midiChannel + 1, 1, 16);
                                    SetTrackSendInfo_Value(rTr, 0, sIdx, "I_MIDIFLAGS", static_cast<double>(dstMidiCh << 5));
                                    ++rep.midiRoutedTracks;
                                }
                            }
                            continue;
                        }
                    }

                    bool presetOk = false;
                    const int fxIdx = LoadInstrumentOnTrack(rTr, inst, pluginCatalog, presetOk);
                    if (fxIdx >= 0) {
                        ++rep.instrumentsLoaded;
                        if (presetOk) ++rep.presetsRestored;
                        if (!inst.instanceUid.empty()) {
                            synthHostTracks[inst.instanceUid] = rTr;
                        }
                    } else if (!inst.name.empty()) {
                        const std::string missLabel = inst.format.empty() ? inst.name : (inst.format + ": " + inst.name);
                        if (std::find(rep.missingPlugins.begin(), rep.missingPlugins.end(), missLabel) == rep.missingPlugins.end()) {
                            rep.missingPlugins.push_back(missLabel);
                        }
                    }
                }
            }

            // 按 CC 编号汇集本轨全部 CC0..127 事件，优先写入 RMF 稀疏轨道包络（如 CC64 延音踏板直接以方波稀疏包络显示，不膨胀 MIDI Item）
            std::map<int, std::vector<std::pair<double, int>>> trackCcEnvs;
            const int noteCh = std::clamp(st->midiChannel, 0, 15);

            for (const auto& mp : st->musicParts) {
                if (mp.notes.empty() && mp.ccs.empty() && mp.lyrics.empty()) continue;
                const double partBaseQn = (mp.timeFormat == 0) ? song.timeline.SecToQn(mp.startPos) : mp.startPos;
                double maxNoteEndQn = (mp.timeFormat == 0)
                                          ? (song.timeline.SecToQn(mp.startPos + mp.lengthPos) - partBaseQn)
                                          : mp.lengthPos;
                if (mp.offsetPos <= 1e-6) {
                    for (const auto& n : mp.notes) {
                        if (n.relQn + n.lengthQn > maxNoteEndQn) maxNoteEndQn = n.relQn + n.lengthQn;
                    }
                }
                const double s1 = posToSec(mp.startPos, mp.timeFormat);
                const double s2 = posToSec(partBaseQn + (std::max)(0.25, maxNoteEndQn), 2);
                MediaItem* item = CreateNewMIDIItemInProj ? CreateNewMIDIItemInProj(rTr, s1, (std::max)(s1 + 0.2, s2), nullptr) : nullptr;
                if (!item) continue;
                MediaItem_Take* take = GetActiveTake ? GetActiveTake(item) : nullptr;
                if (!take) continue;

                if (GetSetMediaItemTakeInfo_String && !mp.name.empty()) {
                    std::string tn = mp.name;
                    GetSetMediaItemTakeInfo_String(take, "P_NAME", tn.data(), true);
                }

                if (MIDI_DisableSort) MIDI_DisableSort(take);
                bool noSort = true;

                if (MIDI_InsertNote && MIDI_GetPPQPosFromProjTime) {
                    for (const auto& n : mp.notes) {
                        const double ns = posToSec(partBaseQn + n.relQn, 2);
                        const double ne = posToSec(partBaseQn + n.relQn + n.lengthQn, 2);
                        const double p1 = (std::max)(0.0, MIDI_GetPPQPosFromProjTime(take, ns));
                        const double p2 = (std::max)(p1 + 10.0, MIDI_GetPPQPosFromProjTime(take, ne));
                        MIDI_InsertNote(take, false, false, p1, p2, noteCh, n.pitch, n.velocity, &noSort);
                        ++rep.totalNotes;
                    }
                }
                if (MIDI_InsertCC && MIDI_GetPPQPosFromProjTime) {
                    for (const auto& cc : mp.ccs) {
                        const double cs = posToSec(partBaseQn + cc.relQn, 2);
                        if (cc.kind == 0 && cc.ccNum >= 0 && cc.ccNum <= 127) {
                            trackCcEnvs[cc.ccNum].emplace_back(cs, cc.value);
                            ++rep.totalCcs;
                        } else {
                            const double ppq = MIDI_GetPPQPosFromProjTime(take, cs);
                            if (cc.kind == 1) {
                                MIDI_InsertCC(take, false, false, ppq, 0xE0, noteCh, cc.value & 0x7F, (cc.value >> 7) & 0x7F);
                            } else if (cc.kind == 2) {
                                MIDI_InsertCC(take, false, false, ppq, 0xD0, noteCh, cc.value, 0);
                            } else if (cc.kind == 3) {
                                MIDI_InsertCC(take, false, false, ppq, 0xC0, noteCh, cc.value, 0);
                            }
                            ++rep.totalCcs;
                        }
                    }
                }
                if (opt.importLyrics && MIDI_InsertTextSysexEvt && MIDI_GetPPQPosFromProjTime) {
                    for (const auto& ly : mp.lyrics) {
                        const double ls = posToSec(ly.absQn, 2);
                        const double ppq = MIDI_GetPPQPosFromProjTime(take, ls);
                        MIDI_InsertTextSysexEvt(take, false, false, ppq, 5 /*MIDI Lyric*/, ly.text.c_str(), static_cast<int>(ly.text.size()));
                        ++rep.midiLyrics;
                    }
                }
                if (MIDI_Sort) MIDI_Sort(take);
                if (UpdateItemInProject) UpdateItemInProject(item);
            }

            // 兼容 DAWproject 混合轨（同时包含 MIDI 与音频事件）
            if (opt.importAudioTracks && !st->audioEvents.empty()) {
                importAudioEventsOnTrack(rTr, st->audioEvents);
            }

            // 将本轨 CC0..127 写入 RMF_SparseCC_Lo / Hi 稀疏轨道包络（CC64..69 延音踏板用方波 shape=1 并合并同时间戳双点）
            if (!trackCcEnvs.empty() && InsertEnvelopePoint && Envelope_SortPoints) {
                for (auto& [ccNum, pts] : trackCcEnvs) {
                    // 关键：必须使用稳定排序！Studio One 在同时间戳写 (t, 0) + (t, 127) 表示上升沿，不稳定排序会颠倒踏板开关！
                    std::stable_sort(pts.begin(), pts.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
                    double envMin = 0.0, envMax = 127.0;
                    TrackEnvelope* env = EnsureSparseCcEnvelopeOnTrack(rTr, ccNum, envMin, envMax);
                    if (env) {
                        const bool isPedal = (ccNum >= 64 && ccNum <= 69);
                        const int shape = isPedal ? 1 : 0;
                        auto toEnvVal = [&](int v127) -> double {
                            return envMin + (static_cast<double>(std::clamp(v127, 0, 127)) / 127.0) * (envMax - envMin);
                        };
                        bool noSort = true;
                        if (isPedal) {
                            // 合并同时间戳竖直沿（保留最终状态），再消除连续同值点
                            std::vector<std::pair<double, int>> clean;
                            clean.reserve(pts.size());
                            for (const auto& p : pts) {
                                if (!clean.empty() && std::abs(clean.back().first - p.first) < 1e-4) {
                                    clean.back().second = p.second;
                                } else {
                                    clean.push_back(p);
                                }
                            }
                            std::vector<std::pair<double, int>> dedup;
                            dedup.reserve(clean.size());
                            for (const auto& p : clean) {
                                if (!dedup.empty() && dedup.back().second == p.second) continue;
                                dedup.push_back(p);
                            }
                            // REAPER 对首点之前默认取首点值：若首点踩下踏板，在首点前 2ms 补 0 锚点避免开局粘连
                            if (!dedup.empty() && dedup.front().second > 0 && dedup.front().first > 0.002) {
                                InsertEnvelopePoint(env, (std::max)(0.0, dedup.front().first - 0.002), toEnvVal(0), 1, 0.0, false, &noSort);
                            }
                            for (const auto& p : dedup) {
                                InsertEnvelopePoint(env, p.first, toEnvVal(p.second), 1, 0.0, false, &noSort);
                            }
                        } else {
                            int lastVal = -999;
                            for (size_t pi = 0; pi < pts.size(); ++pi) {
                                if (pts[pi].second == lastVal && pi + 1 < pts.size() && pts[pi + 1].second == lastVal) {
                                    continue;
                                }
                                lastVal = pts[pi].second;
                                InsertEnvelopePoint(env, pts[pi].first, toEnvVal(pts[pi].second), shape, 0.0, false, &noSort);
                            }
                        }
                        Envelope_SortPoints(env);
                    } else if (MIDI_InsertCC && MIDI_GetPPQPosFromProjTime) {
                        // 兜底：若 JSFX 缺失则退回写入首个 MIDI Take 原生 CC
                        if (MediaItem* firstItem = GetTrackMediaItem ? GetTrackMediaItem(rTr, 0) : nullptr) {
                            if (MediaItem_Take* firstTake = GetActiveTake ? GetActiveTake(firstItem) : nullptr) {
                                for (const auto& [tSec, val] : pts) {
                                    const double ppq = MIDI_GetPPQPosFromProjTime(firstTake, tSec);
                                    MIDI_InsertCC(firstTake, false, false, ppq, 0xB0, 0, ccNum, val);
                                }
                                if (MIDI_Sort) MIDI_Sort(firstTake);
                            }
                        }
                    }
                }
            }
        } else if (st->kind == S1Track::Kind::Audio) {
            ++rep.audioTracks;
            importAudioEventsOnTrack(rTr, st->audioEvents);
        }

        // 若为当前文件夹最后一条子轨，关闭文件夹层级
        if (!st->parentFolderId.empty()) {
            auto it = remainingInFolder.find(st->parentFolderId);
            if (it != remainingInFolder.end()) {
                --(it->second);
                if (it->second == 0 && SetMediaTrackInfo_Value) {
                    SetMediaTrackInfo_Value(rTr, "I_FOLDERDEPTH", -1.0);
                }
            }
        }
    }

    if (TrackList_AdjustWindows) TrackList_AdjustWindows(false);
    if (UpdateArrange) UpdateArrange();
    if (UpdateTimeline) UpdateTimeline();
    ProjectContext::RefreshNow();

    // 广播和弦轨刷新事件，让 chord-track 与 scale-assistant 立即同步；并按勾选自动呼出和弦工作台
    EventBus::Publish("chord_track.refresh", {
        {"source", "studio-one-import"},
        {"song", song.songName},
        {"first_chord", firstImportedChordLabel},
        {"chord_count", std::to_string(rep.chords)},
    });
    if (opt.openChordWorkbench && rep.chords > 0) {
        EventBus::Publish("chord_track.open_workbench", {
            {"source", "studio-one-import"},
            {"first_chord", firstImportedChordLabel},
        });
    }

    return rep;
}

// ============================================================================
// 原生 REAPER 暗色 Win32 导入预览与选项对话框
// ============================================================================
struct ImportDialogState {
    HWND hwnd = nullptr;
    bool classRegistered = false;
    HFONT fontNorm = nullptr;
    HFONT fontBold = nullptr;
    HBRUSH brBg = nullptr;
    int footerDividerY = 0;

    ParsedSong song;
    bool hasParsedSong = false;

    HWND lblHeader = nullptr;
    HWND lvSummary = nullptr;
    HWND chkTempo = nullptr;
    HWND chkChords = nullptr;
    HWND chkOpenChordWb = nullptr;
    HWND chkMarkers = nullptr;
    HWND chkLyrics = nullptr;
    HWND chkMidi = nullptr;
    HWND chkInstruments = nullptr;
    HWND chkAudio = nullptr;
    HWND chkClearOld = nullptr;
    HWND btnPickOther = nullptr;
    HWND btnImport = nullptr;
    HWND btnCancel = nullptr;
} g_dlg;

LRESULT CALLBACK DarkImportLvHeaderProc(
    HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam, UINT_PTR subclassId, DWORD_PTR /*refData*/) {
    if (msg == WM_NCDESTROY) {
        RemoveWindowSubclass(hwnd, DarkImportLvHeaderProc, subclassId);
        return DefSubclassProc(hwnd, msg, wParam, lParam);
    }
    if (msg == WM_NOTIFY && lParam != 0) {
        auto* hdr = reinterpret_cast<NMHDR*>(lParam);
        if (hdr->code == NM_CUSTOMDRAW && hdr->hwndFrom == ListView_GetHeader(hwnd)) {
            auto* cd = reinterpret_cast<NMCUSTOMDRAW*>(lParam);
            if (cd->dwDrawStage == CDDS_PREPAINT) return CDRF_NOTIFYITEMDRAW;
            if (cd->dwDrawStage == CDDS_ITEMPREPAINT) {
                SetTextColor(cd->hdc, RGB(214, 218, 226));
                return CDRF_DODEFAULT;
            }
        }
    }
    return DefSubclassProc(hwnd, msg, wParam, lParam);
}

void PopulateSummaryList(HWND lv, const ParsedSong& s) {
    if (!lv || !IsWindow(lv)) return;
    ListView_DeleteAllItems(lv);

    const double initBpm = s.timeline.segs.empty() ? 120.0 : s.timeline.segs.front().bpm;
    const int initNum = s.timeSigs.empty() ? 4 : s.timeSigs.front().num;
    const int initDen = s.timeSigs.empty() ? 4 : s.timeSigs.front().den;

    char bpmBuf[32] = {};
    snprintf(bpmBuf, sizeof(bpmBuf), "%.2f", initBpm);

    std::string fmtVal = (s.format == ProjectFormat::DawProject) ? "DAWproject (.dawproject)" : "Studio One (.song)";
    if (!s.sourceApp.empty()) fmtVal += " · " + s.sourceApp;

    std::string timeVal = std::to_string(s.sampleRate) + " Hz · " + bpmBuf + " BPM · " +
                          std::to_string(initNum) + "/" + std::to_string(initDen);
    if (s.timeline.segs.size() > 1 || s.timeSigs.size() > 1) {
        timeVal += " · " + std::to_string(s.timeline.segs.size()) + " 变速 / " + std::to_string(s.timeSigs.size()) + " 变拍";
    }

    std::string instVal = std::to_string(s.instrumentCount) + " / " + std::to_string(s.presetCount);
    if (!s.uniqueInstrumentNames.empty()) {
        instVal += " (";
        for (size_t i = 0; i < s.uniqueInstrumentNames.size() && i < 4; ++i) {
            if (i > 0) instVal += ", ";
            instVal += s.uniqueInstrumentNames[i];
        }
        if (s.uniqueInstrumentNames.size() > 4) instVal += "...";
        instVal += ")";
    }

    const size_t rgnCnt = s.arrangerSections.empty()
                              ? (s.markers.size() >= 2 ? (s.markers.size() - 2) : 0)
                              : s.arrangerSections.size();

    auto addRow = [&](int row, const wchar_t* k, const std::string& v) {
        LVITEMW lvi{};
        lvi.mask = LVIF_TEXT;
        lvi.iItem = row;
        lvi.pszText = const_cast<wchar_t*>(k);
        ListView_InsertItem(lv, &lvi);
        std::wstring wv = Utf8ToWide(v);
        ListView_SetItemText(lv, row, 1, wv.data());
    };

    int r = 0;
    addRow(r++, L"格式", fmtVal);
    addRow(r++, L"速度 / 拍号", timeVal);
    addRow(r++, L"和弦", std::to_string(s.chords.size()));
    addRow(r++, L"乐器 / 预设", instVal);
    addRow(r++, L"标记 / 区域", std::to_string(s.markers.size()) + " / " + std::to_string(rgnCnt));
    addRow(r++, L"歌词", std::to_string(s.totalLyrics));
    addRow(r++, L"MIDI 轨道", std::to_string(s.musicTrackCount) + " 轨 · " + std::to_string(s.totalNotes) + " 音符 · " + std::to_string(s.totalCcs) + " CC");
    addRow(r++, L"音频轨道", std::to_string(s.audioTrackCount) + " 轨 · " + std::to_string(s.audioFilesFound) + " 文件");
}

void OpenProjectFilePickerAndShowDialog(int defaultFilterIdx = 1);

void UpdateDialogFromParsedSong() {
    if (!g_dlg.hwnd) return;
    const bool isDp = (g_dlg.song.format == ProjectFormat::DawProject);
    SetWindowTextW(g_dlg.hwnd, isDp ? L"导入 DAWproject 工程" : L"导入 Studio One 工程");
    if (g_dlg.lblHeader) {
        const std::wstring hdr = Utf8ToWide(g_dlg.song.songName) + (isDp ? L".dawproject" : L".song");
        SetWindowTextW(g_dlg.lblHeader, hdr.c_str());
    }
    if (g_dlg.lvSummary) {
        PopulateSummaryList(g_dlg.lvSummary, g_dlg.song);
    }
}

double GetWindowDpiScale(HWND hwnd) noexcept {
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

LRESULT CALLBACK ImportDlgProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
        case WM_CREATE: {
            HINSTANCE hi = GetModuleHandleW(nullptr);
            const double dpi = GetWindowDpiScale(hwnd);
            auto sc = [&](int v) noexcept -> int { return static_cast<int>(std::lround(v * dpi)); };

            g_dlg.fontNorm = CreateFontW(-sc(13), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                                         DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                                         CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Microsoft YaHei UI");
            g_dlg.fontBold = CreateFontW(-sc(14), 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE,
                                         DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                                         CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Microsoft YaHei UI");
            g_dlg.brBg = CreateSolidBrush(RGB(40, 41, 44));

            auto mk = [&](const wchar_t* cls, const wchar_t* txt, DWORD style, int id, int x, int y, int w, int h, DWORD ex = 0, bool bold = false) -> HWND {
                HWND c = CreateWindowExW(ex, cls, txt, WS_CHILD | WS_VISIBLE | style,
                                         sc(x), sc(y), sc(w), sc(h), hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), hi, nullptr);
                if (c) {
                    SendMessageW(c, WM_SETFONT, reinterpret_cast<WPARAM>(bold ? g_dlg.fontBold : g_dlg.fontNorm), TRUE);
                    ApplyNativeDarkTheme(c, L"DarkMode_Explorer");
                }
                return c;
            };

            g_dlg.lblHeader = mk(L"STATIC", L"", SS_LEFT | SS_ENDELLIPSIS, 2001, 16, 14, 488, 22, 0, true);
            g_dlg.lvSummary = mk(WC_LISTVIEWW, L"", LVS_REPORT | LVS_SINGLESEL | LVS_NOSORTHEADER, 2002, 16, 44, 488, 178, WS_EX_CLIENTEDGE);
            ListView_SetExtendedListViewStyle(g_dlg.lvSummary, LVS_EX_FULLROWSELECT | LVS_EX_DOUBLEBUFFER);
            ListView_SetBkColor(g_dlg.lvSummary, RGB(30, 31, 34));
            ListView_SetTextBkColor(g_dlg.lvSummary, RGB(30, 31, 34));
            ListView_SetTextColor(g_dlg.lvSummary, RGB(224, 226, 232));
            if (HWND hdr = ListView_GetHeader(g_dlg.lvSummary)) {
                ApplyNativeDarkTheme(hdr, L"DarkMode_ItemsView");
            }
            SetWindowSubclass(g_dlg.lvSummary, DarkImportLvHeaderProc, 0x524D4841u, 0);
            {
                LVCOLUMNW col{};
                col.mask = LVCF_TEXT | LVCF_WIDTH;
                col.pszText = const_cast<wchar_t*>(L"项目");
                col.cx = sc(110);
                ListView_InsertColumn(g_dlg.lvSummary, 0, &col);
                col.pszText = const_cast<wchar_t*>(L"内容");
                col.cx = sc(356);
                ListView_InsertColumn(g_dlg.lvSummary, 1, &col);
            }

            auto mkChk = [&](const wchar_t* txt, int id, int x, int y, int w, bool checked) -> HWND {
                HWND c = mk(L"BUTTON", txt, BS_AUTOCHECKBOX | WS_TABSTOP, id, x, y, w, 22);
                SendMessageW(c, BM_SETCHECK, checked ? BST_CHECKED : BST_UNCHECKED, 0);
                return c;
            };
            g_dlg.chkTempo       = mkChk(L"速度与拍号", 2101, 18, 234, 228, true);
            g_dlg.chkMidi        = mkChk(L"MIDI 轨道与 CC", 2105, 266, 234, 236, true);
            g_dlg.chkChords      = mkChk(L"和弦轨道", 2102, 18, 260, 228, true);
            g_dlg.chkInstruments = mkChk(L"乐器插件与预设", 2109, 266, 260, 236, true);
            g_dlg.chkMarkers     = mkChk(L"标记与区域", 2103, 18, 286, 228, true);
            g_dlg.chkAudio       = mkChk(L"音频轨道", 2106, 266, 286, 236, true);
            g_dlg.chkLyrics      = mkChk(L"歌词轨道", 2104, 18, 312, 228, true);
            g_dlg.chkOpenChordWb = mkChk(L"打开和弦工作台", 2108, 266, 312, 236, true);
            g_dlg.chkClearOld    = mkChk(L"清空现有标记与和弦", 2107, 18, 344, 480, false);

            g_dlg.footerDividerY = sc(376);
            g_dlg.btnPickOther = mk(L"BUTTON", L"选择文件...", BS_PUSHBUTTON | WS_TABSTOP, 2201, 16, 388, 104, 28);
            g_dlg.btnImport = mk(L"BUTTON", L"导入", BS_DEFPUSHBUTTON | WS_TABSTOP, 2202, 326, 388, 88, 28, 0, true);
            g_dlg.btnCancel = mk(L"BUTTON", L"取消", BS_PUSHBUTTON | WS_TABSTOP, 2203, 422, 388, 82, 28);
            return 0;
        }
        case WM_CTLCOLORSTATIC:
        case WM_CTLCOLORBTN: {
            HDC dc = reinterpret_cast<HDC>(wParam);
            SetTextColor(dc, RGB(224, 226, 232));
            SetBkColor(dc, RGB(40, 41, 44));
            return reinterpret_cast<LRESULT>(g_dlg.brBg);
        }
        case WM_ERASEBKGND: {
            HDC dc = reinterpret_cast<HDC>(wParam);
            RECT rc{};
            GetClientRect(hwnd, &rc);
            FillRect(dc, &rc, g_dlg.brBg);
            return 1;
        }
        case WM_PAINT: {
            PAINTSTRUCT ps{};
            HDC dc = BeginPaint(hwnd, &ps);
            RECT rc{};
            GetClientRect(hwnd, &rc);
            FillRect(dc, &rc, g_dlg.brBg);
            if (g_dlg.footerDividerY > 0) {
                HPEN pen = CreatePen(PS_SOLID, 1, RGB(60, 62, 68));
                HGDIOBJ oldPen = SelectObject(dc, pen);
                MoveToEx(dc, 14, g_dlg.footerDividerY, nullptr);
                LineTo(dc, rc.right - 14, g_dlg.footerDividerY);
                SelectObject(dc, oldPen);
                DeleteObject(pen);
            }
            EndPaint(hwnd, &ps);
            return 0;
        }
        case WM_COMMAND: {
            const int id = LOWORD(wParam);
            if (id == 2201) {
                OpenProjectFilePickerAndShowDialog(1);
                return 0;
            }
            if (id == 2202 && g_dlg.hasParsedSong) {
                ImportOptions opt;
                opt.importTempoAndTimeSig = (SendMessageW(g_dlg.chkTempo, BM_GETCHECK, 0, 0) == BST_CHECKED);
                opt.importChords = (SendMessageW(g_dlg.chkChords, BM_GETCHECK, 0, 0) == BST_CHECKED);
                opt.openChordWorkbench = (SendMessageW(g_dlg.chkOpenChordWb, BM_GETCHECK, 0, 0) == BST_CHECKED);
                opt.importMarkersAndSuperRegions = (SendMessageW(g_dlg.chkMarkers, BM_GETCHECK, 0, 0) == BST_CHECKED);
                opt.importLyrics = (SendMessageW(g_dlg.chkLyrics, BM_GETCHECK, 0, 0) == BST_CHECKED);
                opt.importMidiTracks = (SendMessageW(g_dlg.chkMidi, BM_GETCHECK, 0, 0) == BST_CHECKED);
                opt.importInstruments = (SendMessageW(g_dlg.chkInstruments, BM_GETCHECK, 0, 0) == BST_CHECKED);
                opt.importAudioTracks = (SendMessageW(g_dlg.chkAudio, BM_GETCHECK, 0, 0) == BST_CHECKED);
                opt.clearExistingMarkersAndTempo = (SendMessageW(g_dlg.chkClearOld, BM_GETCHECK, 0, 0) == BST_CHECKED);

                ShowWindow(hwnd, SW_HIDE);
                const ImportReport rep = ExecuteImportIntoReaper(g_dlg.song, opt);

                if (ShowMessageBox && !rep.missingPlugins.empty()) {
                    std::ostringstream oss;
                    oss << "未找到以下插件：\n";
                    for (size_t i = 0; i < rep.missingPlugins.size() && i < 12; ++i) {
                        oss << "  - " << rep.missingPlugins[i] << "\n";
                    }
                    ShowMessageBox(oss.str().c_str(), "导入完成", 0);
                }
                return 0;
            }
            if (id == 2203) {
                ShowWindow(hwnd, SW_HIDE);
                return 0;
            }
            break;
        }
        case WM_CLOSE:
            ShowWindow(hwnd, SW_HIDE);
            return 0;
        case WM_DESTROY:
            if (g_dlg.fontNorm) { DeleteObject(g_dlg.fontNorm); g_dlg.fontNorm = nullptr; }
            if (g_dlg.fontBold) { DeleteObject(g_dlg.fontBold); g_dlg.fontBold = nullptr; }
            if (g_dlg.brBg) { DeleteObject(g_dlg.brBg); g_dlg.brBg = nullptr; }
            g_dlg.hwnd = nullptr;
            return 0;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

void ShowImportDialogForSong(const std::wstring& songPath) {
    ParsedSong parsed;
    std::string err;
    if (!ParseProjectFile(songPath, parsed, err)) {
        if (ShowMessageBox) ShowMessageBox(err.c_str(), "工程解析失败", 0);
        return;
    }
    g_dlg.song = std::move(parsed);
    g_dlg.hasParsedSong = true;

    if (!g_dlg.hwnd || !IsWindow(g_dlg.hwnd)) {
        HINSTANCE hi = GetModuleHandleW(nullptr);
        HICON icBig = ResolveReaperAppIcon(false);
        HICON icSm = ResolveReaperAppIcon(true);
        if (!g_dlg.classRegistered) {
            WNDCLASSEXW wc{};
            wc.cbSize = sizeof(wc);
            wc.lpfnWndProc = ImportDlgProc;
            wc.hInstance = hi;
            wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
            wc.hIcon = icBig;
            wc.hIconSm = icSm;
            wc.lpszClassName = L"RMF_StudioOneImportDlg";
            if (RegisterClassExW(&wc)) g_dlg.classRegistered = true;
        }
        HWND owner = GetMainHwnd ? GetMainHwnd() : nullptr;
        const double dpi = GetWindowDpiScale(owner);
        RECT rc{0, 0, static_cast<LONG>(std::lround(520.0 * dpi)), static_cast<LONG>(std::lround(430.0 * dpi))};
        AdjustWindowRectEx(&rc, WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU, FALSE, 0);
        const int w = rc.right - rc.left;
        const int h = rc.bottom - rc.top;
        g_dlg.hwnd = CreateWindowExW(
            0, L"RMF_StudioOneImportDlg", L"导入工程",
            WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_CLIPCHILDREN,
            CW_USEDEFAULT, CW_USEDEFAULT, w, h,
            owner, nullptr, hi, nullptr);
        if (g_dlg.hwnd) {
            if (icBig) SendMessageW(g_dlg.hwnd, WM_SETICON, ICON_BIG, reinterpret_cast<LPARAM>(icBig));
            if (icSm) SendMessageW(g_dlg.hwnd, WM_SETICON, ICON_SMALL, reinterpret_cast<LPARAM>(icSm));
            const BOOL dark = TRUE;
            DwmSetWindowAttribute(g_dlg.hwnd, 20, &dark, sizeof(dark));
            COLORREF cap = RGB(34, 34, 36);
            COLORREF txt = RGB(230, 232, 236);
            COLORREF border = RGB(66, 68, 74);
            DwmSetWindowAttribute(g_dlg.hwnd, 35, &cap, sizeof(cap));
            DwmSetWindowAttribute(g_dlg.hwnd, 36, &txt, sizeof(txt));
            DwmSetWindowAttribute(g_dlg.hwnd, 34, &border, sizeof(border));
        }
    }

    if (g_dlg.hwnd) {
        UpdateDialogFromParsedSong();
        ShowWindow(g_dlg.hwnd, SW_SHOW);
        SetForegroundWindow(g_dlg.hwnd);
    }
}

void OpenProjectFilePickerAndShowDialog(int defaultFilterIdx) {
    wchar_t fileBuf[MAX_PATH * 4] = {};
    OPENFILENAMEW ofn{};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = (g_dlg.hwnd && IsWindowVisible(g_dlg.hwnd)) ? g_dlg.hwnd : (GetMainHwnd ? GetMainHwnd() : nullptr);
    ofn.lpstrFile = fileBuf;
    ofn.nMaxFile = static_cast<DWORD>(std::size(fileBuf));
    ofn.lpstrFilter = L"工程文件 (*.song; *.dawproject)\0*.song;*.dawproject;*.dawprojects\0Studio One (*.song)\0*.song\0DAWproject (*.dawproject)\0*.dawproject;*.dawprojects\0所有文件 (*.*)\0*.*\0";
    ofn.nFilterIndex = static_cast<DWORD>(std::clamp(defaultFilterIdx, 1, 4));
    ofn.lpstrTitle = (defaultFilterIdx == 3) ? L"导入 DAWproject 工程" : L"导入工程";
    std::error_code ec;
    const wchar_t* defaultDir = L"D:\\Projects\\Studio One Projects";
    if (std::filesystem::exists(defaultDir, ec)) {
        ofn.lpstrInitialDir = defaultDir;
    }
    ofn.Flags = OFN_PATHMUSTEXIST | OFN_FILEMUSTEXIST | OFN_NOCHANGEDIR;
    if (!GetOpenFileNameW(&ofn)) return;
    ShowImportDialogForSong(fileBuf);
}

// ============================================================================
// Mod 类与自注册
// ============================================================================
class StudioOneImportMod final : public IMod {
public:
    const char* Id() const noexcept override { return "studio-one-import"; }
    const char* DisplayName() const noexcept override { return "工程导入"; }
    ModDomain Domain() const noexcept override { return ModDomain::Workflow; }
    int Priority() const noexcept override { return 32; }

    ModActivationResult Activate(const ModContext& /*ctx*/) override {
        ModActivationResult res;
        int actions = 0;

        if (CommandRegistry::Register(
                ModDomain::Workflow,
                "RMF_S1_IMPORT_SONG",
                "RMF：导入 Studio One / DAWproject 工程",
                []() { OpenProjectFilePickerAndShowDialog(1); },
                "📂  导入 Studio One / DAWproject...",
                "📂  工程导入",
                0) > 0) {
            ++actions;
        }

        if (CommandRegistry::Register(
                ModDomain::Workflow,
                "RMF_DAWPROJECT_IMPORT",
                "RMF：导入 DAWproject 工程",
                []() { OpenProjectFilePickerAndShowDialog(3); },
                "🌐  导入 DAWproject...",
                "📂  工程导入",
                0) > 0) {
            ++actions;
        }

        if (CommandRegistry::Register(
                ModDomain::Workflow,
                "RMF_S1_IMPORT_FROM_EXTSTATE",
                "RMF：从 ExtState 导入工程",
                []() {
                    if (!GetProjExtState) return;
                    char buf[2048] = {};
                    if ((GetProjExtState(nullptr, "RMF_S1_IMPORT", "song_path", buf, static_cast<int>(sizeof(buf))) > 0 && buf[0] != '\0') ||
                        (GetProjExtState(nullptr, "RMF_S1_IMPORT", "project_path", buf, static_cast<int>(sizeof(buf))) > 0 && buf[0] != '\0')) {
                        ShowImportDialogForSong(Utf8ToWide(buf));
                    } else {
                        OpenProjectFilePickerAndShowDialog(1);
                    }
                },
                "", "", 0) > 0) {
            ++actions;
        }

        SettingsUi::RegisterSection(SettingsSection{
            Id(),
            "工程导入",
            "",
            []() { OpenProjectFilePickerAndShowDialog(1); },
            "导入...",
        });

        res.status = ModHealthStatus::Active;
        res.registeredActions = actions;
        res.detail = "Zero-dependency Studio One (.song) & DAWproject (.dawproject) importer with VST/CLAP preset loading & Chord Workbench binding";
        return res;
    }

    void OnStateChanged(const StateSnapshot& /*state*/) override {}

    void Shutdown(bool isProcessTerminating) override {
        if (g_dlg.hwnd && IsWindow(g_dlg.hwnd) && !isProcessTerminating) {
            DestroyWindow(g_dlg.hwnd);
            g_dlg.hwnd = nullptr;
        }
    }
};

} // namespace
} // namespace rmf::mods

RMF_REGISTER_MOD(rmf::mods::StudioOneImportMod)
