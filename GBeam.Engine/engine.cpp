// GBeam streaming engine.
//
// Receives a stream from a Sunshine/Apollo/Vibepollo host with moonlight-common-c, decodes it on
// the GPU with the decoders that ship with Windows (Media Foundation), and shows it through the
// Direct3D 11 video processor in its own borderless window.
//
// Threads:
//   stream thread  - the caller of gb_run(): window, message loop, input, one-second statistics
//   connect thread - runs the blocking LiStartConnection(), and after a cut asks the host to resume, so the
//                    window always answers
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
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <Limelight.h>
#include <opus_multistream.h>
#include "engine.h"
#include "input_state.h"
#include "stream_logic.h"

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
const UINT kMessageConnected = WM_APP + 1;      // LiStartConnection() came back
const UINT kMessageTerminated = WM_APP + 3;     // the connection ended by itself; wParam is the protocol's code
const UINT kMessageToggleCapture = WM_APP + 2;  // the Z shortcut, asked for from inside the keyboard hook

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

// The sound output of this PC, as AudioPipe sees it.
struct WasapiOutput final : gbeam::AudioDevice {
    ComPtr<IAudioClient> client;
    ComPtr<IAudioRenderClient> render;
    int channels = 0, sampleRate = 0;
    UINT32 bufferFrames = 0;
    HRESULT lastOpenError = S_OK;

    bool Open() override;
    void Close() override;
    bool Queued(uint32_t& frames) override;
    uint32_t Capacity() override { return bufferFrames; }
    bool Write(const int16_t* pcm, uint32_t frames) override;
};

struct EngineCapture final : gbeam::CapturePlatform {
    HHOOK hook = nullptr;

    bool InstallKeyboardHook() override;
    void RemoveKeyboardHook() override;
    void HoldCursor(bool hold) override;
    void KeepDisplayOn(bool on) override;
    bool KeyIsDown(uint32_t vk) override;
};

struct EngineInput final : gbeam::InputSink {
    void Key(uint32_t vk, bool down, uint8_t flags) override;
    void Button(int button, bool down) override;
};

struct Engine {
    GbStartParams params{};
    HWND hwnd = nullptr;
    EngineCapture capturePlatform;
    EngineInput inputSink;
    gbeam::CaptureSession capture{capturePlatform, inputSink};  // stream thread only
    gbeam::ShortcutKeys shortcuts;                              // stream thread only
    FILE* log = nullptr;
    std::mutex logMutex;
    std::atomic<bool> running{false};
    std::atomic<bool> streaming{false};
    std::atomic<bool> overlayVisible{false};
    std::atomic<int> connectionPoor{0};
    std::atomic<int> terminationError{0};
    std::atomic<int> fatalError{0};  // GB_ERROR_*: why this side ended the stream
    std::atomic<gbeam::Notice> notice{gbeam::Notice::None};
    std::atomic<bool> redraw{false};      // something over the picture changed: draw the last frame again
    std::atomic<uint64_t> lastDataMs{0};  // when the host last sent picture or sound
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
    UINT outWidth = 0, outHeight = 0;  // the swap chain's size; the render thread's once it runs
    gbeam::OutputSize windowSize;
    HRESULT lastRenderError = S_OK;    // render thread: a failure that repeats is logged once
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
    ComPtr<IDWriteTextFormat> overlayCaption, overlayBody, overlayTitle, noticeTitle, noticeBody, noticeButton;
    float overlayScale = 1;

    // Video decoder
    ComPtr<IMFDXGIDeviceManager> deviceManager;
    ComPtr<IMFTransform> decoder;
    std::wstring decoderName;
    int videoFormat = 0, videoWidth = 0, videoHeight = 0, videoFps = 0;
    std::thread decodeThread, renderThread, gamepadThread;
    std::atomic<bool> padsRunning{false};
    std::atomic<bool> newDecoder{false};         // the render thread still holds the pictures of the old one
    std::atomic<int> connectionFrames{0};        // received on this connection

    // The link to the host. Stream thread only, except what the connect thread uses while it runs.
    gbeam::LinkPolicy link{false};
    std::unique_ptr<gbeam::Connector> connector;
    bool connectAnswered = false;                // the window got kMessageConnected
    bool everConnected = false, recapture = false;
    std::optional<int> earlyTermination;         // came before the window knew it was connected
    gbeam::EndedBy endedBy = gbeam::EndedBy::Unknown;
    int reconnections = 0;
    SERVER_INFORMATION server{};
    STREAM_CONFIGURATION config{};
    CONNECTION_LISTENER_CALLBACKS listener{};
    DECODER_RENDERER_CALLBACKS video{};
    AUDIO_RENDERER_CALLBACKS audioCallbacks{};
    GbSession session{};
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
    WasapiOutput audioOutput;
    gbeam::AudioPipe audio{audioOutput, 48000 * 40 / 1000};  // with more than 40 ms waiting, packets are dropped
    ComPtr<IMMDeviceEnumerator> audioDevices;
    ComPtr<IMMNotificationClient> audioWatcher;
    OpusMSDecoder* opus = nullptr;
    int audioChannels = 0, audioSamplesPerFrame = 0;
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
    std::unique_ptr<gbeam::RecordingWriter> recording;
    std::atomic<float> lastRttMs{0}, audioQueuedMs{0};
    uint64_t firstArrivalUs = 0;
};

// The same numbers are checked on the C# side (EngineContractTests).
static_assert(sizeof(GbStartParams) == 168 && sizeof(GbSession) == 276);

Engine* g = nullptr;
std::mutex gMutex;  // guards the g pointer for gb_stop / gb_get_stats from other threads
int gStopRequested = 0;  // under gMutex: the GB_END_* of a gb_stop() since gb_prepare(), even with no engine yet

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

// Closes the window, which ends the stream, and says who asked. Any thread; the first to arrive counts.
void RequestEnd(gbeam::EndedBy by) { PostMessageW(g->hwnd, WM_CLOSE, (WPARAM)by, 0); }

// Stream thread.
void NoteEnd(gbeam::EndedBy by) {
    g->link.End();
    if (g->endedBy != gbeam::EndedBy::Unknown) return;
    g->endedBy = by;
    Log("Stream ended by: %s", gbeam::EndedByName(by));
}

// Ends the stream for a reason of our own. Any thread; the first reason stays.
void EndStream(int reason, const char* why) {
    int none = 0;
    if (!g->fatalError.compare_exchange_strong(none, reason)) return;
    Log("Ending the stream: %s", why);
    RequestEnd(gbeam::EndedBy::Error);
}

// Draws the last picture again, for a change that cannot wait for a new frame: a still desktop or a cut
// connection sends none.
void RequestRedraw() {
    g->redraw = true;
    if (g->frameEvent) SetEvent(g->frameEvent);
}

const wchar_t* Text(GbText id) {
    const wchar_t* text = g->params.texts ? g->params.texts[id] : nullptr;
    return text ? text : L"";
}

// True (and the stream is ending) when a failed call means the graphics device is gone. Nothing
// drawn or decoded after that can work, so going on would leave a frozen picture.
bool EndIfDeviceLost(HRESULT hr) {
    HRESULT reason = g->device ? g->device->GetDeviceRemovedReason() : S_OK;
    if (!gbeam::IsDeviceLost(hr, reason)) return false;
    char why[96];
    snprintf(why, sizeof(why), "the graphics device was lost (0x%08lx, reason 0x%08lx)", hr, reason);
    EndStream(GB_ERROR_GPU_LOST, why);
    return true;
}

// ---------------------------------------------------------------------------------------------
// Direct3D
// ---------------------------------------------------------------------------------------------

// The part of the overlay that belongs to one size of the back buffer: its target and its fonts.
bool CreateOverlayTarget() {
    ComPtr<IDXGISurface> surface;
    if (FAILED(g->swapChain->GetBuffer(0, IID_PPV_ARGS(&surface)))) return false;
    D2D1_BITMAP_PROPERTIES1 properties = D2D1::BitmapProperties1(
        D2D1_BITMAP_OPTIONS_TARGET | D2D1_BITMAP_OPTIONS_CANNOT_DRAW,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE), 96.0f, 96.0f);
    if (FAILED(g->d2d->CreateBitmapFromDxgiSurface(surface.Get(), &properties, &g->d2dTarget))) return false;
    g->d2d->SetTarget(g->d2dTarget.Get());

    ComPtr<IDWriteFactory> dwrite;
    if (FAILED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory), &dwrite))) return true;
    // Sizes follow the WinUI type ramp (caption 12, body 14, subtitle 20), scaled to the output.
    g->overlayScale = gbeam::OverlayScale(g->outHeight);
    auto format = [&](const wchar_t* family, DWRITE_FONT_WEIGHT weight, float size, ComPtr<IDWriteTextFormat>& out) {
        out.Reset();
        dwrite->CreateTextFormat(family, nullptr, weight, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                                 size * g->overlayScale, L"en-us", &out);
        if (out) out->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
    };
    format(L"Segoe UI Variable Small", DWRITE_FONT_WEIGHT_NORMAL, 12, g->overlayCaption);
    format(L"Segoe UI Variable Text", DWRITE_FONT_WEIGHT_SEMI_BOLD, 14, g->overlayBody);
    format(L"Segoe UI Variable Display", DWRITE_FONT_WEIGHT_SEMI_BOLD, 20, g->overlayTitle);
    format(L"Segoe UI Variable Display", DWRITE_FONT_WEIGHT_SEMI_BOLD, 20, g->noticeTitle);
    format(L"Segoe UI Variable Text", DWRITE_FONT_WEIGHT_NORMAL, 14, g->noticeBody);
    format(L"Segoe UI Variable Text", DWRITE_FONT_WEIGHT_SEMI_BOLD, 14, g->noticeButton);
    for (auto* centred : {g->noticeTitle.Get(), g->noticeBody.Get(), g->noticeButton.Get()}) {
        if (centred) centred->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
    }
    if (g->noticeBody) g->noticeBody->SetWordWrapping(DWRITE_WORD_WRAPPING_WRAP);
    if (g->noticeButton) g->noticeButton->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    return true;
}

void InitOverlay() {
    ComPtr<ID2D1Factory1> factory;
    D2D1_FACTORY_OPTIONS options{};
    if (FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_MULTI_THREADED, __uuidof(ID2D1Factory1), &options, &factory))) return;
    ComPtr<IDXGIDevice> dxgiDevice;
    ComPtr<ID2D1Device> d2dDevice;
    if (FAILED(g->device.As(&dxgiDevice)) || FAILED(factory->CreateDevice(dxgiDevice.Get(), &d2dDevice))) return;
    if (FAILED(d2dDevice->CreateDeviceContext(D2D1_DEVICE_CONTEXT_OPTIONS_NONE, &g->d2d))) return;

    if (!CreateOverlayTarget()) {
        g->d2d.Reset();
        return;
    }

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
}

UINT SwapChainFlags() {
    return DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT |
           (g->tearingSupported ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0);
}

// A device on the discrete GPU: it drives the display and it is the one with the video features.
HRESULT CreateDevice(ID3D11Device** device, ID3D11DeviceContext** context, std::wstring* name) {
    ComPtr<IDXGIFactory6> factory;
    HRESULT hr = CreateDXGIFactory1(IID_PPV_ARGS(&factory));
    if (FAILED(hr)) return hr;
    ComPtr<IDXGIAdapter1> adapter;
    factory->EnumAdapterByGpuPreference(0, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE, IID_PPV_ARGS(&adapter));
    if (adapter && name) {
        DXGI_ADAPTER_DESC1 desc{};
        adapter->GetDesc1(&desc);
        *name = desc.Description;
    }
    const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
    UINT flags = D3D11_CREATE_DEVICE_VIDEO_SUPPORT | D3D11_CREATE_DEVICE_BGRA_SUPPORT;
    return D3D11CreateDevice(adapter.Get(), adapter ? D3D_DRIVER_TYPE_UNKNOWN : D3D_DRIVER_TYPE_HARDWARE, nullptr, flags,
                             levels, ARRAYSIZE(levels), D3D11_SDK_VERSION, device, nullptr, context);
}

bool InitDirect3D() {
    ComPtr<IDXGIFactory6> factory;
    HRESULT hr = CreateDXGIFactory1(IID_PPV_ARGS(&factory));
    if (FAILED(hr)) { Log("CreateDXGIFactory1 failed 0x%08lx", hr); return false; }

    hr = CreateDevice(&g->device, &g->context, &g->adapterName);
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
    desc.Flags = SwapChainFlags();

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

HRESULT EnsureProcessor(ID3D11Texture2D* texture) {
    D3D11_TEXTURE2D_DESC textureDesc{};
    texture->GetDesc(&textureDesc);
    if (g->processor && g->processorInWidth == textureDesc.Width && g->processorInHeight == textureDesc.Height) return S_OK;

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
    if (FAILED(hr)) return hr;

    // With a flip-model swap chain, buffer 0 is always the current back buffer.
    ComPtr<ID3D11Texture2D> backBuffer;
    hr = g->swapChain->GetBuffer(0, IID_PPV_ARGS(&backBuffer));
    if (FAILED(hr)) return hr;
    D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC outputDesc{};
    outputDesc.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
    hr = g->videoDevice->CreateVideoProcessorOutputView(backBuffer.Get(), g->processorEnum.Get(), &outputDesc, &g->outputView);
    if (FAILED(hr)) return hr;

    ID3D11VideoProcessor* vp = g->processor.Get();
    g->videoContext->VideoProcessorSetStreamFrameFormat(vp, 0, D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE);
    g->videoContext->VideoProcessorSetStreamOutputRate(vp, 0, D3D11_VIDEO_PROCESSOR_OUTPUT_RATE_NORMAL, TRUE, nullptr);
    g->videoContext->VideoProcessorSetStreamAutoProcessingMode(vp, 0, FALSE);

    // The decoder texture is padded to the codec's block size; show only the real picture.
    RECT source{0, 0, g->videoWidth, g->videoHeight};
    g->videoContext->VideoProcessorSetStreamSourceRect(vp, 0, TRUE, &source);

    // Keep the aspect ratio, centred.
    gbeam::PictureRect fit = gbeam::FitPicture(g->videoWidth, g->videoHeight, (int)g->outWidth, (int)g->outHeight);
    RECT dest{fit.left, fit.top, fit.left + fit.width, fit.top + fit.height};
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
    Log("Video processor: decoder surface %ux%u, picture %dx%d -> %dx%d on %ux%u", textureDesc.Width, textureDesc.Height,
        g->videoWidth, g->videoHeight, fit.width, fit.height, g->outWidth, g->outHeight);
    ApplySuperResolution();
    return S_OK;
}

HRESULT GetInputView(const Frame& frame, ID3D11VideoProcessorInputView** out) {
    for (auto& entry : g->inputViews) {
        if (entry.texture == frame.texture.Get() && entry.index == frame.index) {
            *out = entry.view.Get();
            return S_OK;
        }
    }
    D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC desc{};
    desc.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
    desc.Texture2D.ArraySlice = frame.index;
    ComPtr<ID3D11VideoProcessorInputView> view;
    HRESULT hr = g->videoDevice->CreateVideoProcessorInputView(frame.texture.Get(), g->processorEnum.Get(), &desc, &view);
    if (FAILED(hr)) return hr;
    if (g->inputViews.size() > 64) g->inputViews.clear();
    g->inputViews.push_back({frame.texture.Get(), frame.index, view});
    *out = view.Get();
    return S_OK;
}

// Draws a decoded picture on the back buffer.
HRESULT DrawPicture(const Frame& frame) {
    HRESULT hr = EnsureProcessor(frame.texture.Get());
    if (FAILED(hr)) return hr;
    D3D11_VIDEO_PROCESSOR_STREAM stream{};
    stream.Enable = TRUE;
    hr = GetInputView(frame, &stream.pInputSurface);
    if (FAILED(hr)) return hr;
    return g->videoContext->VideoProcessorBlt(g->processor.Get(), g->outputView.Get(), 0, 1, &stream);
}

HRESULT PresentPicture() {
    bool vsync = g->params.presentMode == 1;
    bool tear = !vsync && g->tearingSupported;
    return g->swapChain->Present(vsync ? 1 : 0, tear ? DXGI_PRESENT_ALLOW_TEARING : 0);
}

// Gives the swap chain the window's current size, so the picture keeps its proportions instead of
// being stretched. S_FALSE when there was nothing to do. Render thread, between two frames.
HRESULT FollowWindowSize() {
    auto size = g->windowSize.ChangedFrom({g->outWidth, g->outHeight});
    if (!size) return S_FALSE;

    // ResizeBuffers refuses while anything still refers to the old back buffer.
    g->outputView.Reset();
    g->processor.Reset();
    g->processorEnum.Reset();
    g->inputViews.clear();
    if (g->d2d) g->d2d->SetTarget(nullptr);
    g->d2dTarget.Reset();
    g->context->Flush();
    HRESULT hr = g->swapChain->ResizeBuffers(0, size->width, size->height, DXGI_FORMAT_UNKNOWN, SwapChainFlags());
    if (FAILED(hr)) return hr;
    g->outWidth = size->width;
    g->outHeight = size->height;
    if (g->d2d && !CreateOverlayTarget()) g->d2d.Reset();
    return S_OK;
}

// True when the render thread has to stop. A failure that repeats on every frame is logged once.
bool RenderFailed(const char* what, HRESULT hr) {
    if (hr != g->lastRenderError) Log("%s failed 0x%08lx", what, hr);
    g->lastRenderError = hr;
    return EndIfDeviceLost(hr);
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
    const float tileW = 134 * k, tileH = 54 * k, headerH = 30 * k;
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
    set(0, Text(GB_TEXT_FPS), slow ? g->overlayWarn.Get() : normal, L"%.0f / %.0f", s.incomingFps, (double)s.fps);
    set(1, Text(GB_TEXT_HOST), normal, L"%.1f ms", s.hostMs);
    set(2, Text(GB_TEXT_NETWORK), s.rttMs > 20 ? g->overlayWarn.Get() : normal, L"%.0f ms", s.rttMs);
    set(3, Text(GB_TEXT_BITRATE), normal, L"%.1f Mbps", s.bitrateMbps);
    set(4, Text(GB_TEXT_DECODING), s.decodeMs > frameMs / 2 ? g->overlayWarn.Get() : normal, L"%.1f ms", s.decodeMs);
    set(5, Text(GB_TEXT_SHOWING), s.renderMs > frameMs / 2 ? g->overlayWarn.Get() : normal, L"%.1f ms", s.renderMs);
    set(6, Text(GB_TEXT_PACING), s.arrivalJitterMs > frameMs / 2 ? g->overlayWarn.Get() : normal, L"\u00B1%.1f ms", s.arrivalJitterMs);
    set(7, Text(GB_TEXT_LOST_FRAMES), s.framesLostNetwork > 0 ? g->overlayBad.Get() : normal, L"%.0f", (double)s.framesLostNetwork);

    wchar_t title[96];
    swprintf(title, ARRAYSIZE(title), L"%d \u00D7 %d  \u00B7  %hs%ls", s.width, s.height, CodecName(g->videoFormat),
             g->params.vsr ? L"  \u00B7  VSR" : L"");
    ID2D1SolidColorBrush* state = s.connectionPoor ? g->overlayBad.Get() : slow ? g->overlayWarn.Get() : g->overlayGood.Get();
    const wchar_t* stateText = Text(s.connectionPoor ? GB_TEXT_POOR : slow ? GB_TEXT_BELOW_TARGET : GB_TEXT_STEADY);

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

// A pill at the top for a bad connection; for a cut one, a card in the middle with the picture darkened.
void DrawNotice(gbeam::Notice notice) {
    if (notice == gbeam::Notice::None || !g->d2d || !g->overlayCaption || !g->noticeTitle || !g->noticeBody || !g->noticeButton) return;
    const float k = g->overlayScale;
    auto text = [](const wchar_t* words, IDWriteTextFormat* format, const D2D1_RECT_F& box, ID2D1SolidColorBrush* brush) {
        g->d2d->DrawText(words, (UINT32)wcslen(words), format, box, brush);
    };
    auto rect = [](const gbeam::NoticeCard::Box& box) { return D2D1::RectF(box.left, box.top, box.right, box.bottom); };

    g->d2d->BeginDraw();
    g->d2d->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
    if (notice == gbeam::Notice::Poor || notice == gbeam::Notice::NoSignal) {
        const float width = 220 * k, height = 32 * k, left = (g->outWidth - width) / 2;
        const float top = g->overlayVisible ? g->outHeight - height - 16 * k : 16 * k;  // the statistics have the top
        D2D1_RECT_F pill = D2D1::RectF(left, top, left + width, top + height);
        g->d2d->FillRoundedRectangle(D2D1::RoundedRect(pill, height / 2, height / 2), g->overlayCard.Get());
        g->d2d->DrawRoundedRectangle(D2D1::RoundedRect(pill, height / 2, height / 2), g->overlayStroke.Get(), 1 * k);
        ID2D1SolidColorBrush* dot = notice == gbeam::Notice::Poor ? g->overlayWarn.Get() : g->overlayBad.Get();
        g->d2d->FillEllipse(D2D1::Ellipse(D2D1::Point2F(left + 18 * k, top + height / 2), 4 * k, 4 * k), dot);
        text(Text(notice == gbeam::Notice::Poor ? GB_TEXT_POOR : GB_TEXT_NO_SIGNAL), g->noticeButton.Get(),
             D2D1::RectF(left + 26 * k, top, left + width - 10 * k, top + height), g->overlayPrimary.Get());
    } else {
        const bool lost = notice == gbeam::Notice::Lost;
        const gbeam::NoticeCard layout = gbeam::LayOutNotice(g->outWidth, g->outHeight, lost);
        ComPtr<ID2D1SolidColorBrush> shade;
        if (SUCCEEDED(g->d2d->CreateSolidColorBrush(D2D1::ColorF(0x000000, 0.45f), &shade)))
            g->d2d->FillRectangle(D2D1::RectF(0, 0, (float)g->outWidth, (float)g->outHeight), shade.Get());
        D2D1_ROUNDED_RECT card = D2D1::RoundedRect(rect(layout.card), 8 * k, 8 * k);
        g->d2d->FillRoundedRectangle(card, g->overlayCard.Get());
        g->d2d->DrawRoundedRectangle(card, g->overlayStroke.Get(), 1 * k);
        text(Text(lost ? GB_TEXT_CUT : GB_TEXT_RECONNECTING), g->noticeTitle.Get(), rect(layout.title), g->overlayPrimary.Get());
        text(Text(lost ? GB_TEXT_CUT_BODY : GB_TEXT_RECONNECTING_BODY), g->noticeBody.Get(), rect(layout.body), g->overlaySecondary.Get());
        if (lost) {
            ComPtr<ID2D1SolidColorBrush> onAccent;
            g->d2d->CreateSolidColorBrush(D2D1::ColorF(0x000000), &onAccent);
            g->d2d->FillRoundedRectangle(D2D1::RoundedRect(rect(layout.retry), 4 * k, 4 * k), g->overlayAccent.Get());
            if (onAccent) text(Text(GB_TEXT_RETRY), g->noticeButton.Get(), rect(layout.retry), onAccent.Get());
            g->d2d->FillRoundedRectangle(D2D1::RoundedRect(rect(layout.end), 4 * k, 4 * k), g->overlayTile.Get());
            g->d2d->DrawRoundedRectangle(D2D1::RoundedRect(rect(layout.end), 4 * k, 4 * k), g->overlayStroke.Get(), 1 * k);
            text(Text(GB_TEXT_END), g->noticeButton.Get(), rect(layout.end), g->overlayPrimary.Get());
        }
    }
    g->d2d->EndDraw();
}

// What goes over the picture, statistics and notice.
void DrawOver() {
    gbeam::Notice notice = g->notice;
    bool cut = notice == gbeam::Notice::Reconnecting || notice == gbeam::Notice::Lost;
    if (g->overlayVisible && !cut) DrawOverlay();
    DrawNotice(notice);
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
        bool signalled = WaitForSingleObject(g->frameEvent, 50) == WAIT_OBJECT_0;
        HRESULT resized = FollowWindowSize();
        if (FAILED(resized)) {
            if (RenderFailed("Resizing the picture", resized)) break;
            continue;
        }
        if (g->newDecoder.exchange(false)) g->inputViews.clear();
        bool redraw = g->redraw.exchange(false) || resized == S_OK;
        {
            std::lock_guard<std::mutex> lock(g->frameMutex);
            if (g->hasPendingFrame) redraw = false;  // it is about to be drawn, with everything that goes over it
        }
        if (redraw && !previous.texture && g->d2d && g->notice != gbeam::Notice::None) {
            // Connected, but no picture has come yet: the notice goes over black.
            g->d2d->BeginDraw();
            g->d2d->Clear(D2D1::ColorF(0x000000));
            g->d2d->EndDraw();
            DrawNotice(g->notice);
            HRESULT shown = PresentPicture();
            if (FAILED(shown) && RenderFailed("Present", shown)) break;
        }
        if (redraw && previous.texture) {
            // Nothing new to show, so the last frame is drawn again: at the new size, with the new notice.
            if (vsync && g->frameLatencyWaitable) WaitForSingleObject(g->frameLatencyWaitable, 100);
            HRESULT again = DrawPicture(previous);
            if (SUCCEEDED(again)) DrawOver();
            if (SUCCEEDED(again)) again = PresentPicture();
            if (FAILED(again) && RenderFailed("Redrawing the picture", again)) break;
        }
        if (!signalled) continue;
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
        HRESULT hr = DrawPicture(frame);
        if (FAILED(hr)) {
            if (RenderFailed("Drawing the picture", hr)) break;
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

        DrawOver();
        if (!g->dumped && g->params.dumpPrefix && !Interactive() && g->firstPresentUs &&
            blitStartUs - g->firstPresentUs >= (uint64_t)g->params.dumpAfterSec * 1000000) {
            g->dumped = true;
            DumpBackBuffer();
        }

        hr = PresentPicture();
        uint64_t presentedUs = LiGetMicroseconds();
        if (FAILED(hr)) {
            if (RenderFailed("Present", hr)) break;
            continue;
        }
        g->lastRenderError = S_OK;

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
        if (g->recording) {
            // One line per presented frame, from the very first one, so a stutter can be traced to the part
            // that caused it (host, network, queue, decoder or presentation).
            char line[256];
            int length = snprintf(line, sizeof(line), "%.4f,%d,%.3f,%.1f,%.3f,%.3f,%.3f,%.3f,%.3f,%d,%d,%d,%d,%.0f,%.1f\n",
                                  (frame.enqueueUs - g->firstArrivalUs) / 1e6, frame.frameNumber, frame.arrivalMs, frame.hostMs, networkMs,
                                  (frame.decodeStartUs - frame.enqueueUs) / 1000.0f, decodeMs, renderMs, totalMs, frame.bytes, frame.pending,
                                  frame.lostBefore, frame.keyFrame ? 1 : 0, g->lastRttMs.load(), g->audioQueuedMs.load());
            if (length > 0 && length < (int)sizeof(line)) g->recording->Add({line, (size_t)length});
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

// Sets up one of the installed decoders; false when it cannot decode this stream on the GPU.
bool SetUpDecoder(REFGUID subtype) {
    ComPtr<IMFAttributes> attributes;
    if (SUCCEEDED(g->decoder->GetAttributes(&attributes))) {
        attributes->SetUINT32(kLowLatencyMode, TRUE);
        UINT32 d3dAware = 0;
        attributes->GetUINT32(MF_SA_D3D11_AWARE, &d3dAware);
        if (!d3dAware) { Log("Decoder '%s' cannot decode on the GPU", Narrow(g->decoderName).c_str()); return false; }
    }
    HRESULT hr = g->decoder->ProcessMessage(MFT_MESSAGE_SET_D3D_MANAGER, (ULONG_PTR)g->deviceManager.Get());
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

// The decoders Windows has for a codec, best first. The caller owns every reference.
std::vector<ComPtr<IMFActivate>> FindDecoders(REFGUID subtype) {
    MFT_REGISTER_TYPE_INFO inputInfo{MFMediaType_Video, subtype};
    IMFActivate** activates = nullptr;
    UINT32 count = 0;
    std::vector<ComPtr<IMFActivate>> found;
    if (FAILED(MFTEnumEx(MFT_CATEGORY_VIDEO_DECODER, MFT_ENUM_FLAG_SYNCMFT | MFT_ENUM_FLAG_SORTANDFILTER, &inputInfo, nullptr,
                         &activates, &count))) return found;
    for (UINT32 i = 0; i < count; i++) {
        found.emplace_back();
        found.back().Attach(activates[i]);
    }
    CoTaskMemFree(activates);
    return found;
}

bool CreateDecoder() {
    GUID subtype = MFVideoFormat_H264;
    if (g->videoFormat & VIDEO_FORMAT_MASK_H265) subtype = MFVideoFormat_HEVC;
    if (g->videoFormat & VIDEO_FORMAT_MASK_AV1) subtype = MFVideoFormat_AV1;

    auto candidates = FindDecoders(subtype);
    if (candidates.empty()) Log("Windows has no %s decoder installed", CodecName(g->videoFormat));
    for (auto& candidate : candidates) {
        if (FAILED(candidate->ActivateObject(IID_PPV_ARGS(&g->decoder)))) continue;
        g->decoderName.clear();
        WCHAR* name = nullptr;
        UINT32 length = 0;
        if (SUCCEEDED(candidate->GetAllocatedString(MFT_FRIENDLY_NAME_Attribute, &name, &length))) {
            g->decoderName = name;
            CoTaskMemFree(name);
        }
        if (SetUpDecoder(subtype)) return true;
        g->decoder.Reset();
        candidate->ShutdownObject();
    }
    return false;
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

// The Media Foundation decoder with one compressed frame, as gbeam::DecodeOne drives it.
struct MftDecoder {
    IMFSample* input;
    const Frame& meta;

    gbeam::Feed Feed() {
        HRESULT hr = g->decoder->ProcessInput(0, input, 0);
        if (hr == MF_E_NOTACCEPTING) return gbeam::Feed::Full;
        if (SUCCEEDED(hr)) return gbeam::Feed::Taken;
        Log("ProcessInput failed 0x%08lx on frame %d", hr, meta.frameNumber);
        EndIfDeviceLost(hr);
        return gbeam::Feed::Failed;
    }

    bool SelectOutput() {
        if (SelectDecoderOutputType()) return true;
        Log("Decoder changed its output to a type we cannot use");
        return false;
    }

    gbeam::Drain Next() {
        MFT_OUTPUT_DATA_BUFFER output{};
        DWORD status = 0;
        HRESULT hr = g->decoder->ProcessOutput(0, 1, &output, &status);
        if (output.pEvents) output.pEvents->Release();
        ComPtr<IMFSample> sample;
        sample.Attach(output.pSample);

        if (hr == MF_E_TRANSFORM_NEED_MORE_INPUT) return gbeam::Drain::NeedsInput;
        if (hr == MF_E_TRANSFORM_STREAM_CHANGE) return gbeam::Drain::FormatChanged;
        if (FAILED(hr) || !sample) {
            Log("ProcessOutput failed 0x%08lx", hr);
            EndIfDeviceLost(hr);
            return gbeam::Drain::Failed;
        }

        ComPtr<IMFMediaBuffer> buffer;
        ComPtr<IMFDXGIBuffer> dxgiBuffer;
        Frame frame = meta;
        if (FAILED(sample->GetBufferByIndex(0, &buffer)) || FAILED(buffer.As(&dxgiBuffer)) ||
            FAILED(dxgiBuffer->GetResource(IID_PPV_ARGS(&frame.texture))) ||
            FAILED(dxgiBuffer->GetSubresourceIndex(&frame.index))) {
            Log("Decoder returned a frame that is not on the GPU");
            return gbeam::Drain::Failed;
        }
        frame.sample = sample;
        frame.decodeEndUs = LiGetMicroseconds();
        g->framesDecoded++;
        PublishFrame(std::move(frame));
        return gbeam::Drain::Frame;
    }
};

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

    // The host sends key frames only when asked, so a failure anywhere has to reach it.
    MftDecoder decoder{sample.Get(), meta};
    if (gbeam::DecodeOne(decoder)) return DR_OK;
    g->decodeErrors++;
    return DR_NEED_IDR;
}

void DecodeLoop() {
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
    while (g->decoderRunning) {
        VIDEO_FRAME_HANDLE handle = nullptr;
        PDECODE_UNIT unit = nullptr;
        if (!LiWaitForNextVideoFrame(&handle, &unit)) continue;
        g->framesReceived++;
        g->connectionFrames++;
        g->lastDataMs = GetTickCount64();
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
    g->newDecoder = true;
    if (CreateDecoder()) return 0;
    EndStream(GB_ERROR_NO_DECODER, "this PC cannot decode the video format");
    return -1;
}

void VideoStart() {
    // Frame numbers start again on every connection, and the time without one is not a frame interval.
    g->lastFrameNumber = 0;
    g->lastArrivalUs = 0;
    g->connectionFrames = 0;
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

// Windows calls this from a thread of its own when devices come and go.
class AudioDeviceWatcher final : public IMMNotificationClient {
public:
    explicit AudioDeviceWatcher(gbeam::AudioPipe& pipe) : pipe_(pipe) {}

    ULONG STDMETHODCALLTYPE AddRef() override { return ++references_; }
    ULONG STDMETHODCALLTYPE Release() override {
        ULONG left = --references_;
        if (left == 0) delete this;
        return left;
    }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID id, void** out) override {
        if (!out) return E_POINTER;
        *out = id == __uuidof(IUnknown) || id == __uuidof(IMMNotificationClient) ? static_cast<IMMNotificationClient*>(this) : nullptr;
        if (!*out) return E_NOINTERFACE;
        AddRef();
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE OnDefaultDeviceChanged(EDataFlow flow, ERole role, LPCWSTR) override {
        if (flow == eRender && role == eConsole) pipe_.DeviceChanged();
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE OnDeviceAdded(LPCWSTR) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE OnDeviceRemoved(LPCWSTR) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE OnDeviceStateChanged(LPCWSTR, DWORD) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE OnPropertyValueChanged(LPCWSTR, const PROPERTYKEY) override { return S_OK; }

private:
    gbeam::AudioPipe& pipe_;
    std::atomic<ULONG> references_{0};
};

// Opens and starts the default output. Runs on the library's threads, which have no COM of their own.
bool WasapiOutput::Open() {
    HRESULT comInit = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    ComPtr<IMMDevice> device;
    HRESULT hr = g->audioDevices ? g->audioDevices->GetDefaultAudioEndpoint(eRender, eConsole, &device) : E_NOINTERFACE;
    if (SUCCEEDED(hr)) hr = device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, &client);
    if (SUCCEEDED(hr)) {
        WAVEFORMATEXTENSIBLE format{};
        format.Format.wFormatTag = WAVE_FORMAT_EXTENSIBLE;
        format.Format.nChannels = (WORD)channels;
        format.Format.nSamplesPerSec = sampleRate;
        format.Format.wBitsPerSample = 16;
        format.Format.nBlockAlign = (WORD)(channels * 2);
        format.Format.nAvgBytesPerSec = format.Format.nSamplesPerSec * format.Format.nBlockAlign;
        format.Format.cbSize = sizeof(format) - sizeof(WAVEFORMATEX);
        format.Samples.wValidBitsPerSample = 16;
        format.dwChannelMask = channels == 8 ? 0x63F : channels == 6 ? 0x3F : 0x3;
        format.SubFormat = KSDATAFORMAT_SUBTYPE_PCM;
        // 60 ms of room; we keep far less than that queued (see AudioPipe).
        hr = client->Initialize(AUDCLNT_SHAREMODE_SHARED,
                                AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY, 600000, 0,
                                &format.Format, nullptr);
    }
    if (SUCCEEDED(hr)) hr = client->GetBufferSize(&bufferFrames);
    if (SUCCEEDED(hr)) hr = client->GetService(IID_PPV_ARGS(&render));
    if (SUCCEEDED(hr)) hr = client->Start();
    if (SUCCEEDED(comInit)) CoUninitialize();
    if (FAILED(hr)) {
        render.Reset();
        client.Reset();
        if (hr != lastOpenError) Log("Audio output failed 0x%08lx; no sound until a device works", hr);
    } else {
        Log("Audio output open: %d channels at %d Hz", channels, sampleRate);
    }
    lastOpenError = hr;
    return SUCCEEDED(hr);
}

void WasapiOutput::Close() {
    if (client) client->Stop();
    render.Reset();
    client.Reset();
}

bool WasapiOutput::Queued(uint32_t& frames) {
    HRESULT hr = client->GetCurrentPadding(&frames);
    if (FAILED(hr)) Log("Audio output lost 0x%08lx; opening it again", hr);
    return SUCCEEDED(hr);
}

bool WasapiOutput::Write(const int16_t* pcm, uint32_t frames) {
    BYTE* out = nullptr;
    HRESULT hr = render->GetBuffer(frames, &out);
    if (SUCCEEDED(hr)) {
        memcpy(out, pcm, (size_t)frames * channels * sizeof(int16_t));
        hr = render->ReleaseBuffer(frames, 0);
    }
    if (FAILED(hr)) Log("Audio output lost 0x%08lx; opening it again", hr);
    return SUCCEEDED(hr);
}

int AudioInit(int, const POPUS_MULTISTREAM_CONFIGURATION config, void*, int) {
    int error = 0;
    g->opus = opus_multistream_decoder_create(config->sampleRate, config->channelCount, config->streams,
                                              config->coupledStreams, config->mapping, &error);
    if (!g->opus) { Log("Opus decoder failed: %d", error); return -1; }
    g->audioChannels = config->channelCount;
    g->audioSamplesPerFrame = config->samplesPerFrame;
    g->audioPcm.resize((size_t)config->samplesPerFrame * config->channelCount);
    g->audioOutput.channels = config->channelCount;
    g->audioOutput.sampleRate = config->sampleRate;
    Log("Audio: %d channels at %d Hz, %d samples per packet", config->channelCount, config->sampleRate, config->samplesPerFrame);

    HRESULT hr = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&g->audioDevices));
    if (SUCCEEDED(hr)) {
        g->audioWatcher = new AudioDeviceWatcher(g->audio);
        hr = g->audioDevices->RegisterEndpointNotificationCallback(g->audioWatcher.Get());
        if (FAILED(hr)) g->audioWatcher.Reset();
    }
    if (FAILED(hr)) Log("Audio device changes will not be followed 0x%08lx", hr);
    g->audio.Ready(GetTickCount64());  // without sound the stream goes on, and the output is tried again
    return 0;
}

void AudioCleanup() {
    // Unregistering waits for a callback that is running, so none can reach the pipe after this.
    if (g->audioWatcher) g->audioDevices->UnregisterEndpointNotificationCallback(g->audioWatcher.Get());
    g->audioWatcher.Reset();
    g->audio.Close();
    g->audioDevices.Reset();
    if (g->opus) opus_multistream_decoder_destroy(g->opus);
    g->opus = nullptr;
}

void AudioDecodeAndPlay(char* data, int length) {
    if (!g->opus) return;
    if (data) g->lastDataMs = GetTickCount64();  // without data, the library reports a lost packet
    int samples = opus_multistream_decode(g->opus, (const unsigned char*)data, length, g->audioPcm.data(),
                                          g->audioSamplesPerFrame, 0);
    if (samples <= 0) return;
    g->audio.Play(g->audioPcm.data(), (uint32_t)samples, GetTickCount64());
    g->audioQueuedMs = g->audio.LastQueued() / 48.0f;
}

// ---------------------------------------------------------------------------------------------
// Gamepads (XInput)
// ---------------------------------------------------------------------------------------------

void GamepadLoop() {
    bool present[XUSER_MAX_COUNT]{};
    gbeam::PadTracker pads[XUSER_MAX_COUNT];
    uint16_t mask = 0;
    int tick = 0;
    const uint32_t buttons = A_FLAG | B_FLAG | X_FLAG | Y_FLAG | UP_FLAG | DOWN_FLAG | LEFT_FLAG | RIGHT_FLAG | LB_FLAG |
                             RB_FLAG | PLAY_FLAG | BACK_FLAG | LS_CLK_FLAG | RS_CLK_FLAG;
    auto send = [&](DWORD i, const gbeam::PadState& pad) {
        LiSendMultiControllerEvent((uint8_t)i, mask, pad.buttons, pad.leftTrigger, pad.rightTrigger, pad.leftX, pad.leftY,
                                   pad.rightX, pad.rightY);
    };
    while (g->padsRunning) {
        Sleep(2);
        tick++;
        for (DWORD i = 0; i < XUSER_MAX_COUNT; i++) {
            // Asking for a controller that is not there is slow; look for new ones once a second.
            if (!present[i] && tick % 500 != (int)i) continue;
            XINPUT_STATE state{};
            bool ok = XInputGetState(i, &state) == ERROR_SUCCESS;
            if (ok && !present[i]) {
                present[i] = true;
                mask |= (uint16_t)(1 << i);
                LiSendControllerArrivalEvent((uint8_t)i, mask, LI_CTYPE_XBOX, buttons, LI_CCAP_ANALOG_TRIGGERS | LI_CCAP_RUMBLE);
                pads[i].Connected();
                Log("Controller %lu connected", i);
            } else if (!ok && present[i]) {
                present[i] = false;
                mask &= (uint16_t)~(1 << i);
                LiSendMultiControllerEvent((uint8_t)i, mask, 0, 0, 0, 0, 0, 0, 0);
                Log("Controller %lu disconnected", i);
                continue;
            }
            if (!ok) continue;
            // XInput's button bits are the same as the protocol's.
            const XINPUT_GAMEPAD& pad = state.Gamepad;
            gbeam::PadState real{pad.wButtons & buttons, pad.bLeftTrigger, pad.bRightTrigger, pad.sThumbLX, pad.sThumbLY,
                                 pad.sThumbRX, pad.sThumbRY};
            if (auto next = pads[i].Next(real, GetForegroundWindow() == g->hwnd)) send(i, *next);
        }
    }
    for (DWORD i = 0; i < XUSER_MAX_COUNT; i++) {
        if (!present[i]) continue;
        if (auto next = pads[i].Next({}, false)) send(i, *next);  // nothing stays pressed on the host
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
    Log("Connection ended by itself (code %d)", errorCode);
    PostMessageW(g->hwnd, kMessageTerminated, (WPARAM)(INT_PTR)errorCode, 0);
}
void ConnectionStatusUpdate(int status) {
    g->connectionPoor = status == CONN_STATUS_OKAY ? 0 : 1;
    Log("Connection status: %s", status == CONN_STATUS_OKAY ? "okay" : "POOR");
}

// ---------------------------------------------------------------------------------------------
// Window and input
// ---------------------------------------------------------------------------------------------

LRESULT CALLBACK KeyboardHook(int code, WPARAM wParam, LPARAM lParam);

bool EngineCapture::InstallKeyboardHook() {
    hook = SetWindowsHookExW(WH_KEYBOARD_LL, KeyboardHook, GetModuleHandleW(nullptr), 0);
    if (!hook) Log("The keyboard hook could not be installed (error %lu)", GetLastError());
    return hook != nullptr;
}

void EngineCapture::RemoveKeyboardHook() {
    UnhookWindowsHookEx(hook);
    hook = nullptr;
}

void EngineCapture::HoldCursor(bool hold) {
    RECT rect{};
    if (hold && GetWindowRect(g->hwnd, &rect)) ClipCursor(&rect);
    else ClipCursor(nullptr);
    // Make Windows ask us for the cursor again so it hides or comes back right away.
    POINT point;
    if (GetCursorPos(&point)) SetCursorPos(point.x, point.y);
}

// Playing with a controller does not count as activity for Windows. The request belongs to the
// thread that makes it: always the stream thread, which also takes it back.
void EngineCapture::KeepDisplayOn(bool on) {
    SetThreadExecutionState(on ? ES_CONTINUOUS | ES_DISPLAY_REQUIRED | ES_SYSTEM_REQUIRED : ES_CONTINUOUS);
}

bool EngineCapture::KeyIsDown(uint32_t vk) { return GetAsyncKeyState((int)vk) < 0; }

void EngineInput::Key(uint32_t vk, bool down, uint8_t flags) {
    LiSendKeyboardEvent((short)(0x8000 | vk), down ? KEY_ACTION_DOWN : KEY_ACTION_UP, (char)flags);
}

void EngineInput::Button(int button, bool down) {
    LiSendMouseButtonEvent(down ? BUTTON_ACTION_PRESS : BUTTON_ACTION_RELEASE, button);
}

// Gives the keyboard and mouse to the host, or back to this PC. A measurement run never takes them.
void SetCaptured(bool captured, const char* why) {
    if (captured == g->capture.Captured()) return;
    if (!captured) g->capture.Release();
    else if (Interactive()) g->capture.Capture();
    if (captured == g->capture.Captured()) Log("Input %s (%s)", captured ? "captured" : "released", why);
}

// True when the key was one of our shortcuts, and nobody else should see it.
bool HandleShortcut(DWORD vk, bool down, uint8_t modifiers) {
    switch (g->shortcuts.Key(vk, down, modifiers)) {
    case gbeam::Shortcut::None: return false;
    case gbeam::Shortcut::Swallow: break;
    case gbeam::Shortcut::Quit: RequestEnd(gbeam::EndedBy::Shortcut); break;
    case gbeam::Shortcut::ToggleCapture: PostMessageW(g->hwnd, kMessageToggleCapture, 0, 0); break;  // not here: this may be the hook itself
    case gbeam::Shortcut::ToggleStats:
        g->overlayVisible = !g->overlayVisible;
        RequestRedraw();
        break;
    }
    return true;
}

// A low-level hook, so the Windows key, Alt+Tab and the like go to the host. It is installed only
// while captured; the rest of the time the shortcuts come through the window's own messages.
LRESULT CALLBACK KeyboardHook(int code, WPARAM wParam, LPARAM lParam) {
    const KBDLLHOOKSTRUCT* key = (const KBDLLHOOKSTRUCT*)lParam;
    if (code == HC_ACTION && g && g->capture.Captured() && !(key->flags & LLKHF_INJECTED) && GetForegroundWindow() == g->hwnd) {
        const DWORD kAltGrControl = 0x21D;  // the scan code of the left Ctrl that Windows adds before AltGr
        bool down = wParam == WM_KEYDOWN || wParam == WM_SYSKEYDOWN;
        if (HandleShortcut(key->vkCode, down, g->capture.Modifiers())) return 1;
        if (g->capture.Key(key->vkCode & 0xFF, down, (key->flags & LLKHF_EXTENDED) != 0, key->scanCode == kAltGrControl)) return 1;
    }
    return CallNextHookEx(nullptr, code, wParam, lParam);
}

// Puts over the picture what the user has to know now. Stream thread.
void UpdateNotice() {
    uint64_t now = GetTickCount64(), last = g->lastDataMs;
    gbeam::Notice notice = gbeam::NoticeFor(g->link.Current(), now > last ? now - last : 0, g->connectionPoor != 0);
    if (g->notice.exchange(notice) == notice) return;
    const char* names[] = {"none", "poor connection", "no signal", "reconnecting", "connection lost"};
    Log("Notice over the picture: %s", names[(int)notice]);
    RequestRedraw();
}

void UpdateLiveStats() {
    Window w;
    {
        std::lock_guard<std::mutex> lock(g->statsMutex);
        w = g->window;
        g->window = Window{};
    }
    GbLiveStats s{};
    s.state = g->link.Current() == gbeam::LinkPolicy::Phase::Reconnecting ? 3
            : g->link.Current() == gbeam::LinkPolicy::Phase::Lost         ? 4
            : g->streaming                                               ? 2
                                                                         : 1;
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

MONITORINFOEXW CurrentMonitor(HWND hwnd) {
    MONITORINFOEXW monitor{};
    monitor.cbSize = sizeof(monitor);
    GetMonitorInfoW(MonitorFromWindow(hwnd, MONITOR_DEFAULTTOPRIMARY), &monitor);
    return monitor;
}

// Ctrl+Alt+Del, the lock screen or a UAC prompt: the keys are released where the hook cannot see it.
void CALLBACK DesktopSwitched(HWINEVENTHOOK, DWORD, HWND, LONG, LONG, DWORD, DWORD) {
    if (g) SetCaptured(false, "another desktop");
}

void UseSession(const uint8_t* riKey, int32_t riKeyId, const char* url) {
    memcpy(g->config.remoteInputAesKey, riKey, 16);
    memset(g->config.remoteInputAesIv, 0, 16);
    for (int i = 0; i < 4; i++) g->config.remoteInputAesIv[i] = (char)((riKeyId >> (24 - 8 * i)) & 0xFF);
    g->server.rtspSessionUrl = url;
}

// Runs on the connect thread. After a cut, first lets go of the old connection and asks the host for a new
// session, all with the last picture still on the window.
int Connect(bool resume) {
    HRESULT com = CoInitializeEx(nullptr, COINIT_MULTITHREADED);  // the decoder and the sound are set up here
    int error = 0;
    if (resume) {
        LiStopConnection();
        g->session = GbSession{};
        error = g->params.resume(&g->session);
        Log("The host answered %d to the resume", error);
        if (error == 0) UseSession(g->session.riKey, g->session.riKeyId, g->session.rtspSessionUrl[0] ? g->session.rtspSessionUrl : nullptr);
    }
    if (error == 0) {
        error = LiStartConnection(&g->server, &g->config, &g->listener, &g->video, g->params.audio ? &g->audioCallbacks : nullptr, nullptr, 0,
                                  nullptr, 0);
        if (error != 0) Log("LiStartConnection failed: %d", error);
    }
    if (SUCCEEDED(com)) CoUninitialize();
    return error;
}

void StartConnecting(bool resume) {
    g->failedStage = g->failedStageError = 0;
    g->earlyTermination.reset();
    g->connector = std::make_unique<gbeam::Connector>();  // the one before has finished
    g->connector->Start([resume] { return Connect(resume); }, [hwnd = g->hwnd] { PostMessageW(hwnd, kMessageConnected, 0, 0); });
}

void StopPads() {
    g->padsRunning = false;
    if (g->gamepadThread.joinable()) g->gamepadThread.join();
}

// The connection ended by itself. Stream thread.
void OnTerminated(int code) {
    using Phase = gbeam::LinkPolicy::Phase;
    if (g->link.Current() == Phase::Reconnecting) {
        g->earlyTermination = code;  // OnConnected() is about to be told
        return;
    }
    auto action = g->link.Terminated(code, g->connectionFrames > 0, GetTickCount64());
    if (action == gbeam::LinkPolicy::Action::None) return;
    g->terminationError = code ? code : 1;
    if (action == gbeam::LinkPolicy::Action::End) {
        bool host = !gbeam::IsConnectionCut(code);
        NoteEnd(host ? gbeam::EndedBy::Host : gbeam::EndedBy::ConnectionLost);
        DestroyWindow(g->hwnd);
        return;
    }

    g->recapture = g->capture.Captured();
    g->streaming = false;
    g->capture.StreamEnded();
    if (g->recapture) Log("Input released (connection lost)");
    StopPads();
    if (action == gbeam::LinkPolicy::Action::Reconnect) StartConnecting(true);
    UpdateNotice();
}

// The user pressed "try again".
void RetryConnection() {
    if (!g->link.Retry()) return;
    Log("The user asked to reconnect");
    StartConnecting(true);
    UpdateNotice();
}

// The connect thread is done. On success the stream starts, or goes on, here.
void OnConnected() {
    g->connectAnswered = true;
    int error = g->connector->Result().value_or(-1);
    if (error != 0 && !g->everConnected) {
        NoteEnd(gbeam::EndedBy::ConnectFailed);
        DestroyWindow(g->hwnd);
        return;
    }
    if (error != 0) {
        bool gone = error == GB_ERROR_APP_GONE;
        if (g->link.AttemptFailed(gone) == gbeam::LinkPolicy::Action::End) EndStream(GB_ERROR_APP_GONE, "the app is no longer open on the host");
        UpdateNotice();
        return;
    }

    bool first = !g->everConnected;
    g->everConnected = true;
    g->link.Connected(GetTickCount64());
    g->lastDataMs = GetTickCount64();
    g->connectionPoor = 0;
    g->terminationError = 0;
    g->streaming = true;
    g->capture.StreamStarted();
    if (Interactive()) {
        g->padsRunning = true;
        g->gamepadThread = std::thread(GamepadLoop);
        if ((first || g->recapture) && GetForegroundWindow() == g->hwnd) SetCaptured(true, first ? "stream started" : "reconnected");
    }
    if (first) {
        SetTimer(g->hwnd, kTimerStats, 1000, nullptr);
        if (g->params.durationSec > 0) SetTimer(g->hwnd, kTimerDuration, g->params.durationSec * 1000, nullptr);
    } else {
        g->reconnections++;
        Log("Reconnected");
    }
    UpdateNotice();
    if (g->earlyTermination) {
        int code = *g->earlyTermination;
        g->earlyTermination.reset();
        OnTerminated(code);
    }
}

// Clicks on the card of a lost connection. The window's pixels are the back buffer's.
void ClickNotice(HWND hwnd, int x, int y) {
    RECT client{};
    GetClientRect(hwnd, &client);
    gbeam::NoticeCard card = gbeam::LayOutNotice(client.right, client.bottom, true);
    if (card.retry.Has((float)x, (float)y)) RetryConnection();
    else if (card.end.Has((float)x, (float)y)) RequestEnd(gbeam::EndedBy::Window);
}

LRESULT CALLBACK WindowProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam) {
    switch (message) {
    case WM_DESTROY:
        if (g) g->capture.StreamEnded();
        PostQuitMessage(0);
        return 0;
    case WM_CLOSE:
        // Our own requests say who asks; the X of the window and Alt+F4 come with nothing.
        if (g) NoteEnd(wParam > 0 && wParam < (WPARAM)gbeam::EndedBy::Count ? (gbeam::EndedBy)wParam : gbeam::EndedBy::Window);
        break;
    case WM_TIMER:
        if (wParam == kTimerDuration && g) RequestEnd(gbeam::EndedBy::Measurement);
        if (wParam == kTimerStats && g) {
            UpdateLiveStats();
            UpdateNotice();
        }
        return 0;
    case kMessageTerminated:
        if (g) OnTerminated((int)(INT_PTR)wParam);
        return 0;
    case kMessageConnected:
        if (g) OnConnected();
        return 0;
    case kMessageToggleCapture:
        if (g) SetCaptured(!g->capture.Captured(), "shortcut");
        return 0;
    case WM_KEYDOWN:
    case WM_SYSKEYDOWN:
    case WM_KEYUP:
    case WM_SYSKEYUP:
        if (g && Interactive()) {
            uint8_t modifiers = 0;
            if (GetKeyState(VK_SHIFT) < 0) modifiers |= MODIFIER_SHIFT;
            if (GetKeyState(VK_CONTROL) < 0) modifiers |= MODIFIER_CTRL;
            if (GetKeyState(VK_MENU) < 0) modifiers |= MODIFIER_ALT;
            bool down = message == WM_KEYDOWN || message == WM_SYSKEYDOWN;
            if (HandleShortcut((DWORD)wParam, down, modifiers)) return 0;
            bool fresh = down && !(lParam & (1 << 30));
            if (fresh && g->link.Current() == gbeam::LinkPolicy::Phase::Lost) {
                if (wParam == VK_RETURN) RetryConnection();
                if (wParam == VK_ESCAPE) RequestEnd(gbeam::EndedBy::Window);
            }
        }
        break;
    case WM_ACTIVATE:
        if (g) {
            bool active = LOWORD(wParam) != WA_INACTIVE;
            if (g->streaming) Log("Window %s the focus", active ? "has" : "lost");
            if (!active) g->shortcuts.FocusLost();
            SetCaptured(active, "focus");
        }
        break;
    case WM_LBUTTONDOWN:
        if (g) SetCaptured(true, "click");
        break;
    case WM_LBUTTONUP:
        if (g && g->link.Current() == gbeam::LinkPolicy::Phase::Lost) ClickNotice(hwnd, (short)LOWORD(lParam), (short)HIWORD(lParam));
        break;
    case WM_SIZE:
        if (g && wParam != SIZE_MINIMIZED) {
            g->windowSize.WindowIs(LOWORD(lParam), HIWORD(lParam));
            if (g->frameEvent) SetEvent(g->frameEvent);
        }
        [[fallthrough]];
    case WM_MOVE:
        if (g && g->capture.Captured()) g->capturePlatform.HoldCursor(true);
        break;
    case WM_DPICHANGED: {
        const RECT* wanted = (const RECT*)lParam;
        if (g && !g->params.fullscreen) {
            SetWindowPos(hwnd, nullptr, wanted->left, wanted->top, wanted->right - wanted->left, wanted->bottom - wanted->top,
                         SWP_NOZORDER | SWP_NOACTIVATE);
        }
        return 0;
    }
    case WM_DISPLAYCHANGE:
        if (g && g->params.fullscreen) {
            MONITORINFOEXW monitor = CurrentMonitor(hwnd);
            const RECT& all = monitor.rcMonitor;
            SetWindowPos(hwnd, nullptr, all.left, all.top, all.right - all.left, all.bottom - all.top, SWP_NOZORDER | SWP_NOACTIVATE);
        }
        break;
    case WM_SETCURSOR:
        if (g && g->capture.Captured() && LOWORD(lParam) == HTCLIENT) {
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
        if (g && g->capture.Captured() && GetRawInputData((HRAWINPUT)lParam, RID_INPUT, &input, &size, sizeof(RAWINPUTHEADER)) != (UINT)-1 &&
            input.header.dwType == RIM_TYPEMOUSE) {
            const RAWMOUSE& mouse = input.data.mouse;
            if (!(mouse.usFlags & MOUSE_MOVE_ABSOLUTE) && (mouse.lLastX || mouse.lLastY)) {
                LiSendMouseMoveEvent((short)mouse.lLastX, (short)mouse.lLastY);
            }
            USHORT buttons = mouse.usButtonFlags;
            if (buttons & RI_MOUSE_LEFT_BUTTON_DOWN) g->capture.Button(BUTTON_LEFT, true);
            if (buttons & RI_MOUSE_LEFT_BUTTON_UP) g->capture.Button(BUTTON_LEFT, false);
            if (buttons & RI_MOUSE_RIGHT_BUTTON_DOWN) g->capture.Button(BUTTON_RIGHT, true);
            if (buttons & RI_MOUSE_RIGHT_BUTTON_UP) g->capture.Button(BUTTON_RIGHT, false);
            if (buttons & RI_MOUSE_MIDDLE_BUTTON_DOWN) g->capture.Button(BUTTON_MIDDLE, true);
            if (buttons & RI_MOUSE_MIDDLE_BUTTON_UP) g->capture.Button(BUTTON_MIDDLE, false);
            if (buttons & RI_MOUSE_BUTTON_4_DOWN) g->capture.Button(BUTTON_X1, true);
            if (buttons & RI_MOUSE_BUTTON_4_UP) g->capture.Button(BUTTON_X1, false);
            if (buttons & RI_MOUSE_BUTTON_5_DOWN) g->capture.Button(BUTTON_X2, true);
            if (buttons & RI_MOUSE_BUTTON_5_UP) g->capture.Button(BUTTON_X2, false);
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
    fprintf(file, "  \"endedBy\": \"%s\", \"reconnections\": %d,\n", gbeam::EndedByName(g->endedBy), g->reconnections);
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

}  // namespace

// ---------------------------------------------------------------------------------------------
// Exports
// ---------------------------------------------------------------------------------------------

extern "C" GB_API const char* gb_launch_query(void) { return LiGetLaunchUrlQueryParameters(); }

extern "C" GB_API void gb_prepare(void) {
    std::lock_guard<std::mutex> lock(gMutex);
    gStopRequested = 0;
}

extern "C" GB_API int gb_decoder_support(void) {
    HRESULT comInit = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    if (FAILED(MFStartup(MF_VERSION, MFSTARTUP_LITE))) {
        if (SUCCEEDED(comInit)) CoUninitialize();
        return -1;
    }
    int result = -1;
    {
        ComPtr<ID3D11Device> device;
        ComPtr<ID3D11VideoDevice> video;
        if (SUCCEEDED(CreateDevice(&device, nullptr, nullptr)) && SUCCEEDED(device.As(&video))) {
            result = 0;
            const struct { int format; GUID codec; GUID profile; } codecs[] = {
                {VIDEO_FORMAT_H264, MFVideoFormat_H264, D3D11_DECODER_PROFILE_H264_VLD_NOFGT},
                {VIDEO_FORMAT_H265, MFVideoFormat_HEVC, D3D11_DECODER_PROFILE_HEVC_VLD_MAIN},
                {VIDEO_FORMAT_AV1_MAIN8, MFVideoFormat_AV1, D3D11_DECODER_PROFILE_AV1_VLD_PROFILE0},
            };
            for (const auto& codec : codecs) {
                BOOL onGpu = FALSE;
                if (FAILED(video->CheckVideoDecoderFormat(&codec.profile, DXGI_FORMAT_NV12, &onGpu)) || !onGpu) continue;
                for (auto& candidate : FindDecoders(codec.codec)) {
                    ComPtr<IMFTransform> decoder;
                    ComPtr<IMFAttributes> attributes;
                    UINT32 d3dAware = 0;
                    if (SUCCEEDED(candidate->ActivateObject(IID_PPV_ARGS(&decoder))) && SUCCEEDED(decoder->GetAttributes(&attributes)))
                        attributes->GetUINT32(MF_SA_D3D11_AWARE, &d3dAware);
                    if (decoder) candidate->ShutdownObject();
                    if (!d3dAware) continue;
                    result |= codec.format;
                    break;
                }
            }
        }
    }
    MFShutdown();
    if (SUCCEEDED(comInit)) CoUninitialize();
    return result;
}

extern "C" GB_API void gb_stop(int32_t endedBy) {
    std::lock_guard<std::mutex> lock(gMutex);
    gStopRequested = endedBy > 0 ? endedBy : GB_END_APP_BUTTON;
    if (g && g->hwnd) RequestEnd((gbeam::EndedBy)gStopRequested);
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
    // A measurement run that loses the connection is over: its numbers would not mean anything.
    engine.link = gbeam::LinkPolicy(params->resume != nullptr && params->durationSec <= 0);
    if (params->logPath) engine.log = _wfopen(params->logPath, L"w");
    if (params->tracePath) {
        engine.recording = std::make_unique<gbeam::RecordingWriter>(
            [path = std::wstring(params->tracePath)] { return _wfopen(path.c_str(), L"w"); },
            "time_s,frame,arrival_ms,host_ms,network_ms,queue_ms,decode_ms,render_ms,client_total_ms,bytes,pending,lost_before,"
            "key_frame,rtt_ms,audio_queued_ms\n");
    }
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
    HWINEVENTHOOK desktopHook = nullptr;
    // The connect thread reads these; it is joined below, in this function.
    SERVER_INFORMATION& server = engine.server;
    STREAM_CONFIGURATION& config = engine.config;
    CONNECTION_LISTENER_CALLBACKS& listener = engine.listener;
    DECODER_RENDERER_CALLBACKS& video = engine.video;
    AUDIO_RENDERER_CALLBACKS& audio = engine.audioCallbacks;
    do {
        if (!CreateStreamWindow()) { Log("Could not create the window"); result = -2; break; }
        {
            // A stop asked for before this point found no window to close; a later one will.
            std::lock_guard<std::mutex> lock(gMutex);
            if (gStopRequested) {
                NoteEnd((gbeam::EndedBy)gStopRequested);
                result = GB_CANCELLED;
                break;
            }
        }
        desktopHook = SetWinEventHook(EVENT_SYSTEM_DESKTOPSWITCH, EVENT_SYSTEM_DESKTOPSWITCH, nullptr, DesktopSwitched, 0, 0,
                                      WINEVENT_OUTOFCONTEXT);
        if (!InitDirect3D()) { result = -3; break; }

        UINT resetToken = 0;
        if (FAILED(MFCreateDXGIDeviceManager(&resetToken, &engine.deviceManager)) ||
            FAILED(engine.deviceManager->ResetDevice(engine.device.Get(), resetToken))) {
            Log("Could not share the D3D11 device with the decoder");
            result = -4;
            break;
        }

        LiInitializeServerInformation(&server);
        server.address = params->address;
        server.serverInfoAppVersion = params->appVersion;
        server.serverInfoGfeVersion = params->gfeVersion;
        server.serverCodecModeSupport = params->serverCodecModeSupport;

        DEVMODEW mode{};
        mode.dmSize = sizeof(mode);
        int refresh = EnumDisplaySettingsW(CurrentMonitor(engine.hwnd).szDevice, ENUM_CURRENT_SETTINGS, &mode) ? (int)mode.dmDisplayFrequency : 60;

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
        UseSession(params->riKey, params->riKeyId, params->rtspSessionUrl);

        LiInitializeConnectionCallbacks(&listener);
        listener.stageStarting = StageStarting;
        listener.stageComplete = StageComplete;
        listener.stageFailed = StageFailed;
        listener.connectionStarted = ConnectionStarted;
        listener.connectionTerminated = ConnectionTerminated;
        listener.connectionStatusUpdate = ConnectionStatusUpdate;
        listener.logMessage = Log;
        listener.rumble = Rumble;

        LiInitializeVideoCallbacks(&video);
        video.setup = VideoSetup;
        video.start = VideoStart;
        video.stop = VideoStop;
        video.cleanup = VideoCleanup;
        video.capabilities = CAPABILITY_PULL_RENDERER;

        LiInitializeAudioCallbacks(&audio);
        audio.init = AudioInit;
        audio.cleanup = AudioCleanup;
        audio.decodeAndPlaySample = AudioDecodeAndPlay;
        audio.capabilities = CAPABILITY_DIRECT_SUBMIT;

        Log("Connecting: %dx%d@%d, %d kbps, formats 0x%x, display %d Hz, present %s", params->width, params->height,
            params->fps, params->bitrateKbps, params->videoFormats, refresh,
            params->presentMode == 1 ? "v-sync" : "immediate");
        engine.running = true;
        engine.renderThread = std::thread(RenderLoop);
        StartConnecting(false);

        MSG message;
        while (GetMessageW(&message, nullptr, 0, 0) > 0) {
            TranslateMessage(&message);
            DispatchMessageW(&message);
        }
    } while (false);

    engine.capture.StreamEnded();  // first: whatever happened, the keyboard and mouse are this PC's again
    if (desktopHook) UnhookWinEvent(desktopHook);
    engine.streaming = false;
    engine.running = false;
    StopPads();
    if (engine.renderThread.joinable()) engine.renderThread.join();
    if (engine.connector) {
        // A failed LiStartConnection() cleans up after itself, and so does a resume the host turned down.
        int connected = engine.connector->Finish([] {
            LiInterruptConnection();
            if (g->params.resume) g->params.resume(nullptr);
        });
        if (connected == 0) LiStopConnection();
        gbeam::StreamEnd end;
        end.fatal = engine.fatalError;
        if (engine.everConnected) end.connectError = 0;
        else if (engine.connectAnswered) end.connectError = connected;
        end.termination = engine.terminationError;
        result = gbeam::FinalResult(end, GB_CANCELLED);
    }
    if (engine.decodeThread.joinable()) engine.decodeThread.join();
    WriteStats();
    engine.recording.reset();  // writes what is left
    Log("Finished with result %d (%s): received %d, decoded %d, rendered %d", result, gbeam::EndedByName(engine.endedBy), engine.framesReceived.load(),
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
    engine.noticeTitle.Reset(); engine.noticeBody.Reset(); engine.noticeButton.Reset();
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
