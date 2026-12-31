#include "s3_client.h"

#include "rmf/reaper_bridge.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <bcrypt.h>
#include <wincrypt.h>
#include <winhttp.h>

#pragma comment(lib, "winhttp.lib")
#pragma comment(lib, "bcrypt.lib")
#pragma comment(lib, "crypt32.lib")

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <sstream>

namespace rmf::s3 {
namespace {

constexpr char kHexLower[] = "0123456789abcdef";

std::string BytesToHex(const uint8_t* data, size_t len) {
    std::string out;
    out.resize(len * 2);
    for (size_t i = 0; i < len; ++i) {
        out[i * 2] = kHexLower[(data[i] >> 4) & 0x0Fu];
        out[i * 2 + 1] = kHexLower[data[i] & 0x0Fu];
    }
    return out;
}

bool HexToBytes(const std::string& hex, std::vector<uint8_t>& out) {
    if (hex.size() % 2 != 0) return false;
    out.clear();
    out.reserve(hex.size() / 2);
    auto nib = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    };
    for (size_t i = 0; i < hex.size(); i += 2) {
        const int hi = nib(hex[i]);
        const int lo = nib(hex[i + 1]);
        if (hi < 0 || lo < 0) return false;
        out.push_back(static_cast<uint8_t>((hi << 4) | lo));
    }
    return true;
}

bool ComputeSha256Raw(const void* data, size_t size, std::array<uint8_t, 32>& digest) {
    BCRYPT_ALG_HANDLE alg = nullptr;
    BCRYPT_HASH_HANDLE hash = nullptr;
    bool ok = false;
    if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0) == 0) {
        DWORD objLen = 0, cbData = 0;
        if (BCryptGetProperty(alg, BCRYPT_OBJECT_LENGTH, reinterpret_cast<PUCHAR>(&objLen), sizeof(objLen), &cbData, 0) == 0 && objLen > 0) {
            std::vector<uint8_t> hashObj(objLen);
            if (BCryptCreateHash(alg, &hash, hashObj.data(), objLen, nullptr, 0, 0) == 0) {
                const uint8_t* ptr = static_cast<const uint8_t*>(data);
                size_t rem = size;
                bool feedOk = true;
                while (rem > 0) {
                    const ULONG chunk = static_cast<ULONG>((std::min)(rem, static_cast<size_t>(1u << 24)));
                    if (BCryptHashData(hash, const_cast<PUCHAR>(ptr), chunk, 0) != 0) {
                        feedOk = false;
                        break;
                    }
                    ptr += chunk;
                    rem -= chunk;
                }
                if (feedOk && BCryptFinishHash(hash, digest.data(), static_cast<ULONG>(digest.size()), 0) == 0) {
                    ok = true;
                }
                BCryptDestroyHash(hash);
            }
        }
        BCryptCloseAlgorithmProvider(alg, 0);
    }
    return ok;
}

bool ComputeHmacSha256Raw(const void* key, size_t keyLen, const void* msg, size_t msgLen, std::array<uint8_t, 32>& out) {
    BCRYPT_ALG_HANDLE alg = nullptr;
    BCRYPT_HASH_HANDLE hash = nullptr;
    bool ok = false;
    if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, BCRYPT_ALG_HANDLE_HMAC_FLAG) == 0) {
        DWORD objLen = 0, cbData = 0;
        if (BCryptGetProperty(alg, BCRYPT_OBJECT_LENGTH, reinterpret_cast<PUCHAR>(&objLen), sizeof(objLen), &cbData, 0) == 0 && objLen > 0) {
            std::vector<uint8_t> hashObj(objLen);
            if (BCryptCreateHash(alg, &hash, hashObj.data(), objLen,
                                 const_cast<PUCHAR>(static_cast<const uint8_t*>(key)),
                                 static_cast<ULONG>(keyLen), 0) == 0) {
                bool feedOk = true;
                if (msgLen > 0) {
                    feedOk = (BCryptHashData(hash, const_cast<PUCHAR>(static_cast<const uint8_t*>(msg)),
                                             static_cast<ULONG>(msgLen), 0) == 0);
                }
                if (feedOk && BCryptFinishHash(hash, out.data(), static_cast<ULONG>(out.size()), 0) == 0) {
                    ok = true;
                }
                BCryptDestroyHash(hash);
            }
        }
        BCryptCloseAlgorithmProvider(alg, 0);
    }
    return ok;
}

std::string Trim(std::string s) {
    size_t b = 0;
    while (b < s.size() && std::isspace(static_cast<unsigned char>(s[b]))) ++b;
    size_t e = s.size();
    while (e > b && std::isspace(static_cast<unsigned char>(s[e - 1]))) --e;
    return s.substr(b, e - b);
}

std::string UrlEncodePath(const std::string& path, bool encodeSlash) {
    static constexpr char kHexUpper[] = "0123456789ABCDEF";
    std::string out;
    out.reserve(path.size() + 16);
    for (unsigned char c : path) {
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
            c == '-' || c == '_' || c == '.' || c == '~' || (!encodeSlash && c == '/')) {
            out.push_back(static_cast<char>(c));
        } else {
            out.push_back('%');
            out.push_back(kHexUpper[(c >> 4) & 0x0Fu]);
            out.push_back(kHexUpper[c & 0x0Fu]);
        }
    }
    return out;
}

std::string ExtractXmlTagValue(const std::string& xml, const std::string& tag) {
    const std::string open = "<" + tag + ">";
    const std::string close = "</" + tag + ">";
    const size_t p1 = xml.find(open);
    if (p1 == std::string::npos) return {};
    const size_t p2 = xml.find(close, p1 + open.size());
    if (p2 == std::string::npos) return {};
    return xml.substr(p1 + open.size(), p2 - (p1 + open.size()));
}

std::string UnescapeXmlBasic(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size();) {
        if (s[i] == '&') {
            if (s.compare(i, 5, "&amp;") == 0) { out.push_back('&'); i += 5; continue; }
            if (s.compare(i, 4, "&lt;") == 0) { out.push_back('<'); i += 4; continue; }
            if (s.compare(i, 4, "&gt;") == 0) { out.push_back('>'); i += 4; continue; }
            if (s.compare(i, 6, "&quot;") == 0) { out.push_back('"'); i += 6; continue; }
            if (s.compare(i, 6, "&apos;") == 0) { out.push_back('\''); i += 6; continue; }
        }
        out.push_back(s[i++]);
    }
    return out;
}

std::vector<std::string> ExtractAllXmlTagValues(const std::string& xml, const std::string& tag) {
    std::vector<std::string> out;
    const std::string open = "<" + tag + ">";
    const std::string close = "</" + tag + ">";
    size_t pos = 0;
    while (pos < xml.size()) {
        const size_t p1 = xml.find(open, pos);
        if (p1 == std::string::npos) break;
        const size_t p2 = xml.find(close, p1 + open.size());
        if (p2 == std::string::npos) break;
        out.push_back(UnescapeXmlBasic(xml.substr(p1 + open.size(), p2 - (p1 + open.size()))));
        pos = p2 + close.size();
    }
    return out;
}

void FormatUtcTimestamps(std::string& amzDateOut, std::string& dateStampOut) {
    SYSTEMTIME st{};
    GetSystemTime(&st);
    char amzBuf[32] = {};
    char dayBuf[16] = {};
    std::snprintf(amzBuf, sizeof(amzBuf), "%04u%02u%02uT%02u%02u%02uZ",
                  st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
    std::snprintf(dayBuf, sizeof(dayBuf), "%04u%02u%02u", st.wYear, st.wMonth, st.wDay);
    amzDateOut = amzBuf;
    dateStampOut = dayBuf;
}

std::string FormatWinHttpError(DWORD err) {
    char buf[96] = {};
    std::snprintf(buf, sizeof(buf), "WinHTTP error %lu", static_cast<unsigned long>(err));
    return buf;
}

} // namespace

void S3CancelToken::Cancel() noexcept {
    cancelled_.store(true, std::memory_order_release);
    std::vector<void*> handles;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        handles.swap(activeHandles_);
    }
    for (void* h : handles) {
        if (h) WinHttpCloseHandle(static_cast<HINTERNET>(h));
    }
}

void S3CancelToken::RegisterHandle(void* hInternet) {
    if (!hInternet) return;
    bool closeNow = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (cancelled_.load(std::memory_order_acquire)) {
            closeNow = true;
        } else {
            activeHandles_.push_back(hInternet);
        }
    }
    if (closeNow) {
        WinHttpCloseHandle(static_cast<HINTERNET>(hInternet));
    }
}

void S3CancelToken::UnregisterHandle(void* hInternet) {
    if (!hInternet) return;
    bool stillOwned = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto it = std::find(activeHandles_.begin(), activeHandles_.end(), hInternet);
        if (it != activeHandles_.end()) {
            activeHandles_.erase(it);
            stillOwned = true;
        }
    }
    if (stillOwned) {
        WinHttpCloseHandle(static_cast<HINTERNET>(hInternet));
    }
}

std::string Sha256Hex(const void* data, size_t size) {
    std::array<uint8_t, 32> digest{};
    if (!ComputeSha256Raw(data, size, digest)) return {};
    return BytesToHex(digest.data(), digest.size());
}

std::string Sha256Hex(const std::string& data) {
    return Sha256Hex(data.data(), data.size());
}

bool Sha256File(const std::wstring& path, std::string& outHex, uint64_t* outSize) {
    outHex.clear();
    if (outSize) *outSize = 0;

    HANDLE hFile = CreateFileW(
        path.c_str(), GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (hFile == INVALID_HANDLE_VALUE) return false;

    BCRYPT_ALG_HANDLE alg = nullptr;
    BCRYPT_HASH_HANDLE hash = nullptr;
    bool ok = false;
    if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0) == 0) {
        DWORD objLen = 0, cbData = 0;
        if (BCryptGetProperty(alg, BCRYPT_OBJECT_LENGTH, reinterpret_cast<PUCHAR>(&objLen), sizeof(objLen), &cbData, 0) == 0 && objLen > 0) {
            std::vector<uint8_t> hashObj(objLen);
            if (BCryptCreateHash(alg, &hash, hashObj.data(), objLen, nullptr, 0, 0) == 0) {
                std::vector<uint8_t> buf(65536);
                DWORD readBytes = 0;
                uint64_t total = 0;
                bool readOk = true;
                while (ReadFile(hFile, buf.data(), static_cast<DWORD>(buf.size()), &readBytes, nullptr)) {
                    if (readBytes == 0) break;
                    total += readBytes;
                    if (BCryptHashData(hash, buf.data(), readBytes, 0) != 0) {
                        readOk = false;
                        break;
                    }
                }
                std::array<uint8_t, 32> digest{};
                if (readOk && BCryptFinishHash(hash, digest.data(), static_cast<ULONG>(digest.size()), 0) == 0) {
                    outHex = BytesToHex(digest.data(), digest.size());
                    if (outSize) *outSize = total;
                    ok = true;
                }
                BCryptDestroyHash(hash);
            }
        }
        BCryptCloseAlgorithmProvider(alg, 0);
    }
    CloseHandle(hFile);
    return ok;
}

std::string ProtectSecretLocal(const std::string& plainUtf8) {
    if (plainUtf8.empty()) return {};
    DATA_BLOB inBlob{};
    inBlob.pbData = reinterpret_cast<BYTE*>(const_cast<char*>(plainUtf8.data()));
    inBlob.cbData = static_cast<DWORD>(plainUtf8.size());
    DATA_BLOB outBlob{};
    if (!CryptProtectData(&inBlob, L"RMF_S3", nullptr, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &outBlob)) {
        return {};
    }
    std::string hex = "dpapi:" + BytesToHex(outBlob.pbData, outBlob.cbData);
    LocalFree(outBlob.pbData);
    return hex;
}

std::string UnprotectSecretLocal(const std::string& encoded) {
    if (encoded.empty()) return {};
    if (encoded.rfind("dpapi:", 0) != 0) {
        return encoded;
    }
    std::vector<uint8_t> cipher;
    if (!HexToBytes(encoded.substr(6), cipher) || cipher.empty()) return {};
    DATA_BLOB inBlob{};
    inBlob.pbData = cipher.data();
    inBlob.cbData = static_cast<DWORD>(cipher.size());
    DATA_BLOB outBlob{};
    if (!CryptUnprotectData(&inBlob, nullptr, nullptr, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &outBlob)) {
        return {};
    }
    std::string plain(reinterpret_cast<const char*>(outBlob.pbData), outBlob.cbData);
    SecureZeroMemory(outBlob.pbData, outBlob.cbData);
    LocalFree(outBlob.pbData);
    return plain;
}

S3Client::S3Client(S3Config cfg, S3CancelToken* cancelToken)
    : cfg_(std::move(cfg)), cancelToken_(cancelToken) {
    cfg_.endpoint = Trim(cfg_.endpoint);
    cfg_.region = Trim(cfg_.region);
    if (cfg_.region.empty()) cfg_.region = "auto";
    cfg_.bucket = Trim(cfg_.bucket);
    cfg_.prefix = Trim(cfg_.prefix);
    while (!cfg_.prefix.empty() && cfg_.prefix.front() == '/') cfg_.prefix.erase(cfg_.prefix.begin());
    while (!cfg_.prefix.empty() && cfg_.prefix.back() == '/') cfg_.prefix.pop_back();
    cfg_.accessKey = Trim(cfg_.accessKey);
    cfg_.secretKey = Trim(cfg_.secretKey);

    std::string s = cfg_.endpoint;
    if (!s.empty()) {
        if (s.rfind("https://", 0) == 0) {
            parsed_.useHttps = true;
            parsed_.port = INTERNET_DEFAULT_HTTPS_PORT;
            s = s.substr(8);
        } else if (s.rfind("http://", 0) == 0) {
            parsed_.useHttps = false;
            parsed_.port = INTERNET_DEFAULT_HTTP_PORT;
            s = s.substr(7);
        } else {
            parsed_.useHttps = true;
            parsed_.port = INTERNET_DEFAULT_HTTPS_PORT;
        }
        std::string authority = s;
        const size_t slashPos = s.find('/');
        if (slashPos != std::string::npos) {
            authority = s.substr(0, slashPos);
            parsed_.basePath = s.substr(slashPos);
            while (!parsed_.basePath.empty() && parsed_.basePath.back() == '/') parsed_.basePath.pop_back();
        }
        if (!authority.empty()) {
            if (authority.front() == '[') {
                const size_t rb = authority.find(']');
                if (rb != std::string::npos) {
                    parsed_.host = authority.substr(1, rb - 1);
                    if (rb + 1 < authority.size() && authority[rb + 1] == ':') {
                        const int p = std::atoi(authority.c_str() + rb + 2);
                        if (p > 0 && p <= 65535) parsed_.port = static_cast<uint16_t>(p);
                    }
                }
            } else {
                const size_t colon = authority.rfind(':');
                if (colon != std::string::npos) {
                    parsed_.host = authority.substr(0, colon);
                    const int p = std::atoi(authority.c_str() + colon + 1);
                    if (p > 0 && p <= 65535) parsed_.port = static_cast<uint16_t>(p);
                } else {
                    parsed_.host = authority;
                }
            }
            parsed_.valid = !parsed_.host.empty();
        }
    }
}

S3Client::~S3Client() {
    ResetConnection();
}

void S3Client::ResetConnection() const noexcept {
    std::lock_guard<std::mutex> lock(connMutex_);
    if (hConnect_) {
        WinHttpCloseHandle(static_cast<HINTERNET>(hConnect_));
        hConnect_ = nullptr;
    }
    if (hSession_) {
        WinHttpCloseHandle(static_cast<HINTERNET>(hSession_));
        hSession_ = nullptr;
    }
    connectedHost_.clear();
    connectedPort_ = 0;
}

bool S3Client::EnsureConnected(const std::string& targetHost, uint16_t port, std::string& outErr) const {
    std::lock_guard<std::mutex> lock(connMutex_);
    if (hSession_ && hConnect_ && connectedHost_ == targetHost && connectedPort_ == port) {
        return true;
    }
    if (hConnect_) {
        WinHttpCloseHandle(static_cast<HINTERNET>(hConnect_));
        hConnect_ = nullptr;
    }
    if (!hSession_) {
        // 使用 DEFAULT_PROXY 避免 AUTOMATIC_PROXY 每次触发 WPAD/DHCP 10-30 秒阻塞
        HINTERNET sess = WinHttpOpen(
            L"ReaperModFramework-S3Sync/2.0",
            WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
            WINHTTP_NO_PROXY_NAME,
            WINHTTP_NO_PROXY_BYPASS,
            0);
        if (!sess) {
            sess = WinHttpOpen(
                L"ReaperModFramework-S3Sync/2.0",
                WINHTTP_ACCESS_TYPE_NO_PROXY,
                WINHTTP_NO_PROXY_NAME,
                WINHTTP_NO_PROXY_BYPASS,
                0);
        }
        if (!sess) {
            outErr = FormatWinHttpError(GetLastError());
            return false;
        }
        const int ioMs = (std::max)(5000, cfg_.timeoutMs);
        WinHttpSetTimeouts(sess, 6000, 10000, ioMs, ioMs);
        hSession_ = sess;
    }
    const std::wstring wHost = ReaperBridge::Utf8ToWide(targetHost);
    HINTERNET conn = WinHttpConnect(static_cast<HINTERNET>(hSession_), wHost.c_str(), static_cast<INTERNET_PORT>(port), 0);
    if (!conn) {
        outErr = FormatWinHttpError(GetLastError());
        return false;
    }
    hConnect_ = conn;
    connectedHost_ = targetHost;
    connectedPort_ = port;
    return true;
}

std::string S3Client::FullObjectKey(const std::string& relKey) const {
    std::string rk = relKey;
    while (!rk.empty() && rk.front() == '/') rk.erase(rk.begin());
    if (cfg_.prefix.empty()) return rk;
    if (rk.empty()) return cfg_.prefix;
    return cfg_.prefix + "/" + rk;
}

S3Response S3Client::TestConnection() const {
    return SendRequest("GET", "", "list-type=2&max-keys=1", "", "");
}

S3Response S3Client::HeadObject(const std::string& key) const {
    return SendRequest("HEAD", FullObjectKey(key), "", "", "");
}

S3Response S3Client::DownloadObject(const std::string& key) const {
    return SendRequest("GET", FullObjectKey(key), "", "", "");
}

S3Response S3Client::DownloadToFile(const std::string& key,
                                    const std::wstring& dstPath,
                                    const ByteProgressCallback& progress) const {
    return SendStreamingRequest("GET", FullObjectKey(key), "", L"", dstPath, "", progress);
}

S3Response S3Client::PutObject(const std::string& key, const std::string& data, const std::string& contentType) const {
    return SendRequest("PUT", FullObjectKey(key), "", data, contentType);
}

S3Response S3Client::PutFileObject(const std::string& key,
                                   const std::wstring& srcPath,
                                   const std::string& contentType,
                                   const ByteProgressCallback& progress) const {
    return SendStreamingRequest("PUT", FullObjectKey(key), "", srcPath, L"", contentType, progress);
}

S3Response S3Client::RemoveObject(const std::string& key) const {
    return SendRequest("DELETE", FullObjectKey(key), "", "", "");
}

bool S3Client::ListObjectKeys(const std::string& relSubPrefix,
                              std::vector<std::string>& outRelKeys,
                              std::string* outError) const {
    outRelKeys.clear();
    const std::string fullPrefix = FullObjectKey(relSubPrefix);
    const std::string stripPrefix = cfg_.prefix.empty() ? std::string() : (cfg_.prefix + "/");

    std::string contToken;
    for (int page = 0; page < 64; ++page) {
        if (cancelToken_ && cancelToken_->IsCancelled()) {
            if (outError) *outError = "已取消";
            return false;
        }
        std::string query;
        if (!contToken.empty()) {
            query += "continuation-token=" + UrlEncodePath(contToken, true) + "&";
        }
        query += "list-type=2";
        if (!fullPrefix.empty()) {
            query += "&prefix=" + UrlEncodePath(fullPrefix, true);
        }

        const S3Response r = SendRequest("GET", "", query, "", "");
        if (!r.ok) {
            if (outError) *outError = r.error;
            return false;
        }

        for (std::string k : ExtractAllXmlTagValues(r.body, "Key")) {
            if (!stripPrefix.empty() && k.rfind(stripPrefix, 0) == 0) {
                k.erase(0, stripPrefix.size());
            }
            if (!k.empty()) outRelKeys.push_back(std::move(k));
        }

        const std::string trunc = ExtractXmlTagValue(r.body, "IsTruncated");
        if (trunc != "true") break;
        contToken = UnescapeXmlBasic(ExtractXmlTagValue(r.body, "NextContinuationToken"));
        if (contToken.empty()) break;
    }
    return true;
}

S3Response S3Client::SendRequest(const std::string& method,
                                 const std::string& objectKey,
                                 const std::string& queryCanonical,
                                 const std::string& body,
                                 const std::string& contentType) const {
    S3Response resp;
    if (cancelToken_ && cancelToken_->IsCancelled()) {
        resp.cancelled = true;
        resp.error = "已取消";
        return resp;
    }
    if (cfg_.endpoint.empty() || cfg_.bucket.empty() || cfg_.accessKey.empty() || cfg_.secretKey.empty()) {
        resp.error = "S3 配置不完整";
        return resp;
    }
    if (!parsed_.valid) {
        resp.error = "无效的 Endpoint URL";
        return resp;
    }

    std::string targetHost = parsed_.host;
    std::string canonicalUri = parsed_.basePath;
    if (cfg_.pathStyle) {
        canonicalUri += "/" + UrlEncodePath(cfg_.bucket, true);
        if (!objectKey.empty()) {
            canonicalUri += "/" + UrlEncodePath(objectKey, false);
        } else {
            canonicalUri += "/";
        }
    } else {
        targetHost = cfg_.bucket + "." + parsed_.host;
        canonicalUri += "/";
        if (!objectKey.empty()) {
            canonicalUri += UrlEncodePath(objectKey, false);
        }
    }

    const bool defaultPort = (parsed_.useHttps && parsed_.port == INTERNET_DEFAULT_HTTPS_PORT) ||
                             (!parsed_.useHttps && parsed_.port == INTERNET_DEFAULT_HTTP_PORT);
    std::string hostHeader = targetHost;
    if (!defaultPort) {
        hostHeader += ":" + std::to_string(parsed_.port);
    }

    const std::string payloadHash = Sha256Hex(body);
    if (payloadHash.empty()) {
        resp.error = "SHA-256 计算失败";
        return resp;
    }

    std::string amzDate, dateStamp;
    FormatUtcTimestamps(amzDate, dateStamp);

    std::string canonicalHeaders;
    std::string signedHeaders;
    if (!contentType.empty()) {
        canonicalHeaders =
            "content-type:" + contentType + "\n" +
            "host:" + hostHeader + "\n" +
            "x-amz-content-sha256:" + payloadHash + "\n" +
            "x-amz-date:" + amzDate + "\n";
        signedHeaders = "content-type;host;x-amz-content-sha256;x-amz-date";
    } else {
        canonicalHeaders =
            "host:" + hostHeader + "\n" +
            "x-amz-content-sha256:" + payloadHash + "\n" +
            "x-amz-date:" + amzDate + "\n";
        signedHeaders = "host;x-amz-content-sha256;x-amz-date";
    }

    const std::string canonicalReq =
        method + "\n" +
        canonicalUri + "\n" +
        queryCanonical + "\n" +
        canonicalHeaders + "\n" +
        signedHeaders + "\n" +
        payloadHash;

    const std::string credScope = dateStamp + "/" + cfg_.region + "/s3/aws4_request";
    const std::string stringToSign =
        "AWS4-HMAC-SHA256\n" +
        amzDate + "\n" +
        credScope + "\n" +
        Sha256Hex(canonicalReq);

    std::array<uint8_t, 32> kDate{}, kRegion{}, kService{}, kSigning{}, sigRaw{};
    const std::string secretPrefix = "AWS4" + cfg_.secretKey;
    if (!ComputeHmacSha256Raw(secretPrefix.data(), secretPrefix.size(), dateStamp.data(), dateStamp.size(), kDate) ||
        !ComputeHmacSha256Raw(kDate.data(), kDate.size(), cfg_.region.data(), cfg_.region.size(), kRegion) ||
        !ComputeHmacSha256Raw(kRegion.data(), kRegion.size(), "s3", 2, kService) ||
        !ComputeHmacSha256Raw(kService.data(), kService.size(), "aws4_request", 12, kSigning) ||
        !ComputeHmacSha256Raw(kSigning.data(), kSigning.size(), stringToSign.data(), stringToSign.size(), sigRaw)) {
        resp.error = "AWS SigV4 签名计算失败";
        return resp;
    }

    const std::string signature = BytesToHex(sigRaw.data(), sigRaw.size());
    const std::string authHeader =
        "AWS4-HMAC-SHA256 Credential=" + cfg_.accessKey + "/" + credScope +
        ", SignedHeaders=" + signedHeaders +
        ", Signature=" + signature;

    std::string reqPath = canonicalUri;
    if (!queryCanonical.empty()) {
        reqPath += "?" + queryCanonical;
    }

    std::string connErr;
    if (!EnsureConnected(targetHost, parsed_.port, connErr)) {
        resp.error = connErr;
        return resp;
    }

    const std::wstring wMethod = ReaperBridge::Utf8ToWide(method);
    const std::wstring wPath = ReaperBridge::Utf8ToWide(reqPath);
    const DWORD reqFlags = parsed_.useHttps ? WINHTTP_FLAG_SECURE : 0;

    HINTERNET hRequest = nullptr;
    {
        std::lock_guard<std::mutex> lock(connMutex_);
        if (hConnect_) {
            hRequest = WinHttpOpenRequest(
                static_cast<HINTERNET>(hConnect_), wMethod.c_str(), wPath.c_str(),
                nullptr, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, reqFlags);
        }
    }
    if (!hRequest) {
        resp.error = FormatWinHttpError(GetLastError());
        ResetConnection();
        return resp;
    }

    if (cancelToken_) {
        cancelToken_->RegisterHandle(hRequest);
        if (cancelToken_->IsCancelled()) {
            resp.cancelled = true;
            resp.error = "已取消";
            return resp;
        }
    }

    auto closeReq = [&]() {
        if (cancelToken_) {
            cancelToken_->UnregisterHandle(hRequest);
        } else {
            WinHttpCloseHandle(hRequest);
        }
        hRequest = nullptr;
    };

    std::string headersStr;
    headersStr += "Host: " + hostHeader + "\r\n";
    headersStr += "x-amz-date: " + amzDate + "\r\n";
    headersStr += "x-amz-content-sha256: " + payloadHash + "\r\n";
    headersStr += "Authorization: " + authHeader + "\r\n";
    if (!contentType.empty()) {
        headersStr += "Content-Type: " + contentType + "\r\n";
    }
    const std::wstring wHeaders = ReaperBridge::Utf8ToWide(headersStr);

    const DWORD totalLen = static_cast<DWORD>(body.size());
    const bool streamBody = (totalLen > 65536u);
    BOOL sent = WinHttpSendRequest(
        hRequest,
        wHeaders.c_str(),
        static_cast<DWORD>(wHeaders.size()),
        (!streamBody && totalLen > 0) ? const_cast<char*>(body.data()) : WINHTTP_NO_REQUEST_DATA,
        streamBody ? 0u : totalLen,
        totalLen,
        0);

    if (sent && streamBody) {
        size_t offset = 0;
        while (offset < body.size()) {
            if (cancelToken_ && cancelToken_->IsCancelled()) {
                sent = FALSE;
                break;
            }
            const DWORD chunk = static_cast<DWORD>((std::min)(body.size() - offset, static_cast<size_t>(65536u)));
            DWORD written = 0;
            if (!WinHttpWriteData(hRequest, body.data() + offset, chunk, &written) || written == 0) {
                sent = FALSE;
                break;
            }
            offset += written;
        }
    }

    if (!sent) {
        const DWORD err = GetLastError();
        closeReq();
        if (cancelToken_ && cancelToken_->IsCancelled()) {
            resp.cancelled = true;
            resp.error = "已取消";
        } else {
            resp.error = FormatWinHttpError(err);
            ResetConnection();
        }
        return resp;
    }

    if (!WinHttpReceiveResponse(hRequest, nullptr)) {
        const DWORD err = GetLastError();
        closeReq();
        if (cancelToken_ && cancelToken_->IsCancelled()) {
            resp.cancelled = true;
            resp.error = "已取消";
        } else {
            resp.error = FormatWinHttpError(err);
            ResetConnection();
        }
        return resp;
    }

    DWORD statusCode = 0;
    DWORD statusSize = sizeof(statusCode);
    WinHttpQueryHeaders(
        hRequest,
        WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
        WINHTTP_HEADER_NAME_BY_INDEX,
        &statusCode, &statusSize, WINHTTP_NO_HEADER_INDEX);
    resp.httpStatus = static_cast<int>(statusCode);

    wchar_t etagBuf[128] = {};
    DWORD etagSz = sizeof(etagBuf);
    if (WinHttpQueryHeaders(hRequest, WINHTTP_QUERY_ETAG, WINHTTP_HEADER_NAME_BY_INDEX, etagBuf, &etagSz, WINHTTP_NO_HEADER_INDEX)) {
        resp.etag = ReaperBridge::WideToUtf8(etagBuf);
    }

    if (method != "HEAD") {
        DWORD avail = 0;
        while (WinHttpQueryDataAvailable(hRequest, &avail) && avail > 0) {
            if (cancelToken_ && cancelToken_->IsCancelled()) {
                closeReq();
                resp.cancelled = true;
                resp.error = "已取消";
                return resp;
            }
            const size_t oldSz = resp.body.size();
            resp.body.resize(oldSz + avail);
            DWORD readNow = 0;
            if (!WinHttpReadData(hRequest, resp.body.data() + oldSz, avail, &readNow) || readNow == 0) {
                resp.body.resize(oldSz);
                break;
            }
            resp.body.resize(oldSz + readNow);
        }
    }

    closeReq();

    if (resp.httpStatus >= 200 && resp.httpStatus < 300) {
        resp.ok = true;
    } else {
        const std::string code = ExtractXmlTagValue(resp.body, "Code");
        const std::string msg = ExtractXmlTagValue(resp.body, "Message");
        if (!code.empty() && !msg.empty()) {
            resp.error = "HTTP " + std::to_string(resp.httpStatus) + " (" + code + "): " + msg;
        } else if (!code.empty()) {
            resp.error = "HTTP " + std::to_string(resp.httpStatus) + " (" + code + ")";
        } else {
            resp.error = "HTTP " + std::to_string(resp.httpStatus);
        }
    }
    return resp;
}

S3Response S3Client::SendStreamingRequest(const std::string& method,
                                          const std::string& objectKey,
                                          const std::string& queryCanonical,
                                          const std::wstring& uploadFilePath,
                                          const std::wstring& downloadFilePath,
                                          const std::string& contentType,
                                          const ByteProgressCallback& progress) const {
    S3Response resp;
    if (cancelToken_ && cancelToken_->IsCancelled()) {
        resp.cancelled = true;
        resp.error = "已取消";
        return resp;
    }
    if (cfg_.endpoint.empty() || cfg_.bucket.empty() || cfg_.accessKey.empty() || cfg_.secretKey.empty()) {
        resp.error = "S3 配置不完整";
        return resp;
    }
    if (!parsed_.valid) {
        resp.error = "无效的 Endpoint URL";
        return resp;
    }

    uint64_t uploadSize = 0;
    std::string payloadHash;
    if (!uploadFilePath.empty()) {
        if (!Sha256File(uploadFilePath, payloadHash, &uploadSize) || payloadHash.empty()) {
            resp.error = "读取或校验上传压缩包失败";
            return resp;
        }
        if (uploadSize > 0x7FFFFFFFULL) {
            resp.error = "压缩包超过单文件上传上限";
            return resp;
        }
    } else {
        payloadHash = Sha256Hex("", 0);
    }

    std::string targetHost = parsed_.host;
    std::string canonicalUri = parsed_.basePath;
    if (cfg_.pathStyle) {
        canonicalUri += "/" + UrlEncodePath(cfg_.bucket, true);
        if (!objectKey.empty()) {
            canonicalUri += "/" + UrlEncodePath(objectKey, false);
        } else {
            canonicalUri += "/";
        }
    } else {
        targetHost = cfg_.bucket + "." + parsed_.host;
        canonicalUri += "/";
        if (!objectKey.empty()) {
            canonicalUri += UrlEncodePath(objectKey, false);
        }
    }

    const bool defaultPort = (parsed_.useHttps && parsed_.port == INTERNET_DEFAULT_HTTPS_PORT) ||
                             (!parsed_.useHttps && parsed_.port == INTERNET_DEFAULT_HTTP_PORT);
    std::string hostHeader = targetHost;
    if (!defaultPort) {
        hostHeader += ":" + std::to_string(parsed_.port);
    }

    std::string amzDate, dateStamp;
    FormatUtcTimestamps(amzDate, dateStamp);

    std::string canonicalHeaders;
    std::string signedHeaders;
    if (!contentType.empty()) {
        canonicalHeaders =
            "content-type:" + contentType + "\n" +
            "host:" + hostHeader + "\n" +
            "x-amz-content-sha256:" + payloadHash + "\n" +
            "x-amz-date:" + amzDate + "\n";
        signedHeaders = "content-type;host;x-amz-content-sha256;x-amz-date";
    } else {
        canonicalHeaders =
            "host:" + hostHeader + "\n" +
            "x-amz-content-sha256:" + payloadHash + "\n" +
            "x-amz-date:" + amzDate + "\n";
        signedHeaders = "host;x-amz-content-sha256;x-amz-date";
    }

    const std::string canonicalReq =
        method + "\n" +
        canonicalUri + "\n" +
        queryCanonical + "\n" +
        canonicalHeaders + "\n" +
        signedHeaders + "\n" +
        payloadHash;

    const std::string credScope = dateStamp + "/" + cfg_.region + "/s3/aws4_request";
    const std::string stringToSign =
        "AWS4-HMAC-SHA256\n" +
        amzDate + "\n" +
        credScope + "\n" +
        Sha256Hex(canonicalReq);

    std::array<uint8_t, 32> kDate{}, kRegion{}, kService{}, kSigning{}, sigRaw{};
    const std::string secretPrefix = "AWS4" + cfg_.secretKey;
    if (!ComputeHmacSha256Raw(secretPrefix.data(), secretPrefix.size(), dateStamp.data(), dateStamp.size(), kDate) ||
        !ComputeHmacSha256Raw(kDate.data(), kDate.size(), cfg_.region.data(), cfg_.region.size(), kRegion) ||
        !ComputeHmacSha256Raw(kRegion.data(), kRegion.size(), "s3", 2, kService) ||
        !ComputeHmacSha256Raw(kService.data(), kService.size(), "aws4_request", 12, kSigning) ||
        !ComputeHmacSha256Raw(kSigning.data(), kSigning.size(), stringToSign.data(), stringToSign.size(), sigRaw)) {
        resp.error = "AWS SigV4 签名计算失败";
        return resp;
    }

    const std::string signature = BytesToHex(sigRaw.data(), sigRaw.size());
    const std::string authHeader =
        "AWS4-HMAC-SHA256 Credential=" + cfg_.accessKey + "/" + credScope +
        ", SignedHeaders=" + signedHeaders +
        ", Signature=" + signature;

    std::string reqPath = canonicalUri;
    if (!queryCanonical.empty()) {
        reqPath += "?" + queryCanonical;
    }

    std::string connErr;
    if (!EnsureConnected(targetHost, parsed_.port, connErr)) {
        resp.error = connErr;
        return resp;
    }

    const std::wstring wMethod = ReaperBridge::Utf8ToWide(method);
    const std::wstring wPath = ReaperBridge::Utf8ToWide(reqPath);
    const DWORD reqFlags = parsed_.useHttps ? WINHTTP_FLAG_SECURE : 0;

    HINTERNET hRequest = nullptr;
    {
        std::lock_guard<std::mutex> lock(connMutex_);
        if (hConnect_) {
            hRequest = WinHttpOpenRequest(
                static_cast<HINTERNET>(hConnect_), wMethod.c_str(), wPath.c_str(),
                nullptr, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, reqFlags);
        }
    }
    if (!hRequest) {
        resp.error = FormatWinHttpError(GetLastError());
        ResetConnection();
        return resp;
    }

    if (cancelToken_) {
        cancelToken_->RegisterHandle(hRequest);
        if (cancelToken_->IsCancelled()) {
            resp.cancelled = true;
            resp.error = "已取消";
            return resp;
        }
    }

    auto closeReq = [&]() {
        if (cancelToken_) {
            cancelToken_->UnregisterHandle(hRequest);
        } else {
            WinHttpCloseHandle(hRequest);
        }
        hRequest = nullptr;
    };

    std::string headersStr;
    headersStr += "Host: " + hostHeader + "\r\n";
    headersStr += "x-amz-date: " + amzDate + "\r\n";
    headersStr += "x-amz-content-sha256: " + payloadHash + "\r\n";
    headersStr += "Authorization: " + authHeader + "\r\n";
    if (!contentType.empty()) {
        headersStr += "Content-Type: " + contentType + "\r\n";
    }
    const std::wstring wHeaders = ReaperBridge::Utf8ToWide(headersStr);

    const DWORD totalLen = static_cast<DWORD>(uploadSize);
    BOOL sent = WinHttpSendRequest(
        hRequest,
        wHeaders.c_str(),
        static_cast<DWORD>(wHeaders.size()),
        WINHTTP_NO_REQUEST_DATA,
        0,
        totalLen,
        0);

    if (sent && !uploadFilePath.empty() && uploadSize > 0) {
        HANDLE hSrc = CreateFileW(
            uploadFilePath.c_str(), GENERIC_READ,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
            nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
        if (hSrc == INVALID_HANDLE_VALUE) {
            closeReq();
            resp.error = "无法打开上传压缩包";
            return resp;
        }
        std::vector<char> buf(262144);
        uint64_t sentTotal = 0;
        if (progress) progress(0, uploadSize);
        while (sentTotal < uploadSize) {
            if (cancelToken_ && cancelToken_->IsCancelled()) {
                sent = FALSE;
                break;
            }
            DWORD got = 0;
            if (!ReadFile(hSrc, buf.data(), static_cast<DWORD>(buf.size()), &got, nullptr) || got == 0) {
                sent = FALSE;
                break;
            }
            DWORD off = 0;
            while (off < got) {
                if (cancelToken_ && cancelToken_->IsCancelled()) {
                    sent = FALSE;
                    break;
                }
                DWORD written = 0;
                if (!WinHttpWriteData(hRequest, buf.data() + off, got - off, &written) || written == 0) {
                    sent = FALSE;
                    break;
                }
                off += written;
                sentTotal += written;
                if (progress) progress(sentTotal, uploadSize);
            }
            if (!sent) break;
        }
        CloseHandle(hSrc);
    }

    if (!sent) {
        const DWORD err = GetLastError();
        closeReq();
        if (cancelToken_ && cancelToken_->IsCancelled()) {
            resp.cancelled = true;
            resp.error = "已取消";
        } else {
            resp.error = FormatWinHttpError(err);
            ResetConnection();
        }
        return resp;
    }

    if (!WinHttpReceiveResponse(hRequest, nullptr)) {
        const DWORD err = GetLastError();
        closeReq();
        if (cancelToken_ && cancelToken_->IsCancelled()) {
            resp.cancelled = true;
            resp.error = "已取消";
        } else {
            resp.error = FormatWinHttpError(err);
            ResetConnection();
        }
        return resp;
    }

    DWORD statusCode = 0;
    DWORD statusSize = sizeof(statusCode);
    WinHttpQueryHeaders(
        hRequest,
        WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
        WINHTTP_HEADER_NAME_BY_INDEX,
        &statusCode, &statusSize, WINHTTP_NO_HEADER_INDEX);
    resp.httpStatus = static_cast<int>(statusCode);

    wchar_t lenBuf[64] = {};
    DWORD lenSz = sizeof(lenBuf);
    uint64_t expectedLen = 0;
    if (WinHttpQueryHeaders(hRequest, WINHTTP_QUERY_CONTENT_LENGTH, WINHTTP_HEADER_NAME_BY_INDEX, lenBuf, &lenSz, WINHTTP_NO_HEADER_INDEX)) {
        expectedLen = std::wcstoull(lenBuf, nullptr, 10);
    }

    if (!downloadFilePath.empty() && resp.httpStatus >= 200 && resp.httpStatus < 300) {
        const std::wstring partPath = downloadFilePath + L".part";
        HANDLE hDst = CreateFileW(
            partPath.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (hDst == INVALID_HANDLE_VALUE) {
            closeReq();
            resp.error = "无法创建本地下载文件";
            return resp;
        }
        std::vector<char> buf(262144);
        uint64_t gotTotal = 0;
        bool dlOk = true;
        if (progress) progress(0, expectedLen);
        DWORD avail = 0;
        while (WinHttpQueryDataAvailable(hRequest, &avail) && avail > 0) {
            if (cancelToken_ && cancelToken_->IsCancelled()) {
                dlOk = false;
                break;
            }
            const DWORD want = (std::min)(avail, static_cast<DWORD>(buf.size()));
            DWORD readNow = 0;
            if (!WinHttpReadData(hRequest, buf.data(), want, &readNow) || readNow == 0) {
                dlOk = false;
                break;
            }
            DWORD written = 0;
            if (!WriteFile(hDst, buf.data(), readNow, &written, nullptr) || written != readNow) {
                dlOk = false;
                break;
            }
            gotTotal += readNow;
            if (progress) progress(gotTotal, expectedLen);
        }
        CloseHandle(hDst);
        closeReq();

        if (!dlOk || (cancelToken_ && cancelToken_->IsCancelled())) {
            DeleteFileW(partPath.c_str());
            if (cancelToken_ && cancelToken_->IsCancelled()) {
                resp.cancelled = true;
                resp.error = "已取消";
            } else {
                resp.error = "下载压缩包中断";
                ResetConnection();
            }
            return resp;
        }
        if (!MoveFileExW(partPath.c_str(), downloadFilePath.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
            DeleteFileW(partPath.c_str());
            resp.error = "保存本地压缩包失败";
            return resp;
        }
        resp.ok = true;
        return resp;
    }

    // 读取响应体（用于 PUT 结果或错误 XML）
    DWORD avail = 0;
    while (WinHttpQueryDataAvailable(hRequest, &avail) && avail > 0) {
        if (cancelToken_ && cancelToken_->IsCancelled()) {
            closeReq();
            resp.cancelled = true;
            resp.error = "已取消";
            return resp;
        }
        const size_t oldSz = resp.body.size();
        resp.body.resize(oldSz + avail);
        DWORD readNow = 0;
        if (!WinHttpReadData(hRequest, resp.body.data() + oldSz, avail, &readNow) || readNow == 0) {
            resp.body.resize(oldSz);
            break;
        }
        resp.body.resize(oldSz + readNow);
    }
    closeReq();

    if (resp.httpStatus >= 200 && resp.httpStatus < 300) {
        resp.ok = true;
    } else {
        const std::string code = ExtractXmlTagValue(resp.body, "Code");
        const std::string msg = ExtractXmlTagValue(resp.body, "Message");
        if (!code.empty() && !msg.empty()) {
            resp.error = "HTTP " + std::to_string(resp.httpStatus) + " (" + code + "): " + msg;
        } else if (!code.empty()) {
            resp.error = "HTTP " + std::to_string(resp.httpStatus) + " (" + code + ")";
        } else {
            resp.error = "HTTP " + std::to_string(resp.httpStatus);
        }
    }
    return resp;
}

} // namespace rmf::s3
