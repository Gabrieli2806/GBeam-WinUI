// GBeam streaming engine.
//
// Receives a stream from a Sunshine/Apollo/Vibepollo host with moonlight-common-c, decodes it on
// the GPU with the decoders that ship with Windows (Media Foundation), and shows it through the
// Direct3D 11 video processor in its own borderless window.
//
// Threads:
//   stream thread  - the caller of gb_run(): window, message loop, input, one-second statistics
//   decoder thread - pulls frames from the protocol library and decodes them
//   render thread  - video processor blit, overlay, Present
//   gamepad thread - polls XInput controllers
//   (audio is decoded and queued straight from the protocol library's receive thread)
//
// Latency rule: nothing is ever queued. The renderer shows the newest decoded frame as soon as
// it exists; in "immediate" mode it does not wait for the monitor either.

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#define _CRT_SECURE_NO_WARNINGS
#include <windows.h>
#include <d2d1_1.h>
#include <d3d11_1.h>
#include <dwrite.h>
#include <dxgi1_6.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mftransform.h>
#include <mferror.h>
#include <mmdeviceapi.h>
#include <mmreg.h>
#include <ks.h>
#include <ksmedia.h>
#include <timeapi.h>
#include <audioclient.h>
#include <wincodec.h>
#include <wrl/client.h>
#include <xinput.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <Limelight.h>
#include <opus_multistream.h>
#include "engine.h"

using Microsoft::WRL::ComPtr;

namespace {

// CODECAPI_AVLowLatencyMode: the decoder returns each frame as soon as it is decoded.
const GUID kLowLatencyMode = {0x9c27891a, 0xed7a, 0x40e1, {0x88, 0xe8, 0xb2, 0x27, 0x27, 0xa0, 0x24, 0xee}};

// NVIDIA driver extension of the D3D11 video processor (the same one Chromium and VLC use).
// The driver only honours it for programs it has a profile for; see CLAUDE.md.
const GUID kNvidiaPpeInterface = {0xd43ce1b3, 0x1f4b, 0x48ac, {0xba, 0xee, 0xc3, 0xc2, 0x53, 0x75, 0xe6, 0xf7}};
const UINT kNvStreamExtensionVersionV1 = 0x1;
const UINT kNvStreamExtensionMethodSuperResolution = 0x2;

const UINT_PTR kTimerDuration = 1;
const UINT_PTR kTimerStats = 2;

struct Frame {
    ComPtr<IMFSample> sample;  // keeps the decoder's texture out of its pool while we use it
    ComPtr<ID3D11Texture2D> texture;
    UINT index = 0;
    uint64_t receiveUs = 0;
    uint64_t enqueueUs = 0;
    uint64_t decodeStartUs = 0;
    uint64_t decodeEndUs = 0;
    float hostMs = 0;
    float arrivalMs = 0;  // since the previous frame arrived
    int frameNumber = 0;
    int bytes = 0;
    int pending = 0;      // frames still waiting in the protocol library when this one was taken
    int lostBefore = 0;   // frames the network lost just before this one
    bool keyFrame = false;
};

// One presented frame, for the optional per-frame recording (see WriteTrace).
struct TraceRow {
    float timeSec, arrivalMs, hostMs, networkMs, queueMs, decodeMs, renderMs, totalMs;
    int frameNumber, bytes, pending, lostBefore;
    bool keyFrame;
    float rttMs, audioQueuedMs;
};

struct Series {
    std::vector<float> values;
    void Add(float v) {
        if (values.size() < 2000000) values.push_back(v);
    }
    double Avg() const {
        if (values.empty()) return 0;
        double sum = 0;
        for (float v : values) sum += v;
        return sum / values.size();
    }
    double Percentile(double p) const {
        if (values.empty()) return 0;
        std::vector<float> sorted(values);
        std::sort(sorted.begin(), sorted.end());
        size_t i = static_cast<size_t>(p * (sorted.size() - 1) + 0.5);
        return sorted[std::min(i, sorted.size() - 1)];
    }
};

// What happened during the current second; turned into a GbLiveStats by the stats timer.
struct Window {
    int framesIn = 0, framesOut = 0, hostSamples = 0;
    uint64_t bytesIn = 0;
    double arrivalSum = 0, arrivalSumSq = 0;
    int arrivalSamples = 0;
    double hostSum = 0, networkSum = 0, decodeSum = 0, renderSum = 0, totalSum = 0;
};

struct Engine {
    GbStartParams params{};
    HWND hwnd = nullptr;
    HHOOK keyboardHook = nullptr;
    FILE* log = nullptr;
    std::mutex logMutex;
    std::atomic<bool> running{false};
    std::atomic<bool> streaming{false};
    std::atomic<bool> captured{false};
    std::atomic<bool> overlayVisible{false};
    std::atomic<int> connectionPoor{0};
    std::atomic<int> terminationError{0};
    int failedStage = 0;
    int failedStageError = 0;

    // Direct3D
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    ComPtr<ID3D11VideoDevice> videoDevice;
    ComPtr<ID3D11VideoContext> videoContext;
    ComPtr<ID3D11VideoContext1> videoContext1;
    ComPtr<IDXGISwapChain2> swapChain;
    HANDLE frameLatencyWaitable = nullptr;
    bool tearingSupported = false;
    UINT outWidth = 0, outHeight = 0;
    std::wstring adapterName;

    ComPtr<ID3D11VideoProcessorEnumerator> processorEnum;
    ComPtr<ID3D11VideoProcessor> processor;
    ComPtr<ID3D11VideoProcessorOutputView> outputView;
    UINT processorInWidth = 0, processorInHeight = 0;
    struct InputView {
        ID3D11Texture2D* texture;
        UINT index;
        ComPtr<ID3D11VideoProcessorInputView> view;
    };
    std::vector<InputView> inputViews;
    HRESULT vsrResult = E_NOTIMPL;
    ComPtr<ID3D11Query> gpuDoneQuery;

    // Overlay (Direct2D on the back buffer)
    ComPtr<ID2D1DeviceContext> d2d;
    ComPtr<ID2D1Bitmap1> d2dTarget;
    ComPtr<ID2D1SolidColorBrush> overlayCard, overlayStroke, overlayTile, overlayPrimary, overlaySecondary, overlayAccent,
        overlayGood, overlayWarn, overlayBad;
    ComPtr<IDWriteTextFormat> overlayCaption, overlayBody, overlayTitle;
    float overlayScale = 1;

    // Video decoder
    ComPtr<IMFDXGIDeviceManager> deviceManager;
    ComPtr<IMFTransform> decoder;
    std::wstring decoderName;
    int videoFormat = 0, videoWidth = 0, videoHeight = 0, videoFps = 0;
    std::thread decodeThread, renderThread, gamepadThread;
    std::atomic<bool> decoderRunning{false};
    int lastFrameNumber = 0;
    uint64_t lastArrivalUs = 0;
    float currentArrivalMs = 0;  // decoder thread only: handed to DecodeUnit for the recording
    int currentLostBefore = 0;

    // Hand-off decoder -> renderer: only the newest frame is kept.
    std::mutex frameMutex;
    Frame pendingFrame;
    bool hasPendingFrame = false;
    HANDLE frameEvent = nullptr;

    // Audio
    ComPtr<IAudioClient> audioClient;
    ComPtr<IAudioRenderClient> audioRender;
    OpusMSDecoder* opus = nullptr;
    int audioChannels = 0, audioSamplesPerFrame = 0;
    UINT32 audioBufferFrames = 0;
    std::vector<opus_int16> audioPcm;

    // Statistics
    std::mutex statsMutex;
    Window window;
    GbLiveStats live{};
    std::atomic<int> framesReceived{0}, framesDecoded{0}, framesSkipped{0}, framesLostNetwork{0}, decodeErrors{0};
    int framesRendered = 0;
    uint64_t firstPresentUs = 0, lastPresentUs = 0;
    Series receiveMs, queueMs, decodeMs, renderMs, gpuCompleteMs, clientTotalMs, hostMs, arrivalMs;
    bool dumped = false;
    std::vector<TraceRow> trace;
    std::atomic<float> lastRttMs{0}, audioQueuedMs{0};
    uint64_t firstArrivalUs = 0;
};

Engine* g = nullptr;
std::mutex gMutex;  // guards the g pointer for gb_stop / gb_get_stats from other threads

void Log(const char* format, ...) {
    if (!g || !g->log) return;
    std::lock_guard<std::mutex> lock(g->logMutex);
    SYSTEMTIME st;
    GetLocalTime(&st);
    fprintf(g->log, "%02d:%02d:%02d.%03d ", st.wHour, st.wMinute, st.wSecond, st.wMilliseconds);
    va_list args;
    va_start(args, format);
    vfprintf(g->log, format, args);
    va_end(args);
    size_t len = strlen(format);
    if (len == 0 || format[len - 1] != '\n') fputc('\n', g->log);
    fflush(g->log);
}

std::string Narrow(const std::wstring& w) {
    if (w.empty()) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    std::string s(n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), s.data(), n, nullptr, nullptr);
    return s;
}

const char* CodecName(int format) {
    if (format & VIDEO_FORMAT_MASK_H264) return "H.264";
    if (format & VIDEO_FORMAT_MASK_H265) return "HEVC";
    if (format & VIDEO_FORMAT_MASK_AV1) return "AV1";
    return "unknown";
}

bool Interactive() { return g->params.durationSec <= 0; }

// ---------------------------------------------------------------------------------------------
// Direct3D
// ---------------------------------------------------------------------------------------------

void InitOverlay() {
    ComPtr<ID2D1Factory1> factory;
    D2D1_FACTORY_OPTIONS options{};
    if (FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_MULTI_THREADED, __uuidof(ID2D1Factory1), &options, &factory))) return;
    ComPtr<IDXGIDevice> dxgiDevice;
    ComPtr<ID2D1Device> d2dDevice;
    if (FAILED(g->device.As(&dxgiDevice)) || FAILED(factory->CreateDevice(dxgiDevice.Get(), &d2dDevice))) return;
    if (FAILED(d2dDevice->CreateDeviceContext(D2D1_DEVICE_CONTEXT_OPTIONS_NONE, &g->d2d))) return;

    ComPtr<IDXGISurface> surface;
    if (FAILED(g->swapChain->GetBuffer(0, IID_PPV_ARGS(&surface)))) return;
    D2D1_BITMAP_PROPERTIES1 properties = D2D1::BitmapProperties1(
        D2D1_BITMAP_OPTIONS_TARGET | D2D1_BITMAP_OPTIONS_CANNOT_DRAW,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE), 96.0f, 96.0f);
    if (FAILED(g->d2d->CreateBitmapFromDxgiSurface(surface.Get(), &properties, &g->d2dTarget))) {
        g->d2d.Reset();
        return;
    }
    g->d2d->SetTarget(g->d2dTarget.Get());

    // The dark-theme colours of the app's cards, so the overlay reads as part of the same family.
    auto brush = [](UINT32 rgb, float alpha, ComPtr<ID2D1SolidColorBrush>& out) {
        g->d2d->CreateSolidColorBrush(D2D1::ColorF(rgb, alpha), &out);
    };
    brush(0x202020, 0.88f, g->overlayCard);
    brush(0xFFFFFF, 0.09f, g->overlayStroke);
    brush(0xFFFFFF, 0.055f, g->overlayTile);
    brush(0xFFFFFF, 1.00f, g->overlayPrimary);
    brush(0xFFFFFF, 0.62f, g->overlaySecondary);
    brush(0x60CDFF, 1.00f, g->overlayAccent);
    brush(0x6CCB5F, 1.00f, g->overlayGood);
    brush(0xFCE100, 1.00f, g->overlayWarn);
    brush(0xFF99A4, 1.00f, g->overlayBad);

    ComPtr<IDWriteFactory> dwrite;
    if (FAILED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory), &dwrite))) return;
    // Sizes follow the WinUI type ramp (caption 12, body 14, subtitle 20), scaled to the output.
    g->overlayScale = std::max(1.0f, g->outHeight / 1080.0f);
    auto format = [&](const wchar_t* family, DWRITE_FONT_WEIGHT weight, float size, ComPtr<IDWriteTextFormat>& out) {
        dwrite->CreateTextFormat(family, nullptr, weight, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                                 size * g->overlayScale, L"en-us", &out);
        if (out) out->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
    };
    format(L"Segoe UI Variable Small", DWRITE_FONT_WEIGHT_NORMAL, 12, g->overlayCaption);
    format(L"Segoe UI Variable Text", DWRITE_FONT_WEIGHT_SEMI_BOLD, 14, g->overlayBody);
    format(L"Segoe UI Variable Display", DWRITE_FONT_WEIGHT_SEMI_BOLD, 20, g->overlayTitle);
}
bool InitDirect3D() {
    ComPtr<IDXGIFactory6> factory;
    HRESULT hr = CreateDXGIFactory1(IID_PPV_ARGS(&factory));
    if (FAILED(hr)) { Log("CreateDXGIFactory1 failed 0x%08lx", hr); return false; }

    // The discrete GPU: it drives the display and it is the one with the video features.
    ComPtr<IDXGIAdapter1> adapter;
    factory->EnumAdapterByGpuPreference(0, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE, IID_PPV_ARGS(&adapter));
    if (adapter) {
        DXGI_ADAPTER_DESC1 desc{};
        adapter->GetDesc1(&desc);
        g->adapterName = desc.Description;
    }

    const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
    UINT flags = D3D11_CREATE_DEVICE_VIDEO_SUPPORT | D3D11_CREATE_DEVICE_BGRA_SUPPORT;
    hr = D3D11CreateDevice(adapter.Get(), adapter ? D3D_DRIVER_TYPE_UNKNOWN : D3D_DRIVER_TYPE_HARDWARE, nullptr, flags,
                           levels, ARRAYSIZE(levels), D3D11_SDK_VERSION, &g->device, nullptr, &g->context);
    if (FAILED(hr)) { Log("D3D11CreateDevice failed 0x%08lx", hr); return false; }

    // The decoder, the renderer and Direct2D share the immediate context across threads.
    ComPtr<ID3D10Multithread> multithread;
    if (SUCCEEDED(g->device.As(&multithread))) multithread->SetMultithreadProtected(TRUE);

    if (FAILED(g->device.As(&g->videoDevice)) || FAILED(g->context.As(&g->videoContext))) {
        Log("This GPU has no D3D11 video support");
        return false;
    }
    g->context.As(&g->videoContext1);

    BOOL tearing = FALSE;
    if (SUCCEEDED(factory->CheckFeatureSupport(DXGI_FEATURE_PRESENT_ALLOW_TEARING, &tearing, sizeof(tearing)))) {
        g->tearingSupported = tearing != FALSE;
    }

    RECT client{};
    GetClientRect(g->hwnd, &client);
    g->outWidth = client.right - client.left;
    g->outHeight = client.bottom - client.top;

    DXGI_SWAP_CHAIN_DESC1 desc{};
    desc.Width = g->outWidth;
    desc.Height = g->outHeight;
    desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    desc.BufferCount = 2;
    desc.Scaling = DXGI_SCALING_STRETCH;
    desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    desc.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
    desc.Flags = DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT |
                 (g->tearingSupported ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0);

    ComPtr<IDXGISwapChain1> swapChain1;
    hr = factory->CreateSwapChainForHwnd(g->device.Get(), g->hwnd, &desc, nullptr, nullptr, &swapChain1);
    if (FAILED(hr)) { Log("CreateSwapChainForHwnd failed 0x%08lx", hr); return false; }
    factory->MakeWindowAssociation(g->hwnd, DXGI_MWA_NO_ALT_ENTER);
    if (FAILED(swapChain1.As(&g->swapChain))) { Log("IDXGISwapChain2 not available"); return false; }
    g->swapChain->SetMaximumFrameLatency(1);
    g->frameLatencyWaitable = g->swapChain->GetFrameLatencyWaitableObject();

    D3D11_QUERY_DESC done{D3D11_QUERY_EVENT, 0};
    g->device->CreateQuery(&done, &g->gpuDoneQuery);
    InitOverlay();

    Log("Direct3D ready on '%s', output %ux%u, tearing %s", Narrow(g->adapterName).c_str(), g->outWidth, g->outHeight,
        g->tearingSupported ? "supported" : "not supported");
    return true;
}

void ApplySuperResolution() {
    struct {
        UINT version;
        UINT method;
        UINT enable;
    } extension = {kNvStreamExtensionVersionV1, kNvStreamExtensionMethodSuperResolution, g->params.vsr ? 1u : 0u};
    g->vsrResult = g->videoContext->VideoProcessorSetStreamExtension(g->processor.Get(), 0, &kNvidiaPpeInterface,
                                                                     sizeof(extension), &extension);
    Log("NVIDIA super resolution %s -> driver answered 0x%08lx", g->params.vsr ? "requested" : "disabled", g->vsrResult);
}

bool EnsureProcessor(ID3D11Texture2D* texture) {
    D3D11_TEXTURE2D_DESC textureDesc{};
    texture->GetDesc(&textureDesc);
    if (g->processor && g->processorInWidth == textureDesc.Width && g->processorInHeight == textureDesc.Height) return true;

    g->processor.Reset();
    g->processorEnum.Reset();
    g->outputView.Reset();
    g->inputViews.clear();

    D3D11_VIDEO_PROCESSOR_CONTENT_DESC content{};
    content.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
    content.InputFrameRate = {(UINT)g->videoFps, 1};
    content.InputWidth = textureDesc.Width;
    content.InputHeight = textureDesc.Height;
    content.OutputFrameRate = {(UINT)g->videoFps, 1};
    content.OutputWidth = g->outWidth;
    content.OutputHeight = g->outHeight;
    content.Usage = D3D11_VIDEO_USAGE_PLAYBACK_NORMAL;

    HRESULT hr = g->videoDevice->CreateVideoProcessorEnumerator(&content, &g->processorEnum);
    if (SUCCEEDED(hr)) hr = g->videoDevice->CreateVideoProcessor(g->processorEnum.Get(), 0, &g->processor);
    if (FAILED(hr)) { Log("Creating the video processor failed 0x%08lx", hr); return false; }

    // With a flip-model swap chain, buffer 0 is always the current back buffer.
    ComPtr<ID3D11Texture2D> backBuffer;
    g->swapChain->GetBuffer(0, IID_PPV_ARGS(&backBuffer));
    D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC outputDesc{};
    outputDesc.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
    hr = g->videoDevice->CreateVideoProcessorOutputView(backBuffer.Get(), g->processorEnum.Get(), &outputDesc, &g->outputView);
    if (FAILED(hr)) { Log("Creating the output view failed 0x%08lx", hr); return false; }

    ID3D11VideoProcessor* vp = g->processor.Get();
    g->videoContext->VideoProcessorSetStreamFrameFormat(vp, 0, D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE);
    g->videoContext->VideoProcessorSetStreamOutputRate(vp, 0, D3D11_VIDEO_PROCESSOR_OUTPUT_RATE_NORMAL, TRUE, nullptr);
    g->videoContext->VideoProcessorSetStreamAutoProcessingMode(vp, 0, FALSE);

    // The decoder texture is padded to the codec's block size; show only the real picture.
    RECT source{0, 0, g->videoWidth, g->videoHeight};
    g->videoContext->VideoProcessorSetStreamSourceRect(vp, 0, TRUE, &source);

    // Keep the aspect ratio, centred.
    double scale = std::min((double)g->outWidth / g->videoWidth, (double)g->outHeight / g->videoHeight);
    LONG w = (LONG)(g->videoWidth * scale + 0.5), h = (LONG)(g->videoHeight * scale + 0.5);
    RECT dest{((LONG)g->outWidth - w) / 2, ((LONG)g->outHeight - h) / 2, 0, 0};
    dest.right = dest.left + w;
    dest.bottom = dest.top + h;
    g->videoContext->VideoProcessorSetStreamDestRect(vp, 0, TRUE, &dest);
    RECT target{0, 0, (LONG)g->outWidth, (LONG)g->outHeight};
    g->videoContext->VideoProcessorSetOutputTargetRect(vp, TRUE, &target);
    D3D11_VIDEO_COLOR black{};
    black.RGBA.A = 1.0f;
    g->videoContext->VideoProcessorSetOutputBackgroundColor(vp, FALSE, &black);

    if (g->videoContext1) {
        // We ask the host for Rec. 709 limited range (see the stream configuration).
        g->videoContext1->VideoProcessorSetStreamColorSpace1(vp, 0, DXGI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P709);
        g->videoContext1->VideoProcessorSetOutputColorSpace1(vp, DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709);
    }

    g->processorInWidth = textureDesc.Width;
    g->processorInHeight = textureDesc.Height;
    Log("Video processor: decoder surface %ux%u, picture %dx%d -> %ldx%ld on %ux%u", textureDesc.Width, textureDesc.Height,
        g->videoWidth, g->videoHeight, w, h, g->outWidth, g->outHeight);
    ApplySuperResolution();
    return true;
}

ID3D11VideoProcessorInputView* GetInputView(const Frame& frame) {
    for (auto& entry : g->inputViews) {
        if (entry.texture == frame.texture.Get() && entry.index == frame.index) return entry.view.Get();
    }
    D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC desc{};
    desc.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
    desc.Texture2D.ArraySlice = frame.index;
    ComPtr<ID3D11VideoProcessorInputView> view;
    HRESULT hr = g->videoDevice->CreateVideoProcessorInputView(frame.texture.Get(), g->processorEnum.Get(), &desc, &view);
    if (FAILED(hr)) { Log("Creating an input view failed 0x%08lx", hr); return nullptr; }
    if (g->inputViews.size() > 64) g->inputViews.clear();
    g->inputViews.push_back({frame.texture.Get(), frame.index, view});
    return view.Get();
}

// The statistics card: a header with what is being streamed and a grid of small tiles, in the
// look of the app's own cards (rounded, hairline border, caption over value).
void DrawOverlay() {
    if (!g->d2d || !g->overlayTitle || !g->overlayBody || !g->overlayCaption) return;
    GbLiveStats s;
    {
        std::lock_guard<std::mutex> lock(g->statsMutex);
        s = g->live;
    }
    if (s.width == 0) return;

    const float k = g->overlayScale;
    const float margin = 16 * k, pad = 16 * k, gap = 8 * k;
    const float tileW = 112 * k, tileH = 54 * k, headerH = 30 * k;
    const int columns = 4, rows = 2;
    const float cardW = pad * 2 + tileW * columns + gap * (columns - 1);
    const float cardH = pad * 2 + headerH + gap + tileH * rows + gap * (rows - 1);
    D2D1_RECT_F card = D2D1::RectF(margin, margin, margin + cardW, margin + cardH);

    struct Tile {
        const wchar_t* label;
        wchar_t value[32];
        ID2D1SolidColorBrush* brush;
    } tiles[8]{};
    ID2D1SolidColorBrush* normal = g->overlayPrimary.Get();
    bool slow = s.incomingFps < s.fps * 0.9f;
    float frameMs = 1000.0f / std::max(1, s.fps);
    auto set = [&](int i, const wchar_t* label, ID2D1SolidColorBrush* brush, const wchar_t* format, double a, double b = 0) {
        tiles[i].label = label;
        tiles[i].brush = brush;
        swprintf(tiles[i].value, ARRAYSIZE(tiles[i].value), format, a, b);
    };
    set(0, L"Frames per second", slow ? g->overlayWarn.Get() : normal, L"%.0f / %.0f", s.incomingFps, (double)s.fps);
    set(1, L"Other computer", normal, L"%.1f ms", s.hostMs);
    set(2, L"Network", s.rttMs > 20 ? g->overlayWarn.Get() : normal, L"%.0f ms", s.rttMs);
    set(3, L"Bitrate", normal, L"%.1f Mbps", s.bitrateMbps);
    set(4, L"Decoding", s.decodeMs > frameMs / 2 ? g->overlayWarn.Get() : normal, L"%.1f ms", s.decodeMs);
    set(5, L"Showing", s.renderMs > frameMs / 2 ? g->overlayWarn.Get() : normal, L"%.1f ms", s.renderMs);
    set(6, L"Frame pacing", s.arrivalJitterMs > frameMs / 2 ? g->overlayWarn.Get() : normal, L"\u00B1%.1f ms", s.arrivalJitterMs);
    set(7, L"Frames lost", s.framesLostNetwork > 0 ? g->overlayBad.Get() : normal, L"%.0f", (double)s.framesLostNetwork);

    wchar_t title[96];
    swprintf(title, ARRAYSIZE(title), L"%d \u00D7 %d  \u00B7  %hs%ls", s.width, s.height, CodecName(g->videoFormat),
             g->params.vsr ? L"  \u00B7  VSR" : L"");
    ID2D1SolidColorBrush* state = s.connectionPoor ? g->overlayBad.Get() : slow ? g->overlayWarn.Get() : g->overlayGood.Get();
    const wchar_t* stateText = s.connectionPoor ? L"Poor connection" : slow ? L"Below target" : L"Steady";

    g->d2d->BeginDraw();
    g->d2d->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
    D2D1_ROUNDED_RECT rounded = D2D1::RoundedRect(card, 8 * k, 8 * k);
    g->d2d->FillRoundedRectangle(rounded, g->overlayCard.Get());
    g->d2d->DrawRoundedRectangle(rounded, g->overlayStroke.Get(), 1 * k);

    // Header: title on the left, a status pill on the right.
    float x = card.left + pad, y = card.top + pad;
    g->d2d->DrawText(title, (UINT32)wcslen(title), g->overlayTitle.Get(),
                     D2D1::RectF(x, y - 3 * k, card.right - pad, y + headerH), g->overlayPrimary.Get());
    float pillW = 132 * k, pillH = 24 * k;
    D2D1_RECT_F pill = D2D1::RectF(card.right - pad - pillW, y + 1 * k, card.right - pad, y + 1 * k + pillH);
    g->d2d->FillRoundedRectangle(D2D1::RoundedRect(pill, pillH / 2, pillH / 2), g->overlayTile.Get());
    g->d2d->DrawRoundedRectangle(D2D1::RoundedRect(pill, pillH / 2, pillH / 2), g->overlayStroke.Get(), 1 * k);
    g->d2d->FillEllipse(D2D1::Ellipse(D2D1::Point2F(pill.left + 14 * k, (pill.top + pill.bottom) / 2), 4 * k, 4 * k), state);
    g->d2d->DrawText(stateText, (UINT32)wcslen(stateText), g->overlayCaption.Get(),
                     D2D1::RectF(pill.left + 26 * k, pill.top + 3.5f * k, pill.right, pill.bottom), g->overlaySecondary.Get());

    // Tiles: caption over value, as the metric tiles of the app.
    float top = y + headerH + gap;
    for (int i = 0; i < 8; i++) {
        float tx = x + (i % columns) * (tileW + gap), ty = top + (i / columns) * (tileH + gap);
        D2D1_ROUNDED_RECT tile = D2D1::RoundedRect(D2D1::RectF(tx, ty, tx + tileW, ty + tileH), 6 * k, 6 * k);
        g->d2d->FillRoundedRectangle(tile, g->overlayTile.Get());
        g->d2d->DrawRoundedRectangle(tile, g->overlayStroke.Get(), 1 * k);
        g->d2d->DrawText(tiles[i].label, (UINT32)wcslen(tiles[i].label), g->overlayCaption.Get(),
                         D2D1::RectF(tx + 10 * k, ty + 7 * k, tx + tileW, ty + tileH), g->overlaySecondary.Get());
        g->d2d->DrawText(tiles[i].value, (UINT32)wcslen(tiles[i].value), g->overlayBody.Get(),
                         D2D1::RectF(tx + 10 * k, ty + 26 * k, tx + tileW, ty + tileH), tiles[i].brush);
    }
    g->d2d->EndDraw();
}
bool SavePng(const std::wstring& path, const BYTE* pixels, UINT width, UINT height, UINT stride) {
    ComPtr<IWICImagingFactory> wic;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic)))) return false;
    ComPtr<IWICStream> stream;
    ComPtr<IWICBitmapEncoder> encoder;
    ComPtr<IWICBitmapFrameEncode> frame;
    if (FAILED(wic->CreateStream(&stream)) || FAILED(stream->InitializeFromFilename(path.c_str(), GENERIC_WRITE))) return false;
    if (FAILED(wic->CreateEncoder(GUID_ContainerFormatPng, nullptr, &encoder))) return false;
    if (FAILED(encoder->Initialize(stream.Get(), WICBitmapEncoderNoCache))) return false;
    if (FAILED(encoder->CreateNewFrame(&frame, nullptr)) || FAILED(frame->Initialize(nullptr))) return false;
    WICPixelFormatGUID format = GUID_WICPixelFormat32bppBGRA;
    if (FAILED(frame->SetSize(width, height)) || FAILED(frame->SetPixelFormat(&format))) return false;
    if (FAILED(frame->WritePixels(height, stride, stride * height, const_cast<BYTE*>(pixels)))) return false;
    return SUCCEEDED(frame->Commit()) && SUCCEEDED(encoder->Commit());
}

// Measurement only: saves a 1:1 crop of the centre and a small overview of what is shown.
void DumpBackBuffer() {
    ComPtr<ID3D11Texture2D> backBuffer;
    if (FAILED(g->swapChain->GetBuffer(0, IID_PPV_ARGS(&backBuffer)))) return;
    D3D11_TEXTURE2D_DESC desc{};
    backBuffer->GetDesc(&desc);
    desc.Usage = D3D11_USAGE_STAGING;
    desc.BindFlags = 0;
    desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    desc.MiscFlags = 0;
    ComPtr<ID3D11Texture2D> staging;
    if (FAILED(g->device->CreateTexture2D(&desc, nullptr, &staging))) return;
    g->context->CopyResource(staging.Get(), backBuffer.Get());
    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (FAILED(g->context->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &mapped))) return;
    const BYTE* source = static_cast<const BYTE*>(mapped.pData);

    UINT cropW = std::min<UINT>(1280, desc.Width), cropH = std::min<UINT>(720, desc.Height);
    UINT cropX = (desc.Width - cropW) / 2, cropY = (desc.Height - cropH) / 2;
    std::vector<BYTE> crop(cropW * cropH * 4);
    for (UINT y = 0; y < cropH; y++) {
        const BYTE* row = source + (size_t)(cropY + y) * mapped.RowPitch + (size_t)cropX * 4;
        BYTE* out = crop.data() + (size_t)y * cropW * 4;
        memcpy(out, row, (size_t)cropW * 4);
        for (UINT x = 0; x < cropW; x++) out[x * 4 + 3] = 255;
    }

    UINT step = std::max<UINT>(1, desc.Width / 960);
    UINT overviewW = desc.Width / step, overviewH = desc.Height / step;
    std::vector<BYTE> overview(overviewW * overviewH * 4);
    for (UINT y = 0; y < overviewH; y++) {
        const BYTE* row = source + (size_t)(y * step) * mapped.RowPitch;
        BYTE* out = overview.data() + (size_t)y * overviewW * 4;
        for (UINT x = 0; x < overviewW; x++) {
            memcpy(out + x * 4, row + (size_t)(x * step) * 4, 3);
            out[x * 4 + 3] = 255;
        }
    }
    g->context->Unmap(staging.Get(), 0);

    std::wstring prefix = g->params.dumpPrefix;
    bool ok = SavePng(prefix + L"-crop.png", crop.data(), cropW, cropH, cropW * 4) &&
              SavePng(prefix + L"-full.png", overview.data(), overviewW, overviewH, overviewW * 4);
    Log("Frame dump %s", ok ? "saved" : "FAILED");
}

void RenderLoop() {
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
    bool vsync = g->params.presentMode == 1;
    Frame previous;  // the frame on screen stays referenced until the next one replaces it
    while (g->running) {
        if (WaitForSingleObject(g->frameEvent, 50) != WAIT_OBJECT_0) continue;
        {
            // The event can outlive its frame (a newer frame replaced it and was already shown).
            // Waiting on the swap chain without presenting afterwards would eat its signal and
            // stall the next real frame, so check first.
            std::lock_guard<std::mutex> lock(g->frameMutex);
            if (!g->hasPendingFrame) continue;
        }
        // With V-Sync, wait until the swap chain can take a frame, then pick the newest one.
        if (vsync && g->frameLatencyWaitable) WaitForSingleObject(g->frameLatencyWaitable, 100);

        Frame frame;
        {
            std::lock_guard<std::mutex> lock(g->frameMutex);
            if (!g->hasPendingFrame) continue;
            frame = std::move(g->pendingFrame);
            g->pendingFrame = Frame{};
            g->hasPendingFrame = false;
        }

        uint64_t blitStartUs = LiGetMicroseconds();
        if (!EnsureProcessor(frame.texture.Get())) continue;
        ID3D11VideoProcessorInputView* inputView = GetInputView(frame);
        if (!inputView) continue;

        D3D11_VIDEO_PROCESSOR_STREAM stream{};
        stream.Enable = TRUE;
        stream.pInputSurface = inputView;
        HRESULT hr = g->videoContext->VideoProcessorBlt(g->processor.Get(), g->outputView.Get(), 0, 1, &stream);
        if (FAILED(hr)) {
            Log("VideoProcessorBlt failed 0x%08lx", hr);
            continue;
        }

        // Measurement runs only: wait until the GPU has really finished the blit, which is the
        // only reliable way to see what the driver's processing (VSR) costs per frame.
        float gpuCompleteMs = -1;
        if (!Interactive() && g->gpuDoneQuery) {
            uint64_t submittedUs = LiGetMicroseconds();
            g->context->End(g->gpuDoneQuery.Get());
            g->context->Flush();
            BOOL finished = FALSE;
            while (g->context->GetData(g->gpuDoneQuery.Get(), &finished, sizeof(finished), 0) != S_OK || !finished) {
                if (LiGetMicroseconds() - submittedUs > 200000) break;
                YieldProcessor();
            }
            gpuCompleteMs = (LiGetMicroseconds() - submittedUs) / 1000.0f;
        }

        if (g->overlayVisible) DrawOverlay();
        if (!g->dumped && g->params.dumpPrefix && !Interactive() && g->firstPresentUs &&
            blitStartUs - g->firstPresentUs >= (uint64_t)g->params.dumpAfterSec * 1000000) {
            g->dumped = true;
            DumpBackBuffer();
        }

        bool tear = !vsync && g->tearingSupported;
        hr = g->swapChain->Present(vsync ? 1 : 0, tear ? DXGI_PRESENT_ALLOW_TEARING : 0);
        uint64_t presentedUs = LiGetMicroseconds();
        if (FAILED(hr)) {
            Log("Present failed 0x%08lx", hr);
            continue;
        }

        g->framesRendered++;
        if (!g->firstPresentUs) g->firstPresentUs = presentedUs;
        g->lastPresentUs = presentedUs;

        float networkMs = (frame.enqueueUs - frame.receiveUs) / 1000.0f;
        float decodeMs = (frame.decodeEndUs - frame.decodeStartUs) / 1000.0f;
        float renderMs = (presentedUs - frame.decodeEndUs) / 1000.0f;
        float totalMs = (presentedUs - frame.enqueueUs) / 1000.0f;
        {
            std::lock_guard<std::mutex> lock(g->statsMutex);
            Window& w = g->window;
            w.framesOut++;
            w.networkSum += networkMs;
            w.decodeSum += decodeMs;
            w.renderSum += renderMs;
            w.totalSum += totalMs;
            if (frame.hostMs > 0) {
                w.hostSum += frame.hostMs;
                w.hostSamples++;
            }
        }
        if (g->params.tracePath && g->trace.size() < 4000000) {
            g->trace.push_back({(frame.enqueueUs - g->firstArrivalUs) / 1e6f, frame.arrivalMs, frame.hostMs, networkMs,
                                (frame.decodeStartUs - frame.enqueueUs) / 1000.0f, decodeMs, renderMs, totalMs,
                                frame.frameNumber, frame.bytes, frame.pending, frame.lostBefore, frame.keyFrame,
                                g->lastRttMs.load(), g->audioQueuedMs.load()});
        }
        // The first second includes decoder warm-up and the first key frame; leave it out.
        if (g->framesRendered > g->videoFps) {
            g->receiveMs.Add(networkMs);
            g->queueMs.Add((frame.decodeStartUs - frame.enqueueUs) / 1000.0f);
            g->decodeMs.Add(decodeMs);
            g->renderMs.Add(renderMs);
            g->clientTotalMs.Add(totalMs);
            if (gpuCompleteMs >= 0) g->gpuCompleteMs.Add(gpuCompleteMs);
            if (frame.hostMs > 0) g->hostMs.Add(frame.hostMs);
        }
        previous = std::move(frame);
    }
    previous = Frame{};
    CoUninitialize();
}

// ---------------------------------------------------------------------------------------------
// Video decoder (Media Foundation transform, DXVA through the shared D3D11 device)
// ---------------------------------------------------------------------------------------------

bool SelectDecoderOutputType() {
    ComPtr<IMFMediaType> fallback;
    for (DWORD i = 0;; i++) {
        ComPtr<IMFMediaType> type;
        if (FAILED(g->decoder->GetOutputAvailableType(0, i, &type))) break;
        GUID subtype{};
        type->GetGUID(MF_MT_SUBTYPE, &subtype);
        if (subtype == MFVideoFormat_NV12) return SUCCEEDED(g->decoder->SetOutputType(0, type.Get(), 0));
        if (!fallback) fallback = type;
    }
    return fallback && SUCCEEDED(g->decoder->SetOutputType(0, fallback.Get(), 0));
}

bool CreateDecoder() {
    GUID subtype = MFVideoFormat_H264;
    if (g->videoFormat & VIDEO_FORMAT_MASK_H265) subtype = MFVideoFormat_HEVC;
    if (g->videoFormat & VIDEO_FORMAT_MASK_AV1) subtype = MFVideoFormat_AV1;

    MFT_REGISTER_TYPE_INFO inputInfo{MFMediaType_Video, subtype};
    IMFActivate** activates = nullptr;
    UINT32 count = 0;
    HRESULT hr = MFTEnumEx(MFT_CATEGORY_VIDEO_DECODER, MFT_ENUM_FLAG_SYNCMFT | MFT_ENUM_FLAG_SORTANDFILTER, &inputInfo, nullptr,
                           &activates, &count);
    if (FAILED(hr) || count == 0) {
        Log("Windows has no %s decoder installed (0x%08lx)", CodecName(g->videoFormat), hr);
        return false;
    }
    for (UINT32 i = 0; i < count; i++) {
        if (!g->decoder && SUCCEEDED(activates[i]->ActivateObject(IID_PPV_ARGS(&g->decoder)))) {
            WCHAR* name = nullptr;
            UINT32 length = 0;
            if (SUCCEEDED(activates[i]->GetAllocatedString(MFT_FRIENDLY_NAME_Attribute, &name, &length))) {
                g->decoderName = name;
                CoTaskMemFree(name);
            }
        }
        activates[i]->Release();
    }
    CoTaskMemFree(activates);
    if (!g->decoder) { Log("Could not activate a %s decoder", CodecName(g->videoFormat)); return false; }

    ComPtr<IMFAttributes> attributes;
    if (SUCCEEDED(g->decoder->GetAttributes(&attributes))) {
        attributes->SetUINT32(kLowLatencyMode, TRUE);
        UINT32 d3dAware = 0;
        attributes->GetUINT32(MF_SA_D3D11_AWARE, &d3dAware);
        if (!d3dAware) { Log("Decoder '%s' cannot decode on the GPU", Narrow(g->decoderName).c_str()); return false; }
    }
    hr = g->decoder->ProcessMessage(MFT_MESSAGE_SET_D3D_MANAGER, (ULONG_PTR)g->deviceManager.Get());
    if (FAILED(hr)) { Log("Decoder refused the D3D11 device 0x%08lx", hr); return false; }

    ComPtr<IMFMediaType> inputType;
    MFCreateMediaType(&inputType);
    inputType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    inputType->SetGUID(MF_MT_SUBTYPE, subtype);
    MFSetAttributeSize(inputType.Get(), MF_MT_FRAME_SIZE, g->videoWidth, g->videoHeight);
    MFSetAttributeRatio(inputType.Get(), MF_MT_FRAME_RATE, g->videoFps, 1);
    MFSetAttributeRatio(inputType.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
    inputType->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
    hr = g->decoder->SetInputType(0, inputType.Get(), 0);
    if (FAILED(hr)) { Log("Decoder refused the input type 0x%08lx", hr); return false; }
    if (!SelectDecoderOutputType()) { Log("Decoder has no usable output type"); return false; }

    g->decoder->ProcessMessage(MFT_MESSAGE_COMMAND_FLUSH, 0);
    g->decoder->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
    g->decoder->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);
    Log("Decoder: '%s' for %s %dx%d@%d", Narrow(g->decoderName).c_str(), CodecName(g->videoFormat), g->videoWidth,
        g->videoHeight, g->videoFps);
    return true;
}

void PublishFrame(Frame&& frame) {
    {
        std::lock_guard<std::mutex> lock(g->frameMutex);
        if (g->hasPendingFrame) g->framesSkipped++;
        g->pendingFrame = std::move(frame);
        g->hasPendingFrame = true;
    }
    SetEvent(g->frameEvent);
}

void DrainDecoder(const Frame& meta) {
    for (int guard = 0; guard < 8; guard++) {
        MFT_OUTPUT_DATA_BUFFER output{};
        DWORD status = 0;
        HRESULT hr = g->decoder->ProcessOutput(0, 1, &output, &status);
        if (output.pEvents) output.pEvents->Release();
        ComPtr<IMFSample> sample;
        sample.Attach(output.pSample);

        if (hr == MF_E_TRANSFORM_NEED_MORE_INPUT) return;
        if (hr == MF_E_TRANSFORM_STREAM_CHANGE) {
            if (!SelectDecoderOutputType()) return;
            continue;
        }
        if (FAILED(hr) || !sample) {
            Log("ProcessOutput failed 0x%08lx", hr);
            g->decodeErrors++;
            return;
        }

        ComPtr<IMFMediaBuffer> buffer;
        ComPtr<IMFDXGIBuffer> dxgiBuffer;
        Frame frame = meta;
        if (FAILED(sample->GetBufferByIndex(0, &buffer)) || FAILED(buffer.As(&dxgiBuffer)) ||
            FAILED(dxgiBuffer->GetResource(IID_PPV_ARGS(&frame.texture))) ||
            FAILED(dxgiBuffer->GetSubresourceIndex(&frame.index))) {
            Log("Decoder returned a frame that is not on the GPU");
            g->decodeErrors++;
            return;
        }
        frame.sample = sample;
        frame.decodeEndUs = LiGetMicroseconds();
        g->framesDecoded++;
        PublishFrame(std::move(frame));
    }
}

int DecodeUnit(PDECODE_UNIT unit) {
    Frame meta;
    meta.receiveUs = unit->receiveTimeUs;
    meta.enqueueUs = unit->enqueueTimeUs;
    meta.decodeStartUs = LiGetMicroseconds();
    meta.hostMs = unit->frameHostProcessingLatency / 10.0f;
    meta.frameNumber = unit->frameNumber;
    meta.bytes = unit->fullLength;
    meta.pending = LiGetPendingVideoFrames();
    meta.keyFrame = unit->frameType == FRAME_TYPE_IDR;
    meta.arrivalMs = g->currentArrivalMs;
    meta.lostBefore = g->currentLostBefore;

    ComPtr<IMFMediaBuffer> buffer;
    if (FAILED(MFCreateMemoryBuffer(unit->fullLength, &buffer))) return DR_NEED_IDR;
    BYTE* data = nullptr;
    buffer->Lock(&data, nullptr, nullptr);
    for (PLENTRY entry = unit->bufferList; entry; entry = entry->next) {
        memcpy(data, entry->data, entry->length);
        data += entry->length;
    }
    buffer->Unlock();
    buffer->SetCurrentLength(unit->fullLength);

    ComPtr<IMFSample> sample;
    MFCreateSample(&sample);
    sample->AddBuffer(buffer.Get());
    sample->SetSampleTime((LONGLONG)unit->presentationTimeUs * 10);
    sample->SetSampleDuration(10000000LL / std::max(1, g->videoFps));

    HRESULT hr = g->decoder->ProcessInput(0, sample.Get(), 0);
    if (hr == MF_E_NOTACCEPTING) {
        DrainDecoder(meta);
        hr = g->decoder->ProcessInput(0, sample.Get(), 0);
    }
    if (FAILED(hr)) {
        Log("ProcessInput failed 0x%08lx on frame %d", hr, unit->frameNumber);
        g->decodeErrors++;
        return DR_NEED_IDR;
    }
    DrainDecoder(meta);
    return DR_OK;
}

void DecodeLoop() {
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
    while (g->decoderRunning) {
        VIDEO_FRAME_HANDLE handle = nullptr;
        PDECODE_UNIT unit = nullptr;
        if (!LiWaitForNextVideoFrame(&handle, &unit)) continue;
        g->framesReceived++;
        g->currentLostBefore = 0;
        g->currentArrivalMs = 0;
        if (!g->firstArrivalUs) g->firstArrivalUs = unit->enqueueTimeUs;
        if (g->lastFrameNumber && unit->frameNumber > g->lastFrameNumber + 1) {
            g->currentLostBefore = unit->frameNumber - g->lastFrameNumber - 1;
            g->framesLostNetwork += g->currentLostBefore;
        }
        g->lastFrameNumber = unit->frameNumber;
        {
            std::lock_guard<std::mutex> lock(g->statsMutex);
            g->window.framesIn++;
            g->window.bytesIn += unit->fullLength;
            if (g->lastArrivalUs) {
                double interval = (unit->enqueueTimeUs - g->lastArrivalUs) / 1000.0;
                g->currentArrivalMs = (float)interval;
                g->window.arrivalSum += interval;
                g->window.arrivalSumSq += interval * interval;
                g->window.arrivalSamples++;
                if (g->framesReceived > g->videoFps) g->arrivalMs.Add((float)interval);
            }
            g->lastArrivalUs = unit->enqueueTimeUs;
        }
        int status = DecodeUnit(unit);
        LiCompleteVideoFrame(handle, status);
    }
    CoUninitialize();
}

int VideoSetup(int videoFormat, int width, int height, int redrawRate, void*, int) {
    g->videoFormat = videoFormat;
    g->videoWidth = width;
    g->videoHeight = height;
    g->videoFps = redrawRate;
    return CreateDecoder() ? 0 : -1;
}

void VideoStart() {
    g->decoderRunning = true;
    g->decodeThread = std::thread(DecodeLoop);
}

void VideoStop() {
    g->decoderRunning = false;
    LiWakeWaitForVideoFrame();
}

void VideoCleanup() {
    g->decoderRunning = false;
    LiWakeWaitForVideoFrame();
    if (g->decodeThread.joinable()) g->decodeThread.join();
    {
        std::lock_guard<std::mutex> lock(g->frameMutex);
        g->pendingFrame = Frame{};
        g->hasPendingFrame = false;
    }
    g->decoder.Reset();
}

// ---------------------------------------------------------------------------------------------
// Audio (Opus -> WASAPI shared mode)
// ---------------------------------------------------------------------------------------------

int AudioInit(int, const POPUS_MULTISTREAM_CONFIGURATION config, void*, int) {
    int error = 0;
    g->opus = opus_multistream_decoder_create(config->sampleRate, config->channelCount, config->streams,
                                              config->coupledStreams, config->mapping, &error);
    if (!g->opus) { Log("Opus decoder failed: %d", error); return -1; }
    g->audioChannels = config->channelCount;
    g->audioSamplesPerFrame = config->samplesPerFrame;
    g->audioPcm.resize((size_t)config->samplesPerFrame * config->channelCount);

    HRESULT comInit = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    ComPtr<IMMDeviceEnumerator> enumerator;
    ComPtr<IMMDevice> device;
    HRESULT hr = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&enumerator));
    if (SUCCEEDED(hr)) hr = enumerator->GetDefaultAudioEndpoint(eRender, eConsole, &device);
    if (SUCCEEDED(hr)) hr = device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, &g->audioClient);
    if (SUCCEEDED(hr)) {
        WAVEFORMATEXTENSIBLE format{};
        format.Format.wFormatTag = WAVE_FORMAT_EXTENSIBLE;
        format.Format.nChannels = (WORD)config->channelCount;
        format.Format.nSamplesPerSec = config->sampleRate;
        format.Format.wBitsPerSample = 16;
        format.Format.nBlockAlign = (WORD)(config->channelCount * 2);
        format.Format.nAvgBytesPerSec = format.Format.nSamplesPerSec * format.Format.nBlockAlign;
        format.Format.cbSize = sizeof(format) - sizeof(WAVEFORMATEX);
        format.Samples.wValidBitsPerSample = 16;
        format.dwChannelMask = config->channelCount == 8 ? 0x63F : config->channelCount == 6 ? 0x3F : 0x3;
        format.SubFormat = KSDATAFORMAT_SUBTYPE_PCM;
        // 60 ms of room; we keep far less than that queued (see AudioDecodeAndPlay).
        hr = g->audioClient->Initialize(AUDCLNT_SHAREMODE_SHARED,
                                        AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY, 600000, 0,
                                        &format.Format, nullptr);
    }
    if (SUCCEEDED(hr)) hr = g->audioClient->GetBufferSize(&g->audioBufferFrames);
    if (SUCCEEDED(hr)) hr = g->audioClient->GetService(IID_PPV_ARGS(&g->audioRender));
    if (SUCCEEDED(comInit)) CoUninitialize();
    if (FAILED(hr)) {
        Log("Audio output failed 0x%08lx; continuing without sound", hr);
        g->audioRender.Reset();
        g->audioClient.Reset();
    } else {
        Log("Audio: %d channels at %d Hz, %d samples per packet", config->channelCount, config->sampleRate, config->samplesPerFrame);
    }
    return 0;
}

void AudioStart() {
    if (g->audioClient) g->audioClient->Start();
}

void AudioStop() {
    if (g->audioClient) g->audioClient->Stop();
}

void AudioCleanup() {
    g->audioRender.Reset();
    g->audioClient.Reset();
    if (g->opus) opus_multistream_decoder_destroy(g->opus);
    g->opus = nullptr;
}

void AudioDecodeAndPlay(char* data, int length) {
    if (!g->opus || !g->audioRender) return;
    int samples = opus_multistream_decode(g->opus, (const unsigned char*)data, length, g->audioPcm.data(),
                                          g->audioSamplesPerFrame, 0);
    if (samples <= 0) return;
    UINT32 queued = 0;
    if (FAILED(g->audioClient->GetCurrentPadding(&queued))) return;
    g->audioQueuedMs = queued / 48.0f;
    // Sound must not fall behind the picture: with more than 40 ms waiting, drop this packet.
    if (queued > 48000 * 40 / 1000 || g->audioBufferFrames - queued < (UINT32)samples) return;
    BYTE* out = nullptr;
    if (FAILED(g->audioRender->GetBuffer(samples, &out))) return;
    memcpy(out, g->audioPcm.data(), (size_t)samples * g->audioChannels * sizeof(opus_int16));
    g->audioRender->ReleaseBuffer(samples, 0);
}

// ---------------------------------------------------------------------------------------------
// Gamepads (XInput)
// ---------------------------------------------------------------------------------------------

void GamepadLoop() {
    bool present[XUSER_MAX_COUNT]{};
    DWORD lastPacket[XUSER_MAX_COUNT]{};
    uint16_t mask = 0;
    int tick = 0;
    const uint32_t buttons = A_FLAG | B_FLAG | X_FLAG | Y_FLAG | UP_FLAG | DOWN_FLAG | LEFT_FLAG | RIGHT_FLAG | LB_FLAG |
                             RB_FLAG | PLAY_FLAG | BACK_FLAG | LS_CLK_FLAG | RS_CLK_FLAG;
    while (g->running) {
        Sleep(2);
        tick++;
        if (!g->streaming) continue;
        for (DWORD i = 0; i < XUSER_MAX_COUNT; i++) {
            // Asking for a controller that is not there is slow; look for new ones once a second.
            if (!present[i] && tick % 500 != (int)i) continue;
            XINPUT_STATE state{};
            bool ok = XInputGetState(i, &state) == ERROR_SUCCESS;
            if (ok && !present[i]) {
                present[i] = true;
                mask |= (uint16_t)(1 << i);
                LiSendControllerArrivalEvent((uint8_t)i, mask, LI_CTYPE_XBOX, buttons, LI_CCAP_ANALOG_TRIGGERS | LI_CCAP_RUMBLE);
                lastPacket[i] = state.dwPacketNumber - 1;
                Log("Controller %lu connected", i);
            } else if (!ok && present[i]) {
                present[i] = false;
                mask &= (uint16_t)~(1 << i);
                LiSendMultiControllerEvent((uint8_t)i, mask, 0, 0, 0, 0, 0, 0, 0);
                Log("Controller %lu disconnected", i);
                continue;
            }
            if (!ok || state.dwPacketNumber == lastPacket[i]) continue;
            lastPacket[i] = state.dwPacketNumber;
            if (GetForegroundWindow() != g->hwnd) continue;
            // XInput's button bits are the same as the protocol's.
            const XINPUT_GAMEPAD& pad = state.Gamepad;
            LiSendMultiControllerEvent((uint8_t)i, mask, pad.wButtons & buttons, pad.bLeftTrigger, pad.bRightTrigger,
                                       pad.sThumbLX, pad.sThumbLY, pad.sThumbRX, pad.sThumbRY);
        }
    }
    XINPUT_VIBRATION off{};
    for (DWORD i = 0; i < XUSER_MAX_COUNT; i++) {
        if (present[i]) XInputSetState(i, &off);
    }
}

void Rumble(unsigned short controller, unsigned short lowFreq, unsigned short highFreq) {
    if (controller >= XUSER_MAX_COUNT) return;
    XINPUT_VIBRATION vibration{lowFreq, highFreq};
    XInputSetState(controller, &vibration);
}

// ---------------------------------------------------------------------------------------------
// Protocol library callbacks
// ---------------------------------------------------------------------------------------------

void StageStarting(int stage) { Log("Stage starting: %s", LiGetStageName(stage)); }
void StageComplete(int) {}
void StageFailed(int stage, int errorCode) {
    g->failedStage = stage;
    g->failedStageError = errorCode;
    Log("Stage FAILED: %s (error %d)", LiGetStageName(stage), errorCode);
}
void ConnectionStarted() { Log("Connection started"); }
void ConnectionTerminated(int errorCode) {
    Log("Connection terminated by the host (error %d)", errorCode);
    g->terminationError = errorCode ? errorCode : 1;
    PostMessageW(g->hwnd, WM_CLOSE, 0, 0);
}
void ConnectionStatusUpdate(int status) {
    g->connectionPoor = status == CONN_STATUS_OKAY ? 0 : 1;
    Log("Connection status: %s", status == CONN_STATUS_OKAY ? "okay" : "POOR");
}

// ---------------------------------------------------------------------------------------------
// Window and input
// ---------------------------------------------------------------------------------------------

void SetCaptured(bool captured) {
    if (!Interactive() || g->captured == captured) return;
    g->captured = captured;
    if (captured) {
        RECT rect{};
        GetWindowRect(g->hwnd, &rect);
        ClipCursor(&rect);
    } else {
        ClipCursor(nullptr);
    }
    // Make Windows ask us for the cursor again so it hides or comes back right away.
    POINT point;
    if (GetCursorPos(&point)) SetCursorPos(point.x, point.y);
}

char CurrentModifiers() {
    char modifiers = 0;
    if (GetAsyncKeyState(VK_SHIFT) < 0) modifiers |= MODIFIER_SHIFT;
    if (GetAsyncKeyState(VK_CONTROL) < 0) modifiers |= MODIFIER_CTRL;
    if (GetAsyncKeyState(VK_MENU) < 0) modifiers |= MODIFIER_ALT;
    if (GetAsyncKeyState(VK_LWIN) < 0 || GetAsyncKeyState(VK_RWIN) < 0) modifiers |= MODIFIER_META;
    return modifiers;
}

// Our own shortcuts, all on Ctrl+Alt+Shift: Q quits, Z frees or grabs the mouse, S toggles stats.
bool HandleShortcut(DWORD vk) {
    switch (vk) {
    case 'Q':
        PostMessageW(g->hwnd, WM_CLOSE, 0, 0);
        return true;
    case 'Z':
        SetCaptured(!g->captured);
        return true;
    case 'S':
        g->overlayVisible = !g->overlayVisible;
        return true;
    }
    return false;
}

// A low-level hook, so the Windows key, Alt+Tab and the like go to the host while captured.
LRESULT CALLBACK KeyboardHook(int code, WPARAM wParam, LPARAM lParam) {
    if (code == HC_ACTION && g && g->streaming && GetForegroundWindow() == g->hwnd) {
        const KBDLLHOOKSTRUCT* key = (const KBDLLHOOKSTRUCT*)lParam;
        bool down = wParam == WM_KEYDOWN || wParam == WM_SYSKEYDOWN;
        char modifiers = CurrentModifiers();
        const char combo = MODIFIER_CTRL | MODIFIER_ALT | MODIFIER_SHIFT;
        if (down && (modifiers & combo) == combo && HandleShortcut(key->vkCode)) return 1;
        if (g->captured && !(key->flags & LLKHF_INJECTED)) {
            char flags = modifiers | ((key->flags & LLKHF_EXTENDED) ? MODIFIER_EXTENDED : 0);
            LiSendKeyboardEvent((short)(0x8000 | (key->vkCode & 0xFF)), down ? KEY_ACTION_DOWN : KEY_ACTION_UP, flags);
            return 1;
        }
    }
    return CallNextHookEx(nullptr, code, wParam, lParam);
}

void UpdateLiveStats() {
    Window w;
    {
        std::lock_guard<std::mutex> lock(g->statsMutex);
        w = g->window;
        g->window = Window{};
    }
    GbLiveStats s{};
    s.state = g->streaming ? 2 : 1;
    s.width = g->videoWidth;
    s.height = g->videoHeight;
    s.fps = g->videoFps;
    s.codec = (g->videoFormat & VIDEO_FORMAT_MASK_AV1) ? 2 : (g->videoFormat & VIDEO_FORMAT_MASK_H265) ? 1 : 0;
    s.connectionPoor = g->connectionPoor;
    s.framesLostNetwork = g->framesLostNetwork;
    s.framesSkipped = g->framesSkipped;
    s.incomingFps = (float)w.framesIn;
    s.renderedFps = (float)w.framesOut;
    s.bitrateMbps = (float)(w.bytesIn * 8 / 1e6);
    if (w.hostSamples) s.hostMs = (float)(w.hostSum / w.hostSamples);
    if (w.framesOut) {
        s.networkMs = (float)(w.networkSum / w.framesOut);
        s.decodeMs = (float)(w.decodeSum / w.framesOut);
        s.renderMs = (float)(w.renderSum / w.framesOut);
        s.clientTotalMs = (float)(w.totalSum / w.framesOut);
    }
    if (w.arrivalSamples > 1) {
        double mean = w.arrivalSum / w.arrivalSamples;
        s.arrivalJitterMs = (float)std::sqrt(std::max(0.0, w.arrivalSumSq / w.arrivalSamples - mean * mean));
    }
    uint32_t rtt = 0, variance = 0;
    if (g->streaming && LiGetEstimatedRttInfo(&rtt, &variance)) s.rttMs = (float)rtt;
    g->lastRttMs = s.rttMs;

    std::lock_guard<std::mutex> lock(g->statsMutex);
    g->live = s;
}

LRESULT CALLBACK WindowProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam) {
    switch (message) {
    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;
    case WM_TIMER:
        if (wParam == kTimerDuration) DestroyWindow(hwnd);
        if (wParam == kTimerStats && g) UpdateLiveStats();
        return 0;
    case WM_ACTIVATE:
        if (g && g->streaming) SetCaptured(LOWORD(wParam) != WA_INACTIVE);
        break;
    case WM_LBUTTONDOWN:
        if (g && g->streaming && !g->captured) SetCaptured(true);
        break;
    case WM_SETCURSOR:
        if (g && g->captured && LOWORD(lParam) == HTCLIENT) {
            SetCursor(nullptr);
            return TRUE;
        }
        break;
    case WM_SYSCOMMAND:
        // Alt alone must not open the (non-existent) window menu and steal the keyboard.
        if ((wParam & 0xFFF0) == SC_KEYMENU) return 0;
        break;
    case WM_INPUT: {
        RAWINPUT input{};
        UINT size = sizeof(input);
        if (g && g->captured && GetRawInputData((HRAWINPUT)lParam, RID_INPUT, &input, &size, sizeof(RAWINPUTHEADER)) != (UINT)-1 &&
            input.header.dwType == RIM_TYPEMOUSE) {
            const RAWMOUSE& mouse = input.data.mouse;
            if (!(mouse.usFlags & MOUSE_MOVE_ABSOLUTE) && (mouse.lLastX || mouse.lLastY)) {
                LiSendMouseMoveEvent((short)mouse.lLastX, (short)mouse.lLastY);
            }
            USHORT buttons = mouse.usButtonFlags;
            if (buttons & RI_MOUSE_LEFT_BUTTON_DOWN) LiSendMouseButtonEvent(BUTTON_ACTION_PRESS, BUTTON_LEFT);
            if (buttons & RI_MOUSE_LEFT_BUTTON_UP) LiSendMouseButtonEvent(BUTTON_ACTION_RELEASE, BUTTON_LEFT);
            if (buttons & RI_MOUSE_RIGHT_BUTTON_DOWN) LiSendMouseButtonEvent(BUTTON_ACTION_PRESS, BUTTON_RIGHT);
            if (buttons & RI_MOUSE_RIGHT_BUTTON_UP) LiSendMouseButtonEvent(BUTTON_ACTION_RELEASE, BUTTON_RIGHT);
            if (buttons & RI_MOUSE_MIDDLE_BUTTON_DOWN) LiSendMouseButtonEvent(BUTTON_ACTION_PRESS, BUTTON_MIDDLE);
            if (buttons & RI_MOUSE_MIDDLE_BUTTON_UP) LiSendMouseButtonEvent(BUTTON_ACTION_RELEASE, BUTTON_MIDDLE);
            if (buttons & RI_MOUSE_BUTTON_4_DOWN) LiSendMouseButtonEvent(BUTTON_ACTION_PRESS, BUTTON_X1);
            if (buttons & RI_MOUSE_BUTTON_4_UP) LiSendMouseButtonEvent(BUTTON_ACTION_RELEASE, BUTTON_X1);
            if (buttons & RI_MOUSE_BUTTON_5_DOWN) LiSendMouseButtonEvent(BUTTON_ACTION_PRESS, BUTTON_X2);
            if (buttons & RI_MOUSE_BUTTON_5_UP) LiSendMouseButtonEvent(BUTTON_ACTION_RELEASE, BUTTON_X2);
            if (buttons & RI_MOUSE_WHEEL) LiSendHighResScrollEvent((short)mouse.usButtonData);
            if (buttons & RI_MOUSE_HWHEEL) LiSendHighResHScrollEvent((short)mouse.usButtonData);
        }
        break;
    }
    }
    return DefWindowProcW(hwnd, message, wParam, lParam);
}

bool CreateStreamWindow() {
    WNDCLASSEXW windowClass{sizeof(windowClass)};
    windowClass.lpfnWndProc = WindowProc;
    windowClass.hInstance = GetModuleHandleW(nullptr);
    windowClass.hbrBackground = (HBRUSH)GetStockObject(BLACK_BRUSH);
    windowClass.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    windowClass.hIcon = LoadIconW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(32512));
    windowClass.lpszClassName = L"GBeamStream";
    RegisterClassExW(&windowClass);

    // Cover the monitor the app asked for (the one its own window is on).
    POINT point{g->params.monitorX, g->params.monitorY};
    MONITORINFO monitor{sizeof(monitor)};
    GetMonitorInfoW(MonitorFromPoint(point, MONITOR_DEFAULTTOPRIMARY), &monitor);
    RECT rect = monitor.rcMonitor;
    DWORD style = WS_POPUP;
    if (!g->params.fullscreen) {
        style = WS_OVERLAPPEDWINDOW;
        LONG w = std::min<LONG>(1280, rect.right - rect.left), h = std::min<LONG>(720, rect.bottom - rect.top);
        RECT windowed{0, 0, w, h};
        AdjustWindowRect(&windowed, style, FALSE);
        OffsetRect(&windowed, rect.left + 80 - windowed.left, rect.top + 80 - windowed.top);
        rect = windowed;
    }
    const wchar_t* title = g->params.title ? g->params.title : L"GBeam";
    g->hwnd = CreateWindowExW(0, windowClass.lpszClassName, title, style, rect.left, rect.top, rect.right - rect.left,
                              rect.bottom - rect.top, nullptr, nullptr, windowClass.hInstance, nullptr);
    if (!g->hwnd) return false;

    if (Interactive()) {
        RAWINPUTDEVICE mouse{0x01, 0x02, 0, g->hwnd};
        RegisterRawInputDevices(&mouse, 1, sizeof(mouse));
        g->keyboardHook = SetWindowsHookExW(WH_KEYBOARD_LL, KeyboardHook, GetModuleHandleW(nullptr), 0);
    }
    ShowWindow(g->hwnd, SW_SHOW);
    SetForegroundWindow(g->hwnd);
    return true;
}

// ---------------------------------------------------------------------------------------------
// End-of-stream report
// ---------------------------------------------------------------------------------------------

void WriteSeries(FILE* file, const char* name, const Series& series, bool last = false) {
    fprintf(file, "  \"%s\": {\"avg\": %.3f, \"p50\": %.3f, \"p99\": %.3f, \"max\": %.3f, \"samples\": %zu}%s\n", name, series.Avg(),
            series.Percentile(0.50), series.Percentile(0.99), series.Percentile(1.0), series.values.size(), last ? "" : ",");
}

void WriteStats() {
    if (!g->params.statsPath) return;
    FILE* file = _wfopen(g->params.statsPath, L"w");
    if (!file) return;
    double seconds = g->lastPresentUs > g->firstPresentUs ? (g->lastPresentUs - g->firstPresentUs) / 1e6 : 0;
    fprintf(file, "{\n");
    fprintf(file, "  \"codec\": \"%s\",\n", CodecName(g->videoFormat));
    fprintf(file, "  \"decoder\": \"%s\",\n", Narrow(g->decoderName).c_str());
    fprintf(file, "  \"adapter\": \"%s\",\n", Narrow(g->adapterName).c_str());
    fprintf(file, "  \"streamWidth\": %d, \"streamHeight\": %d, \"streamFps\": %d,\n", g->videoWidth, g->videoHeight, g->videoFps);
    fprintf(file, "  \"outputWidth\": %u, \"outputHeight\": %u,\n", g->outWidth, g->outHeight);
    fprintf(file, "  \"presentMode\": \"%s\", \"vsrRequested\": %s, \"vsrDriverResult\": \"0x%08lx\",\n",
            g->params.presentMode == 1 ? "vsync" : "immediate", g->params.vsr ? "true" : "false", g->vsrResult);
    fprintf(file, "  \"framesReceived\": %d, \"framesDecoded\": %d, \"framesRendered\": %d,\n", g->framesReceived.load(),
            g->framesDecoded.load(), g->framesRendered);
    fprintf(file, "  \"framesSkippedByRenderer\": %d, \"framesLostNetwork\": %d, \"decodeErrors\": %d,\n", g->framesSkipped.load(),
            g->framesLostNetwork.load(), g->decodeErrors.load());
    fprintf(file, "  \"renderedSeconds\": %.2f, \"renderedFps\": %.2f,\n", seconds, seconds > 0 ? (g->framesRendered - 1) / seconds : 0);
    fprintf(file, "  \"terminationError\": %d, \"failedStage\": %d, \"failedStageError\": %d,\n", g->terminationError.load(),
            g->failedStage, g->failedStageError);
    WriteSeries(file, "hostProcessingMs", g->hostMs);
    WriteSeries(file, "frameArrivalIntervalMs", g->arrivalMs);
    WriteSeries(file, "networkReceiveMs", g->receiveMs);
    WriteSeries(file, "queueBeforeDecodeMs", g->queueMs);
    WriteSeries(file, "decodeMs", g->decodeMs);
    WriteSeries(file, "decodedToPresentedMs", g->renderMs);
    WriteSeries(file, "gpuCompleteMs", g->gpuCompleteMs);
    WriteSeries(file, "clientTotalMs", g->clientTotalMs, true);
    fprintf(file, "}\n");
    fclose(file);
}

// The optional recording: one line per presented frame, from the very first one, so a stutter
// can be traced to the part that caused it (host, network, queue, decoder or presentation).
void WriteTrace() {
    if (!g->params.tracePath || g->trace.empty()) return;
    FILE* file = _wfopen(g->params.tracePath, L"w");
    if (!file) return;
    fprintf(file, "time_s,frame,arrival_ms,host_ms,network_ms,queue_ms,decode_ms,render_ms,client_total_ms,bytes,pending,lost_before,key_frame,rtt_ms,audio_queued_ms\n");
    for (const TraceRow& r : g->trace) {
        fprintf(file, "%.4f,%d,%.3f,%.1f,%.3f,%.3f,%.3f,%.3f,%.3f,%d,%d,%d,%d,%.0f,%.1f\n", r.timeSec, r.frameNumber, r.arrivalMs, r.hostMs,
                r.networkMs, r.queueMs, r.decodeMs, r.renderMs, r.totalMs, r.bytes, r.pending, r.lostBefore, r.keyFrame ? 1 : 0,
                r.rttMs, r.audioQueuedMs);
    }
    fclose(file);
}

}  // namespace

// ---------------------------------------------------------------------------------------------
// Exports
// ---------------------------------------------------------------------------------------------

extern "C" GB_API const char* gb_launch_query(void) { return LiGetLaunchUrlQueryParameters(); }

extern "C" GB_API void gb_stop(void) {
    std::lock_guard<std::mutex> lock(gMutex);
    if (g && g->hwnd) PostMessageW(g->hwnd, WM_CLOSE, 0, 0);
}

extern "C" GB_API int gb_get_stats(GbLiveStats* stats) {
    std::lock_guard<std::mutex> lock(gMutex);
    if (!g || !stats) return 0;
    std::lock_guard<std::mutex> statsLock(g->statsMutex);
    *stats = g->live;
    if (stats->state == 0) stats->state = 1;
    return 1;
}

extern "C" GB_API int gb_run(const GbStartParams* params) {
    if (!params || !params->address || !params->appVersion) return -1;
    {
        std::lock_guard<std::mutex> lock(gMutex);
        if (g) return -9;  // one stream at a time
    }
    Engine engine;
    engine.params = *params;
    engine.overlayVisible = params->showOverlay != 0;
    if (params->logPath) engine.log = _wfopen(params->logPath, L"w");
    {
        std::lock_guard<std::mutex> lock(gMutex);
        g = &engine;
    }

    // The window must be sized in real pixels, or the compositor rescales our picture.
    DPI_AWARENESS_CONTEXT previousDpi = SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    HRESULT comInit = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    MFStartup(MF_VERSION, MFSTARTUP_LITE);
    engine.frameEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    // Windows' default 15.6 ms timer granularity would show up as stutter in our short waits.
    timeBeginPeriod(1);

    int result = 0;
    bool connectionStarted = false;
    do {
        if (!CreateStreamWindow()) { Log("Could not create the window"); result = -2; break; }
        if (!InitDirect3D()) { result = -3; break; }

        UINT resetToken = 0;
        if (FAILED(MFCreateDXGIDeviceManager(&resetToken, &engine.deviceManager)) ||
            FAILED(engine.deviceManager->ResetDevice(engine.device.Get(), resetToken))) {
            Log("Could not share the D3D11 device with the decoder");
            result = -4;
            break;
        }

        SERVER_INFORMATION server;
        LiInitializeServerInformation(&server);
        server.address = params->address;
        server.serverInfoAppVersion = params->appVersion;
        server.serverInfoGfeVersion = params->gfeVersion;
        server.rtspSessionUrl = params->rtspSessionUrl;
        server.serverCodecModeSupport = params->serverCodecModeSupport;

        DEVMODEW mode{};
        mode.dmSize = sizeof(mode);
        int refresh = EnumDisplaySettingsW(nullptr, ENUM_CURRENT_SETTINGS, &mode) ? (int)mode.dmDisplayFrequency : 60;

        STREAM_CONFIGURATION config;
        LiInitializeStreamConfiguration(&config);
        config.width = params->width;
        config.height = params->height;
        config.fps = params->fps;
        config.bitrate = params->bitrateKbps;
        config.packetSize = 1392;
        config.streamingRemotely = STREAM_CFG_AUTO;
        config.audioConfiguration = AUDIO_CONFIGURATION_STEREO;
        config.supportedVideoFormats = params->videoFormats;
        config.clientRefreshRateX100 = refresh * 100;
        config.colorSpace = COLORSPACE_REC_709;
        config.colorRange = COLOR_RANGE_LIMITED;
        config.encryptionFlags = ENCFLG_ALL;
        memcpy(config.remoteInputAesKey, params->riKey, 16);
        memset(config.remoteInputAesIv, 0, 16);
        config.remoteInputAesIv[0] = (char)((params->riKeyId >> 24) & 0xFF);
        config.remoteInputAesIv[1] = (char)((params->riKeyId >> 16) & 0xFF);
        config.remoteInputAesIv[2] = (char)((params->riKeyId >> 8) & 0xFF);
        config.remoteInputAesIv[3] = (char)(params->riKeyId & 0xFF);

        CONNECTION_LISTENER_CALLBACKS listener;
        LiInitializeConnectionCallbacks(&listener);
        listener.stageStarting = StageStarting;
        listener.stageComplete = StageComplete;
        listener.stageFailed = StageFailed;
        listener.connectionStarted = ConnectionStarted;
        listener.connectionTerminated = ConnectionTerminated;
        listener.connectionStatusUpdate = ConnectionStatusUpdate;
        listener.logMessage = Log;
        listener.rumble = Rumble;

        DECODER_RENDERER_CALLBACKS video;
        LiInitializeVideoCallbacks(&video);
        video.setup = VideoSetup;
        video.start = VideoStart;
        video.stop = VideoStop;
        video.cleanup = VideoCleanup;
        video.capabilities = CAPABILITY_PULL_RENDERER;

        AUDIO_RENDERER_CALLBACKS audio;
        LiInitializeAudioCallbacks(&audio);
        audio.init = AudioInit;
        audio.start = AudioStart;
        audio.stop = AudioStop;
        audio.cleanup = AudioCleanup;
        audio.decodeAndPlaySample = AudioDecodeAndPlay;
        audio.capabilities = CAPABILITY_DIRECT_SUBMIT;

        Log("Connecting to %s: %dx%d@%d, %d kbps, formats 0x%x, display %d Hz, present %s", params->address, params->width,
            params->height, params->fps, params->bitrateKbps, params->videoFormats, refresh,
            params->presentMode == 1 ? "v-sync" : "immediate");
        engine.running = true;
        engine.renderThread = std::thread(RenderLoop);
        int error = LiStartConnection(&server, &config, &listener, &video, params->audio ? &audio : nullptr, nullptr, 0,
                                      nullptr, 0);
        if (error != 0) {
            Log("LiStartConnection failed: %d", error);
            result = error ? error : -5;
            break;
        }
        connectionStarted = true;
        engine.streaming = true;
        if (Interactive()) {
            engine.gamepadThread = std::thread(GamepadLoop);
            if (GetForegroundWindow() == engine.hwnd) SetCaptured(true);
        }

        SetTimer(engine.hwnd, kTimerStats, 1000, nullptr);
        if (params->durationSec > 0) SetTimer(engine.hwnd, kTimerDuration, params->durationSec * 1000, nullptr);
        MSG message;
        while (GetMessageW(&message, nullptr, 0, 0) > 0) {
            TranslateMessage(&message);
            DispatchMessageW(&message);
        }
        if (engine.terminationError > 1 || engine.terminationError < 0) result = engine.terminationError;
    } while (false);

    engine.streaming = false;
    engine.running = false;
    ClipCursor(nullptr);
    if (engine.keyboardHook) UnhookWindowsHookEx(engine.keyboardHook);
    if (engine.gamepadThread.joinable()) engine.gamepadThread.join();
    if (engine.renderThread.joinable()) engine.renderThread.join();
    if (connectionStarted) LiStopConnection();
    if (engine.decodeThread.joinable()) engine.decodeThread.join();
    WriteStats();
    WriteTrace();
    Log("Finished with result %d: received %d, decoded %d, rendered %d", result, engine.framesReceived.load(),
        engine.framesDecoded.load(), engine.framesRendered);

    {
        // From here on gb_stop / gb_get_stats must not see the engine.
        std::lock_guard<std::mutex> lock(gMutex);
        HWND hwnd = engine.hwnd;
        engine.hwnd = nullptr;
        if (hwnd && IsWindow(hwnd)) DestroyWindow(hwnd);
    }
    engine.pendingFrame = Frame{};
    engine.inputViews.clear();
    engine.overlayCard.Reset(); engine.overlayStroke.Reset(); engine.overlayTile.Reset();
    engine.overlayPrimary.Reset(); engine.overlaySecondary.Reset(); engine.overlayAccent.Reset();
    engine.overlayGood.Reset(); engine.overlayWarn.Reset(); engine.overlayBad.Reset();
    engine.overlayCaption.Reset(); engine.overlayBody.Reset(); engine.overlayTitle.Reset();
    if (engine.d2d) engine.d2d->SetTarget(nullptr);
    engine.d2dTarget.Reset();
    engine.d2d.Reset();
    engine.outputView.Reset();
    engine.processor.Reset();
    engine.processorEnum.Reset();
    engine.decoder.Reset();
    engine.deviceManager.Reset();
    engine.gpuDoneQuery.Reset();
    engine.swapChain.Reset();
    engine.videoContext1.Reset();
    engine.videoContext.Reset();
    engine.videoDevice.Reset();
    engine.context.Reset();
    engine.device.Reset();
    if (engine.frameLatencyWaitable) CloseHandle(engine.frameLatencyWaitable);
    if (engine.frameEvent) CloseHandle(engine.frameEvent);
    timeEndPeriod(1);
    MFShutdown();
    if (SUCCEEDED(comInit)) CoUninitialize();
    if (previousDpi) SetThreadDpiAwarenessContext(previousDpi);
    {
        std::lock_guard<std::mutex> lock(gMutex);
        if (engine.log) fclose(engine.log);
        engine.log = nullptr;
        g = nullptr;
    }
    // Messages still queued for the destroyed window (WM_QUIT included) must not leak into the
    // caller's next stream.
    MSG leftover;
    while (PeekMessageW(&leftover, nullptr, 0, 0, PM_REMOVE)) {}
    return result;
}
