// Tests of the engine without a stream: no visible window, no keyboard hook, no cursor, no sound.
// The input and stream logic runs against fakes; the picture is drawn on a window that is never
// shown; the only connection is to a listener of this same process on 127.0.0.1.
//
//   gbeam_engine_tests            all of them
//   gbeam_engine_tests resize     those with "resize" in the name
#define _CRT_SECURE_NO_WARNINGS
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <winsock2.h>
#include <windows.h>
#include <ws2tcpip.h>
#include <Limelight.h>

#include <atomic>
#include <share.h>
#include <functional>

// What gb_run() would do to the desktop is counted instead of done, so the real function can be run
// whole: its window stays hidden, no hook is installed and the cursor is not touched.
namespace desktop {
std::atomic<int> hooks{0}, hooksInstalled{0}, displayOn{0};
std::atomic<bool> cursorHeld{false};
std::atomic<HWND> foreground{nullptr};
std::function<int()> connect;  // set: replaces LiStartConnection()
std::atomic<int> disconnects{0};
std::atomic<bool> keys[256];   // what GetKeyState() and GetAsyncKeyState() answer

HHOOK Hook() { hooks++; hooksInstalled++; return (HHOOK)1; }
BOOL Unhook() { hooks--; return TRUE; }
BOOL Clip(const RECT* rect) { cursorHeld = rect != nullptr; return TRUE; }
EXECUTION_STATE Execution(EXECUTION_STATE state) { displayOn = (state & ES_DISPLAY_REQUIRED) != 0; return ES_CONTINUOUS; }
template <class... Args> int Connect(Args... args) { return connect ? connect() : (LiStartConnection)(args...); }
void Disconnect() { if (connect) disconnects++; else (LiStopConnection)(); }
SHORT Key(int vk) { return keys[vk & 0xFF] ? (SHORT)0x8000 : (SHORT)0; }
}  // namespace desktop
#define GetAsyncKeyState(vk) desktop::Key(vk)
#define GetKeyState(vk) desktop::Key(vk)
#define ShowWindow(window, how) TRUE
#define SetForegroundWindow(window) TRUE
#undef SetWindowsHookExW
#define SetWindowsHookExW(...) desktop::Hook()
#define UnhookWindowsHookEx(hook) desktop::Unhook()
#define ClipCursor(rect) desktop::Clip(rect)
#define SetCursorPos(x, y) TRUE
#define RegisterRawInputDevices(...) TRUE
#define GetForegroundWindow() desktop::foreground.load()
#define SetThreadExecutionState(state) desktop::Execution(state)
#define LiStartConnection(...) desktop::Connect(__VA_ARGS__)
#define LiStopConnection() desktop::Disconnect()

#include "../engine.cpp"

namespace {

int failures = 0;
#define CHECK(condition)                                                        \
    do {                                                                        \
        if (!(condition)) {                                                     \
            printf("    line %d: %s\n", __LINE__, #condition);                  \
            failures++;                                                         \
        }                                                                       \
    } while (false)

struct FakePlatform final : gbeam::CapturePlatform {
    int hooks = 0, cursorHeld = 0, displayOn = 0;
    bool hookWorks = true;
    std::vector<uint32_t> held;  // on this PC
    bool KeyIsDown(uint32_t vk) override { return std::find(held.begin(), held.end(), vk) != held.end(); }
    bool InstallKeyboardHook() override { hooks += hookWorks; return hookWorks; }
    void RemoveKeyboardHook() override { hooks--; }
    void HoldCursor(bool hold) override { cursorHeld = hold; }
    void KeepDisplayOn(bool on) override { displayOn += on ? 1 : -1; }
};

struct FakeSink final : gbeam::InputSink {
    std::string sent;
    void Key(uint32_t vk, bool down, uint8_t flags) override {
        sent += (down ? "+" : "-") + std::to_string(vk) + (flags & 0x10 ? "e " : " ");
    }
    void Button(int button, bool down) override { sent += (down ? "+b" : "-b") + std::to_string(button) + " "; }
};

void InputReleasesWhatWasPressed() {
    FakePlatform pc;
    FakeSink host;
    gbeam::CaptureSession session(pc, host);
    session.StreamStarted();
    session.Capture();
    CHECK(session.Key('A', true, false));
    CHECK(session.Key('A', true, false));  // auto-repeat
    CHECK(session.Key(0xA3, true, true));
    session.Button(1, true);
    host.sent.clear();
    session.Release();
    CHECK(host.sent == "-65 -163e -b1 ");
    CHECK(!session.Key('A', false, false));  // the real release is for this PC now
    session.Button(1, false);
    CHECK(host.sent == "-65 -163e -b1 ");
    session.Capture();
    session.Release();
    CHECK(host.sent == "-65 -163e -b1 ");  // nothing is released twice
}

void InputKeepsReleasesOfOldPresses() {
    FakePlatform pc;
    FakeSink host;
    gbeam::CaptureSession session(pc, host);
    session.StreamStarted();
    session.Capture();
    CHECK(!session.Key(0xA4, false, false));  // Alt was pressed on this PC before the capture
    session.Button(1, false);
    CHECK(host.sent.empty());
    session.Release();

    // Held before, and still repeating: it stays with this PC until it is released.
    pc.held = {0xA0, 0x10};
    session.Capture();
    CHECK(session.Modifiers() == session.kShift);
    CHECK(!session.Key(0xA0, true, false));
    CHECK(!session.Key(0xA0, false, false));
    CHECK(host.sent.empty() && session.Modifiers() == 0);
    CHECK(session.Key(0xA0, true, false));
    CHECK(host.sent == "+160 ");
}

void ShortcutsWorkWithTheKeysTheHostGot() {
    using gbeam::Shortcut;
    FakePlatform pc;  // Windows says that no key is down: the hook kept them all
    FakeSink host;
    gbeam::CaptureSession session(pc, host);
    gbeam::ShortcutKeys shortcuts;
    session.StreamStarted();
    session.Capture();
    session.Key(0xA2, true, false);
    CHECK(shortcuts.Key('Q', true, session.Modifiers()) == Shortcut::None);
    shortcuts.Key('Q', false, 0);
    session.Key(0xA4, true, false);
    session.Key(0xA1, true, false);
    CHECK(session.Modifiers() == 7);
    CHECK(shortcuts.Key('A', true, session.Modifiers()) == Shortcut::None);
    CHECK(shortcuts.Key('S', true, session.Modifiers()) == Shortcut::ToggleStats);
    CHECK(shortcuts.Key('S', true, session.Modifiers()) == Shortcut::Swallow);  // held down
    shortcuts.Key('S', false, session.Modifiers());
    CHECK(shortcuts.Key('S', true, session.Modifiers()) == Shortcut::ToggleStats);
    CHECK(shortcuts.Key('Z', true, session.Modifiers()) == Shortcut::ToggleCapture);
    session.Release();
    CHECK(session.Modifiers() == 0);
    CHECK(shortcuts.Key('Z', true, 7) == Shortcut::Swallow);  // the same press, now through the window
    shortcuts.FocusLost();
    CHECK(shortcuts.Key('Q', true, 7) == Shortcut::Quit);
}

void AltGrIsNotControl() {
    FakePlatform pc;
    FakeSink host;
    gbeam::CaptureSession session(pc, host);
    session.StreamStarted();
    session.Capture();
    CHECK(session.Key(0xA2, true, false, true));
    CHECK(session.Key(0xA5, true, true));
    CHECK(session.Key(0xA0, true, false));
    CHECK(session.Modifiers() == (session.kAlt | session.kShift));  // AltGr+Shift+S is a letter in Polish
    CHECK(session.Key(0xA2, true, false));  // Ctrl for real, on top
    CHECK(session.Modifiers() == 7);
}

void OnlyACutConnectionIsBroughtBack() {
    for (int code : {-1, 10053, 10054, 10060, 10065}) CHECK(gbeam::IsConnectionCut(code));
    for (int code : {0, 1, -100, -101, -102, -103, -104, -200, -201, 0x100, (int)0x80030023}) CHECK(!gbeam::IsConnectionCut(code));

    using Action = gbeam::LinkPolicy::Action;
    using Phase = gbeam::LinkPolicy::Phase;
    {
        gbeam::LinkPolicy link(true);
        link.Connected(0);
        CHECK(link.Terminated(-1, true, 5000) == Action::Reconnect);  // the first cut always gets one attempt
        CHECK(!link.Retry());
        CHECK(link.AttemptFailed(false) == Action::Ask);
        CHECK(link.Retry() && link.Current() == Phase::Reconnecting);
        link.Connected(20000);
        CHECK(link.Terminated(10054, true, 25000) == Action::Ask);  // back for 5 s only: no attempt by itself
        CHECK(link.Retry());
        link.Connected(30000);
        CHECK(link.Terminated(-1, true, 70000) == Action::Reconnect);  // 40 s: earned another
        link.Connected(71000);
        CHECK(link.Terminated(-100, false, 200000) == Action::Reconnect);  // came back without a picture
        CHECK(link.AttemptFailed(true) == Action::End);
        CHECK(!link.Retry());
    }
    {
        gbeam::LinkPolicy link(true);
        link.Connected(0);
        CHECK(link.Terminated(0, true, 5000) == Action::End);  // the host ended it
        CHECK(link.Terminated(-1, true, 6000) == Action::None);
    }
    {
        gbeam::LinkPolicy link(true);
        link.Connected(0);
        CHECK(link.Terminated(-1, false, 5000) == Action::End);  // never showed anything
    }
    {
        gbeam::LinkPolicy link(true);
        link.Connected(0);
        link.End();  // the user asked for the end, and the connection falls while it closes
        CHECK(link.Terminated(-1, true, 5000) == Action::None);
        CHECK(link.AttemptFailed(false) == Action::None && !link.Retry());
        link.Connected(6000);
        CHECK(link.Current() == Phase::Ended);
    }
    {
        gbeam::LinkPolicy link(false);
        link.Connected(0);
        CHECK(link.Terminated(-1, true, 5000) == Action::End);
    }
}

void NoticeSaysWhatHappens() {
    using gbeam::Notice;
    using Phase = gbeam::LinkPolicy::Phase;
    CHECK(gbeam::NoticeFor(Phase::Streaming, 0, false) == Notice::None);
    CHECK(gbeam::NoticeFor(Phase::Streaming, 1400, false) == Notice::None);  // a still desktop
    CHECK(gbeam::NoticeFor(Phase::Streaming, 100, true) == Notice::Poor);
    CHECK(gbeam::NoticeFor(Phase::Streaming, 3000, true) == Notice::NoSignal);
    CHECK(gbeam::NoticeFor(Phase::Reconnecting, 9000, true) == Notice::Reconnecting);
    CHECK(gbeam::NoticeFor(Phase::Lost, 9000, true) == Notice::Lost);
    CHECK(gbeam::NoticeFor(Phase::Connecting, 9000, false) == Notice::None);
    for (auto [width, height] : {std::pair{1280u, 720u}, {3840u, 2160u}, {320u, 400u}}) {
        auto card = gbeam::LayOutNotice(width, height, true);
        CHECK(card.card.left >= 0 && card.card.right <= width && card.card.top >= 0 && card.card.bottom <= height);
        CHECK(card.retry.right <= card.end.left && card.end.right <= card.card.right && card.end.bottom <= card.card.bottom);
        float x = (card.retry.left + card.retry.right) / 2, y = (card.retry.top + card.retry.bottom) / 2;
        CHECK(card.retry.Has(x, y) && !card.end.Has(x, y));
    }
}

std::string ReadAll(const std::wstring& path) {
    std::string text;
    if (FILE* file = _wfsopen(path.c_str(), L"rb", _SH_DENYNO)) {
        char buffer[4096];
        while (size_t read = fread(buffer, 1, sizeof(buffer), file)) text.append(buffer, read);
        fclose(file);
    }
    return text;
}

std::wstring TempFile(const wchar_t* name) {
    wchar_t folder[MAX_PATH];
    GetTempPathW(MAX_PATH, folder);
    return std::wstring(folder) + L"gbeam-engine-tests-" + std::to_wstring(GetCurrentProcessId()) + L"-" + name;
}

void RecordingIsWrittenAlongTheWay() {
    std::wstring path = TempFile(L"frames.csv");
    int opened = 0;
    auto open = [&] { opened++; return _wfsopen(path.c_str(), L"wb", _SH_DENYNO); };
    { gbeam::RecordingWriter nothing(open, "header\n", std::chrono::milliseconds(10)); Sleep(40); }
    CHECK(opened == 0);  // no lines, no file
    {
        gbeam::RecordingWriter recording(open, "header\n", std::chrono::milliseconds(10));
        recording.Add("one\n");
        for (int i = 0; i < 200 && ReadAll(path) != "header\none\n"; i++) Sleep(10);
        CHECK(ReadAll(path) == "header\none\n");  // there before the end
        recording.Add("two\n");
    }
    CHECK(ReadAll(path) == "header\none\ntwo\n");
    CHECK(opened == 1);
    _wremove(path.c_str());
    gbeam::RecordingWriter noDisk([]() -> FILE* { return nullptr; }, "header\n", std::chrono::milliseconds(1));
    for (int i = 0; i < 20; i++) { noDisk.Add("line\n"); Sleep(2); }  // and it closes
}

void CaptureHookOnlyWhileCaptured() {
    FakePlatform pc;
    FakeSink host;
    {
        gbeam::CaptureSession session(pc, host);
        session.Capture();  // still connecting
        CHECK(pc.hooks == 0 && pc.cursorHeld == 0 && !session.Captured());
        session.StreamStarted();
        CHECK(pc.hooks == 0);
        session.Capture();
        session.Capture();
        CHECK(pc.hooks == 1 && pc.cursorHeld == 1);
        session.Release();
        CHECK(pc.hooks == 0 && pc.cursorHeld == 0);
        session.Capture();
        session.StreamEnded();
        session.StreamEnded();
        CHECK(pc.hooks == 0 && pc.cursorHeld == 0);
        session.Capture();
        CHECK(pc.hooks == 0);
    }
    // A way out that forgets to say so.
    {
        gbeam::CaptureSession session(pc, host);
        session.StreamStarted();
        session.Capture();
    }
    CHECK(pc.hooks == 0 && pc.cursorHeld == 0 && pc.displayOn == 0);
    // Windows refuses the hook: the mouse still works and nothing is removed that is not there.
    pc.hookWorks = false;
    {
        gbeam::CaptureSession session(pc, host);
        session.StreamStarted();
        session.Capture();
        CHECK(session.Captured() && !session.HookInstalled());
    }
    CHECK(pc.hooks == 0 && pc.cursorHeld == 0);
}

void DisplayStaysOnOnlyWhileStreaming() {
    FakePlatform pc;
    FakeSink host;
    gbeam::CaptureSession session(pc, host);
    CHECK(pc.displayOn == 0);
    session.StreamStarted();
    session.StreamStarted();
    CHECK(pc.displayOn == 1);
    session.Capture();
    session.Release();
    CHECK(pc.displayOn == 1);
    session.StreamEnded();
    session.StreamEnded();
    CHECK(pc.displayOn == 0);
}

void PadGoesNeutralWithoutFocus() {
    gbeam::PadTracker pad;
    pad.Connected();
    gbeam::PadState held{0x1000, 255, 0, 32000, 0, 0, 0};
    CHECK(pad.Next(held, true) == held);
    CHECK(!pad.Next(held, true));
    CHECK(pad.Next(held, false) == gbeam::PadState{});
    CHECK(!pad.Next(held, false));
    CHECK(pad.Next(held, true) == held);  // still held when the focus comes back
    pad.Connected();
    CHECK(pad.Next({}, true) == gbeam::PadState{});  // a new controller is announced
}

void ConnectDoesNotBlockTheWindow() {
    std::atomic<bool> interrupted{false}, done{false};
    gbeam::Connector connector;
    auto start = std::chrono::steady_clock::now();
    auto elapsed = [&] { return std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count(); };
    connector.Start(
        [&] {
            std::this_thread::sleep_for(std::chrono::milliseconds(120));
            interrupted = false;  // as the library does when it starts: an early request is lost
            for (int i = 0; i < 500 && !interrupted; i++) std::this_thread::sleep_for(std::chrono::milliseconds(10));
            return interrupted ? -1 : 0;
        },
        [&] { done = true; });
    CHECK(elapsed() < 0.1);  // Start came back at once
    CHECK(!connector.Result());
    CHECK(connector.Finish([&] { interrupted = true; }) == -1);
    CHECK(elapsed() < 2);
    CHECK(done);
}

void ConnectResultDecidesTheEnd() {
    using gbeam::FinalResult;
    CHECK(FinalResult({0, std::nullopt, 0}, -200) == -200);  // stopped while connecting
    CHECK(FinalResult({0, 10060, 0}, -200) == 10060);
    CHECK(FinalResult({0, 0, 0}, -200) == 0);
    CHECK(FinalResult({0, 0, 1}, -200) == 0);  // the host closed it normally
    CHECK(FinalResult({0, 0, -1}, -200) == -1);
    CHECK(FinalResult({0, std::nullopt, -100}, -200) == -100);
    CHECK(FinalResult({-201, 0, -1}, -200) == -201);
    CHECK(FinalResult({-202, -1, 0}, -200) == -202);
}

struct FakeDecoder {
    std::vector<gbeam::Feed> feeds;
    std::vector<gbeam::Drain> outputs;
    bool outputType = true;
    int fed = 0, frames = 0;
    size_t next = 0;
    gbeam::Feed Feed() { return feeds[fed++]; }
    gbeam::Drain Next() {
        auto result = next < outputs.size() ? outputs[next++] : gbeam::Drain::NeedsInput;
        frames += result == gbeam::Drain::Frame;
        return result;
    }
    bool SelectOutput() { return outputType; }
};

void DecodeFailureAsksForAKeyFrame() {
    using gbeam::Drain;
    using gbeam::Feed;
    FakeDecoder good{{Feed::Taken}, {Drain::FormatChanged, Drain::Frame}};
    CHECK(gbeam::DecodeOne(good) && good.frames == 1);
    FakeDecoder full{{Feed::Full, Feed::Taken}, {Drain::Frame, Drain::NeedsInput, Drain::Frame}};
    CHECK(gbeam::DecodeOne(full) && full.frames == 2);
    FakeDecoder output{{Feed::Taken}, {Drain::Failed}};
    CHECK(!gbeam::DecodeOne(output));
    FakeDecoder fullThenFails{{Feed::Full, Feed::Taken}, {Drain::Failed}};
    CHECK(!gbeam::DecodeOne(fullThenFails));
    FakeDecoder type{{Feed::Taken}, {Drain::FormatChanged}, false};
    CHECK(!gbeam::DecodeOne(type));
    FakeDecoder input{{Feed::Failed}, {}};
    CHECK(!gbeam::DecodeOne(input));
}

void GpuLossIsRecognised() {
    CHECK(gbeam::IsDeviceLost(DXGI_ERROR_DEVICE_REMOVED, S_OK));
    CHECK(gbeam::IsDeviceLost(DXGI_ERROR_DEVICE_RESET, S_OK));
    CHECK(gbeam::IsDeviceLost(E_FAIL, DXGI_ERROR_DEVICE_HUNG));
    CHECK(!gbeam::IsDeviceLost(E_INVALIDARG, S_OK));
    CHECK(!gbeam::IsDeviceLost(DXGI_ERROR_INVALID_CALL, S_OK));
}

struct FakeAudio final : gbeam::AudioDevice {
    bool works = true, open = false;
    int opens = 0, writes = 0;
    uint32_t queued = 0;
    bool Open() override { opens++; return open = works; }
    void Close() override { open = false; }
    bool Queued(uint32_t& frames) override { frames = queued; return works; }
    uint32_t Capacity() override { return 2880; }
    bool Write(const int16_t*, uint32_t) override { writes += works; return works; }
};

void AudioComesBackAfterALostDevice() {
    FakeAudio device;
    gbeam::AudioPipe pipe(device, 1920);
    int16_t pcm[480]{};
    pipe.Play(pcm, 240, 0);
    CHECK(device.writes == 1);
    device.works = false;
    pipe.Play(pcm, 240, 5000);
    CHECK(!device.open);
    for (uint64_t now = 5005; now < 7000; now += 5) pipe.Play(pcm, 240, now);
    CHECK(device.opens >= 2 && device.opens <= 4);  // tried again, but not with every packet
    device.works = true;
    pipe.Play(pcm, 240, 9000);
    CHECK(device.open && device.writes == 2);
}

void AudioFollowsTheDefaultDevice() {
    FakeAudio device;
    gbeam::AudioPipe pipe(device, 1920);
    int16_t pcm[480]{};
    pipe.Play(pcm, 240, 0);
    pipe.DeviceChanged();
    pipe.Play(pcm, 240, 10);  // well inside the retry pause
    CHECK(device.opens == 2 && device.writes == 2);
    device.queued = 1921;
    pipe.Play(pcm, 240, 20);
    CHECK(device.writes == 2 && device.opens == 2);  // too much waiting: dropped, not reopened
}

void PictureKeepsItsProportions() {
    auto wide = gbeam::FitPicture(1920, 1080, 2000, 720);
    CHECK(wide.width == 1280 && wide.height == 720 && wide.left == 360 && wide.top == 0);
    auto tall = gbeam::FitPicture(1920, 1080, 800, 1000);
    CHECK(tall.width == 800 && tall.height == 450 && tall.left == 0 && tall.top == 275);
    gbeam::OutputSize size;
    CHECK(!size.ChangedFrom({1280, 720}));
    size.WindowIs(1280, 720);
    CHECK(!size.ChangedFrom({1280, 720}));
    size.WindowIs(800, 1000);
    CHECK((size.ChangedFrom({1280, 720}) == gbeam::OutputSize::Size{800, 1000}));
    size.WindowIs(0, 0);
    CHECK(!size.ChangedFrom({1280, 720}));
}

// An engine with its Direct3D side ready on a window that is never shown.
struct HiddenEngine {
    Engine engine;
    HiddenEngine(int width, int height) {
        g = &engine;
        engine.log = stdout;
        WNDCLASSEXW windowClass{sizeof(windowClass)};
        windowClass.lpfnWndProc = DefWindowProcW;
        windowClass.hInstance = GetModuleHandleW(nullptr);
        windowClass.lpszClassName = L"GBeamHiddenTest";
        RegisterClassExW(&windowClass);
        engine.hwnd = CreateWindowExW(WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW, windowClass.lpszClassName, L"", WS_POPUP, 0, 0, width, height,
                                      nullptr, nullptr, windowClass.hInstance, nullptr);
    }
    ~HiddenEngine() {
        DestroyWindow(engine.hwnd);
        g = nullptr;
    }
};

// What is on the back buffer at one point, as 0xAARRGGBB.
uint32_t PixelAt(UINT x, UINT y) {
    ComPtr<ID3D11Texture2D> back, staging;
    g->swapChain->GetBuffer(0, IID_PPV_ARGS(&back));
    D3D11_TEXTURE2D_DESC desc{};
    back->GetDesc(&desc);
    desc.Usage = D3D11_USAGE_STAGING;
    desc.BindFlags = 0;
    desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    desc.MiscFlags = 0;
    if (FAILED(g->device->CreateTexture2D(&desc, nullptr, &staging))) return 0;
    g->context->CopyResource(staging.Get(), back.Get());
    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (FAILED(g->context->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &mapped))) return 0;
    uint32_t pixel = *(const uint32_t*)((const BYTE*)mapped.pData + (size_t)y * mapped.RowPitch + (size_t)x * 4);
    g->context->Unmap(staging.Get(), 0);
    return pixel;
}

void PictureFollowsAResize() {
    HiddenEngine hidden(1280, 720);
    CHECK(InitDirect3D());
    g->videoWidth = 1920;
    g->videoHeight = 1080;
    g->videoFps = 60;
    g->live.width = 1920;
    g->live.height = 1080;
    g->live.fps = 60;

    // A white picture like the ones a decoder gives: NV12, padded to 1088 lines.
    std::vector<BYTE> white(1920 * 1088 * 3 / 2, 235);
    std::fill(white.begin() + 1920 * 1088, white.end(), (BYTE)128);
    D3D11_TEXTURE2D_DESC desc{1920, 1088, 1, 1, DXGI_FORMAT_NV12, {1, 0}, D3D11_USAGE_DEFAULT, D3D11_BIND_DECODER, 0, 0};
    D3D11_SUBRESOURCE_DATA data{white.data(), 1920, 0};
    Frame frame;
    CHECK(SUCCEEDED(g->device->CreateTexture2D(&desc, &data, &frame.texture)));

    CHECK(SUCCEEDED(DrawPicture(frame)));
    CHECK((PixelAt(640, 5) & 0xFF) > 200);  // fills 1280x720
    DrawOverlay();
    CHECK(SUCCEEDED(PresentPicture()));
    CHECK(FollowWindowSize() == S_FALSE);

    for (auto [width, height] : {std::pair{900u, 900u}, {1600u, 400u}, {1280u, 720u}}) {
        g->windowSize.WindowIs(width, height);
        CHECK(FollowWindowSize() == S_OK);
        CHECK(g->outWidth == width && g->outHeight == height);
        CHECK(SUCCEEDED(DrawPicture(frame)));
        CHECK((PixelAt(width / 2, height / 2) & 0xFF) > 200);
        if (width != 1280) CHECK((PixelAt(2, 2) & 0xFF) < 40);  // a black bar, not a stretched picture
        DrawOverlay();
        CHECK(SUCCEEDED(PresentPicture()));
    }
}

// Set GBEAM_TEST_PNG to a folder to look at what is drawn, in Spanish: the longest words.
void NoticesAreDrawnOverThePicture() {
    const wchar_t* texts[GB_TEXT_COUNT] = {
        L"Cuadros por segundo", L"El otro equipo", L"Red", L"Bitrate", L"Decodificar", L"Mostrar", L"Ritmo de cuadros", L"Cuadros perdidos",
        L"Estable", L"Bajo el objetivo", L"Conexi\u00F3n mala", L"Sin se\u00F1al",
        L"Se cort\u00F3 la conexi\u00F3n", L"Reconectando con el otro equipo\u2026",
        L"Se perdi\u00F3 la conexi\u00F3n", L"El juego puede seguir abierto en el otro equipo. Comprueba la red y prueba de nuevo.",
        L"Reintentar", L"Terminar"};
    HiddenEngine hidden(1280, 720);
    g->params.texts = texts;
    CHECK(InitDirect3D());
    g->videoWidth = g->live.width = 1920;
    g->videoHeight = g->live.height = 1080;
    g->videoFps = g->live.fps = 60;
    std::vector<BYTE> grey(1920 * 1080 * 3 / 2, 128);
    D3D11_TEXTURE2D_DESC desc{1920, 1080, 1, 1, DXGI_FORMAT_NV12, {1, 0}, D3D11_USAGE_DEFAULT, D3D11_BIND_DECODER, 0, 0};
    D3D11_SUBRESOURCE_DATA data{grey.data(), 1920, 0};
    Frame frame;
    CHECK(SUCCEEDED(g->device->CreateTexture2D(&desc, &data, &frame.texture)));

    wchar_t folder[MAX_PATH];
    bool save = GetEnvironmentVariableW(L"GBEAM_TEST_PNG", folder, MAX_PATH) > 0;
    auto draw = [&](gbeam::Notice notice, bool statistics, const wchar_t* name) {
        g->notice = notice;
        g->overlayVisible = statistics;
        CHECK(SUCCEEDED(DrawPicture(frame)));
        DrawOver();
        std::wstring prefix = std::wstring(folder) + L"\\" + name;
        g->params.dumpPrefix = prefix.c_str();
        if (save) DumpBackBuffer();
        g->params.dumpPrefix = nullptr;
    };
    draw(gbeam::Notice::None, false, L"none");
    const uint32_t bare = PixelAt(640, 32), corner = PixelAt(5, 700);
    draw(gbeam::Notice::Poor, false, L"poor");
    CHECK(PixelAt(570, 32) != bare && PixelAt(5, 700) == corner);  // with the statistics hidden
    draw(gbeam::Notice::NoSignal, true, L"no-signal");
    CHECK(PixelAt(570, 688) != bare);                              // out of the way of the statistics
    draw(gbeam::Notice::Reconnecting, true, L"reconnecting");
    CHECK((PixelAt(5, 700) & 0xFF) < (corner & 0xFF));             // the picture is darkened
    draw(gbeam::Notice::Lost, false, L"lost");
    auto card = gbeam::LayOutNotice(1280, 720, true);
    CHECK((PixelAt((UINT)card.retry.left + 12, (UINT)card.retry.top + 6) & 0xFF) > 200);  // the accent button
    g->params.texts = nullptr;
    draw(gbeam::Notice::Lost, true, L"no-texts");
}

void DecoderSupportIncludesH264() {
    int support = gb_decoder_support();
    printf("    this PC: 0x%x\n", support);
    CHECK(support == -1 || (support & VIDEO_FORMAT_H264));
}

void StopBeforeRunIsRemembered() {
    gb_prepare();
    gb_stop(GB_END_APP_CLOSING);
    CHECK(gStopRequested == GB_END_APP_CLOSING);
    GbStartParams params{};
    params.address = "127.0.0.1";
    params.appVersion = "7.1.431.-1";
    params.width = 1280;
    params.height = 720;
    CHECK(gb_run(&params) == GB_CANCELLED);
    gb_prepare();
    CHECK(!gStopRequested);
}

// The real protocol library against a host that accepts the connection and never answers.
void InterruptReachesTheProtocolLibrary() {
    WSADATA wsa;
    WSAStartup(MAKEWORD(2, 2), &wsa);
    SOCKET listener = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    int length = sizeof(address);
    CHECK(bind(listener, (sockaddr*)&address, sizeof(address)) == 0);
    CHECK(listen(listener, 4) == 0);
    getsockname(listener, (sockaddr*)&address, &length);
    std::string url = "rtsp://127.0.0.1:" + std::to_string(ntohs(address.sin_port));

    SERVER_INFORMATION server;
    LiInitializeServerInformation(&server);
    server.address = "127.0.0.1";
    server.serverInfoAppVersion = "7.1.431.-1";
    server.rtspSessionUrl = url.c_str();
    server.serverCodecModeSupport = 1;
    STREAM_CONFIGURATION config;
    LiInitializeStreamConfiguration(&config);
    config.width = 1280;
    config.height = 720;
    config.fps = 60;
    config.bitrate = 10000;
    config.packetSize = 1392;
    config.audioConfiguration = AUDIO_CONFIGURATION_STEREO;
    config.supportedVideoFormats = VIDEO_FORMAT_H264;
    CONNECTION_LISTENER_CALLBACKS callbacks;
    LiInitializeConnectionCallbacks(&callbacks);

    gbeam::Connector connector;
    auto start = std::chrono::steady_clock::now();
    connector.Start([&] { return LiStartConnection(&server, &config, &callbacks, nullptr, nullptr, nullptr, 0, nullptr, 0); }, [] {});
    std::this_thread::sleep_for(std::chrono::seconds(1));
    CHECK(!connector.Result());  // blocked, and this thread is free
    CHECK(connector.Finish(LiInterruptConnection) != 0);
    double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
    printf("    the library let go after %.1f s\n", seconds);
    CHECK(seconds < 17);
    closesocket(listener);
    WSACleanup();
}

// gb_run() on a thread of its own, as the app calls it.
std::atomic<int> resumes{0}, resumesGivenUp{0};
std::function<int(GbSession*)> resumeAnswer;
int32_t FakeResume(GbSession* session) {
    if (!session) { resumesGivenUp++; return 0; }
    resumes++;
    return resumeAnswer(session);
}

struct RunningEngine {
    std::atomic<int> result{INT_MIN};
    std::wstring stats = TempFile(L"summary.json");
    std::chrono::steady_clock::time_point ended;
    std::thread thread;
    HWND window = nullptr;

    explicit RunningEngine(bool canResume = false) {
        resumes = resumesGivenUp = 0;
        desktop::hooksInstalled = 0;
        desktop::disconnects = 0;
        gb_prepare();
        thread = std::thread([this, canResume] {
            GbStartParams params{};
            params.address = "127.0.0.1";
            params.appVersion = "7.1.431.-1";
            params.serverCodecModeSupport = 1;
            params.width = 1280;
            params.height = 720;
            params.fps = 60;
            params.bitrateKbps = 10000;
            params.videoFormats = VIDEO_FORMAT_H264;
            params.statsPath = stats.c_str();
            params.resume = canResume ? FakeResume : nullptr;
            result = gb_run(&params);
            ended = std::chrono::steady_clock::now();
        });
        for (int i = 0; i < 500 && !window; i++) {
            Sleep(10);
            std::lock_guard<std::mutex> lock(gMutex);
            if (g && g->running) window = g->hwnd;
        }
        CHECK(window);
    }
    ~RunningEngine() {
        if (thread.joinable()) thread.join();
        _wremove(stats.c_str());
    }

    // Runs something on the window's thread, where the engine keeps its state.
    void OnWindow(std::function<void()> what) {
        static std::function<void()> work;
        static WNDPROC original;
        work = std::move(what);
        original = (WNDPROC)SetWindowLongPtrW(window, GWLP_WNDPROC, (LONG_PTR)(WNDPROC)[](HWND hwnd, UINT message, WPARAM w, LPARAM l) -> LRESULT {
            if (message != WM_APP + 50) return CallWindowProcW(original, hwnd, message, w, l);
            work();
            return 0;
        });
        SendMessageW(window, WM_APP + 50, 0, 0);
        if (IsWindow(window)) SetWindowLongPtrW(window, GWLP_WNDPROC, (LONG_PTR)original);
    }

    bool Is(gbeam::LinkPolicy::Phase phase) {
        return Until([&] { bool yes = false; OnWindow([&] { yes = g->link.Current() == phase; }); return yes; });
    }

    // What summary.json says once it has ended.
    bool Says(const char* text) { return ReadAll(stats).find(text) != std::string::npos; }

    // Waits for something the engine does on its own threads.
    static bool Until(const std::function<bool()>& what) {
        for (int i = 0; i < 300; i++) {
            if (what()) return true;
            Sleep(10);
        }
        return false;
    }
    int Join() {
        bool ended = Until([this] { return result != INT_MIN; });
        CHECK(ended);
        if (!ended) gb_stop(GB_END_APP_BUTTON);  // the test has failed already: do not hang on top
        thread.join();
        return result;
    }
};

void NothingIsHeld() {
    CHECK(desktop::hooks == 0);
    CHECK(!desktop::cursorHeld);
    CHECK(desktop::displayOn == 0);
}

void RunAnswersAndCancelsWhileConnecting() {
    std::atomic<bool> release{false};
    desktop::connect = [&] {
        for (int i = 0; i < 1000 && !release; i++) Sleep(10);
        return -1;
    };
    {
        RunningEngine engine;
        DWORD_PTR ignored;
        for (int i = 0; i < 5; i++) {
            CHECK(SendMessageTimeoutW(engine.window, WM_NULL, 0, 0, SMTO_ABORTIFHUNG, 200, &ignored));
            Sleep(20);
        }
        CHECK(desktop::hooksInstalled == 0);
        gb_stop(GB_END_APP_BUTTON);
        CHECK(RunningEngine::Until([&] { return !IsWindow(engine.window); }));  // gone although the host still keeps us waiting
        CHECK(engine.result == INT_MIN);
        release = true;
        CHECK(engine.Join() == GB_CANCELLED);
    }
    NothingIsHeld();
    CHECK(desktop::disconnects == 0);
    desktop::connect = nullptr;
}

void RunReportsAFailedConnection() {
    desktop::connect = [] { Sleep(300); return 10060; };
    {
        RunningEngine engine;
        CHECK(engine.Join() == 10060);
        CHECK(engine.Says("\"endedBy\": \"connect-failed\""));
    }
    NothingIsHeld();
    desktop::connect = nullptr;
}

void PressInHook(DWORD vk, bool down, DWORD scan = 0) {
    KBDLLHOOKSTRUCT key{vk, scan, 0, 0, 0};
    KeyboardHook(HC_ACTION, down ? WM_KEYDOWN : WM_KEYUP, (LPARAM)&key);
}

// A stream that connects and captures, ended in one of several ways.
void RunLetsGoWhen(const std::function<void(RunningEngine&)>& end, int expected, const char* endedBy) {
    std::atomic<bool> go{false};
    desktop::connect = [&] {
        while (!go) Sleep(5);
        return 0;
    };
    {
        RunningEngine engine(true);
        desktop::foreground = engine.window;
        go = true;
        CHECK(RunningEngine::Until([] { return desktop::hooks == 1; }));
        CHECK(desktop::cursorHeld && desktop::displayOn == 1);
        PostMessageW(engine.window, WM_ACTIVATE, WA_INACTIVE, 0);
        CHECK(RunningEngine::Until([] { return desktop::hooks == 0; }));
        CHECK(!desktop::cursorHeld && desktop::displayOn == 1);
        PostMessageW(engine.window, WM_ACTIVATE, WA_ACTIVE, 0);
        CHECK(RunningEngine::Until([] { return desktop::hooks == 1; }));
        end(engine);
        CHECK(engine.Join() == expected);
        CHECK(engine.Says((std::string("\"endedBy\": \"") + endedBy + "\"").c_str()));
    }
    NothingIsHeld();
    CHECK(desktop::disconnects == 1);
    CHECK(resumes == 0);  // none of these is a cut
    desktop::foreground = nullptr;
    desktop::connect = nullptr;
}

void RunLetsGoOnEveryWayOut() {
    RunLetsGoWhen([](RunningEngine&) { gb_stop(GB_END_APP_BUTTON); }, 0, "app-button");
    RunLetsGoWhen([](RunningEngine&) { gb_stop(GB_END_APP_CLOSING); }, 0, "app-closing");
    RunLetsGoWhen([](RunningEngine& e) { PostMessageW(e.window, WM_CLOSE, 0, 0); }, 0, "window");
    RunLetsGoWhen([](RunningEngine& e) { e.OnWindow([] { g->connectionFrames = 1; }); ConnectionTerminated(0); }, 0, "host");
    RunLetsGoWhen([](RunningEngine&) { ConnectionTerminated(-100); }, -100, "host");
    RunLetsGoWhen([](RunningEngine&) { ConnectionTerminated(-1); }, -1, "connection-lost");  // before any picture
    RunLetsGoWhen([](RunningEngine&) { EndStream(GB_ERROR_GPU_LOST, "test"); }, GB_ERROR_GPU_LOST, "error");
    // Ctrl+Alt+Shift+Q with the mouse captured, while Windows says that none of them is down.
    RunLetsGoWhen([](RunningEngine& e) {
        e.OnWindow([] { for (DWORD vk : {0xA2, 0xA4, 0xA0, (int)'Q'}) PressInHook(vk, true); });
    }, 0, "shortcut");
}

void ShortcutZIsNotRepeated() {
    desktop::connect = [] { return 0; };
    {
        RunningEngine engine;
        desktop::foreground = engine.window;
        CHECK(engine.Is(gbeam::LinkPolicy::Phase::Streaming));
        engine.OnWindow([] { SetCaptured(true, "test"); });
        CHECK(desktop::hooks == 1);
        engine.OnWindow([] { for (DWORD vk : {0xA2, 0xA4, 0xA0, (int)'Z'}) PressInHook(vk, true); });
        CHECK(RunningEngine::Until([] { return desktop::hooks == 0; }));
        // Z is still held: Windows repeats it, now to the window.
        for (int vk : {VK_CONTROL, VK_MENU, VK_SHIFT}) desktop::keys[vk] = true;
        for (int i = 0; i < 5; i++) SendMessageW(engine.window, WM_SYSKEYDOWN, 'Z', 0);
        Sleep(50);
        CHECK(desktop::hooks == 0);
        SendMessageW(engine.window, WM_SYSKEYUP, 'Z', 0);
        SendMessageW(engine.window, WM_SYSKEYDOWN, 'Z', 0);
        CHECK(RunningEngine::Until([] { return desktop::hooks == 1; }));
        for (int vk : {VK_CONTROL, VK_MENU, VK_SHIFT}) desktop::keys[vk] = false;
        gb_stop(GB_END_APP_BUTTON);
        CHECK(engine.Join() == 0);
    }
    NothingIsHeld();
    desktop::foreground = nullptr;
    desktop::connect = nullptr;
}

// Cuts a stream that was showing a picture.
void Cut(RunningEngine& engine, int code = -1) {
    CHECK(engine.Is(gbeam::LinkPolicy::Phase::Streaming));
    engine.OnWindow([] { g->connectionFrames = 1; });
    ConnectionTerminated(code);
}

void ACutConnectionComesBack() {
    using Phase = gbeam::LinkPolicy::Phase;
    std::atomic<int> connects{0}, connectAnswer{0};
    std::atomic<bool> hold{false};
    desktop::connect = [&] {
        connects++;
        while (hold) Sleep(5);
        return connectAnswer.load();
    };
    resumeAnswer = [](GbSession* session) {
        strcpy_s(session->rtspSessionUrl, "rtsp://127.0.0.1:1");
        memset(session->riKey, 7, 16);
        session->riKeyId = 0x01020304;
        return 0;
    };
    {
        RunningEngine engine(true);
        desktop::foreground = engine.window;
        CHECK(engine.Is(Phase::Streaming));
        engine.OnWindow([] { SetCaptured(true, "test"); });
        CHECK(desktop::hooks == 1);

        hold = true;
        Cut(engine);
        CHECK(engine.Is(Phase::Reconnecting));
        CHECK(desktop::hooks == 0 && !desktop::cursorHeld);  // this PC's again while there is no host
        CHECK(IsWindow(engine.window) && g->notice == gbeam::Notice::Reconnecting);
        CHECK(RunningEngine::Until([&] { return connects == 2; }));
        CHECK(resumes == 1 && desktop::disconnects == 1);
        CHECK(std::string(g->server.rtspSessionUrl) == "rtsp://127.0.0.1:1");
        CHECK(g->config.remoteInputAesKey[15] == 7 && g->config.remoteInputAesIv[0] == 1 && g->config.remoteInputAesIv[3] == 4);
        hold = false;
        CHECK(engine.Is(Phase::Streaming));
        CHECK(desktop::hooks == 1);  // and the game goes on
        CHECK(g->notice == gbeam::Notice::None);

        // It falls again at once: now the user is asked.
        Cut(engine, 10054);
        CHECK(engine.Is(Phase::Lost));
        Sleep(50);
        CHECK(resumes == 1 && g->notice == gbeam::Notice::Lost);
        connectAnswer = 10060;
        SendMessageW(engine.window, WM_KEYDOWN, VK_RETURN, 0);
        CHECK(RunningEngine::Until([&] { return connects == 3; }));
        CHECK(engine.Is(Phase::Lost));
        connectAnswer = 0;
        RECT client;
        GetClientRect(engine.window, &client);
        auto card = gbeam::LayOutNotice(client.right, client.bottom, true);
        SendMessageW(engine.window, WM_LBUTTONUP, 0, MAKELPARAM((int)card.card.left + 2, (int)card.card.top + 2));  // not a button
        CHECK(engine.Is(Phase::Lost));
        SendMessageW(engine.window, WM_LBUTTONUP, 0, MAKELPARAM((int)card.retry.left + 5, (int)card.retry.top + 5));
        CHECK(engine.Is(Phase::Streaming));
        CHECK(resumes == 3);

        Cut(engine);
        CHECK(engine.Is(Phase::Lost));
        SendMessageW(engine.window, WM_LBUTTONUP, 0, MAKELPARAM((int)card.end.left + 5, (int)card.end.top + 5));
        CHECK(engine.Join() == -1);  // it was cut, and the user left it there
        CHECK(engine.Says("\"endedBy\": \"window\", \"reconnections\": 2"));
    }
    NothingIsHeld();
    desktop::foreground = nullptr;
    desktop::connect = nullptr;
}

void ACutConnectionWithTheAppClosedEnds() {
    desktop::connect = [] { return 0; };
    resumeAnswer = [](GbSession*) { return GB_ERROR_APP_GONE; };
    {
        RunningEngine engine(true);
        Cut(engine);
        CHECK(engine.Join() == GB_ERROR_APP_GONE);
        CHECK(engine.Says("\"endedBy\": \"error\""));
        CHECK(resumes == 1);
    }
    NothingIsHeld();
    desktop::connect = nullptr;
}

void TheUserCanEndWhileItReconnects() {
    std::atomic<int> connects{0};
    desktop::connect = [&] { connects++; return 0; };
    resumeAnswer = [](GbSession*) {
        for (int i = 0; i < 1000 && resumesGivenUp == 0; i++) Sleep(10);
        return 1;
    };
    {
        RunningEngine engine(true);
        Cut(engine);
        CHECK(RunningEngine::Until([] { return resumes == 1; }));
        auto start = std::chrono::steady_clock::now();
        gb_stop(GB_END_APP_BUTTON);
        CHECK(engine.Join() == -1);
        CHECK(std::chrono::steady_clock::now() - start < std::chrono::seconds(2));
        CHECK(engine.Says("\"endedBy\": \"app-button\""));
        CHECK(connects == 1);
    }
    NothingIsHeld();
    desktop::connect = nullptr;
}

}  // namespace

int main(int argc, char** argv) {
    setvbuf(stdout, nullptr, _IONBF, 0);
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);  // as the app: sizes in real pixels
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    const struct { const char* name; void (*run)(); } tests[] = {
        {"input: releases what was pressed", InputReleasesWhatWasPressed},
        {"input: keeps releases of old presses", InputKeepsReleasesOfOldPresses},
        {"input: shortcuts work with the keys the host got", ShortcutsWorkWithTheKeysTheHostGot},
        {"input: AltGr is not Ctrl", AltGrIsNotControl},
        {"link: only a cut connection is brought back", OnlyACutConnectionIsBroughtBack},
        {"notice: says what happens", NoticeSaysWhatHappens},
        {"notice: is drawn over the picture", NoticesAreDrawnOverThePicture},
        {"recording: is written along the way", RecordingIsWrittenAlongTheWay},
        {"capture: hook only while captured", CaptureHookOnlyWhileCaptured},
        {"display: stays on only while streaming", DisplayStaysOnOnlyWhileStreaming},
        {"pad: neutral without focus", PadGoesNeutralWithoutFocus},
        {"connect: does not block the window", ConnectDoesNotBlockTheWindow},
        {"connect: result decides the end", ConnectResultDecidesTheEnd},
        {"decode: failure asks for a key frame", DecodeFailureAsksForAKeyFrame},
        {"gpu: loss is recognised", GpuLossIsRecognised},
        {"audio: comes back after a lost device", AudioComesBackAfterALostDevice},
        {"audio: follows the default device", AudioFollowsTheDefaultDevice},
        {"picture: keeps its proportions", PictureKeepsItsProportions},
        {"picture: follows a resize", PictureFollowsAResize},
        {"codec: decoder support includes H.264", DecoderSupportIncludesH264},
        {"stop: before run is remembered", StopBeforeRunIsRemembered},
        {"run: answers and cancels while connecting", RunAnswersAndCancelsWhileConnecting},
        {"run: reports a failed connection", RunReportsAFailedConnection},
        {"run: lets go on every way out", RunLetsGoOnEveryWayOut},
        {"run: Z is not repeated", ShortcutZIsNotRepeated},
        {"run: a cut connection comes back", ACutConnectionComesBack},
        {"run: a cut connection with the app closed ends", ACutConnectionWithTheAppClosedEnds},
        {"run: the user can end while it reconnects", TheUserCanEndWhileItReconnects},
        {"stop: interrupt reaches the protocol library", InterruptReachesTheProtocolLibrary},
    };
    int failed = 0, ran = 0;
    for (const auto& test : tests) {
        if (argc > 1 && !strstr(test.name, argv[1])) continue;
        int before = failures;
        test.run();
        bool ok = failures == before;
        printf("%s  %s\n", ok ? "ok  " : "FAIL", test.name);
        fflush(stdout);
        ran++;
        failed += !ok;
    }
    printf("%d tests, %d failed\n", ran, failed);
    return failed || !ran ? 1 : 0;
}
