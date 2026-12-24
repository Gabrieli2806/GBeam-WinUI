// What this PC has pressed on the host, and who owns the keyboard and mouse. No Win32 here, so
// tests\engine_tests.cpp runs it against fakes: no real hook, no real cursor.
#pragma once
#include <array>
#include <cstdint>
#include <optional>

namespace gbeam {

// Where input goes: the protocol library in the engine.
struct InputSink {
    virtual void Key(uint32_t vk, bool down, uint8_t flags) = 0;
    virtual void Button(int button, bool down) = 0;

protected:
    ~InputSink() = default;
};

// What capturing does to this PC.
struct CapturePlatform {
    virtual bool InstallKeyboardHook() = 0;
    virtual void RemoveKeyboardHook() = 0;
    virtual void HoldCursor(bool hold) = 0;
    virtual void KeepDisplayOn(bool on) = 0;
    virtual bool KeyIsDown(uint32_t vk) = 0;  // on this PC, right now

protected:
    ~CapturePlatform() = default;
};

// The keyboard hook exists only while a stream is running and has the input. Whatever was sent as
// pressed is sent as released when the input is let go, because the real release goes elsewhere.
// Everything here happens on the window's thread.
//
// It also is the one that knows which modifiers are held: Windows does not count a key that the hook
// kept for the host, so GetAsyncKeyState() cannot be asked about it.
class CaptureSession {
public:
    static constexpr uint8_t kShift = 0x01, kControl = 0x02, kAlt = 0x04, kMeta = 0x08;  // MODIFIER_* of the protocol
    static constexpr uint8_t kExtendedFlag = 0x10;                                       // MODIFIER_EXTENDED
    static constexpr int kButtons = 8;

    CaptureSession(CapturePlatform& platform, InputSink& sink) : platform_(platform), sink_(sink) {}
    ~CaptureSession() { StreamEnded(); }
    CaptureSession(const CaptureSession&) = delete;
    CaptureSession& operator=(const CaptureSession&) = delete;

    bool Streaming() const { return streaming_; }
    bool Captured() const { return captured_; }
    bool HookInstalled() const { return hooked_; }

    void StreamStarted() {
        if (streaming_) return;
        streaming_ = true;
        platform_.KeepDisplayOn(true);
    }

    // Safe to call from every way out, any number of times.
    void StreamEnded() {
        Release();
        if (!streaming_) return;
        streaming_ = false;
        platform_.KeepDisplayOn(false);
    }

    void Capture() {
        if (!streaming_ || captured_) return;
        // Keys already held belong to this PC until they are released: the host never saw them pressed.
        // 0x10 to 0x12 are "either Shift, Ctrl or Alt"; the hook only talks about the left and right ones.
        for (uint32_t vk = 8; vk < local_.size(); vk++) local_[vk] = (vk < 0x10 || vk > 0x12) && platform_.KeyIsDown(vk);
        hooked_ = platform_.InstallKeyboardHook();
        captured_ = true;
        platform_.HoldCursor(true);
    }

    void Release() {
        if (!captured_) return;
        captured_ = false;
        if (hooked_) platform_.RemoveKeyboardHook();
        hooked_ = false;
        platform_.HoldCursor(false);
        local_.fill(false);
        for (uint32_t vk = 0; vk < keys_.size(); vk++) {
            if (!keys_[vk].down) continue;
            keys_[vk].down = false;
            sink_.Key(vk, false, keys_[vk].extended);
        }
        for (int button = 0; button < kButtons; button++) {
            if (!buttons_[button]) continue;
            buttons_[button] = false;
            sink_.Button(button, false);
        }
    }

    // MODIFIER_* for what is held, sent to the host or not.
    uint8_t Modifiers() const {
        auto held = [this](uint32_t vk) { return local_[vk] || (keys_[vk].down && !keys_[vk].phantom); };
        uint8_t modifiers = 0;
        if (held(0xA0) || held(0xA1)) modifiers |= kShift;
        if (held(0xA2) || held(0xA3)) modifiers |= kControl;
        if (held(0xA4) || held(0xA5)) modifiers |= kAlt;
        if (held(0x5B) || held(0x5C)) modifiers |= kMeta;
        return modifiers;
    }

    // True when the key went to the host, so this PC must not see it. `phantom` is the left Ctrl that
    // Windows makes up for AltGr: the host gets it as always, but nobody is holding Ctrl.
    bool Key(uint32_t vk, bool down, bool extended, bool phantom = false) {
        if (!captured_ || vk >= keys_.size()) return false;
        if (local_[vk]) {
            local_[vk] = down;  // an auto-repeat or the release of a key pressed before the capture
            return false;
        }
        if (!down && !keys_[vk].down) return false;
        keys_[vk] = {down, phantom, static_cast<uint8_t>(extended ? kExtendedFlag : 0)};
        sink_.Key(vk, down, Modifiers() | keys_[vk].extended);
        return true;
    }

    void Button(int button, bool down) {
        if (!captured_ || button < 0 || button >= kButtons) return;
        if (!down && !buttons_[button]) return;
        buttons_[button] = down;
        sink_.Button(button, down);
    }

private:
    struct HeldKey {
        bool down = false, phantom = false;
        uint8_t extended = 0;
    };

    CapturePlatform& platform_;
    InputSink& sink_;
    bool streaming_ = false, captured_ = false, hooked_ = false;
    std::array<HeldKey, 256> keys_{};  // what the host has pressed
    std::array<bool, 256> local_{};    // pressed before the capture
    std::array<bool, kButtons> buttons_{};
};

enum class Shortcut { None, Swallow, Quit, ToggleCapture, ToggleStats };

// Our own shortcuts, all on Ctrl+Alt+Shift: Q quits, Z frees or grabs the mouse, S toggles the statistics.
// The same press can come through the hook and, once the hook is gone, through the window: holding Z
// must not free and grab the mouse over and over.
class ShortcutKeys {
public:
    Shortcut Key(uint32_t vk, bool down, uint8_t modifiers) {
        if (!down) {
            if (vk == fired_) fired_ = 0;
            return Shortcut::None;
        }
        if (vk == fired_) return Shortcut::Swallow;
        const uint8_t all = CaptureSession::kControl | CaptureSession::kAlt | CaptureSession::kShift;
        if ((modifiers & all) != all) return Shortcut::None;
        Shortcut shortcut = vk == 'Q' ? Shortcut::Quit : vk == 'Z' ? Shortcut::ToggleCapture : vk == 'S' ? Shortcut::ToggleStats : Shortcut::None;
        if (shortcut != Shortcut::None) fired_ = vk;
        return shortcut;
    }

    void FocusLost() { fired_ = 0; }  // the release will not be seen

private:
    uint32_t fired_ = 0;
};

struct PadState {
    uint32_t buttons = 0;
    uint8_t leftTrigger = 0, rightTrigger = 0;
    int16_t leftX = 0, leftY = 0, rightX = 0, rightY = 0;
    bool operator==(const PadState&) const = default;
};

// One controller. The host is sent the real state while our window has the focus and a neutral one
// while it does not, and only when that differs from what it was sent last.
class PadTracker {
public:
    void Connected() { sent_.reset(); }

    std::optional<PadState> Next(const PadState& real, bool focused) {
        PadState wanted = focused ? real : PadState{};
        if (sent_ && *sent_ == wanted) return std::nullopt;
        sent_ = wanted;
        return wanted;
    }

private:
    std::optional<PadState> sent_;
};

}  // namespace gbeam
