#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <vector>

namespace rmf::s3 {

using ByteProgressCallback = std::function<void(uint64_t doneBytes, uint64_t totalBytes)>;

struct S3Config {
    std::string endpoint;   // e.g. "https://s3.us-east-1.amazonaws.com" or "https://<id>.r2.cloudflarestorage.com"
    std::string region = "auto";
    std::string bucket;
    std::string prefix = "reaper-sync";
    std::string accessKey;
    std::string secretKey;
    bool pathStyle = true;
    int timeoutMs = 120000;
};

struct S3Response {
    bool ok = false;
    bool cancelled = false;
    int httpStatus = 0;
    std::string body;
    std::string etag;
    std::string error;
};

// 线程安全取消令牌：Cancel() 会立即关闭全部进行中的 WinHTTP 请求句柄，毫秒级解除阻塞 I/O
class S3CancelToken {
public:
    void Cancel() noexcept;
    bool IsCancelled() const noexcept { return cancelled_.load(std::memory_order_acquire); }

    void RegisterHandle(void* hInternet);
    void UnregisterHandle(void* hInternet);

private:
    std::atomic<bool> cancelled_{false};
    std::mutex mutex_;
    std::vector<void*> activeHandles_;
};

// 基于 Windows CNG (bcrypt.dll) 与 WinHTTP 的零依赖 AWS Signature V4 S3 客户端
std::string Sha256Hex(const void* data, size_t size);
std::string Sha256Hex(const std::string& data);
bool Sha256File(const std::wstring& path, std::string& outHex, uint64_t* outSize = nullptr);

// 使用 Windows DPAPI 保护/解保护本地存储的 S3 Secret Key（与当前 Windows 用户绑定）
std::string ProtectSecretLocal(const std::string& plainUtf8);
std::string UnprotectSecretLocal(const std::string& encoded);

// 单实例复用一条持久 Keep-Alive WinHTTP 会话与连接（并发上传时每工作线程持有一个独立实例）
class S3Client {
public:
    explicit S3Client(S3Config cfg, S3CancelToken* cancelToken = nullptr);
    ~S3Client();

    S3Client(const S3Client&) = delete;
    S3Client& operator=(const S3Client&) = delete;

    S3Response TestConnection() const;
    S3Response HeadObject(const std::string& key) const;
    S3Response DownloadObject(const std::string& key) const;
    S3Response DownloadToFile(const std::string& key,
                              const std::wstring& dstPath,
                              const ByteProgressCallback& progress = nullptr) const;
    S3Response PutObject(const std::string& key, const std::string& data, const std::string& contentType = "application/octet-stream") const;
    S3Response PutFileObject(const std::string& key,
                             const std::wstring& srcPath,
                             const std::string& contentType = "application/gzip",
                             const ByteProgressCallback& progress = nullptr) const;
    S3Response RemoveObject(const std::string& key) const;
    bool ListObjectKeys(const std::string& relSubPrefix,
                        std::vector<std::string>& outRelKeys,
                        std::string* outError = nullptr) const;

    std::string FullObjectKey(const std::string& relKey) const;

private:
    struct ParsedEndpoint {
        bool valid = false;
        bool useHttps = true;
        std::string host;
        uint16_t port = 443;
        std::string basePath;
    };

    bool EnsureConnected(const std::string& targetHost, uint16_t port, std::string& outErr) const;
    void ResetConnection() const noexcept;

    S3Response SendRequest(const std::string& method,
                           const std::string& objectKey,
                           const std::string& queryCanonical,
                           const std::string& body,
                           const std::string& contentType) const;

    S3Response SendStreamingRequest(const std::string& method,
                                    const std::string& objectKey,
                                    const std::string& queryCanonical,
                                    const std::wstring& uploadFilePath,
                                    const std::wstring& downloadFilePath,
                                    const std::string& contentType,
                                    const ByteProgressCallback& progress) const;

    S3Config cfg_;
    ParsedEndpoint parsed_;
    S3CancelToken* cancelToken_ = nullptr;
    mutable std::mutex connMutex_;
    mutable void* hSession_ = nullptr;
    mutable void* hConnect_ = nullptr;
    mutable std::string connectedHost_;
    mutable uint16_t connectedPort_ = 0;
};

} // namespace rmf::s3
