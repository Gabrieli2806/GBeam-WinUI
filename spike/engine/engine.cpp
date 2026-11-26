// GBeam streaming engine - PHASE 1 SPIKE (throwaway code, not the final design).
//
// What it proves: a stream from a Sunshine/Apollo/Vibepollo host can be received with
// moonlight-common-c, decoded on the GPU with the decoders that ship with Windows
// (Media Foundation, no FFmpeg), and shown through the Direct3D 11 video processor,
// which is also where the NVIDIA driver's RTX Video Super Resolution is switched on.
//
// Threads:
//   caller thread  - window, message loop, input
//   decoder thread - pulls frames from the protocol library and decodes them
//   render thread  - video processor blit + Present
//
// Not here on purpose (later phases): audio, gamepads, HDR, mouse capture.

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#define _CRT_SECURE_NO_WARNINGS
#include <windows.h>
#include <d3d11_1.h>
#include <dxgi1_6.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mftransform.h>
#include <mferror.h>
#include <wincodec.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <Limelight.h>
#include "engine.h"

using Microsoft::WRL::ComPtr;

namespace {

// CODECAPI_AVLowLatencyMode: the decoder returns each frame as soon as it is decoded.
const GUID kLowLatencyMode = {0x9c27891a, 0xed7a, 0x40e1, {0x88, 0xe8, 0xb2, 0x27, 0x27, 0xa0, 0x24, 0xee}};

// NVIDIA driver extension of the D3D11 video processor (the same one Chromium and VLC use).
const GUID kNvidiaPpeInterface = {0xd43ce1b3, 0x1f4b, 0x48ac, {0xba, 0xee, 0xc3, 0xc2, 0x53, 0x75, 0xe6, 0xf7}};
const UINT kNvStreamExtensionVersionV1 = 0x1;
const UINT kNvStreamExtensionMethodSuperResolution = 0x2;

struct Frame {
    ComPtr<IMFSample> sample;  // keeps the decoder's texture out of its pool while we use it
    ComPtr<ID3D11Texture2D> texture;
    UINT index = 0;
    int frameNumber = 0;
    uint64_t receiveUs = 0;
    uint64_t enqueueUs = 0;
    uint64_t decodeStartUs = 0;
    uint64_t decodeEndUs = 0;
    float hostMs = 0;
};

struct Series {
    std::vector<float> values;
    void Add(float v) { values.push_back(v); }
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

struct GpuTimer {
    ComPtr<ID3D11Query> disjoint, begin, end;
    bool pending = false;
};

struct Engine {
    GbStartParams params{};
    HWND hwnd = nullptr;
    FILE* log = nullptr;
    std::mutex logMutex;
    std::atomic<bool> running{false};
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
    GpuTimer gpuTimers[4];
    ComPtr<ID3D11Query> gpuDoneQuery;
    UINT gpuTimerNext = 0;

    // Decoder
    ComPtr<IMFDXGIDeviceManager> deviceManager;
    ComPtr<IMFTransform> decoder;
    std::wstring decoderName;
    int videoFormat = 0, videoWidth = 0, videoHeight = 0, videoFps = 0;
    std::thread decodeThread;
    std::thread renderThread;
    std::atomic<bool> decoderRunning{false};
    int lastFrameNumber = 0;

    // Hand-off decoder -> renderer: only the newest frame is kept.
    std::mutex frameMutex;
    Frame pendingFrame;
    bool hasPendingFrame = false;
    HANDLE frameEvent = nullptr;

    // Counters and timings
    std::atomic<int> framesReceived{0}, framesDecoded{0}, framesSkipped{0}, framesLostNetwork{0}, decodeErrors{0};
    int framesRendered = 0;
    uint64_t firstPresentUs = 0, lastPresentUs = 0;
    Series receiveMs, queueMs, decodeMs, renderWaitMs, presentMs, gpuBlitMs, gpuCompleteMs, clientTotalMs, hostMs;
    bool dumped = false;
};

Engine* g = nullptr;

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

// ---------------------------------------------------------------------------------------------
// Direct3D
// ---------------------------------------------------------------------------------------------

bool InitDirect3D() {
    ComPtr<IDXGIFactory6> factory;
    HRESULT hr = CreateDXGIFactory1(IID_PPV_ARGS(&factory));
    if (FAILED(hr)) { Log("CreateDXGIFactory1 failed 0x%08lx", hr); return false; }

    // The discrete GPU: it drives the display here and it is the one that has VSR.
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

    // The decoder and the renderer use the immediate context from two threads.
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

    for (auto& timer : g->gpuTimers) {
        D3D11_QUERY_DESC disjoint{D3D11_QUERY_TIMESTAMP_DISJOINT, 0};
        D3D11_QUERY_DESC stamp{D3D11_QUERY_TIMESTAMP, 0};
        g->device->CreateQuery(&disjoint, &timer.disjoint);
        g->device->CreateQuery(&stamp, &timer.begin);
        g->device->CreateQuery(&stamp, &timer.end);
    }

    D3D11_QUERY_DESC done{D3D11_QUERY_EVENT, 0};
    g->device->CreateQuery(&done, &g->gpuDoneQuery);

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

void CollectGpuTimers() {
    for (auto& timer : g->gpuTimers) {
        if (!timer.pending) continue;
        D3D11_QUERY_DATA_TIMESTAMP_DISJOINT disjoint{};
        UINT64 begin = 0, end = 0;
        if (g->context->GetData(timer.disjoint.Get(), &disjoint, sizeof(disjoint), D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK) continue;
        if (g->context->GetData(timer.begin.Get(), &begin, sizeof(begin), D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK) continue;
        if (g->context->GetData(timer.end.Get(), &end, sizeof(end), D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK) continue;
        timer.pending = false;
        if (!disjoint.Disjoint && disjoint.Frequency && end >= begin) {
            g->gpuBlitMs.Add((float)((end - begin) * 1000.0 / disjoint.Frequency));
        }
    }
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

// Saves what is about to be shown: a 1:1 crop of the centre (to judge sharpness) and a small
// overview of the whole picture.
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
    UINT smallW = desc.Width / step, smallH = desc.Height / step;
    std::vector<BYTE> overview(smallW * smallH * 4);
    for (UINT y = 0; y < smallH; y++) {
        const BYTE* row = source + (size_t)(y * step) * mapped.RowPitch;
        BYTE* out = overview.data() + (size_t)y * smallW * 4;
        for (UINT x = 0; x < smallW; x++) {
            memcpy(out + x * 4, row + (size_t)(x * step) * 4, 3);
            out[x * 4 + 3] = 255;
        }
    }
    g->context->Unmap(staging.Get(), 0);

    std::wstring prefix = g->params.dumpPrefix;
    bool ok = SavePng(prefix + L"-crop.png", crop.data(), cropW, cropH, cropW * 4) &&
              SavePng(prefix + L"-full.png", overview.data(), smallW, smallH, smallW * 4);
    Log("Frame dump %s (%ux%u crop at %u,%u; overview %ux%u)", ok ? "saved" : "FAILED", cropW, cropH, cropX, cropY, smallW, smallH);
}

void RenderLoop() {
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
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
        if (g->params.vsync && g->frameLatencyWaitable) WaitForSingleObject(g->frameLatencyWaitable, 100);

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

        CollectGpuTimers();
        GpuTimer* timer = &g->gpuTimers[g->gpuTimerNext++ % ARRAYSIZE(g->gpuTimers)];
        if (timer->pending || !timer->disjoint) timer = nullptr;
        if (timer) {
            g->context->Begin(timer->disjoint.Get());
            g->context->End(timer->begin.Get());
        }

        D3D11_VIDEO_PROCESSOR_STREAM stream{};
        stream.Enable = TRUE;
        stream.pInputSurface = inputView;
        HRESULT hr = g->videoContext->VideoProcessorBlt(g->processor.Get(), g->outputView.Get(), 0, 1, &stream);

        if (timer) {
            g->context->End(timer->end.Get());
            g->context->End(timer->disjoint.Get());
            timer->pending = true;
        }
        if (FAILED(hr)) {
            Log("VideoProcessorBlt failed 0x%08lx", hr);
            continue;
        }

        // Measurement runs only: wait until the GPU has really finished the blit, which is the
        // only reliable way to see what the driver's processing (VSR) costs per frame.
        float gpuCompleteMs = -1;
        if (g->params.durationSec > 0 && g->gpuDoneQuery) {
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

        if (!g->dumped && g->params.dumpPrefix && g->firstPresentUs &&
            blitStartUs - g->firstPresentUs >= (uint64_t)g->params.dumpAfterSec * 1000000) {
            g->dumped = true;
            DumpBackBuffer();
        }

        bool tear = !g->params.vsync && g->tearingSupported;
        hr = g->swapChain->Present(g->params.vsync ? 1 : 0, tear ? DXGI_PRESENT_ALLOW_TEARING : 0);
        uint64_t presentedUs = LiGetMicroseconds();
        if (FAILED(hr)) {
            Log("Present failed 0x%08lx", hr);
            continue;
        }

        g->framesRendered++;
        if (!g->firstPresentUs) g->firstPresentUs = presentedUs;
        g->lastPresentUs = presentedUs;
        // The first second includes decoder warm-up and the first key frame; leave it out.
        if (g->framesRendered > g->videoFps) {
            g->receiveMs.Add((frame.enqueueUs - frame.receiveUs) / 1000.0f);
            g->queueMs.Add((frame.decodeStartUs - frame.enqueueUs) / 1000.0f);
            g->decodeMs.Add((frame.decodeEndUs - frame.decodeStartUs) / 1000.0f);
            g->renderWaitMs.Add((blitStartUs - frame.decodeEndUs) / 1000.0f);
            g->presentMs.Add((presentedUs - blitStartUs) / 1000.0f);
            if (gpuCompleteMs >= 0) g->gpuCompleteMs.Add(gpuCompleteMs);
            g->clientTotalMs.Add((presentedUs - frame.enqueueUs) / 1000.0f);
            if (frame.hostMs > 0) g->hostMs.Add(frame.hostMs);
        }
        previous = std::move(frame);
    }
    previous = Frame{};
    CoUninitialize();
}

// ---------------------------------------------------------------------------------------------
// Decoder (Media Foundation transform, DXVA through the shared D3D11 device)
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
    meta.frameNumber = unit->frameNumber;
    meta.receiveUs = unit->receiveTimeUs;
    meta.enqueueUs = unit->enqueueTimeUs;
    meta.decodeStartUs = LiGetMicroseconds();
    meta.hostMs = unit->frameHostProcessingLatency / 10.0f;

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
    while (g->decoderRunning) {
        VIDEO_FRAME_HANDLE handle = nullptr;
        PDECODE_UNIT unit = nullptr;
        if (!LiWaitForNextVideoFrame(&handle, &unit)) continue;
        g->framesReceived++;
        if (g->lastFrameNumber && unit->frameNumber > g->lastFrameNumber + 1) {
            g->framesLostNetwork += unit->frameNumber - g->lastFrameNumber - 1;
        }
        g->lastFrameNumber = unit->frameNumber;
        int status = DecodeUnit(unit);
        LiCompleteVideoFrame(handle, status);
    }
    CoUninitialize();
}

// ---------------------------------------------------------------------------------------------
// Protocol library callbacks
// ---------------------------------------------------------------------------------------------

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
void ConnectionStatusUpdate(int status) { Log("Connection status: %s", status == CONN_STATUS_OKAY ? "okay" : "POOR"); }

// ---------------------------------------------------------------------------------------------
// Window and input
// ---------------------------------------------------------------------------------------------

char CurrentModifiers() {
    char modifiers = 0;
    if (GetKeyState(VK_SHIFT) < 0) modifiers |= MODIFIER_SHIFT;
    if (GetKeyState(VK_CONTROL) < 0) modifiers |= MODIFIER_CTRL;
    if (GetKeyState(VK_MENU) < 0) modifiers |= MODIFIER_ALT;
    if (GetKeyState(VK_LWIN) < 0 || GetKeyState(VK_RWIN) < 0) modifiers |= MODIFIER_META;
    return modifiers;
}

LRESULT CALLBACK WindowProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam) {
    switch (message) {
    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;
    case WM_TIMER:
        DestroyWindow(hwnd);
        return 0;
    case WM_SETCURSOR:
        if (LOWORD(lParam) == HTCLIENT) {
            SetCursor(nullptr);
            return TRUE;
        }
        break;
    case WM_KEYDOWN:
    case WM_SYSKEYDOWN:
    case WM_KEYUP:
    case WM_SYSKEYUP: {
        bool down = message == WM_KEYDOWN || message == WM_SYSKEYDOWN;
        char modifiers = CurrentModifiers();
        const char quitCombo = MODIFIER_CTRL | MODIFIER_ALT | MODIFIER_SHIFT;
        if (down && wParam == 'Q' && (modifiers & quitCombo) == quitCombo) {
            DestroyWindow(hwnd);
            return 0;
        }
        // Measurement runs never send input: keys typed here must not reach the host.
        if (g && g->running && g->params.durationSec <= 0) {
            LiSendKeyboardEvent((short)(0x8000 | (wParam & 0xFF)), down ? KEY_ACTION_DOWN : KEY_ACTION_UP, modifiers);
        }
        return 0;
    }
    case WM_INPUT: {
        RAWINPUT input{};
        UINT size = sizeof(input);
        if (g && g->running && GetForegroundWindow() == hwnd &&
            GetRawInputData((HRAWINPUT)lParam, RID_INPUT, &input, &size, sizeof(RAWINPUTHEADER)) != (UINT)-1 &&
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
            if (buttons & RI_MOUSE_WHEEL) LiSendHighResScrollEvent((short)mouse.usButtonData);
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
    windowClass.lpszClassName = L"GBeamSpikeStream";
    RegisterClassExW(&windowClass);

    int screenW = GetSystemMetrics(SM_CXSCREEN), screenH = GetSystemMetrics(SM_CYSCREEN);
    DWORD style = g->params.fullscreen ? WS_POPUP : WS_OVERLAPPEDWINDOW;
    RECT rect{0, 0, screenW, screenH};
    if (!g->params.fullscreen) {
        rect = {0, 0, std::min(1280, screenW), std::min(720, screenH)};
        AdjustWindowRect(&rect, style, FALSE);
        OffsetRect(&rect, 80 - rect.left, 80 - rect.top);
    }
    g->hwnd = CreateWindowExW(0, windowClass.lpszClassName, L"GBeam (spike)", style, rect.left, rect.top, rect.right - rect.left,
                              rect.bottom - rect.top, nullptr, nullptr, windowClass.hInstance, nullptr);
    if (!g->hwnd) return false;

    // Interactive runs forward mouse and keyboard; measurement runs must not touch the host.
    if (g->params.durationSec <= 0) {
        RAWINPUTDEVICE mouse{0x01, 0x02, 0, g->hwnd};
        RegisterRawInputDevices(&mouse, 1, sizeof(mouse));
    }
    ShowWindow(g->hwnd, SW_SHOW);
    UpdateWindow(g->hwnd);
    return true;
}

// ---------------------------------------------------------------------------------------------
// Stats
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
    fprintf(file, "  \"vsync\": %s, \"vsrRequested\": %s, \"vsrDriverResult\": \"0x%08lx\",\n", g->params.vsync ? "true" : "false",
            g->params.vsr ? "true" : "false", g->vsrResult);
    fprintf(file, "  \"framesReceived\": %d, \"framesDecoded\": %d, \"framesRendered\": %d,\n", g->framesReceived.load(),
            g->framesDecoded.load(), g->framesRendered);
    fprintf(file, "  \"framesSkippedByRenderer\": %d, \"framesLostNetwork\": %d, \"decodeErrors\": %d,\n", g->framesSkipped.load(),
            g->framesLostNetwork.load(), g->decodeErrors.load());
    fprintf(file, "  \"renderedSeconds\": %.2f, \"renderedFps\": %.2f,\n", seconds, seconds > 0 ? (g->framesRendered - 1) / seconds : 0);
    fprintf(file, "  \"terminationError\": %d, \"failedStage\": %d, \"failedStageError\": %d,\n", g->terminationError.load(),
            g->failedStage, g->failedStageError);
    WriteSeries(file, "hostProcessingMs", g->hostMs);
    WriteSeries(file, "networkReceiveMs", g->receiveMs);
    WriteSeries(file, "queueBeforeDecodeMs", g->queueMs);
    WriteSeries(file, "decodeMs", g->decodeMs);
    WriteSeries(file, "waitBeforeRenderMs", g->renderWaitMs);
    WriteSeries(file, "blitAndPresentMs", g->presentMs);
    WriteSeries(file, "gpuBlitMs", g->gpuBlitMs);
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

extern "C" GB_API int gb_run(const GbStartParams* params) {
    if (!params || !params->address || !params->appVersion) return -1;
    Engine engine;
    engine.params = *params;
    g = &engine;
    if (params->logPath) engine.log = _wfopen(params->logPath, L"w");

    // The window must be sized in real pixels, or the compositor rescales our picture.
    DPI_AWARENESS_CONTEXT previousDpi = SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    HRESULT comInit = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    MFStartup(MF_VERSION, MFSTARTUP_LITE);
    engine.frameEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);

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

        DECODER_RENDERER_CALLBACKS video;
        LiInitializeVideoCallbacks(&video);
        video.setup = VideoSetup;
        video.start = VideoStart;
        video.stop = VideoStop;
        video.cleanup = VideoCleanup;
        video.capabilities = CAPABILITY_PULL_RENDERER;

        Log("Connecting to %s: %dx%d@%d, %d kbps, formats 0x%x, display %d Hz", params->address, params->width, params->height,
            params->fps, params->bitrateKbps, params->videoFormats, refresh);
        engine.running = true;
        engine.renderThread = std::thread(RenderLoop);
        int error = LiStartConnection(&server, &config, &listener, &video, nullptr, nullptr, 0, nullptr, 0);
        if (error != 0) {
            Log("LiStartConnection failed: %d", error);
            result = error;
            break;
        }
        connectionStarted = true;

        if (params->durationSec > 0) SetTimer(engine.hwnd, 1, params->durationSec * 1000, nullptr);
        MSG message;
        while (GetMessageW(&message, nullptr, 0, 0) > 0) {
            TranslateMessage(&message);
            DispatchMessageW(&message);
        }
        if (engine.terminationError > 1 || engine.terminationError < 0) result = engine.terminationError;
    } while (false);

    engine.running = false;
    if (engine.renderThread.joinable()) engine.renderThread.join();
    if (connectionStarted) LiStopConnection();
    if (engine.decodeThread.joinable()) engine.decodeThread.join();
    WriteStats();
    Log("Finished with result %d: received %d, decoded %d, rendered %d", result, engine.framesReceived.load(),
        engine.framesDecoded.load(), engine.framesRendered);

    if (engine.hwnd && IsWindow(engine.hwnd)) DestroyWindow(engine.hwnd);
    engine.pendingFrame = Frame{};
    engine.inputViews.clear();
    engine.outputView.Reset();
    engine.processor.Reset();
    engine.processorEnum.Reset();
    engine.decoder.Reset();
    engine.deviceManager.Reset();
    for (auto& timer : engine.gpuTimers) timer = GpuTimer{};
    engine.gpuDoneQuery.Reset();
    engine.swapChain.Reset();
    engine.videoContext1.Reset();
    engine.videoContext.Reset();
    engine.videoDevice.Reset();
    engine.context.Reset();
    engine.device.Reset();
    if (engine.frameEvent) CloseHandle(engine.frameEvent);
    MFShutdown();
    if (SUCCEEDED(comInit)) CoUninitialize();
    if (previousDpi) SetThreadDpiAwarenessContext(previousDpi);
    if (engine.log) fclose(engine.log);
    engine.log = nullptr;
    g = nullptr;
    return result;
}
