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
