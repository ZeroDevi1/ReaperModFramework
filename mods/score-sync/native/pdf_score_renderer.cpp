#include "pdf_score_renderer.h"

#include <d3d11.h>
#include <dxgi.h>
#include <hstring.h>
#include <objidlbase.h>
#include <roapi.h>

#pragma warning(push)
#pragma warning(disable : 4100 4265 4471 4996)
#include <windows.data.pdf.h>
#include <windows.data.pdf.interop.h>
#pragma warning(pop)

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <cwchar>
#include <deque>
#include <mutex>
#include <thread>
#include <vector>

namespace rmf::score {
namespace {

using PdfDocAsyncOp = __FIAsyncOperation_1_Windows__CData__CPdf__CPdfDocument;
using PdfDocCompletedHandler = __FIAsyncOperationCompletedHandler_1_Windows__CData__CPdf__CPdfDocument;
using ABI::Windows::Data::Pdf::IPdfDocument;
using ABI::Windows::Data::Pdf::IPdfDocumentStatics;
using ABI::Windows::Data::Pdf::IPdfPage;
using ABI::Windows::Foundation::AsyncStatus;
using ABI::Windows::Foundation::IClosable;
using ABI::Windows::Storage::Streams::IRandomAccessStream;

using D3D11CreateDeviceFn = HRESULT(WINAPI*)(IDXGIAdapter*,
                                             D3D_DRIVER_TYPE,
                                             HMODULE,
                                             UINT,
                                             const D3D_FEATURE_LEVEL*,
                                             UINT,
                                             UINT,
                                             ID3D11Device**,
                                             D3D_FEATURE_LEVEL*,
                                             ID3D11DeviceContext**);
using RoInitializeFn = HRESULT(WINAPI*)(RO_INIT_TYPE);
using RoUninitializeFn = void(WINAPI*)();
using RoGetActivationFactoryFn = HRESULT(WINAPI*)(HSTRING, REFIID, void**);
using WindowsCreateStringFn = HRESULT(WINAPI*)(PCNZWCH, UINT32, HSTRING*);
using WindowsDeleteStringFn = HRESULT(WINAPI*)(HSTRING);
using CreateRandomAccessStreamOnFileFn = HRESULT(STDAPICALLTYPE*)(PCWSTR, DWORD, REFIID, void**);

constexpr UINT32 kMaxRasterSidePx = 2200u;     // 平衡 4K 锐度与 PCIe 回读/显存开销（较 3600px 减少 2.68 倍像素）
constexpr size_t kMaxCachedPages = 16;         // 足以整本常驻常见 7-16 页乐谱，来回翻页零重建
constexpr size_t kMaxCacheBytes = 128ULL * 1024 * 1024;

template <typename T>
void SafeRelease(T*& p) noexcept {
    if (p) {
        p->Release();
        p = nullptr;
    }
}

// 敏捷（IAgileObject）WinRT 异步完成处理器：避免在 REAPER STA 主线程上 WaitForSingleObject 死锁
class AgilePdfLoadHandler final : public PdfDocCompletedHandler, public IAgileObject {
public:
    explicit AgilePdfLoadHandler(HANDLE doneEvent) noexcept : doneEvent_(doneEvent) {}

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == __uuidof(IUnknown) || riid == __uuidof(PdfDocCompletedHandler)) {
            *ppv = static_cast<PdfDocCompletedHandler*>(this);
            AddRef();
            return S_OK;
        }
        if (riid == __uuidof(IAgileObject)) {
            *ppv = static_cast<IAgileObject*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }

    ULONG STDMETHODCALLTYPE AddRef() override {
        return refCount_.fetch_add(1, std::memory_order_relaxed) + 1;
    }

    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG next = refCount_.fetch_sub(1, std::memory_order_acq_rel) - 1;
        if (next == 0) delete this;
        return next;
    }

    HRESULT STDMETHODCALLTYPE Invoke(PdfDocAsyncOp* /*asyncInfo*/, AsyncStatus status) override {
        status_.store(static_cast<int>(status), std::memory_order_release);
        if (doneEvent_) SetEvent(doneEvent_);
        return S_OK;
    }

    AsyncStatus Status() const noexcept {
        return static_cast<AsyncStatus>(status_.load(std::memory_order_acquire));
    }

private:
    std::atomic<ULONG> refCount_{1};
    std::atomic<int> status_{static_cast<int>(AsyncStatus::Started)};
    HANDLE doneEvent_ = nullptr;
};

struct DarkToneLut {
    std::array<uint8_t, 256> b{};
    std::array<uint8_t, 256> g{};
    std::array<uint8_t, 256> r{};

    DarkToneLut() noexcept {
        constexpr int kBgB = 43, kBgG = 37, kBgR = 35;
        constexpr int kFgB = 242, kFgG = 237, kFgR = 234;
        for (int lum = 0; lum < 256; ++lum) {
            const int ink = 255 - lum;
            b[static_cast<size_t>(lum)] = static_cast<uint8_t>(kBgB + (ink * (kFgB - kBgB) + 127) / 255);
            g[static_cast<size_t>(lum)] = static_cast<uint8_t>(kBgG + (ink * (kFgG - kBgG) + 127) / 255);
            r[static_cast<size_t>(lum)] = static_cast<uint8_t>(kBgR + (ink * (kFgR - kBgR) + 127) / 255);
        }
    }
};

// 256 级整数 LUT 暗色工作室色调映射（在后台光栅化线程运行，零浮点开销）
void CopyAndToneMapRows(const uint8_t* src,
                        UINT32 srcPitch,
                        uint8_t* dst,
                        UINT32 width,
                        UINT32 height,
                        bool darkTheme) noexcept {
    const UINT32 dstPitch = width * 4u;
    if (!darkTheme) {
        if (srcPitch == dstPitch) {
            std::memcpy(dst, src, static_cast<size_t>(dstPitch) * height);
        } else {
            for (UINT32 y = 0; y < height; ++y) {
                std::memcpy(dst + static_cast<size_t>(y) * dstPitch,
                            src + static_cast<size_t>(y) * srcPitch,
                            dstPitch);
            }
        }
        return;
    }

    static const DarkToneLut kLut;
    for (UINT32 y = 0; y < height; ++y) {
        const uint8_t* sRow = src + static_cast<size_t>(y) * srcPitch;
        uint8_t* dRow = dst + static_cast<size_t>(y) * dstPitch;
        for (UINT32 x = 0; x < width; ++x) {
            const uint8_t* sp = sRow + static_cast<size_t>(x) * 4;
            uint8_t* dp = dRow + static_cast<size_t>(x) * 4;
            const int b = sp[0];
            const int g = sp[1];
            const int r = sp[2];
            const int mx = (r >= g) ? ((r >= b) ? r : b) : ((g >= b) ? g : b);
            const int mn = (r <= g) ? ((r <= b) ? r : b) : ((g <= b) ? g : b);

            if (mx - mn <= 26) {
                const size_t lum = static_cast<size_t>((r * 77 + g * 150 + b * 29) >> 8);
                dp[0] = kLut.b[lum];
                dp[1] = kLut.g[lum];
                dp[2] = kLut.r[lum];
                dp[3] = 255;
            } else {
                dp[0] = static_cast<uint8_t>(std::clamp(((255 - b) * 7 + b * 3) / 10 + 48, 35, 250));
                dp[1] = static_cast<uint8_t>(std::clamp(((255 - g) * 7 + g * 3) / 10 + 48, 35, 250));
                dp[2] = static_cast<uint8_t>(std::clamp(((255 - r) * 7 + r * 3) / 10 + 48, 35, 250));
                dp[3] = 255;
            }
        }
    }
}

struct CachedPageBitmap {
    int pageIndex = -1;
    UINT32 pixW = 0;
    UINT32 pixH = 0;
    bool darkTheme = false;
    uint64_t lastUsedFrame = 0;
    size_t byteSize = 0;
    ID2D1Bitmap* bitmap = nullptr;
};

struct RasterRequest {
    uint64_t docGen = 0;
    int pageIndex = -1;
    UINT32 width = 0;
    UINT32 height = 0;
    bool darkTheme = false;
    bool highPriority = false; // true = 当前视口可见页, false = 邻页预取
    IPdfPage* page = nullptr;  // AddRef 持有，确保后台执行期间指针有效
};

struct ReadyPageBuffer {
    uint64_t docGen = 0;
    int pageIndex = -1;
    UINT32 width = 0;
    UINT32 height = 0;
    bool darkTheme = false;
    std::vector<uint8_t> bgra;
};

struct PendingDocLoad {
    uint64_t loadId = 0;
    std::wstring pdfPath;
    MuseScorePositionMap posMap;
    float viewW = 1000.0f;
    double dpiScale = 1.0;
    double zoom = 1.0;
    bool darkTheme = false;
    std::function<void(bool)> onLoaded;
};

struct ReadyDocBundle {
    uint64_t loadId = 0;
    bool ok = false;
    std::wstring pdfPath;
    MuseScorePositionMap posMap;
    IRandomAccessStream* stream = nullptr;
    IPdfDocument* pdfDoc = nullptr;
    std::vector<IPdfPage*> pages;
    std::vector<std::pair<float, float>> pageSizesDip;
    bool hasPage0 = false;
    ReadyPageBuffer page0Buf;
    std::function<void(bool)> onLoaded;

    void ReleaseComHandles() noexcept {
        for (auto*& p : pages) {
            if (p) {
                IClosable* closable = nullptr;
                if (SUCCEEDED(p->QueryInterface(__uuidof(IClosable), reinterpret_cast<void**>(&closable))) && closable) {
                    closable->Close();
                    closable->Release();
                }
                p->Release();
                p = nullptr;
            }
        }
        pages.clear();
        SafeRelease(pdfDoc);
        if (stream) {
            IClosable* closable = nullptr;
            if (SUCCEEDED(stream->QueryInterface(__uuidof(IClosable), reinterpret_cast<void**>(&closable))) && closable) {
                closable->Close();
                closable->Release();
            }
            stream->Release();
            stream = nullptr;
        }
    }
};

void ComputePage0RasterSize(float viewW,
                            double dpiScale,
                            double zoom,
                            float page0WDip,
                            float page0HDip,
                            UINT32& outW,
                            UINT32& outH) noexcept {
    const double dpi = (dpiScale >= 0.75 && dpiScale <= 4.0) ? dpiScale : 1.0;
    const double zm = std::clamp(zoom, 0.55, 1.85);
    const double viewLogicW = static_cast<double>((std::max)(1.0f, viewW)) / dpi;
    const double refW = (std::max)(200.0, static_cast<double>(page0WDip));
    const double targetBaseLogicW = std::clamp(viewLogicW - 64.0, 680.0, 1140.0);
    const double baseFitScale = std::clamp(targetBaseLogicW / refW, 0.55, 1.45);
    const double pxPerDip = baseFitScale * zm * dpi;

    double w = (std::max)(64.0, std::round(static_cast<double>(page0WDip) * pxPerDip));
    double h = (std::max)(64.0, std::round(static_cast<double>(page0HDip) * pxPerDip));
    w = std::ceil(w / 16.0) * 16.0;
    h = std::ceil(h / 16.0) * 16.0;
    const double maxSide = (std::max)(w, h);
    if (maxSide > static_cast<double>(kMaxRasterSidePx)) {
        const double sc = static_cast<double>(kMaxRasterSidePx) / maxSide;
        w = (std::max)(64.0, std::round(w * sc));
        h = (std::max)(64.0, std::round(h * sc));
    }
    outW = static_cast<UINT32>(w);
    outH = static_cast<UINT32>(h);
}

} // namespace

struct PdfScoreRenderer::Impl {
    HMODULE d3d11Mod = nullptr;
    HMODULE pdfMod = nullptr;
    HMODULE combaseMod = nullptr;
    HMODULE shcoreMod = nullptr;

    D3D11CreateDeviceFn pD3D11CreateDevice = nullptr;
    PFN_PDF_CREATE_RENDERER pPdfCreateRenderer = nullptr;
    RoInitializeFn pRoInitialize = nullptr;
    RoUninitializeFn pRoUninitialize = nullptr;
    RoGetActivationFactoryFn pRoGetActivationFactory = nullptr;
    WindowsCreateStringFn pWindowsCreateString = nullptr;
    WindowsDeleteStringFn pWindowsDeleteString = nullptr;
    CreateRandomAccessStreamOnFileFn pCreateRandomAccessStreamOnFile = nullptr;

    bool roInitializedByUs = false;

    // 仅由 UI 线程持有和关闭的 PDF 文档与页面句柄（IPdfPage 为 Agile，可安全 AddRef 交由后台光栅化）
    IRandomAccessStream* docStream = nullptr;
    IPdfDocument* pdfDoc = nullptr;
    std::vector<IPdfPage*> pages;

    // UI 线程侧 GPU D2D 位图 LRU 缓存
    std::vector<CachedPageBitmap> pageCache;
    size_t totalCacheBytes = 0;

    // 后台光栅化线程独占 D3D11 / IPdfRendererNative 与可复用纹理池（彻底零 UI 线程阻塞）
    std::mutex queueMutex;
    std::condition_variable queueCv;
    std::condition_variable idleCv;
    std::thread worker;
    bool workerStarted = false;
    bool workerStopping = false;
    bool workerBusy = false;
    std::atomic<uint64_t> docGeneration{1};
    std::atomic<uint64_t> latestLoadId{0};
    bool hasPendingDocLoad = false;
    PendingDocLoad pendingDocLoad{};
    bool hasReadyDocBundle = false;
    ReadyDocBundle readyDocBundle{};
    std::deque<RasterRequest> pendingQueue;
    RasterRequest activeReq{};
    std::deque<ReadyPageBuffer> readyQueue;
    std::function<void()> onPageReady;

    // 后台线程私有图形资源
    ID3D11Device* workerD3dDevice = nullptr;
    ID3D11DeviceContext* workerD3dCtx = nullptr;
    IPdfRendererNative* workerPdfRenderer = nullptr;
    ID3D11Texture2D* scratchGpuTex = nullptr;
    ID3D11Texture2D* scratchStgTex = nullptr;
    UINT32 scratchW = 0;
    UINT32 scratchH = 0;

    void ClearCache() noexcept {
        for (auto& c : pageCache) SafeRelease(c.bitmap);
        pageCache.clear();
        totalCacheBytes = 0;
    }

    void ReleaseWorkerResources() noexcept {
        SafeRelease(scratchStgTex);
        SafeRelease(scratchGpuTex);
        scratchW = 0;
        scratchH = 0;
        SafeRelease(workerPdfRenderer);
        SafeRelease(workerD3dCtx);
        SafeRelease(workerD3dDevice);
    }

    bool EnsureWorkerGraphics() {
        if (workerD3dDevice && workerD3dCtx && workerPdfRenderer) return true;
        ReleaseWorkerResources();
        if (!pD3D11CreateDevice || !pPdfCreateRenderer) return false;

        static constexpr D3D_FEATURE_LEVEL kLevels[] = {
            D3D_FEATURE_LEVEL_11_1,
            D3D_FEATURE_LEVEL_11_0,
            D3D_FEATURE_LEVEL_10_1,
            D3D_FEATURE_LEVEL_10_0,
            D3D_FEATURE_LEVEL_9_3,
            D3D_FEATURE_LEVEL_9_1,
        };
        const UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT;
        HRESULT hr = pD3D11CreateDevice(
            nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, flags,
            kLevels, static_cast<UINT>(std::size(kLevels)), D3D11_SDK_VERSION,
            &workerD3dDevice, nullptr, &workerD3dCtx);
        if (FAILED(hr) || !workerD3dDevice || !workerD3dCtx) {
            SafeRelease(workerD3dCtx);
            SafeRelease(workerD3dDevice);
            hr = pD3D11CreateDevice(
                nullptr, D3D_DRIVER_TYPE_WARP, nullptr, flags,
                kLevels, static_cast<UINT>(std::size(kLevels)), D3D11_SDK_VERSION,
                &workerD3dDevice, nullptr, &workerD3dCtx);
        }
        if (FAILED(hr) || !workerD3dDevice || !workerD3dCtx) {
            ReleaseWorkerResources();
            return false;
        }

        IDXGIDevice* dxgiDev = nullptr;
        hr = workerD3dDevice->QueryInterface(__uuidof(IDXGIDevice), reinterpret_cast<void**>(&dxgiDev));
        if (FAILED(hr) || !dxgiDev) {
            ReleaseWorkerResources();
            return false;
        }

        hr = pPdfCreateRenderer(dxgiDev, &workerPdfRenderer);
        dxgiDev->Release();
        if (FAILED(hr) || !workerPdfRenderer) {
            ReleaseWorkerResources();
            return false;
        }
        return true;
    }

    bool EnsureScratchTextures(UINT32 width, UINT32 height) {
        const bool needResize = (!scratchGpuTex || !scratchStgTex ||
                                 width > scratchW || height > scratchH ||
                                 (scratchW > width * 2 && scratchW > 1200u) ||
                                 (scratchH > height * 2 && scratchH > 1200u));
        if (!needResize) return true;

        SafeRelease(scratchStgTex);
        SafeRelease(scratchGpuTex);
        scratchW = 0;
        scratchH = 0;

        const UINT32 allocW = (std::min)(kMaxRasterSidePx, (std::max)(width, 256u));
        const UINT32 allocH = (std::min)(kMaxRasterSidePx, (std::max)(height, 256u));

        D3D11_TEXTURE2D_DESC gpuDesc{};
        gpuDesc.Width = allocW;
        gpuDesc.Height = allocH;
        gpuDesc.MipLevels = 1;
        gpuDesc.ArraySize = 1;
        gpuDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        gpuDesc.SampleDesc.Count = 1;
        gpuDesc.Usage = D3D11_USAGE_DEFAULT;
        gpuDesc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;

        if (FAILED(workerD3dDevice->CreateTexture2D(&gpuDesc, nullptr, &scratchGpuTex)) || !scratchGpuTex) {
            return false;
        }

        D3D11_TEXTURE2D_DESC stgDesc = gpuDesc;
        stgDesc.Usage = D3D11_USAGE_STAGING;
        stgDesc.BindFlags = 0;
        stgDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;

        if (FAILED(workerD3dDevice->CreateTexture2D(&stgDesc, nullptr, &scratchStgTex)) || !scratchStgTex) {
            SafeRelease(scratchGpuTex);
            return false;
        }

        scratchW = allocW;
        scratchH = allocH;
        return true;
    }

    bool RasterizePageOnWorker(const RasterRequest& req, ReadyPageBuffer& out) {
        if (!req.page || req.width < 64u || req.height < 64u) return false;
        if (!EnsureWorkerGraphics()) return false;
        if (!EnsureScratchTextures(req.width, req.height)) return false;

        IDXGISurface* surface = nullptr;
        HRESULT hr = scratchGpuTex->QueryInterface(__uuidof(IDXGISurface), reinterpret_cast<void**>(&surface));
        if (FAILED(hr) || !surface) return false;

        PDF_RENDER_PARAMS params = PdfRenderParams(
            D2D_RECT_F{0.0f, 0.0f, 0.0f, 0.0f},
            req.width,
            req.height,
            D2D_COLOR_F{1.0f, 1.0f, 1.0f, 1.0f},
            TRUE);

        hr = workerPdfRenderer->RenderPageToSurface(req.page, surface, POINT{0, 0}, &params);
        surface->Release();
        if (FAILED(hr)) {
            if (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET) {
                ReleaseWorkerResources();
            }
            return false;
        }

        D3D11_BOX srcBox{0u, 0u, 0u, req.width, req.height, 1u};
        workerD3dCtx->CopySubresourceRegion(scratchStgTex, 0, 0, 0, 0, scratchGpuTex, 0, &srcBox);

        D3D11_MAPPED_SUBRESOURCE mapped{};
        hr = workerD3dCtx->Map(scratchStgTex, 0, D3D11_MAP_READ, 0, &mapped);
        if (FAILED(hr) || !mapped.pData) return false;

        out.docGen = req.docGen;
        out.pageIndex = req.pageIndex;
        out.width = req.width;
        out.height = req.height;
        out.darkTheme = req.darkTheme;
        out.bgra.resize(static_cast<size_t>(req.width) * static_cast<size_t>(req.height) * 4u);

        CopyAndToneMapRows(static_cast<const uint8_t*>(mapped.pData), mapped.RowPitch,
                           out.bgra.data(), req.width, req.height, req.darkTheme);

        workerD3dCtx->Unmap(scratchStgTex, 0);
        return true;
    }

    bool OpenPdfFromPath(const std::wstring& pdfPath,
                         IRandomAccessStream*& outStream,
                         IPdfDocument*& outDoc,
                         std::vector<IPdfPage*>& outPages,
                         std::vector<std::pair<float, float>>& outSizes) {
        outStream = nullptr;
        outDoc = nullptr;
        outPages.clear();
        outSizes.clear();
        if (pdfPath.empty() || !pCreateRandomAccessStreamOnFile || !pWindowsCreateString ||
            !pRoGetActivationFactory || !pWindowsDeleteString) {
            return false;
        }

        IRandomAccessStream* stream = nullptr;
        HRESULT hr = pCreateRandomAccessStreamOnFile(
            pdfPath.c_str(), STGM_READ, __uuidof(IRandomAccessStream), reinterpret_cast<void**>(&stream));
        if (FAILED(hr) || !stream) return false;

        HSTRING className = nullptr;
        const wchar_t* rcName = RuntimeClass_Windows_Data_Pdf_PdfDocument;
        hr = pWindowsCreateString(rcName, static_cast<UINT32>(wcslen(rcName)), &className);
        if (FAILED(hr) || !className) {
            stream->Release();
            return false;
        }

        IPdfDocumentStatics* statics = nullptr;
        hr = pRoGetActivationFactory(className, __uuidof(IPdfDocumentStatics), reinterpret_cast<void**>(&statics));
        pWindowsDeleteString(className);
        if (FAILED(hr) || !statics) {
            stream->Release();
            return false;
        }

        PdfDocAsyncOp* asyncOp = nullptr;
        hr = statics->LoadFromStreamAsync(stream, &asyncOp);
        statics->Release();
        if (FAILED(hr) || !asyncOp) {
            stream->Release();
            return false;
        }

        HANDLE doneEvt = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (!doneEvt) {
            asyncOp->Release();
            stream->Release();
            return false;
        }

        auto* handler = new AgilePdfLoadHandler(doneEvt);
        hr = asyncOp->put_Completed(handler);
        if (SUCCEEDED(hr)) {
            WaitForSingleObject(doneEvt, 15000);
        }

        IPdfDocument* pdfDoc = nullptr;
        if (SUCCEEDED(hr) && handler->Status() == AsyncStatus::Completed) {
            hr = asyncOp->GetResults(&pdfDoc);
        } else {
            hr = E_FAIL;
        }

        handler->Release();
        CloseHandle(doneEvt);
        asyncOp->Release();

        if (FAILED(hr) || !pdfDoc) {
            stream->Release();
            return false;
        }

        UINT32 pageCount = 0;
        hr = pdfDoc->get_PageCount(&pageCount);
        if (FAILED(hr) || pageCount == 0 || pageCount > 2048) {
            pdfDoc->Release();
            stream->Release();
            return false;
        }

        outPages.reserve(pageCount);
        outSizes.reserve(pageCount);
        for (UINT32 i = 0; i < pageCount; ++i) {
            IPdfPage* pg = nullptr;
            if (FAILED(pdfDoc->GetPage(i, &pg)) || !pg) {
                for (auto* p : outPages) p->Release();
                outPages.clear();
                outSizes.clear();
                pdfDoc->Release();
                stream->Release();
                return false;
            }
            ABI::Windows::Foundation::Size sz{};
            pg->get_Size(&sz);
            const float w = (sz.Width > 10.0f) ? sz.Width : 793.7f;
            const float h = (sz.Height > 10.0f) ? sz.Height : 1122.5f;
            outPages.push_back(pg);
            outSizes.emplace_back(w, h);
        }

        outStream = stream;
        outDoc = pdfDoc;
        return true;
    }

    void WorkerLoop() {
        bool workerRo = false;
        if (pRoInitialize) {
            const HRESULT r = pRoInitialize(RO_INIT_MULTITHREADED);
            workerRo = (r == S_OK || r == S_FALSE);
        }
        // 线程启动即预热 D3D11 + IPdfRendererNative，消除首次关联原谱时的 150ms+ 冷启动卡顿
        EnsureWorkerGraphics();

        while (true) {
            bool doDocLoad = false;
            PendingDocLoad docLoad{};
            RasterRequest req{};
            {
                std::unique_lock<std::mutex> lock(queueMutex);
                queueCv.wait(lock, [this]() { return workerStopping || hasPendingDocLoad || !pendingQueue.empty(); });
                if (workerStopping) break;

                if (hasPendingDocLoad) {
                    doDocLoad = true;
                    docLoad = std::move(pendingDocLoad);
                    hasPendingDocLoad = false;
                    workerBusy = true;
                } else {
                    // 优先取可见页（highPriority），再取邻页预取任务
                    auto pick = pendingQueue.begin();
                    for (auto it = pendingQueue.begin(); it != pendingQueue.end(); ++it) {
                        if (it->highPriority) {
                            pick = it;
                            break;
                        }
                    }
                    req = *pick;
                    pendingQueue.erase(pick);
                    activeReq = req;
                    workerBusy = true;
                }
            }

            if (doDocLoad) {
                ReadyDocBundle bundle{};
                bundle.loadId = docLoad.loadId;
                bundle.pdfPath = std::move(docLoad.pdfPath);
                bundle.posMap = std::move(docLoad.posMap);
                bundle.onLoaded = std::move(docLoad.onLoaded);

                if (!workerStopping && docLoad.loadId == latestLoadId.load(std::memory_order_acquire)) {
                    if (OpenPdfFromPath(bundle.pdfPath, bundle.stream, bundle.pdfDoc, bundle.pages, bundle.pageSizesDip)) {
                        bundle.ok = true;
                        bundle.posMap.NormalizeToPageDips(bundle.pageSizesDip);
                        // 在后台顺带预光栅化第 1 页，提交到主线程首帧即高清出图（零白屏闪烁）
                        if (!bundle.pages.empty() && !workerStopping &&
                            docLoad.loadId == latestLoadId.load(std::memory_order_acquire)) {
                            UINT32 w0 = 0, h0 = 0;
                            ComputePage0RasterSize(docLoad.viewW, docLoad.dpiScale, docLoad.zoom,
                                                   bundle.pageSizesDip[0].first, bundle.pageSizesDip[0].second,
                                                   w0, h0);
                            RasterRequest r0{0, 0, w0, h0, docLoad.darkTheme, true, bundle.pages[0]};
                            if (RasterizePageOnWorker(r0, bundle.page0Buf)) {
                                bundle.hasPage0 = true;
                            }
                        }
                    }
                }

                std::function<void()> notifyCb;
                {
                    std::lock_guard<std::mutex> lock(queueMutex);
                    workerBusy = false;
                    if (!workerStopping && bundle.loadId == latestLoadId.load(std::memory_order_acquire)) {
                        if (hasReadyDocBundle) readyDocBundle.ReleaseComHandles();
                        readyDocBundle = std::move(bundle);
                        hasReadyDocBundle = true;
                        notifyCb = onPageReady;
                    } else {
                        bundle.ReleaseComHandles();
                    }
                    idleCv.notify_all();
                }
                if (notifyCb) notifyCb();
                continue;
            }

            ReadyPageBuffer buf;
            bool ok = false;
            if (!workerStopping && req.docGen == docGeneration.load(std::memory_order_acquire)) {
                ok = RasterizePageOnWorker(req, buf);
            }
            if (req.page) req.page->Release();

            std::function<void()> notifyCb;
            {
                std::lock_guard<std::mutex> lock(queueMutex);
                activeReq = {};
                workerBusy = false;
                if (ok && !workerStopping && buf.docGen == docGeneration.load(std::memory_order_acquire)) {
                    // 若队列中已有同一页的旧尺寸成品，替换之避免积压
                    bool replaced = false;
                    for (auto& ex : readyQueue) {
                        if (ex.pageIndex == buf.pageIndex) {
                            ex = std::move(buf);
                            replaced = true;
                            break;
                        }
                    }
                    if (!replaced) {
                        if (readyQueue.size() >= 12) readyQueue.pop_front();
                        readyQueue.push_back(std::move(buf));
                    }
                    notifyCb = onPageReady;
                }
                idleCv.notify_all();
            }

            if (notifyCb) notifyCb();
        }

        ReleaseWorkerResources();
        if (workerRo && pRoUninitialize) pRoUninitialize();
    }

    void EnsureWorkerStarted() {
        std::lock_guard<std::mutex> lock(queueMutex);
        if (!workerStarted && !workerStopping) {
            workerStarted = true;
            worker = std::thread([this]() { WorkerLoop(); });
        }
    }

    void CancelAndWaitForWorkerIdle() {
        docGeneration.fetch_add(1, std::memory_order_acq_rel);
        latestLoadId.fetch_add(1, std::memory_order_acq_rel);
        std::unique_lock<std::mutex> lock(queueMutex);
        hasPendingDocLoad = false;
        if (hasReadyDocBundle) {
            readyDocBundle.ReleaseComHandles();
            hasReadyDocBundle = false;
        }
        for (auto& req : pendingQueue) {
            if (req.page) req.page->Release();
        }
        pendingQueue.clear();
        readyQueue.clear();
        if (workerStarted) {
            idleCv.wait(lock, [this]() { return !workerBusy; });
        }
    }

    void StopWorker() {
        {
            std::lock_guard<std::mutex> lock(queueMutex);
            workerStopping = true;
            hasPendingDocLoad = false;
            if (hasReadyDocBundle) {
                readyDocBundle.ReleaseComHandles();
                hasReadyDocBundle = false;
            }
            for (auto& req : pendingQueue) {
                if (req.page) req.page->Release();
            }
            pendingQueue.clear();
            readyQueue.clear();
        }
        docGeneration.fetch_add(1, std::memory_order_acq_rel);
        latestLoadId.fetch_add(1, std::memory_order_acq_rel);
        queueCv.notify_all();
        if (worker.joinable()) {
            worker.join();
        }
        workerStarted = false;
        workerStopping = false;
    }

    void EnqueuePageRaster(int pageIndex, UINT32 w, UINT32 h, bool darkTheme, bool highPriority) {
        if (pageIndex < 0 || pageIndex >= static_cast<int>(pages.size())) return;
        IPdfPage* page = pages[static_cast<size_t>(pageIndex)];
        if (!page) return;
        EnsureWorkerStarted();

        const uint64_t gen = docGeneration.load(std::memory_order_acquire);
        std::lock_guard<std::mutex> lock(queueMutex);
        if (workerStopping) return;

        // 已在执行完全相同的任务则跳过
        if (workerBusy && activeReq.docGen == gen && activeReq.pageIndex == pageIndex &&
            activeReq.width == w && activeReq.height == h && activeReq.darkTheme == darkTheme) {
            return;
        }
        // 已在待上传队列中则跳过
        for (const auto& r : readyQueue) {
            if (r.docGen == gen && r.pageIndex == pageIndex &&
                r.width == w && r.height == h && r.darkTheme == darkTheme) {
                return;
            }
        }
        // 已在待执行队列中：更新尺寸/优先级，不重复排队
        for (auto& q : pendingQueue) {
            if (q.pageIndex == pageIndex) {
                q.docGen = gen;
                q.width = w;
                q.height = h;
                q.darkTheme = darkTheme;
                if (highPriority) q.highPriority = true;
                return;
            }
        }

        page->AddRef();
        RasterRequest req{gen, pageIndex, w, h, darkTheme, highPriority, page};
        if (highPriority) {
            pendingQueue.push_front(req);
        } else {
            pendingQueue.push_back(req);
        }
        queueCv.notify_one();
    }

    void ClearDoc() noexcept {
        CancelAndWaitForWorkerIdle();
        ClearCache();
        for (auto*& p : pages) {
            if (p) {
                IClosable* closable = nullptr;
                if (SUCCEEDED(p->QueryInterface(__uuidof(IClosable), reinterpret_cast<void**>(&closable))) && closable) {
                    closable->Close();
                    closable->Release();
                }
                p->Release();
                p = nullptr;
            }
        }
        pages.clear();
        SafeRelease(pdfDoc);
        if (docStream) {
            IClosable* closable = nullptr;
            if (SUCCEEDED(docStream->QueryInterface(__uuidof(IClosable), reinterpret_cast<void**>(&closable))) && closable) {
                closable->Close();
                closable->Release();
            }
            docStream->Release();
            docStream = nullptr;
        }
    }

    void InsertOrReplaceCachedBitmap(int pageIndex,
                                     UINT32 w,
                                     UINT32 h,
                                     bool darkTheme,
                                     uint64_t frameId,
                                     ID2D1Bitmap* bmp) {
        if (!bmp) return;
        const size_t bytes = static_cast<size_t>(w) * static_cast<size_t>(h) * 4u;

        bool replaced = false;
        for (auto& c : pageCache) {
            if (c.pageIndex == pageIndex) {
                totalCacheBytes = (totalCacheBytes >= c.byteSize) ? (totalCacheBytes - c.byteSize) : 0;
                SafeRelease(c.bitmap);
                c.pixW = w;
                c.pixH = h;
                c.darkTheme = darkTheme;
                c.lastUsedFrame = frameId;
                c.byteSize = bytes;
                c.bitmap = bmp;
                totalCacheBytes += bytes;
                replaced = true;
                break;
            }
        }
        if (!replaced) {
            pageCache.push_back(CachedPageBitmap{pageIndex, w, h, darkTheme, frameId, bytes, bmp});
            totalCacheBytes += bytes;
        }

        // 按页数与显存字节上限淘汰最久未用页
        while ((pageCache.size() > kMaxCachedPages || totalCacheBytes > kMaxCacheBytes) && pageCache.size() > 3) {
            auto oldest = std::min_element(
                pageCache.begin(), pageCache.end(),
                [](const CachedPageBitmap& a, const CachedPageBitmap& b) {
                    return a.lastUsedFrame < b.lastUsedFrame;
                });
            if (oldest == pageCache.end()) break;
            totalCacheBytes = (totalCacheBytes >= oldest->byteSize) ? (totalCacheBytes - oldest->byteSize) : 0;
            SafeRelease(oldest->bitmap);
            pageCache.erase(oldest);
        }
    }
};

// ============================================================================
// MeasureRenderBox 插值
// ============================================================================
float PdfScoreRenderer::MeasureRenderBox::UToX(double u) const noexcept {
    u = std::clamp(u, 0.0, 1.0);
    if (uAnchors.size() >= 2) {
        if (u <= uAnchors.front().first) return uAnchors.front().second;
        if (u >= uAnchors.back().first) return uAnchors.back().second;
        auto it = std::lower_bound(
            uAnchors.begin(), uAnchors.end(), u,
            [](const std::pair<double, float>& a, double val) { return a.first < val; });
        if (it != uAnchors.end() && std::abs(it->first - u) < 1e-6) return it->second;
        if (it != uAnchors.begin() && it != uAnchors.end()) {
            const auto& p0 = *(it - 1);
            const auto& p1 = *it;
            const double du = (std::max)(1e-6, p1.first - p0.first);
            const double t = std::clamp((u - p0.first) / du, 0.0, 1.0);
            return static_cast<float>(p0.second + (p1.second - p0.second) * t);
        }
    }
    return static_cast<float>(left + (right - left) * u);
}

double PdfScoreRenderer::MeasureRenderBox::XToU(float docX) const noexcept {
    if (uAnchors.size() >= 2) {
        if (docX <= uAnchors.front().second) return uAnchors.front().first;
        if (docX >= uAnchors.back().second) return uAnchors.back().first;
        auto it = std::lower_bound(
            uAnchors.begin(), uAnchors.end(), docX,
            [](const std::pair<double, float>& a, float x) { return a.second < x; });
        if (it != uAnchors.begin() && it != uAnchors.end()) {
            const auto& p0 = *(it - 1);
            const auto& p1 = *it;
            const float dx = (std::max)(0.01f, p1.second - p0.second);
            const double t = std::clamp(static_cast<double>(docX - p0.second) / static_cast<double>(dx), 0.0, 1.0);
            return p0.first + (p1.first - p0.first) * t;
        }
    }
    const float dx = (std::max)(1.0f, right - left);
    return std::clamp(static_cast<double>(docX - left) / static_cast<double>(dx), 0.0, 1.0);
}

// ============================================================================
// PdfScoreRenderer 公共实现
// ============================================================================
PdfScoreRenderer::PdfScoreRenderer() : impl_(new Impl()) {}

PdfScoreRenderer::~PdfScoreRenderer() {
    Shutdown();
    delete impl_;
    impl_ = nullptr;
}

bool PdfScoreRenderer::Initialize() {
    if (backendReady_) return true;
    if (!impl_) return false;

    impl_->d3d11Mod = LoadLibraryW(L"d3d11.dll");
    impl_->pdfMod = LoadLibraryW(L"windows.data.pdf.dll");
    impl_->combaseMod = LoadLibraryW(L"combase.dll");
    impl_->shcoreMod = LoadLibraryW(L"shcore.dll");

    if (!impl_->d3d11Mod || !impl_->pdfMod || !impl_->combaseMod || !impl_->shcoreMod) {
        Shutdown();
        return false;
    }

    impl_->pD3D11CreateDevice = reinterpret_cast<D3D11CreateDeviceFn>(GetProcAddress(impl_->d3d11Mod, "D3D11CreateDevice"));
    impl_->pPdfCreateRenderer = reinterpret_cast<PFN_PDF_CREATE_RENDERER>(GetProcAddress(impl_->pdfMod, "PdfCreateRenderer"));
    impl_->pRoInitialize = reinterpret_cast<RoInitializeFn>(GetProcAddress(impl_->combaseMod, "RoInitialize"));
    impl_->pRoUninitialize = reinterpret_cast<RoUninitializeFn>(GetProcAddress(impl_->combaseMod, "RoUninitialize"));
    impl_->pRoGetActivationFactory = reinterpret_cast<RoGetActivationFactoryFn>(GetProcAddress(impl_->combaseMod, "RoGetActivationFactory"));
    impl_->pWindowsCreateString = reinterpret_cast<WindowsCreateStringFn>(GetProcAddress(impl_->combaseMod, "WindowsCreateString"));
    impl_->pWindowsDeleteString = reinterpret_cast<WindowsDeleteStringFn>(GetProcAddress(impl_->combaseMod, "WindowsDeleteString"));
    impl_->pCreateRandomAccessStreamOnFile =
        reinterpret_cast<CreateRandomAccessStreamOnFileFn>(GetProcAddress(impl_->shcoreMod, "CreateRandomAccessStreamOnFile"));

    if (!impl_->pD3D11CreateDevice || !impl_->pPdfCreateRenderer ||
        !impl_->pRoInitialize || !impl_->pRoGetActivationFactory ||
        !impl_->pWindowsCreateString || !impl_->pWindowsDeleteString ||
        !impl_->pCreateRandomAccessStreamOnFile) {
        Shutdown();
        return false;
    }

    const HRESULT roHr = impl_->pRoInitialize(RO_INIT_SINGLETHREADED);
    if (roHr == S_OK || roHr == S_FALSE) {
        impl_->roInitializedByUs = true;
    } else if (roHr != RPC_E_CHANGED_MODE) {
        Shutdown();
        return false;
    }

    backendReady_ = true;
    // 提前启动后台线程并预热 D3D11 + IPdfRendererNative，使后续关联原谱/切页零冷启动延迟
    impl_->EnsureWorkerStarted();
    return true;
}

void PdfScoreRenderer::Shutdown() noexcept {
    if (impl_) {
        impl_->StopWorker();
    }
    UnloadDocument();
    if (impl_) {
        {
            std::lock_guard<std::mutex> lock(impl_->queueMutex);
            impl_->onPageReady = nullptr;
        }
        if (impl_->roInitializedByUs && impl_->pRoUninitialize) {
            impl_->pRoUninitialize();
            impl_->roInitializedByUs = false;
        }
        if (impl_->shcoreMod) { FreeLibrary(impl_->shcoreMod); impl_->shcoreMod = nullptr; }
        if (impl_->combaseMod) { FreeLibrary(impl_->combaseMod); impl_->combaseMod = nullptr; }
        if (impl_->pdfMod) { FreeLibrary(impl_->pdfMod); impl_->pdfMod = nullptr; }
        if (impl_->d3d11Mod) { FreeLibrary(impl_->d3d11Mod); impl_->d3d11Mod = nullptr; }
        impl_->pD3D11CreateDevice = nullptr;
        impl_->pPdfCreateRenderer = nullptr;
        impl_->pRoInitialize = nullptr;
        impl_->pRoUninitialize = nullptr;
        impl_->pRoGetActivationFactory = nullptr;
        impl_->pWindowsCreateString = nullptr;
        impl_->pWindowsDeleteString = nullptr;
        impl_->pCreateRandomAccessStreamOnFile = nullptr;
    }
    backendReady_ = false;
}

void PdfScoreRenderer::SetPageReadyCallback(std::function<void()> cb) {
    if (!impl_) return;
    std::lock_guard<std::mutex> lock(impl_->queueMutex);
    impl_->onPageReady = std::move(cb);
}

void PdfScoreRenderer::DiscardD2DBitmaps() noexcept {
    if (impl_) impl_->ClearCache();
}

void PdfScoreRenderer::UnloadDocument() noexcept {
    if (impl_) impl_->ClearDoc();
    loadedPdfPath_.clear();
    posMap_ = {};
    pageSizesDip_.clear();
    pageRects_.clear();
    measureBoxes_.clear();
    systemBoxes_.clear();
    playheadValid_ = false;
    pendingCrispRaster_ = false;
    ++layoutVersion_;
}

bool PdfScoreRenderer::LoadDocument(const std::wstring& pdfPath, MuseScorePositionMap posMap) {
    if (pdfPath.empty()) return false;
    if (!backendReady_ && !Initialize()) return false;

    UnloadDocument();

    IRandomAccessStream* stream = nullptr;
    IPdfDocument* pdfDoc = nullptr;
    std::vector<IPdfPage*> pages;
    std::vector<std::pair<float, float>> sizes;
    if (!impl_->OpenPdfFromPath(pdfPath, stream, pdfDoc, pages, sizes)) {
        return false;
    }

    impl_->docStream = stream;
    impl_->pdfDoc = pdfDoc;
    impl_->pages = std::move(pages);
    pageSizesDip_ = std::move(sizes);
    loadedPdfPath_ = pdfPath;
    posMap_ = std::move(posMap);
    posMap_.NormalizeToPageDips(pageSizesDip_);

    RebuildPageLayout();
    return true;
}

void PdfScoreRenderer::LoadDocumentAsync(const std::wstring& pdfPath,
                                         MuseScorePositionMap posMap,
                                         bool darkTheme,
                                         std::function<void(bool)> onLoaded) {
    if (pdfPath.empty() || (!backendReady_ && !Initialize()) || !impl_) {
        if (onLoaded) onLoaded(false);
        return;
    }

    // 若目标 PDF 已加载，仅热更新 mpos/spos 坐标（0.2ms 无闪烁，保留全部页位图缓存）
    if (pdfPath == loadedPdfPath_ && HasDocument()) {
        UpdatePositionMap(std::move(posMap));
        if (onLoaded) onLoaded(true);
        return;
    }

    impl_->EnsureWorkerStarted();
    const uint64_t lid = impl_->latestLoadId.fetch_add(1, std::memory_order_acq_rel) + 1;
    {
        std::lock_guard<std::mutex> lock(impl_->queueMutex);
        impl_->pendingDocLoad = PendingDocLoad{
            lid, pdfPath, std::move(posMap), viewW_, dpiScale_, zoom_, darkTheme, std::move(onLoaded)
        };
        impl_->hasPendingDocLoad = true;
    }
    impl_->queueCv.notify_one();
}

bool PdfScoreRenderer::CommitPendingDocumentLoad() {
    if (!impl_) return false;
    ReadyDocBundle bundle{};
    {
        std::lock_guard<std::mutex> lock(impl_->queueMutex);
        if (!impl_->hasReadyDocBundle) return false;
        bundle = std::move(impl_->readyDocBundle);
        impl_->hasReadyDocBundle = false;
    }

    if (!bundle.ok || bundle.pages.empty()) {
        bundle.ReleaseComHandles();
        if (bundle.onLoaded) bundle.onLoaded(false);
        return false;
    }

    // 取消旧文档在途光栅化任务，但不取消刚加载的新文档 loadId
    impl_->docGeneration.fetch_add(1, std::memory_order_acq_rel);
    {
        std::unique_lock<std::mutex> lock(impl_->queueMutex);
        for (auto& req : impl_->pendingQueue) {
            if (req.page) req.page->Release();
        }
        impl_->pendingQueue.clear();
        impl_->readyQueue.clear();
        if (impl_->workerStarted) {
            impl_->idleCv.wait(lock, [this]() { return !impl_->workerBusy; });
        }
    }
    impl_->ClearCache();
    for (auto*& p : impl_->pages) {
        if (p) {
            IClosable* closable = nullptr;
            if (SUCCEEDED(p->QueryInterface(__uuidof(IClosable), reinterpret_cast<void**>(&closable))) && closable) {
                closable->Close();
                closable->Release();
            }
            p->Release();
            p = nullptr;
        }
    }
    impl_->pages.clear();
    SafeRelease(impl_->pdfDoc);
    if (impl_->docStream) {
        IClosable* closable = nullptr;
        if (SUCCEEDED(impl_->docStream->QueryInterface(__uuidof(IClosable), reinterpret_cast<void**>(&closable))) && closable) {
            closable->Close();
            closable->Release();
        }
        impl_->docStream->Release();
        impl_->docStream = nullptr;
    }

    impl_->docStream = bundle.stream;
    impl_->pdfDoc = bundle.pdfDoc;
    impl_->pages = std::move(bundle.pages);
    pageSizesDip_ = std::move(bundle.pageSizesDip);
    loadedPdfPath_ = std::move(bundle.pdfPath);
    posMap_ = std::move(bundle.posMap);
    pendingCrispRaster_ = false;
    lastInteractiveZoomMs_ = 0;

    RebuildPageLayout();

    // 将后台已预光栅化完成的第 1 页塞入就绪上传队列，首帧即清晰出图
    if (bundle.hasPage0 && !bundle.page0Buf.bgra.empty()) {
        bundle.page0Buf.docGen = impl_->docGeneration.load(std::memory_order_acquire);
        std::lock_guard<std::mutex> lock(impl_->queueMutex);
        impl_->readyQueue.push_back(std::move(bundle.page0Buf));
    }

    if (bundle.onLoaded) bundle.onLoaded(true);
    return true;
}

void PdfScoreRenderer::UpdatePositionMap(MuseScorePositionMap posMap) {
    if (!HasDocument()) return;
    posMap_ = std::move(posMap);
    posMap_.NormalizeToPageDips(pageSizesDip_);
    RebuildPageLayout();
}

void PdfScoreRenderer::UpdateViewport(float viewW,
                                      float viewH,
                                      double dpiScale,
                                      double zoom,
                                      bool pagedLayout,
                                      bool zoomInteractive) {
    const double clampedDpi = (dpiScale >= 0.75 && dpiScale <= 4.0) ? dpiScale : 1.0;
    const double clampedZoom = std::clamp(zoom, 0.55, 1.85);
    const bool sizeChanged = (std::abs(viewW - viewW_) > 1.5f) ||
                             (std::abs(clampedDpi - dpiScale_) > 0.01) ||
                             (std::abs(clampedZoom - zoom_) > 1e-4) ||
                             (pagedLayout != pagedLayout_);
    viewW_ = (std::max)(1.0f, viewW);
    viewH_ = (std::max)(1.0f, viewH);
    dpiScale_ = clampedDpi;
    zoom_ = clampedZoom;
    pagedLayout_ = pagedLayout;

    if (zoomInteractive && sizeChanged) {
        lastInteractiveZoomMs_ = GetTickCount64();
        pendingCrispRaster_ = true;
    }
    if (sizeChanged && HasDocument()) {
        RebuildPageLayout();
    }
}

bool PdfScoreRenderer::NeedsDeferredCrispRedraw() const noexcept {
    if (!pendingCrispRaster_ || lastInteractiveZoomMs_ == 0) return false;
    return (GetTickCount64() - lastInteractiveZoomMs_) >= 110;
}

void PdfScoreRenderer::MarkZoomSettled() noexcept {
    pendingCrispRaster_ = false;
    lastInteractiveZoomMs_ = 0;
}

void PdfScoreRenderer::ComputeRasterTargetSize(const PageLayoutRect& pr, UINT32& outW, UINT32& outH) const noexcept {
    double w = (std::max)(64.0, std::round(static_cast<double>(pr.right - pr.left)));
    double h = (std::max)(64.0, std::round(static_cast<double>(pr.bottom - pr.top)));
    // 对齐 16px 桶，避免窗口微调 1-2px 触发整本缓存失效
    w = std::ceil(w / 16.0) * 16.0;
    h = std::ceil(h / 16.0) * 16.0;
    const double maxSide = (std::max)(w, h);
    if (maxSide > static_cast<double>(kMaxRasterSidePx)) {
        const double sc = static_cast<double>(kMaxRasterSidePx) / maxSide;
        w = (std::max)(64.0, std::round(w * sc));
        h = (std::max)(64.0, std::round(h * sc));
    }
    outW = static_cast<UINT32>(w);
    outH = static_cast<UINT32>(h);
}

void PdfScoreRenderer::RebuildPageLayout() {
    pageRects_.clear();
    measureBoxes_.clear();
    systemBoxes_.clear();

    if (pageSizesDip_.empty()) {
        docW_ = (std::max)(400.0f, viewW_);
        docH_ = (std::max)(300.0f, viewH_);
        return;
    }

    const float dpi = static_cast<float>(dpiScale_);
    const double deskPad = 24.0;
    const double pageGapY = pagedLayout_ ? 26.0 : 2.0;

    const double viewLogicW = static_cast<double>(viewW_) / dpiScale_;
    const double refPageW = (std::max)(200.0, static_cast<double>(pageSizesDip_.front().first));
    const double targetBaseLogicW = std::clamp(viewLogicW - deskPad * 2.0 - 16.0, 680.0, 1140.0);
    const double baseFitScale = std::clamp(targetBaseLogicW / refPageW, 0.55, 1.45);
    const double pxPerDip = baseFitScale * zoom_ * dpiScale_;

    float maxPageW = 0.0f;
    float curY = std::round(static_cast<float>(deskPad * dpiScale_));
    const float gapPx = std::round(static_cast<float>(pageGapY * dpiScale_));

    pageRects_.reserve(pageSizesDip_.size());
    for (size_t i = 0; i < pageSizesDip_.size(); ++i) {
        const float pw = std::round(static_cast<float>(pageSizesDip_[i].first * pxPerDip));
        const float ph = std::round(static_cast<float>(pageSizesDip_[i].second * pxPerDip));
        maxPageW = (std::max)(maxPageW, pw);
        pageRects_.push_back(PageLayoutRect{
            static_cast<int>(i), 0.0f, curY, pw, curY + ph, static_cast<float>(pxPerDip), -1, -1
        });
        curY += ph + gapPx;
    }
    if (!pageRects_.empty()) {
        curY -= gapPx;
    }

    const float deskPadPx = std::round(static_cast<float>(deskPad * dpiScale_));
    for (auto& pr : pageRects_) {
        const float pw = pr.right - pr.left;
        const float left = deskPadPx + std::floor((maxPageW - pw) * 0.5f);
        pr.left = left;
        pr.right = left + pw;
    }

    docW_ = maxPageW + deskPadPx * 2.0f;
    docH_ = curY + deskPadPx;

    systemBoxes_.reserve(posMap_.systems.size());
    for (const auto& sys : posMap_.systems) {
        if (sys.page < 0 || sys.page >= static_cast<int>(pageRects_.size())) continue;
        const auto& pr = pageRects_[static_cast<size_t>(sys.page)];
        systemBoxes_.push_back(SystemRenderBox{
            sys.page,
            pr.top + static_cast<float>(sys.topDip) * pr.pxPerDip,
            pr.top + static_cast<float>(sys.bottomDip) * pr.pxPerDip,
            sys.firstMeasure,
            sys.lastMeasure,
        });
    }

    // 双指针 O(M) 建立小节与系统行、页范围索引
    measureBoxes_.reserve(posMap_.measures.size());
    size_t sysCursor = 0;
    for (size_t mi = 0; mi < posMap_.measures.size(); ++mi) {
        const auto& m = posMap_.measures[mi];
        if (m.page < 0 || m.page >= static_cast<int>(pageRects_.size())) continue;
        auto& pr = pageRects_[static_cast<size_t>(m.page)];

        MeasureRenderBox mb;
        mb.measureIndex = m.measureIndex;
        mb.pageIndex = m.page;
        mb.left = pr.left + static_cast<float>(m.xDip) * pr.pxPerDip;
        mb.top = pr.top + static_cast<float>(m.yDip) * pr.pxPerDip;
        mb.right = mb.left + static_cast<float>(m.wDip) * pr.pxPerDip;
        mb.bottom = mb.top + static_cast<float>(m.hDip) * pr.pxPerDip;

        while (sysCursor < systemBoxes_.size() && systemBoxes_[sysCursor].lastMeasure < m.measureIndex) {
            ++sysCursor;
        }
        if (sysCursor < systemBoxes_.size() &&
            m.measureIndex >= systemBoxes_[sysCursor].firstMeasure &&
            m.measureIndex <= systemBoxes_[sysCursor].lastMeasure) {
            mb.sysIndex = static_cast<int>(sysCursor);
            mb.top = systemBoxes_[sysCursor].top;
            mb.bottom = systemBoxes_[sysCursor].bottom;
        }

        if (mi < posMap_.segmentsByMeasure.size() && !posMap_.segmentsByMeasure[mi].empty()) {
            const auto& segs = posMap_.segmentsByMeasure[mi];
            mb.uAnchors.reserve(segs.size() + 2);
            float lastX = mb.left;
            for (const auto& s : segs) {
                const float sx = std::clamp(pr.left + static_cast<float>(s.xDip) * pr.pxPerDip, mb.left, mb.right);
                const double su = std::clamp(s.relU, 0.0, 0.995);
                if (!mb.uAnchors.empty() && std::abs(su - mb.uAnchors.back().first) < 1e-3) {
                    continue;
                }
                const float monoX = (std::max)(lastX, sx);
                mb.uAnchors.emplace_back(su, monoX);
                lastX = monoX;
            }
            if (!mb.uAnchors.empty() && mb.uAnchors.front().first > 0.01) {
                mb.uAnchors.insert(mb.uAnchors.begin(), {0.0, mb.left + (std::min)(10.0f * dpi, (mb.right - mb.left) * 0.15f)});
            }
            mb.uAnchors.emplace_back(1.0, mb.right);
        } else {
            const float noteStartX = mb.left + (std::min)(12.0f * dpi, (mb.right - mb.left) * 0.15f);
            mb.uAnchors.emplace_back(0.0, noteStartX);
            mb.uAnchors.emplace_back(1.0, mb.right);
        }

        const int boxIdx = static_cast<int>(measureBoxes_.size());
        if (pr.firstMeasureIdx < 0) pr.firstMeasureIdx = boxIdx;
        pr.lastMeasureIdx = boxIdx;
        measureBoxes_.push_back(std::move(mb));
    }

    ++layoutVersion_;
    UpdatePlayheadGeometry();
}

void PdfScoreRenderer::UpdatePlayhead(int measureIndex, double relU, bool playing) noexcept {
    curMeasure_ = measureIndex;
    curRelU_ = std::clamp(relU, 0.0, 1.0);
    isPlaying_ = playing;
    UpdatePlayheadGeometry();
}

void PdfScoreRenderer::UpdatePlayheadGeometry() noexcept {
    if (measureBoxes_.empty() || curMeasure_ < 0) {
        playheadValid_ = false;
        return;
    }
    const int clampedMi = std::clamp(curMeasure_, 0, static_cast<int>(measureBoxes_.size()) - 1);
    const auto& mb = measureBoxes_[static_cast<size_t>(clampedMi)];
    playheadX_ = mb.UToX(curRelU_);
    playheadTop_ = mb.top;
    playheadBot_ = mb.bottom;
    playheadValid_ = true;
}

void PdfScoreRenderer::SetLoopRange(bool active, int startMeasure, double startU, int endMeasure, double endU) noexcept {
    loopActive_ = active;
    loopStartM_ = startMeasure;
    loopStartU_ = std::clamp(startU, 0.0, 1.0);
    loopEndM_ = endMeasure;
    loopEndU_ = std::clamp(endU, 0.0, 1.0);
}

void PdfScoreRenderer::DrainReadyPageUploads(ID2D1HwndRenderTarget* rt, int maxUploadsPerFrame) {
    if (!impl_ || !rt) return;
    const uint64_t curGen = impl_->docGeneration.load(std::memory_order_acquire);
    const D2D1_BITMAP_PROPERTIES props = D2D1::BitmapProperties(
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
        96.0f, 96.0f);

    int uploaded = 0;
    bool moreRemaining = false;
    while (uploaded < maxUploadsPerFrame) {
        ReadyPageBuffer buf;
        {
            std::lock_guard<std::mutex> lock(impl_->queueMutex);
            if (impl_->readyQueue.empty()) break;
            buf = std::move(impl_->readyQueue.front());
            impl_->readyQueue.pop_front();
            moreRemaining = !impl_->readyQueue.empty();
        }
        if (buf.docGen != curGen || buf.bgra.empty() || buf.width == 0 || buf.height == 0) continue;
        ID2D1Bitmap* bmp = nullptr;
        if (SUCCEEDED(rt->CreateBitmap(D2D1::SizeU(buf.width, buf.height),
                                       buf.bgra.data(), buf.width * 4u, props, &bmp)) && bmp) {
            impl_->InsertOrReplaceCachedBitmap(buf.pageIndex, buf.width, buf.height,
                                               buf.darkTheme, renderFrameCounter_, bmp);
            ++uploaded;
        }
    }

    if (moreRemaining) {
        std::function<void()> cb;
        {
            std::lock_guard<std::mutex> lock(impl_->queueMutex);
            cb = impl_->onPageReady;
        }
        if (cb) cb();
    }
}

bool PdfScoreRenderer::Render(ID2D1HwndRenderTarget* rt,
                              ID2D1SolidColorBrush* brush,
                              const PdfRenderColors& colors,
                              bool darkTheme,
                              bool showBusyBar) {
    if (!rt || !brush || !HasDocument() || !impl_) return false;

    ++renderFrameCounter_;
    // 每帧最多上传 3 张后台已完成的高清页位图（< 1.5ms），保证 60fps 零卡顿
    DrainReadyPageUploads(rt, 3);

    const float dpi = static_cast<float>(dpiScale_);
    centerOffsetX_ = (viewW_ > docW_) ? std::floor((viewW_ - docW_) * 0.5f) : 0.0f;

    const float tx = std::round(centerOffsetX_ - scrollX_);
    const float ty = std::round(-scrollY_);
    rt->SetTransform(D2D1_MATRIX_3X2_F{1.0f, 0.0f, 0.0f, 1.0f, tx, ty});

    const float visTop = scrollY_ - 120.0f * dpi;
    const float visBot = scrollY_ + viewH_ + 120.0f * dpi;
    const bool zoomingNow = pendingCrispRaster_ &&
                            lastInteractiveZoomMs_ != 0 &&
                            (GetTickCount64() - lastInteractiveZoomMs_) < 110;

    int firstVisPage = -1;
    int lastVisPage = -1;

    // 1. 绘制可见 PDF 页面（绝不在 WM_PAINT 同步阻塞光栅化）
    for (const auto& pr : pageRects_) {
        if (pr.bottom < visTop || pr.top > visBot) continue;
        if (firstVisPage < 0) firstVisPage = pr.pageIndex;
        lastVisPage = pr.pageIndex;

        if (pagedLayout_) {
            brush->SetColor(colors.shadowOuter);
            rt->FillRectangle(D2D1::RectF(pr.left + 4.0f * dpi, pr.top + 6.0f * dpi,
                                          pr.right + 6.0f * dpi, pr.bottom + 8.0f * dpi), brush);
            brush->SetColor(colors.shadowInner);
            rt->FillRectangle(D2D1::RectF(pr.left + 1.0f * dpi, pr.top + 2.0f * dpi,
                                          pr.right + 2.5f * dpi, pr.bottom + 3.5f * dpi), brush);
        }

        UINT32 targetW = 0, targetH = 0;
        ComputeRasterTargetSize(pr, targetW, targetH);

        ID2D1Bitmap* exactBmp = nullptr;
        ID2D1Bitmap* fallbackBmp = nullptr;
        for (auto& c : impl_->pageCache) {
            if (c.pageIndex != pr.pageIndex || !c.bitmap) continue;
            if (c.darkTheme == darkTheme && c.pixW == targetW && c.pixH == targetH) {
                c.lastUsedFrame = renderFrameCounter_;
                exactBmp = c.bitmap;
                break;
            }
            if (c.darkTheme == darkTheme) {
                c.lastUsedFrame = renderFrameCounter_;
                fallbackBmp = c.bitmap;
            }
        }

        ID2D1Bitmap* drawBmp = exactBmp ? exactBmp : fallbackBmp;
        if (drawBmp) {
            rt->DrawBitmap(drawBmp, D2D1::RectF(pr.left, pr.top, pr.right, pr.bottom),
                           1.0f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
        } else {
            brush->SetColor(colors.paperBg);
            rt->FillRectangle(D2D1::RectF(pr.left, pr.top, pr.right, pr.bottom), brush);
        }

        if (!exactBmp && !zoomingNow) {
            impl_->EnqueuePageRaster(pr.pageIndex, targetW, targetH, darkTheme, true);
        }

        brush->SetColor(colors.paperBorder);
        rt->DrawRectangle(D2D1::RectF(pr.left, pr.top, pr.right, pr.bottom), brush, (std::max)(1.0f, dpi));
    }

    // 后台预取上下相邻页（前 1 页 + 后 2 页），翻页/自动滚动前已提前就绪
    if (!zoomingNow && firstVisPage >= 0) {
        const int prefetchPages[3] = {lastVisPage + 1, firstVisPage - 1, lastVisPage + 2};
        for (int pIdx : prefetchPages) {
            if (pIdx < 0 || pIdx >= static_cast<int>(pageRects_.size())) continue;
            UINT32 pw = 0, ph = 0;
            ComputeRasterTargetSize(pageRects_[static_cast<size_t>(pIdx)], pw, ph);
            bool hasExact = false;
            for (const auto& c : impl_->pageCache) {
                if (c.pageIndex == pIdx && c.darkTheme == darkTheme &&
                    c.pixW == pw && c.pixH == ph && c.bitmap) {
                    hasExact = true;
                    break;
                }
            }
            if (!hasExact) {
                impl_->EnqueuePageRaster(pIdx, pw, ph, darkTheme, false);
            }
        }
    }

    // 2. 循环选区半透明覆盖
    if (loopActive_ && !measureBoxes_.empty()) {
        brush->SetColor(colors.loopFill);
        const int m1 = std::clamp(loopStartM_, 0, static_cast<int>(measureBoxes_.size()) - 1);
        const int m2 = std::clamp(loopEndM_, 0, static_cast<int>(measureBoxes_.size()) - 1);
        for (int mi = m1; mi <= m2; ++mi) {
            const auto& mb = measureBoxes_[static_cast<size_t>(mi)];
            if (mb.bottom < visTop || mb.top > visBot) continue;
            const float x1 = (mi == m1) ? mb.UToX(loopStartU_) : mb.left;
            const float x2 = (mi == m2) ? mb.UToX(loopEndU_) : mb.right;
            if (x2 > x1 + 0.5f) {
                rt->FillRectangle(D2D1::RectF(x1, mb.top - 5.0f * dpi, x2, mb.bottom + 5.0f * dpi), brush);
            }
        }
    }

    // 3. 当前活动小节淡高亮
    if (playheadValid_ && curMeasure_ >= 0 && curMeasure_ < static_cast<int>(measureBoxes_.size())) {
        const auto& mb = measureBoxes_[static_cast<size_t>(curMeasure_)];
        if (mb.bottom >= visTop && mb.top <= visBot) {
            brush->SetColor(colors.activeMeasureWash);
            rt->FillRectangle(D2D1::RectF(mb.left, mb.top - 6.0f * dpi, mb.right, mb.bottom + 6.0f * dpi), brush);
        }
    }

    // 4. 实时播放指针
    if (playheadValid_ && playheadBot_ >= visTop && playheadTop_ <= visBot) {
        brush->SetColor(isPlaying_ ? colors.playheadActive : colors.playheadIdle);
        const float halfW = (std::max)(1.4f, 1.4f * dpi);
        rt->FillRectangle(D2D1::RectF(playheadX_ - halfW, playheadTop_ - 8.0f * dpi,
                                      playheadX_ + halfW, playheadBot_ + 8.0f * dpi), brush);
    }

    // 5. 后台重排时的顶部 2.5px 极简进度条（零文字干扰）
    if (showBusyBar) {
        rt->SetTransform(D2D1_MATRIX_3X2_F{1.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f});
        const ULONGLONG t = GetTickCount64();
        const float barW = (std::max)(80.0f * dpi, viewW_ * 0.24f);
        const float phase = static_cast<float>(t % 1200ULL) / 1200.0f;
        const float x = -barW + phase * (viewW_ + barW);
        brush->SetColor(colors.accentProgress);
        rt->FillRectangle(D2D1::RectF(x, 0.0f, x + barW, (std::max)(2.5f, 2.5f * dpi)), brush);
    }

    return true;
}

PdfHitResult PdfScoreRenderer::HitTest(float clientX, float clientY) const noexcept {
    PdfHitResult out;
    if (measureBoxes_.empty() || pageRects_.empty()) return out;

    const float docX = clientX - centerOffsetX_ + scrollX_;
    const float docY = clientY + scrollY_;
    const float padY = 18.0f * static_cast<float>(dpiScale_);
    const float padX = 4.0f * static_cast<float>(dpiScale_);

    // 按页范围快速剪枝，仅遍历命中页内的小节
    for (const auto& pr : pageRects_) {
        if (docY < pr.top - padY || docY > pr.bottom + padY) continue;
        if (pr.firstMeasureIdx < 0 || pr.lastMeasureIdx < pr.firstMeasureIdx) continue;
        const int endIdx = (std::min)(pr.lastMeasureIdx, static_cast<int>(measureBoxes_.size()) - 1);
        for (int idx = pr.firstMeasureIdx; idx <= endIdx; ++idx) {
            const auto& mb = measureBoxes_[static_cast<size_t>(idx)];
            if (docY >= mb.top - padY && docY <= mb.bottom + padY &&
                docX >= mb.left - padX && docX <= mb.right + padX) {
                out.hit = true;
                out.measureIndex = mb.measureIndex;
                out.relU = mb.XToU(docX);
                return out;
            }
        }
    }
    return out;
}

bool PdfScoreRenderer::ComputeAutoScrollTarget(int measureIndex,
                                               float viewH,
                                               float baseScrollY,
                                               float& outTargetY) const noexcept {
    outTargetY = baseScrollY;
    if (viewH <= 1.0f || docH_ <= viewH + 1.0f || measureBoxes_.empty()) return false;
    const int mi = std::clamp(measureIndex, 0, static_cast<int>(measureBoxes_.size()) - 1);
    const auto& mb = measureBoxes_[static_cast<size_t>(mi)];
    const float dpi = static_cast<float>(dpiScale_);
    const float maxScrollY = (std::max)(0.0f, docH_ - viewH);

    float curTop = mb.top;
    float curBot = mb.bottom;
    float lookaheadBot = curBot;
    bool hasNextSys = false;
    const int sysIdx = mb.sysIndex;
    if (sysIdx >= 0 && sysIdx < static_cast<int>(systemBoxes_.size())) {
        curTop = systemBoxes_[static_cast<size_t>(sysIdx)].top;
        curBot = systemBoxes_[static_cast<size_t>(sysIdx)].bottom;
        if (sysIdx + 1 < static_cast<int>(systemBoxes_.size())) {
            hasNextSys = true;
            lookaheadBot = systemBoxes_[static_cast<size_t>(sysIdx + 1)].bottom;
        } else {
            lookaheadBot = curBot;
        }
    }

    const float topPad = std::clamp(viewH * 0.04f, 12.0f * dpi, 28.0f * dpi);
    const float botPad = std::clamp(viewH * 0.045f, 14.0f * dpi, 32.0f * dpi);
    const float visTop = baseScrollY + topPad;
    const float visBot = baseScrollY + viewH - botPad;

    const bool curOutTop = (curTop < visTop - 1.0f);
    const bool curOutBot = (curBot > visBot + 1.0f);
    const bool nextOutBot = hasNextSys && (lookaheadBot > visBot + 1.0f);
    if (!curOutTop && !curOutBot && !nextOutBot) {
        return false;
    }

    float desiredY = curTop - topPad;
    if (sysIdx == 0 && lookaheadBot <= viewH - botPad) {
        desiredY = 0.0f;
    } else if (pagedLayout_ && mb.pageIndex >= 0 && mb.pageIndex < static_cast<int>(pageRects_.size())) {
        const auto& pr = pageRects_[static_cast<size_t>(mb.pageIndex)];
        const float pageAlignedY = (std::max)(0.0f, pr.top - 12.0f * dpi);
        if (curTop >= pageAlignedY + topPad && lookaheadBot <= pageAlignedY + viewH - botPad) {
            desiredY = pageAlignedY;
        }
    }

    desiredY = std::clamp(desiredY, 0.0f, maxScrollY);
    if (std::abs(desiredY - baseScrollY) <= 1.5f) {
        return false;
    }
    outTargetY = desiredY;
    return true;
}

} // namespace rmf::score
