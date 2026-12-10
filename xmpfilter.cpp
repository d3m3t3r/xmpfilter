#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <objbase.h>
#include <initguid.h>
#include <dshow.h>
#include <qnetwork.h>
#include <xmp.h>

#include <atomic>
#include <mutex>
#include <thread>
#include <string>
#include <cstring>
#include <algorithm>

// {7B9F4D21-6C3E-4A89-9E12-3F8A1C5D7E90}
DEFINE_GUID(CLSID_XmpSourceFilter,
    0x7b9f4d21, 0x6c3e, 0x4a89, 0x9e, 0x12, 0x3f, 0x8a, 0x1c, 0x5d, 0x7e, 0x90);

static HINSTANCE g_hInst = nullptr;
static std::atomic<long> g_cDllRef{0};

// Audio output configuration (48 kHz, 16-bit stereo, spline interpolation)
static constexpr int SAMPLE_RATE = 48000;
static constexpr int CHANNELS    = 2;
static constexpr int BITS        = 16;
static constexpr int BLOCK_ALIGN = CHANNELS * (BITS / 8);
static constexpr int XMP_INTERP  = XMP_INTERP_SPLINE;
static constexpr int XMP_DSP     = XMP_DSP_LOWPASS;
static constexpr REFERENCE_TIME UNITS_PER_MS = 10000LL;

static std::string WideToUtf8(LPCOLESTR wstr) {
    if (!wstr) return {};
    int len = WideCharToMultiByte(CP_UTF8, 0, wstr, -1, nullptr, 0, nullptr, nullptr);
    if (len <= 0) return {};
    std::string out(len - 1, '\0');
    WideCharToMultiByte(CP_UTF8, 0, wstr, -1, out.data(), len, nullptr, nullptr);
    return out;
}

static std::wstring MultiByteToWideBestEffort(const char* str) {
    if (!str || !*str) return {};
    int len = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, str, -1, nullptr, 0);
    UINT cp = CP_UTF8;
    if (len <= 0) {
        cp = CP_ACP;
        len = MultiByteToWideChar(cp, 0, str, -1, nullptr, 0);
    }
    if (len <= 0) return {};
    std::wstring out(len - 1, L'\0');
    MultiByteToWideChar(cp, 0, str, -1, out.data(), len);
    while (!out.empty() && (out.back() == L' ' || out.back() == L'\r' || out.back() == L'\n' || out.back() == L'\t')) {
        out.pop_back();
    }
    return out;
}

static BSTR AllocBstr(const std::wstring& s) {
    return SysAllocStringLen(s.data(), static_cast<UINT>(s.size()));
}

static void InitPcmMediaType(AM_MEDIA_TYPE* pmt) {
    ZeroMemory(pmt, sizeof(AM_MEDIA_TYPE));
    pmt->majortype            = MEDIATYPE_Audio;
    pmt->subtype              = MEDIASUBTYPE_PCM;
    pmt->bFixedSizeSamples    = TRUE;
    pmt->bTemporalCompression = FALSE;
    pmt->lSampleSize          = BLOCK_ALIGN;
    pmt->formattype           = FORMAT_WaveFormatEx;
    pmt->cbFormat             = sizeof(WAVEFORMATEX);

    auto* pwfx = static_cast<WAVEFORMATEX*>(CoTaskMemAlloc(sizeof(WAVEFORMATEX)));
    ZeroMemory(pwfx, sizeof(WAVEFORMATEX));
    pwfx->wFormatTag      = WAVE_FORMAT_PCM;
    pwfx->nChannels       = CHANNELS;
    pwfx->nSamplesPerSec  = SAMPLE_RATE;
    pwfx->wBitsPerSample  = BITS;
    pwfx->nBlockAlign     = BLOCK_ALIGN;
    pwfx->nAvgBytesPerSec = SAMPLE_RATE * BLOCK_ALIGN;
    pmt->pbFormat         = reinterpret_cast<BYTE*>(pwfx);
}

static void FreeMediaTypeFields(AM_MEDIA_TYPE& mt) {
    if (mt.cbFormat != 0 && mt.pbFormat) {
        CoTaskMemFree(mt.pbFormat);
        mt.pbFormat = nullptr;
        mt.cbFormat = 0;
    }
    if (mt.pUnk) {
        mt.pUnk->Release();
        mt.pUnk = nullptr;
    }
}

class CXmpFilter;

// --- Minimal IEnumMediaTypes ---
class CEnumMediaTypes : public IEnumMediaTypes {
    std::atomic<long> m_ref{1};
    int m_index = 0;
public:
    CEnumMediaTypes(int idx = 0) : m_index(idx) { g_cDllRef++; }
    ~CEnumMediaTypes() { g_cDllRef--; }

    STDMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == IID_IUnknown || riid == IID_IEnumMediaTypes) {
            *ppv = static_cast<IEnumMediaTypes*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    STDMETHODIMP_(ULONG) AddRef() override { return ++m_ref; }
    STDMETHODIMP_(ULONG) Release() override {
        long c = --m_ref;
        if (c == 0) delete this;
        return c;
    }
    STDMETHODIMP Next(ULONG cMediaTypes, AM_MEDIA_TYPE** ppMediaTypes, ULONG* pcFetched) override {
        if (!ppMediaTypes) return E_POINTER;
        ULONG fetched = 0;
        while (fetched < cMediaTypes && m_index == 0) {
            auto* pmt = static_cast<AM_MEDIA_TYPE*>(CoTaskMemAlloc(sizeof(AM_MEDIA_TYPE)));
            InitPcmMediaType(pmt);
            ppMediaTypes[fetched++] = pmt;
            m_index++;
        }
        if (pcFetched) *pcFetched = fetched;
        return (fetched == cMediaTypes) ? S_OK : S_FALSE;
    }
    STDMETHODIMP Skip(ULONG cMediaTypes) override {
        m_index += static_cast<int>(cMediaTypes);
        return (m_index <= 1) ? S_OK : S_FALSE;
    }
    STDMETHODIMP Reset() override { m_index = 0; return S_OK; }
    STDMETHODIMP Clone(IEnumMediaTypes** ppEnum) override {
        if (!ppEnum) return E_POINTER;
        *ppEnum = new CEnumMediaTypes(m_index);
        return S_OK;
    }
};

// --- Minimal IEnumPins ---
class CEnumPins : public IEnumPins {
    std::atomic<long> m_ref{1};
    IPin* m_pin;
    int m_index = 0;
public:
    CEnumPins(IPin* pin, int idx = 0) : m_pin(pin), m_index(idx) {
        g_cDllRef++;
        if (m_pin) m_pin->AddRef();
    }
    ~CEnumPins() {
        if (m_pin) m_pin->Release();
        g_cDllRef--;
    }
    STDMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == IID_IUnknown || riid == IID_IEnumPins) {
            *ppv = static_cast<IEnumPins*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    STDMETHODIMP_(ULONG) AddRef() override { return ++m_ref; }
    STDMETHODIMP_(ULONG) Release() override {
        long c = --m_ref;
        if (c == 0) delete this;
        return c;
    }
    STDMETHODIMP Next(ULONG cPins, IPin** ppPins, ULONG* pcFetched) override {
        if (!ppPins) return E_POINTER;
        ULONG fetched = 0;
        while (fetched < cPins && m_index == 0 && m_pin) {
            m_pin->AddRef();
            ppPins[fetched++] = m_pin;
            m_index++;
        }
        if (pcFetched) *pcFetched = fetched;
        return (fetched == cPins) ? S_OK : S_FALSE;
    }
    STDMETHODIMP Skip(ULONG cPins) override {
        m_index += static_cast<int>(cPins);
        return (m_index <= 1) ? S_OK : S_FALSE;
    }
    STDMETHODIMP Reset() override { m_index = 0; return S_OK; }
    STDMETHODIMP Clone(IEnumPins** ppEnum) override {
        if (!ppEnum) return E_POINTER;
        *ppEnum = new CEnumPins(m_pin, m_index);
        return S_OK;
    }
};

// --- Output Pin with IMediaSeeking ---
class CXmpOutputPin : public IPin, public IMediaSeeking {
    CXmpFilter* m_pFilter;
    IPin* m_pConnected = nullptr;
    IMemInputPin* m_pInputPin = nullptr;
    IMemAllocator* m_pAllocator = nullptr;
    AM_MEDIA_TYPE m_mt{};

    std::thread m_worker;
    std::mutex m_xmpMutex;
    xmp_context m_ctx = nullptr;

    std::atomic<bool> m_running{false};
    std::atomic<bool> m_paused{false};
    std::atomic<bool> m_flushing{false};

    REFERENCE_TIME m_rtDuration = 0;
    REFERENCE_TIME m_rtStart    = 0;
    REFERENCE_TIME m_rtStop     = 0;
    double m_dRate              = 1.0;

public:
    CXmpOutputPin(CXmpFilter* pFilter) : m_pFilter(pFilter) {
        InitPcmMediaType(&m_mt);
    }
    ~CXmpOutputPin() {
        StopThread();
        Disconnect();
        FreeMediaTypeFields(m_mt);
    }

    void SetContextAndDuration(xmp_context ctx, REFERENCE_TIME duration) {
        std::lock_guard<std::mutex> lock(m_xmpMutex);
        m_ctx        = ctx;
        m_rtDuration = duration;
        m_rtStart    = 0;
        m_rtStop     = duration;
    }

    // IUnknown (delegated to parent filter)
    STDMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == IID_IUnknown || riid == IID_IPin) {
            *ppv = static_cast<IPin*>(this);
            AddRef();
            return S_OK;
        }
        if (riid == IID_IMediaSeeking) {
            *ppv = static_cast<IMediaSeeking*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    STDMETHODIMP_(ULONG) AddRef() override;
    STDMETHODIMP_(ULONG) Release() override;

    // IPin
    STDMETHODIMP Connect(IPin* pReceivePin, const AM_MEDIA_TYPE* pmt) override {
        if (!pReceivePin) return E_POINTER;
        if (m_pConnected) return VFW_E_ALREADY_CONNECTED;
        if (pmt && (pmt->majortype != GUID_NULL && pmt->majortype != MEDIATYPE_Audio)) {
            return VFW_E_TYPE_NOT_ACCEPTED;
        }

        if (FAILED(pReceivePin->QueryInterface(IID_IMemInputPin, reinterpret_cast<void**>(&m_pInputPin)))) {
            return VFW_E_NO_TRANSPORT;
        }

        HRESULT hr = pReceivePin->ReceiveConnection(this, &m_mt);
        if (FAILED(hr)) {
            m_pInputPin->Release();
            m_pInputPin = nullptr;
            return hr;
        }

        ALLOCATOR_PROPERTIES req{}, actual{};
        m_pInputPin->GetAllocatorRequirements(&req);
        if (req.cBuffers < 4) req.cBuffers = 4;
        long minBuf = (SAMPLE_RATE / 10) * BLOCK_ALIGN;
        if (req.cbBuffer < minBuf) req.cbBuffer = minBuf;
        if (req.cbAlign < 1) req.cbAlign = 1;

        if (FAILED(m_pInputPin->GetAllocator(&m_pAllocator)) || !m_pAllocator) {
            hr = CoCreateInstance(CLSID_MemoryAllocator, nullptr, CLSCTX_INPROC_SERVER,
                                  IID_IMemAllocator, reinterpret_cast<void**>(&m_pAllocator));
            if (FAILED(hr) || !m_pAllocator) {
                m_pInputPin->Release();
                m_pInputPin = nullptr;
                return VFW_E_NO_ALLOCATOR;
            }
        }

        hr = m_pAllocator->SetProperties(&req, &actual);
        if (FAILED(hr)) {
            m_pAllocator->Release();
            m_pAllocator = nullptr;
            m_pInputPin->Release();
            m_pInputPin = nullptr;
            return hr;
        }

        hr = m_pInputPin->NotifyAllocator(m_pAllocator, FALSE);
        if (FAILED(hr)) {
            m_pAllocator->Release();
            m_pAllocator = nullptr;
            m_pInputPin->Release();
            m_pInputPin = nullptr;
            return hr;
        }

        m_pConnected = pReceivePin;
        m_pConnected->AddRef();
        return S_OK;
    }

    STDMETHODIMP ReceiveConnection(IPin*, const AM_MEDIA_TYPE*) override { return E_UNEXPECTED; }

    STDMETHODIMP Disconnect() override {
        if (!m_pConnected) return S_FALSE;
        if (m_pAllocator) { m_pAllocator->Decommit(); m_pAllocator->Release(); m_pAllocator = nullptr; }
        if (m_pInputPin)  { m_pInputPin->Release(); m_pInputPin = nullptr; }
        m_pConnected->Release();
        m_pConnected = nullptr;
        return S_OK;
    }

    STDMETHODIMP ConnectedTo(IPin** pPin) override {
        if (!pPin) return E_POINTER;
        if (!m_pConnected) { *pPin = nullptr; return VFW_E_NOT_CONNECTED; }
        m_pConnected->AddRef();
        *pPin = m_pConnected;
        return S_OK;
    }

    STDMETHODIMP ConnectionMediaType(AM_MEDIA_TYPE* pmt) override {
        if (!pmt) return E_POINTER;
        if (!m_pConnected) return VFW_E_NOT_CONNECTED;
        InitPcmMediaType(pmt);
        return S_OK;
    }

    STDMETHODIMP QueryPinInfo(PIN_INFO* pInfo) override;
    STDMETHODIMP QueryDirection(PIN_DIRECTION* pPinDir) override {
        if (!pPinDir) return E_POINTER;
        *pPinDir = PINDIR_OUTPUT;
        return S_OK;
    }
    STDMETHODIMP QueryId(LPWSTR* Id) override {
        if (!Id) return E_POINTER;
        *Id = static_cast<LPWSTR>(CoTaskMemAlloc(8));
        wcscpy(*Id, L"Out");
        return S_OK;
    }
    STDMETHODIMP QueryAccept(const AM_MEDIA_TYPE* pmt) override {
        if (!pmt) return E_POINTER;
        return (pmt->majortype == MEDIATYPE_Audio && pmt->subtype == MEDIASUBTYPE_PCM) ? S_OK : S_FALSE;
    }
    STDMETHODIMP EnumMediaTypes(IEnumMediaTypes** ppEnum) override {
        if (!ppEnum) return E_POINTER;
        *ppEnum = new CEnumMediaTypes();
        return S_OK;
    }
    STDMETHODIMP QueryInternalConnections(IPin**, ULONG*) override { return E_NOTIMPL; }
    STDMETHODIMP EndOfStream() override { return E_UNEXPECTED; }
    STDMETHODIMP BeginFlush() override { return E_UNEXPECTED; }
    STDMETHODIMP EndFlush() override { return E_UNEXPECTED; }
    STDMETHODIMP NewSegment(REFERENCE_TIME, REFERENCE_TIME, double) override { return E_UNEXPECTED; }

    // --- IMediaSeeking Implementation ---
    STDMETHODIMP GetCapabilities(DWORD* pCapabilities) override {
        if (!pCapabilities) return E_POINTER;
        *pCapabilities = AM_SEEKING_CanSeekAbsolute |
                         AM_SEEKING_CanSeekForwards |
                         AM_SEEKING_CanSeekBackwards |
                         AM_SEEKING_CanGetDuration |
                         AM_SEEKING_CanGetStopPos;
        return S_OK;
    }

    STDMETHODIMP CheckCapabilities(DWORD* pCapabilities) override {
        if (!pCapabilities) return E_POINTER;
        DWORD caps = 0;
        GetCapabilities(&caps);
        return ((caps & *pCapabilities) == *pCapabilities) ? S_OK : S_FALSE;
    }

    STDMETHODIMP IsFormatSupported(const GUID* pFormat) override {
        if (!pFormat) return E_POINTER;
        return (*pFormat == TIME_FORMAT_MEDIA_TIME) ? S_OK : S_FALSE;
    }

    STDMETHODIMP QueryPreferredFormat(GUID* pFormat) override {
        if (!pFormat) return E_POINTER;
        *pFormat = TIME_FORMAT_MEDIA_TIME;
        return S_OK;
    }

    STDMETHODIMP GetTimeFormat(GUID* pFormat) override {
        return QueryPreferredFormat(pFormat);
    }

    STDMETHODIMP IsUsingTimeFormat(const GUID* pFormat) override {
        return IsFormatSupported(pFormat);
    }

    STDMETHODIMP SetTimeFormat(const GUID* pFormat) override {
        if (!pFormat) return E_POINTER;
        return (*pFormat == TIME_FORMAT_MEDIA_TIME) ? S_OK : E_INVALIDARG;
    }

    STDMETHODIMP GetDuration(LONGLONG* pDuration) override {
        if (!pDuration) return E_POINTER;
        *pDuration = m_rtDuration;
        return S_OK;
    }

    STDMETHODIMP GetStopPosition(LONGLONG* pStop) override {
        if (!pStop) return E_POINTER;
        *pStop = m_rtStop;
        return S_OK;
    }

    STDMETHODIMP GetCurrentPosition(LONGLONG* pCurrent) override {
        if (!pCurrent) return E_POINTER;
        *pCurrent = m_rtStart;
        return S_OK;
    }

    STDMETHODIMP ConvertTimeFormat(LONGLONG* pTarget, const GUID* pTargetFormat,
                                   LONGLONG Source, const GUID* pSourceFormat) override {
        if (!pTarget) return E_POINTER;
        if (pTargetFormat && *pTargetFormat != TIME_FORMAT_MEDIA_TIME) return E_INVALIDARG;
        if (pSourceFormat && *pSourceFormat != TIME_FORMAT_MEDIA_TIME) return E_INVALIDARG;
        *pTarget = Source;
        return S_OK;
    }

    STDMETHODIMP SetPositions(LONGLONG* pCurrent, DWORD dwCurrentFlags,
                              LONGLONG* pStop, DWORD dwStopFlags) override {
        bool updateStart = false;
        bool updateStop  = false;
        REFERENCE_TIME newStart = m_rtStart;
        REFERENCE_TIME newStop  = m_rtStop;

        DWORD curPosBits = dwCurrentFlags & AM_SEEKING_PositioningBitsMask;
        if (curPosBits == AM_SEEKING_AbsolutePositioning && pCurrent) {
            newStart = std::clamp(*pCurrent, 0LL, m_rtDuration);
            updateStart = true;
        } else if (curPosBits == AM_SEEKING_RelativePositioning && pCurrent) {
            newStart = std::clamp(m_rtStart + *pCurrent, 0LL, m_rtDuration);
            updateStart = true;
        }

        DWORD stopPosBits = dwStopFlags & AM_SEEKING_PositioningBitsMask;
        if (stopPosBits == AM_SEEKING_AbsolutePositioning && pStop) {
            newStop = std::clamp(*pStop, 0LL, m_rtDuration);
            updateStop = true;
        } else if (stopPosBits == AM_SEEKING_RelativePositioning && pStop) {
            newStop = std::clamp(m_rtStop + *pStop, 0LL, m_rtDuration);
            updateStop = true;
        }

        if ((dwCurrentFlags & AM_SEEKING_ReturnTime) && pCurrent) *pCurrent = newStart;
        if ((dwStopFlags & AM_SEEKING_ReturnTime) && pStop)       *pStop    = newStop;

        if (!updateStart && !updateStop) return S_OK;

        bool wasRunning = m_running.load();
        if (wasRunning && m_pConnected) {
            m_flushing = true;
            m_pConnected->BeginFlush();
            if (m_pAllocator) m_pAllocator->Decommit();
            if (m_worker.joinable()) m_worker.join();
            m_running = false;
        }

        {
            std::lock_guard<std::mutex> lock(m_xmpMutex);
            if (updateStart) m_rtStart = newStart;
            if (updateStop)  m_rtStop  = newStop;
        }

        if (wasRunning && m_pConnected) {
            m_pConnected->EndFlush();
            m_flushing = false;
            StartThread(m_paused.load());
        }

        return S_OK;
    }

    STDMETHODIMP GetPositions(LONGLONG* pCurrent, LONGLONG* pStop) override {
        if (pCurrent) *pCurrent = m_rtStart;
        if (pStop)    *pStop    = m_rtStop;
        return S_OK;
    }

    STDMETHODIMP GetAvailable(LONGLONG* pEarliest, LONGLONG* pLatest) override {
        if (pEarliest) *pEarliest = 0;
        if (pLatest)   *pLatest   = m_rtDuration;
        return S_OK;
    }

    STDMETHODIMP SetRate(double dRate) override {
        if (dRate <= 0.0) return E_INVALIDARG;
        m_dRate = dRate;
        return S_OK;
    }

    STDMETHODIMP GetRate(double* pdRate) override {
        if (!pdRate) return E_POINTER;
        *pdRate = m_dRate;
        return S_OK;
    }

    STDMETHODIMP GetPreroll(LONGLONG* pllPreroll) override {
        if (!pllPreroll) return E_POINTER;
        *pllPreroll = 0;
        return S_OK;
    }

    void StartThread(bool paused);
    void SetPaused(bool paused) { m_paused = paused; }
    void StopThread();
};

// --- Main Filter with IAMMediaContent Metadata ---
class CXmpFilter : public IBaseFilter, public IFileSourceFilter, public IAMMediaContent {
    std::atomic<long> m_ref{1};
    FILTER_STATE m_state = State_Stopped;
    IFilterGraph* m_pGraph = nullptr;
    IReferenceClock* m_pClock = nullptr;
    WCHAR m_achName[128] = L"Libxmp Source Filter";
    std::wstring m_fileName;
    std::wstring m_modTitle;
    std::wstring m_modFormat;
    std::wstring m_modComment;
    xmp_context m_ctx = nullptr;
    CXmpOutputPin m_pin;

public:
    CXmpFilter() : m_pin(this) {
        g_cDllRef++;
        m_ctx = xmp_create_context();
    }
    ~CXmpFilter() {
        Stop();
        if (m_pClock) m_pClock->Release();
        if (m_ctx) {
            xmp_release_module(m_ctx);
            xmp_free_context(m_ctx);
        }
        g_cDllRef--;
    }

    STDMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == IID_IUnknown || riid == IID_IPersist || riid == IID_IMediaFilter || riid == IID_IBaseFilter) {
            *ppv = static_cast<IBaseFilter*>(this);
            AddRef();
            return S_OK;
        }
        if (riid == IID_IFileSourceFilter) {
            *ppv = static_cast<IFileSourceFilter*>(this);
            AddRef();
            return S_OK;
        }
        if (riid == IID_IAMMediaContent || riid == IID_IDispatch) {
            *ppv = static_cast<IAMMediaContent*>(this);
            AddRef();
            return S_OK;
        }
        if (riid == IID_IMediaSeeking) {
            return m_pin.QueryInterface(riid, ppv);
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    STDMETHODIMP_(ULONG) AddRef() override { return ++m_ref; }
    STDMETHODIMP_(ULONG) Release() override {
        long c = --m_ref;
        if (c == 0) delete this;
        return c;
    }

    STDMETHODIMP GetClassID(CLSID* pClassID) override {
        if (!pClassID) return E_POINTER;
        *pClassID = CLSID_XmpSourceFilter;
        return S_OK;
    }

    STDMETHODIMP Stop() override {
        m_pin.StopThread();
        m_state = State_Stopped;
        return S_OK;
    }
    STDMETHODIMP Pause() override {
        if (m_state == State_Stopped) {
            m_pin.StartThread(true);
        } else {
            m_pin.SetPaused(true);
        }
        m_state = State_Paused;
        return S_OK;
    }
    STDMETHODIMP Run(REFERENCE_TIME) override {
        if (m_state == State_Stopped) {
            m_pin.StartThread(false);
        } else {
            m_pin.SetPaused(false);
        }
        m_state = State_Running;
        return S_OK;
    }
    STDMETHODIMP GetState(DWORD, FILTER_STATE* State) override {
        if (!State) return E_POINTER;
        *State = m_state;
        return S_OK;
    }
    STDMETHODIMP SetSyncSource(IReferenceClock* pClock) override {
        if (m_pClock) m_pClock->Release();
        m_pClock = pClock;
        if (m_pClock) m_pClock->AddRef();
        return S_OK;
    }
    STDMETHODIMP GetSyncSource(IReferenceClock** pClock) override {
        if (!pClock) return E_POINTER;
        *pClock = m_pClock;
        if (m_pClock) m_pClock->AddRef();
        return S_OK;
    }

    STDMETHODIMP EnumPins(IEnumPins** ppEnum) override {
        if (!ppEnum) return E_POINTER;
        *ppEnum = new CEnumPins(&m_pin);
        return S_OK;
    }
    STDMETHODIMP FindPin(LPCWSTR Id, IPin** ppPin) override {
        if (!ppPin) return E_POINTER;
        if (Id && wcscmp(Id, L"Out") == 0) {
            m_pin.AddRef();
            *ppPin = &m_pin;
            return S_OK;
        }
        *ppPin = nullptr;
        return VFW_E_NOT_FOUND;
    }
    STDMETHODIMP QueryFilterInfo(FILTER_INFO* pInfo) override {
        if (!pInfo) return E_POINTER;
        wcsncpy(pInfo->achName, m_achName, 128);
        pInfo->pGraph = m_pGraph;
        if (m_pGraph) m_pGraph->AddRef();
        return S_OK;
    }
    STDMETHODIMP JoinFilterGraph(IFilterGraph* pGraph, LPCWSTR pName) override {
        m_pGraph = pGraph;
        if (pName) wcsncpy(m_achName, pName, 128);
        return S_OK;
    }
    STDMETHODIMP QueryVendorInfo(LPWSTR* pVendorInfo) override { return E_NOTIMPL; }

    STDMETHODIMP Load(LPCOLESTR pszFileName, const AM_MEDIA_TYPE*) override {
        if (!pszFileName) return E_POINTER;
        std::string utf8Path = WideToUtf8(pszFileName);
        if (utf8Path.empty()) return E_FAIL;

        if (xmp_load_module(m_ctx, utf8Path.c_str()) < 0) {
            return E_FAIL;
        }

        xmp_scan_module(m_ctx);
        xmp_frame_info fi{};
        xmp_get_frame_info(m_ctx, &fi);

        xmp_module_info mi{};
        xmp_get_module_info(m_ctx, &mi);
        if (mi.mod) {
            m_modTitle  = MultiByteToWideBestEffort(mi.mod->name);
            m_modFormat = MultiByteToWideBestEffort(mi.mod->type);
        }
        if (mi.comment) {
            m_modComment = MultiByteToWideBestEffort(mi.comment);
        }

        REFERENCE_TIME totalDuration = static_cast<REFERENCE_TIME>(fi.total_time) * UNITS_PER_MS;
        m_pin.SetContextAndDuration(m_ctx, totalDuration);

        m_fileName = pszFileName;
        return S_OK;
    }

    STDMETHODIMP GetCurFile(LPOLESTR* ppszFileName, AM_MEDIA_TYPE* pmt) override {
        if (!ppszFileName) return E_POINTER;
        if (m_fileName.empty()) return E_FAIL;
        size_t bytes = (m_fileName.size() + 1) * sizeof(WCHAR);
        *ppszFileName = static_cast<LPOLESTR>(CoTaskMemAlloc(bytes));
        memcpy(*ppszFileName, m_fileName.c_str(), bytes);
        if (pmt) InitPcmMediaType(pmt);
        return S_OK;
    }

    // --- IDispatch (required by IAMMediaContent) ---
    STDMETHODIMP GetTypeInfoCount(UINT* pctinfo) override {
        if (pctinfo) *pctinfo = 0;
        return S_OK;
    }
    STDMETHODIMP GetTypeInfo(UINT, LCID, ITypeInfo**) override { return E_NOTIMPL; }
    STDMETHODIMP GetIDsOfNames(REFIID, LPOLESTR*, UINT, LCID, DISPID*) override { return E_NOTIMPL; }
    STDMETHODIMP Invoke(DISPID, REFIID, LCID, WORD, DISPPARAMS*, VARIANT*, EXCEPINFO*, UINT*) override { return E_NOTIMPL; }

    // --- IAMMediaContent (13 methods in MinGW qnetwork.h) ---
    STDMETHODIMP get_AuthorName(BSTR* pbstrAuthorName) override {
        if (!pbstrAuthorName) return E_POINTER;
        *pbstrAuthorName = nullptr;
        return VFW_E_NOT_FOUND;
    }
    STDMETHODIMP get_Title(BSTR* pbstrTitle) override {
        if (!pbstrTitle) return E_POINTER;
        if (m_modTitle.empty()) {
            *pbstrTitle = nullptr;
            return VFW_E_NOT_FOUND;
        }
        *pbstrTitle = AllocBstr(m_modTitle);
        return S_OK;
    }
    STDMETHODIMP get_Rating(BSTR* pbstrRating) override {
        if (!pbstrRating) return E_POINTER;
        *pbstrRating = nullptr;
        return VFW_E_NOT_FOUND;
    }
    STDMETHODIMP get_Description(BSTR* pbstrDescription) override {
        if (!pbstrDescription) return E_POINTER;
        std::wstring desc;
        if (!m_modFormat.empty()) desc = m_modFormat;
        if (!m_modComment.empty()) {
            if (!desc.empty()) desc += L"\r\n";
            desc += m_modComment;
        }
        if (desc.empty()) {
            *pbstrDescription = nullptr;
            return VFW_E_NOT_FOUND;
        }
        *pbstrDescription = AllocBstr(desc);
        return S_OK;
    }
    STDMETHODIMP get_Copyright(BSTR* pbstrCopyright) override {
        if (!pbstrCopyright) return E_POINTER;
        *pbstrCopyright = nullptr;
        return VFW_E_NOT_FOUND;
    }
    STDMETHODIMP get_BaseURL(BSTR* pbstrBaseURL) override {
        if (!pbstrBaseURL) return E_POINTER;
        *pbstrBaseURL = nullptr;
        return VFW_E_NOT_FOUND;
    }
    STDMETHODIMP get_LogoURL(BSTR* pbstrLogoURL) override {
        if (!pbstrLogoURL) return E_POINTER;
        *pbstrLogoURL = nullptr;
        return VFW_E_NOT_FOUND;
    }
    STDMETHODIMP get_LogoIconURL(BSTR* pbstrLogoURL) override {
        if (!pbstrLogoURL) return E_POINTER;
        *pbstrLogoURL = nullptr;
        return VFW_E_NOT_FOUND;
    }
    STDMETHODIMP get_WatermarkURL(BSTR* pbstrWatermarkURL) override {
        if (!pbstrWatermarkURL) return E_POINTER;
        *pbstrWatermarkURL = nullptr;
        return VFW_E_NOT_FOUND;
    }
    STDMETHODIMP get_MoreInfoURL(BSTR* pbstrMoreInfoURL) override {
        if (!pbstrMoreInfoURL) return E_POINTER;
        *pbstrMoreInfoURL = nullptr;
        return VFW_E_NOT_FOUND;
    }
    STDMETHODIMP get_MoreInfoText(BSTR* pbstrMoreInfoText) override {
        if (!pbstrMoreInfoText) return E_POINTER;
        *pbstrMoreInfoText = nullptr;
        return VFW_E_NOT_FOUND;
    }
    STDMETHODIMP get_MoreInfoBannerImage(BSTR* pbstrMoreInfoBannerImage) override {
        if (!pbstrMoreInfoBannerImage) return E_POINTER;
        *pbstrMoreInfoBannerImage = nullptr;
        return VFW_E_NOT_FOUND;
    }
    STDMETHODIMP get_MoreInfoBannerURL(BSTR* pbstrMoreInfoBannerURL) override {
        if (!pbstrMoreInfoBannerURL) return E_POINTER;
        *pbstrMoreInfoBannerURL = nullptr;
        return VFW_E_NOT_FOUND;
    }
};

// Pin out-of-line implementations
STDMETHODIMP_(ULONG) CXmpOutputPin::AddRef()  { return m_pFilter->AddRef(); }
STDMETHODIMP_(ULONG) CXmpOutputPin::Release() { return m_pFilter->Release(); }
STDMETHODIMP CXmpOutputPin::QueryPinInfo(PIN_INFO* pInfo) {
    if (!pInfo) return E_POINTER;
    pInfo->pFilter = m_pFilter;
    m_pFilter->AddRef();
    pInfo->dir = PINDIR_OUTPUT;
    wcscpy(pInfo->achName, L"Out");
    return S_OK;
}

void CXmpOutputPin::StartThread(bool paused) {
    if (m_running || !m_pConnected || !m_pAllocator || !m_pInputPin || !m_ctx) return;
    m_paused  = paused;
    m_running = true;
    m_pAllocator->Commit();

    m_worker = std::thread([this]() {
        REFERENCE_TIME segStart = 0;
        REFERENCE_TIME segStop  = 0;
        double rate = 1.0;

        {
            std::lock_guard<std::mutex> lock(m_xmpMutex);
            segStart = m_rtStart;
            segStop  = m_rtStop;
            rate     = m_dRate;

            xmp_start_player(m_ctx, SAMPLE_RATE, 0);
            xmp_set_player(m_ctx, XMP_PLAYER_INTERP, XMP_INTERP);
            xmp_set_player(m_ctx, XMP_PLAYER_DSP, XMP_DSP);
            if (segStart > 0) {
                xmp_seek_time(m_ctx, static_cast<int>(segStart / UNITS_PER_MS));
            }
        }

        m_pConnected->NewSegment(segStart, segStop, rate);

        REFERENCE_TIME rtStreamTime = 0;
        bool firstSample = true;

        while (m_running && !m_flushing) {
            if (m_paused && !firstSample) {
                Sleep(10);
                continue;
            }

            if (segStop > segStart && (segStart + rtStreamTime) >= segStop) {
                m_pConnected->EndOfStream();
                break;
            }

            IMediaSample* pSample = nullptr;
            if (FAILED(m_pAllocator->GetBuffer(&pSample, nullptr, nullptr, 0)) || !pSample)
                break;

            BYTE* pData = nullptr;
            pSample->GetPointer(&pData);
            long cbData = pSample->GetSize();

            int playRes = 0;
            {
                std::lock_guard<std::mutex> lock(m_xmpMutex);
                playRes = xmp_play_buffer(m_ctx, pData, cbData, 1);
            }

            if (playRes < 0) {
                pSample->Release();
                if (!m_flushing) m_pConnected->EndOfStream();
                break;
            }

            LONGLONG numSamples = cbData / BLOCK_ALIGN;
            REFERENCE_TIME dur  = static_cast<REFERENCE_TIME>(((numSamples * 10000000LL) / SAMPLE_RATE) / rate);
            REFERENCE_TIME rtEnd = rtStreamTime + dur;

            pSample->SetTime(&rtStreamTime, &rtEnd);
            pSample->SetActualDataLength(cbData);
            pSample->SetSyncPoint(TRUE);
            pSample->SetDiscontinuity(firstSample ? TRUE : FALSE);
            firstSample = false;
            rtStreamTime = rtEnd;

            HRESULT hr = m_pInputPin->Receive(pSample);
            pSample->Release();
            if (FAILED(hr)) break;
        }

        {
            std::lock_guard<std::mutex> lock(m_xmpMutex);
            xmp_end_player(m_ctx);
        }
    });
}

void CXmpOutputPin::StopThread() {
    if (!m_running) return;
    m_running = false;
    if (m_pAllocator) m_pAllocator->Decommit();
    if (m_worker.joinable()) m_worker.join();
}

// --- COM ClassFactory & DLL Exports ---
class CClassFactory : public IClassFactory {
    std::atomic<long> m_ref{1};
public:
    CClassFactory() { g_cDllRef++; }
    ~CClassFactory() { g_cDllRef--; }
    STDMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == IID_IUnknown || riid == IID_IClassFactory) {
            *ppv = static_cast<IClassFactory*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    STDMETHODIMP_(ULONG) AddRef() override { return ++m_ref; }
    STDMETHODIMP_(ULONG) Release() override {
        long c = --m_ref;
        if (c == 0) delete this;
        return c;
    }
    STDMETHODIMP CreateInstance(IUnknown* pUnkOuter, REFIID riid, void** ppv) override {
        if (pUnkOuter) return CLASS_E_NOAGGREGATION;
        auto* pFilter = new CXmpFilter();
        HRESULT hr = pFilter->QueryInterface(riid, ppv);
        pFilter->Release();
        return hr;
    }
    STDMETHODIMP LockServer(BOOL fLock) override {
        if (fLock) g_cDllRef++; else g_cDllRef--;
        return S_OK;
    }
};

extern "C" BOOL WINAPI DllMain(HINSTANCE hinstDLL, DWORD fdwReason, LPVOID) {
    if (fdwReason == DLL_PROCESS_ATTACH) {
        g_hInst = hinstDLL;
        DisableThreadLibraryCalls(hinstDLL);
    }
    return TRUE;
}

extern "C" HRESULT __stdcall DllGetClassObject(REFCLSID rclsid, REFIID riid, void** ppv) {
    if (rclsid != CLSID_XmpSourceFilter) return CLASS_E_CLASSNOTAVAILABLE;
    auto* pFactory = new CClassFactory();
    HRESULT hr = pFactory->QueryInterface(riid, ppv);
    pFactory->Release();
    return hr;
}

extern "C" HRESULT __stdcall DllCanUnloadNow() {
    return (g_cDllRef == 0) ? S_OK : S_FALSE;
}

// --- COM & DirectShow Registry Helpers ---
static void SetRegString(HKEY root, const wchar_t* subkey, const wchar_t* valName, const wchar_t* data) {
    HKEY hKey;
    if (RegCreateKeyExW(root, subkey, 0, nullptr, 0, KEY_WRITE, nullptr, &hKey, nullptr) == ERROR_SUCCESS) {
        RegSetValueExW(hKey, valName, 0, REG_SZ, reinterpret_cast<const BYTE*>(data),
                       static_cast<DWORD>((wcslen(data) + 1) * sizeof(wchar_t)));
        RegCloseKey(hKey);
    }
}

extern "C" HRESULT __stdcall DllRegisterServer() {
    HRESULT hrCom = CoInitialize(nullptr);

    wchar_t dllPath[MAX_PATH];
    GetModuleFileNameW(g_hInst, dllPath, MAX_PATH);

    const wchar_t* clsidStr = L"{7B9F4D21-6C3E-4A89-9E12-3F8A1C5D7E90}";
    SetRegString(HKEY_CLASSES_ROOT, L"CLSID\\{7B9F4D21-6C3E-4A89-9E12-3F8A1C5D7E90}", nullptr, L"Libxmp Source Filter");
    SetRegString(HKEY_CLASSES_ROOT, L"CLSID\\{7B9F4D21-6C3E-4A89-9E12-3F8A1C5D7E90}\\InprocServer32", nullptr, dllPath);
    SetRegString(HKEY_CLASSES_ROOT, L"CLSID\\{7B9F4D21-6C3E-4A89-9E12-3F8A1C5D7E90}\\InprocServer32", L"ThreadingModel", L"Both");

    const wchar_t* exts[] = { L".xm", L".mod", L".s3m", L".it" };
    for (const wchar_t* ext : exts) {
        std::wstring key = std::wstring(L"Media Type\\Extensions\\") + ext;
        SetRegString(HKEY_CLASSES_ROOT, key.c_str(), L"Source Filter", clsidStr);
    }

    REGPINTYPES pinTypes{};
    pinTypes.clsMajorType = &MEDIATYPE_Audio;
    pinTypes.clsMinorType = &MEDIASUBTYPE_PCM;

    REGFILTERPINS rfp{};
    rfp.strName      = const_cast<LPWSTR>(L"Out");
    rfp.bRendered    = FALSE;
    rfp.bOutput      = TRUE;
    rfp.bZero        = FALSE;
    rfp.bMany        = FALSE;
    rfp.clsConnectsToFilter = nullptr;
    rfp.strConnectsToPin    = nullptr;
    rfp.nMediaTypes  = 1;
    rfp.lpMediaType  = &pinTypes;

    IFilterMapper2* pMapper = nullptr;
    HRESULT hr = CoCreateInstance(CLSID_FilterMapper2, nullptr, CLSCTX_INPROC_SERVER,
                                  IID_IFilterMapper2, reinterpret_cast<void**>(&pMapper));
    if (SUCCEEDED(hr) && pMapper) {
        REGFILTER2 rf2{};
        rf2.dwVersion = 1;
        rf2.dwMerit   = MERIT_PREFERRED;
        rf2.cPins     = 1;
        rf2.rgPins    = &rfp;
        hr = pMapper->RegisterFilter(CLSID_XmpSourceFilter, L"Libxmp Source Filter", nullptr,
                                     &CLSID_LegacyAmFilterCategory, nullptr, &rf2);
        pMapper->Release();
    }

    if (SUCCEEDED(hrCom)) CoUninitialize();
    return hr;
}

extern "C" HRESULT __stdcall DllUnregisterServer() {
    HRESULT hrCom = CoInitialize(nullptr);

    IFilterMapper2* pMapper = nullptr;
    if (SUCCEEDED(CoCreateInstance(CLSID_FilterMapper2, nullptr, CLSCTX_INPROC_SERVER,
                                   IID_IFilterMapper2, reinterpret_cast<void**>(&pMapper)))) {
        pMapper->UnregisterFilter(&CLSID_LegacyAmFilterCategory, nullptr, CLSID_XmpSourceFilter);
        pMapper->Release();
    }
    const wchar_t* exts[] = { L".xm", L".mod", L".s3m", L".it" };
    for (const wchar_t* ext : exts) {
        std::wstring key = std::wstring(L"Media Type\\Extensions\\") + ext;
        RegDeleteTreeW(HKEY_CLASSES_ROOT, key.c_str());
    }
    RegDeleteTreeW(HKEY_CLASSES_ROOT, L"CLSID\\{7B9F4D21-6C3E-4A89-9E12-3F8A1C5D7E90}");

    if (SUCCEEDED(hrCom)) CoUninitialize();
    return S_OK;
}
