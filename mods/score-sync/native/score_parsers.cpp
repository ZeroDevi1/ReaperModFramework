#include "score_parsers.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <numeric>
#include <set>
#include <sstream>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

namespace rmf::score {
namespace {

constexpr int kStandardPpq = 960;
constexpr double kDefaultBpm = 100.0;

// ============================================================================
// 基础字符串与编码工具
// ============================================================================
std::string WideToUtf8(const std::wstring& w) {
    if (w.empty()) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    if (n <= 0) return {};
    std::string out(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()), out.data(), n, nullptr, nullptr);
    return out;
}

std::string Trim(std::string s) {
    size_t b = 0;
    while (b < s.size() && std::isspace(static_cast<unsigned char>(s[b]))) ++b;
    size_t e = s.size();
    while (e > b && std::isspace(static_cast<unsigned char>(s[e - 1]))) --e;
    if (b == 0 && e == s.size()) return s;
    return s.substr(b, e - b);
}

std::string ToLowerAscii(std::string s) {
    for (char& c : s) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    return s;
}

bool EndsWithInsensitive(std::string_view str, std::string_view suffix) noexcept {
    if (str.size() < suffix.size()) return false;
    const size_t off = str.size() - suffix.size();
    for (size_t i = 0; i < suffix.size(); ++i) {
        const unsigned char a = static_cast<unsigned char>(str[off + i]);
        const unsigned char b = static_cast<unsigned char>(suffix[i]);
        if (std::tolower(a) != std::tolower(b)) return false;
    }
    return true;
}

bool ContainsInsensitive(std::string_view hay, std::string_view needle) noexcept {
    if (needle.empty()) return true;
    if (hay.size() < needle.size()) return false;
    for (size_t i = 0; i + needle.size() <= hay.size(); ++i) {
        bool ok = true;
        for (size_t j = 0; j < needle.size(); ++j) {
            if (std::tolower(static_cast<unsigned char>(hay[i + j])) !=
                std::tolower(static_cast<unsigned char>(needle[j]))) {
                ok = false;
                break;
            }
        }
        if (ok) return true;
    }
    return false;
}

void AppendUtf8CodePoint(std::string& out, uint32_t cp) {
    if (cp == 0 || cp > 0x10FFFFu) return;
    if (cp <= 0x7Fu) {
        out.push_back(static_cast<char>(cp));
    } else if (cp <= 0x7FFu) {
        out.push_back(static_cast<char>(0xC0u | (cp >> 6)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    } else if (cp <= 0xFFFFu) {
        out.push_back(static_cast<char>(0xE0u | (cp >> 12)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    } else {
        out.push_back(static_cast<char>(0xF0u | (cp >> 18)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 12) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    }
}

std::string XmlUnescape(std::string_view s) {
    if (s.find('&') == std::string_view::npos) return std::string(s);
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '&') {
            const size_t semi = s.find(';', i + 1);
            if (semi != std::string_view::npos && semi - i <= 12) {
                const std::string_view ent = s.substr(i + 1, semi - i - 1);
                if (ent == "amp") { out.push_back('&'); i = semi; continue; }
                if (ent == "lt") { out.push_back('<'); i = semi; continue; }
                if (ent == "gt") { out.push_back('>'); i = semi; continue; }
                if (ent == "quot") { out.push_back('"'); i = semi; continue; }
                if (ent == "apos") { out.push_back('\''); i = semi; continue; }
                if (ent == "nbsp") { out.push_back(' '); i = semi; continue; }
                if (!ent.empty() && ent[0] == '#') {
                    std::string numStr(ent.substr(1));
                    unsigned long cp = 0;
                    if (!numStr.empty() && (numStr[0] == 'x' || numStr[0] == 'X')) {
                        cp = std::strtoul(numStr.c_str() + 1, nullptr, 16);
                    } else {
                        cp = std::strtoul(numStr.c_str(), nullptr, 10);
                    }
                    if (cp > 0 && cp <= 0x10FFFFul) {
                        AppendUtf8CodePoint(out, static_cast<uint32_t>(cp));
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

bool TryParseInt(const std::string& s, int& out) noexcept {
    const std::string t = Trim(s);
    if (t.empty()) return false;
    char* end = nullptr;
    const long v = std::strtol(t.c_str(), &end, 10);
    if (end == t.c_str()) return false;
    out = static_cast<int>(v);
    return true;
}

bool TryParseDouble(const std::string& s, double& out) noexcept {
    const std::string t = Trim(s);
    if (t.empty()) return false;
    char* end = nullptr;
    const double v = std::strtod(t.c_str(), &end);
    if (end == t.c_str() || !std::isfinite(v)) return false;
    out = v;
    return true;
}

std::string ReplaceAll(std::string s, std::string_view from, std::string_view to) {
    if (from.empty()) return s;
    size_t pos = 0;
    while ((pos = s.find(from, pos)) != std::string::npos) {
        s.replace(pos, from.size(), to);
        pos += to.size();
    }
    return s;
}

// ============================================================================
// 零依赖纯 C++20 RFC 1951 DEFLATE + ZIP 解压器（支持 .mscz 与 .mxl）
// ============================================================================
namespace zip {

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
                for (int i = 0; i <= 143; ++i) ll[static_cast<size_t>(i)] = 8;
                for (int i = 144; i <= 255; ++i) ll[static_cast<size_t>(i)] = 9;
                for (int i = 256; i <= 279; ++i) ll[static_cast<size_t>(i)] = 7;
                for (int i = 280; i <= 287; ++i) ll[static_cast<size_t>(i)] = 8;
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
                    cl[static_cast<size_t>(kCodeOrder[i])] = static_cast<uint8_t>(br.ReadBits(3));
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

struct Entry {
    std::string name;
    uint16_t method = 0;
    uint32_t compSize = 0;
    uint32_t uncompSize = 0;
    uint32_t localHeaderOffset = 0;
};

class Archive {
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

        const size_t minOff = (data_.size() > 65557) ? (data_.size() - 65557) : 0;
        size_t eocd = std::string::npos;
        for (size_t i = data_.size() - 22;; --i) {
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
            Entry e;
            e.method = RdU16(data_.data() + pos + 10);
            e.compSize = RdU32(data_.data() + pos + 20);
            e.uncompSize = RdU32(data_.data() + pos + 24);
            const uint16_t nameLen = RdU16(data_.data() + pos + 28);
            const uint16_t extraLen = RdU16(data_.data() + pos + 30);
            const uint16_t commentLen = RdU16(data_.data() + pos + 32);
            e.localHeaderOffset = RdU32(data_.data() + pos + 42);
            if (pos + 46 + nameLen > data_.size()) break;
            e.name.assign(reinterpret_cast<const char*>(data_.data() + pos + 46), nameLen);
            entries_.push_back(std::move(e));
            pos += 46 + nameLen + extraLen + commentLen;
        }
        return !entries_.empty();
    }

    const std::vector<Entry>& Entries() const noexcept { return entries_; }

    bool ExtractString(const Entry& e, std::string& out) const {
        if (e.localHeaderOffset + 30 > data_.size()) return false;
        const uint8_t* lh = data_.data() + e.localHeaderOffset;
        if (RdU32(lh) != 0x04034B50u) return false;
        const uint16_t nLen = RdU16(lh + 26);
        const uint16_t xLen = RdU16(lh + 28);
        const size_t dataOff = static_cast<size_t>(e.localHeaderOffset) + 30 + nLen + xLen;
        if (dataOff + e.compSize > data_.size()) return false;

        std::vector<uint8_t> bytes;
        if (e.method == 0) {
            bytes.assign(data_.data() + dataOff, data_.data() + dataOff + e.compSize);
        } else if (e.method == 8) {
            if (!InflateRaw(data_.data() + dataOff, e.compSize, bytes, e.uncompSize)) return false;
        } else {
            return false;
        }
        size_t off = 0;
        if (bytes.size() >= 3 && bytes[0] == 0xEF && bytes[1] == 0xBB && bytes[2] == 0xBF) off = 3;
        out.assign(reinterpret_cast<const char*>(bytes.data() + off), bytes.size() - off);
        return true;
    }

    bool ExtractStringByPath(const std::string& targetPath, std::string& out) const {
        std::string norm = targetPath;
        while (!norm.empty() && (norm.front() == '/' || norm.front() == '\\')) norm.erase(norm.begin());
        std::replace(norm.begin(), norm.end(), '\\', '/');
        const std::string low = ToLowerAscii(norm);
        for (const auto& e : entries_) {
            std::string en = e.name;
            std::replace(en.begin(), en.end(), '\\', '/');
            if (en == norm || ToLowerAscii(en) == low) {
                return ExtractString(e, out);
            }
        }
        return false;
    }

private:
    std::vector<uint8_t> data_;
    std::vector<Entry> entries_;
};

} // namespace zip

// ============================================================================
// 高速轻量 XML DOM 解析器（完整支持 UTF-8 实体、CDATA、混合文本节点）
// ============================================================================
struct XmlNode {
    std::string tag; // 本地标签名（自动去除命名空间前缀）
    std::string text;
    std::vector<std::pair<size_t, std::string>> mixedText; // 仅对富文本节点记录混合文本在 children 间的精确顺序
    std::vector<std::pair<std::string, std::string>> attrs;
    std::vector<XmlNode> children;

    std::string Attr(std::string_view key, const char* def = "") const {
        for (const auto& kv : attrs) {
            if (kv.first == key) return kv.second;
        }
        return def ? std::string(def) : std::string();
    }

    bool HasAttr(std::string_view key) const noexcept {
        for (const auto& kv : attrs) {
            if (kv.first == key) return true;
        }
        return false;
    }

    const XmlNode* FirstChild(std::string_view name) const noexcept {
        for (const auto& c : children) {
            if (c.tag == name) return &c;
        }
        return nullptr;
    }

    std::string ChildText(std::string_view name) const {
        const XmlNode* c = FirstChild(name);
        return c ? Trim(c->text) : std::string();
    }

    bool ChildInt(std::string_view name, int& out) const noexcept {
        const XmlNode* c = FirstChild(name);
        return c ? TryParseInt(c->text, out) : false;
    }

    bool ChildDouble(std::string_view name, double& out) const noexcept {
        const XmlNode* c = FirstChild(name);
        return c ? TryParseDouble(c->text, out) : false;
    }

    const XmlNode* FindDescendant(std::string_view name) const noexcept {
        for (const auto& c : children) {
            if (c.tag == name) return &c;
            if (const XmlNode* d = c.FindDescendant(name)) return d;
        }
        return nullptr;
    }

    void CollectDescendants(std::string_view name, std::vector<const XmlNode*>& out) const {
        for (const auto& c : children) {
            if (c.tag == name) out.push_back(&c);
            c.CollectDescendants(name, out);
        }
    }
};

std::string StripNsPrefix(std::string_view raw) {
    const size_t colon = raw.rfind(':');
    return std::string(colon == std::string_view::npos ? raw : raw.substr(colon + 1));
}

// 内存安全的索引路径 XML DOM 解析器（零悬垂指针，支持任意深度大乐谱）
bool ParseXmlSafe(const std::string& xml, XmlNode& rootOut) {
    rootOut = {};
    const size_t n = xml.size();
    size_t i = 0;
    if (n >= 3 && static_cast<unsigned char>(xml[0]) == 0xEF &&
        static_cast<unsigned char>(xml[1]) == 0xBB &&
        static_cast<unsigned char>(xml[2]) == 0xBF) {
        i = 3;
    }

    XmlNode docRoot;
    docRoot.tag = "__doc__";
    std::vector<size_t> path; // 从 docRoot 到当前活动节点的 children 下标链路

    auto currentNode = [&]() -> XmlNode& {
        XmlNode* cur = &docRoot;
        for (size_t idx : path) cur = &cur->children[idx];
        return *cur;
    };

    auto skipWs = [&]() {
        while (i < n && std::isspace(static_cast<unsigned char>(xml[i]))) ++i;
    };

    auto appendTextToCurrent = [&](std::string_view rawSeg) {
        XmlNode& cur = currentNode();
        const std::string unesc = XmlUnescape(rawSeg);
        cur.text += unesc;
        if (cur.tag == "text" || cur.tag == "words" || cur.tag == "b" || cur.tag == "i" || cur.tag == "font") {
            cur.mixedText.emplace_back(cur.children.size(), unesc);
        }
    };

    while (i < n) {
        const size_t lt = xml.find('<', i);
        if (lt == std::string::npos) {
            if (i < n) {
                appendTextToCurrent(std::string_view(xml).substr(i));
            }
            break;
        }
        if (lt > i) {
            const std::string_view seg(xml.data() + i, lt - i);
            bool anyNonWs = false;
            for (char c : seg) {
                if (!std::isspace(static_cast<unsigned char>(c))) {
                    anyNonWs = true;
                    break;
                }
            }
            if (anyNonWs) {
                appendTextToCurrent(seg);
            }
        }
        i = lt + 1;
        if (i >= n) break;

        if (i + 2 < n && xml[i] == '!' && xml[i + 1] == '-' && xml[i + 2] == '-') {
            const size_t end = xml.find("-->", i + 3);
            i = (end == std::string::npos) ? n : (end + 3);
            continue;
        }
        if (i + 8 <= n && std::memcmp(xml.data() + i, "![CDATA[", 8) == 0) {
            const size_t end = xml.find("]]>", i + 8);
            const size_t stop = (end == std::string::npos) ? n : end;
            currentNode().text.append(xml.data() + i + 8, stop - (i + 8));
            i = (end == std::string::npos) ? n : (end + 3);
            continue;
        }
        if (xml[i] == '?') {
            const size_t end = xml.find("?>", i + 1);
            i = (end == std::string::npos) ? n : (end + 2);
            continue;
        }
        if (xml[i] == '!') {
            int depth = 1;
            bool inBracket = false;
            ++i;
            while (i < n && depth > 0) {
                const char c = xml[i++];
                if (c == '[') inBracket = true;
                else if (c == ']') inBracket = false;
                else if (!inBracket && c == '<') ++depth;
                else if (!inBracket && c == '>') --depth;
            }
            continue;
        }
        if (xml[i] == '/') {
            ++i;
            const size_t gt = xml.find('>', i);
            const size_t endName = (gt == std::string::npos) ? n : gt;
            const std::string closeTag = StripNsPrefix(Trim(xml.substr(i, endName - i)));
            i = (gt == std::string::npos) ? n : (gt + 1);

            for (size_t depth = path.size(); depth > 0; --depth) {
                XmlNode* cur = &docRoot;
                for (size_t k = 0; k < depth; ++k) cur = &cur->children[path[k]];
                if (cur->tag == closeTag) {
                    path.resize(depth - 1);
                    break;
                }
            }
            continue;
        }

        const size_t nameStart = i;
        while (i < n && !std::isspace(static_cast<unsigned char>(xml[i])) && xml[i] != '/' && xml[i] != '>') {
            ++i;
        }
        XmlNode node;
        node.tag = StripNsPrefix(std::string_view(xml.data() + nameStart, i - nameStart));

        bool selfClosing = false;
        while (i < n) {
            skipWs();
            if (i >= n) break;
            if (xml[i] == '>') {
                ++i;
                break;
            }
            if (xml[i] == '/') {
                selfClosing = true;
                ++i;
                if (i < n && xml[i] == '>') ++i;
                break;
            }
            const size_t akStart = i;
            while (i < n && xml[i] != '=' && !std::isspace(static_cast<unsigned char>(xml[i])) && xml[i] != '>' && xml[i] != '/') {
                ++i;
            }
            std::string attrKey = StripNsPrefix(std::string_view(xml.data() + akStart, i - akStart));
            skipWs();
            std::string attrVal;
            if (i < n && xml[i] == '=') {
                ++i;
                skipWs();
                if (i < n && (xml[i] == '"' || xml[i] == '\'')) {
                    const char q = xml[i++];
                    const size_t vStart = i;
                    const size_t vEnd = xml.find(q, i);
                    if (vEnd == std::string::npos) {
                        attrVal = XmlUnescape(std::string_view(xml).substr(vStart));
                        i = n;
                    } else {
                        attrVal = XmlUnescape(std::string_view(xml.data() + vStart, vEnd - vStart));
                        i = vEnd + 1;
                    }
                } else {
                    const size_t vStart = i;
                    while (i < n && !std::isspace(static_cast<unsigned char>(xml[i])) && xml[i] != '>' && xml[i] != '/') ++i;
                    attrVal = XmlUnescape(std::string_view(xml.data() + vStart, i - vStart));
                }
            }
            if (!attrKey.empty()) {
                node.attrs.emplace_back(std::move(attrKey), std::move(attrVal));
            }
        }

        XmlNode& parent = currentNode();
        const size_t childIdx = parent.children.size();
        parent.children.push_back(std::move(node));
        if (!selfClosing && path.size() < 128) {
            path.push_back(childIdx);
        }
    }

    if (docRoot.children.empty()) return false;
    rootOut = std::move(docRoot.children.front());
    return true;
}

// ============================================================================
// 和弦符号格式化与 MuseScore 富文本清洗（完整移植自 tactum/ChordSymbolAnalyzer.cs）
// ============================================================================
std::string FormatMuseScoreTpc(int tpc) {
    if (tpc < -1 || tpc > 33) return {};
    static constexpr const char* kTpcSteps[7] = {"F", "C", "G", "D", "A", "E", "B"};
    const int rel = tpc - 13;
    const int alter = static_cast<int>(std::floor(static_cast<double>(rel) / 7.0));
    const int stepIdx = ((rel % 7) + 7) % 7;
    std::string acc;
    if (alter == -2) acc = "♭♭";
    else if (alter == -1) acc = "♭";
    else if (alter == 1) acc = "♯";
    else if (alter == 2) acc = "♯♯";
    return std::string(kTpcSteps[stepIdx]) + acc;
}

std::string FormatMusicXmlPitch(const std::string& step, int alter) {
    const std::string st = Trim(step);
    if (st.empty()) return {};
    std::string upper = st;
    for (char& c : upper) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    std::string acc;
    if (alter == -2) acc = "♭♭";
    else if (alter == -1) acc = "♭";
    else if (alter == 1) acc = "♯";
    else if (alter == 2) acc = "♯♯";
    return upper + acc;
}

std::string NormalizeChordQuality(const std::string& rawName) {
    std::string s = Trim(rawName);
    if (s.empty()) return {};
    s = ReplaceAll(s, "b5", "♭5");
    s = ReplaceAll(s, "b9", "♭9");
    s = ReplaceAll(s, "b13", "♭13");
    s = ReplaceAll(s, "#5", "♯5");
    s = ReplaceAll(s, "#9", "♯9");
    s = ReplaceAll(s, "#11", "♯11");
    return s;
}

std::string FormatMusicXmlKind(const std::string& kindValue, const std::string& kindTextAttr) {
    const std::string txt = Trim(kindTextAttr);
    if (!txt.empty()) return NormalizeChordQuality(txt);
    const std::string k = ToLowerAscii(Trim(kindValue));
    if (k.empty() || k == "major" || k == "none") return "";
    if (k == "minor") return "m";
    if (k == "augmented") return "aug";
    if (k == "diminished") return "dim";
    if (k == "dominant") return "7";
    if (k == "major-seventh") return "maj7";
    if (k == "minor-seventh") return "m7";
    if (k == "diminished-seventh") return "dim7";
    if (k == "augmented-seventh") return "aug7";
    if (k == "half-diminished") return "m7♭5";
    if (k == "major-minor") return "mM7";
    if (k == "major-sixth") return "6";
    if (k == "minor-sixth") return "m6";
    if (k == "dominant-ninth") return "9";
    if (k == "major-ninth") return "maj9";
    if (k == "minor-ninth") return "m9";
    if (k == "suspended-second") return "sus2";
    if (k == "suspended-fourth") return "sus4";
    if (k == "power") return "5";
    return NormalizeChordQuality(kindValue);
}

void CollectCleanMuseScoreRichText(const XmlNode& node, std::string& out) {
    if (node.tag == "sym") {
        const std::string sym = Trim(node.text);
        if (sym == "metNoteQuarterUp" || sym == "noteQuarterUp") out += "♩";
        else if (sym == "metNoteHalfUp") out += "𝅗𝅥";
        else if (sym == "metNote8thUp") out += "♪";
        else if (sym == "metAugmentationDot") out += ".";
        return;
    }
    if (!node.mixedText.empty()) {
        size_t mtIdx = 0;
        for (size_t ci = 0; ci < node.children.size(); ++ci) {
            while (mtIdx < node.mixedText.size() && node.mixedText[mtIdx].first <= ci) {
                out += node.mixedText[mtIdx++].second;
            }
            CollectCleanMuseScoreRichText(node.children[ci], out);
        }
        while (mtIdx < node.mixedText.size()) {
            out += node.mixedText[mtIdx++].second;
        }
        return;
    }
    if (!node.text.empty()) {
        out += node.text;
    }
    for (const auto& ch : node.children) {
        CollectCleanMuseScoreRichText(ch, out);
    }
}

std::string CleanMuseScoreRichText(const XmlNode* textEl) {
    if (!textEl) return {};
    std::string out;
    CollectCleanMuseScoreRichText(*textEl, out);
    for (char& c : out) {
        if (c == '\r' || c == '\n') c = ' ';
    }
    return Trim(out);
}

std::string PitchClassNameForChords(int pc, bool preferFlats) {
    static constexpr const char* kSharp[12] = {"C", "C♯", "D", "D♯", "E", "F", "F♯", "G", "G♯", "A", "A♯", "B"};
    static constexpr const char* kFlat[12] = {"C", "D♭", "D", "E♭", "E", "F", "G♭", "G", "A♭", "A", "B♭", "B"};
    const int n = ((pc % 12) + 12) % 12;
    if (preferFlats) return kFlat[n];
    return (n == 10) ? std::string("B♭") : std::string(kSharp[n]);
}

// ============================================================================
// MuseScore 3/4 (.mscz / .mscx) 辅助
// ============================================================================
int ParseFractionToTicks(const std::string& fraction, int tpq) noexcept {
    const std::string t = Trim(fraction);
    const size_t sl = t.find('/');
    if (sl == std::string::npos) return 0;
    double num = 0.0, den = 0.0;
    if (!TryParseDouble(t.substr(0, sl), num) || !TryParseDouble(t.substr(sl + 1), den) || std::abs(den) < 1e-9) {
        return 0;
    }
    return static_cast<int>(std::llround((num / den) * 4.0 * static_cast<double>(tpq)));
}

bool IsMuseScoreGraceChord(const XmlNode& chordEl) noexcept {
    for (const auto& c : chordEl.children) {
        const std::string& t = c.tag;
        if (t == "appoggiatura" || t == "acciaccatura" || t == "grace4" || t == "grace8" ||
            t == "grace16" || t == "grace32" || t == "grace8after" || t == "grace16after" || t == "grace32after") {
            return true;
        }
    }
    return false;
}

int ComputeMuseScoreDurationTicks(const XmlNode& el, int tpq, int beats, int beatType, double tupletScale) noexcept {
    const std::string durType = el.ChildText("durationType");
    if (durType == "measure") {
        const int explicitTicks = ParseFractionToTicks(el.ChildText("duration"), tpq);
        if (explicitTicks > 0) return explicitTicks;
        return (std::max)(1, static_cast<int>(std::llround(static_cast<double>(tpq) * (4.0 / (std::max)(1, beatType)) * beats)));
    }
    double baseQ = 1.0;
    if (durType == "long") baseQ = 16.0;
    else if (durType == "breve") baseQ = 8.0;
    else if (durType == "whole") baseQ = 4.0;
    else if (durType == "half") baseQ = 2.0;
    else if (durType == "quarter") baseQ = 1.0;
    else if (durType == "eighth") baseQ = 0.5;
    else if (durType == "16th") baseQ = 0.25;
    else if (durType == "32nd") baseQ = 0.125;
    else if (durType == "64th") baseQ = 0.0625;
    else if (durType == "128th") baseQ = 0.03125;

    int dots = 0;
    el.ChildInt("dots", dots);
    double dotMult = 1.0;
    if (dots == 1) dotMult = 1.5;
    else if (dots == 2) dotMult = 1.75;
    else if (dots >= 3) dotMult = 1.875;

    return (std::max)(1, static_cast<int>(std::llround(baseQ * dotMult * tupletScale * static_cast<double>(tpq))));
}

std::string ParseMuseScoreHarmony(const XmlNode& harmonyEl) {
    const XmlNode* info = harmonyEl.FirstChild("harmonyInfo");
    const XmlNode& src = info ? *info : harmonyEl;
    const std::string name = NormalizeChordQuality(src.ChildText("name"));
    int rootTpc = 0, baseTpc = 0;
    const bool hasRoot = src.ChildInt("root", rootTpc);
    const bool hasBase = src.ChildInt("base", baseTpc);
    if (!hasRoot) return name;

    const std::string rootStr = FormatMuseScoreTpc(rootTpc);
    if (rootStr.empty()) return name;
    std::string baseSuffix;
    if (hasBase && baseTpc != rootTpc) {
        const std::string baseStr = FormatMuseScoreTpc(baseTpc);
        if (!baseStr.empty()) baseSuffix = "/" + baseStr;
    }
    return rootStr + name + baseSuffix;
}

struct RawMeasureSpan {
    int startTick = 0;
    int endTick = 0;
    int beats = 4;
    int beatType = 4;
    bool startRepeat = false;
    bool endRepeat = false;
    bool endDoubleBar = false;
};

void HarvestMuseScoreAnnotations(
    const XmlNode& measureEl,
    int measureIndex,
    int measureStartTick,
    int beats,
    int beatType,
    int tpq,
    bool isPrimaryStaff,
    std::vector<TempoPoint>& tempos,
    std::vector<ScoreChordSymbol>& chords,
    std::vector<ScoreMarker>& markers,
    std::vector<ScoreDynamicMark>& dynamics,
    std::string& firstTempoExpr) {
    const XmlNode* voiceEl = measureEl.FirstChild("voice");
    if (!voiceEl) return;
    int offset = 0;
    double tupletScale = 1.0;

    for (const auto& child : voiceEl->children) {
        const std::string& tag = child.tag;
        if (tag == "Tempo") {
            double qps = 0.0;
            if (child.ChildDouble("tempo", qps) && qps > 0.0) {
                tempos.push_back(TempoPoint{measureStartTick + offset, qps * 60.0});
            }
            const std::string expr = CleanMuseScoreRichText(child.FirstChild("text"));
            if (!expr.empty() && firstTempoExpr.empty()) firstTempoExpr = expr;
        } else if (tag == "Harmony") {
            const std::string sym = ParseMuseScoreHarmony(child);
            if (!sym.empty()) {
                chords.push_back(ScoreChordSymbol{measureIndex, measureStartTick + offset, 0.0, sym});
            }
        } else if (tag == "RehearsalMark" || tag == "SystemText" || tag == "StaffText") {
            const std::string txt = CleanMuseScoreRichText(child.FirstChild("text"));
            if (!txt.empty() && txt.size() <= 36) {
                if (tag != "StaffText" || offset == 0) {
                    markers.push_back(ScoreMarker{measureIndex, measureStartTick + offset, 0.0, txt});
                }
            }
        } else if (tag == "Dynamic" && isPrimaryStaff) {
            const std::string dyn = child.ChildText("subtype");
            if (!dyn.empty()) {
                dynamics.push_back(ScoreDynamicMark{measureIndex, measureStartTick + offset, 0.0, dyn});
            }
        } else if (tag == "Tuplet") {
            int nn = 2, an = 3;
            child.ChildInt("normalNotes", nn);
            child.ChildInt("actualNotes", an);
            if (nn > 0 && an > 0) tupletScale = static_cast<double>(nn) / static_cast<double>(an);
        } else if (tag == "endTuplet") {
            tupletScale = 1.0;
        } else if (tag == "location") {
            offset = (std::max)(0, offset + ParseFractionToTicks(child.ChildText("fractions"), tpq));
        } else if (tag == "Chord" || tag == "Rest") {
            if (tag == "Chord" && IsMuseScoreGraceChord(child)) continue;
            offset += ComputeMuseScoreDurationTicks(child, tpq, beats, beatType, tupletScale);
        }
    }
}

void ExtractMuseScoreStaffNotes(
    const XmlNode& staffEl,
    Hand hand,
    int staffNum,
    const std::vector<RawMeasureSpan>& measureTicks,
    int tpq,
    std::vector<NoteEvent>& outNotes,
    std::vector<PedalInterval>& pedalIntervals,
    int& uidCounter) {
    std::vector<const XmlNode*> measures;
    for (const auto& c : staffEl.children) {
        if (c.tag == "Measure") measures.push_back(&c);
    }

    int activePedalStartTick = -1;
    int currentVelocity = 84;
    const size_t mCount = (std::min)(measures.size(), measureTicks.size());

    for (size_t mIdx = 0; mIdx < mCount; ++mIdx) {
        const XmlNode& mEl = *measures[mIdx];
        const RawMeasureSpan& mt = measureTicks[mIdx];

        std::vector<const XmlNode*> voices;
        for (const auto& c : mEl.children) {
            if (c.tag == "voice") voices.push_back(&c);
        }

        for (size_t vIdx = 0; vIdx < voices.size(); ++vIdx) {
            const int voiceId = (staffNum - 1) * 4 + static_cast<int>(vIdx) + 1;
            int offset = 0;
            int graceCounter = 0;
            double tupletScale = 1.0;

            for (const auto& child : voices[vIdx]->children) {
                const std::string& tag = child.tag;
                if (tag == "Dynamic") {
                    const std::string dyn = child.ChildText("subtype");
                    if (!dyn.empty()) currentVelocity = DynamicTextToVelocity(dyn);
                } else if (tag == "Tuplet") {
                    int nn = 2, an = 3;
                    child.ChildInt("normalNotes", nn);
                    child.ChildInt("actualNotes", an);
                    if (nn > 0 && an > 0) tupletScale = static_cast<double>(nn) / static_cast<double>(an);
                } else if (tag == "endTuplet") {
                    tupletScale = 1.0;
                } else if (tag == "location") {
                    offset = (std::max)(0, offset + ParseFractionToTicks(child.ChildText("fractions"), tpq));
                } else if (tag == "Spanner" && child.Attr("type") == "Pedal") {
                    const int tick = mt.startTick + offset;
                    const bool isStart = child.FirstChild("Pedal") != nullptr;
                    const bool isStop = child.FirstChild("prev") != nullptr;
                    if (isStop && activePedalStartTick >= 0 && tick > activePedalStartTick) {
                        pedalIntervals.push_back(PedalInterval{activePedalStartTick, tick, true});
                        activePedalStartTick = -1;
                    }
                    if (isStart) {
                        if (activePedalStartTick >= 0 && tick > activePedalStartTick) {
                            pedalIntervals.push_back(PedalInterval{activePedalStartTick, tick, true});
                        }
                        activePedalStartTick = tick;
                    }
                } else if (tag == "Rest") {
                    offset += ComputeMuseScoreDurationTicks(child, tpq, mt.beats, mt.beatType, tupletScale);
                    graceCounter = 0;
                } else if (tag == "Chord") {
                    const bool isGrace = IsMuseScoreGraceChord(child);
                    const int durTicks = isGrace ? 0 : ComputeMuseScoreDurationTicks(child, tpq, mt.beats, mt.beatType, tupletScale);
                    const bool isArp = child.FirstChild("Arpeggio") != nullptr;
                    const int graceOrd = isGrace ? (graceCounter++) : -1;
                    if (!isGrace) graceCounter = 0;

                    std::string chordLyric;
                    for (const auto& lc : child.children) {
                        if (lc.tag == "Lyrics") {
                            const std::string t = CleanMuseScoreRichText(lc.FirstChild("text"));
                            if (!t.empty()) {
                                chordLyric = t;
                                break;
                            }
                        }
                    }

                    bool assignedLyric = false;
                    for (const auto& noteEl : child.children) {
                        if (noteEl.tag != "Note") continue;
                        int midi = 60;
                        if (!noteEl.ChildInt("pitch", midi)) continue;
                        midi = std::clamp(midi, 0, 127);

                        int8_t spelledStep = -1;
                        int8_t spelledAlter = 0;
                        int tpc = 0;
                        if (noteEl.ChildInt("tpc", tpc) && tpc >= -1 && tpc <= 33) {
                            static constexpr int8_t kTpcToStep[7] = {3, 0, 4, 1, 5, 2, 6}; // F C G D A E B
                            const int rel = tpc - 13;
                            spelledAlter = static_cast<int8_t>(std::clamp(static_cast<int>(std::floor(static_cast<double>(rel) / 7.0)), -2, 2));
                            spelledStep = kTpcToStep[((rel % 7) + 7) % 7];
                        }

                        bool isTieStart = false;
                        bool isTieStop = false;
                        int anchorFinger = 0;

                        for (const auto& nc : noteEl.children) {
                            if (nc.tag == "Spanner" && nc.Attr("type") == "Tie") {
                                if (nc.FirstChild("Tie") || nc.FirstChild("next")) isTieStart = true;
                                if (nc.FirstChild("prev")) isTieStop = true;
                            } else if (nc.tag == "Fingering") {
                                const std::string ft = nc.ChildText("text");
                                if (!ft.empty() && ft[0] >= '1' && ft[0] <= '5') {
                                    anchorFinger = ft[0] - '0';
                                }
                            }
                        }

                        NoteEvent ev;
                        ev.uid = uidCounter++;
                        ev.measureIndex = static_cast<int>(mIdx);
                        ev.onsetTick = mt.startTick + offset;
                        ev.offsetTicks = offset;
                        ev.durationTick = durTicks;
                        ev.midi = midi;
                        ev.spelledStep = spelledStep;
                        ev.spelledAlter = spelledAlter;
                        ev.hand = hand;
                        ev.staffNumber = staffNum;
                        ev.voiceIndex = voiceId;
                        ev.isGrace = isGrace;
                        ev.graceOrder = graceOrd;
                        ev.isTieStart = isTieStart;
                        ev.isTieStop = isTieStop;
                        ev.isArpeggiated = isArp;
                        ev.anchorFinger = anchorFinger;
                        ev.velocity = currentVelocity;
                        if (!assignedLyric && !chordLyric.empty()) {
                            ev.lyric = chordLyric;
                            assignedLyric = true;
                        }
                        outNotes.push_back(std::move(ev));
                    }
                    if (!isGrace) offset += durTicks;
                }
            }
        }
    }
}

void FinalizeNoteEventsAndTimings(ScoreDocument& doc, std::vector<NoteEvent>& notes) {
    std::sort(notes.begin(), notes.end(), [](const NoteEvent& a, const NoteEvent& b) {
        if (a.onsetTick != b.onsetTick) return a.onsetTick < b.onsetTick;
        if (a.isGrace != b.isGrace) return a.isGrace;
        if (a.graceOrder != b.graceOrder) return a.graceOrder < b.graceOrder;
        return a.midi < b.midi;
    });

    std::map<std::pair<int, int>, int> openTieRoot;
    for (auto& n : notes) {
        const auto key = std::make_pair(static_cast<int>(n.hand), n.midi);
        if (n.isTieStop) {
            auto it = openTieRoot.find(key);
            if (it != openTieRoot.end()) {
                n.tieChainRootUid = it->second;
                if (!n.isTieStart) openTieRoot.erase(it);
            }
        } else if (n.isTieStart) {
            openTieRoot[key] = n.uid;
        }
        n.onsetSec = doc.TickToSec(n.onsetTick);
        const double endSec = doc.TickToSec(n.onsetTick + n.durationTick);
        n.durationSec = (std::max)(0.0, endSec - n.onsetSec);
    }
}

void FinalizeDocumentMetadata(ScoreDocument& doc) {
    // 归一化速度点
    std::map<int, double> tempoByTick;
    for (const auto& t : doc.tempoPoints) {
        if (t.bpm > 1.0) tempoByTick[(std::max)(0, t.tick)] = t.bpm;
    }
    doc.tempoPoints.clear();
    for (const auto& kv : tempoByTick) {
        doc.tempoPoints.push_back(TempoPoint{kv.first, kv.second});
    }
    if (doc.tempoPoints.empty() || doc.tempoPoints.front().tick > 0) {
        doc.tempoPoints.insert(doc.tempoPoints.begin(), TempoPoint{0, kDefaultBpm});
    }
    if (doc.timeSigPoints.empty()) {
        doc.timeSigPoints.push_back(TimeSignaturePoint{0, 0, 4, 4});
    }

    for (auto& m : doc.measureTimelines) {
        m.startSec = doc.TickToSec(m.startTick);
        m.endSec = doc.TickToSec(m.endTick);
    }

    if (!doc.measureTimelines.empty()) {
        doc.totalTicks = doc.measureTimelines.back().endTick;
        doc.totalDurationSec = doc.measureTimelines.back().endSec;
    }

    FinalizeNoteEventsAndTimings(doc, doc.noteEvents);
    for (auto& part : doc.parts) {
        FinalizeNoteEventsAndTimings(doc, part.notes);
    }
    if (doc.hasGuideMelody) {
        for (auto& gn : doc.guideMelody.notes) {
            gn.onsetSec = doc.TickToSec(gn.onsetTick);
            gn.durationSec = (std::max)(0.0, doc.TickToSec(gn.onsetTick + gn.durationTick) - gn.onsetSec);
        }
    }

    // 去重并排序和弦 / 标记 / 力度
    {
        std::sort(doc.chordSymbols.begin(), doc.chordSymbols.end(),
                  [](const ScoreChordSymbol& a, const ScoreChordSymbol& b) { return a.tick < b.tick; });
        std::vector<ScoreChordSymbol> dedup;
        for (auto& c : doc.chordSymbols) {
            if (!dedup.empty() && dedup.back().measureIndex == c.measureIndex && dedup.back().tick == c.tick) continue;
            c.sec = doc.TickToSec(c.tick);
            dedup.push_back(std::move(c));
        }
        doc.chordSymbols = std::move(dedup);
        if (doc.chordSymbols.empty() && !doc.noteEvents.empty()) {
            doc.chordSymbols = InferChordSymbols(doc);
        }
    }
    {
        std::sort(doc.markers.begin(), doc.markers.end(),
                  [](const ScoreMarker& a, const ScoreMarker& b) { return a.tick < b.tick; });
        std::vector<ScoreMarker> dedup;
        for (auto& mk : doc.markers) {
            bool dup = false;
            for (const auto& ex : dedup) {
                if (ex.measureIndex == mk.measureIndex && ex.name == mk.name) {
                    dup = true;
                    break;
                }
            }
            if (dup) continue;
            mk.sec = doc.TickToSec(mk.tick);
            dedup.push_back(std::move(mk));
        }
        doc.markers = std::move(dedup);
    }
    {
        std::sort(doc.dynamics.begin(), doc.dynamics.end(),
                  [](const ScoreDynamicMark& a, const ScoreDynamicMark& b) { return a.tick < b.tick; });
        std::vector<ScoreDynamicMark> dedup;
        for (auto& dy : doc.dynamics) {
            if (!dedup.empty() && dedup.back().measureIndex == dy.measureIndex && dedup.back().tick == dy.tick) continue;
            dy.sec = doc.TickToSec(dy.tick);
            dedup.push_back(std::move(dy));
        }
        doc.dynamics = std::move(dedup);
    }
}

// ============================================================================
// MusicXML 辅助
// ============================================================================
int64_t Gcd64(int64_t a, int64_t b) noexcept {
    while (b != 0) {
        const int64_t t = a % b;
        a = b;
        b = t;
    }
    return a < 0 ? -a : a;
}

int64_t Lcm64(int64_t a, int64_t b) noexcept {
    if (a == 0 || b == 0) return 1;
    return (a / Gcd64(a, b)) * b;
}

int ScaleMusicXmlDuration(int rawDur, int curDiv, int globalTpq) noexcept {
    return static_cast<int>(std::llround(static_cast<double>(rawDur) * static_cast<double>(globalTpq) / static_cast<double>((std::max)(1, curDiv))));
}

int ParseMusicXmlPitchToMidi(const XmlNode& pitchEl) noexcept {
    const std::string step = pitchEl.ChildText("step");
    int oct = 4, alt = 0;
    pitchEl.ChildInt("octave", oct);
    pitchEl.ChildInt("alter", alt);
    int semi = 0;
    if (!step.empty()) {
        switch (std::toupper(static_cast<unsigned char>(step[0]))) {
            case 'C': semi = 0; break;
            case 'D': semi = 2; break;
            case 'E': semi = 4; break;
            case 'F': semi = 5; break;
            case 'G': semi = 7; break;
            case 'A': semi = 9; break;
            case 'B': semi = 11; break;
            default: semi = 0; break;
        }
    }
    return std::clamp((oct + 1) * 12 + semi + alt, 0, 127);
}

bool MusicXmlPartHasMultipleStaves(const XmlNode& partEl) noexcept {
    std::vector<const XmlNode*> stavesEls, staffEls;
    partEl.CollectDescendants("staves", stavesEls);
    for (const XmlNode* e : stavesEls) {
        int s = 0;
        if (TryParseInt(e->text, s) && s >= 2) return true;
    }
    partEl.CollectDescendants("staff", staffEls);
    for (const XmlNode* e : staffEls) {
        int s = 0;
        if (TryParseInt(e->text, s) && s >= 2) return true;
    }
    return false;
}

} // namespace

// ============================================================================
// 自动和声推断（当乐谱未内嵌和弦记号时，按半小节/整小节自动分析）
// ============================================================================
std::vector<ScoreChordSymbol> InferChordSymbols(const ScoreDocument& doc) {
    struct ChordTmpl {
        const char* suffix;
        int len;
        int iv[4];
        double bias;
    };
    static constexpr ChordTmpl kTmpls[] = {
        {"",     3, {0, 4, 7, 0},   0.18},
        {"m",    3, {0, 3, 7, 0},   0.18},
        {"maj7", 4, {0, 4, 7, 11},  0.14},
        {"m7",   4, {0, 3, 7, 10},  0.15},
        {"7",    4, {0, 4, 7, 10},  0.13},
        {"m6",   4, {0, 3, 7, 9},   0.10},
        {"6",    4, {0, 4, 7, 9},   0.09},
        {"mM7",  4, {0, 3, 7, 11},  0.08},
        {"sus4", 3, {0, 5, 7, 0},   0.06},
        {"sus2", 3, {0, 2, 7, 0},   0.05},
        {"add9", 4, {0, 2, 4, 7},   0.08},
        {"dim",  3, {0, 3, 6, 0},   0.04},
        {"dim7", 4, {0, 3, 6, 9},   0.05},
        {"m7♭5", 4, {0, 3, 6, 10},  0.06},
        {"aug",  3, {0, 4, 8, 0},   0.02},
    };

    std::vector<ScoreChordSymbol> result;
    if (doc.noteEvents.empty() || doc.measureTimelines.empty()) return result;

    const bool preferFlats = doc.keyFifths < 0;
    const int tpq = (std::max)(1, doc.ticksPerQuarter);
    std::unordered_map<int, std::vector<const NoteEvent*>> notesByMeasure;
    for (const auto& n : doc.noteEvents) {
        if (!n.isGrace) notesByMeasure[n.measureIndex].push_back(&n);
    }

    std::string lastSym;
    int lastMeasure = -1;
    for (const auto& tl : doc.measureTimelines) {
        auto it = notesByMeasure.find(tl.measureIndex);
        if (it == notesByMeasure.end() || it->second.empty()) continue;
        const auto& mNotes = it->second;

        const int barSpan = (std::max)(1, tl.endTick - tl.startTick);
        const int slotCount = (tl.timeBeats >= 4) ? 2 : 1;
        const int slotLen = barSpan / slotCount;

        for (int slot = 0; slot < slotCount; ++slot) {
            const int slotStart = tl.startTick + slot * slotLen;
            const int slotEnd = (slot == slotCount - 1) ? tl.endTick : (slotStart + slotLen);

            std::vector<const NoteEvent*> active;
            for (const NoteEvent* n : mNotes) {
                const int endT = n->onsetTick + (std::max)(tpq / 4, n->durationTick);
                if (n->onsetTick < slotEnd && endT > slotStart) active.push_back(n);
            }
            if (active.size() < 2) continue;

            std::array<double, 12> pcWeights{};
            int lowestMidi = 999;
            for (const NoteEvent* n : active) {
                const int pc = ((n->midi % 12) + 12) % 12;
                const int ovStart = (std::max)(slotStart, n->onsetTick);
                const int ovEnd = (std::min)(slotEnd, n->onsetTick + (std::max)(tpq / 4, n->durationTick));
                double durW = (std::max)(0.25, static_cast<double>(ovEnd - ovStart) / static_cast<double>(tpq));
                if (n->hand == Hand::LH) durW *= 1.35;
                pcWeights[static_cast<size_t>(pc)] += durW;
                if (n->midi < lowestMidi) lowestMidi = n->midi;
            }

            int distinctPcs = 0;
            double totalWeight = 0.0;
            for (double w : pcWeights) {
                if (w > 0.05) ++distinctPcs;
                totalWeight += w;
            }
            if (distinctPcs < 2 || totalWeight <= 0.01) continue;

            const int bassPc = ((lowestMidi % 12) + 12) % 12;
            std::string bestChord;
            double bestScore = -1e9;

            for (int root = 0; root < 12; ++root) {
                if (pcWeights[static_cast<size_t>(root)] <= 0.05) continue;
                for (const auto& tmpl : kTmpls) {
                    double matchedW = 0.0;
                    int matchedTones = 0;
                    bool bassInChord = false;
                    for (int k = 0; k < tmpl.len; ++k) {
                        const int tonePc = (root + tmpl.iv[k]) % 12;
                        if (tonePc == bassPc) bassInChord = true;
                        const double w = pcWeights[static_cast<size_t>(tonePc)];
                        if (w > 0.05) {
                            matchedW += w;
                            ++matchedTones;
                        }
                    }
                    if (matchedTones < (std::min)(3, tmpl.len)) continue;

                    const double coverage = matchedW / totalWeight;
                    const double completeness = static_cast<double>(matchedTones) / static_cast<double>(tmpl.len);
                    const double bassBonus = (root == bassPc) ? 0.34 : (bassInChord ? 0.08 : -0.25);
                    const double nonChordPen = (1.0 - coverage) * 0.85;
                    const double score = coverage * 1.1 + completeness * 0.55 + bassBonus + tmpl.bias - nonChordPen;
                    if (score > bestScore) {
                        bestScore = score;
                        const std::string rootName = PitchClassNameForChords(root, preferFlats);
                        std::string slash;
                        if (bassPc != root && bassInChord) {
                            slash = "/" + PitchClassNameForChords(bassPc, preferFlats);
                        }
                        bestChord = rootName + tmpl.suffix + slash;
                    }
                }
            }

            if (bestChord.empty() || bestScore < 1.05) continue;
            if (bestChord == lastSym && tl.measureIndex == lastMeasure) continue;

            int anchorTick = slotStart;
            bool foundOnset = false;
            for (const NoteEvent* n : active) {
                if (n->onsetTick >= slotStart) {
                    if (!foundOnset || n->onsetTick < anchorTick) {
                        anchorTick = n->onsetTick;
                        foundOnset = true;
                    }
                }
            }
            result.push_back(ScoreChordSymbol{tl.measureIndex, anchorTick, doc.TickToSec(anchorTick), bestChord});
            lastSym = bestChord;
            lastMeasure = tl.measureIndex;
        }
    }
    return result;
}

// ============================================================================
// MuseScore 3/4 (.mscz / .mscx) 解析主入口
// ============================================================================
bool ParseMuseScoreXml(const std::string& xmlText,
                       const std::string& fallbackTitle,
                       const std::string& sourceFormat,
                       ScoreDocument& outDoc,
                       std::string& outError) {
    outDoc = {};
    outDoc.sourceFormat = sourceFormat;
    outDoc.ticksPerQuarter = kStandardPpq;

    XmlNode root;
    if (!ParseXmlSafe(xmlText, root)) {
        outError = "MuseScore XML 格式无效或为空。";
        return false;
    }

    const XmlNode* scoreEl = (root.tag == "Score") ? &root : root.FirstChild("Score");
    if (!scoreEl) {
        outError = "无效的 .mscx 文件：缺少 <Score> 节点。";
        return false;
    }

    // 1. 提取标题 / 副标题 / 作曲 / 作词
    std::string vboxTitle, vboxSub, vboxComposer, vboxLyricist;
    if (const XmlNode* vbox = scoreEl->FindDescendant("VBox")) {
        for (const auto& c : vbox->children) {
            if (c.tag != "Text") continue;
            const std::string style = ToLowerAscii(c.ChildText("style"));
            const std::string txt = CleanMuseScoreRichText(c.FirstChild("text"));
            if (txt.empty()) continue;
            if (style == "title" && vboxTitle.empty()) vboxTitle = txt;
            else if (style == "subtitle" && vboxSub.empty()) vboxSub = txt;
            else if (style == "composer" && vboxComposer.empty()) vboxComposer = txt;
            else if ((style == "poet" || style == "lyricist") && vboxLyricist.empty()) vboxLyricist = txt;
        }
    }

    auto readMetaTag = [&](const char* name) -> std::string {
        for (const auto& c : scoreEl->children) {
            if (c.tag == "metaTag" && c.Attr("name") == name) {
                const std::string v = Trim(c.text);
                if (!v.empty()) return v;
            }
        }
        return {};
    };

    outDoc.title = !vboxTitle.empty() ? vboxTitle : readMetaTag("workTitle");
    if (outDoc.title.empty()) outDoc.title = fallbackTitle.empty() ? "未命名乐谱" : fallbackTitle;
    outDoc.subtitle = !vboxSub.empty() ? vboxSub : readMetaTag("subtitle");

    if (!vboxComposer.empty()) {
        outDoc.credits = vboxComposer;
        if (!vboxLyricist.empty() && outDoc.credits.find(vboxLyricist) == std::string::npos) {
            outDoc.credits = vboxLyricist + "  " + outDoc.credits;
        }
    } else {
        std::vector<std::string> cr;
        const std::string comp = readMetaTag("composer");
        const std::string lyr = !vboxLyricist.empty() ? vboxLyricist : readMetaTag("lyricist");
        const std::string arr = readMetaTag("arranger");
        if (!comp.empty()) cr.push_back(comp);
        if (!lyr.empty() && lyr != comp) cr.push_back(lyr);
        if (!arr.empty() && arr != comp) cr.push_back(arr);
        for (size_t i = 0; i < cr.size(); ++i) {
            if (i > 0) outDoc.credits += "  ";
            outDoc.credits += cr[i];
        }
    }

    // 2. 扫描所有 Part 与 Staff 映射
    struct MscPartMeta {
        std::string name;
        std::string clef = "G";
        int firstStaffId = 1;
        int staffCount = 1;
        bool isPiano = false;
    };
    std::vector<MscPartMeta> partMetas;
    int runningStaffId = 1;
    int rhStaffId = 1, lhStaffId = 0;
    int pianoPartIdx = -1;
    int fallbackTwoStaffPartIdx = -1;

    for (const auto& c : scoreEl->children) {
        if (c.tag != "Part") continue;
        int sc = 0;
        std::string firstClef = "G";
        for (const auto& pc : c.children) {
            if (pc.tag == "Staff") {
                if (sc == 0) {
                    const std::string dc = pc.ChildText("defaultClef");
                    if (!dc.empty()) firstClef = dc;
                }
                ++sc;
            }
        }
        if (sc == 0) sc = 1;

        std::string trackName = c.ChildText("trackName");
        if (trackName.empty()) {
            if (const XmlNode* inst = c.FirstChild("Instrument")) {
                trackName = inst->ChildText("trackName");
                if (trackName.empty()) trackName = inst->ChildText("longName");
            }
        }
        if (trackName.empty()) trackName = "声部 " + std::to_string(partMetas.size() + 1);

        std::string instId;
        if (const XmlNode* instNode = c.FindDescendant("instrumentId")) instId = instNode->text;
        const bool isPiano = ContainsInsensitive(instId, "piano") ||
                             ContainsInsensitive(trackName, "piano") ||
                             trackName.find("钢琴") != std::string::npos;

        const int pIdx = static_cast<int>(partMetas.size());
        partMetas.push_back(MscPartMeta{trackName, firstClef, runningStaffId, sc, isPiano});
        if (isPiano && sc >= 2 && pianoPartIdx < 0) {
            pianoPartIdx = pIdx;
        } else if (sc >= 2 && fallbackTwoStaffPartIdx < 0) {
            fallbackTwoStaffPartIdx = pIdx;
        }
        runningStaffId += sc;
    }

    if (pianoPartIdx < 0 && fallbackTwoStaffPartIdx >= 0) pianoPartIdx = fallbackTwoStaffPartIdx;
    if (pianoPartIdx >= 0) {
        rhStaffId = partMetas[static_cast<size_t>(pianoPartIdx)].firstStaffId;
        lhStaffId = rhStaffId + 1;
    } else if (runningStaffId > 2) {
        rhStaffId = 1;
        lhStaffId = 2;
    } else {
        rhStaffId = 1;
        lhStaffId = 0;
    }
    outDoc.primaryPianoPartIdx = pianoPartIdx;

    std::unordered_map<int, const XmlNode*> staffById;
    int staffSeq = 1;
    for (const auto& c : scoreEl->children) {
        if (c.tag != "Staff") continue;
        int sid = staffSeq;
        const std::string idAttr = c.Attr("id");
        if (!idAttr.empty()) TryParseInt(idAttr, sid);
        staffById[sid] = &c;
        ++staffSeq;
    }
    if (staffById.empty()) {
        outError = "MuseScore 文件中未找到 <Staff> 谱表数据。";
        return false;
    }

    const XmlNode* primaryStaffEl = staffById.count(rhStaffId) ? staffById[rhStaffId] : staffById.begin()->second;
    std::vector<const XmlNode*> primaryMeasures;
    for (const auto& c : primaryStaffEl->children) {
        if (c.tag == "Measure") primaryMeasures.push_back(&c);
    }
    if (primaryMeasures.empty()) {
        outError = "MuseScore 文件不包含任何小节 (<Measure>)。";
        return false;
    }

    // 调号
    if (const XmlNode* keyEl = primaryStaffEl->FindDescendant("KeySig")) {
        int f = 0;
        if (keyEl->ChildInt("concertKey", f) || keyEl->ChildInt("accidental", f)) {
            outDoc.keyFifths = std::clamp(f, -7, 7);
        }
    }

    // 3. 第一遍扫描：小节时间轴、拍号、速度、和弦、标记、反复记号
    std::vector<const XmlNode*> staff1Measures;
    if (staffById.count(1)) {
        for (const auto& c : staffById[1]->children) {
            if (c.tag == "Measure") staff1Measures.push_back(&c);
        }
    } else {
        staff1Measures = primaryMeasures;
    }

    std::vector<RawMeasureSpan> rawMeasures;
    rawMeasures.reserve(primaryMeasures.size());
    int curBeats = 4, curBeatType = 4;
    int mStartTick = 0;

    for (size_t mIdx = 0; mIdx < primaryMeasures.size(); ++mIdx) {
        const XmlNode& pm = *primaryMeasures[mIdx];
        if (const XmlNode* tsEl = pm.FindDescendant("TimeSig")) {
            int sn = 0, sd = 0;
            if (tsEl->ChildInt("sigN", sn) && sn > 0) curBeats = sn;
            if (tsEl->ChildInt("sigD", sd) && sd > 0) curBeatType = sd;
            outDoc.timeSigPoints.push_back(TimeSignaturePoint{static_cast<int>(mIdx), mStartTick, curBeats, curBeatType});
        }

        int mDurTicks = ParseFractionToTicks(pm.Attr("len"), kStandardPpq);
        if (mDurTicks <= 0) {
            mDurTicks = (std::max)(1, static_cast<int>(std::llround(static_cast<double>(kStandardPpq) * (4.0 / curBeatType) * curBeats)));
        }

        if (mIdx < staff1Measures.size()) {
            HarvestMuseScoreAnnotations(
                *staff1Measures[mIdx], static_cast<int>(mIdx), mStartTick, curBeats, curBeatType, kStandardPpq,
                rhStaffId == 1, outDoc.tempoPoints, outDoc.chordSymbols, outDoc.markers, outDoc.dynamics, outDoc.tempoExpression);
        }
        if (rhStaffId != 1) {
            HarvestMuseScoreAnnotations(
                pm, static_cast<int>(mIdx), mStartTick, curBeats, curBeatType, kStandardPpq,
                true, outDoc.tempoPoints, outDoc.chordSymbols, outDoc.markers, outDoc.dynamics, outDoc.tempoExpression);
        }

        const bool startRep = pm.FirstChild("startRepeat") != nullptr;
        const bool endRep = pm.FirstChild("endRepeat") != nullptr;
        bool endDouble = false;
        bool lineBreakAfter = false;
        bool pageBreakAfter = false;
        auto scanMeasureMarks = [&](const XmlNode& mNode) {
            std::vector<const XmlNode*> barLines;
            mNode.CollectDescendants("BarLine", barLines);
            for (const XmlNode* bl : barLines) {
                if (ToLowerAscii(bl->ChildText("subtype")) == "double") endDouble = true;
            }
            for (const auto& mc : mNode.children) {
                if (mc.tag == "LayoutBreak") {
                    const std::string sub = ToLowerAscii(mc.ChildText("subtype"));
                    if (sub == "line") lineBreakAfter = true;
                    else if (sub == "page") pageBreakAfter = true;
                }
            }
        };
        scanMeasureMarks(pm);
        if (mIdx < staff1Measures.size()) scanMeasureMarks(*staff1Measures[mIdx]);

        rawMeasures.push_back(RawMeasureSpan{mStartTick, mStartTick + mDurTicks, curBeats, curBeatType, startRep, endRep, endDouble});

        const int nominalTicks = static_cast<int>(std::llround(static_cast<double>(kStandardPpq) * (4.0 / curBeatType) * curBeats));
        MeasureTimeline tl;
        tl.measureIndex = static_cast<int>(mIdx);
        tl.displayNumber = std::to_string(mIdx + 1);
        tl.startTick = mStartTick;
        tl.endTick = mStartTick + mDurTicks;
        tl.timeBeats = curBeats;
        tl.timeBeatType = curBeatType;
        tl.isPickup = (mIdx == 0 && mDurTicks < nominalTicks - 2);
        tl.startRepeat = startRep;
        tl.endRepeat = endRep;
        tl.endDoubleBarline = endDouble;
        tl.lineBreakAfter = lineBreakAfter;
        tl.pageBreakAfter = pageBreakAfter;
        outDoc.measureTimelines.push_back(std::move(tl));

        mStartTick += mDurTicks;
    }

    // 4. 提取所有 Part（供多声部切换与 REAPER 多轨导入）
    int uidCounter = 1;
    for (size_t pIdx = 0; pIdx < partMetas.size(); ++pIdx) {
        const auto& pm = partMetas[pIdx];
        ScorePartTrack pt;
        pt.id = "P" + std::to_string(pIdx + 1);
        pt.name = pm.name;
        pt.clef = pm.clef;
        pt.staffCount = pm.staffCount;
        pt.isPiano = pm.isPiano;

        for (int sOff = 0; sOff < pm.staffCount; ++sOff) {
            const int sid = pm.firstStaffId + sOff;
            auto it = staffById.find(sid);
            if (it == staffById.end()) continue;
            if (sOff == 0) {
                if (const XmlNode* clefEl = it->second->FindDescendant("concertClefType")) {
                    const std::string ct = Trim(clefEl->text);
                    if (!ct.empty()) pt.clef = ct;
                }
            }
            const Hand h = (pm.staffCount >= 2) ? (sOff == 0 ? Hand::RH : Hand::LH)
                                                : (ContainsInsensitive(pt.clef, "F") ? Hand::LH : Hand::RH);
            ExtractMuseScoreStaffNotes(*it->second, h, sOff + 1, rawMeasures, kStandardPpq, pt.notes, pt.pedals, uidCounter);
        }
        outDoc.parts.push_back(std::move(pt));
    }

    // 5. 构建主视图（钢琴双手 + 可选旋律引导谱表）
    if (staffById.count(rhStaffId)) {
        ExtractMuseScoreStaffNotes(*staffById[rhStaffId], Hand::RH, 1, rawMeasures, kStandardPpq,
                                   outDoc.noteEvents, outDoc.pedalIntervals, uidCounter);
    }
    if (lhStaffId > 0 && lhStaffId != rhStaffId && staffById.count(lhStaffId)) {
        ExtractMuseScoreStaffNotes(*staffById[lhStaffId], Hand::LH, 2, rawMeasures, kStandardPpq,
                                   outDoc.noteEvents, outDoc.pedalIntervals, uidCounter);
    }

    // 若为「旋律 + 钢琴」总谱（rhStaffId > 1），提取 Staff 1 作为旋律引导声部（含歌词）
    if (rhStaffId > 1 && staffById.count(1)) {
        const XmlNode& melStaff = *staffById[1];
        std::vector<NoteEvent> melRaw;
        std::vector<PedalInterval> unusedPed;
        ExtractMuseScoreStaffNotes(melStaff, Hand::RH, 1, rawMeasures, kStandardPpq, melRaw, unusedPed, uidCounter);
        if (!melRaw.empty()) {
            outDoc.hasGuideMelody = true;
            outDoc.guideMelodyPartIdx = 0;
            outDoc.guideMelody.name = !partMetas.empty() ? partMetas[0].name : "旋律";
            if (const XmlNode* cl = melStaff.FindDescendant("concertClefType")) {
                const std::string ct = Trim(cl->text);
                if (!ct.empty()) outDoc.guideMelody.clef = ct;
            }
            outDoc.guideMelody.notes.reserve(melRaw.size());
            for (const auto& n : melRaw) {
                GuideNoteEvent gn;
                gn.measureIndex = n.measureIndex;
                gn.onsetTick = n.onsetTick;
                gn.durationTick = n.durationTick;
                gn.midi = n.midi;
                gn.isTieStart = n.isTieStart;
                gn.isTieStop = n.isTieStop;
                gn.lyric = n.lyric;
                outDoc.guideMelody.notes.push_back(std::move(gn));
            }
        }
    }

    FinalizeDocumentMetadata(outDoc);
    return true;
}

// ============================================================================
// MusicXML (score-partwise) 解析主入口
// ============================================================================
bool ParseMusicXml(const std::string& xmlText,
                   const std::string& fallbackTitle,
                   const std::string& sourceFormat,
                   ScoreDocument& outDoc,
                   std::string& outError) {
    outDoc = {};
    outDoc.sourceFormat = sourceFormat;

    XmlNode root;
    if (!ParseXmlSafe(xmlText, root)) {
        outError = "MusicXML 格式无效或为空。";
        return false;
    }
    if (root.tag == "score-timewise") {
        outError = "暂仅支持 score-partwise 格式的 MusicXML。";
        return false;
    }

    // 标题与作者元数据
    if (const XmlNode* wt = root.FindDescendant("work-title")) outDoc.title = Trim(wt->text);
    if (outDoc.title.empty()) {
        if (const XmlNode* mt = root.FindDescendant("movement-title")) outDoc.title = Trim(mt->text);
    }
    if (outDoc.title.empty()) outDoc.title = fallbackTitle.empty() ? "未命名乐谱" : fallbackTitle;

    for (const auto& c : root.children) {
        if (c.tag == "credit") {
            if (ToLowerAscii(c.ChildText("credit-type")) == "subtitle" && outDoc.subtitle.empty()) {
                outDoc.subtitle = c.ChildText("credit-words");
            }
        }
    }
    std::vector<const XmlNode*> creators;
    root.CollectDescendants("creator", creators);
    std::set<std::string> seenCreators;
    for (const XmlNode* cr : creators) {
        const std::string v = Trim(cr->text);
        if (!v.empty() && seenCreators.insert(v).second) {
            if (!outDoc.credits.empty()) outDoc.credits += "  ";
            outDoc.credits += v;
        }
    }

    // Part 名称映射 (<part-list><score-part>)
    std::unordered_map<std::string, std::string> partNameById;
    std::vector<const XmlNode*> scoreParts;
    root.CollectDescendants("score-part", scoreParts);
    for (const XmlNode* sp : scoreParts) {
        const std::string id = sp->Attr("id");
        const std::string pn = sp->ChildText("part-name");
        if (!id.empty() && !pn.empty()) partNameById[id] = pn;
    }

    std::vector<const XmlNode*> allParts;
    for (const auto& c : root.children) {
        if (c.tag == "part") allParts.push_back(&c);
    }
    if (allParts.empty()) {
        outError = "MusicXML 中未找到任何 <part> 声部。";
        return false;
    }

    // 计算全局 LCM ticksPerQuarter（以 960 为基准）
    int64_t lcmTpq = kStandardPpq;
    std::vector<const XmlNode*> divEls;
    root.CollectDescendants("divisions", divEls);
    for (const XmlNode* d : divEls) {
        int dv = 0;
        if (TryParseInt(d->text, dv) && dv > 0) {
            const int64_t next = Lcm64(lcmTpq, dv);
            if (next <= 96000) lcmTpq = next;
        }
    }
    const int globalTpq = static_cast<int>(lcmTpq);
    outDoc.ticksPerQuarter = globalTpq;

    // 调号
    if (const XmlNode* fif = root.FindDescendant("fifths")) {
        int f = 0;
        if (TryParseInt(fif->text, f)) outDoc.keyFifths = std::clamp(f, -7, 7);
    }

    // 识别双谱表钢琴声部
    int twoStaffIdx = -1;
    for (size_t pIdx = 0; pIdx < allParts.size(); ++pIdx) {
        if (MusicXmlPartHasMultipleStaves(*allParts[pIdx])) {
            twoStaffIdx = static_cast<int>(pIdx);
            break;
        }
    }
    outDoc.primaryPianoPartIdx = twoStaffIdx;

    // 逐 Part 解析（保留所有声部，同时提取全局时间轴/速度/拍号/和弦/标记/踏板）
    int uidCounter = 1;
    bool builtMeasureTimeline = false;

    for (size_t pIdx = 0; pIdx < allParts.size(); ++pIdx) {
        const XmlNode& partEl = *allParts[pIdx];
        const std::string partId = partEl.HasAttr("id") ? partEl.Attr("id") : ("P" + std::to_string(pIdx + 1));

        ScorePartTrack pt;
        pt.id = partId;
        pt.name = partNameById.count(partId) ? partNameById[partId] : ("声部 " + std::to_string(pIdx + 1));
        pt.isPiano = ContainsInsensitive(pt.name, "piano") || pt.name.find("钢琴") != std::string::npos;

        const bool isTimelineSource = (twoStaffIdx >= 0) ? (static_cast<int>(pIdx) == twoStaffIdx) : (pIdx == 0);
        const bool isTempoSource = (pIdx == 0) || isTimelineSource;

        int curDiv = 1;
        int curBeats = 4, curBeatType = 4;
        int measureStartTick = 0;
        int maxStaves = 1;
        int activePedalStartTick = -1;
        int currentVelocity = 84;
        bool clefResolved = false;

        std::vector<const XmlNode*> measures;
        for (const auto& c : partEl.children) {
            if (c.tag == "measure") measures.push_back(&c);
        }

        // 统计 (voice -> staff 1 / staff 2 次数) 实现 >=70% 跨谱表主场归属规则
        std::unordered_map<int, std::pair<int, int>> voiceStaffVotes;

        for (size_t mIdx = 0; mIdx < measures.size(); ++mIdx) {
            const XmlNode& mEl = *measures[mIdx];
            const std::string dispNum = mEl.HasAttr("number") ? mEl.Attr("number") : std::to_string(mIdx + 1);
            const bool isImplicit = ToLowerAscii(mEl.Attr("implicit")) == "yes";

            int cursorOff = 0;
            int lastNonChordOff = 0;
            int maxEndOff = 0;
            int graceCounter = 0;
            bool startRep = false, endRep = false, endDouble = false;
            std::vector<int> voltas;

            for (const auto& child : mEl.children) {
                const std::string& tag = child.tag;
                if (tag == "print" && isTimelineSource && !outDoc.measureTimelines.empty()) {
                    if (ToLowerAscii(child.Attr("new-page")) == "yes") {
                        outDoc.measureTimelines.back().pageBreakAfter = true;
                    } else if (ToLowerAscii(child.Attr("new-system")) == "yes") {
                        outDoc.measureTimelines.back().lineBreakAfter = true;
                    }
                } else if (tag == "attributes") {
                    int dv = 0;
                    if (child.ChildInt("divisions", dv) && dv > 0) curDiv = dv;
                    int stv = 0;
                    if (child.ChildInt("staves", stv) && stv > maxStaves) maxStaves = stv;
                    if (const XmlNode* timeEl = child.FirstChild("time")) {
                        int b = 0, bt = 0;
                        if (timeEl->ChildInt("beats", b) && timeEl->ChildInt("beat-type", bt) && b > 0 && bt > 0) {
                            curBeats = b;
                            curBeatType = bt;
                            if (isTimelineSource) {
                                outDoc.timeSigPoints.push_back(TimeSignaturePoint{
                                    static_cast<int>(mIdx), measureStartTick + cursorOff, b, bt});
                            }
                        }
                    }
                    if (!clefResolved) {
                        if (const XmlNode* clefEl = child.FirstChild("clef")) {
                            const std::string sign = clefEl->ChildText("sign");
                            int octCh = 0;
                            clefEl->ChildInt("clef-octave-change", octCh);
                            if (!sign.empty()) {
                                pt.clef = (sign == "G" && octCh == -1) ? "G8vb" : sign;
                                clefResolved = true;
                            }
                        }
                    }
                } else if (tag == "barline") {
                    for (const auto& bc : child.children) {
                        if (bc.tag == "repeat") {
                            const std::string dir = bc.Attr("direction");
                            if (dir == "forward") startRep = true;
                            else if (dir == "backward") endRep = true;
                        } else if (bc.tag == "ending" && bc.Attr("type") == "start") {
                            int v = 0;
                            if (TryParseInt(bc.Attr("number"), v)) voltas.push_back(v);
                        } else if (bc.tag == "bar-style" && ToLowerAscii(Trim(bc.text)) == "light-light") {
                            endDouble = true;
                        }
                    }
                } else if (tag == "harmony" && (isTimelineSource || pIdx == 0)) {
                    if (const XmlNode* rootEl = child.FirstChild("root")) {
                        const std::string rStep = rootEl->ChildText("root-step");
                        int rAlt = 0;
                        rootEl->ChildInt("root-alter", rAlt);
                        if (!rStep.empty()) {
                            const XmlNode* kindEl = child.FirstChild("kind");
                            const std::string kTxt = FormatMusicXmlKind(kindEl ? kindEl->text : "", kindEl ? kindEl->Attr("text") : "");
                            const std::string rName = FormatMusicXmlPitch(rStep, rAlt);
                            std::string bassSuf;
                            if (const XmlNode* bassEl = child.FirstChild("bass")) {
                                const std::string bStep = bassEl->ChildText("bass-step");
                                int bAlt = 0;
                                bassEl->ChildInt("bass-alter", bAlt);
                                const std::string bName = FormatMusicXmlPitch(bStep, bAlt);
                                if (!bName.empty() && bName != rName) bassSuf = "/" + bName;
                            }
                            outDoc.chordSymbols.push_back(ScoreChordSymbol{
                                static_cast<int>(mIdx), measureStartTick + cursorOff, 0.0, rName + kTxt + bassSuf});
                        }
                    }
                } else if (tag == "direction") {
                    const XmlNode* soundEl = child.FirstChild("sound");
                    if (soundEl && soundEl->HasAttr("tempo") && isTempoSource) {
                        double bpm = 0.0;
                        if (TryParseDouble(soundEl->Attr("tempo"), bpm) && bpm > 0.0) {
                            outDoc.tempoPoints.push_back(TempoPoint{measureStartTick + cursorOff, bpm});
                        }
                    }
                    if (isTempoSource) {
                        if (const XmlNode* reh = child.FindDescendant("rehearsal")) {
                            const std::string rt = Trim(reh->text);
                            if (!rt.empty()) {
                                outDoc.markers.push_back(ScoreMarker{static_cast<int>(mIdx), measureStartTick + cursorOff, 0.0, rt});
                            }
                        }
                        if (const XmlNode* words = child.FindDescendant("words")) {
                            const std::string wt = Trim(words->text);
                            if (!wt.empty()) {
                                if (soundEl && soundEl->HasAttr("tempo") && outDoc.tempoExpression.empty()) {
                                    outDoc.tempoExpression = wt;
                                } else if (cursorOff == 0 && wt.size() <= 24) {
                                    outDoc.markers.push_back(ScoreMarker{static_cast<int>(mIdx), measureStartTick + cursorOff, 0.0, wt});
                                }
                            }
                        }
                    }
                    if (const XmlNode* dynEl = child.FindDescendant("dynamics")) {
                        if (!dynEl->children.empty()) {
                            const std::string& dt = dynEl->children.front().tag;
                            if (!dt.empty() && dt != "other-dynamics") {
                                currentVelocity = DynamicTextToVelocity(dt);
                                if (isTimelineSource) {
                                    outDoc.dynamics.push_back(ScoreDynamicMark{static_cast<int>(mIdx), measureStartTick + cursorOff, 0.0, dt});
                                }
                            }
                        }
                    }
                    if (const XmlNode* pedEl = child.FindDescendant("pedal")) {
                        const std::string ptType = pedEl->Attr("type");
                        const int tick = measureStartTick + cursorOff;
                        if (ptType == "start" || ptType == "sostenuto") {
                            activePedalStartTick = tick;
                        } else if (ptType == "change") {
                            if (activePedalStartTick >= 0 && tick > activePedalStartTick) {
                                pt.pedals.push_back(PedalInterval{activePedalStartTick, tick, true});
                            }
                            activePedalStartTick = tick;
                        } else if (ptType == "stop") {
                            if (activePedalStartTick >= 0 && tick > activePedalStartTick) {
                                pt.pedals.push_back(PedalInterval{activePedalStartTick, tick, true});
                            }
                            activePedalStartTick = -1;
                        }
                    }
                } else if (tag == "sound" && isTempoSource) {
                    if (child.HasAttr("tempo")) {
                        double bpm = 0.0;
                        if (TryParseDouble(child.Attr("tempo"), bpm) && bpm > 0.0) {
                            outDoc.tempoPoints.push_back(TempoPoint{measureStartTick + cursorOff, bpm});
                        }
                    }
                } else if (tag == "backup") {
                    int dur = 0;
                    if (child.ChildInt("duration", dur)) {
                        cursorOff = (std::max)(0, cursorOff - ScaleMusicXmlDuration(dur, curDiv, globalTpq));
                        lastNonChordOff = cursorOff;
                    }
                } else if (tag == "forward") {
                    int dur = 0;
                    if (child.ChildInt("duration", dur)) {
                        cursorOff += ScaleMusicXmlDuration(dur, curDiv, globalTpq);
                        lastNonChordOff = cursorOff;
                        if (cursorOff > maxEndOff) maxEndOff = cursorOff;
                    }
                } else if (tag == "note") {
                    const bool isChord = child.FirstChild("chord") != nullptr;
                    const bool isGrace = child.FirstChild("grace") != nullptr;
                    const bool isRest = child.FirstChild("rest") != nullptr;
                    int rawDur = 0;
                    child.ChildInt("duration", rawDur);
                    const int durTicks = isGrace ? 0 : ScaleMusicXmlDuration(rawDur, curDiv, globalTpq);

                    const int noteOff = isChord ? lastNonChordOff : cursorOff;
                    if (!isChord && !isGrace) {
                        lastNonChordOff = cursorOff;
                        cursorOff += durTicks;
                        if (cursorOff > maxEndOff) maxEndOff = cursorOff;
                        graceCounter = 0;
                    }
                    if (isRest) continue;

                    const XmlNode* pitchEl = child.FirstChild("pitch");
                    if (!pitchEl) continue;

                    const int midi = ParseMusicXmlPitchToMidi(*pitchEl);
                    int8_t spelledStep = -1;
                    int8_t spelledAlter = 0;
                    {
                        const std::string st = pitchEl->ChildText("step");
                        int alt = 0;
                        pitchEl->ChildInt("alter", alt);
                        if (!st.empty()) {
                            switch (std::toupper(static_cast<unsigned char>(st[0]))) {
                                case 'C': spelledStep = 0; break;
                                case 'D': spelledStep = 1; break;
                                case 'E': spelledStep = 2; break;
                                case 'F': spelledStep = 3; break;
                                case 'G': spelledStep = 4; break;
                                case 'A': spelledStep = 5; break;
                                case 'B': spelledStep = 6; break;
                                default: break;
                            }
                            if (spelledStep >= 0) spelledAlter = static_cast<int8_t>(std::clamp(alt, -2, 2));
                        }
                    }
                    int voice = 1;
                    child.ChildInt("voice", voice);
                    int staff = 1;
                    if (child.ChildInt("staff", staff) && staff >= 1) {
                        if (staff > maxStaves) maxStaves = staff;
                    } else {
                        staff = 1;
                    }
                    if (staff == 1) ++voiceStaffVotes[voice].first;
                    else ++voiceStaffVotes[voice].second;

                    bool hasTieTag = false, isTieStart = false, isTieStop = false;
                    for (const auto& nc : child.children) {
                        if (nc.tag == "tie") {
                            hasTieTag = true;
                            const std::string tt = nc.Attr("type");
                            if (tt == "start") isTieStart = true;
                            else if (tt == "stop") isTieStop = true;
                        }
                    }
                    if (!hasTieTag) {
                        std::vector<const XmlNode*> tiedEls;
                        child.CollectDescendants("tied", tiedEls);
                        for (const XmlNode* te : tiedEls) {
                            const std::string tt = te->Attr("type");
                            if (tt == "start") isTieStart = true;
                            else if (tt == "stop") isTieStop = true;
                        }
                    }

                    const bool isArp = child.FindDescendant("arpeggiate") != nullptr;
                    int anchorFinger = 0;
                    if (const XmlNode* fing = child.FindDescendant("fingering")) {
                        const std::string ft = Trim(fing->text);
                        if (!ft.empty() && ft[0] >= '1' && ft[0] <= '5') anchorFinger = ft[0] - '0';
                    }

                    std::string lyric;
                    if (const XmlNode* lyrEl = child.FirstChild("lyric")) {
                        lyric = lyrEl->ChildText("text");
                    }

                    NoteEvent ev;
                    ev.uid = uidCounter++;
                    ev.measureIndex = static_cast<int>(mIdx);
                    ev.onsetTick = measureStartTick + noteOff;
                    ev.offsetTicks = noteOff;
                    ev.durationTick = durTicks;
                    ev.midi = midi;
                    ev.spelledStep = spelledStep;
                    ev.spelledAlter = spelledAlter;
                    ev.staffNumber = staff;
                    ev.voiceIndex = voice;
                    ev.hand = (staff >= 2) ? Hand::LH : Hand::RH;
                    ev.isGrace = isGrace;
                    ev.graceOrder = isGrace ? (isChord ? (std::max)(0, graceCounter - 1) : graceCounter++) : -1;
                    ev.isTieStart = isTieStart;
                    ev.isTieStop = isTieStop;
                    ev.isArpeggiated = isArp;
                    ev.anchorFinger = anchorFinger;
                    ev.velocity = currentVelocity;
                    ev.lyric = std::move(lyric);
                    pt.notes.push_back(std::move(ev));
                }
            }

            const int nominalTicks = (std::max)(1, static_cast<int>(std::llround(
                static_cast<double>(curBeats) * (4.0 / (std::max)(1, curBeatType)) * static_cast<double>(globalTpq))));
            const int actualTicks = (maxEndOff > 0) ? maxEndOff : nominalTicks;

            if (isTimelineSource && !builtMeasureTimeline) {
                MeasureTimeline tl;
                tl.measureIndex = static_cast<int>(mIdx);
                tl.displayNumber = dispNum;
                tl.startTick = measureStartTick;
                tl.endTick = measureStartTick + actualTicks;
                tl.timeBeats = curBeats;
                tl.timeBeatType = curBeatType;
                tl.isPickup = isImplicit || (actualTicks < nominalTicks - 2);
                tl.startRepeat = startRep;
                tl.endRepeat = endRep;
                tl.endDoubleBarline = endDouble;
                tl.voltaNumbers = std::move(voltas);
                outDoc.measureTimelines.push_back(std::move(tl));
            }
            measureStartTick += actualTicks;
        }
        if (isTimelineSource) builtMeasureTimeline = true;

        pt.staffCount = maxStaves;
        if (maxStaves >= 2) {
            // 应用 >=70% 跨谱表主场规则
            for (auto& n : pt.notes) {
                const auto& votes = voiceStaffVotes[n.voiceIndex];
                const int tot = votes.first + votes.second;
                int effStaff = n.staffNumber;
                if (tot > 0) {
                    if (static_cast<double>(votes.first) / tot >= 0.70) effStaff = 1;
                    else if (static_cast<double>(votes.second) / tot >= 0.70) effStaff = 2;
                }
                n.hand = (effStaff >= 2) ? Hand::LH : Hand::RH;
            }
        } else if (pt.clef == "F") {
            for (auto& n : pt.notes) n.hand = Hand::LH;
        }

        outDoc.parts.push_back(std::move(pt));
    }

    // 构建默认主渲染视图（钢琴双谱表 + 可选旋律引导声部，或前两个单谱表声部合并）
    if (twoStaffIdx >= 0 && twoStaffIdx < static_cast<int>(outDoc.parts.size())) {
        const auto& pianoPart = outDoc.parts[static_cast<size_t>(twoStaffIdx)];
        outDoc.noteEvents = pianoPart.notes;
        outDoc.pedalIntervals = pianoPart.pedals;

        // 如有其他旋律声部，选第一个非钢琴声部作为引导旋律
        for (size_t i = 0; i < outDoc.parts.size(); ++i) {
            if (static_cast<int>(i) == twoStaffIdx) continue;
            if (!outDoc.parts[i].notes.empty()) {
                outDoc.hasGuideMelody = true;
                outDoc.guideMelodyPartIdx = static_cast<int>(i);
                outDoc.guideMelody.name = outDoc.parts[i].name;
                outDoc.guideMelody.clef = outDoc.parts[i].clef;
                for (const auto& n : outDoc.parts[i].notes) {
                    GuideNoteEvent gn;
                    gn.measureIndex = n.measureIndex;
                    gn.onsetTick = n.onsetTick;
                    gn.durationTick = n.durationTick;
                    gn.midi = n.midi;
                    gn.isTieStart = n.isTieStart;
                    gn.isTieStop = n.isTieStop;
                    gn.lyric = n.lyric;
                    outDoc.guideMelody.notes.push_back(std::move(gn));
                }
                break;
            }
        }
    } else if (outDoc.parts.size() >= 2) {
        // 两个单谱表声部自动识别左右手（高音谱号 RH + 低音谱号 LH）
        const bool swap = (outDoc.parts[0].clef == "F" && outDoc.parts[1].clef == "G");
        for (int idx = 0; idx < 2; ++idx) {
            const Hand h = swap ? (idx == 0 ? Hand::LH : Hand::RH) : (idx == 0 ? Hand::RH : Hand::LH);
            for (auto n : outDoc.parts[static_cast<size_t>(idx)].notes) {
                n.hand = h;
                outDoc.noteEvents.push_back(std::move(n));
            }
            for (const auto& p : outDoc.parts[static_cast<size_t>(idx)].pedals) {
                outDoc.pedalIntervals.push_back(p);
            }
        }
    } else if (!outDoc.parts.empty()) {
        outDoc.noteEvents = outDoc.parts[0].notes;
        outDoc.pedalIntervals = outDoc.parts[0].pedals;
    }

    FinalizeDocumentMetadata(outDoc);
    return true;
}

// ============================================================================
// 统一文件读取入口
// ============================================================================
bool ParseScoreFile(const std::wstring& path, ScoreDocument& outDoc, std::string& outError) {
    outDoc = {};
    outError.clear();

    std::error_code ec;
    if (!std::filesystem::exists(path, ec)) {
        outError = "找不到乐谱文件。";
        return false;
    }

    const std::filesystem::path fsPath(path);
    const std::string ext = ToLowerAscii(WideToUtf8(fsPath.extension().wstring()));
    const std::string fallbackTitle = WideToUtf8(fsPath.stem().wstring());

    bool ok = false;
    if (ext == ".mscz") {
        zip::Archive ar;
        if (!ar.Open(path)) {
            outError = "无法解压 .mscz 文件。";
            return false;
        }
        const zip::Entry* mscxEntry = nullptr;
        for (const auto& e : ar.Entries()) {
            if (EndsWithInsensitive(e.name, ".mscx")) {
                mscxEntry = &e;
                break;
            }
        }
        if (!mscxEntry) {
            outError = ".mscz 压缩包内缺少 .mscx 乐谱文件。";
            return false;
        }
        std::string xml;
        if (!ar.ExtractString(*mscxEntry, xml)) {
            outError = "解压 .mscz 内的 .mscx 失败。";
            return false;
        }
        ok = ParseMuseScoreXml(xml, fallbackTitle, "mscz", outDoc, outError);
    } else if (ext == ".mscx") {
        std::ifstream ifs(path, std::ios::binary);
        if (!ifs.is_open()) {
            outError = "无法打开 .mscx 文件。";
            return false;
        }
        std::string xml((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
        ok = ParseMuseScoreXml(xml, fallbackTitle, "mscx", outDoc, outError);
    } else if (ext == ".mxl") {
        zip::Archive ar;
        if (!ar.Open(path)) {
            outError = "无法解压 .mxl 压缩包。";
            return false;
        }
        std::string containerXml;
        std::string rootFilePath;
        if (ar.ExtractStringByPath("META-INF/container.xml", containerXml)) {
            XmlNode cRoot;
            if (ParseXmlSafe(containerXml, cRoot)) {
                if (const XmlNode* rf = cRoot.FindDescendant("rootfile")) {
                    rootFilePath = rf->Attr("full-path");
                }
            }
        }
        std::string xml;
        if (!rootFilePath.empty() && ar.ExtractStringByPath(rootFilePath, xml)) {
            ok = ParseMusicXml(xml, fallbackTitle, "mxl", outDoc, outError);
        } else {
            // 兜底查找任意 .musicxml / .xml（排除 META-INF）
            const zip::Entry* scoreEntry = nullptr;
            for (const auto& e : ar.Entries()) {
                if (ContainsInsensitive(e.name, "meta-inf")) continue;
                if (EndsWithInsensitive(e.name, ".musicxml") || EndsWithInsensitive(e.name, ".xml")) {
                    scoreEntry = &e;
                    break;
                }
            }
            if (!scoreEntry || !ar.ExtractString(*scoreEntry, xml)) {
                outError = ".mxl 压缩包内未找到有效的 MusicXML 根文件。";
                return false;
            }
            ok = ParseMusicXml(xml, fallbackTitle, "mxl", outDoc, outError);
        }
    } else if (ext == ".musicxml" || ext == ".xml") {
        std::ifstream ifs(path, std::ios::binary);
        if (!ifs.is_open()) {
            outError = "无法打开 MusicXML 文件。";
            return false;
        }
        std::string xml((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
        ok = ParseMusicXml(xml, fallbackTitle, ext.substr(1), outDoc, outError);
    } else {
        outError = "不支持的乐谱格式。";
        return false;
    }

    if (ok) {
        outDoc.sourcePath = path;
    }
    return ok;
}

} // namespace rmf::score
