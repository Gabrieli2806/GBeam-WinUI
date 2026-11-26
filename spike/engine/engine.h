// GBeam streaming engine - PHASE 1 SPIKE (throwaway code, not the final design).
// C ABI consumed by the .NET runner through P/Invoke.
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

// Keep in sync with GbStartParams in runner/Engine.cs (blittable, sequential).
typedef struct GbStartParams {
    const char* address;         // host IP or name (UTF-8)
    const char* appVersion;      // <appversion> from /serverinfo
    const char* gfeVersion;      // <GfeVersion> from /serverinfo (may be NULL)
    const char* rtspSessionUrl;  // <sessionUrl0> from /launch or /resume (may be NULL)
    const wchar_t* logPath;      // text log (may be NULL)
    const wchar_t* statsPath;    // JSON stats written when the stream ends (may be NULL)
    const wchar_t* dumpPrefix;   // "<prefix>-crop.png" and "<prefix>-full.png" (may be NULL)
    int32_t serverCodecModeSupport;
    int32_t width;
    int32_t height;
    int32_t fps;
    int32_t bitrateKbps;
    int32_t videoFormats;        // VIDEO_FORMAT_* mask
    int32_t riKeyId;
    int32_t vsr;                 // 1 = ask the NVIDIA driver for RTX Video Super Resolution
    int32_t vsync;
    int32_t fullscreen;
    int32_t durationSec;         // > 0: stop by itself after this many seconds (measurement runs)
    int32_t dumpAfterSec;        // when to save the presented frame to dumpPrefix
    uint8_t riKey[16];
} GbStartParams;

// Runs a whole stream on the calling thread (window + message loop) and returns when it ends.
// 0 = ended normally; anything else = failed to start or was terminated with an error.
GB_API int gb_run(const GbStartParams* params);

// Extra query string the protocol library wants appended to /launch and /resume.
GB_API const char* gb_launch_query(void);

#ifdef __cplusplus
}
#endif
