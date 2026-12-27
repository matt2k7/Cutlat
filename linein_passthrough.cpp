// linein_passthrough.cpp
// Low-latency WASAPI Shared Mode (IAudioClient3) passthrough for EAPO-XT compatibility.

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
            // Overwrite oldest frame on full buffer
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

    // Exact endpoint ID match first
    if (SUCCEEDED(enumerator->GetDevice(query.c_str(), outDev))) {
        matchedName = query;
        return S_OK;
    }

    // Case-insensitive friendly name substring match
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

HRESULT InitLowLatencyStream(IMMDevice* dev, ComPtr<IAudioClient3>& client,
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
               << (*outFmt)->nChannels << L" ch | period: " << usedPeriod << L" frames ("
               << (usedPeriod * 1000.0 / sr) << L" ms) | default: " << defPeriod
               << L" frames (" << (defPeriod * 1000.0 / sr) << L" ms) | buf: "
               << bufFrames << L" frames\n";
    return S_OK;
}

int RunSession(IMMDeviceEnumerator* enumerator, const std::wstring& inQuery, const std::wstring& outQuery) {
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

    ComPtr<IAudioClient3> capClient, renClient;
    WAVEFORMATEX* capFmt = nullptr;
    WAVEFORMATEX* renFmt = nullptr;
    UINT32 capPeriod = 0, capBuf = 0, renPeriod = 0, renBuf = 0;

    auto cleanup = [&]() {
        if (capClient) capClient->Stop();
        if (renClient) renClient->Stop();
        if (capFmt) CoTaskMemFree(capFmt);
        if (renFmt) CoTaskMemFree(renFmt);
        if (hCapEvent) CloseHandle(hCapEvent);
        if (hRenEvent) CloseHandle(hRenEvent);
    };

    if (FAILED(InitLowLatencyStream(capDev.ptr, capClient, &capFmt, capPeriod, capBuf, hCapEvent, L"IN")) ||
        FAILED(InitLowLatencyStream(renDev.ptr, renClient, &renFmt, renPeriod, renBuf, hRenEvent, L"OUT"))) {
        cleanup();
        return 2;
    }

    if (capFmt->nSamplesPerSec != renFmt->nSamplesPerSec) {
        std::wcerr << L"Sample rate mismatch (" << capFmt->nSamplesPerSec
                   << L" Hz vs " << renFmt->nSamplesPerSec
                   << L" Hz). Match both in mmsys.cpl.\n";
        cleanup();
        return 3;
    }

    ComPtr<IAudioCaptureClient> capService;
    ComPtr<IAudioRenderClient> renService;
    if (FAILED(capClient->GetService(__uuidof(IAudioCaptureClient), reinterpret_cast<void**>(capService.Put()))) ||
        FAILED(renClient->GetService(__uuidof(IAudioRenderClient), reinterpret_cast<void**>(renService.Put())))) {
        cleanup();
        return 4;
    }

    const UINT32 inCh  = capFmt->nChannels;
    const UINT32 outCh = renFmt->nChannels;
    const UINT32 maxPeriod = std::max(capPeriod, renPeriod);

    StereoRingBuffer ring;
    ring.Init(std::max<size_t>(capFmt->nSamplesPerSec / 4, maxPeriod * 16));

    // Cap backlog so latency never drifts upward after a system hiccup
    const size_t maxBacklogFrames    = maxPeriod * 4;
    const size_t targetBacklogFrames = maxPeriod * 2;

    DWORD taskIndex = 0;
    HANDLE hMmcss = AvSetMmThreadCharacteristicsW(L"Pro Audio", &taskIndex);

    if (FAILED(capClient->Start()) || FAILED(renClient->Start())) {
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
                const float* f = reinterpret_cast<const float*>(data);
                for (UINT32 i = 0; i < numFrames; ++i) {
                    float l = f[i * inCh];
                    float r = (inCh >= 2) ? f[i * inCh + 1] : l;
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
                // Channels 2..outCh-1 (FC, LFE, SL, SR) stay 0.0f for EAPO-XT
            }
            streamHr = renService->ReleaseBuffer(avail, 0);
            if (FAILED(streamHr)) break;
        }
    }

    if (hMmcss) AvRevertMmThreadCharacteristics(hMmcss);
    cleanup();

    if (FAILED(streamHr)) {
        std::wcerr << L"Stream interrupted (HRESULT 0x" << std::hex << streamHr << std::dec << L").\n";
        return 10; // trigger auto-recovery
    }
    return 0;
}

void PrintUsage() {
    std::wcout << L"Usage:\n"
               << L"  linein_passthrough.exe --list\n"
               << L"  linein_passthrough.exe --in \"Line In\" --out \"Speakers\" [--hidden]\n";
}

int main() {
    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);

    bool listOnly = false;
    bool hidden = false;
    std::wstring inQuery, outQuery;

    for (int i = 1; i < argc; ++i) {
        std::wstring arg = argv[i];
        if (arg == L"--list") {
            listOnly = true;
        } else if (arg == L"--hidden") {
            hidden = true;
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

    // Auto-recovery loop if device resets or sample rate changes
    while (g_running) {
        int rc = RunSession(enumerator.ptr, inQuery, outQuery);
        if (rc == 0 || !g_running) break;
        std::wcout << L"Retrying in 1.5 seconds...\n";
        std::this_thread::sleep_for(std::chrono::milliseconds(1500));
    }

    CloseHandle(g_stopEvent);
    CoUninitialize();
    return 0;
}
