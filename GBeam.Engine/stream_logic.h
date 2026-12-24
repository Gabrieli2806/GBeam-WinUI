// The decisions of a stream that do not need Windows: connecting without blocking the window,
// what a failed decode or present means, reopening the sound output, and picture geometry.
// tests\engine_tests.cpp runs them against fakes.
#pragma once
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>

namespace gbeam {

// ---- Connecting ---------------------------------------------------------------------------------

// Runs the blocking connect call on a thread of its own, so the window's thread keeps its message loop.
class Connector {
public:
    ~Connector() {
        if (thread_.joinable()) thread_.join();
    }

    // `done` runs on the connecting thread, after the result is stored.
    void Start(std::function<int()> connect, std::function<void()> done) {
        started_ = true;
        thread_ = std::thread([this, connect = std::move(connect), done = std::move(done)] {
            int result = connect();
            {
                std::lock_guard<std::mutex> lock(mutex_);
                result_ = result;
            }
            finished_.notify_all();
            done();
        });
    }

    bool Started() const { return started_; }

    std::optional<int> Result() {
        std::lock_guard<std::mutex> lock(mutex_);
        return result_;
    }

    // Waits for the call to end, asking it to stop until it does. Once is not enough: the library
    // clears its interrupted flag when it starts, so an early request would be forgotten.
    int Finish(const std::function<void()>& interrupt) {
        {
            std::unique_lock<std::mutex> lock(mutex_);
            while (!result_) {
                lock.unlock();
                interrupt();
                lock.lock();
                finished_.wait_for(lock, std::chrono::milliseconds(50), [this] { return result_.has_value(); });
            }
        }
        thread_.join();
        return *result_;
    }

private:
    std::thread thread_;
    std::mutex mutex_;
    std::condition_variable finished_;
    std::optional<int> result_;
    bool started_ = false;
};

// ---- The link to the host -----------------------------------------------------------------------

// Who ended the stream. The first two come from the app (GB_END_* in engine.h).
enum class EndedBy { Unknown = 0, AppButton = 1, AppClosing = 2, Shortcut, Window, Host, ConnectionLost, ConnectFailed, Error, Measurement, Count };

inline const char* EndedByName(EndedBy by) {
    switch (by) {
    case EndedBy::AppButton: return "app-button";
    case EndedBy::AppClosing: return "app-closing";
    case EndedBy::Shortcut: return "shortcut";
    case EndedBy::Window: return "window";
    case EndedBy::Host: return "host";
    case EndedBy::ConnectionLost: return "connection-lost";
    case EndedBy::ConnectFailed: return "connect-failed";
    case EndedBy::Error: return "error";
    case EndedBy::Measurement: return "measurement";
    default: return "unknown";
    }
}

// True for the codes that mean the network failed: -1 (the control connection went silent or was cut) and
// Winsock's own. Everything else is the library's or the host's word that the stream is over.
inline bool IsConnectionCut(int code) { return code == -1 || (code >= 10000 && code < 12000); }

// What to do when the connection ends. One attempt to get it back goes by itself; after that the user
// is asked. A stream that lasts a while after coming back earns another one.
class LinkPolicy {
public:
    enum class Phase { Connecting, Streaming, Reconnecting, Lost, Ended };
    enum class Action { None, End, Reconnect, Ask };
    static constexpr uint64_t kSettledMs = 30000;

    explicit LinkPolicy(bool canReconnect) : canReconnect_(canReconnect) {}

    Phase Current() const { return phase_; }

    void Connected(uint64_t nowMs) {
        if (phase_ == Phase::Ended) return;
        phase_ = Phase::Streaming;
        connectedMs_ = nowMs;
    }

    // `video`: this connection showed at least one frame.
    Action Terminated(int code, bool video, uint64_t nowMs) {
        if (phase_ == Phase::Ended) return Action::None;
        bool cut = IsConnectionCut(code);
        // A connection we got back that brings no picture (-100, -101) is one that did not come back.
        if (everVideo_ && !video && (code == -100 || code == -101)) cut = true;
        everVideo_ = everVideo_ || video;
        if (!cut || !everVideo_ || !canReconnect_) return Finish();
        if (tried_ && nowMs - connectedMs_ < kSettledMs) {
            phase_ = Phase::Lost;
            return Action::Ask;
        }
        tried_ = true;
        phase_ = Phase::Reconnecting;
        return Action::Reconnect;
    }

    Action AttemptFailed(bool appGone) {
        if (phase_ == Phase::Ended) return Action::None;
        if (appGone) return Finish();
        phase_ = Phase::Lost;
        return Action::Ask;
    }

    // The user asked for another attempt.
    bool Retry() {
        if (phase_ != Phase::Lost) return false;
        phase_ = Phase::Reconnecting;
        return true;
    }

    void End() { phase_ = Phase::Ended; }

private:
    Action Finish() {
        phase_ = Phase::Ended;
        return Action::End;
    }

    bool canReconnect_;
    Phase phase_ = Phase::Connecting;
    bool everVideo_ = false, tried_ = false;
    uint64_t connectedMs_ = 0;
};

// What the user is told over the picture, statistics or not.
enum class Notice { None, Poor, NoSignal, Reconnecting, Lost };

// A still desktop sends few frames, so silence means neither picture nor sound. It is a guess, and only
// a notice hangs on it: the protocol library gives the connection up by itself after 10 s.
constexpr uint64_t kNoSignalMs = 3000;

inline Notice NoticeFor(LinkPolicy::Phase phase, uint64_t silentMs, bool poor) {
    switch (phase) {
    case LinkPolicy::Phase::Reconnecting: return Notice::Reconnecting;
    case LinkPolicy::Phase::Lost: return Notice::Lost;
    case LinkPolicy::Phase::Streaming: return silentMs >= kNoSignalMs ? Notice::NoSignal : poor ? Notice::Poor : Notice::None;
    default: return Notice::None;
    }
}

struct StreamEnd {
    int fatal = 0;                    // our own reason (GPU lost, no decoder), 0 if none
    std::optional<int> connectError;  // the connect call's answer, if it came before the stream was stopped
    int termination = 0;              // the protocol's reason; 1 stands for "the host closed it normally"
};

// What gb_run() returns.
inline int FinalResult(const StreamEnd& end, int cancelled) {
    if (end.fatal) return end.fatal;
    if (end.connectError && *end.connectError != 0) return *end.connectError;
    if (end.termination != 0 && end.termination != 1) return end.termination;
    if (!end.connectError) return cancelled;
    return 0;
}

// ---- Decoding -----------------------------------------------------------------------------------

enum class Feed { Taken, Full, Failed };
enum class Drain { Frame, NeedsInput, FormatChanged, Failed };

template <class Decoder>
bool DrainFrames(Decoder& decoder) {
    for (int guard = 0; guard < 8; guard++) {
        switch (decoder.Next()) {
        case Drain::Frame: break;
        case Drain::NeedsInput: return true;
        case Drain::FormatChanged:
            if (!decoder.SelectOutput()) return false;
            break;
        case Drain::Failed: return false;
        }
    }
    return true;
}

// False when the picture is damaged from here on: the host has to be asked for a key frame, as it
// does not send one by itself.
template <class Decoder>
bool DecodeOne(Decoder& decoder) {
    Feed fed = decoder.Feed();
    if (fed == Feed::Full) {
        if (!DrainFrames(decoder)) return false;
        fed = decoder.Feed();
    }
    return fed == Feed::Taken && DrainFrames(decoder);
}

// `hr` is what the call answered and `removedReason` what ID3D11Device::GetDeviceRemovedReason says.
inline bool IsDeviceLost(int32_t hr, int32_t removedReason) {
    if (removedReason != 0) return true;
    switch (static_cast<uint32_t>(hr)) {
    case 0x887A0005:  // DXGI_ERROR_DEVICE_REMOVED
    case 0x887A0006:  // DXGI_ERROR_DEVICE_HUNG
    case 0x887A0007:  // DXGI_ERROR_DEVICE_RESET
    case 0x887A0020:  // DXGI_ERROR_DRIVER_INTERNAL_ERROR
        return true;
    }
    return false;
}

// ---- Sound --------------------------------------------------------------------------------------

struct AudioDevice {
    virtual bool Open() = 0;
    virtual void Close() = 0;
    virtual bool Queued(uint32_t& frames) = 0;  // false: the device is gone
    virtual uint32_t Capacity() = 0;
    virtual bool Write(const int16_t* pcm, uint32_t frames) = 0;

protected:
    ~AudioDevice() = default;
};

// Keeps sound going across a device that disappears or a new default device. One thread plays;
// DeviceChanged() may come from any other.
class AudioPipe {
public:
    static constexpr uint64_t kRetryMs = 1000;

    AudioPipe(AudioDevice& device, uint32_t maxQueued) : device_(device), maxQueued_(maxQueued) {}

    void DeviceChanged() { changed_ = true; }

    bool Ready(uint64_t nowMs) {
        if (changed_.exchange(false)) {
            Close();
            nextOpenMs_ = 0;
        }
        if (open_) return true;
        if (nowMs < nextOpenMs_) return false;
        nextOpenMs_ = nowMs + kRetryMs;
        open_ = device_.Open();
        return open_;
    }

    void Play(const int16_t* pcm, uint32_t frames, uint64_t nowMs) {
        if (!Ready(nowMs)) return;
        uint32_t queued = 0;
        if (!device_.Queued(queued)) {
            Close();
            return;
        }
        queued_ = queued;
        // Sound must not fall behind the picture: with too much waiting, drop this packet.
        if (queued > maxQueued_ || device_.Capacity() - queued < frames) return;
        if (!device_.Write(pcm, frames)) Close();
    }

    void Close() {
        if (open_) device_.Close();
        open_ = false;
    }

    uint32_t LastQueued() const { return queued_; }

private:
    AudioDevice& device_;
    uint32_t maxQueued_;
    uint32_t queued_ = 0;
    uint64_t nextOpenMs_ = 0;
    bool open_ = false;
    std::atomic<bool> changed_{false};
};

// ---- Picture geometry ---------------------------------------------------------------------------

struct PictureRect {
    int left = 0, top = 0, width = 0, height = 0;
};

// The picture as large as it fits, centred, with its own proportions.
inline PictureRect FitPicture(int videoWidth, int videoHeight, int outWidth, int outHeight) {
    double scale = std::min((double)outWidth / videoWidth, (double)outHeight / videoHeight);
    int w = (int)(videoWidth * scale + 0.5), h = (int)(videoHeight * scale + 0.5);
    return {(outWidth - w) / 2, (outHeight - h) / 2, w, h};
}

// Where the card of a lost connection goes, for the thread that draws it and the one that gets the clicks.
struct NoticeCard {
    struct Box {
        float left = 0, top = 0, right = 0, bottom = 0;
        bool Has(float x, float y) const { return x >= left && x < right && y >= top && y < bottom; }
    };
    Box card, title, body, retry, end;
};

inline float OverlayScale(uint32_t outHeight) { return std::max(1.0f, outHeight / 1080.0f); }

inline NoticeCard LayOutNotice(uint32_t outWidth, uint32_t outHeight, bool buttons) {
    const float k = OverlayScale(outHeight), pad = 24 * k, gap = 12 * k, button = 36 * k;
    const float width = std::min(480 * k, std::max(0.0f, outWidth - 32 * k));
    const float height = pad * 2 + 30 * k + gap + 44 * k + (buttons ? gap + button : 0);
    NoticeCard all;
    all.card.left = (outWidth - width) / 2;
    all.card.top = (outHeight - height) / 2;
    all.card.right = all.card.left + width;
    all.card.bottom = all.card.top + height;
    const float left = all.card.left + pad, right = all.card.right - pad;
    all.title = {left, all.card.top + pad, right, all.card.top + pad + 30 * k};
    all.body = {left, all.title.bottom + gap, right, all.title.bottom + gap + 44 * k};
    if (buttons) {
        const float top = all.body.bottom + gap, middle = (left + right) / 2;
        all.retry = {left, top, middle - gap / 2, top + button};
        all.end = {middle + gap / 2, top, right, top + button};
    }
    return all;
}

// The window's thread says what size it has; the render thread picks it up between two frames.
class OutputSize {
public:
    struct Size {
        uint32_t width = 0, height = 0;
        bool operator==(const Size&) const = default;
    };

    void WindowIs(uint32_t width, uint32_t height) { window_ = (uint64_t)width << 32 | height; }

    // The new size when it is not `current`. A minimized window has none, and keeps the old one.
    std::optional<Size> ChangedFrom(Size current) const {
        uint64_t packed = window_;
        Size size{(uint32_t)(packed >> 32), (uint32_t)packed};
        if (size.width == 0 || size.height == 0 || size == current) return std::nullopt;
        return size;
    }

private:
    std::atomic<uint64_t> window_{0};
};

// ---- Recording ----------------------------------------------------------------------------------

// Writes lines to a file about once a second from a thread of its own: the one that adds them never waits
// for the disk, memory does not grow with the session, and a crash loses a second, not everything.
class RecordingWriter {
public:
    // `open` runs on the writer's thread, before the first line. Without lines there is no file.
    RecordingWriter(std::function<FILE*()> open, std::string header, std::chrono::milliseconds every = std::chrono::milliseconds(1000))
        : open_(std::move(open)), pending_(std::move(header)), every_(every), thread_([this] { Run(); }) {}

    ~RecordingWriter() {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            closing_ = true;
        }
        wake_.notify_all();
        thread_.join();
    }

    void Add(std::string_view line) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (failed_) return;
        pending_.append(line);
        hasLines_ = true;
    }

private:
    void Run() {
        FILE* file = nullptr;
        for (bool closing = false; !closing;) {
            std::string chunk;
            {
                std::unique_lock<std::mutex> lock(mutex_);
                wake_.wait_for(lock, every_, [this] { return closing_; });
                closing = closing_;
                if (!hasLines_) continue;
                chunk.swap(pending_);
                hasLines_ = false;
            }
            if (!file) file = open_();
            if (file && fwrite(chunk.data(), 1, chunk.size(), file) == chunk.size() && fflush(file) == 0) continue;
            // No disk to write to: stop collecting lines for it.
            std::lock_guard<std::mutex> lock(mutex_);
            failed_ = true;
            pending_.clear();
        }
        if (file) fclose(file);
    }

    std::function<FILE*()> open_;
    std::string pending_;
    std::chrono::milliseconds every_;
    std::mutex mutex_;
    std::condition_variable wake_;
    bool hasLines_ = false, closing_ = false, failed_ = false;
    std::thread thread_;  // last: it uses all of the above
};

}  // namespace gbeam
