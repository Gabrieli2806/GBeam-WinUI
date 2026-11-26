// GBeam streaming engine: C ABI consumed by the WinUI app through P/Invoke.
// One stream at a time. gb_run() blocks on the calling thread (it owns the stream window and its
// message loop); gb_stop() and gb_get_stats() may be called from any other thread meanwhile.
#pragma once
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#ifdef GBEAM_ENGINE_BUILD
#define GB_API __declspec(dllexport)
#else
#define GB_API __declspec(dllimport)
#endif

// Keep in step with GBeam.Core/Engine/EngineNative.cs (blittable, sequential).
typedef struct GbStartParams {
    const char* address;         // host IP or name (UTF-8)
    const char* appVersion;      // <appversion> from /serverinfo
    const char* gfeVersion;      // <GfeVersion> from /serverinfo (may be NULL)
    const char* rtspSessionUrl;  // <sessionUrl0> from /launch or /resume (may be NULL)
    const wchar_t* logPath;      // text log (may be NULL)
    const wchar_t* statsPath;    // JSON written when the stream ends (may be NULL)
    const wchar_t* dumpPrefix;   // measurement only: "<prefix>-crop.png" / "-full.png" (may be NULL)
    const wchar_t* title;        // window title (may be NULL)
    const wchar_t* tracePath;    // CSV with one line per presented frame (may be NULL)
    int32_t serverCodecModeSupport;
    int32_t width;
    int32_t height;
    int32_t fps;
    int32_t bitrateKbps;
    int32_t videoFormats;        // VIDEO_FORMAT_* mask
    int32_t riKeyId;
    int32_t vsr;                 // 1 = ask the NVIDIA driver for RTX Video Super Resolution
    int32_t presentMode;         // 0 = immediate (lowest latency, VRR/tearing), 1 = V-Sync
    int32_t fullscreen;
    int32_t durationSec;         // > 0: measurement run, stops by itself and sends no input
    int32_t dumpAfterSec;
    int32_t audio;               // 1 = play the host's audio here
    int32_t showOverlay;         // 1 = start with the statistics overlay visible
    int32_t monitorX;            // any point of the monitor to cover when fullscreen
    int32_t monitorY;
    uint8_t riKey[16];
} GbStartParams;

// A one-second snapshot. Keep in step with EngineNative.cs.
typedef struct GbLiveStats {
    int32_t state;               // 0 idle, 1 connecting, 2 streaming
    int32_t width;
    int32_t height;
    int32_t fps;
    int32_t codec;               // 0 H.264, 1 HEVC, 2 AV1
    int32_t connectionPoor;
    int32_t framesLostNetwork;   // totals since the stream started
    int32_t framesSkipped;
    float incomingFps;
    float renderedFps;
    float hostMs;                // capture + encode on the host
    float networkMs;             // first to last packet of a frame
    float decodeMs;
    float renderMs;              // decoded -> presented
    float clientTotalMs;         // frame complete -> presented
    float rttMs;
    float arrivalJitterMs;       // standard deviation of the time between frames arriving
    float bitrateMbps;
} GbLiveStats;

// 0 = ended normally; < 0 = failed to start; > 0 or protocol codes = terminated with an error.
GB_API int gb_run(const GbStartParams* params);
GB_API void gb_stop(void);
GB_API int gb_get_stats(GbLiveStats* stats);  // 1 if a stream is running
GB_API const char* gb_launch_query(void);

#ifdef __cplusplus
}
#endif
