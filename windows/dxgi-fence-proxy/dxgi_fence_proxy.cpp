// Minimal app-local DXGI passthrough proxy for headless Tesla V100 Hybrid D3D12.
// Strictly intercepts ID3D12CommandQueue swap chain creation and drains a single
// ID3D12Fence right before forwarding IDXGISwapChain::Present / Present1.
// Zero overlay, zero ImGui, zero extra adapters/factories, zero System32 changes.

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <dxgi1_6.h>
#include <d3d12.h>
#include <atomic>
#include <cstdio>
#include <cstdarg>

// ---------------------------------------------------------------------------
// Minimal file logger (v100_dxgi_proxy.log next to the host executable)
// ---------------------------------------------------------------------------
static SRWLOCK g_logLock = SRWLOCK_INIT;
static FILE*   g_logFile = nullptr;
static bool    g_logInit = false;

static void LogMsg(const char* fmt, ...) {
    AcquireSRWLockExclusive(&g_logLock);
    if (!g_logInit) {
        g_logInit = true;
        wchar_t exePath[MAX_PATH] = {};
        if (GetModuleFileNameW(nullptr, exePath, MAX_PATH) > 0) {
            wchar_t* slash = wcsrchr(exePath, L'\\');
            if (slash) {
                wcscpy_s(slash + 1, MAX_PATH - (size_t)(slash + 1 - exePath), L"v100_dxgi_proxy.log");
                _wfopen_s(&g_logFile, exePath, L"a");
            }
        }
    }
    if (g_logFile) {
        SYSTEMTIME st;
        GetLocalTime(&st);
        fprintf(g_logFile, "[%02u:%02u:%02u.%03u][pid=%lu][tid=%lu] ",
                st.wHour, st.wMinute, st.wSecond, st.wMilliseconds,
                GetCurrentProcessId(), GetCurrentThreadId());
        va_list ap;
        va_start(ap, fmt);
        vfprintf(g_logFile, fmt, ap);
        va_end(ap);
        fputc('\n', g_logFile);
        fflush(g_logFile);
    }
    ReleaseSRWLockExclusive(&g_logLock);
}

// ---------------------------------------------------------------------------
// Real System32\dxgi.dll loader & exported function pointers
// ---------------------------------------------------------------------------
typedef HRESULT (WINAPI *PFN_CreateDXGIFactory)(REFIID, void**);
typedef HRESULT (WINAPI *PFN_CreateDXGIFactory1)(REFIID, void**);
typedef HRESULT (WINAPI *PFN_CreateDXGIFactory2)(UINT, REFIID, void**);

static INIT_ONCE g_dxgiInitOnce = INIT_ONCE_STATIC_INIT;
static HMODULE   g_realDxgi = nullptr;

static PFN_CreateDXGIFactory  g_pfnCreateDXGIFactory  = nullptr;
static PFN_CreateDXGIFactory1 g_pfnCreateDXGIFactory1 = nullptr;
static PFN_CreateDXGIFactory2 g_pfnCreateDXGIFactory2 = nullptr;

extern "C" {
void* pfn_ApplyCompatResolutionQuirking    = nullptr;
void* pfn_CompatString                     = nullptr;
void* pfn_CompatValue                      = nullptr;
void* pfn_DXGIDumpJournal                  = nullptr;
void* pfn_PIXBeginCapture                  = nullptr;
void* pfn_PIXEndCapture                    = nullptr;
void* pfn_PIXGetCaptureState               = nullptr;
void* pfn_SetAppCompatStringPointer        = nullptr;
void* pfn_UpdateHMDEmulationStatus         = nullptr;
void* pfn_DXGID3D10CreateDevice            = nullptr;
void* pfn_DXGID3D10CreateLayeredDevice     = nullptr;
void* pfn_DXGID3D10GetLayeredDeviceSize    = nullptr;
void* pfn_DXGID3D10RegisterLayers          = nullptr;
void* pfn_DXGIDeclareAdapterRemovalSupport = nullptr;
void* pfn_DXGIDisableVBlankVirtualization  = nullptr;
void* pfn_DXGIGetDebugInterface1           = nullptr;
void* pfn_DXGIReportAdapterConfiguration   = nullptr;
}

static BOOL CALLBACK InitRealDxgiCallback(PINIT_ONCE, PVOID, PVOID*) {
    wchar_t sysDir[MAX_PATH] = {};
    UINT len = GetSystemDirectoryW(sysDir, MAX_PATH);
    if (len == 0 || len >= MAX_PATH - 12) return FALSE;
    wcscat_s(sysDir, L"\\dxgi.dll");
    g_realDxgi = LoadLibraryW(sysDir);
    if (!g_realDxgi) {
        LogMsg("FATAL: LoadLibraryW(System32\\dxgi.dll) failed err=%lu", GetLastError());
        return FALSE;
    }

    g_pfnCreateDXGIFactory  = (PFN_CreateDXGIFactory) GetProcAddress(g_realDxgi, "CreateDXGIFactory");
    g_pfnCreateDXGIFactory1 = (PFN_CreateDXGIFactory1)GetProcAddress(g_realDxgi, "CreateDXGIFactory1");
    g_pfnCreateDXGIFactory2 = (PFN_CreateDXGIFactory2)GetProcAddress(g_realDxgi, "CreateDXGIFactory2");

    pfn_ApplyCompatResolutionQuirking    = (void*)GetProcAddress(g_realDxgi, "ApplyCompatResolutionQuirking");
    pfn_CompatString                     = (void*)GetProcAddress(g_realDxgi, "CompatString");
    pfn_CompatValue                      = (void*)GetProcAddress(g_realDxgi, "CompatValue");
    pfn_DXGIDumpJournal                  = (void*)GetProcAddress(g_realDxgi, "DXGIDumpJournal");
    pfn_PIXBeginCapture                  = (void*)GetProcAddress(g_realDxgi, "PIXBeginCapture");
    pfn_PIXEndCapture                    = (void*)GetProcAddress(g_realDxgi, "PIXEndCapture");
    pfn_PIXGetCaptureState               = (void*)GetProcAddress(g_realDxgi, "PIXGetCaptureState");
    pfn_SetAppCompatStringPointer        = (void*)GetProcAddress(g_realDxgi, "SetAppCompatStringPointer");
    pfn_UpdateHMDEmulationStatus         = (void*)GetProcAddress(g_realDxgi, "UpdateHMDEmulationStatus");
    pfn_DXGID3D10CreateDevice            = (void*)GetProcAddress(g_realDxgi, "DXGID3D10CreateDevice");
    pfn_DXGID3D10CreateLayeredDevice     = (void*)GetProcAddress(g_realDxgi, "DXGID3D10CreateLayeredDevice");
    pfn_DXGID3D10GetLayeredDeviceSize    = (void*)GetProcAddress(g_realDxgi, "DXGID3D10GetLayeredDeviceSize");
    pfn_DXGID3D10RegisterLayers          = (void*)GetProcAddress(g_realDxgi, "DXGID3D10RegisterLayers");
    pfn_DXGIDeclareAdapterRemovalSupport = (void*)GetProcAddress(g_realDxgi, "DXGIDeclareAdapterRemovalSupport");
    pfn_DXGIDisableVBlankVirtualization  = (void*)GetProcAddress(g_realDxgi, "DXGIDisableVBlankVirtualization");
    pfn_DXGIGetDebugInterface1           = (void*)GetProcAddress(g_realDxgi, "DXGIGetDebugInterface1");
    pfn_DXGIReportAdapterConfiguration   = (void*)GetProcAddress(g_realDxgi, "DXGIReportAdapterConfiguration");

    LogMsg("Loaded real System32\\dxgi.dll=%p", (void*)g_realDxgi);
    return TRUE;
}

extern "C" void EnsureRealDxgiLoaded() {
    InitOnceExecuteOnce(&g_dxgiInitOnce, InitRealDxgiCallback, nullptr, nullptr);
}

// ---------------------------------------------------------------------------
// ProxyDXGISwapChain (wraps IDXGISwapChain .. IDXGISwapChain4 for D3D12 queues)
// ---------------------------------------------------------------------------
class ProxyDXGISwapChain final : public IDXGISwapChain4 {
public:
    ProxyDXGISwapChain(IDXGISwapChain* realSC,
                       ID3D12CommandQueue* queue,
                       ID3D12Device* dev,
                       ID3D12Fence* fence,
                       HANDLE evt)
        : m_refCount(1)
        , m_real(realSC)
        , m_real1(nullptr)
        , m_real2(nullptr)
        , m_real3(nullptr)
        , m_real4(nullptr)
        , m_queue(queue)
        , m_dev(dev)
        , m_fence(fence)
        , m_event(evt)
        , m_fenceVal(0)
        , m_presentCount(0)
        , m_deviceRemoved(false)
        , m_timeoutLogged(false)
    {
        InitializeSRWLock(&m_drainLock);
        m_real->QueryInterface(__uuidof(IDXGISwapChain1), (void**)&m_real1);
        m_real->QueryInterface(__uuidof(IDXGISwapChain2), (void**)&m_real2);
        m_real->QueryInterface(__uuidof(IDXGISwapChain3), (void**)&m_real3);
        m_real->QueryInterface(__uuidof(IDXGISwapChain4), (void**)&m_real4);
        LUID luid = m_dev->GetAdapterLuid();
        LogMsg("ProxyDXGISwapChain created: real=%p queue=%p fence=%p adapterLuid=%08lx:%08lx",
               (void*)m_real, (void*)m_queue, (void*)m_fence,
               (unsigned long)luid.HighPart, (unsigned long)luid.LowPart);
    }

    ~ProxyDXGISwapChain() {
        LogMsg("ProxyDXGISwapChain destroyed after %llu presents (deviceRemoved=%d)",
               (unsigned long long)m_presentCount, (int)m_deviceRemoved);
        if (m_real4) m_real4->Release();
        if (m_real3) m_real3->Release();
        if (m_real2) m_real2->Release();
        if (m_real1) m_real1->Release();
        if (m_real)  m_real->Release();
        if (m_fence) m_fence->Release();
        if (m_queue) m_queue->Release();
        if (m_dev)   m_dev->Release();
        if (m_event) CloseHandle(m_event);
    }

    // IUnknown
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        *ppv = nullptr;
        if (riid == __uuidof(IUnknown) ||
            riid == __uuidof(IDXGIObject) ||
            riid == __uuidof(IDXGIDeviceSubObject) ||
            riid == __uuidof(IDXGISwapChain)) {
            *ppv = static_cast<IDXGISwapChain*>(this);
            AddRef();
            return S_OK;
        }
        if (riid == __uuidof(IDXGISwapChain1) && m_real1) {
            *ppv = static_cast<IDXGISwapChain1*>(this);
            AddRef();
            return S_OK;
        }
        if (riid == __uuidof(IDXGISwapChain2) && m_real2) {
            *ppv = static_cast<IDXGISwapChain2*>(this);
            AddRef();
            return S_OK;
        }
        if (riid == __uuidof(IDXGISwapChain3) && m_real3) {
            *ppv = static_cast<IDXGISwapChain3*>(this);
            AddRef();
            return S_OK;
        }
        if (riid == __uuidof(IDXGISwapChain4) && m_real4) {
            *ppv = static_cast<IDXGISwapChain4*>(this);
            AddRef();
            return S_OK;
        }
        return m_real->QueryInterface(riid, ppv);
    }

    ULONG STDMETHODCALLTYPE AddRef() override {
        return (ULONG)m_refCount.fetch_add(1, std::memory_order_relaxed) + 1;
    }

    ULONG STDMETHODCALLTYPE Release() override {
        ULONG r = (ULONG)m_refCount.fetch_sub(1, std::memory_order_acq_rel) - 1;
        if (r == 0) delete this;
        return r;
    }

    // IDXGIObject
    HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID Name, UINT DataSize, const void* pData) override {
        return m_real->SetPrivateData(Name, DataSize, pData);
    }
    HRESULT STDMETHODCALLTYPE SetPrivateDataInterface(REFGUID Name, const IUnknown* pUnknown) override {
        return m_real->SetPrivateDataInterface(Name, pUnknown);
    }
    HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID Name, UINT* pDataSize, void* pData) override {
        return m_real->GetPrivateData(Name, pDataSize, pData);
    }
    HRESULT STDMETHODCALLTYPE GetParent(REFIID riid, void** ppParent) override {
        return m_real->GetParent(riid, ppParent);
    }

    // IDXGIDeviceSubObject
    HRESULT STDMETHODCALLTYPE GetDevice(REFIID riid, void** ppDevice) override {
        return m_real->GetDevice(riid, ppDevice);
    }

    // IDXGISwapChain
    HRESULT STDMETHODCALLTYPE Present(UINT SyncInterval, UINT Flags) override {
        if (!(Flags & DXGI_PRESENT_TEST)) {
            DrainQueue("Present");
        }
        HRESULT hr = m_real->Present(SyncInterval, Flags);
        PostPresentBookkeeping("Present", SyncInterval, Flags, hr);
        return hr;
    }
    HRESULT STDMETHODCALLTYPE GetBuffer(UINT Buffer, REFIID riid, void** ppSurface) override {
        return m_real->GetBuffer(Buffer, riid, ppSurface);
    }
    HRESULT STDMETHODCALLTYPE SetFullscreenState(BOOL Fullscreen, IDXGIOutput* pTarget) override {
        DrainQueue("SetFullscreenState");
        return m_real->SetFullscreenState(Fullscreen, pTarget);
    }
    HRESULT STDMETHODCALLTYPE GetFullscreenState(BOOL* pFullscreen, IDXGIOutput** ppTarget) override {
        return m_real->GetFullscreenState(pFullscreen, ppTarget);
    }
    HRESULT STDMETHODCALLTYPE GetDesc(DXGI_SWAP_CHAIN_DESC* pDesc) override {
        return m_real->GetDesc(pDesc);
    }
    HRESULT STDMETHODCALLTYPE ResizeBuffers(UINT BufferCount, UINT Width, UINT Height, DXGI_FORMAT NewFormat, UINT SwapChainFlags) override {
        DrainQueue("ResizeBuffers");
        HRESULT hr = m_real->ResizeBuffers(BufferCount, Width, Height, NewFormat, SwapChainFlags);
        LogMsg("ResizeBuffers(%u, %ux%u, fmt=%u, flags=0x%x) -> 0x%08lx",
               BufferCount, Width, Height, (unsigned)NewFormat, SwapChainFlags, (unsigned long)hr);
        return hr;
    }
    HRESULT STDMETHODCALLTYPE ResizeTarget(const DXGI_MODE_DESC* pNewTargetParameters) override {
        return m_real->ResizeTarget(pNewTargetParameters);
    }
    HRESULT STDMETHODCALLTYPE GetContainingOutput(IDXGIOutput** ppOutput) override {
        return m_real->GetContainingOutput(ppOutput);
    }
    HRESULT STDMETHODCALLTYPE GetFrameStatistics(DXGI_FRAME_STATISTICS* pStats) override {
        return m_real->GetFrameStatistics(pStats);
    }
    HRESULT STDMETHODCALLTYPE GetLastPresentCount(UINT* pLastPresentCount) override {
        return m_real->GetLastPresentCount(pLastPresentCount);
    }

    // IDXGISwapChain1
    HRESULT STDMETHODCALLTYPE GetDesc1(DXGI_SWAP_CHAIN_DESC1* pDesc) override {
        return m_real1->GetDesc1(pDesc);
    }
    HRESULT STDMETHODCALLTYPE GetFullscreenDesc(DXGI_SWAP_CHAIN_FULLSCREEN_DESC* pDesc) override {
        return m_real1->GetFullscreenDesc(pDesc);
    }
    HRESULT STDMETHODCALLTYPE GetHwnd(HWND* pHwnd) override {
        return m_real1->GetHwnd(pHwnd);
    }
    HRESULT STDMETHODCALLTYPE GetCoreWindow(REFIID refiid, void** ppUnk) override {
        return m_real1->GetCoreWindow(refiid, ppUnk);
    }
    HRESULT STDMETHODCALLTYPE Present1(UINT SyncInterval, UINT PresentFlags, const DXGI_PRESENT_PARAMETERS* pPresentParameters) override {
        if (!(PresentFlags & DXGI_PRESENT_TEST)) {
            DrainQueue("Present1");
        }
        HRESULT hr = m_real1->Present1(SyncInterval, PresentFlags, pPresentParameters);
        PostPresentBookkeeping("Present1", SyncInterval, PresentFlags, hr);
        return hr;
    }
    BOOL STDMETHODCALLTYPE IsTemporaryMonoSupported() override {
        return m_real1->IsTemporaryMonoSupported();
    }
    HRESULT STDMETHODCALLTYPE GetRestrictToOutput(IDXGIOutput** ppRestrictToOutput) override {
        return m_real1->GetRestrictToOutput(ppRestrictToOutput);
    }
    HRESULT STDMETHODCALLTYPE SetBackgroundColor(const DXGI_RGBA* pColor) override {
        return m_real1->SetBackgroundColor(pColor);
    }
    HRESULT STDMETHODCALLTYPE GetBackgroundColor(DXGI_RGBA* pColor) override {
        return m_real1->GetBackgroundColor(pColor);
    }
    HRESULT STDMETHODCALLTYPE SetRotation(DXGI_MODE_ROTATION Rotation) override {
        return m_real1->SetRotation(Rotation);
    }
    HRESULT STDMETHODCALLTYPE GetRotation(DXGI_MODE_ROTATION* pRotation) override {
        return m_real1->GetRotation(pRotation);
    }

    // IDXGISwapChain2
    HRESULT STDMETHODCALLTYPE SetSourceSize(UINT Width, UINT Height) override {
        return m_real2->SetSourceSize(Width, Height);
    }
    HRESULT STDMETHODCALLTYPE GetSourceSize(UINT* pWidth, UINT* pHeight) override {
        return m_real2->GetSourceSize(pWidth, pHeight);
    }
    HRESULT STDMETHODCALLTYPE SetMaximumFrameLatency(UINT MaxLatency) override {
        return m_real2->SetMaximumFrameLatency(MaxLatency);
    }
    HRESULT STDMETHODCALLTYPE GetMaximumFrameLatency(UINT* pMaxLatency) override {
        return m_real2->GetMaximumFrameLatency(pMaxLatency);
    }
    HANDLE STDMETHODCALLTYPE GetFrameLatencyWaitableObject() override {
        return m_real2->GetFrameLatencyWaitableObject();
    }
    HRESULT STDMETHODCALLTYPE SetMatrixTransform(const DXGI_MATRIX_3X2_F* pMatrix) override {
        return m_real2->SetMatrixTransform(pMatrix);
    }
    HRESULT STDMETHODCALLTYPE GetMatrixTransform(DXGI_MATRIX_3X2_F* pMatrix) override {
        return m_real2->GetMatrixTransform(pMatrix);
    }

    // IDXGISwapChain3
    UINT STDMETHODCALLTYPE GetCurrentBackBufferIndex() override {
        return m_real3->GetCurrentBackBufferIndex();
    }
    HRESULT STDMETHODCALLTYPE CheckColorSpaceSupport(DXGI_COLOR_SPACE_TYPE ColorSpace, UINT* pColorSpaceSupport) override {
        return m_real3->CheckColorSpaceSupport(ColorSpace, pColorSpaceSupport);
    }
    HRESULT STDMETHODCALLTYPE SetColorSpace1(DXGI_COLOR_SPACE_TYPE ColorSpace) override {
        return m_real3->SetColorSpace1(ColorSpace);
    }
    HRESULT STDMETHODCALLTYPE ResizeBuffers1(UINT BufferCount, UINT Width, UINT Height, DXGI_FORMAT Format, UINT SwapChainFlags, const UINT* pCreationNodeMask, IUnknown* const* ppPresentQueue) override {
        DrainQueue("ResizeBuffers1");
        HRESULT hr = m_real3->ResizeBuffers1(BufferCount, Width, Height, Format, SwapChainFlags, pCreationNodeMask, ppPresentQueue);
        LogMsg("ResizeBuffers1(%u, %ux%u, fmt=%u, flags=0x%x) -> 0x%08lx",
               BufferCount, Width, Height, (unsigned)Format, SwapChainFlags, (unsigned long)hr);
        return hr;
    }

    // IDXGISwapChain4
    HRESULT STDMETHODCALLTYPE SetHDRMetaData(DXGI_HDR_METADATA_TYPE Type, UINT Size, void* pMetaData) override {
        return m_real4->SetHDRMetaData(Type, Size, pMetaData);
    }

private:
    void DrainQueue(const char* where) {
        AcquireSRWLockExclusive(&m_drainLock);
        if (m_deviceRemoved) {
            ReleaseSRWLockExclusive(&m_drainLock);
            return;
        }
        HRESULT removed = m_dev->GetDeviceRemovedReason();
        if (removed != S_OK) {
            m_deviceRemoved = true;
            LogMsg("DrainQueue(%s): device already removed reason=0x%08lx", where, (unsigned long)removed);
            ReleaseSRWLockExclusive(&m_drainLock);
            return;
        }
        UINT64 target = ++m_fenceVal;
        HRESULT hr = m_queue->Signal(m_fence, target);
        if (FAILED(hr)) {
            m_deviceRemoved = true;
            LogMsg("DrainQueue(%s): Signal(%llu) failed hr=0x%08lx reason=0x%08lx",
                   where, (unsigned long long)target, (unsigned long)hr,
                   (unsigned long)m_dev->GetDeviceRemovedReason());
            ReleaseSRWLockExclusive(&m_drainLock);
            return;
        }
        if (m_fence->GetCompletedValue() < target) {
            hr = m_fence->SetEventOnCompletion(target, m_event);
            if (SUCCEEDED(hr)) {
                DWORD w = WaitForSingleObject(m_event, 5000);
                if (w == WAIT_TIMEOUT && !m_timeoutLogged) {
                    m_timeoutLogged = true;
                    LogMsg("DrainQueue(%s): WAIT_TIMEOUT (5000ms) target=%llu completed=%llu reason=0x%08lx",
                           where, (unsigned long long)target,
                           (unsigned long long)m_fence->GetCompletedValue(),
                           (unsigned long)m_dev->GetDeviceRemovedReason());
                }
            } else {
                LogMsg("DrainQueue(%s): SetEventOnCompletion failed hr=0x%08lx", where, (unsigned long)hr);
            }
        }
        ReleaseSRWLockExclusive(&m_drainLock);
    }

    void PostPresentBookkeeping(const char* fn, UINT sync, UINT flags, HRESULT hr) {
        UINT64 n = ++m_presentCount;
        if (n <= 3 || (n % 600) == 0) {
            LogMsg("%s #%llu (sync=%u, flags=0x%x) -> 0x%08lx",
                   fn, (unsigned long long)n, sync, flags, (unsigned long)hr);
        }
        if ((hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET) && !m_deviceRemoved) {
            m_deviceRemoved = true;
            LogMsg("%s #%llu DEVICE_REMOVED hr=0x%08lx reason=0x%08lx",
                   fn, (unsigned long long)n, (unsigned long)hr,
                   (unsigned long)m_dev->GetDeviceRemovedReason());
        }
    }

    std::atomic<long>   m_refCount;
    IDXGISwapChain*     m_real;
    IDXGISwapChain1*    m_real1;
    IDXGISwapChain2*    m_real2;
    IDXGISwapChain3*    m_real3;
    IDXGISwapChain4*    m_real4;
    ID3D12CommandQueue* m_queue;
    ID3D12Device*       m_dev;
    ID3D12Fence*        m_fence;
    HANDLE              m_event;
    SRWLOCK             m_drainLock;
    UINT64              m_fenceVal;
    UINT64              m_presentCount;
    bool                m_deviceRemoved;
    bool                m_timeoutLogged;
};

template <typename TSwapChain>
static void MaybeWrapSwapChain(const char* apiName, IUnknown* pDevice, TSwapChain** ppSwapChain) {
    if (!pDevice || !ppSwapChain || !*ppSwapChain) return;
    ID3D12CommandQueue* queue = nullptr;
    if (FAILED(pDevice->QueryInterface(__uuidof(ID3D12CommandQueue), (void**)&queue)) || !queue) {
        LogMsg("%s: non-D3D12 device (%p), leaving swap chain unwrapped", apiName, (void*)pDevice);
        return;
    }
    ID3D12Device* dev = nullptr;
    HRESULT hr = queue->GetDevice(__uuidof(ID3D12Device), (void**)&dev);
    if (FAILED(hr) || !dev) {
        LogMsg("%s: queue->GetDevice failed hr=0x%08lx, leaving unwrapped", apiName, (unsigned long)hr);
        queue->Release();
        return;
    }
    ID3D12Fence* fence = nullptr;
    hr = dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, __uuidof(ID3D12Fence), (void**)&fence);
    if (FAILED(hr) || !fence) {
        LogMsg("%s: CreateFence failed hr=0x%08lx, leaving unwrapped", apiName, (unsigned long)hr);
        dev->Release();
        queue->Release();
        return;
    }
    HANDLE evt = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!evt) {
        LogMsg("%s: CreateEventW failed err=%lu, leaving unwrapped", apiName, GetLastError());
        fence->Release();
        dev->Release();
        queue->Release();
        return;
    }

    IDXGISwapChain* baseSC = static_cast<IDXGISwapChain*>(*ppSwapChain);
    ProxyDXGISwapChain* proxy = new ProxyDXGISwapChain(baseSC, queue, dev, fence, evt);
    *ppSwapChain = static_cast<TSwapChain*>(proxy);
    LogMsg("%s: wrapped D3D12 swap chain -> proxy=%p", apiName, (void*)proxy);
}

// ---------------------------------------------------------------------------
// ProxyDXGIFactory (wraps IDXGIFactory .. IDXGIFactory7)
// ---------------------------------------------------------------------------
class ProxyDXGIFactory final : public IDXGIFactory7 {
public:
    explicit ProxyDXGIFactory(IDXGIFactory* real)
        : m_refCount(1)
        , m_real(real)
        , m_real1(nullptr)
        , m_real2(nullptr)
        , m_real3(nullptr)
        , m_real4(nullptr)
        , m_real5(nullptr)
        , m_real6(nullptr)
        , m_real7(nullptr)
    {
        m_real->QueryInterface(__uuidof(IDXGIFactory1), (void**)&m_real1);
        m_real->QueryInterface(__uuidof(IDXGIFactory2), (void**)&m_real2);
        m_real->QueryInterface(__uuidof(IDXGIFactory3), (void**)&m_real3);
        m_real->QueryInterface(__uuidof(IDXGIFactory4), (void**)&m_real4);
        m_real->QueryInterface(__uuidof(IDXGIFactory5), (void**)&m_real5);
        m_real->QueryInterface(__uuidof(IDXGIFactory6), (void**)&m_real6);
        m_real->QueryInterface(__uuidof(IDXGIFactory7), (void**)&m_real7);
    }

    ~ProxyDXGIFactory() {
        if (m_real7) m_real7->Release();
        if (m_real6) m_real6->Release();
        if (m_real5) m_real5->Release();
        if (m_real4) m_real4->Release();
        if (m_real3) m_real3->Release();
        if (m_real2) m_real2->Release();
        if (m_real1) m_real1->Release();
        if (m_real)  m_real->Release();
    }

    // IUnknown
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        *ppv = nullptr;
        if (riid == __uuidof(IUnknown) || riid == __uuidof(IDXGIObject) || riid == __uuidof(IDXGIFactory)) {
            *ppv = static_cast<IDXGIFactory*>(this);
            AddRef();
            return S_OK;
        }
        if (riid == __uuidof(IDXGIFactory1) && m_real1) { *ppv = static_cast<IDXGIFactory1*>(this); AddRef(); return S_OK; }
        if (riid == __uuidof(IDXGIFactory2) && m_real2) { *ppv = static_cast<IDXGIFactory2*>(this); AddRef(); return S_OK; }
        if (riid == __uuidof(IDXGIFactory3) && m_real3) { *ppv = static_cast<IDXGIFactory3*>(this); AddRef(); return S_OK; }
        if (riid == __uuidof(IDXGIFactory4) && m_real4) { *ppv = static_cast<IDXGIFactory4*>(this); AddRef(); return S_OK; }
        if (riid == __uuidof(IDXGIFactory5) && m_real5) { *ppv = static_cast<IDXGIFactory5*>(this); AddRef(); return S_OK; }
        if (riid == __uuidof(IDXGIFactory6) && m_real6) { *ppv = static_cast<IDXGIFactory6*>(this); AddRef(); return S_OK; }
        if (riid == __uuidof(IDXGIFactory7) && m_real7) { *ppv = static_cast<IDXGIFactory7*>(this); AddRef(); return S_OK; }
        return m_real->QueryInterface(riid, ppv);
    }

    ULONG STDMETHODCALLTYPE AddRef() override {
        return (ULONG)m_refCount.fetch_add(1, std::memory_order_relaxed) + 1;
    }

    ULONG STDMETHODCALLTYPE Release() override {
        ULONG r = (ULONG)m_refCount.fetch_sub(1, std::memory_order_acq_rel) - 1;
        if (r == 0) delete this;
        return r;
    }

    // IDXGIObject
    HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID Name, UINT DataSize, const void* pData) override { return m_real->SetPrivateData(Name, DataSize, pData); }
    HRESULT STDMETHODCALLTYPE SetPrivateDataInterface(REFGUID Name, const IUnknown* pUnknown) override { return m_real->SetPrivateDataInterface(Name, pUnknown); }
    HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID Name, UINT* pDataSize, void* pData) override { return m_real->GetPrivateData(Name, pDataSize, pData); }
    HRESULT STDMETHODCALLTYPE GetParent(REFIID riid, void** ppParent) override { return m_real->GetParent(riid, ppParent); }

    // IDXGIFactory
    HRESULT STDMETHODCALLTYPE EnumAdapters(UINT Adapter, IDXGIAdapter** ppAdapter) override { return m_real->EnumAdapters(Adapter, ppAdapter); }
    HRESULT STDMETHODCALLTYPE MakeWindowAssociation(HWND WindowHandle, UINT Flags) override { return m_real->MakeWindowAssociation(WindowHandle, Flags); }
    HRESULT STDMETHODCALLTYPE GetWindowAssociation(HWND* pWindowHandle) override { return m_real->GetWindowAssociation(pWindowHandle); }
    HRESULT STDMETHODCALLTYPE CreateSwapChain(IUnknown* pDevice, DXGI_SWAP_CHAIN_DESC* pDesc, IDXGISwapChain** ppSwapChain) override {
        HRESULT hr = m_real->CreateSwapChain(pDevice, pDesc, ppSwapChain);
        if (SUCCEEDED(hr) && ppSwapChain && *ppSwapChain) {
            MaybeWrapSwapChain("CreateSwapChain", pDevice, ppSwapChain);
        }
        return hr;
    }
    HRESULT STDMETHODCALLTYPE CreateSoftwareAdapter(HMODULE Module, IDXGIAdapter** ppAdapter) override { return m_real->CreateSoftwareAdapter(Module, ppAdapter); }

    // IDXGIFactory1
    HRESULT STDMETHODCALLTYPE EnumAdapters1(UINT Adapter, IDXGIAdapter1** ppAdapter) override { return m_real1->EnumAdapters1(Adapter, ppAdapter); }
    BOOL    STDMETHODCALLTYPE IsCurrent() override { return m_real1->IsCurrent(); }

    // IDXGIFactory2
    BOOL    STDMETHODCALLTYPE IsWindowedStereoEnabled() override { return m_real2->IsWindowedStereoEnabled(); }
    HRESULT STDMETHODCALLTYPE CreateSwapChainForHwnd(IUnknown* pDevice, HWND hWnd, const DXGI_SWAP_CHAIN_DESC1* pDesc, const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* pFullscreenDesc, IDXGIOutput* pRestrictToOutput, IDXGISwapChain1** ppSwapChain) override {
        HRESULT hr = m_real2->CreateSwapChainForHwnd(pDevice, hWnd, pDesc, pFullscreenDesc, pRestrictToOutput, ppSwapChain);
        if (SUCCEEDED(hr) && ppSwapChain && *ppSwapChain) {
            MaybeWrapSwapChain("CreateSwapChainForHwnd", pDevice, ppSwapChain);
        }
        return hr;
    }
    HRESULT STDMETHODCALLTYPE CreateSwapChainForCoreWindow(IUnknown* pDevice, IUnknown* pWindow, const DXGI_SWAP_CHAIN_DESC1* pDesc, IDXGIOutput* pRestrictToOutput, IDXGISwapChain1** ppSwapChain) override {
        HRESULT hr = m_real2->CreateSwapChainForCoreWindow(pDevice, pWindow, pDesc, pRestrictToOutput, ppSwapChain);
        if (SUCCEEDED(hr) && ppSwapChain && *ppSwapChain) {
            MaybeWrapSwapChain("CreateSwapChainForCoreWindow", pDevice, ppSwapChain);
        }
        return hr;
    }
    HRESULT STDMETHODCALLTYPE GetSharedResourceAdapterLuid(HANDLE hResource, LUID* pLuid) override { return m_real2->GetSharedResourceAdapterLuid(hResource, pLuid); }
    HRESULT STDMETHODCALLTYPE RegisterStereoStatusWindow(HWND WindowHandle, UINT wMsg, DWORD* pdwCookie) override { return m_real2->RegisterStereoStatusWindow(WindowHandle, wMsg, pdwCookie); }
    HRESULT STDMETHODCALLTYPE RegisterStereoStatusEvent(HANDLE hEvent, DWORD* pdwCookie) override { return m_real2->RegisterStereoStatusEvent(hEvent, pdwCookie); }
    void    STDMETHODCALLTYPE UnregisterStereoStatus(DWORD dwCookie) override { m_real2->UnregisterStereoStatus(dwCookie); }
    HRESULT STDMETHODCALLTYPE RegisterOcclusionStatusWindow(HWND WindowHandle, UINT wMsg, DWORD* pdwCookie) override { return m_real2->RegisterOcclusionStatusWindow(WindowHandle, wMsg, pdwCookie); }
    HRESULT STDMETHODCALLTYPE RegisterOcclusionStatusEvent(HANDLE hEvent, DWORD* pdwCookie) override { return m_real2->RegisterOcclusionStatusEvent(hEvent, pdwCookie); }
    void    STDMETHODCALLTYPE UnregisterOcclusionStatus(DWORD dwCookie) override { m_real2->UnregisterOcclusionStatus(dwCookie); }
    HRESULT STDMETHODCALLTYPE CreateSwapChainForComposition(IUnknown* pDevice, const DXGI_SWAP_CHAIN_DESC1* pDesc, IDXGIOutput* pRestrictToOutput, IDXGISwapChain1** ppSwapChain) override {
        HRESULT hr = m_real2->CreateSwapChainForComposition(pDevice, pDesc, pRestrictToOutput, ppSwapChain);
        if (SUCCEEDED(hr) && ppSwapChain && *ppSwapChain) {
            MaybeWrapSwapChain("CreateSwapChainForComposition", pDevice, ppSwapChain);
        }
        return hr;
    }

    // IDXGIFactory3
    UINT STDMETHODCALLTYPE GetCreationFlags() override { return m_real3->GetCreationFlags(); }

    // IDXGIFactory4
    HRESULT STDMETHODCALLTYPE EnumAdapterByLuid(LUID AdapterLuid, REFIID riid, void** ppvAdapter) override { return m_real4->EnumAdapterByLuid(AdapterLuid, riid, ppvAdapter); }
    HRESULT STDMETHODCALLTYPE EnumWarpAdapter(REFIID riid, void** ppvAdapter) override { return m_real4->EnumWarpAdapter(riid, ppvAdapter); }

    // IDXGIFactory5
    HRESULT STDMETHODCALLTYPE CheckFeatureSupport(DXGI_FEATURE Feature, void* pFeatureSupportData, UINT FeatureSupportDataSize) override {
        return m_real5->CheckFeatureSupport(Feature, pFeatureSupportData, FeatureSupportDataSize);
    }

    // IDXGIFactory6
    HRESULT STDMETHODCALLTYPE EnumAdapterByGpuPreference(UINT Adapter, DXGI_GPU_PREFERENCE GpuPreference, REFIID riid, void** ppvAdapter) override {
        return m_real6->EnumAdapterByGpuPreference(Adapter, GpuPreference, riid, ppvAdapter);
    }

    // IDXGIFactory7
    HRESULT STDMETHODCALLTYPE RegisterAdaptersChangedEvent(HANDLE hEvent, DWORD* pdwCookie) override { return m_real7->RegisterAdaptersChangedEvent(hEvent, pdwCookie); }
    HRESULT STDMETHODCALLTYPE UnregisterAdaptersChangedEvent(DWORD dwCookie) override { return m_real7->UnregisterAdaptersChangedEvent(dwCookie); }

private:
    std::atomic<long> m_refCount;
    IDXGIFactory*     m_real;
    IDXGIFactory1*    m_real1;
    IDXGIFactory2*    m_real2;
    IDXGIFactory3*    m_real3;
    IDXGIFactory4*    m_real4;
    IDXGIFactory5*    m_real5;
    IDXGIFactory6*    m_real6;
    IDXGIFactory7*    m_real7;
};

static HRESULT WrapFactory(const char* apiName, REFIID riid, void** ppFactory) {
    if (!ppFactory || !*ppFactory) return S_OK;
    IUnknown* unk = static_cast<IUnknown*>(*ppFactory);
    IDXGIFactory* baseFactory = nullptr;
    if (FAILED(unk->QueryInterface(__uuidof(IDXGIFactory), (void**)&baseFactory)) || !baseFactory) {
        return S_OK;
    }
    // ProxyDXGIFactory takes ownership of baseFactory reference; release the original ref from CreateDXGIFactory*
    ProxyDXGIFactory* proxy = new ProxyDXGIFactory(baseFactory);
    void* outIface = nullptr;
    HRESULT qiHr = proxy->QueryInterface(riid, &outIface);
    proxy->Release(); // drop constructor's initial ref
    if (SUCCEEDED(qiHr) && outIface) {
        unk->Release(); // drop caller's original ref to real factory
        *ppFactory = outIface;
        LogMsg("%s: wrapped factory -> proxy=%p", apiName, outIface);
        return S_OK;
    }
    return S_OK;
}

// ---------------------------------------------------------------------------
// Exported Factory Entry Points
// ---------------------------------------------------------------------------
extern "C" HRESULT WINAPI Proxy_CreateDXGIFactory(REFIID riid, void** ppFactory) {
    EnsureRealDxgiLoaded();
    if (!g_pfnCreateDXGIFactory) return E_FAIL;
    HRESULT hr = g_pfnCreateDXGIFactory(riid, ppFactory);
    if (SUCCEEDED(hr) && ppFactory && *ppFactory) {
        WrapFactory("CreateDXGIFactory", riid, ppFactory);
    }
    return hr;
}

extern "C" HRESULT WINAPI Proxy_CreateDXGIFactory1(REFIID riid, void** ppFactory) {
    EnsureRealDxgiLoaded();
    if (!g_pfnCreateDXGIFactory1) return E_FAIL;
    HRESULT hr = g_pfnCreateDXGIFactory1(riid, ppFactory);
    if (SUCCEEDED(hr) && ppFactory && *ppFactory) {
        WrapFactory("CreateDXGIFactory1", riid, ppFactory);
    }
    return hr;
}

extern "C" HRESULT WINAPI Proxy_CreateDXGIFactory2(UINT Flags, REFIID riid, void** ppFactory) {
    EnsureRealDxgiLoaded();
    if (!g_pfnCreateDXGIFactory2) return E_FAIL;
    HRESULT hr = g_pfnCreateDXGIFactory2(Flags, riid, ppFactory);
    if (SUCCEEDED(hr) && ppFactory && *ppFactory) {
        WrapFactory("CreateDXGIFactory2", riid, ppFactory);
    }
    return hr;
}

BOOL WINAPI DllMain(HINSTANCE hinstDLL, DWORD fdwReason, LPVOID) {
    if (fdwReason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(hinstDLL);
    } else if (fdwReason == DLL_PROCESS_DETACH) {
        if (g_logFile) {
            fflush(g_logFile);
            fclose(g_logFile);
            g_logFile = nullptr;
        }
    }
    return TRUE;
}
