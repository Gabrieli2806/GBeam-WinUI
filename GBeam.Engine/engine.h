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

// The words drawn over the picture, in the user's language. Same order as EngineTexts.cs.
enum GbText {
    GB_TEXT_FPS, GB_TEXT_HOST, GB_TEXT_NETWORK, GB_TEXT_BITRATE, GB_TEXT_DECODING, GB_TEXT_SHOWING, GB_TEXT_PACING, GB_TEXT_LOST_FRAMES,
    GB_TEXT_STEADY, GB_TEXT_BELOW_TARGET, GB_TEXT_POOR, GB_TEXT_NO_SIGNAL,
    GB_TEXT_RECONNECTING, GB_TEXT_RECONNECTING_BODY, GB_TEXT_CUT, GB_TEXT_CUT_BODY, GB_TEXT_RETRY, GB_TEXT_END,
    GB_TEXT_COUNT
};

// A session the host agreed to resume.
typedef struct GbSession {
    char rtspSessionUrl[256];    // <sessionUrl0> of /resume, or empty
    uint8_t riKey[16];
    int32_t riKeyId;
} GbSession;

// Asks the host, over HTTP, to resume the app after a cut. Blocks, on a thread of the engine. Answers 0 with
// `session` filled in, GB_ERROR_APP_GONE when the app is no longer open there, or anything else for "not now".
// With NULL it only gives up the call that is running, from any thread.
typedef int32_t (*GbResume)(GbSession* session);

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
    const wchar_t* const* texts; // GB_TEXT_COUNT of them; a NULL one is not drawn
    GbResume resume;             // NULL: a cut ends the stream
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
    int32_t state;               // 0 idle, 1 connecting, 2 streaming, 3 reconnecting, 4 cut and waiting for the user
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

// Reasons of our own for gb_run() to end. Keep in step with StreamResult in EngineNative.cs.
#define GB_CANCELLED (-200)         // stopped before the connection was ready
#define GB_ERROR_GPU_LOST (-201)    // the graphics device was removed or reset
#define GB_ERROR_NO_DECODER (-202)  // this PC cannot decode the video format on its GPU
#define GB_ERROR_APP_GONE (-203)    // after a cut, the app was no longer open on the host

// Who asks for the end, for gb_stop().
#define GB_END_APP_BUTTON 1
#define GB_END_APP_CLOSING 2

// 0 = ended normally; < 0 = failed to start; > 0 or protocol codes = terminated with an error.
GB_API int gb_run(const GbStartParams* params);
GB_API void gb_prepare(void);  // before a stream: forgets an earlier gb_stop()
GB_API void gb_stop(int32_t endedBy);  // GB_END_*; any time after gb_prepare(), even before gb_run()
GB_API int gb_decoder_support(void);  // VIDEO_FORMAT_* this PC decodes on its GPU; -1 if it cannot tell
GB_API int gb_get_stats(GbLiveStats* stats);  // 1 if a stream is running
GB_API const char* gb_launch_query(void);

#ifdef __cplusplus
}
#endif
