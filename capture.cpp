// Shared UI adapter for the NLS speech worker.
// Never changes Displayer objects or calls a speech engine in an application.
#include <atomic>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <memory>
#include <string>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#ifdef NLS_AUDIO_ONLY
#include "headphones.h"
#endif

// Recent libstdc++ headers use this newer libc hint. The reader has glibc 2.26;
// keep reference counting atomic and keep this compatibility symbol private.
#if defined(__arm__) && defined(__GLIBC__)
extern "C" {
__attribute__((visibility("hidden"))) char __libc_single_threaded = 0;
}
#endif

#ifndef NLS_AUDIO_ONLY
static thread_local unsigned keyboard_sequence __attribute__((tls_model("initial-exec"))) = 0;
// Each key event the app receives; a navigation echo repeated within one key
// is said once. Key events may arrive on another thread than the echoes.
static std::atomic<unsigned> key_generation{0};
#endif

static bool capture(unsigned char kind, const char *text, std::size_t size,
                    unsigned char flags = 0) noexcept {
    const int saved_errno = errno;
    bool delivered = false;
    if (size) {
        const char *path = std::getenv("NLS_AUDIO_CAPTURE_SOCKET");
        if (!path || !*path) path = "/run/nls-audio/capture.sock";
        sockaddr_un address{};
        address.sun_family = AF_UNIX;
        const std::size_t path_size = strnlen(path, sizeof(address.sun_path));
        if (path_size < sizeof(address.sun_path)) {
            std::memcpy(address.sun_path, path, path_size + 1);
            const int fd = socket(AF_UNIX, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
            if (fd >= 0) {
                if (size > 4096) {
                    size = 4096;
                    while (size && (static_cast<unsigned char>(text[size]) & 0xc0) == 0x80)
                        --size;
                }
                unsigned char packet[4108] = {'N', 'L', 'A', '1', kind, flags, 0, 0};
                const std::uint32_t pid = static_cast<std::uint32_t>(getpid());
                for (unsigned i = 0; i < 4; ++i) packet[8 + i] = (pid >> (i * 8)) & 0xff;
                std::memcpy(packet + 12, text, size);
                delivered = sendto(fd, packet, 12 + size, MSG_DONTWAIT | MSG_NOSIGNAL,
                             reinterpret_cast<const sockaddr *>(&address),
                             offsetof(sockaddr_un, sun_path) + path_size + 1) == static_cast<ssize_t>(12 + size);
#ifndef NLS_AUDIO_ONLY
                if (delivered && (kind == 2 || kind == 6 || kind == 7)) ++keyboard_sequence;
#endif
                close(fd);
            }
        }
    }
    errno = saved_errno;
    return delivered;
}

#ifndef NLS_AUDIO_ONLY
// Kind 14 stops the worker's queues; byte 6 255 is every queue.
static bool stop_speech() noexcept {
    const int saved_errno = errno;
    const char *path = std::getenv("NLS_AUDIO_CAPTURE_SOCKET");
    if (!path || !*path) path = "/run/nls-audio/capture.sock";
    sockaddr_un address{};
    address.sun_family = AF_UNIX;
    const std::size_t path_size = strnlen(path, sizeof(address.sun_path));
    bool delivered = false;
    if (path_size < sizeof(address.sun_path)) {
        std::memcpy(address.sun_path, path, path_size + 1);
        const int fd = socket(AF_UNIX, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
        if (fd >= 0) {
            unsigned char packet[12] = {'N', 'L', 'A', '1', 14, 0, 255, 0};
            delivered = sendto(fd, packet, sizeof packet, MSG_DONTWAIT | MSG_NOSIGNAL,
                               reinterpret_cast<const sockaddr *>(&address),
                               offsetof(sockaddr_un, sun_path) + path_size + 1) == sizeof packet;
            close(fd);
        }
    }
    errno = saved_errno;
    return delivered;
}
static bool firmware_speaks() noexcept;
#endif

#ifndef NLS_AUDIO_ONLY
static bool capture_character(unsigned char kind, wchar_t character) noexcept {
    const auto value = static_cast<std::uint32_t>(character);
    if (!value || value > 0x10ffff || (value >= 0xd800 && value <= 0xdfff)) return false;
    char text[4];
    std::size_t size;
    if (value < 0x80) {
        text[0] = value; size = 1;
    } else if (value < 0x800) {
        text[0] = 0xc0 | (value >> 6); text[1] = 0x80 | (value & 0x3f); size = 2;
    } else if (value < 0x10000) {
        text[0] = 0xe0 | (value >> 12); text[1] = 0x80 | ((value >> 6) & 0x3f);
        text[2] = 0x80 | (value & 0x3f); size = 3;
    } else {
        text[0] = 0xf0 | (value >> 18); text[1] = 0x80 | ((value >> 12) & 0x3f);
        text[2] = 0x80 | ((value >> 6) & 0x3f); text[3] = 0x80 | (value & 0x3f); size = 4;
    }
    return capture(kind, text, size);
}
#endif

extern "C" bool base_key(void *, const void *)
    asm("_ZN7BaseApp20handleKeyCombinationERK19KeyCombinationEvent");
#ifdef NLS_AUDIO_ONLY
static bool audio_client() noexcept {
    const int saved_errno = errno;
    static const bool present =
        dlsym(RTLD_NEXT, "_ZN14libaudioclient20DBusAudioServerProxy15hasActiveOutputEv") != nullptr;
    errno = saved_errno;
    return present;
}
#endif
#ifndef NLS_AUDIO_ONLY
extern "C" void app_key(void *, const void *) asm("_ZN7BaseApp5onKeyERKN4Keys5EventE");
extern "C" void app_key(void *app, const void *event) {
    using Handler = void (*)(void *, const void *);
    const int saved_errno = errno;
    const auto original = reinterpret_cast<Handler>(dlsym(RTLD_NEXT, "_ZN7BaseApp5onKeyERKN4Keys5EventE"));
    errno = saved_errno;
    ++key_generation;
    if (original) original(app, event);
}
#endif

extern "C" bool base_key(void *app, const void *event) {
    using Value = unsigned (*)(const void *);
    using Predicate = bool (*)(const void *);
#ifndef NLS_AUDIO_ONLY
    using State = int (*)(const void *);
#endif
    using Handler = bool (*)(void *, const void *);
    const auto value = reinterpret_cast<Value>(dlsym(RTLD_NEXT, "_ZNK19KeyCombinationEvent7toValueEv"));
    const auto is_character = reinterpret_cast<Predicate>(dlsym(RTLD_NEXT, "_ZNK19KeyCombinationEvent6isCharEv"));
#ifndef NLS_AUDIO_ONLY
    const auto state = reinterpret_cast<State>(dlsym(RTLD_NEXT, "_ZNK19KeyCombinationEvent8getStateEv"));
#endif
    if (value && is_character && !is_character(event)) {
        // Values verified with the installed library's shortcut parser.
        const unsigned key = value(event);
        // The firmware normalizes its default action state to -1. Held (2)
        // and held-release (3) are separate bindings, not additional steps.
#ifndef NLS_AUDIO_ONLY
        if (state && state(event) == -1) {
            if (key == 0xf890 && capture(9, "rate-up", 7)) return true;
            if (key == 0xf882 && capture(9, "rate-down", 9)) return true;
            // StopTTS (Enter+Backspace) where the firmware has no speech of
            // its own to stop (3.0.1): stop every queue in the worker.
            if (key == 0xf8c0 && !firmware_speaks() && stop_speech()) return true;
        }
#else
        // 3.0.1: physical volume is adjusted once by evdev in the worker.
        // Handling this copy prevents the stock unhandled-key beep through
        // the piezo. Where the firmware has the audio client (3.1) the keys
        // stay with it: its audio server sets each output's volume.
        if ((key == 114 || key == 115) && !audio_client() && headphones_connected() &&
            capture(10, "volume", 6)) return true;
#endif
    }
    const auto original = reinterpret_cast<Handler>(dlsym(RTLD_NEXT,
        "_ZN7BaseApp20handleKeyCombinationERK19KeyCombinationEvent"));
    return original ? original(app, event) : false;
}

#ifdef NLS_AUDIO_ONLY
// The firmware gives the eReader (model 5) no audio. 3.1's audio server plays
// to the headset and Bluetooth, so report audio in every process with the
// audio client, the server included: its hasActiveOutput then answers from the
// active device, and the apps offer audiobooks and Bluetooth audio pairing.
// 3.0.1 has no audio client and keeps the stock answer.
extern "C" bool has_audio(const void *) asm("_ZNK12Capabilities8hasAudioEv");
extern "C" bool has_audio(const void *capabilities) {
    if (audio_client()) return true;
    const int saved_errno = errno;
    using Query = bool (*)(const void *);
    const auto original = reinterpret_cast<Query>(dlsym(RTLD_NEXT, "_ZNK12Capabilities8hasAudioEv"));
    errno = saved_errno;
    return original ? original(capabilities) : false;
}

// The volume keys step the active output's volume in the audio server, which
// says nothing on the eReader. Say each step as the worker said its own:
// "up" or "down", or "top" or "bottom" when the level stayed where it was.
// Only an output that can be heard (the headset or Bluetooth) is announced.
extern "C" void audio_action(void *, int, int, const bool &, const std::int32_t &, const bool &)
    asm("_ZN14libaudioclient20DBusAudioServerProxy16applyAudioActionENS_12AudioControlENS_11AudioActionERKbRKiS4_");
extern "C" void audio_action(void *proxy, int control, int action, const bool &silent,
                             const std::int32_t &value, const bool &other) {
    using Apply = void (*)(void *, int, int, const bool &, const std::int32_t &, const bool &);
    using Level = std::int32_t (*)(void *, int);
    using Query = bool (*)(void *);
    const int saved_errno = errno;
    const auto apply = reinterpret_cast<Apply>(dlsym(RTLD_NEXT,
        "_ZN14libaudioclient20DBusAudioServerProxy16applyAudioActionENS_12AudioControlENS_11AudioActionERKbRKiS4_"));
    const auto level = reinterpret_cast<Level>(dlsym(RTLD_NEXT,
        "_ZN14libaudioclient20DBusAudioServerProxy15getAudioControlENS_12AudioControlE"));
    const auto active = reinterpret_cast<Query>(dlsym(RTLD_NEXT,
        "_ZN14libaudioclient20DBusAudioServerProxy15hasActiveOutputEv"));
    errno = saved_errno;
    if (!apply) return;
    // Control 0 is the volume; action 0 steps it up and 1 down.
    const bool step = control == 0 && (action == 0 || action == 1) && !silent && level && active;
    const std::int32_t before = step ? level(proxy, control) : 0;
    apply(proxy, control, action, silent, value, other);
    if (!step || !active(proxy)) return;
    // The server handles one call after another: this reads the new level.
    const bool moved = level(proxy, control) != before;
    const char *text = moved ? (action == 0 ? "up" : "down") : (action == 0 ? "top" : "bottom");
    capture(10, text, std::strlen(text));
    errno = saved_errno;
}
#endif

#ifndef NLS_AUDIO_ONLY
// Private editor ABI is pinned by nls-editor-runtime. The donor password / 
// suppress-spoken-input flag is self+0x70, traced from LoginWindow password
// options through EditPrompt's builder and constructor. Read it before calling
// firmware (which can replace a prompt); never change vendor object fields.
extern "C" char *program_invocation_short_name;
static bool private_editor() noexcept {
    const char *name = program_invocation_short_name;
    const char *libraries = std::getenv("LD_LIBRARY_PATH");
    return name && libraries && std::strcmp(libraries, "/opt/lib/nls-editors/lib") == 0 &&
        (std::strcmp(name, "Keypad") == 0 || std::strcmp(name, "Keybrf") == 0);
}
static bool editor_echo_allowed(const void *prompt) noexcept {
    return private_editor() && static_cast<const unsigned char *>(prompt)[0x70] == 0;
}

extern "C" bool editor_character(void *, wchar_t, int)
    asm("_ZN10EditPrompt15handleCharacterEwN4Keys14KeyboardSourceE");
extern "C" bool editor_character(void *prompt, wchar_t character, int source) {
    using Handler = bool (*)(void *, wchar_t, int);
    const int saved_errno = errno;
    const bool echo = editor_echo_allowed(prompt);
    const unsigned before = keyboard_sequence;
    const auto original = reinterpret_cast<Handler>(dlsym(RTLD_NEXT,
        "_ZN10EditPrompt15handleCharacterEwN4Keys14KeyboardSourceE"));
    errno = saved_errno;
    const bool handled = original ? original(prompt, character, source) : false;
    const int result_errno = errno;
    if (handled && echo && before == keyboard_sequence && character >= 32)
        (void)capture_character(6, character);
    errno = result_errno;
    return handled;
}

#define EDITOR_ACTION(local, symbol, kind, announcement) \
extern "C" bool local(void *, int) asm(symbol); \
extern "C" bool local(void *prompt, int source) { \
    using Action = bool (*)(void *, int); \
    const int saved_errno = errno; \
    const bool echo = editor_echo_allowed(prompt); \
    const unsigned before = keyboard_sequence; \
    const auto original = reinterpret_cast<Action>(dlsym(RTLD_NEXT, symbol)); \
    errno = saved_errno; \
    const bool handled = original ? original(prompt, source) : false; \
    const int result_errno = errno; \
    if (handled && echo && before == keyboard_sequence) \
        capture(kind, announcement, sizeof(announcement) - 1); \
    errno = result_errno; \
    return handled; \
}
EDITOR_ACTION(editor_backspace, "_ZN10EditPrompt16performBackspaceEN4Keys14KeyboardSourceE", 7, "backspace")
EDITOR_ACTION(editor_delete, "_ZN10EditPrompt13performDeleteEN4Keys14KeyboardSourceE", 7, "delete")

EDITOR_ACTION(editor_braille_space, "_ZN10EditPrompt19performBrailleSpaceEN4Keys14KeyboardSourceE", 6, "space")
EDITOR_ACTION(editor_regular_space, "_ZN10EditPrompt19performRegularSpaceEN4Keys14KeyboardSourceE", 6, "space")

struct PromptSpeechState {
    void *prompt;
    std::size_t size;
    char label[4096];
};

// UI callbacks can arrive on separate threads. Keep each thread's refresh
// history independent, without locking or changing any firmware objects. This
// adapter is loaded at process startup via LD_PRELOAD, so initial-exec TLS
// avoids introducing an unversioned dynamic-loader helper on the old reader.
static thread_local PromptSpeechState last_prompt __attribute__((tls_model("initial-exec"))) = {};

static std::string stable_prompt_label(const std::string &text) {
    std::size_t end = text.size();
    while (end && text[end - 1] == '.') --end;
    const std::size_t dots = text.size() - end;
    // Only a short trailing dot animation is cosmetic. Keep numeric endings,
    // dot-only labels, internal decimal points and longer dot runs unchanged.
    if (dots && dots <= 3 && end &&
        !(text[end - 1] >= '0' && text[end - 1] <= '9'))
        return text.substr(0, end);
    return text;
}

using HWLabelText = std::string (*)(const void *);
static HWLabelText hw_label_text() noexcept {
    // 3.1 replaces the old shared_ptr<Label> toolkit with value HWLabel.
    // Select from loaded interfaces, never from a mutable ABI environment flag.
    static const auto result = reinterpret_cast<HWLabelText>(dlsym(RTLD_NEXT,
        "_ZNK7HWLabel12getTTSStringB5cxx11Ev"));
    return result;
}

static bool prompt_capture_enabled() noexcept {
    const char *enabled = std::getenv("NLS_AUDIO_CAPTURE_PROMPTS");
    return enabled && std::strcmp(enabled, "1") == 0;
}
static thread_local unsigned hw_prompt_refresh_depth __attribute__((tls_model("initial-exec"))) = 0;
class PromptCaptureScope {
    bool active;
public:
    PromptCaptureScope() : active(hw_label_text() && prompt_capture_enabled()) {
        if (active) ++hw_prompt_refresh_depth;
    }
    ~PromptCaptureScope() { if (active) --hw_prompt_refresh_depth; }
};

// Prompt::getLabel retains its symbol and slot but changes its return type in
// 3.1. HWLabel is 20 bytes on ARM: vptr + three vector pointers + a tail word.
// Its complete destructor is vptr[0]; the deleting destructor is vptr[1].
// Keep the payload opaque and let firmware clean up its element layout.
class ReturnedHWLabel {
    // Pad the native result; host fixture pointers are wider than ARM pointers.
    alignas(void *) unsigned char storage[48]{};
public:
    ReturnedHWLabel() = default;
    ReturnedHWLabel(const ReturnedHWLabel &) = delete;
    ReturnedHWLabel &operator=(const ReturnedHWLabel &) = delete;
    ~ReturnedHWLabel() {
        const auto table = *reinterpret_cast<void ***>(storage);
        if (table) {
            reinterpret_cast<void (*)(void *)>(table[0])(this);
        }
    }
    static ReturnedHWLabel receive(void *function, const void *object) {
        // A nontrivial typed return lets the compiler choose the hidden-result
        // convention (r0 on ARM32; x8 on AArch64). Raw explicit sret calls would
        // pass this incorrectly on the host. No shared_ptr result is involved.
        using GetLabel = ReturnedHWLabel (*)(const void *);
        return reinterpret_cast<GetLabel>(function)(object);
    }
    std::string text() const { return hw_label_text()(this); }
};
static_assert(sizeof(ReturnedHWLabel) == 48, "padded native HWLabel return storage");

extern "C" bool prompt_focus(void *) asm("_ZN6Prompt7onFocusEv");
extern "C" bool prompt_focus(void *prompt) {
    // Focus is a new announcement even when a Prompt object is reused.
    const int saved_errno = errno;
    last_prompt.prompt = nullptr;
    using Focus = bool (*)(void *);
    const auto original = reinterpret_cast<Focus>(dlsym(RTLD_NEXT, "_ZN6Prompt7onFocusEv"));
    errno = saved_errno;
    return original ? original(prompt) : false;
}

#define EXPORT(name, symbol, args) \
    extern "C" void name args noexcept asm(symbol); \
    extern "C" void name args noexcept

// nls-speech's audio client part (audioclient.cpp, beside this file in the
// speech adapter) takes 3.1's own speech requests. Then the firmware decides
// what to say: these hooks pass its speech calls on instead of capturing.
static bool firmware_speaks() noexcept {
    const int saved_errno = errno;
    // RTLD_NEXT: the firmware's audio client (3.1), not the speech adapter's own playMixed.
    static const bool speaks = dlsym(RTLD_DEFAULT, "nls_speech_firmware_speech") &&
        dlsym(RTLD_NEXT, "_ZN14libaudioclient20DBusAudioServerProxy9playMixedENS_15MessagePriorityERKSt6vectorIhSaIhEERKb");
    errno = saved_errno;
    return speaks;
}
template <typename... Args>
static bool forwarded(const char *symbol, Args... args) noexcept {
    if (!firmware_speaks()) return false;
    const int saved_errno = errno;
    using Original = void (*)(Args...);
    const auto original = reinterpret_cast<Original>(dlsym(RTLD_NEXT, symbol));
    errno = saved_errno;
    if (original) original(args...);
    return true;
}
#define PHRASE_SYMBOL "_ZN9Displayer11speakPhraseERKNSt7__cxx1112basic_stringIcSt11char_traitsIcESaIcEEEbbS7_j"
#define CHARACTER_SYMBOL "_ZN9Displayer9speakCharEwbRKNSt7__cxx1112basic_stringIcSt11char_traitsIcESaIcEEEb"
#define NAVIGATION_SYMBOL "_ZN9Displayer14navigationEchoERKNSt7__cxx1112basic_stringIcSt11char_traitsIcESaIcEEEbb"
#define PAN_SYMBOL "_ZN9Displayer8speakPanERKNSt7__cxx1112basic_stringIcSt11char_traitsIcESaIcEEE"
#define ROUTING_SYMBOL "_ZN9Displayer16speakRoutingWordERKNSt7__cxx1112basic_stringIcSt11char_traitsIcESaIcEEE"
#define KEYBOARD_SYMBOL "_ZN9Displayer12keyboardEchoERKNSt7__cxx1112basic_stringIcSt11char_traitsIcESaIcEEE"
#define DELETION_SYMBOL "_ZN9Displayer10echoDeleteERKNSt7__cxx1112basic_stringIcSt11char_traitsIcESaIcEEE"
#define AUDIO_LABEL_SYMBOL "_ZN9Displayer14playAudioLabelERK7HWLabelb"
#define PRIORITY_AUDIO_LABEL_SYMBOL "_ZN9Displayer14playAudioLabelEN14libaudioclient15MessagePriorityERK7HWLabelb"
#define NAVIGATION_31_SYMBOL "_ZN9Displayer14navigationEchoERKNSt7__cxx1112basic_stringIcSt11char_traitsIcESaIcEEEbbb"

EXPORT(phrase, PHRASE_SYMBOL,
       (void *self, const std::string &text, bool announce, bool flush,
        const std::string &voice, unsigned id)) {
    if (forwarded<void *, const std::string &, bool, bool, const std::string &, unsigned>(
            PHRASE_SYMBOL, self, text, announce, flush, voice, id)) return;
    capture(1, text.data(), text.size(), (announce ? 1 : 0) | (flush ? 2 : 0));
}

EXPORT(character, CHARACTER_SYMBOL,
       (void *self, wchar_t character, bool announce, const std::string &voice, bool flush)) {
    if (forwarded<void *, wchar_t, bool, const std::string &, bool>(
            CHARACTER_SYMBOL, self, character, announce, voice, flush)) return;
    (void)capture_character(2, character);
}

// 3.0.1's document reader echoes the paragraph twice for one thumb key
// (panning back to its start); say it once. A second key press over the
// same text (moving across "ll") is still said.
struct NavigationEcho { unsigned generation; std::size_t size; char text[256]; };
static thread_local NavigationEcho last_navigation __attribute__((tls_model("initial-exec"))) = {};
EXPORT(navigation, NAVIGATION_SYMBOL,
       (void *self, const std::string &text, bool first, bool second)) {
    if (forwarded<void *, const std::string &, bool, bool>(NAVIGATION_SYMBOL, self, text, first, second)) return;
    auto &last = last_navigation;
    const unsigned generation = key_generation;
    if (generation && last.generation == generation && last.size == text.size() &&
        text.size() <= sizeof last.text && std::memcmp(last.text, text.data(), text.size()) == 0) return;
    if (!capture(3, text.data(), text.size())) return;
    last.generation = text.size() <= sizeof last.text ? generation : 0;
    last.size = text.size();
    if (last.generation) std::memcpy(last.text, text.data(), text.size());
}

EXPORT(pan, PAN_SYMBOL, (void *self, const std::string &text)) {
    if (forwarded<void *, const std::string &>(PAN_SYMBOL, self, text)) return;
    capture(4, text.data(), text.size());
}

EXPORT(routing, ROUTING_SYMBOL, (void *self, const std::string &text)) {
    if (forwarded<void *, const std::string &>(ROUTING_SYMBOL, self, text)) return;
    capture(5, text.data(), text.size());
}

EXPORT(keyboard, KEYBOARD_SYMBOL, (void *self, const std::string &text)) {
    if (forwarded<void *, const std::string &>(KEYBOARD_SYMBOL, self, text)) return;
    capture(6, text.data(), text.size());
}

EXPORT(deletion, DELETION_SYMBOL, (void *self, const std::string &text)) {
    if (forwarded<void *, const std::string &>(DELETION_SYMBOL, self, text)) return;
    capture(7, text.data(), text.size());
}

// An edit field's keyboard echo (the word or character the firmware chose,
// passed to EditPrompt::keyboardEcho, called through its interface thunk).
// 3.0.1 speaks it only when the prompt's flag +0x9e is set, which nothing
// sets there: capture it unless the prompt suppresses spoken input (+0x70);
// nls-speech's keyboard echo setting decides in the worker.
#define EDIT_ECHO_SYMBOL "_ZN10EditPrompt12keyboardEchoERKNSt7__cxx1112basic_stringIcSt11char_traitsIcESaIcEEE"
#define EDIT_ECHO_THUNK_301 "_ZThn108_N10EditPrompt12keyboardEchoERKNSt7__cxx1112basic_stringIcSt11char_traitsIcESaIcEEE"
static void edit_echo(void *self, const unsigned char *prompt, const std::string &text, const char *symbol) noexcept {
    if (forwarded<void *, const std::string &>(symbol, self, text)) return;
    if (prompt[0x70]) return;
    if (prompt[0x9e]) {
        const int saved_errno = errno;
        using Echo = void (*)(void *, const std::string &);
        const auto original = reinterpret_cast<Echo>(dlsym(RTLD_NEXT, symbol));
        errno = saved_errno;
        if (original) original(self, text);
        return;
    }
    capture(6, text.data(), text.size());
}
EXPORT(edit_keyboard, EDIT_ECHO_SYMBOL, (void *self, const std::string &text)) {
    edit_echo(self, static_cast<const unsigned char *>(self), text, EDIT_ECHO_SYMBOL);
}
EXPORT(edit_keyboard_thunk, EDIT_ECHO_THUNK_301, (void *self, const std::string &text)) {
    edit_echo(self, static_cast<const unsigned char *>(self) - 108, text, EDIT_ECHO_THUNK_301);
}

static void capture_hw_label(const void *label, bool flush) noexcept {
    // 3.1 MultipleValuePrompt::refreshDisplay speaks its value itself. The
    // outer refresh hook emits title + value once, with the normal dedup rules.
    if (hw_prompt_refresh_depth) return;
    const int saved_errno = errno;
    try {
        if (const auto get_text = hw_label_text()) {
            const auto text = get_text(label);
            capture(1, text.data(), text.size(), flush ? 2 : 0);
        }
    } catch (...) {
        // A diagnostic speech adapter must not throw into native UI code.
    }
    errno = saved_errno;
}

// In 3.1 these replace speakPhrase/speakChar, including labels containing a
// single Unicode character. Neither overload forwards to native audio after
// capture, so a call through the default-priority overload is delivered once.
EXPORT(audio_label, AUDIO_LABEL_SYMBOL, (void *self, const void *label, bool flush)) {
    if (forwarded<void *, const void *, bool>(AUDIO_LABEL_SYMBOL, self, label, flush)) return;
    capture_hw_label(label, flush);
}
EXPORT(priority_audio_label, PRIORITY_AUDIO_LABEL_SYMBOL,
       (void *self, int priority, const void *label, bool flush)) {
    if (forwarded<void *, int, const void *, bool>(PRIORITY_AUDIO_LABEL_SYMBOL, self, priority, label, flush)) return;
    capture_hw_label(label, flush);
}
EXPORT(navigation_31, NAVIGATION_31_SYMBOL,
       (void *self, const std::string &text, bool first, bool second, bool third)) {
    if (forwarded<void *, const std::string &, bool, bool, bool>(
            NAVIGATION_31_SYMBOL, self, text, first, second, third)) return;
    capture(3, text.data(), text.size());
}

static bool is_toggle(void **prompt_table) noexcept {
    const int saved_errno = errno;
    static void **const toggle = static_cast<void **>(dlsym(RTLD_DEFAULT, "_ZTV17ToggleValuePrompt"));
    errno = saved_errno;
    return toggle && prompt_table == toggle + 2;
}

// 3.0.1 has no speech settings: Displayer's keyboard echo mode (the int at
// +8, after the echo flags; 0 off, 1 words, 2 characters, 3 both) stays 0,
// so its editors never echo a typed word. Give it 2.6's and 3.1's default,
// words; nls-speech's keyboard echo setting still decides in the worker.
// 2.6, which has the setting (and Displayer::setPhraseVoice), is left alone.
static bool apply_word_echo() noexcept {
    const int saved_errno = errno;
    using GetInstance = void *(*)();
    const auto get_instance = reinterpret_cast<GetInstance>(dlsym(RTLD_DEFAULT, "_ZN9Displayer11getInstanceEv"));
    const bool has_settings = dlsym(RTLD_DEFAULT,
        "_ZN9Displayer14setPhraseVoiceERKNSt7__cxx1112basic_stringIcSt11char_traitsIcESaIcEEE") != nullptr;
    errno = saved_errno;
    if (!get_instance || has_settings) return false;
    auto &mode = *reinterpret_cast<int *>(static_cast<char *>(get_instance()) + 8);
    if (mode == 0) mode = 1;
    return true;
}
static void default_word_echo() noexcept {
    static const bool applied = apply_word_echo();
    (void)applied;
}

static void capture_prompt_refresh(void *prompt, bool choice) noexcept {
    if (prompt_capture_enabled() && !firmware_speaks()) {
        if (!hw_label_text()) default_word_echo();
        try {
            const auto prompt_table = *static_cast<void ***>(prompt);
            std::string text;
            const bool hw_label = hw_label_text() != nullptr;
            if (hw_label) {
                const auto label = ReturnedHWLabel::receive(prompt_table[18], prompt);
                text = label.text();
            } else {
                // 3.0.1/commercial 2.6: Prompt slot18 returns shared_ptr<Label>,
                // whose getTTSString(bool) is slot4. Never use this on 3.1.
                // A ToggleValuePrompt's own label is only its title; the
                // "title: value" it shows (and 2.6 speaks) is the label its
                // initContent puts in Prompt's display label, after the
                // vptr and the content pointer.
                using GetLabel = std::shared_ptr<void> (*)(void *);
                auto label = is_toggle(prompt_table)
                    ? *reinterpret_cast<const std::shared_ptr<void> *>(static_cast<void **>(prompt) + 2)
                    : reinterpret_cast<GetLabel>(prompt_table[18])(prompt);
                if (label) {
                    using GetText = std::string (*)(const void *, bool);
                    const auto label_table = *static_cast<void ***>(label.get());
                    text = reinterpret_cast<GetText>(label_table[4])(label.get(), false);
                }
            }
            if (choice) {
                // Public NLS/donor export returns the selected DISPLAY label,
                // independently of the std::any ID. Return types are selected
                // by toolkit ABI; no prompt object offsets are inspected.
                std::string value;
                if (hw_label) {
                    if (const auto get_key = dlsym(RTLD_NEXT, "_ZNK19MultipleValuePrompt13getCurrentKeyEv")) {
                        const auto key = ReturnedHWLabel::receive(get_key, prompt);
                        value = key.text();
                    }
                } else {
                    using GetKey = std::string (*)(const void *);
                    const auto get_key = reinterpret_cast<GetKey>(dlsym(RTLD_NEXT,
                        "_ZNK19MultipleValuePrompt13getCurrentKeyB5cxx11Ev"));
                    if (get_key) value = get_key(prompt);
                }
                if (!value.empty()) {
                    if (!text.empty()) text += ": ";
                    text += value;
                }
                // Older toolkits without the getter still announce the title.
            }
            {
                // Selection labels are values, so compare their punctuation
                // exactly. Only ordinary prompts can have dot animations.
                const auto stable = choice ? text : stable_prompt_label(text);
                if (text.empty()) {
                    last_prompt.prompt = nullptr;
                } else if (last_prompt.prompt != prompt || last_prompt.size != stable.size() ||
                           std::memcmp(last_prompt.label, stable.data(), stable.size()) != 0) {
                    if (capture(8, text.data(), text.size())) {
                        // Match the packet bound. Oversized labels are still
                        // captured, but conservatively left out of the cache.
                        last_prompt.prompt = nullptr;
                        if (stable.size() <= sizeof last_prompt.label) {
                            std::memcpy(last_prompt.label, stable.data(), stable.size());
                            last_prompt.size = stable.size();
                            last_prompt.prompt = prompt;
                        }
                    }
                }
            }
        } catch (...) {
            // Capture must not turn a successful screen refresh into a failure.
        }
    }
}

#define PROMPT_REFRESH(local, symbol, choice) \
extern "C" bool local(void *, bool) asm(symbol); \
extern "C" bool local(void *prompt, bool force) { \
    using Refresh = bool (*)(void *, bool); \
    const int saved_errno = errno; \
    const auto original = reinterpret_cast<Refresh>(dlsym(RTLD_NEXT, symbol)); \
    errno = saved_errno; \
    if (!original) return false; \
    bool refreshed; \
    { PromptCaptureScope scope; errno = saved_errno; refreshed = original(prompt, force); } \
    const int result_errno = errno; \
    if (refreshed) capture_prompt_refresh(prompt, choice); \
    errno = result_errno; \
    return refreshed; \
}
PROMPT_REFRESH(prompt_refresh, "_ZN6Prompt14refreshDisplayEb", false)
// MultipleValuePrompt renders directly and never calls Prompt::refreshDisplay.
PROMPT_REFRESH(choice_refresh, "_ZN19MultipleValuePrompt14refreshDisplayEb", true)
#undef PROMPT_REFRESH
#endif
