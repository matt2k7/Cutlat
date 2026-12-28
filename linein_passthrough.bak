// linein_passthrough.cpp
// Low-latency WASAPI Exclusive Capture -> IAudioClient3 Shared Render passthrough (EAPO-XT compatible).

#define NOMINMAX
#include <windows.h>
#include <initguid.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <avrt.h>
#include <functiondiscoverykeys_devpkey.h>
#include <mmreg.h>
#include <ksmedia.h>
#include <shellapi.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cwctype>
#include <iostream>
#include <string>
#include <thread>
#include <vector>

#ifdef _MSC_VER
#pragma comment(lib, "user32.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "avrt.lib")
#pragma comment(lib, "shell32.lib")
#endif

static std::atomic<bool> g_running{ true };
static HANDLE g_stopEvent = nullptr;

BOOL WINAPI ConsoleCtrlHandler(DWORD ctrlType) {
    if (ctrlType == CTRL_C_EVENT || ctrlType == CTRL_CLOSE_EVENT || ctrlType == CTRL_BREAK_EVENT) {
        g_running = false;
        if (g_stopEvent) SetEvent(g_stopEvent);
        return TRUE;
    }
    return FALSE;
}

template <typename T>
struct ComPtr {
    T* ptr = nullptr;
    ~ComPtr() { Reset(); }
    void Reset() {
        if (ptr) {
            ptr->Release();
            ptr = nullptr;
        }
    }
    T** Put() {
        Reset();
        return &ptr;
    }
    T* operator->() const { return ptr; }
    explicit operator bool() const { return ptr != nullptr; }
};

struct DeviceInfo {
    std::wstring id;
    std::wstring name;
};

enum class SampleFmt {
    Float32,
    Int32,
    Int24Packed,
    Int16
};

struct StereoRingBuffer {
    std::vector<float> data; // interleaved L, R
    size_t capacityFrames = 0;
    size_t readPos = 0;
    size_t writePos = 0;
    size_t count = 0;

    void Init(size_t frames) {
        capacityFrames = frames;
        data.assign(frames * 2, 0.0f);
        readPos = writePos = count = 0;
    }

    void Push(float l, float r) {
        if (count == capacityFrames) {
            readPos = (readPos + 1) % capacityFrames;
            --count;
        }
        data[writePos * 2]     = l;
        data[writePos * 2 + 1] = r;
        writePos = (writePos + 1) % capacityFrames;
        ++count;
    }

    bool Pop(float& l, float& r) {
        if (count == 0) return false;
        l = data[readPos * 2];
        r = data[readPos * 2 + 1];
        readPos = (readPos + 1) % capacityFrames;
        --count;
        return true;
    }

    void TrimTo(size_t maxFrames) {
        if (count > maxFrames) {
            size_t drop = count - maxFrames;
            readPos = (readPos + drop) % capacityFrames;
            count = maxFrames;
        }
    }
};

std::wstring ToLower(std::wstring s) {
    std::transform(s.begin(), s.end(), s.begin(),
                   [](wchar_t c) { return static_cast<wchar_t>(std::towlower(c)); });
    return s;
}

std::vector<DeviceInfo> EnumerateDevices(IMMDeviceEnumerator* enumerator, EDataFlow flow) {
    std::vector<DeviceInfo> result;
    ComPtr<IMMDeviceCollection> collection;
    if (FAILED(enumerator->EnumAudioEndpoints(flow, DEVICE_STATE_ACTIVE, collection.Put()))) {
        return result;
    }

    UINT count = 0;
    collection->GetCount(&count);
    for (UINT i = 0; i < count; ++i) {
        ComPtr<IMMDevice> dev;
        if (FAILED(collection->Item(i, dev.Put()))) continue;

        LPWSTR id = nullptr;
        dev->GetId(&id);

        std::wstring name = L"Unknown Device";
        ComPtr<IPropertyStore> props;
        if (SUCCEEDED(dev->OpenPropertyStore(STGM_READ, props.Put()))) {
            PROPVARIANT var;
            PropVariantInit(&var);
            if (SUCCEEDED(props->GetValue(PKEY_Device_FriendlyName, &var)) && var.vt == VT_LPWSTR) {
                name = var.pwszVal;
            }
            PropVariantClear(&var);
        }

        if (id) {
            result.push_back({ id, name });
            CoTaskMemFree(id);
        }
    }
    return result;
}

HRESULT FindDevice(IMMDeviceEnumerator* enumerator, EDataFlow flow,
                   const std::wstring& query, IMMDevice** outDev, std::wstring& matchedName) {
    if (query.empty()) {
        HRESULT hr = enumerator->GetDefaultAudioEndpoint(flow, eConsole, outDev);
        if (SUCCEEDED(hr)) matchedName = L"(Default Device)";
        return hr;
    }

    if (SUCCEEDED(enumerator->GetDevice(query.c_str(), outDev))) {
        matchedName = query;
        return S_OK;
    }

    std::wstring qLower = ToLower(query);
    for (const auto& d : EnumerateDevices(enumerator, flow)) {
        if (ToLower(d.name).find(qLower) != std::wstring::npos) {
            matchedName = d.name;
            return enumerator->GetDevice(d.id.c_str(), outDev);
        }
    }
    return E_NOTFOUND;
}

bool IsFloat32Format(const WAVEFORMATEX* wf) {
    if (!wf) return false;
    if (wf->wFormatTag == WAVE_FORMAT_IEEE_FLOAT && wf->wBitsPerSample == 32) return true;
    if (wf->wFormatTag == WAVE_FORMAT_EXTENSIBLE && wf->wBitsPerSample == 32) {
        auto* wfe = reinterpret_cast<const WAVEFORMATEXTENSIBLE*>(wf);
        return IsEqualGUID(wfe->SubFormat, KSDATAFORMAT_SUBTYPE_IEEE_FLOAT) != 0;
    }
    return false;
}

WAVEFORMATEXTENSIBLE MakeExtensibleFormat(DWORD sampleRate, WORD channels,
                                          WORD containerBits, WORD validBits,
                                          const GUID& subFormat) {
    WAVEFORMATEXTENSIBLE wfe{};
    wfe.Format.wFormatTag      = WAVE_FORMAT_EXTENSIBLE;
    wfe.Format.nChannels       = channels;
    wfe.Format.nSamplesPerSec  = sampleRate;
    wfe.Format.wBitsPerSample  = containerBits;
    wfe.Format.nBlockAlign     = channels * (containerBits / 8);
    wfe.Format.nAvgBytesPerSec = sampleRate * wfe.Format.nBlockAlign;
    wfe.Format.cbSize          = sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX);
    wfe.Samples.wValidBitsPerSample = validBits;
    wfe.dwChannelMask          = (channels == 1) ? SPEAKER_FRONT_CENTER : KSAUDIO_SPEAKER_STEREO;
    wfe.SubFormat              = subFormat;
    return wfe;
}

HRESULT InitSharedStream(IMMDevice* dev, ComPtr<IAudioClient3>& client,
                         WAVEFORMATEX** outFmt, UINT32& usedPeriod, UINT32& bufFrames,
                         HANDLE hEvent, const wchar_t* label) {
    HRESULT hr = dev->Activate(__uuidof(IAudioClient3), CLSCTX_ALL, nullptr,
                               reinterpret_cast<void**>(client.Put()));
    if (FAILED(hr)) return hr;

    hr = client->GetMixFormat(outFmt);
    if (FAILED(hr)) return hr;

    if (!IsFloat32Format(*outFmt)) {
        std::wcerr << L"[" << label << L"] Unexpected non-float32 mix format.\n";
        return E_FAIL;
    }

    UINT32 defPeriod = 0, fundPeriod = 0, minPeriod = 0, maxPeriod = 0;
    hr = client->GetSharedModeEnginePeriod(*outFmt, &defPeriod, &fundPeriod, &minPeriod, &maxPeriod);
    if (FAILED(hr)) return hr;

    usedPeriod = minPeriod;
    hr = client->InitializeSharedAudioStream(AUDCLNT_STREAMFLAGS_EVENTCALLBACK, usedPeriod, *outFmt, nullptr);
    if (FAILED(hr)) {
        std::wcerr << L"[" << label << L"] Min period (" << minPeriod
                   << L" frames) rejected, falling back to default (" << defPeriod << L" frames).\n";
        usedPeriod = defPeriod;
        hr = client->InitializeSharedAudioStream(AUDCLNT_STREAMFLAGS_EVENTCALLBACK, usedPeriod, *outFmt, nullptr);
        if (FAILED(hr)) return hr;
    }

    hr = client->SetEventHandle(hEvent);
    if (FAILED(hr)) return hr;

    hr = client->GetBufferSize(&bufFrames);
    if (FAILED(hr)) return hr;

    double sr = static_cast<double>((*outFmt)->nSamplesPerSec);
    std::wcout << L"[" << label << L"] " << (*outFmt)->nSamplesPerSec << L" Hz, "
               << (*outFmt)->nChannels << L" ch, float32 | period: " << usedPeriod << L" frames ("
               << (usedPeriod * 1000.0 / sr) << L" ms) | default: " << defPeriod
               << L" frames (" << (defPeriod * 1000.0 / sr) << L" ms) | buf: "
               << bufFrames << L" frames\n";
    return S_OK;
}

HRESULT InitExclusiveCapture(IMMDevice* dev, DWORD targetSampleRate,
                             ComPtr<IAudioClient>& client,
                             UINT32& outChannels, SampleFmt& outSampleFmt,
                             UINT32& outPeriodFrames, UINT32& outBufFrames,
                             HANDLE hEvent) {
    HRESULT hr = dev->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
                               reinterpret_cast<void**>(client.Put()));
    if (FAILED(hr)) return hr;

    struct Candidate {
        WORD containerBits;
        WORD validBits;
        GUID subFormat;
        SampleFmt fmt;
        const wchar_t* desc;
    };

    const Candidate candidates[] = {
        { 32, 24, KSDATAFORMAT_SUBTYPE_PCM,        SampleFmt::Int32,       L"24-in-32 PCM" },
        { 24, 24, KSDATAFORMAT_SUBTYPE_PCM,        SampleFmt::Int24Packed, L"24-bit PCM"   },
        { 32, 32, KSDATAFORMAT_SUBTYPE_PCM,        SampleFmt::Int32,       L"32-bit PCM"   },
        { 16, 16, KSDATAFORMAT_SUBTYPE_PCM,        SampleFmt::Int16,       L"16-bit PCM"   },
        { 32, 32, KSDATAFORMAT_SUBTYPE_IEEE_FLOAT, SampleFmt::Float32,     L"32-bit float" }
    };

    WAVEFORMATEXTENSIBLE chosen{};
    const wchar_t* chosenDesc = nullptr;
    bool found = false;

    for (const auto& c : candidates) {
        WAVEFORMATEXTENSIBLE test = MakeExtensibleFormat(targetSampleRate, 2, c.containerBits, c.validBits, c.subFormat);
        if (client->IsFormatSupported(AUDCLNT_SHAREMODE_EXCLUSIVE,
                                      reinterpret_cast<const WAVEFORMATEX*>(&test), nullptr) == S_OK) {
            chosen = test;
            outSampleFmt = c.fmt;
            outChannels = 2;
            chosenDesc = c.desc;
            found = true;
            break;
        }
    }

    if (!found) {
        std::wcerr << L"[IN-EXCL] No supported 2ch Exclusive format found at " << targetSampleRate << L" Hz.\n";
        return AUDCLNT_E_UNSUPPORTED_FORMAT;
    }

    REFERENCE_TIME defPeriod = 0, minPeriod = 0;
    hr = client->GetDevicePeriod(&defPeriod, &minPeriod);
    if (FAILED(hr)) return hr;

    REFERENCE_TIME hnsPeriod = (minPeriod > 0) ? minPeriod : defPeriod;

    hr = client->Initialize(AUDCLNT_SHAREMODE_EXCLUSIVE,
                            AUDCLNT_STREAMFLAGS_EVENTCALLBACK,
                            hnsPeriod, hnsPeriod,
                            reinterpret_cast<const WAVEFORMATEX*>(&chosen), nullptr);

    if (hr == AUDCLNT_E_BUFFER_SIZE_NOT_ALIGNED) {
        UINT32 alignedFrames = 0;
        hr = client->GetBufferSize(&alignedFrames);
        if (FAILED(hr)) return hr;

        hnsPeriod = static_cast<REFERENCE_TIME>(
            (10000000.0 * static_cast<double>(alignedFrames) / static_cast<double>(targetSampleRate)) + 0.5
        );

        // Must re-activate IAudioClient before retrying Initialize
        hr = dev->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
                           reinterpret_cast<void**>(client.Put()));
        if (FAILED(hr)) return hr;

        hr = client->Initialize(AUDCLNT_SHAREMODE_EXCLUSIVE,
                                AUDCLNT_STREAMFLAGS_EVENTCALLBACK,
                                hnsPeriod, hnsPeriod,
                                reinterpret_cast<const WAVEFORMATEX*>(&chosen), nullptr);
    }

    if (FAILED(hr)) {
        std::wcerr << L"[IN-EXCL] Initialize failed (HRESULT 0x" << std::hex << hr << std::dec << L").\n";
        return hr;
    }

    hr = client->SetEventHandle(hEvent);
    if (FAILED(hr)) return hr;

    hr = client->GetBufferSize(&outBufFrames);
    if (FAILED(hr)) return hr;

    outPeriodFrames = outBufFrames;
    double sr = static_cast<double>(targetSampleRate);
    std::wcout << L"[IN-EXCL] " << targetSampleRate << L" Hz, " << outChannels << L" ch, "
               << chosenDesc << L" | period: " << outPeriodFrames << L" frames ("
               << (outPeriodFrames * 1000.0 / sr) << L" ms) | driver min: "
               << (minPeriod / 10000.0) << L" ms | buf: " << outBufFrames << L" frames\n";
    return S_OK;
}

inline float ReadSampleAsFloat(const BYTE* data, UINT32 frameIdx, UINT32 chIdx, UINT32 totalCh, SampleFmt fmt) {
    size_t idx = static_cast<size_t>(frameIdx) * totalCh + chIdx;
    switch (fmt) {
        case SampleFmt::Float32:
            return reinterpret_cast<const float*>(data)[idx];
        case SampleFmt::Int32:
            return static_cast<float>(reinterpret_cast<const int32_t*>(data)[idx]) / 2147483648.0f;
        case SampleFmt::Int24Packed: {
            const uint8_t* p = data + idx * 3;
            int32_t v = static_cast<int32_t>(p[0]) |
                        (static_cast<int32_t>(p[1]) << 8) |
                        (static_cast<int32_t>(p[2]) << 16);
            if (v & 0x800000) v |= 0xFF000000;
            return static_cast<float>(v) / 8388608.0f;
        }
        case SampleFmt::Int16:
            return static_cast<float>(reinterpret_cast<const int16_t*>(data)[idx]) / 32768.0f;
    }
    return 0.0f;
}

int RunSession(IMMDeviceEnumerator* enumerator, const std::wstring& inQuery,
               const std::wstring& outQuery, bool forceSharedIn) {
    ComPtr<IMMDevice> capDev, renDev;
    std::wstring capName, renName;

    if (FAILED(FindDevice(enumerator, eCapture, inQuery, capDev.Put(), capName))) {
        std::wcerr << L"Capture device not found: " << inQuery << L"\n";
        return 1;
    }
    if (FAILED(FindDevice(enumerator, eRender, outQuery, renDev.Put(), renName))) {
        std::wcerr << L"Render device not found: " << outQuery << L"\n";
        return 1;
    }

    std::wcout << L"Capture: " << capName << L"\nRender : " << renName << L"\n";

    HANDLE hCapEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    HANDLE hRenEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);

    ComPtr<IAudioClient3> renClient;
    ComPtr<IAudioClient3> capClientShared;
    ComPtr<IAudioClient>  capClientExcl;
    IAudioClient* capBase = nullptr;

    WAVEFORMATEX* renFmt = nullptr;
    WAVEFORMATEX* capFmtShared = nullptr;
    UINT32 renPeriod = 0, renBuf = 0;
    UINT32 capPeriod = 0, capBuf = 0;
    UINT32 inCh = 2;
    SampleFmt capSampleFmt = SampleFmt::Float32;

    auto cleanup = [&]() {
        if (capBase) capBase->Stop();
        if (renClient) renClient->Stop();
        if (capFmtShared) CoTaskMemFree(capFmtShared);
        if (renFmt) CoTaskMemFree(renFmt);
        if (hCapEvent) CloseHandle(hCapEvent);
        if (hRenEvent) CloseHandle(hRenEvent);
    };

    // Initialize Render (Speakers) first so we know its exact sample rate
    if (FAILED(InitSharedStream(renDev.ptr, renClient, &renFmt, renPeriod, renBuf, hRenEvent, L"OUT-SHARED"))) {
        cleanup();
        return 2;
    }

    // Initialize Capture (Line In) in Exclusive Mode unless --shared-in is set
    bool capReady = false;
    if (!forceSharedIn) {
        if (SUCCEEDED(InitExclusiveCapture(capDev.ptr, renFmt->nSamplesPerSec, capClientExcl,
                                           inCh, capSampleFmt, capPeriod, capBuf, hCapEvent))) {
            capBase = capClientExcl.ptr;
            capReady = true;
        } else {
            std::wcerr << L"Exclusive capture unavailable, falling back to Shared Mode...\n";
        }
    }

    if (!capReady) {
        if (FAILED(InitSharedStream(capDev.ptr, capClientShared, &capFmtShared,
                                    capPeriod, capBuf, hCapEvent, L"IN-SHARED"))) {
            cleanup();
            return 2;
        }
        if (capFmtShared->nSamplesPerSec != renFmt->nSamplesPerSec) {
            std::wcerr << L"Sample rate mismatch (" << capFmtShared->nSamplesPerSec
                       << L" Hz vs " << renFmt->nSamplesPerSec
                       << L" Hz). Match both in mmsys.cpl.\n";
            cleanup();
            return 3;
        }
        inCh = capFmtShared->nChannels;
        capSampleFmt = SampleFmt::Float32;
        capBase = capClientShared.ptr;
    }

    ComPtr<IAudioCaptureClient> capService;
    ComPtr<IAudioRenderClient> renService;
    if (FAILED(capBase->GetService(__uuidof(IAudioCaptureClient), reinterpret_cast<void**>(capService.Put()))) ||
        FAILED(renClient->GetService(__uuidof(IAudioRenderClient), reinterpret_cast<void**>(renService.Put())))) {
        cleanup();
        return 4;
    }

    const UINT32 outCh = renFmt->nChannels;
    const UINT32 maxPeriod = std::max(capPeriod, renPeriod);

    StereoRingBuffer ring;
    ring.Init(std::max<size_t>(renFmt->nSamplesPerSec / 4, maxPeriod * 16));

    const size_t maxBacklogFrames    = maxPeriod * 4;
    const size_t targetBacklogFrames = maxPeriod * 2;

    DWORD taskIndex = 0;
    HANDLE hMmcss = AvSetMmThreadCharacteristicsW(L"Pro Audio", &taskIndex);

    if (FAILED(capBase->Start()) || FAILED(renClient->Start())) {
        if (hMmcss) AvRevertMmThreadCharacteristics(hMmcss);
        cleanup();
        return 5;
    }

    std::wcout << L"Passthrough running (stereo -> FL/FR, remaining "
               << (outCh > 2 ? outCh - 2 : 0) << L" channels zeroed for EAPO-XT). Press Ctrl+C to stop.\n";

    HANDLE waits[3] = { g_stopEvent, hCapEvent, hRenEvent };
    HRESULT streamHr = S_OK;

    while (g_running) {
        DWORD w = WaitForMultipleObjects(3, waits, FALSE, 2000);
        if (w == WAIT_OBJECT_0 || !g_running) break;

        // 1. Drain all available capture packets
        UINT32 packetLen = 0;
        while (SUCCEEDED(streamHr = capService->GetNextPacketSize(&packetLen)) && packetLen > 0) {
            BYTE* data = nullptr;
            UINT32 numFrames = 0;
            DWORD flags = 0;
            streamHr = capService->GetBuffer(&data, &numFrames, &flags, nullptr, nullptr);
            if (FAILED(streamHr)) break;

            if (flags & AUDCLNT_BUFFERFLAGS_SILENT) {
                for (UINT32 i = 0; i < numFrames; ++i) ring.Push(0.0f, 0.0f);
            } else {
                for (UINT32 i = 0; i < numFrames; ++i) {
                    float l = ReadSampleAsFloat(data, i, 0, inCh, capSampleFmt);
                    float r = (inCh >= 2) ? ReadSampleAsFloat(data, i, 1, inCh, capSampleFmt) : l;
                    ring.Push(l, r);
                }
            }
            streamHr = capService->ReleaseBuffer(numFrames);
            if (FAILED(streamHr)) break;
        }
        if (FAILED(streamHr)) break;

        if (ring.count > maxBacklogFrames) {
            ring.TrimTo(targetBacklogFrames);
        }

        // 2. Fill available render buffer space
        UINT32 padding = 0;
        streamHr = renClient->GetCurrentPadding(&padding);
        if (FAILED(streamHr)) break;

        UINT32 avail = renBuf - padding;
        if (avail > 0) {
            BYTE* outData = nullptr;
            streamHr = renService->GetBuffer(avail, &outData);
            if (FAILED(streamHr)) break;

            float* outF = reinterpret_cast<float*>(outData);
            std::memset(outF, 0, static_cast<size_t>(avail) * outCh * sizeof(float));

            for (UINT32 i = 0; i < avail; ++i) {
                float l = 0.0f, r = 0.0f;
                ring.Pop(l, r);
                outF[i * outCh] = l;
                if (outCh >= 2) outF[i * outCh + 1] = r;
            }
            streamHr = renService->ReleaseBuffer(avail, 0);
            if (FAILED(streamHr)) break;
        }
    }

    if (hMmcss) AvRevertMmThreadCharacteristics(hMmcss);
    cleanup();

    if (FAILED(streamHr)) {
        std::wcerr << L"Stream interrupted (HRESULT 0x" << std::hex << streamHr << std::dec << L").\n";
        return 10;
    }
    return 0;
}

void PrintUsage() {
    std::wcout << L"Usage:\n"
               << L"  linein_passthrough.exe --list\n"
               << L"  linein_passthrough.exe --in \"Line\" --out \"Speakers\" [--shared-in] [--hidden]\n";
}

int main() {
    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);

    bool listOnly = false;
    bool hidden = false;
    bool forceSharedIn = false;
    std::wstring inQuery, outQuery;

    for (int i = 1; i < argc; ++i) {
        std::wstring arg = argv[i];
        if (arg == L"--list") {
            listOnly = true;
        } else if (arg == L"--hidden") {
            hidden = true;
        } else if (arg == L"--shared-in") {
            forceSharedIn = true;
        } else if (arg == L"--in" && i + 1 < argc) {
            inQuery = argv[++i];
        } else if (arg == L"--out" && i + 1 < argc) {
            outQuery = argv[++i];
        } else {
            PrintUsage();
            LocalFree(argv);
            return 0;
        }
    }
    LocalFree(argv);

    if (hidden) {
        HWND hwnd = GetConsoleWindow();
        if (hwnd) ShowWindow(hwnd, SW_HIDE);
    }

    if (FAILED(CoInitializeEx(nullptr, COINIT_MULTITHREADED))) {
        std::wcerr << L"COM initialization failed.\n";
        return 1;
    }

    ComPtr<IMMDeviceEnumerator> enumerator;
    if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                                __uuidof(IMMDeviceEnumerator), reinterpret_cast<void**>(enumerator.Put())))) {
        std::wcerr << L"Failed to create IMMDeviceEnumerator.\n";
        CoUninitialize();
        return 1;
    }

    if (listOnly) {
        std::wcout << L"=== Capture Devices (--in) ===\n";
        for (const auto& d : EnumerateDevices(enumerator.ptr, eCapture)) {
            std::wcout << L"  " << d.name << L"\n";
        }
        std::wcout << L"\n=== Render Devices (--out) ===\n";
        for (const auto& d : EnumerateDevices(enumerator.ptr, eRender)) {
            std::wcout << L"  " << d.name << L"\n";
        }
        CoUninitialize();
        return 0;
    }

    if (inQuery.empty() || outQuery.empty()) {
        PrintUsage();
        CoUninitialize();
        return 1;
    }

    g_stopEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    SetConsoleCtrlHandler(ConsoleCtrlHandler, TRUE);

    while (g_running) {
        int rc = RunSession(enumerator.ptr, inQuery, outQuery, forceSharedIn);
        if (rc == 0 || !g_running) break;
        std::wcout << L"Retrying in 1.5 seconds...\n";
        std::this_thread::sleep_for(std::chrono::milliseconds(1500));
    }

    CloseHandle(g_stopEvent);
    CoUninitialize();
    return 0;
}
