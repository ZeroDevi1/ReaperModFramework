#include "s3_sync_engine.h"

#include "rmf/reaper_bridge.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cwchar>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <set>
#include <sstream>
#include <thread>
#include <tuple>
#include <unordered_map>
#include <unordered_set>

namespace rmf::s3 {
namespace {

namespace fs = std::filesystem;

constexpr uint64_t kMaxSyncFileBytes = 16ULL * 1024ULL * 1024ULL; // 16 MB 单文件保护上限
constexpr uint64_t kMaxDataPresetBytes = 512ULL * 1024ULL;        // Data/ 仅同步轻量文本/音阶/音色表配置

std::string Trim(std::string s) {
    size_t b = 0;
    while (b < s.size() && std::isspace(static_cast<unsigned char>(s[b]))) ++b;
    size_t e = s.size();
    while (e > b && std::isspace(static_cast<unsigned char>(s[e - 1]))) --e;
    return s.substr(b, e - b);
}

std::string ToLowerAscii(std::string s) {
    for (char& c : s) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    return s;
}

bool StartsWithCI(const std::string& s, const std::string& prefix) {
    if (s.size() < prefix.size()) return false;
    for (size_t i = 0; i < prefix.size(); ++i) {
        if (std::tolower(static_cast<unsigned char>(s[i])) !=
            std::tolower(static_cast<unsigned char>(prefix[i]))) {
            return false;
        }
    }
    return true;
}

bool EndsWithCI(const std::string& s, const std::string& suffix) {
    if (s.size() < suffix.size()) return false;
    const size_t off = s.size() - suffix.size();
    for (size_t i = 0; i < suffix.size(); ++i) {
        if (std::tolower(static_cast<unsigned char>(s[off + i])) !=
            std::tolower(static_cast<unsigned char>(suffix[i]))) {
            return false;
        }
    }
    return true;
}

std::string GetEnvUtf8(const wchar_t* name) {
    wchar_t buf[32768] = {};
    const DWORD n = GetEnvironmentVariableW(name, buf, static_cast<DWORD>(std::size(buf)));
    if (n == 0 || n >= std::size(buf)) return {};
    return ReaperBridge::WideToUtf8(std::wstring(buf, n));
}

std::string GetMachineNameUtf8() {
    wchar_t buf[256] = {};
    DWORD sz = static_cast<DWORD>(std::size(buf));
    if (GetComputerNameW(buf, &sz) && sz > 0) {
        return ReaperBridge::WideToUtf8(std::wstring(buf, sz));
    }
    return "Windows-PC";
}

std::string CurrentUtcIso8601() {
    SYSTEMTIME st{};
    GetSystemTime(&st);
    char buf[32] = {};
    std::snprintf(buf, sizeof(buf), "%04u-%02u-%02uT%02u:%02u:%02uZ",
                  st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
    return buf;
}

std::string CurrentUtcSnapshotId() {
    SYSTEMTIME st{};
    GetSystemTime(&st);
    char buf[32] = {};
    std::snprintf(buf, sizeof(buf), "%04u%02u%02uT%02u%02u%02uZ",
                  st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
    return buf;
}

int64_t CurrentUnixEpoch() {
    using namespace std::chrono;
    return duration_cast<seconds>(system_clock::now().time_since_epoch()).count();
}

int64_t FileMtimeEpoch(const fs::path& p) {
    WIN32_FILE_ATTRIBUTE_DATA fad{};
    if (!GetFileAttributesExW(p.c_str(), GetFileExInfoStandard, &fad)) return 0;
    ULARGE_INTEGER uli{};
    uli.LowPart = fad.ftLastWriteTime.dwLowDateTime;
    uli.HighPart = fad.ftLastWriteTime.dwHighDateTime;
    constexpr uint64_t kWinToUnixTicks = 116444736000000000ULL;
    if (uli.QuadPart < kWinToUnixTicks) return 0;
    return static_cast<int64_t>((uli.QuadPart - kWinToUnixTicks) / 10000000ULL);
}

bool ReadFileShared(const fs::path& p, std::string& out) {
    out.clear();
    HANDLE h = CreateFileW(
        p.c_str(), GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER li{};
    if (!GetFileSizeEx(h, &li) || li.QuadPart < 0 || static_cast<uint64_t>(li.QuadPart) > kMaxSyncFileBytes) {
        CloseHandle(h);
        return false;
    }
    const size_t sz = static_cast<size_t>(li.QuadPart);
    out.resize(sz);
    size_t pos = 0;
    while (pos < sz) {
        const DWORD chunk = static_cast<DWORD>((std::min)(sz - pos, static_cast<size_t>(1u << 20)));
        DWORD got = 0;
        if (!ReadFile(h, out.data() + pos, chunk, &got, nullptr) || got == 0) {
            CloseHandle(h);
            out.clear();
            return false;
        }
        pos += got;
    }
    CloseHandle(h);
    return true;
}

bool WriteFileAtomic(const fs::path& dst, const std::string& data) {
    std::error_code ec;
    fs::create_directories(dst.parent_path(), ec);
    const fs::path tmp = dst.wstring() + L".rmfs3tmp";
    {
        std::ofstream ofs(tmp, std::ios::binary | std::ios::trunc);
        if (!ofs.is_open()) return false;
        if (!data.empty()) {
            ofs.write(data.data(), static_cast<std::streamsize>(data.size()));
        }
        ofs.flush();
        if (!ofs.good()) return false;
    }
    if (!MoveFileExW(tmp.c_str(), dst.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        fs::remove(tmp, ec);
        return false;
    }
    return true;
}

// ============================================================================
// 轻量零依赖 JSON 序列化/反序列化（严格匹配 manifest.json 与 s3_sync_state.json）
// ============================================================================
std::string JsonEscape(const std::string& s) {
    std::string out;
    out.reserve(s.size() + 8);
    out.push_back('"');
    for (unsigned char c : s) {
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\b': out += "\\b"; break;
            case '\f': out += "\\f"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20) {
                    char buf[8];
                    std::snprintf(buf, sizeof(buf), "\\u%04x", static_cast<unsigned>(c));
                    out += buf;
                } else {
                    out.push_back(static_cast<char>(c));
                }
                break;
        }
    }
    out.push_back('"');
    return out;
}

class JsonCursor {
public:
    explicit JsonCursor(const std::string& src) : s_(src) {}

    void SkipWs() {
        while (i_ < s_.size() && std::isspace(static_cast<unsigned char>(s_[i_]))) ++i_;
    }

    bool Consume(char ch) {
        SkipWs();
        if (i_ < s_.size() && s_[i_] == ch) {
            ++i_;
            return true;
        }
        return false;
    }

    char Peek() {
        SkipWs();
        return (i_ < s_.size()) ? s_[i_] : '\0';
    }

    bool ParseString(std::string& out) {
        SkipWs();
        if (i_ >= s_.size() || s_[i_] != '"') return false;
        ++i_;
        out.clear();
        while (i_ < s_.size()) {
            const char c = s_[i_++];
            if (c == '"') return true;
            if (c == '\\') {
                if (i_ >= s_.size()) return false;
                const char e = s_[i_++];
                switch (e) {
                    case '"': out.push_back('"'); break;
                    case '\\': out.push_back('\\'); break;
                    case '/': out.push_back('/'); break;
                    case 'b': out.push_back('\b'); break;
                    case 'f': out.push_back('\f'); break;
                    case 'n': out.push_back('\n'); break;
                    case 'r': out.push_back('\r'); break;
                    case 't': out.push_back('\t'); break;
                    case 'u': {
                        if (i_ + 4 > s_.size()) return false;
                        unsigned int cp = 0;
                        for (int k = 0; k < 4; ++k) {
                            const char h = s_[i_++];
                            cp <<= 4;
                            if (h >= '0' && h <= '9') cp |= static_cast<unsigned int>(h - '0');
                            else if (h >= 'a' && h <= 'f') cp |= static_cast<unsigned int>(h - 'a' + 10);
                            else if (h >= 'A' && h <= 'F') cp |= static_cast<unsigned int>(h - 'A' + 10);
                            else return false;
                        }
                        if (cp <= 0x7Fu) {
                            out.push_back(static_cast<char>(cp));
                        } else if (cp <= 0x7FFu) {
                            out.push_back(static_cast<char>(0xC0u | (cp >> 6)));
                            out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
                        } else {
                            out.push_back(static_cast<char>(0xE0u | (cp >> 12)));
                            out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
                            out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
                        }
                        break;
                    }
                    default:
                        out.push_back(e);
                        break;
                }
            } else {
                out.push_back(c);
            }
        }
        return false;
    }

    bool ParseInt64(int64_t& out) {
        SkipWs();
        if (i_ >= s_.size()) return false;
        const size_t start = i_;
        if (s_[i_] == '-') ++i_;
        while (i_ < s_.size() && std::isdigit(static_cast<unsigned char>(s_[i_]))) ++i_;
        if (i_ == start || (i_ == start + 1 && s_[start] == '-')) return false;
        if (i_ < s_.size() && (s_[i_] == '.' || s_[i_] == 'e' || s_[i_] == 'E')) {
            while (i_ < s_.size() && (std::isalnum(static_cast<unsigned char>(s_[i_])) || s_[i_] == '.' || s_[i_] == '+' || s_[i_] == '-')) ++i_;
        }
        out = std::strtoll(s_.substr(start, i_ - start).c_str(), nullptr, 10);
        return true;
    }

    bool SkipValue() {
        const char c = Peek();
        if (c == '"') {
            std::string tmp;
            return ParseString(tmp);
        }
        if (c == '{') {
            ++i_;
            if (Consume('}')) return true;
            while (true) {
                std::string k;
                if (!ParseString(k) || !Consume(':') || !SkipValue()) return false;
                if (Consume(',')) continue;
                return Consume('}');
            }
        }
        if (c == '[') {
            ++i_;
            if (Consume(']')) return true;
            while (true) {
                if (!SkipValue()) return false;
                if (Consume(',')) continue;
                return Consume(']');
            }
        }
        const size_t start = i_;
        while (i_ < s_.size() && !std::isspace(static_cast<unsigned char>(s_[i_])) &&
               s_[i_] != ',' && s_[i_] != '}' && s_[i_] != ']') {
            ++i_;
        }
        return i_ > start;
    }

private:
    const std::string& s_;
    size_t i_ = 0;
};

struct ManifestFileEntry {
    std::string sha256;
    uint64_t size = 0;
    int64_t mtime = 0;
    std::string category;
    std::string kind;
    std::string sourceOs;
};

struct RemoteManifest {
    int schemaVersion = 3;
    std::string updatedAt;
    int64_t updatedEpoch = 0;
    std::string sourceOs = "windows";
    std::string sourceMachine;
    std::map<std::string, ManifestFileEntry> files;
};

struct RemoteIndex {
    int schemaVersion = 3;
    int retentionPerPlatform = 2;
    bool hasMerged = false;
    CloudSlotInfo merged;
    std::map<std::string, std::vector<CloudSlotInfo>> platforms;
};

constexpr char kIndexKey[] = "index.json";
constexpr char kMergedPackageKey[] = "packages/merged/latest.tar.gz";

struct LocalBaselineEntry {
    std::string localDiskSha;
    std::string remoteCanonSha;
    int64_t mtime = 0;
};

bool ParseRemoteManifest(const std::string& json, RemoteManifest& out) {
    out = {};
    JsonCursor c(json);
    if (!c.Consume('{')) return false;
    if (c.Consume('}')) return true;
    while (true) {
        std::string key;
        if (!c.ParseString(key) || !c.Consume(':')) return false;
        if (key == "schemaVersion") {
            int64_t v = 2;
            if (!c.ParseInt64(v)) return false;
            out.schemaVersion = static_cast<int>(v);
        } else if (key == "updatedAt") {
            if (!c.ParseString(out.updatedAt)) return false;
        } else if (key == "updatedEpoch") {
            if (!c.ParseInt64(out.updatedEpoch)) return false;
        } else if (key == "sourceOs") {
            if (!c.ParseString(out.sourceOs)) return false;
        } else if (key == "sourceMachine") {
            if (!c.ParseString(out.sourceMachine)) return false;
        } else if (key == "files") {
            if (!c.Consume('{')) return false;
            if (!c.Consume('}')) {
                while (true) {
                    std::string fpath;
                    if (!c.ParseString(fpath) || !c.Consume(':') || !c.Consume('{')) return false;
                    ManifestFileEntry fe;
                    if (!c.Consume('}')) {
                        while (true) {
                            std::string fk;
                            if (!c.ParseString(fk) || !c.Consume(':')) return false;
                            if (fk == "sha256") { if (!c.ParseString(fe.sha256)) return false; }
                            else if (fk == "size") { int64_t v = 0; if (!c.ParseInt64(v)) return false; fe.size = static_cast<uint64_t>((std::max)(int64_t{0}, v)); }
                            else if (fk == "mtime") { if (!c.ParseInt64(fe.mtime)) return false; }
                            else if (fk == "category") { if (!c.ParseString(fe.category)) return false; }
                            else if (fk == "kind") { if (!c.ParseString(fe.kind)) return false; }
                            else if (fk == "sourceOs") { if (!c.ParseString(fe.sourceOs)) return false; }
                            else { if (!c.SkipValue()) return false; }
                            if (c.Consume(',')) continue;
                            if (!c.Consume('}')) return false;
                            break;
                        }
                    }
                    out.files[std::move(fpath)] = std::move(fe);
                    if (c.Consume(',')) continue;
                    if (!c.Consume('}')) return false;
                    break;
                }
            }
        } else {
            if (!c.SkipValue()) return false;
        }
        if (c.Consume(',')) continue;
        return c.Consume('}');
    }
}

std::string SerializeRemoteManifest(const RemoteManifest& m) {
    std::ostringstream os;
    os << "{\n";
    os << "  \"schemaVersion\": " << m.schemaVersion << ",\n";
    os << "  \"updatedAt\": " << JsonEscape(m.updatedAt) << ",\n";
    os << "  \"updatedEpoch\": " << m.updatedEpoch << ",\n";
    os << "  \"sourceOs\": " << JsonEscape(m.sourceOs) << ",\n";
    os << "  \"sourceMachine\": " << JsonEscape(m.sourceMachine) << ",\n";
    os << "  \"files\": {\n";
    size_t idx = 0;
    for (const auto& [path, fe] : m.files) {
        const std::string& fos = fe.sourceOs.empty() ? m.sourceOs : fe.sourceOs;
        os << "    " << JsonEscape(path) << ": {"
           << "\"sha256\": " << JsonEscape(fe.sha256) << ", "
           << "\"size\": " << fe.size << ", "
           << "\"mtime\": " << fe.mtime << ", "
           << "\"category\": " << JsonEscape(fe.category) << ", "
           << "\"kind\": " << JsonEscape(fe.kind) << ", "
           << "\"sourceOs\": " << JsonEscape(fos) << "}";
        if (++idx < m.files.size()) os << ",";
        os << "\n";
    }
    os << "  }\n}\n";
    return os.str();
}

bool ParseCloudSlotObj(JsonCursor& c, CloudSlotInfo& slot) {
    if (!c.Consume('{')) return false;
    if (c.Consume('}')) return true;
    while (true) {
        std::string k;
        if (!c.ParseString(k) || !c.Consume(':')) return false;
        if (k == "id") { if (!c.ParseString(slot.id)) return false; }
        else if (k == "slotType") { if (!c.ParseString(slot.slotType)) return false; }
        else if (k == "packageKey") { if (!c.ParseString(slot.packageKey)) return false; }
        else if (k == "packageSha256") { if (!c.ParseString(slot.packageSha256)) return false; }
        else if (k == "packageSize") { int64_t v = 0; if (!c.ParseInt64(v)) return false; slot.packageSize = static_cast<uint64_t>((std::max)(int64_t{0}, v)); }
        else if (k == "updatedAt") { if (!c.ParseString(slot.updatedAt)) return false; }
        else if (k == "updatedEpoch") { if (!c.ParseInt64(slot.updatedEpoch)) return false; }
        else if (k == "sourceOs") { if (!c.ParseString(slot.sourceOs)) return false; }
        else if (k == "sourceMachine") { if (!c.ParseString(slot.sourceMachine)) return false; }
        else if (k == "fileCount") { int64_t v = 0; if (!c.ParseInt64(v)) return false; slot.fileCount = static_cast<int>((std::max)(int64_t{0}, v)); }
        else { if (!c.SkipValue()) return false; }
        if (c.Consume(',')) continue;
        return c.Consume('}');
    }
}

bool ParseRemoteIndex(const std::string& json, RemoteIndex& out) {
    out = {};
    JsonCursor c(json);
    if (!c.Consume('{')) return false;
    if (c.Consume('}')) return true;
    while (true) {
        std::string key;
        if (!c.ParseString(key) || !c.Consume(':')) return false;
        if (key == "schemaVersion") {
            int64_t v = 3;
            if (!c.ParseInt64(v)) return false;
            out.schemaVersion = static_cast<int>(v);
        } else if (key == "retentionPerPlatform") {
            int64_t v = 2;
            if (!c.ParseInt64(v)) return false;
            out.retentionPerPlatform = std::clamp(static_cast<int>(v), 1, 2);
        } else if (key == "merged") {
            if (c.Peek() == '{') {
                CloudSlotInfo s;
                if (!ParseCloudSlotObj(c, s)) return false;
                if (s.slotType.empty()) s.slotType = "merged";
                if (!s.packageKey.empty()) {
                    out.merged = std::move(s);
                    out.hasMerged = true;
                }
            } else {
                if (!c.SkipValue()) return false;
            }
        } else if (key == "platforms") {
            if (!c.Consume('{')) return false;
            if (!c.Consume('}')) {
                while (true) {
                    std::string plat;
                    if (!c.ParseString(plat) || !c.Consume(':') || !c.Consume('[')) return false;
                    std::vector<CloudSlotInfo> list;
                    if (!c.Consume(']')) {
                        while (true) {
                            CloudSlotInfo s;
                            if (!ParseCloudSlotObj(c, s)) return false;
                            if (s.slotType.empty()) s.slotType = plat;
                            if (s.sourceOs.empty()) s.sourceOs = plat;
                            if (!s.packageKey.empty()) list.push_back(std::move(s));
                            if (c.Consume(',')) continue;
                            if (!c.Consume(']')) return false;
                            break;
                        }
                    }
                    if (!list.empty()) out.platforms[plat] = std::move(list);
                    if (c.Consume(',')) continue;
                    if (!c.Consume('}')) return false;
                    break;
                }
            }
        } else {
            if (!c.SkipValue()) return false;
        }
        if (c.Consume(',')) continue;
        return c.Consume('}');
    }
}

void WriteCloudSlotJson(std::ostringstream& os, const CloudSlotInfo& s) {
    os << "{"
       << "\"id\": " << JsonEscape(s.id) << ", "
       << "\"slotType\": " << JsonEscape(s.slotType) << ", "
       << "\"packageKey\": " << JsonEscape(s.packageKey) << ", "
       << "\"packageSha256\": " << JsonEscape(s.packageSha256) << ", "
       << "\"packageSize\": " << s.packageSize << ", "
       << "\"updatedAt\": " << JsonEscape(s.updatedAt) << ", "
       << "\"updatedEpoch\": " << s.updatedEpoch << ", "
       << "\"sourceOs\": " << JsonEscape(s.sourceOs) << ", "
       << "\"sourceMachine\": " << JsonEscape(s.sourceMachine) << ", "
       << "\"fileCount\": " << s.fileCount
       << "}";
}

std::string SerializeRemoteIndex(const RemoteIndex& idx) {
    std::ostringstream os;
    os << "{\n";
    os << "  \"schemaVersion\": 3,\n";
    os << "  \"retentionPerPlatform\": " << std::clamp(idx.retentionPerPlatform, 1, 2) << ",\n";
    os << "  \"merged\": ";
    if (idx.hasMerged) {
        WriteCloudSlotJson(os, idx.merged);
    } else {
        os << "null";
    }
    os << ",\n  \"platforms\": {\n";
    size_t pi = 0;
    for (const auto& [plat, list] : idx.platforms) {
        os << "    " << JsonEscape(plat) << ": [\n";
        for (size_t i = 0; i < list.size(); ++i) {
            os << "      ";
            WriteCloudSlotJson(os, list[i]);
            if (i + 1 < list.size()) os << ",";
            os << "\n";
        }
        os << "    ]";
        if (++pi < idx.platforms.size()) os << ",";
        os << "\n";
    }
    os << "  }\n}\n";
    return os.str();
}

std::vector<CloudSlotInfo> BuildOrderedSlotList(const RemoteIndex& idx) {
    std::vector<CloudSlotInfo> out;
    if (idx.hasMerged && !idx.merged.packageKey.empty()) {
        CloudSlotInfo m = idx.merged;
        m.slotType = "merged";
        m.rankInPlatform = 0;
        out.push_back(std::move(m));
    }
    const char* kOrder[] = {"windows", "macos", "linux"};
    std::unordered_set<std::string> emitted;
    auto pushPlat = [&](const std::string& p) {
        auto it = idx.platforms.find(p);
        if (it == idx.platforms.end()) return;
        emitted.insert(p);
        for (size_t i = 0; i < it->second.size(); ++i) {
            if (it->second[i].packageKey.empty()) continue;
            CloudSlotInfo s = it->second[i];
            s.slotType = p;
            s.rankInPlatform = static_cast<int>(i);
            out.push_back(std::move(s));
        }
    };
    for (const char* p : kOrder) pushPlat(p);
    for (const auto& kv : idx.platforms) {
        if (emitted.count(kv.first) == 0) pushPlat(kv.first);
    }
    return out;
}

bool LoadRemoteIndex(const S3Client& client, RemoteIndex& outIndex, std::string& outError) {
    outIndex = {};
    const S3Response ir = client.DownloadObject(kIndexKey);
    if (ir.ok) {
        RemoteIndex parsed;
        if (!ParseRemoteIndex(ir.body, parsed)) {
            outError = "远端 index.json 格式解析失败";
            return false;
        }
        // 旧版非整包索引（schemaVersion < 3）视为空桶待重新打包初始化
        if (parsed.schemaVersion >= 3) {
            outIndex = std::move(parsed);
        }
        return true;
    }
    if (ir.httpStatus == 404) {
        return true; // 首次空桶
    }
    outError = "读取远端索引失败: " + ir.error;
    return false;
}

void PruneLocalBackups(const fs::path& resRoot, int keepCount) {
    const int keep = std::clamp(keepCount, 1, 2);
    const fs::path bakParent = resRoot / L"rmf-backups" / L"s3-sync";
    std::error_code ec;
    if (!fs::exists(bakParent, ec)) return;
    std::vector<fs::path> dirs;
    for (const auto& entry : fs::directory_iterator(bakParent, ec)) {
        if (entry.is_directory(ec)) dirs.push_back(entry.path());
    }
    std::sort(dirs.begin(), dirs.end(), [](const fs::path& a, const fs::path& b) {
        return a.filename() > b.filename();
    });
    for (size_t i = static_cast<size_t>(keep); i < dirs.size(); ++i) {
        fs::remove_all(dirs[i], ec);
    }
}

void PruneLocalPackageCache(const fs::path& cacheDir, size_t keepCount = 4) {
    std::error_code ec;
    if (!fs::exists(cacheDir, ec)) return;
    std::vector<std::pair<fs::file_time_type, fs::path>> files;
    for (const auto& e : fs::directory_iterator(cacheDir, ec)) {
        if (!e.is_regular_file(ec)) continue;
        std::error_code tec;
        auto ft = e.last_write_time(tec);
        if (!tec) files.emplace_back(ft, e.path());
    }
    std::sort(files.begin(), files.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
    for (size_t i = keepCount; i < files.size(); ++i) {
        fs::remove(files[i].second, ec);
    }
}

struct ScopedTempDir {
    fs::path dir;
    explicit ScopedTempDir(const wchar_t* prefix) {
        std::error_code ec;
        const fs::path base = fs::temp_directory_path(ec);
        wchar_t name[96] = {};
        std::swprintf(name, 96, L"%ls_%lu_%llu",
                      prefix,
                      static_cast<unsigned long>(GetCurrentProcessId()),
                      static_cast<unsigned long long>(GetTickCount64()));
        dir = base / name;
        fs::create_directories(dir, ec);
    }
    ~ScopedTempDir() {
        if (!dir.empty()) {
            std::error_code ec;
            fs::remove_all(dir, ec);
        }
    }
    ScopedTempDir(const ScopedTempDir&) = delete;
    ScopedTempDir& operator=(const ScopedTempDir&) = delete;
};

std::wstring ResolveSystemTarExe() {
    wchar_t sysDir[MAX_PATH] = {};
    const UINT n = GetSystemDirectoryW(sysDir, MAX_PATH);
    if (n > 0 && n < MAX_PATH) {
        const fs::path p = fs::path(std::wstring(sysDir, n)) / L"tar.exe";
        std::error_code ec;
        if (fs::exists(p, ec)) return p.wstring();
    }
    return L"tar.exe";
}

bool RunTarProcess(const std::wstring& args, S3CancelToken* cancelToken, std::string& outErr) {
    if (cancelToken && cancelToken->IsCancelled()) {
        outErr = "已取消";
        return false;
    }
    const std::wstring tarExe = ResolveSystemTarExe();
    std::wstring cmdLine = L"\"" + tarExe + L"\" " + args;
    std::vector<wchar_t> cmdBuf(cmdLine.begin(), cmdLine.end());
    cmdBuf.push_back(L'\0');

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    PROCESS_INFORMATION pi{};

    if (!CreateProcessW(nullptr, cmdBuf.data(), nullptr, nullptr, FALSE,
                        CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) {
        outErr = "启动系统 tar.exe 失败";
        return false;
    }

    bool cancelled = false;
    while (true) {
        const DWORD waitRes = WaitForSingleObject(pi.hProcess, 35);
        if (waitRes == WAIT_OBJECT_0) break;
        if (cancelToken && cancelToken->IsCancelled()) {
            TerminateProcess(pi.hProcess, 1);
            WaitForSingleObject(pi.hProcess, 500);
            cancelled = true;
            break;
        }
    }
    DWORD exitCode = 1;
    GetExitCodeProcess(pi.hProcess, &exitCode);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);

    if (cancelled) {
        outErr = "已取消";
        return false;
    }
    if (exitCode != 0) {
        outErr = "tar 压缩/解压失败 (退出码 " + std::to_string(exitCode) + ")";
        return false;
    }
    return true;
}

bool CompressStageToTarGz(const fs::path& stageDir, const fs::path& outArchive,
                          S3CancelToken* cancelToken, std::string& outErr) {
    std::error_code ec;
    fs::create_directories(stageDir / L"files", ec);
    const std::wstring args =
        L"--format pax -czf \"" + outArchive.wstring() + L"\" -C \"" + stageDir.wstring() + L"\" manifest.json files";
    return RunTarProcess(args, cancelToken, outErr);
}

bool ExtractTarGzToDir(const fs::path& srcArchive, const fs::path& dstDir,
                       S3CancelToken* cancelToken, std::string& outErr) {
    std::error_code ec;
    fs::create_directories(dstDir, ec);
    const std::wstring args =
        L"-xzf \"" + srcArchive.wstring() + L"\" --no-same-owner --no-same-permissions -C \"" + dstDir.wstring() + L"\"";
    return RunTarProcess(args, cancelToken, outErr);
}

std::string FormatMbProgress(uint64_t doneBytes, uint64_t totalBytes) {
    char buf[64] = {};
    const double doneMb = static_cast<double>(doneBytes) / (1024.0 * 1024.0);
    if (totalBytes > 0) {
        const double totMb = static_cast<double>(totalBytes) / (1024.0 * 1024.0);
        const int pct = std::clamp(static_cast<int>((doneBytes * 100ULL) / totalBytes), 0, 100);
        std::snprintf(buf, sizeof(buf), "%.1f / %.1f MB (%d%%)", doneMb, totMb, pct);
    } else {
        std::snprintf(buf, sizeof(buf), "%.1f MB", doneMb);
    }
    return buf;
}

bool DownloadAndExtractSlot(const S3Client& client,
                            const CloudSlotInfo& slot,
                            const fs::path& extractDir,
                            const ProgressCallback& progress,
                            S3CancelToken* cancelToken,
                            std::string& outErr) {
    const fs::path cacheDir = fs::path(GetLocalS3Dir()) / L"s3_cache";
    std::error_code ec;
    fs::create_directories(cacheDir, ec);

    const std::string cacheStem = !slot.packageSha256.empty()
                                      ? slot.packageSha256
                                      : Sha256Hex(slot.packageKey + "|" + slot.updatedAt);
    const fs::path cachedPkg = cacheDir / ReaperBridge::Utf8ToWide(cacheStem + ".tar.gz");

    bool cacheHit = false;
    if (!slot.packageSha256.empty() && fs::exists(cachedPkg, ec)) {
        std::string localSha;
        if (Sha256File(cachedPkg.wstring(), localSha) && localSha == slot.packageSha256) {
            cacheHit = true;
        }
    }

    if (!cacheHit) {
        if (progress) progress(0, 1, "下载云端压缩包...");
        const S3Response dl = client.DownloadToFile(
            slot.packageKey,
            cachedPkg.wstring(),
            [&](uint64_t done, uint64_t total) {
                if (progress) progress(0, 1, "下载压缩包 " + FormatMbProgress(done, total));
            });
        if (!dl.ok) {
            outErr = dl.cancelled ? "已取消" : ("下载压缩包失败: " + dl.error);
            return false;
        }
        if (!slot.packageSha256.empty()) {
            std::string gotSha;
            if (!Sha256File(cachedPkg.wstring(), gotSha) || gotSha != slot.packageSha256) {
                fs::remove(cachedPkg, ec);
                outErr = "压缩包 SHA-256 校验失败";
                return false;
            }
        }
        PruneLocalPackageCache(cacheDir, 4);
    }

    if (progress) progress(0, 1, "解压云端配置包...");
    return ExtractTarGzToDir(cachedPkg, extractDir, cancelToken, outErr);
}

void PruneRemotePackages(const S3Client& client,
                         const RemoteIndex& index,
                         S3CancelToken* cancelToken,
                         int& outPrunedPackages) {
    outPrunedPackages = 0;
    std::unordered_set<std::string> keptKeys;
    if (index.hasMerged && !index.merged.packageKey.empty()) {
        keptKeys.insert(index.merged.packageKey);
    }
    for (const auto& kv : index.platforms) {
        for (const auto& s : kv.second) {
            if (!s.packageKey.empty()) keptKeys.insert(s.packageKey);
        }
    }

    // 1. 删除超出保留份数的旧压缩包
    std::vector<std::string> pkgKeys;
    if (client.ListObjectKeys("packages/", pkgKeys)) {
        for (const auto& k : pkgKeys) {
            if (cancelToken && cancelToken->IsCancelled()) return;
            if (keptKeys.count(k) == 0) {
                if (client.RemoveObject(k).ok) ++outPrunedPackages;
            }
        }
    }

    // 2. 顺带清理早期散文件版本遗留的 snapshots/ 与 blobs/（如有）
    for (const char* legacyPrefix : {"snapshots/", "blobs/"}) {
        if (cancelToken && cancelToken->IsCancelled()) return;
        std::vector<std::string> oldKeys;
        if (client.ListObjectKeys(legacyPrefix, oldKeys)) {
            const size_t limit = (std::min)(oldKeys.size(), static_cast<size_t>(256));
            for (size_t i = 0; i < limit; ++i) {
                if (cancelToken && cancelToken->IsCancelled()) return;
                client.RemoveObject(oldKeys[i]);
            }
        }
    }
}

std::map<std::string, LocalBaselineEntry> LoadLocalBaseline(const fs::path& stateFile) {
    std::map<std::string, LocalBaselineEntry> out;
    std::string raw;
    if (!ReadFileShared(stateFile, raw)) return out;
    JsonCursor c(raw);
    if (!c.Consume('{')) return out;
    if (c.Consume('}')) return out;
    while (true) {
        std::string key;
        if (!c.ParseString(key) || !c.Consume(':')) break;
        if (key == "files") {
            if (!c.Consume('{')) break;
            if (!c.Consume('}')) {
                while (true) {
                    std::string fpath;
                    if (!c.ParseString(fpath) || !c.Consume(':') || !c.Consume('{')) break;
                    LocalBaselineEntry be;
                    if (!c.Consume('}')) {
                        while (true) {
                            std::string fk;
                            if (!c.ParseString(fk) || !c.Consume(':')) break;
                            if (fk == "localDiskSha") c.ParseString(be.localDiskSha);
                            else if (fk == "remoteCanonSha") c.ParseString(be.remoteCanonSha);
                            else if (fk == "mtime") c.ParseInt64(be.mtime);
                            else c.SkipValue();
                            if (c.Consume(',')) continue;
                            c.Consume('}');
                            break;
                        }
                    }
                    out[std::move(fpath)] = std::move(be);
                    if (c.Consume(',')) continue;
                    c.Consume('}');
                    break;
                }
            }
        } else {
            if (!c.SkipValue()) break;
        }
        if (c.Consume(',')) continue;
        break;
    }
    return out;
}

void SaveLocalBaseline(const fs::path& stateFile, const std::map<std::string, LocalBaselineEntry>& base) {
    std::ostringstream os;
    os << "{\n  \"files\": {\n";
    size_t idx = 0;
    for (const auto& [path, be] : base) {
        os << "    " << JsonEscape(path) << ": {"
           << "\"localDiskSha\": " << JsonEscape(be.localDiskSha) << ", "
           << "\"remoteCanonSha\": " << JsonEscape(be.remoteCanonSha) << ", "
           << "\"mtime\": " << be.mtime << "}";
        if (++idx < base.size()) os << ",";
        os << "\n";
    }
    os << "  }\n}\n";
    WriteFileAtomic(stateFile, os.str());
}

// ============================================================================
// 文件分类与排除规则（自动过滤 OS 二进制、硬件缓存、授权文件）
// ============================================================================
struct FileClass {
    bool included = false;
    std::string category;
    std::string kind = "raw"; // "raw", "reaper_ini", "reaper_kb", "reaper_mouse", "rmf_ini", "path_ini", "extstate_ini"
};

FileClass ClassifyRelativePath(const std::string& relForward, const SyncScope& scope) {
    FileClass fc;
    if (relForward.empty()) return fc;
    const std::string lo = ToLowerAscii(relForward);

    // 1. 强排除目录与敏感/本机二进制文件
    const size_t slash = lo.find('/');
    const std::string topDir = (slash != std::string::npos) ? lo.substr(0, slash) : std::string();
    const std::string baseName = (slash != std::string::npos) ? lo.substr(lo.rfind('/') + 1) : lo;

    if (topDir == "userplugins" || topDir == "metadatacaches" || topDir == "queuedrenders" ||
        topDir == "rmf-backups" || topDir == "configurations" || topDir == "reawebapi" ||
        topDir == ".git" || topDir == "__pycache__") {
        return fc;
    }
    if (topDir == "reapack" && (lo.rfind("reapack/cache/", 0) == 0 || StartsWithCI(baseName, "registry.db"))) {
        return fc;
    }
    if (baseName == ".ds_store" || baseName == "thumbs.db" || baseName == "backup-manifest.txt" ||
        baseName == "reaper-license.rk" || baseName == "reaper-reginfo2.ini" ||
        baseName == "reaper-midihw.ini" || baseName == "reaper-recentfx.ini" ||
        baseName == "reaper-install.ini" || baseName == "reaper-install-rev.txt" ||
        baseName == "reaper-wndpos.ini" || baseName == "reaper-jsfx.ini" ||
        baseName == "reapermodframework.log" || baseName == "reapermodframework.health.json") {
        return fc;
    }
    if (StartsWithCI(baseName, "reaper-vstplugins") || StartsWithCI(baseName, "reaper-vstshells") ||
        StartsWithCI(baseName, "reaper-auplugins") || StartsWithCI(baseName, "reaper-clap") ||
        StartsWithCI(baseName, "reaper-dxplugins") || StartsWithCI(baseName, "reaper-lv2plugins")) {
        return fc;
    }
    if (EndsWithCI(baseName, ".tmp") || EndsWithCI(baseName, ".bak") || EndsWithCI(baseName, ".rpp-bak") ||
        EndsWithCI(baseName, ".rmfs3tmp") || EndsWithCI(baseName, ".dll") || EndsWithCI(baseName, ".dylib") ||
        EndsWithCI(baseName, ".so") || EndsWithCI(baseName, ".exe") || EndsWithCI(baseName, ".pdb") ||
        EndsWithCI(baseName, ".db") || EndsWithCI(baseName, ".sqlite") || EndsWithCI(baseName, ".wal") ||
        EndsWithCI(baseName, ".shm") || EndsWithCI(baseName, ".lock") || EndsWithCI(baseName, ".reaperconfigzip")) {
        return fc;
    }

    // 2. 分类归属
    if (topDir.empty()) {
        if (lo == "reaper.ini") {
            fc = {scope.core, "core", "reaper_ini"};
        } else if (lo == "reaper-menu.ini" || lo == "reaper-screensets.ini" ||
                   lo == "reaper-themeconfig.ini" || lo == "reaper-fxtags.ini" ||
                   lo == "reaper-pinstates.ini" || lo == "reaper-startup.jpg" || lo == "reaper-startup.png") {
            fc = {scope.core, "core", "raw"};
        } else if (lo == "reaper-kb.ini") {
            fc = {scope.keymaps, "keymaps", "reaper_kb"};
        } else if (lo == "reaper-mouse.ini") {
            fc = {scope.keymaps, "keymaps", "reaper_mouse"};
        } else if (lo == "reapermodframework.ini") {
            fc = {scope.extensions, "extensions", "rmf_ini"};
        } else if (lo == "reaper-extstate.ini") {
            fc = {scope.extensions, "extensions", "extstate_ini"};
        } else if (lo == "s&m.ini" || lo == "reapack.ini") {
            fc = {scope.extensions, "extensions", "path_ini"};
        } else if (lo == "rmf_expressionmaps.txt" || lo == "s&m_cyclactions.ini" ||
                   lo == "br.ini" || lo == "sws-autocoloricon.ini") {
            fc = {scope.extensions, "extensions", "raw"};
        }
        return fc;
    }

    if (topDir == "langpack" || topDir == "osc") {
        fc = {scope.core, "core", "raw"};
    } else if (topDir == "keymaps") {
        fc = {scope.keymaps, "keymaps", EndsWithCI(baseName, ".reaperkeymap") ? "reaper_kb" : "raw"};
    } else if (topDir == "mousemaps") {
        fc = {scope.keymaps, "keymaps", EndsWithCI(baseName, ".reapermousemap") ? "reaper_mouse" : "raw"};
    } else if (topDir == "reapack" || topDir == "reaimgui") {
        fc = {scope.extensions, "extensions", "raw"};
    } else if (topDir == "scripts" || topDir == "effects" || topDir == "midinotenames") {
        fc = {scope.scripts, "scripts", "raw"};
    } else if (topDir == "data") {
        // Data/ 中常含数千个采样/音箱模型/图标包，仅同步轻量音阶、律动、音色表等配置文本
        if (EndsWithCI(baseName, ".txt") || EndsWithCI(baseName, ".ini") ||
            EndsWithCI(baseName, ".reabank") || EndsWithCI(baseName, ".reaperscale") ||
            EndsWithCI(baseName, ".rgt") || EndsWithCI(baseName, ".mid")) {
            fc = {scope.scripts, "scripts", "raw"};
        }
    } else if (topDir == "fxchains" || topDir == "tracktemplates" || topDir == "projecttemplates" ||
               topDir == "presets" || topDir == "automationitems") {
        fc = {scope.templates, "templates", "raw"};
    } else if (topDir == "colorthemes" || topDir == "cursors") {
        fc = {scope.themes, "themes", "raw"};
    }
    return fc;
}

// ============================================================================
// 跨平台路径占位符归一化与本地化（Windows <-> macOS）
// ============================================================================
std::string NormalizeSlashes(std::string s, char slash) {
    const char other = (slash == '/') ? '\\' : '/';
    std::replace(s.begin(), s.end(), other, slash);
    while (s.size() > 3 && s.back() == slash) s.pop_back();
    return s;
}

std::string ReplacePathTokenPrefix(const std::string& text,
                                   const std::string& prefix,
                                   const std::string& placeholder,
                                   bool caseInsensitive,
                                   bool toForwardSlash) {
    if (prefix.empty() || text.size() < prefix.size()) return text;
    std::string out;
    out.reserve(text.size());
    size_t pos = 0;
    while (pos < text.size()) {
        bool match = false;
        if (pos + prefix.size() <= text.size()) {
            match = true;
            for (size_t k = 0; k < prefix.size(); ++k) {
                char a = text[pos + k];
                char b = prefix[k];
                if (a == '\\') a = '/';
                if (b == '\\') b = '/';
                if (caseInsensitive) {
                    a = static_cast<char>(std::tolower(static_cast<unsigned char>(a)));
                    b = static_cast<char>(std::tolower(static_cast<unsigned char>(b)));
                }
                if (a != b) {
                    match = false;
                    break;
                }
            }
            if (match && pos + prefix.size() < text.size()) {
                const char next = text[pos + prefix.size()];
                if (next != '/' && next != '\\' && next != '"' && next != '\'' &&
                    next != '\r' && next != '\n' && next != ';' && !std::isspace(static_cast<unsigned char>(next))) {
                    match = false;
                }
            }
        }
        if (match) {
            out += placeholder;
            pos += prefix.size();
            // 顺带将后续同一路径片段内的分隔符归一化
            while (pos < text.size()) {
                const char ch = text[pos];
                if (ch == '"' || ch == '\'' || ch == '\r' || ch == '\n' || ch == ';' || ch == '|') break;
                if (toForwardSlash && ch == '\\') out.push_back('/');
                else if (!toForwardSlash && ch == '/') out.push_back('\\');
                else out.push_back(ch);
                ++pos;
            }
        } else {
            out.push_back(text[pos++]);
        }
    }
    return out;
}

std::string CanonicalizePathsInValue(const std::string& val,
                                     const std::string& resDirUtf8,
                                     const std::string& homeDirUtf8,
                                     const std::vector<PathMapRule>& rules) {
    if (val.empty()) return val;
    std::string cur = val;

    // 1. 自定义映射规则按前缀长度降序优先替换
    std::vector<PathMapRule> sortedRules = rules;
    std::sort(sortedRules.begin(), sortedRules.end(), [](const PathMapRule& a, const PathMapRule& b) {
        return a.winPrefix.size() > b.winPrefix.size();
    });
    for (const auto& r : sortedRules) {
        if (!r.alias.empty() && !r.winPrefix.empty()) {
            cur = ReplacePathTokenPrefix(cur, NormalizeSlashes(r.winPrefix, '/'), "${MAP:" + r.alias + "}", true, true);
        }
    }

    // 2. REAPER 资源目录（含本机与常见跨机 Windows/macOS 资源路径兜底）
    if (!resDirUtf8.empty()) {
        cur = ReplacePathTokenPrefix(cur, NormalizeSlashes(resDirUtf8, '/'), "${REAPER_RES}", true, true);
    }

    // 3. 用户主目录
    if (!homeDirUtf8.empty()) {
        cur = ReplacePathTokenPrefix(cur, NormalizeSlashes(homeDirUtf8, '/'), "${HOME}", true, true);
    }

    return cur;
}

std::string MaterializePathsInValue(const std::string& val,
                                    const std::string& resDirUtf8,
                                    const std::string& homeDirUtf8,
                                    const std::vector<PathMapRule>& rules) {
    if (val.empty()) return val;
    std::string cur = val;
    const std::string resWin = NormalizeSlashes(resDirUtf8, '\\');
    const std::string homeWin = NormalizeSlashes(homeDirUtf8, '\\');

    // 先处理占位符到 Windows 本地路径
    cur = ReplacePathTokenPrefix(cur, "${REAPER_RES}", resWin, false, false);
    cur = ReplacePathTokenPrefix(cur, "${HOME}", homeWin, false, false);
    for (const auto& r : rules) {
        if (!r.alias.empty() && !r.winPrefix.empty()) {
            cur = ReplacePathTokenPrefix(cur, "${MAP:" + r.alias + "}", NormalizeSlashes(r.winPrefix, '\\'), false, false);
        }
        // 若远端来自 macOS 未经别名替换的原生路径，也兜底映射回 Windows 前缀
        if (!r.macPrefix.empty() && !r.winPrefix.empty()) {
            cur = ReplacePathTokenPrefix(cur, NormalizeSlashes(r.macPrefix, '/'), NormalizeSlashes(r.winPrefix, '\\'), false, false);
        }
    }

    // 兜底处理未归一化的 macOS 默认资源路径 /Users/<name>/Library/Application Support/REAPER
    const std::string macMarker = "/Library/Application Support/REAPER";
    const size_t mp = cur.find(macMarker);
    if (mp != std::string::npos) {
        const size_t uPos = cur.rfind("/Users/", mp);
        if (uPos != std::string::npos && uPos < mp) {
            const std::string macRes = cur.substr(uPos, (mp + macMarker.size()) - uPos);
            cur = ReplacePathTokenPrefix(cur, macRes, resWin, false, false);
        }
    }

    return cur;
}

// ============================================================================
// reaper.ini 本机硬件/窗口键过滤与跨平台安全合并
// ============================================================================
bool IsMachineLocalReaperIniSection(const std::string& secLower) {
    return secLower == "audioconfig" || secLower == "mididevcache" ||
           secLower == "recent" || secLower == "reaper_explorer_favs";
}

bool IsMachineLocalReaperIniKey(const std::string& keyLower) {
    static constexpr const char* kExact[] = {
        "lastcwd", "lastprojuiref", "lastrenderpath", "lastmenusetdir", "altpeakspath",
        "lastscript", "wnd_x", "wnd_y", "wnd_w", "wnd_h",
        "main_x", "main_y", "main_w", "main_h",
        "mixer_x", "mixer_y", "mixer_w", "mixer_h",
        "midiedit_x", "midiedit_y", "midiedit_w", "midiedit_h",
        "fxadd_x", "fxadd_y", "fxadd_w", "fxadd_h",
        "verchk", "verchk_last",
    };
    for (const char* k : kExact) {
        if (keyLower == k) return true;
    }
    static constexpr const char* kPrefixes[] = {
        "audiodev", "asio_", "wasapi_", "coreaudio_", "waveout_", "ks_", "alsa_", "jack_",
        "midiins", "midiouts", "mididev", "vstpath", "vst3path", "clap_path", "lv2_path",
        "aupath", "dxpath", "reaper_install", "has_vst",
    };
    for (const char* p : kPrefixes) {
        if (StartsWithCI(keyLower, p)) return true;
    }
    if (StartsWithCI(keyLower, "recent") && keyLower.size() > 6 &&
        std::isdigit(static_cast<unsigned char>(keyLower[6]))) {
        return true;
    }
    return false;
}

std::vector<std::string> SplitLinesNormalized(const std::string& raw) {
    std::vector<std::string> lines;
    size_t pos = 0;
    while (pos <= raw.size()) {
        const size_t nl = raw.find('\n', pos);
        std::string line = (nl == std::string::npos) ? raw.substr(pos) : raw.substr(pos, nl - pos);
        if (!line.empty() && line.back() == '\r') line.pop_back();
        lines.push_back(std::move(line));
        if (nl == std::string::npos) break;
        pos = nl + 1;
    }
    if (!lines.empty() && lines.back().empty()) lines.pop_back();
    return lines;
}

std::string CanonicalizeReaperIni(const std::string& raw,
                                  const std::string& resDirUtf8,
                                  const std::string& homeDirUtf8,
                                  const SyncProfile& profile) {
    const auto lines = SplitLinesNormalized(raw);
    std::ostringstream os;
    std::string curSecLower;
    bool skipSection = false;

    for (const auto& line : lines) {
        const std::string t = Trim(line);
        if (!t.empty() && t.front() == '[' && t.back() == ']') {
            curSecLower = ToLowerAscii(Trim(t.substr(1, t.size() - 2)));
            skipSection = IsMachineLocalReaperIniSection(curSecLower);
            if (!skipSection) os << line << "\n";
            continue;
        }
        if (skipSection) continue;
        const size_t eq = line.find('=');
        if (eq == std::string::npos) {
            os << line << "\n";
            continue;
        }
        const std::string key = line.substr(0, eq);
        const std::string keyLo = ToLowerAscii(Trim(key));
        if (IsMachineLocalReaperIniKey(keyLo)) continue;

        std::string val = line.substr(eq + 1);
        if (profile.adaptPaths) {
            val = CanonicalizePathsInValue(val, resDirUtf8, homeDirUtf8, profile.pathRules);
        }
        os << key << "=" << val << "\n";
    }
    return os.str();
}

std::string MaterializeAndMergeReaperIni(const std::string& remoteCanon,
                                         const std::string& localExisting,
                                         const std::string& resDirUtf8,
                                         const std::string& homeDirUtf8,
                                         const SyncProfile& profile) {
    // 1. 解析远端规范 INI 为 [section -> ordered (key, materializedVal)]
    struct SecData {
        std::string originalName;
        std::vector<std::pair<std::string, std::string>> entries;
        std::unordered_map<std::string, size_t> keyIdx;
    };
    std::vector<SecData> remoteSecs;
    std::unordered_map<std::string, size_t> remoteSecIdx;
    auto getRemoteSec = [&](const std::string& name) -> SecData& {
        const std::string lo = ToLowerAscii(name);
        if (auto it = remoteSecIdx.find(lo); it != remoteSecIdx.end()) {
            return remoteSecs[it->second];
        }
        remoteSecIdx[lo] = remoteSecs.size();
        remoteSecs.push_back(SecData{name, {}, {}});
        return remoteSecs.back();
    };

    std::string curSec = "REAPER";
    for (const auto& line : SplitLinesNormalized(remoteCanon)) {
        const std::string t = Trim(line);
        if (t.empty() || t.front() == ';' || t.front() == '#') continue;
        if (t.front() == '[' && t.back() == ']') {
            curSec = Trim(t.substr(1, t.size() - 2));
            (void)getRemoteSec(curSec);
            continue;
        }
        const size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        const std::string key = Trim(line.substr(0, eq));
        const std::string keyLo = ToLowerAscii(key);
        if (IsMachineLocalReaperIniSection(ToLowerAscii(curSec)) || IsMachineLocalReaperIniKey(keyLo)) continue;
        std::string val = line.substr(eq + 1);
        if (profile.adaptPaths) {
            val = MaterializePathsInValue(val, resDirUtf8, homeDirUtf8, profile.pathRules);
        }
        auto& sec = getRemoteSec(curSec);
        if (auto it = sec.keyIdx.find(keyLo); it != sec.keyIdx.end()) {
            sec.entries[it->second].second = std::move(val);
        } else {
            sec.keyIdx[keyLo] = sec.entries.size();
            sec.entries.emplace_back(key, std::move(val));
        }
    }

    if (localExisting.empty()) {
        std::ostringstream os;
        for (const auto& sec : remoteSecs) {
            os << "[" << sec.originalName << "]\r\n";
            for (const auto& [k, v] : sec.entries) {
                os << k << "=" << v << "\r\n";
            }
            os << "\r\n";
        }
        return os.str();
    }

    // 2. 合并到本地 reaper.ini：保留全部本机硬件/窗口/路径键，覆盖同步键并追加远端新增键
    std::ostringstream out;
    std::unordered_set<std::string> visitedSecs;
    std::unordered_map<std::string, std::unordered_set<std::string>> writtenKeysBySec;
    std::string activeSecLo;

    auto flushRemainingRemoteKeysForSec = [&](const std::string& secLo) {
        if (secLo.empty()) return;
        auto sit = remoteSecIdx.find(secLo);
        if (sit == remoteSecIdx.end()) return;
        const auto& sec = remoteSecs[sit->second];
        const auto& written = writtenKeysBySec[secLo];
        for (const auto& [k, v] : sec.entries) {
            if (written.count(ToLowerAscii(k)) == 0) {
                out << k << "=" << v << "\r\n";
            }
        }
    };

    for (const auto& line : SplitLinesNormalized(localExisting)) {
        const std::string t = Trim(line);
        if (!t.empty() && t.front() == '[' && t.back() == ']') {
            flushRemainingRemoteKeysForSec(activeSecLo);
            activeSecLo = ToLowerAscii(Trim(t.substr(1, t.size() - 2)));
            visitedSecs.insert(activeSecLo);
            out << line << "\r\n";
            continue;
        }
        const size_t eq = line.find('=');
        if (eq == std::string::npos || activeSecLo.empty() || IsMachineLocalReaperIniSection(activeSecLo)) {
            out << line << "\r\n";
            continue;
        }
        const std::string key = line.substr(0, eq);
        const std::string keyLo = ToLowerAscii(Trim(key));
        if (IsMachineLocalReaperIniKey(keyLo)) {
            out << line << "\r\n";
            continue;
        }
        auto sit = remoteSecIdx.find(activeSecLo);
        if (sit != remoteSecIdx.end()) {
            const auto& sec = remoteSecs[sit->second];
            if (auto kit = sec.keyIdx.find(keyLo); kit != sec.keyIdx.end()) {
                out << key << "=" << sec.entries[kit->second].second << "\r\n";
                writtenKeysBySec[activeSecLo].insert(keyLo);
                continue;
            }
        }
        out << line << "\r\n";
    }
    flushRemainingRemoteKeysForSec(activeSecLo);

    // 追加本地原本没有的远端 Section
    for (const auto& sec : remoteSecs) {
        const std::string lo = ToLowerAscii(sec.originalName);
        if (visitedSecs.count(lo) > 0 || sec.entries.empty()) continue;
        out << "\r\n[" << sec.originalName << "]\r\n";
        for (const auto& [k, v] : sec.entries) {
            out << k << "=" << v << "\r\n";
        }
    }
    return out.str();
}

std::string CanonicalizeGenericPathText(const std::string& raw,
                                        const std::string& resDirUtf8,
                                        const std::string& homeDirUtf8,
                                        const SyncProfile& profile,
                                        bool isRmfIni) {
    std::ostringstream os;
    for (const auto& line : SplitLinesNormalized(raw)) {
        if (isRmfIni) {
            const size_t eq = line.find('=');
            if (eq != std::string::npos) {
                const std::string k = ToLowerAscii(Trim(line.substr(0, eq)));
                if (StartsWithCI(k, "s3_") || k == "score_last_dir") continue; // 不上传 S3 本机配置或本机上次打开目录
            }
        }
        if (profile.adaptPaths) {
            os << CanonicalizePathsInValue(line, resDirUtf8, homeDirUtf8, profile.pathRules) << "\n";
        } else {
            os << line << "\n";
        }
    }
    return os.str();
}

std::string MaterializeGenericPathText(const std::string& remoteCanon,
                                       const std::string& resDirUtf8,
                                       const std::string& homeDirUtf8,
                                       const SyncProfile& profile) {
    std::ostringstream os;
    for (const auto& line : SplitLinesNormalized(remoteCanon)) {
        if (profile.adaptPaths) {
            os << MaterializePathsInValue(line, resDirUtf8, homeDirUtf8, profile.pathRules) << "\r\n";
        } else {
            os << line << "\r\n";
        }
    }
    return os.str();
}

// ============================================================================
// 跨平台快捷键 (reaper-kb.ini) 与鼠标修饰键 (reaper-mouse.ini) 自适应引擎
// ============================================================================
std::string CanonicalizeReaperKb(const std::string& raw) {
    std::ostringstream os;
    for (std::string line : SplitLinesNormalized(raw)) {
        // 统一 SCR 行脚本相对路径分隔符为 '/'，确保 Windows 与 macOS 直接识别
        if (StartsWithCI(line, "SCR ")) {
            const size_t lastQ = line.rfind('"');
            if (lastQ != std::string::npos && lastQ > 0) {
                const size_t prevQ = line.rfind('"', lastQ - 1);
                if (prevQ != std::string::npos) {
                    for (size_t k = prevQ + 1; k < lastQ; ++k) {
                        if (line[k] == '\\') line[k] = '/';
                    }
                }
            }
        }
        os << line << "\n";
    }
    return os.str();
}

std::string MaterializeReaperKbForWindows(const std::string& remoteCanon,
                                          const std::string& sourceOs,
                                          const SyncProfile& profile) {
    const bool fromMac = (ToLowerAscii(sourceOs) == "macos" || ToLowerAscii(sourceOs) == "darwin");
    const auto lines = SplitLinesNormalized(remoteCanon);

    // 预收集已占用的 (section, flags, key)，避免重映射冲突
    std::set<std::tuple<int, int, int>> occupied;
    auto parseKeyLine = [](const std::string& line, int& flags, int& key, std::string& cmd, int& sec, std::string& rest) -> bool {
        if (!StartsWithCI(line, "KEY ")) return false;
        std::istringstream iss(line.substr(4));
        if (!(iss >> flags >> key >> cmd >> sec)) return false;
        std::getline(iss, rest);
        return true;
    };

    for (const auto& line : lines) {
        int fl = 0, ky = 0, sc = 0;
        std::string cmd, rest;
        if (parseKeyLine(line, fl, ky, cmd, sc, rest)) {
            occupied.emplace(sc, fl, ky);
        }
    }

    std::ostringstream os;
    for (const auto& line : lines) {
        if (!fromMac || profile.shortcutPolicy == ShortcutPolicy::PreserveVerbatim) {
            os << line << "\r\n";
            continue;
        }
        int fl = 0, ky = 0, sc = 0;
        std::string cmd, rest;
        if (!parseKeyLine(line, fl, ky, cmd, sc, rest)) {
            os << line << "\r\n";
            continue;
        }

        int newFl = fl;
        if (profile.shortcutPolicy == ShortcutPolicy::PhysicalPosition) {
            // 物理键位对齐：macOS Ctrl(32) <-> Windows Ctrl(8)，macOS Cmd(8) <-> Windows Win(32)
            const bool has8 = (fl & 8) != 0;
            const bool has32 = (fl & 32) != 0;
            newFl &= ~(8 | 32);
            if (has8) newFl |= 32;
            if (has32) newFl |= 8;
        } else if (profile.shortcutPolicy == ShortcutPolicy::LogicalPrimary) {
            // 逻辑主键对齐：macOS Cmd(8) 直接对应 Windows Ctrl(8)；
            // 若远端使用了 macOS Ctrl(32)（在 Windows 上为系统 Win 键易被拦截），若目标空槽则重映射到 Ctrl+Alt(8|16)
            if ((fl & 32) != 0 && cmd != "0") {
                const int cand = (fl & ~32) | 8 | 16;
                if (occupied.count({sc, cand, ky}) == 0) {
                    newFl = cand;
                    occupied.emplace(sc, newFl, ky);
                }
            }
        }
        os << "KEY " << newFl << " " << ky << " " << cmd << " " << sc << rest << "\r\n";
    }
    return os.str();
}

std::string CanonicalizeReaperMouse(const std::string& raw) {
    std::ostringstream os;
    for (const auto& line : SplitLinesNormalized(raw)) {
        os << line << "\n";
    }
    return os.str();
}

std::string MaterializeReaperMouseForWindows(const std::string& remoteCanon,
                                             const std::string& sourceOs,
                                             const SyncProfile& profile) {
    const bool fromMac = (ToLowerAscii(sourceOs) == "macos" || ToLowerAscii(sourceOs) == "darwin");
    const auto lines = SplitLinesNormalized(remoteCanon);
    if (!fromMac || profile.shortcutPolicy == ShortcutPolicy::PreserveVerbatim) {
        std::ostringstream os;
        for (const auto& l : lines) os << l << "\r\n";
        return os.str();
    }

    // reaper-mouse.ini 修饰位: bit0(1)=Shift, bit1(2)=Ctrl(Win)/Cmd(mac), bit2(4)=Alt/Opt, bit3(8)=Win/Ctrl(mac)
    std::unordered_map<std::string, std::unordered_set<int>> occupiedBySec;
    {
        std::string curSec;
        for (const auto& line : lines) {
            const std::string t = Trim(line);
            if (!t.empty() && t.front() == '[' && t.back() == ']') {
                curSec = ToLowerAscii(Trim(t.substr(1, t.size() - 2)));
                continue;
            }
            if (StartsWithCI(line, "mm_")) {
                const size_t eq = line.find('=');
                if (eq != std::string::npos) {
                    const int mask = std::atoi(line.c_str() + 3);
                    if (mask >= 0 && mask <= 15) occupiedBySec[curSec].insert(mask);
                }
            }
        }
    }

    std::ostringstream os;
    std::string curSec;
    for (const auto& line : lines) {
        const std::string t = Trim(line);
        if (!t.empty() && t.front() == '[' && t.back() == ']') {
            curSec = ToLowerAscii(Trim(t.substr(1, t.size() - 2)));
            os << line << "\r\n";
            continue;
        }
        if (StartsWithCI(line, "mm_")) {
            const size_t eq = line.find('=');
            if (eq != std::string::npos) {
                const int mask = std::atoi(line.c_str() + 3);
                if (mask >= 0 && mask <= 15) {
                    int newMask = mask;
                    if (profile.shortcutPolicy == ShortcutPolicy::PhysicalPosition) {
                        const bool has2 = (mask & 2) != 0;
                        const bool has8 = (mask & 8) != 0;
                        newMask &= ~(2 | 8);
                        if (has2) newMask |= 8;
                        if (has8) newMask |= 2;
                    } else if (profile.shortcutPolicy == ShortcutPolicy::LogicalPrimary) {
                        // macOS Ctrl(8) 在 Windows 上对应 Win 键易被系统劫持，空槽时自动重映射为 Ctrl+Alt(2|4)
                        if ((mask & 8) != 0) {
                            const int cand = (mask & ~8) | 2 | 4;
                            auto& used = occupiedBySec[curSec];
                            if (used.count(cand) == 0) {
                                newMask = cand;
                                used.insert(newMask);
                            }
                        }
                    }
                    os << "mm_" << newMask << line.substr(eq) << "\r\n";
                    continue;
                }
            }
        }
        os << line << "\r\n";
    }
    return os.str();
}

std::string ToCanonicalBytes(const std::string& raw,
                             const std::string& kind,
                             const std::string& resDirUtf8,
                             const std::string& homeDirUtf8,
                             const SyncProfile& profile) {
    if (kind == "reaper_ini") return CanonicalizeReaperIni(raw, resDirUtf8, homeDirUtf8, profile);
    if (kind == "reaper_kb") return CanonicalizeReaperKb(raw);
    if (kind == "reaper_mouse") return CanonicalizeReaperMouse(raw);
    if (kind == "rmf_ini") return CanonicalizeGenericPathText(raw, resDirUtf8, homeDirUtf8, profile, true);
    if (kind == "path_ini" || kind == "extstate_ini") return CanonicalizeGenericPathText(raw, resDirUtf8, homeDirUtf8, profile, false);
    return raw;
}

std::string MaterializeBytesForWindows(const std::string& remoteCanon,
                                       const std::string& localExisting,
                                       const std::string& kind,
                                       const std::string& sourceOs,
                                       const std::string& resDirUtf8,
                                       const std::string& homeDirUtf8,
                                       const SyncProfile& profile) {
    if (kind == "reaper_ini") {
        return MaterializeAndMergeReaperIni(remoteCanon, localExisting, resDirUtf8, homeDirUtf8, profile);
    }
    if (kind == "reaper_kb") {
        return MaterializeReaperKbForWindows(remoteCanon, sourceOs, profile);
    }
    if (kind == "reaper_mouse") {
        return MaterializeReaperMouseForWindows(remoteCanon, sourceOs, profile);
    }
    if (kind == "rmf_ini" || kind == "path_ini" || kind == "extstate_ini") {
        return MaterializeGenericPathText(remoteCanon, resDirUtf8, homeDirUtf8, profile);
    }
    return remoteCanon;
}

std::wstring MakeBackupTimestampDirName() {
    SYSTEMTIME st{};
    GetLocalTime(&st);
    wchar_t buf[32] = {};
    std::swprintf(buf, 32, L"%04u%02u%02u_%02u%02u%02u",
                  st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
    return buf;
}

} // namespace

std::wstring GetLocalS3Dir() {
    wchar_t buf[32768] = {};
    const DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", buf, static_cast<DWORD>(std::size(buf)));
    fs::path base = (n > 0 && n < std::size(buf))
                        ? (fs::path(std::wstring(buf, n)) / L"ReaperModFramework")
                        : (fs::temp_directory_path() / L"ReaperModFramework");
    std::error_code ec;
    fs::create_directories(base, ec);
    return base.wstring();
}

std::string FormatPathRulesText(const std::vector<PathMapRule>& rules) {
    std::ostringstream os;
    for (size_t i = 0; i < rules.size(); ++i) {
        if (rules[i].alias.empty()) continue;
        os << rules[i].alias << "=" << rules[i].winPrefix << "|" << rules[i].macPrefix;
        if (i + 1 < rules.size()) os << "\r\n";
    }
    return os.str();
}

std::vector<PathMapRule> ParsePathRulesText(const std::string& text) {
    std::vector<PathMapRule> out;
    for (const auto& rawLine : SplitLinesNormalized(text)) {
        const std::string line = Trim(rawLine);
        if (line.empty() || line.front() == '#' || line.front() == ';') continue;
        const size_t eq = line.find('=');
        const size_t bar = (eq != std::string::npos) ? line.find('|', eq + 1) : std::string::npos;
        if (eq == std::string::npos || bar == std::string::npos) continue;
        PathMapRule r;
        r.alias = Trim(line.substr(0, eq));
        r.winPrefix = Trim(line.substr(eq + 1, bar - eq - 1));
        r.macPrefix = Trim(line.substr(bar + 1));
        if (!r.alias.empty() && (!r.winPrefix.empty() || !r.macPrefix.empty())) {
            out.push_back(std::move(r));
        }
    }
    return out;
}

SyncProfile LoadLocalSyncProfile() {
    SyncProfile p;
    const fs::path iniPath = fs::path(GetLocalS3Dir()) / L"s3_sync_local.ini";
    std::string raw;
    if (!ReadFileShared(iniPath, raw)) return p;

    std::string rulesBlob;
    for (const auto& line : SplitLinesNormalized(raw)) {
        const size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        const std::string k = Trim(line.substr(0, eq));
        const std::string v = line.substr(eq + 1);
        if (k == "endpoint") p.s3.endpoint = Trim(v);
        else if (k == "region") p.s3.region = Trim(v);
        else if (k == "bucket") p.s3.bucket = Trim(v);
        else if (k == "prefix") p.s3.prefix = Trim(v);
        else if (k == "access_key") p.s3.accessKey = Trim(v);
        else if (k == "secret_key") p.s3.secretKey = UnprotectSecretLocal(Trim(v));
        else if (k == "path_style") p.s3.pathStyle = (Trim(v) != "0");
        else if (k == "scope_core") p.scope.core = (Trim(v) != "0");
        else if (k == "scope_keymaps") p.scope.keymaps = (Trim(v) != "0");
        else if (k == "scope_extensions") p.scope.extensions = (Trim(v) != "0");
        else if (k == "scope_scripts") p.scope.scripts = (Trim(v) != "0");
        else if (k == "scope_templates") p.scope.templates = (Trim(v) != "0");
        else if (k == "scope_themes") p.scope.themes = (Trim(v) == "1");
        else if (k == "shortcut_policy") p.shortcutPolicy = static_cast<ShortcutPolicy>(std::clamp(std::atoi(v.c_str()), 0, 2));
        else if (k == "conflict_policy") p.conflictPolicy = static_cast<ConflictPolicy>(std::clamp(std::atoi(v.c_str()), 0, 2));
        else if (k == "retention_per_platform") p.retentionPerPlatform = std::clamp(std::atoi(v.c_str()), 1, 2);
        else if (k == "update_merged_on_push") p.updateMergedOnPush = (Trim(v) != "0");
        else if (k == "adapt_paths") p.adaptPaths = (Trim(v) != "0");
        else if (k == "mac_sys_guard") p.macSystemShortcutGuard = (Trim(v) != "0");
        else if (StartsWithCI(k, "path_rule_")) {
            rulesBlob += v + "\n";
        }
    }
    p.pathRules = ParsePathRulesText(rulesBlob);
    return p;
}

bool SaveLocalSyncProfile(const SyncProfile& p) {
    const fs::path iniPath = fs::path(GetLocalS3Dir()) / L"s3_sync_local.ini";
    std::ostringstream os;
    os << "# RMF S3 Sync Local Profile (Never Uploaded)\r\n";
    os << "endpoint=" << Trim(p.s3.endpoint) << "\r\n";
    os << "region=" << Trim(p.s3.region) << "\r\n";
    os << "bucket=" << Trim(p.s3.bucket) << "\r\n";
    os << "prefix=" << Trim(p.s3.prefix) << "\r\n";
    os << "access_key=" << Trim(p.s3.accessKey) << "\r\n";
    os << "secret_key=" << ProtectSecretLocal(Trim(p.s3.secretKey)) << "\r\n";
    os << "path_style=" << (p.s3.pathStyle ? 1 : 0) << "\r\n";
    os << "scope_core=" << (p.scope.core ? 1 : 0) << "\r\n";
    os << "scope_keymaps=" << (p.scope.keymaps ? 1 : 0) << "\r\n";
    os << "scope_extensions=" << (p.scope.extensions ? 1 : 0) << "\r\n";
    os << "scope_scripts=" << (p.scope.scripts ? 1 : 0) << "\r\n";
    os << "scope_templates=" << (p.scope.templates ? 1 : 0) << "\r\n";
    os << "scope_themes=" << (p.scope.themes ? 1 : 0) << "\r\n";
    os << "shortcut_policy=" << static_cast<int>(p.shortcutPolicy) << "\r\n";
    os << "conflict_policy=" << static_cast<int>(p.conflictPolicy) << "\r\n";
    os << "retention_per_platform=" << std::clamp(p.retentionPerPlatform, 1, 2) << "\r\n";
    os << "update_merged_on_push=" << (p.updateMergedOnPush ? 1 : 0) << "\r\n";
    os << "adapt_paths=" << (p.adaptPaths ? 1 : 0) << "\r\n";
    os << "mac_sys_guard=" << (p.macSystemShortcutGuard ? 1 : 0) << "\r\n";
    for (size_t i = 0; i < p.pathRules.size(); ++i) {
        if (p.pathRules[i].alias.empty()) continue;
        os << "path_rule_" << i << "=" << p.pathRules[i].alias << "="
           << p.pathRules[i].winPrefix << "|" << p.pathRules[i].macPrefix << "\r\n";
    }
    return WriteFileAtomic(iniPath, os.str());
}

CloudIndexResult FetchRemoteSlots(const SyncProfile& profile, S3CancelToken* cancelToken) {
    CloudIndexResult out;
    S3Client client(profile.s3, cancelToken);
    RemoteIndex idx;
    std::string err;
    if (!LoadRemoteIndex(client, idx, err)) {
        out.error = err;
        return out;
    }
    out.ok = true;
    out.retentionPerPlatform = std::clamp(idx.retentionPerPlatform, 1, 2);
    out.slots = BuildOrderedSlotList(idx);
    return out;
}

SyncReport ExecuteSync(const SyncProfile& profile,
                       const std::wstring& reaperResourceDir,
                       SyncMode mode,
                       const std::string& targetPackageKey,
                       const ProgressCallback& progress,
                       S3CancelToken* cancelToken) {
    SyncReport report;
    auto isCancelled = [&]() noexcept -> bool {
        return cancelToken && cancelToken->IsCancelled();
    };
    auto checkCancel = [&]() -> bool {
        if (isCancelled()) {
            report.cancelled = true;
            report.error = "已取消";
            return true;
        }
        return false;
    };

    if (reaperResourceDir.empty() || !fs::exists(reaperResourceDir)) {
        report.error = "未找到 REAPER 资源目录";
        return report;
    }

    auto notify = [&](int done, int total, const std::string& msg) {
        if (progress && !isCancelled()) progress(done, total, msg);
    };

    const int keepN = std::clamp(profile.retentionPerPlatform, 1, 2);
    const fs::path resRoot = fs::path(reaperResourceDir);
    const std::string resDirUtf8 = ReaperBridge::WideToUtf8(resRoot.wstring());
    const std::string homeDirUtf8 = GetEnvUtf8(L"USERPROFILE");
    const fs::path baselinePath = fs::path(GetLocalS3Dir()) / L"s3_sync_state.json";

    S3Client client(profile.s3, cancelToken);
    ScopedTempDir workTmp(L"rmf_s3_v3");
    const fs::path remoteExtractDir = workTmp.dir / L"remote";

    // 1. 读取远端多槽位索引 index.json
    notify(0, 1, "读取云端索引...");
    RemoteIndex remoteIndex;
    std::string idxErr;
    if (!LoadRemoteIndex(client, remoteIndex, idxErr)) {
        report.cancelled = isCancelled();
        report.error = report.cancelled ? "已取消" : idxErr;
        return report;
    }
    if (checkCancel()) return report;
    report.remoteSlots = BuildOrderedSlotList(remoteIndex);

    // 2. 确定目标槽位：双向同步固定对齐多平台合并包；预览/拉取可指向任意选中槽位
    CloudSlotInfo targetSlot;
    bool hasTargetSlot = false;
    if (mode == SyncMode::Bidirectional || targetPackageKey.empty() || targetPackageKey == "merged") {
        if (remoteIndex.hasMerged && !remoteIndex.merged.packageKey.empty()) {
            targetSlot = remoteIndex.merged;
            hasTargetSlot = true;
        }
    } else {
        for (const auto& s : report.remoteSlots) {
            if (s.packageKey == targetPackageKey) {
                targetSlot = s;
                hasTargetSlot = true;
                break;
            }
        }
        if (!hasTargetSlot && remoteIndex.hasMerged && !remoteIndex.merged.packageKey.empty()) {
            targetSlot = remoteIndex.merged;
            hasTargetSlot = true;
        }
    }

    report.targetSlotLabel = "多平台合并";
    if (hasTargetSlot) {
        if (targetSlot.slotType == "merged") report.targetSlotLabel = "多平台合并";
        else if (targetSlot.slotType == "windows") report.targetSlotLabel = (targetSlot.rankInPlatform == 0) ? "Windows 最新" : "Windows 上一份";
        else if (targetSlot.slotType == "macos") report.targetSlotLabel = (targetSlot.rankInPlatform == 0) ? "macOS 最新" : "macOS 上一份";
        else report.targetSlotLabel = targetSlot.slotType;
    }

    // 下载并解压目标压缩包（命中本地 SHA-256 缓存时零网络秒解）
    RemoteManifest targetManifest;
    bool hasRemoteManifest = false;
    if (hasTargetSlot) {
        std::string dlErr;
        if (!DownloadAndExtractSlot(client, targetSlot, remoteExtractDir, progress, cancelToken, dlErr)) {
            report.cancelled = isCancelled();
            report.error = report.cancelled ? "已取消" : dlErr;
            return report;
        }
        std::string manRaw;
        if (!ReadFileShared(remoteExtractDir / L"manifest.json", manRaw) || !ParseRemoteManifest(manRaw, targetManifest)) {
            report.error = "云端压缩包内 manifest.json 解析失败";
            return report;
        }
        hasRemoteManifest = true;
        report.remoteSourceOs = targetManifest.sourceOs;
        report.remoteUpdatedAt = targetManifest.updatedAt;
    }
    if (checkCancel()) return report;

    // 3. 流式低内存扫描本地文件（不驻留正文，仅保留轻量元数据与规范化哈希）
    notify(0, 1, "扫描本地配置...");
    struct LocalScanned {
        fs::path fullPath;
        std::string category;
        std::string kind;
        std::string diskSha;
        std::string canonSha;
        uint64_t size = 0;
        int64_t mtime = 0;
    };
    std::map<std::string, LocalScanned> localFiles;
    {
        std::error_code ec;
        int scannedCnt = 0;
        for (fs::recursive_directory_iterator it(resRoot, fs::directory_options::skip_permission_denied, ec), end;
             it != end; it.increment(ec)) {
            if (checkCancel()) return report;
            if (ec) {
                ec.clear();
                continue;
            }
            const fs::path p = it->path();
            std::error_code relEc;
            fs::path relP = fs::relative(p, resRoot, relEc);
            if (relEc) continue;
            std::string relUtf8 = ReaperBridge::WideToUtf8(relP.wstring());
            std::replace(relUtf8.begin(), relUtf8.end(), '\\', '/');

            if (it->is_directory(relEc)) {
                const std::string loRel = ToLowerAscii(relUtf8);
                const std::string topLo = loRel.substr(0, loRel.find('/'));
                if (topLo == "userplugins" || topLo == "metadatacaches" || topLo == "queuedrenders" ||
                    topLo == "rmf-backups" || topLo == "configurations" || topLo == "reawebapi" ||
                    topLo == ".git" || topLo == "__pycache__" ||
                    loRel == "reapack/cache" ||
                    loRel == "data/toolbar_icons" || loRel == "data/track_icons" || loRel == "data/amp_models" ||
                    ((topLo == "colorthemes" || topLo == "cursors") && !profile.scope.themes) ||
                    ((topLo == "scripts" || topLo == "effects" || topLo == "data" || topLo == "midinotenames") && !profile.scope.scripts) ||
                    ((topLo == "fxchains" || topLo == "tracktemplates" || topLo == "projecttemplates" ||
                      topLo == "presets" || topLo == "automationitems") && !profile.scope.templates) ||
                    ((topLo == "reapack" || topLo == "reaimgui") && !profile.scope.extensions)) {
                    it.disable_recursion_pending();
                }
                continue;
            }
            if (!it->is_regular_file(relEc)) continue;

            const FileClass fc = ClassifyRelativePath(relUtf8, profile.scope);
            if (!fc.included) continue;

            std::error_code szEc;
            const uint64_t fsz = it->file_size(szEc);
            if (szEc || fsz > kMaxSyncFileBytes) continue;
            if (StartsWithCI(relUtf8, "data/") && fsz > kMaxDataPresetBytes) continue;

            std::string raw;
            if (!ReadFileShared(p, raw)) continue;

            LocalScanned ls;
            ls.fullPath = p;
            ls.category = fc.category;
            ls.kind = fc.kind;
            ls.diskSha = Sha256Hex(raw);
            ls.mtime = FileMtimeEpoch(p);
            if (fc.kind == "raw") {
                ls.canonSha = ls.diskSha;
                ls.size = raw.size();
            } else {
                const std::string canon = ToCanonicalBytes(raw, fc.kind, resDirUtf8, homeDirUtf8, profile);
                ls.canonSha = Sha256Hex(canon);
                ls.size = canon.size();
            }
            localFiles[relUtf8] = std::move(ls);
            if ((++scannedCnt % 64) == 0) {
                notify(0, 1, "扫描本地配置 (" + std::to_string(scannedCnt) + ")...");
            }
        }
    }
    if (checkCancel()) return report;

    // 4. 结合本地基线构建三路差异计划
    auto baseline = LoadLocalBaseline(baselinePath);
    std::set<std::string> allPaths;
    for (const auto& kv : localFiles) allPaths.insert(kv.first);
    for (const auto& kv : targetManifest.files) {
        const FileClass fc = ClassifyRelativePath(kv.first, profile.scope);
        if (fc.included) allPaths.insert(kv.first);
    }

    std::vector<PlanEntry> plan;
    plan.reserve(allPaths.size());

    for (const auto& relPath : allPaths) {
        const auto lIt = localFiles.find(relPath);
        const auto rIt = targetManifest.files.find(relPath);
        const auto bIt = baseline.find(relPath);
        const bool hasLocal = (lIt != localFiles.end());
        const bool hasRemote = (rIt != targetManifest.files.end());

        PlanEntry pe;
        pe.relPath = relPath;
        if (hasLocal) {
            pe.category = lIt->second.category;
            pe.fileKind = lIt->second.kind;
            pe.size = lIt->second.size;
            pe.localCanonSha = lIt->second.canonSha;
            pe.localDiskSha = lIt->second.diskSha;
            pe.localMtime = lIt->second.mtime;
        }
        if (hasRemote) {
            if (pe.category.empty()) pe.category = rIt->second.category;
            if (pe.fileKind.empty()) pe.fileKind = rIt->second.kind;
            if (pe.size == 0) pe.size = rIt->second.size;
            pe.remoteCanonSha = rIt->second.sha256;
            pe.remoteMtime = rIt->second.mtime;
            pe.sourceOs = rIt->second.sourceOs.empty() ? targetManifest.sourceOs : rIt->second.sourceOs;
        }

        const bool sameContent = hasLocal && hasRemote && (pe.localCanonSha == pe.remoteCanonSha);
        const bool localChangedSinceBase =
            hasLocal && (bIt == baseline.end() || pe.localDiskSha != bIt->second.localDiskSha);
        const bool remoteChangedSinceBase =
            hasRemote && (bIt == baseline.end() || pe.remoteCanonSha != bIt->second.remoteCanonSha);

        if (sameContent || (hasLocal && hasRemote && !localChangedSinceBase && !remoteChangedSinceBase && mode != SyncMode::PullOnly)) {
            pe.op = SyncOpKind::Skip;
            ++report.skippedCount;
        } else if (mode == SyncMode::PushOnly) {
            if (hasLocal && (!hasRemote || pe.localCanonSha != pe.remoteCanonSha)) {
                pe.op = SyncOpKind::Push;
                ++report.pushedCount;
            } else {
                pe.op = SyncOpKind::Skip;
                ++report.skippedCount;
            }
        } else if (mode == SyncMode::PullOnly) {
            if (hasRemote && (!hasLocal || pe.localCanonSha != pe.remoteCanonSha)) {
                pe.op = SyncOpKind::Pull;
                ++report.pulledCount;
            } else {
                pe.op = SyncOpKind::Skip;
                ++report.skippedCount;
            }
        } else {
            if (hasLocal && !hasRemote) {
                pe.op = SyncOpKind::Push;
                ++report.pushedCount;
            } else if (!hasLocal && hasRemote) {
                pe.op = SyncOpKind::Pull;
                ++report.pulledCount;
            } else if (localChangedSinceBase && !remoteChangedSinceBase) {
                pe.op = SyncOpKind::Push;
                ++report.pushedCount;
            } else if (!localChangedSinceBase && remoteChangedSinceBase) {
                pe.op = SyncOpKind::Pull;
                ++report.pulledCount;
            } else {
                ++report.conflictCount;
                bool pickRemote = false;
                if (profile.conflictPolicy == ConflictPolicy::RemoteWins) pickRemote = true;
                else if (profile.conflictPolicy == ConflictPolicy::LocalWins) pickRemote = false;
                else pickRemote = (pe.remoteMtime >= pe.localMtime);

                if (pickRemote) {
                    pe.op = SyncOpKind::ConflictPull;
                    ++report.pulledCount;
                } else {
                    pe.op = SyncOpKind::ConflictPush;
                    ++report.pushedCount;
                }
            }
        }

        if (pe.op != SyncOpKind::Skip) {
            plan.push_back(std::move(pe));
        }
    }

    report.entries = plan;
    const bool needWinSnapshotInit =
        (mode == SyncMode::PushOnly) &&
        (remoteIndex.platforms["windows"].empty() && !localFiles.empty());

    if (mode == SyncMode::Preview || (plan.empty() && !needWinSnapshotInit)) {
        report.ok = true;
        notify(1, 1, plan.empty() ? "已是最新" : "差异预览就绪");
        return report;
    }

    // 5. 本地应用拉取变更（直接从已解压目录落盘，零额外 HTTP 请求）
    std::vector<size_t> pullPlanIndices;
    std::vector<size_t> pushPlanIndices;
    for (size_t i = 0; i < plan.size(); ++i) {
        const auto op = plan[i].op;
        if (op == SyncOpKind::Push || op == SyncOpKind::ConflictPush) pushPlanIndices.push_back(i);
        else if (op == SyncOpKind::Pull || op == SyncOpKind::ConflictPull) pullPlanIndices.push_back(i);
    }

    auto relToWinSubPath = [](const std::string& relUtf8) -> std::wstring {
        std::wstring w = ReaperBridge::Utf8ToWide(relUtf8);
        std::replace(w.begin(), w.end(), L'/', L'\\');
        return w;
    };

    bool backupCreated = false;
    fs::path backupRoot;
    auto ensureBackup = [&](const std::string& relPath, const fs::path& srcFile) {
        std::error_code ec;
        if (!fs::exists(srcFile, ec)) return;
        if (!backupCreated) {
            backupRoot = resRoot / L"rmf-backups" / L"s3-sync" / MakeBackupTimestampDirName();
            fs::create_directories(backupRoot, ec);
            report.backupDir = backupRoot.wstring();
            backupCreated = true;
        }
        const fs::path dst = backupRoot / relToWinSubPath(relPath);
        fs::create_directories(dst.parent_path(), ec);
        fs::copy_file(srcFile, dst, fs::copy_options::overwrite_existing, ec);
    };

    if (!pullPlanIndices.empty()) {
        const int totalPull = static_cast<int>(pullPlanIndices.size());
        int donePull = 0;
        for (size_t pi : pullPlanIndices) {
            if (checkCancel()) return report;
            const auto& pe = plan[pi];
            const fs::path extractedFile = remoteExtractDir / L"files" / relToWinSubPath(pe.relPath);
            std::string canonData;
            if (!ReadFileShared(extractedFile, canonData)) {
                report.error = "解压包中缺少文件: " + pe.relPath;
                return report;
            }
            if (!pe.remoteCanonSha.empty() && Sha256Hex(canonData) != pe.remoteCanonSha) {
                report.error = "解压文件 SHA-256 校验失败: " + pe.relPath;
                return report;
            }

            const fs::path dstPath = resRoot / relToWinSubPath(pe.relPath);
            std::string existingLocal;
            if (fs::exists(dstPath)) {
                ReadFileShared(dstPath, existingLocal);
                ensureBackup(pe.relPath, dstPath);
            }

            const std::string fileSrcOs = pe.sourceOs.empty()
                                              ? (hasRemoteManifest ? targetManifest.sourceOs : std::string("windows"))
                                              : pe.sourceOs;
            const std::string finalBytes = MaterializeBytesForWindows(
                canonData, existingLocal, pe.fileKind, fileSrcOs,
                resDirUtf8, homeDirUtf8, profile);

            if (!WriteFileAtomic(dstPath, finalBytes)) {
                report.error = "写入本地文件失败: " + pe.relPath;
                return report;
            }

            const std::string newDiskSha = Sha256Hex(finalBytes);
            const int64_t newMtime = FileMtimeEpoch(dstPath);
            baseline[pe.relPath] = LocalBaselineEntry{newDiskSha, pe.remoteCanonSha, newMtime};

            auto& lsRef = localFiles[pe.relPath];
            lsRef.fullPath = dstPath;
            lsRef.category = pe.category;
            lsRef.kind = pe.fileKind;
            lsRef.diskSha = newDiskSha;
            lsRef.canonSha = pe.remoteCanonSha;
            lsRef.size = canonData.size();
            lsRef.mtime = newMtime;

            const std::string lo = ToLowerAscii(pe.relPath);
            if (lo == "reapermodframework.ini") report.rmfIniUpdated = true;
            if (lo == "reaper.ini" || lo == "reaper-kb.ini" || lo == "reaper-menu.ini" || lo == "reaper-mouse.ini") {
                report.reaperCoreUpdated = true;
            }
            ++donePull;
            if ((donePull % 16) == 0 || donePull == totalPull) {
                notify(donePull, totalPull, "应用拉取文件 (" + std::to_string(donePull) + "/" + std::to_string(totalPull) + ")");
            }
        }
        if (backupCreated) {
            PruneLocalBackups(resRoot, keepN);
        }
    }

    // 6. 打包压缩上传（1 个整包 .tar.gz 取代数千次单文件 HTTP PUT）+ 更新合并包与清理旧包
    const bool willWritePlatformPkg = !pushPlanIndices.empty() || needWinSnapshotInit;
    if (willWritePlatformPkg) {
        const std::string snapId = CurrentUtcSnapshotId();
        const std::string nowIso = CurrentUtcIso8601();
        const int64_t nowEpoch = CurrentUnixEpoch();
        const std::string machine = GetMachineNameUtf8();

        // 6a. 组装 Windows 平台暂存目录
        notify(0, 1, "正在整理待打包配置 (" + std::to_string(localFiles.size()) + " 个文件)...");
        const fs::path stageWin = workTmp.dir / L"stage_win";
        const fs::path stageWinFiles = stageWin / L"files";
        std::error_code ec;
        fs::create_directories(stageWinFiles, ec);

        RemoteManifest winManifest;
        winManifest.schemaVersion = 3;
        winManifest.updatedAt = nowIso;
        winManifest.updatedEpoch = nowEpoch;
        winManifest.sourceOs = "windows";
        winManifest.sourceMachine = machine;

        auto stageSingleFile = [&](const std::string& relPath, const LocalScanned& ls, const fs::path& dstRoot) -> bool {
            const fs::path dstFile = dstRoot / relToWinSubPath(relPath);
            std::error_code dec;
            fs::create_directories(dstFile.parent_path(), dec);
            if (ls.kind == "raw") {
                return CopyFileW(ls.fullPath.c_str(), dstFile.c_str(), FALSE) != FALSE;
            }
            std::string raw;
            if (!ReadFileShared(ls.fullPath, raw)) return false;
            const std::string canon = ToCanonicalBytes(raw, ls.kind, resDirUtf8, homeDirUtf8, profile);
            return WriteFileAtomic(dstFile, canon);
        };

        int stagedCnt = 0;
        for (const auto& [relPath, ls] : localFiles) {
            if (checkCancel()) return report;
            if (!stageSingleFile(relPath, ls, stageWinFiles)) {
                report.error = "打包暂存文件失败: " + relPath;
                return report;
            }
            winManifest.files[relPath] = ManifestFileEntry{
                ls.canonSha, ls.size, ls.mtime, ls.category, ls.kind, "windows"
            };
            if ((++stagedCnt % 128) == 0) {
                notify(0, 1, "整理打包文件 (" + std::to_string(stagedCnt) + "/" + std::to_string(localFiles.size()) + ")...");
            }
        }
        if (!WriteFileAtomic(stageWin / L"manifest.json", SerializeRemoteManifest(winManifest))) {
            report.error = "写入包内 manifest.json 失败";
            return report;
        }

        // 6b. 调用系统 bsdtar 压缩成单个 PAX UTF-8 .tar.gz
        notify(0, 1, "正在压缩配置包 (.tar.gz)...");
        const fs::path winArchive = workTmp.dir / L"win.tar.gz";
        std::string tarErr;
        if (!CompressStageToTarGz(stageWin, winArchive, cancelToken, tarErr)) {
            report.cancelled = isCancelled();
            report.error = report.cancelled ? "已取消" : tarErr;
            return report;
        }

        std::string winPkgSha;
        uint64_t winPkgSize = 0;
        if (!Sha256File(winArchive.wstring(), winPkgSha, &winPkgSize) || winPkgSha.empty()) {
            report.error = "计算压缩包 SHA-256 失败";
            return report;
        }
        report.archiveBytes = winPkgSize;

        // 6c. 单次流式上传 Windows 平台压缩包
        const std::string winPkgKey = "packages/windows/" + snapId + ".tar.gz";
        notify(0, 1, "上传 Windows 压缩包 (" + FormatMbProgress(0, winPkgSize) + ")");
        const S3Response putWin = client.PutFileObject(
            winPkgKey, winArchive.wstring(), "application/gzip",
            [&](uint64_t done, uint64_t total) {
                notify(0, 1, "上传 Windows 压缩包 " + FormatMbProgress(done, total));
            });
        if (!putWin.ok) {
            report.cancelled = putWin.cancelled || isCancelled();
            report.error = report.cancelled ? "已取消" : ("上传 Windows 压缩包失败: " + putWin.error);
            return report;
        }

        // 顺手缓存刚上传的包，下次预览零网络命中
        const fs::path cacheDir = fs::path(GetLocalS3Dir()) / L"s3_cache";
        fs::create_directories(cacheDir, ec);
        CopyFileW(winArchive.c_str(), (cacheDir / ReaperBridge::Utf8ToWide(winPkgSha + ".tar.gz")).c_str(), FALSE);

        // 更新本地基线
        for (size_t idx : pushPlanIndices) {
            const auto& pe = plan[idx];
            if (auto lIt = localFiles.find(pe.relPath); lIt != localFiles.end()) {
                baseline[pe.relPath] = LocalBaselineEntry{lIt->second.diskSha, lIt->second.canonSha, lIt->second.mtime};
            }
        }

        // 6d. 更新「多平台合并包」(packages/merged/latest.tar.gz)
        const bool willUpdateMerged = (mode == SyncMode::Bidirectional) || (mode == SyncMode::PushOnly && profile.updateMergedOnPush);
        if (willUpdateMerged) {
            fs::path mergedExtractDir;
            RemoteManifest mergedManifest;
            bool hasExistingMerged = false;

            if (hasTargetSlot && targetSlot.slotType == "merged") {
                mergedExtractDir = remoteExtractDir;
                mergedManifest = targetManifest;
                hasExistingMerged = true;
            } else if (remoteIndex.hasMerged && !remoteIndex.merged.packageKey.empty()) {
                mergedExtractDir = workTmp.dir / L"merged_base";
                std::string mErr;
                if (DownloadAndExtractSlot(client, remoteIndex.merged, mergedExtractDir, progress, cancelToken, mErr)) {
                    std::string mRaw;
                    if (ReadFileShared(mergedExtractDir / L"manifest.json", mRaw) && ParseRemoteManifest(mRaw, mergedManifest)) {
                        hasExistingMerged = true;
                    }
                } else if (isCancelled()) {
                    report.cancelled = true;
                    report.error = "已取消";
                    return report;
                }
            }

            // 若原有合并包中没有超出本机集合的额外跨平台文件，直接复用 win.tar.gz 上传（免二次压缩）
            bool hasForeignOnlyFiles = false;
            if (hasExistingMerged) {
                for (const auto& kv : mergedManifest.files) {
                    if (localFiles.find(kv.first) == localFiles.end()) {
                        hasForeignOnlyFiles = true;
                        break;
                    }
                }
            }

            fs::path mergedArchive = winArchive;
            std::string mergedPkgSha = winPkgSha;
            uint64_t mergedPkgSize = winPkgSize;
            int mergedFileCount = static_cast<int>(winManifest.files.size());

            if (hasForeignOnlyFiles) {
                notify(0, 1, "正在合并多平台配置包...");
                const fs::path mergedFilesDir = mergedExtractDir / L"files";
                fs::create_directories(mergedFilesDir, ec);

                // 把本次推送与本机新增文件叠写入合并目录，保留其他平台独有文件及源系统标记
                for (const auto& [relPath, ls] : localFiles) {
                    if (checkCancel()) return report;
                    const bool isPushed = std::any_of(pushPlanIndices.begin(), pushPlanIndices.end(),
                                                      [&](size_t idx) { return plan[idx].relPath == relPath; });
                    const bool isNewToMerged = (mergedManifest.files.find(relPath) == mergedManifest.files.end());
                    if (isPushed || isNewToMerged) {
                        const fs::path srcStaged = stageWinFiles / relToWinSubPath(relPath);
                        const fs::path dstMerged = mergedFilesDir / relToWinSubPath(relPath);
                        fs::create_directories(dstMerged.parent_path(), ec);
                        CopyFileW(srcStaged.c_str(), dstMerged.c_str(), FALSE);
                        mergedManifest.files[relPath] = ManifestFileEntry{
                            ls.canonSha, ls.size, ls.mtime, ls.category, ls.kind, "windows"
                        };
                    }
                }

                mergedManifest.schemaVersion = 3;
                mergedManifest.updatedAt = nowIso;
                mergedManifest.updatedEpoch = nowEpoch;
                mergedManifest.sourceOs = "windows";
                mergedManifest.sourceMachine = machine;
                WriteFileAtomic(mergedExtractDir / L"manifest.json", SerializeRemoteManifest(mergedManifest));

                mergedArchive = workTmp.dir / L"merged.tar.gz";
                if (!CompressStageToTarGz(mergedExtractDir, mergedArchive, cancelToken, tarErr)) {
                    report.cancelled = isCancelled();
                    report.error = report.cancelled ? "已取消" : tarErr;
                    return report;
                }
                if (!Sha256File(mergedArchive.wstring(), mergedPkgSha, &mergedPkgSize) || mergedPkgSha.empty()) {
                    report.error = "计算合并压缩包 SHA-256 失败";
                    return report;
                }
                mergedFileCount = static_cast<int>(mergedManifest.files.size());
                CopyFileW(mergedArchive.c_str(), (cacheDir / ReaperBridge::Utf8ToWide(mergedPkgSha + ".tar.gz")).c_str(), FALSE);
            }

            notify(0, 1, "上传多平台合并包 (" + FormatMbProgress(0, mergedPkgSize) + ")");
            const S3Response putMerged = client.PutFileObject(
                kMergedPackageKey, mergedArchive.wstring(), "application/gzip",
                [&](uint64_t done, uint64_t total) {
                    notify(0, 1, "上传多平台合并包 " + FormatMbProgress(done, total));
                });
            if (!putMerged.ok) {
                report.cancelled = putMerged.cancelled || isCancelled();
                report.error = report.cancelled ? "已取消" : ("上传多平台合并包失败: " + putMerged.error);
                return report;
            }

            remoteIndex.hasMerged = true;
            remoteIndex.merged = CloudSlotInfo{
                "merged", "merged", kMergedPackageKey, mergedPkgSha, mergedPkgSize,
                nowIso, nowEpoch, "windows", machine, mergedFileCount, 0
            };
        }

        PruneLocalPackageCache(cacheDir, 4);

        // 6e. 更新 index.json（严格截断每平台仅保留最新 1~2 份）
        auto& winList = remoteIndex.platforms["windows"];
        winList.insert(winList.begin(), CloudSlotInfo{
            snapId, "windows", winPkgKey, winPkgSha, winPkgSize,
            nowIso, nowEpoch, "windows", machine, static_cast<int>(winManifest.files.size()), 0
        });
        if (static_cast<int>(winList.size()) > keepN) {
            winList.resize(static_cast<size_t>(keepN));
        }
        for (auto& kv : remoteIndex.platforms) {
            if (static_cast<int>(kv.second.size()) > keepN) {
                kv.second.resize(static_cast<size_t>(keepN));
            }
        }

        remoteIndex.schemaVersion = 3;
        remoteIndex.retentionPerPlatform = keepN;
        notify(1, 1, "更新云端索引...");
        const S3Response putIdx = client.PutObject(kIndexKey, SerializeRemoteIndex(remoteIndex), "application/json");
        if (!putIdx.ok) {
            report.cancelled = putIdx.cancelled || isCancelled();
            report.error = report.cancelled ? "已取消" : ("更新云端索引失败: " + putIdx.error);
            return report;
        }

        if (!isCancelled()) {
            notify(1, 1, "清理超期旧压缩包...");
            PruneRemotePackages(client, remoteIndex, cancelToken, report.prunedPackages);
        }

        report.remoteUpdatedAt = nowIso;
        report.remoteSourceOs = "windows";
        report.remoteSlots = BuildOrderedSlotList(remoteIndex);
    }

    SaveLocalBaseline(baselinePath, baseline);
    report.ok = true;
    notify(1, 1, "同步完成");
    return report;
}

bool RollbackLatestBackup(const std::wstring& reaperResourceDir, std::string& outMessage) {
    const fs::path resRoot(reaperResourceDir);
    const fs::path bakParent = resRoot / L"rmf-backups" / L"s3-sync";
    std::error_code ec;
    if (!fs::exists(bakParent, ec)) {
        outMessage = "无可用的拉取回滚快照";
        return false;
    }

    fs::path latestDir;
    for (const auto& entry : fs::directory_iterator(bakParent, ec)) {
        if (!entry.is_directory(ec)) continue;
        if (latestDir.empty() || entry.path().filename() > latestDir.filename()) {
            latestDir = entry.path();
        }
    }
    if (latestDir.empty()) {
        outMessage = "无可用的拉取回滚快照";
        return false;
    }

    int restored = 0;
    for (const auto& entry : fs::recursive_directory_iterator(latestDir, ec)) {
        if (!entry.is_regular_file(ec)) continue;
        const fs::path rel = fs::relative(entry.path(), latestDir, ec);
        if (ec) continue;
        std::string raw;
        if (!ReadFileShared(entry.path(), raw)) continue;
        if (WriteFileAtomic(resRoot / rel, raw)) {
            ++restored;
        }
    }
    outMessage = "已恢复 " + std::to_string(restored) + " 个文件 | " +
                 ReaperBridge::WideToUtf8(latestDir.filename().wstring());
    return restored > 0;
}

} // namespace rmf::s3
