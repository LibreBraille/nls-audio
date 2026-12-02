"""Exercise the capture library through a real dynamic-loader boundary."""
from pathlib import Path
import os
import socket
import struct
import subprocess
import tempfile
import unittest
from jack_fixture import jack_environment

ROOT = Path(__file__).resolve().parents[1]
ARM_TEST = os.environ.get('NLS_AUDIO_TEST_ARM') == '1'
COMPILER = 'arm-linux-gnueabihf-g++' if ARM_TEST else 'g++'
PHRASE = '_ZN9Displayer11speakPhraseERKNSt7__cxx1112basic_stringIcSt11char_traitsIcESaIcEEEbbS7_j'

FIXTURE = r'''
#include <memory>
#include <cerrno>
#include <cstdio>
#include <stdexcept>
#include <string>
extern "C" void phrase(void *, const std::string &, bool, bool,
                       const std::string &, unsigned) asm("PHRASE_SYMBOL");
extern "C" void phrase(void *, const std::string &, bool, bool,
                       const std::string &, unsigned) {}
extern "C" void character(void *, wchar_t, bool, const std::string &, bool)
    asm("_ZN9Displayer9speakCharEwbRKNSt7__cxx1112basic_stringIcSt11char_traitsIcESaIcEEEb");
extern "C" void character(void *, wchar_t, bool, const std::string &, bool) {}
extern "C" void from_firmware(const std::string &text) {
    phrase(nullptr, text, false, true, std::string("Sharona"), 0);
}
extern "C" void character_from_firmware() {
    character(nullptr, 0x1f600, false, std::string(), true);
}
struct KeyEvent { unsigned value; bool character; int state; };
extern "C" unsigned key_value(const void *) asm("_ZNK19KeyCombinationEvent7toValueEv");
extern "C" unsigned key_value(const void *event) { return static_cast<const KeyEvent *>(event)->value; }
extern "C" bool is_character(const void *) asm("_ZNK19KeyCombinationEvent6isCharEv");
extern "C" bool is_character(const void *event) { return static_cast<const KeyEvent *>(event)->character; }
extern "C" int key_state(const void *) asm("_ZNK19KeyCombinationEvent8getStateEv");
extern "C" int key_state(const void *event) { return static_cast<const KeyEvent *>(event)->state; }
extern "C" bool base_key(void *, const void *) asm("_ZN7BaseApp20handleKeyCombinationERK19KeyCombinationEvent");
extern "C" bool base_key(void *, const void *) { return false; }
extern "C" bool key_from_firmware(unsigned value, bool character, int state) {
    KeyEvent event{value, character, state};
    return base_key(nullptr, &event);
}
extern "C" void navigation(void *, const std::string &, bool, bool)
    asm("_ZN9Displayer14navigationEchoERKNSt7__cxx1112basic_stringIcSt11char_traitsIcESaIcEEEbb");
extern "C" void navigation(void *, const std::string &, bool, bool) {}
extern "C" void app_key(void *, const void *) asm("_ZN7BaseApp5onKeyERKN4Keys5EventE");
extern "C" void app_key(void *, const void *) {}
// One key echoing the same paragraph twice, then a second key over the same text.
extern "C" void navigation_from_firmware() {
    int event = 1;
    app_key(nullptr, &event);
    navigation(nullptr, "Second paragraph.", false, false);
    navigation(nullptr, "Second paragraph.", false, false);
    app_key(nullptr, &event);
    navigation(nullptr, "Second paragraph.", false, false);
}
extern "C" void keyboard(void *, const std::string &)
    asm("_ZN9Displayer12keyboardEchoERKNSt7__cxx1112basic_stringIcSt11char_traitsIcESaIcEEE");
extern "C" void keyboard(void *, const std::string &) {}
extern "C" void deletion(void *, const std::string &)
    asm("_ZN9Displayer10echoDeleteERKNSt7__cxx1112basic_stringIcSt11char_traitsIcESaIcEEE");
extern "C" void deletion(void *, const std::string &) {}
struct EchoContext { bool masked, braille; unsigned original = 0, callbacks = 0; };
extern "C" void word_echo(void *, wchar_t, bool)
    asm("_ZN33TextWordUnderCursorPartialContent18handleKeyboardEchoEwb");
extern "C" void word_echo(void *object, wchar_t, bool) {
    ++static_cast<EchoContext *>(object)->original; // Native echo mode is off.
}
extern "C" void word_speak_char(void *, wchar_t, bool)
    asm("_ZN33TextWordUnderCursorPartialContent9speakCharEwb");
extern "C" void word_speak_char(void *object, wchar_t character, bool deleting) {
    auto &context = *static_cast<EchoContext *>(object);
    ++context.callbacks;
    // Model the verified original callback gates; adapter must use this path.
    if (context.masked || !context.braille) return;
    const std::string text(1, static_cast<char>(character));
    if (deleting) deletion(nullptr, text); else keyboard(nullptr, text);
}
extern "C" void word_from_firmware(const std::string &mode) {
    EchoContext context{mode == "editor-key-masked", mode != "editor-key-nonbraille"};
    word_echo(&context, L'x', mode == "editor-key-delete");
    printf("original=%u callbacks=%u\n", context.original, context.callbacks);
}
extern "C" bool braille_insert(void *, wchar_t)
    asm("_ZN36BrailleWordUnderCursorPartialContent10insertCharEw");
extern "C" bool braille_insert(void *object, wchar_t) {
    auto &context = *static_cast<EchoContext *>(object); ++context.original;
    return context.braille; // A rejected insertion must remain silent.
}
extern "C" void braille_speak_char(void *, wchar_t, bool)
    asm("_ZN36BrailleWordUnderCursorPartialContent9speakCharEwb");
extern "C" void braille_speak_char(void *object, wchar_t, bool) {
    auto &context = *static_cast<EchoContext *>(object); ++context.callbacks;
    if (!context.masked) keyboard(nullptr, "backtranslated a");
}
extern "C" int braille_from_firmware(const std::string &mode) {
    EchoContext context{mode == "braille-key-masked", mode != "braille-key-rejected"};
    const bool result = braille_insert(&context, 0x2801);
    printf("original=%u callbacks=%u result=%d\n", context.original, context.callbacks, result);
    return result == context.braille ? 0 : 23;
}
struct EditorPrompt { unsigned char prefix[0x70]{}; unsigned char suppress = 0; bool accept = true; unsigned calls = 0; };
extern "C" bool edit_character(void *, wchar_t, int)
    asm("_ZN10EditPrompt15handleCharacterEwN4Keys14KeyboardSourceE");
extern "C" bool edit_character(void *object, wchar_t, int source) {
    auto &prompt = *static_cast<EditorPrompt *>(object); ++prompt.calls;
    if (source == 2 && prompt.accept) keyboard(nullptr, "native echo");
    return prompt.accept;
}
extern "C" bool edit_backspace(void *, int)
    asm("_ZN10EditPrompt16performBackspaceEN4Keys14KeyboardSourceE");
extern "C" bool edit_backspace(void *object, int) {
    auto &prompt = *static_cast<EditorPrompt *>(object); ++prompt.calls; return prompt.accept;
}
extern "C" bool edit_space(void *, int)
    asm("_ZN10EditPrompt19performBrailleSpaceEN4Keys14KeyboardSourceE");
extern "C" bool edit_space(void *object, int) {
    auto &prompt = *static_cast<EditorPrompt *>(object); ++prompt.calls; return prompt.accept;
}
extern "C" int outer_from_firmware(const std::string &mode) {
    EditorPrompt prompt;
    prompt.suppress = mode == "outer-key-password";
    prompt.accept = mode != "outer-key-rejected";
    const bool result = mode == "outer-key-space" ? edit_space(&prompt, 1) :
        mode == "outer-key-backspace" ? edit_backspace(&prompt, 1) :
        edit_character(&prompt, mode == "outer-key-braille" ? 0x2801 : L'x', mode == "outer-key-native" ? 2 : 1);
    printf("original=%u result=%d\n", prompt.calls, result);
    return result == prompt.accept ? 0 : 24;
}
struct Label {
    std::string text = "Time and date";
    virtual ~Label() = default;
    virtual std::string raw() const { return "raw"; }
    virtual std::string braille() const { return "braille"; }
    virtual std::string tts(bool) const { return text; }
};
struct TestPrompt {
    void **vtable;
    std::shared_ptr<Label> label;
    unsigned calls;
    bool visible;
    unsigned choice_calls = 0, value_calls = 0;
    bool choice_forced = false, getter_throws = false;
    std::string value = "eSpeak";
};
static std::shared_ptr<Label> get_label(void *object) {
    return static_cast<TestPrompt *>(object)->label;
}
extern "C" bool refresh(void *, bool) asm("_ZN6Prompt14refreshDisplayEb");
static bool refresh_toggle(void *);
extern "C" bool refresh(void *object, bool) {
    if (refresh_toggle(object)) return true;
    auto *prompt = static_cast<TestPrompt *>(object);
    ++prompt->calls;
    return prompt->visible;
}
extern "C" bool focus(void *) asm("_ZN6Prompt7onFocusEv");
extern "C" bool focus(void *object) { return static_cast<TestPrompt *>(object)->visible; }
extern "C" bool choice_refresh(void *, bool) asm("_ZN19MultipleValuePrompt14refreshDisplayEb");
extern "C" bool choice_refresh(void *object, bool force) {
    auto &prompt = *static_cast<TestPrompt *>(object);
    ++prompt.choice_calls; prompt.choice_forced = force;
    // Native MultipleValuePrompt renders its content directly. In particular,
    // it NEVER delegates to the generic Prompt::refreshDisplay interposition.
    errno = ERANGE; return prompt.visible;
}
#ifndef NLS_FIXTURE_NO_CHOICE_GETTER
extern "C" std::string choice_key(const void *) asm("_ZNK19MultipleValuePrompt13getCurrentKeyB5cxx11Ev");
extern "C" std::string choice_key(const void *object) {
    auto &prompt = *const_cast<TestPrompt *>(static_cast<const TestPrompt *>(object));
    ++prompt.value_calls; errno = EINVAL;
    if (prompt.getter_throws) throw std::runtime_error("fixture display key failed");
    return prompt.value;
}
#endif
extern "C" int choice_from_firmware(const std::string &mode) {
    void *vtable[19]{};vtable[18] = reinterpret_cast<void *>(&get_label);
    TestPrompt prompt{vtable, std::make_shared<Label>(), 0, mode != "choice-hidden"};
    prompt.label->text = mode == "choice-no-title" ? "" : "Synthesizer";
    if (mode == "choice-no-value") prompt.value.clear();
    if (mode == "choice-unicode") prompt.value = "Français — voix";
    prompt.getter_throws = mode == "choice-getter-failure";
    unsigned expected = 0;
    const auto show = [&] {
        const bool result = choice_refresh(&prompt, true);++expected;
        return result == prompt.visible && errno == ERANGE;
    };
    if (!show()) return 25;
    if (mode == "choice-sequence") {
        if (!show()) return 25;
        prompt.value = "DECtalk";if (!show()) return 25;
        prompt.value = "eSpeak";if (!show()) return 25;
    }
    if (mode == "choice-refocused") {
        if (!focus(&prompt) || !show()) return 25;
    }
    if (prompt.calls != 0 || prompt.choice_calls != expected || !prompt.choice_forced ||
        prompt.label.use_count() != 1 || (!prompt.visible && prompt.value_calls != 0)) return 26;
    return 0;
}
// 3.0.1 ToggleValuePrompt: getLabel is the title; the display label after
// the vptr and the content pointer reads "title: value".
extern "C" void *toggle_vtable[21] asm("_ZTV17ToggleValuePrompt");
void *toggle_vtable[21];
struct TogglePrompt {
    void **vtable;
    void *content;
    std::shared_ptr<Label> display, title;
    unsigned calls;
    bool visible;
};
static std::shared_ptr<Label> toggle_title(void *object) { return static_cast<TogglePrompt *>(object)->title; }
static bool refresh_toggle(void *object) {
    auto &prompt = *static_cast<TogglePrompt *>(object);
    if (prompt.vtable != toggle_vtable + 2) return false;
    ++prompt.calls;
    return true;
}
extern "C" int toggle_from_firmware(const std::string &) {
    toggle_vtable[2 + 18] = reinterpret_cast<void *>(&toggle_title);
    TogglePrompt prompt{toggle_vtable + 2, nullptr, std::make_shared<Label>(), std::make_shared<Label>(), 0, true};
    prompt.title->text = "format markers";
    prompt.display->text = "format markers: off";
    if (!refresh(&prompt, false)) return 28;
    prompt.display = std::make_shared<Label>(); prompt.display->text = "format markers: on";
    if (!refresh(&prompt, false)) return 28;
    return prompt.display.use_count() == 1 && prompt.title.use_count() == 1 ? 0 : 29;
}
// Displayer: echo flag bytes, then the keyboard echo mode. 2.6 has the
// setting (and setPhraseVoice); 3.0.1 has neither.
struct FakeDisplayer { unsigned char flags[8]; int keyboard_echo; };
static FakeDisplayer displayer;
extern "C" void *displayer_instance() asm("_ZN9Displayer11getInstanceEv");
extern "C" void *displayer_instance() { return &displayer; }
#ifdef NLS_FIXTURE_PHRASE_VOICE
extern "C" void set_phrase_voice(void *, const std::string &)
    asm("_ZN9Displayer14setPhraseVoiceERKNSt7__cxx1112basic_stringIcSt11char_traitsIcESaIcEEE");
extern "C" void set_phrase_voice(void *, const std::string &) {}
#endif
extern "C" int keyboard_echo_mode_after_prompt(int initial) {
    displayer.keyboard_echo = initial;
    void *vtable[19]{};
    vtable[18] = reinterpret_cast<void *>(&get_label);
    TestPrompt prompt{vtable, std::make_shared<Label>(), 0, true};
    refresh(&prompt, false);
    return displayer.keyboard_echo;
}
// EditPrompt::keyboardEcho and its interface thunk (this - 108 on 3.0.1).
static unsigned stock_word_echoes;
extern "C" void edit_echo(void *, const std::string &) asm("_ZN10EditPrompt12keyboardEchoERKNSt7__cxx1112basic_stringIcSt11char_traitsIcESaIcEEE");
extern "C" void edit_echo(void *, const std::string &) { ++stock_word_echoes; }
extern "C" void edit_echo_thunk(void *, const std::string &) asm("_ZThn108_N10EditPrompt12keyboardEchoERKNSt7__cxx1112basic_stringIcSt11char_traitsIcESaIcEEE");
extern "C" void edit_echo_thunk(void *object, const std::string &text) { edit_echo(static_cast<char *>(object) - 108, text); }
extern "C" int word_echo_from_firmware(const std::string &mode) {
    unsigned char prompt[0x200] = {};
    prompt[0x70] = mode == "word-echo-password";
    prompt[0x9e] = mode == "word-echo-native";
    edit_echo_thunk(prompt + 108, "ab");
    return mode == "word-echo-native" ? (stock_word_echoes == 1 ? 0 : 27) : (stock_word_echoes == 0 ? 0 : 27);
}
extern "C" int prompt_from_firmware(bool visible) {
    void *vtable[19]{};
    vtable[18] = reinterpret_cast<void *>(&get_label);
    TestPrompt prompt{vtable, std::make_shared<Label>(), 0, visible};
    const bool result = refresh(&prompt, false);
    return prompt.calls == 1 && result == visible && prompt.label.use_count() == 1 ? 0 : 19;
}
extern "C" int prompt_sequence(const std::string &mode) {
    void *vtable[19]{};
    vtable[18] = reinterpret_cast<void *>(&get_label);
    TestPrompt first{vtable, std::make_shared<Label>(), 0, true};
    TestPrompt second{vtable, std::make_shared<Label>(), 0, true};
    const auto show = [](TestPrompt &prompt, const char *text) {
        prompt.label->text = text;
        refresh(&prompt, false);
    };
    if (mode == "numeric-prompts") {
        for (const char *text : {"Value 1.", "Value 1..", "Value 1.2.", "Value 1.3."})
            show(first, text);
        return 0;
    }
    show(first, "Loading.");
    show(first, "Loading..");
    if (mode == "new-prompt") { show(second, "Loading..."); return 0; }
    if (mode == "refocused-prompt") {
        if (!focus(&first)) return 20;
        show(first, "Loading..."); return 0;
    }
    if (mode == "changed-prompt") {
        show(first, "Ready"); show(first, "Loading."); return 0;
    }
    if (mode == "blank-prompt") {
        show(first, ""); show(first, "Loading."); return 0;
    }
    if (mode == "repeat-phrase") from_firmware("Loading..");
    show(first, "Loading...");
    show(first, "Loading.");
    show(first, "Loading.");
    show(first, "Loading");
    return 0;
}
'''.replace('PHRASE_SYMBOL', PHRASE)

DRIVER = r'''
#include <cerrno>
#include <string>
extern "C" void from_firmware(const std::string &);
extern "C" void word_from_firmware(const std::string &);
extern "C" int braille_from_firmware(const std::string &);
extern "C" int outer_from_firmware(const std::string &);
extern "C" void character_from_firmware();
extern "C" int prompt_from_firmware(bool);
extern "C" int word_echo_from_firmware(const std::string &);
extern "C" int prompt_sequence(const std::string &);
extern "C" int choice_from_firmware(const std::string &);
extern "C" int toggle_from_firmware(const std::string &);
extern "C" int keyboard_echo_mode_after_prompt(int);
extern "C" void navigation_from_firmware();
extern "C" bool key_from_firmware(unsigned, bool, int);
int main(int argc, char **argv) {
    if (argc > 1 && std::string(argv[1]).find("choice-") == 0)
        return choice_from_firmware(std::string(argv[1]));
    if (argc > 1 && std::string(argv[1]).find("echo-mode-") == 0)
        return keyboard_echo_mode_after_prompt(std::stoi(std::string(argv[1]).substr(10)));
    if (argc > 1 && std::string(argv[1]) == "navigation-twice") { navigation_from_firmware(); return 0; }
    if (argc > 1 && std::string(argv[1]) == "toggle")
        return toggle_from_firmware(std::string(argv[1]));
    if (argc > 1 && std::string(argv[1]).find("outer-key-") == 0)
        return outer_from_firmware(std::string(argv[1]));
    if (argc > 1 && std::string(argv[1]).find("braille-key-") == 0)
        return braille_from_firmware(std::string(argv[1]));
    if (argc > 1 && std::string(argv[1]).find("editor-key-") == 0) {
        word_from_firmware(std::string(argv[1])); return 0;
    }
    if (argc > 1 && std::string(argv[1]).find("sequence:") == 0) {
        return prompt_sequence(std::string(argv[1]).substr(9));
    }
    if (argc > 1 && std::string(argv[1]).find("key-") == 0) {
        const std::string key(argv[1]);
        const unsigned value = key.find("key-rate-up") == 0 ? 0xf890 : key == "key-rate-down" ? 0xf882 :
            key == "key-stop-speech" ? 0xf8c0 :
            key == "key-volume-down" ? 114 : key == "key-other" ? 116 : 115;
        const int state = key.find("release") != std::string::npos ? 3 : key.find("held") != std::string::npos ? 2 : -1;
        const bool handled = key_from_firmware(value, key == "key-character", state);
        return handled ? 10 : 0;
    }
    if (argc > 1 && std::string(argv[1]).find("word-echo") == 0) return word_echo_from_firmware(argv[1]);
    if (argc > 1 && std::string(argv[1]) == "prompt") return prompt_from_firmware(true);
    if (argc > 1 && std::string(argv[1]) == "hidden-prompt") return prompt_from_firmware(false);
    errno = EDOM;
    if (argc > 1 && std::string(argv[1]) == "character")
        character_from_firmware();
    else
        from_firmware(argc > 1 ? std::string(argv[1]) : std::string("main menu"));
    return errno == EDOM ? 0 : 17;
}
'''


class CaptureTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.work = tempfile.TemporaryDirectory(prefix='nls-audio-test-')
        cls.addClassCleanup(cls.work.cleanup)
        cls.dir = Path(cls.work.name)
        (cls.dir / 'firmware.cpp').write_text(getattr(cls, 'fixture_source', FIXTURE))
        (cls.dir / 'driver.cpp').write_text(getattr(cls, 'driver_source', DRIVER))
        subprocess.run([COMPILER, '-shared', '-fPIC', '-O2', str(cls.dir / 'firmware.cpp'),
                        '-o', str(cls.dir / 'libfixture.so')], check=True)
        cls.no_choice_getter = cls.dir / 'no-choice-getter'
        cls.no_choice_getter.mkdir()
        subprocess.run([COMPILER, '-shared', '-fPIC', '-O2', '-DNLS_FIXTURE_NO_CHOICE_GETTER',
                        str(cls.dir / 'firmware.cpp'), '-o', str(cls.no_choice_getter / 'libfixture.so')], check=True)
        cls.with_settings = cls.dir / 'with-settings'
        cls.with_settings.mkdir()
        subprocess.run([COMPILER, '-shared', '-fPIC', '-O2', '-DNLS_FIXTURE_PHRASE_VOICE',
                        str(cls.dir / 'firmware.cpp'), '-o', str(cls.with_settings / 'libfixture.so')], check=True)
        subprocess.run([COMPILER, str(cls.dir / 'driver.cpp'), '-L' + str(cls.dir),
                        '-Wl,-rpath,' + str(cls.dir), '-lfixture',
                        '-o', str(cls.dir / 'driver')], check=True)

    def setUp(self):
        source = ROOT / 'capture.cpp'
        self.assertTrue(source.exists(), 'NLS speech capture library has not been implemented')
        self.library = self.dir / 'capture.so'
        subprocess.run([COMPILER, '-shared', '-fPIC', '-O2', '-Wall', '-Wextra', '-Werror',
                        '-fno-rtti', str(source), '-ldl',
                        '-o', str(self.library)], check=True)
        self.audio_library = self.dir / 'keys.so'
        subprocess.run([COMPILER, '-shared', '-fPIC', '-O2', '-Wall', '-Wextra', '-Werror',
                        '-DNLS_AUDIO_ONLY', '-fno-rtti', str(source), '-ldl',
                        '-o', str(self.audio_library)], check=True)
        self.path = self.dir / 'capture.sock'
        self.path.unlink(missing_ok=True)
        self.listener = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM)
        self.addCleanup(self.listener.close)
        self.listener.bind(str(self.path))
        self.listener.settimeout(0.3)
        self.jack, self.jack_env = jack_environment(self.dir)

    def run_driver(self, text='main menu', path=None, expected=0, program=None, private=True, prompts=True, fixture=None):
        if ARM_TEST:
            command = ['qemu-arm', '-L', '/usr/arm-linux-gnueabihf',
                       '-E', 'LD_PRELOAD=' + str(self.library),
                       '-E', 'NLS_AUDIO_CAPTURE_SOCKET=' + str(path or self.path),
                       '-E', 'NLS_AUDIO_CAPTURE_PROMPTS=' + ('1' if prompts else '0'),
                       *(['-E', 'LD_LIBRARY_PATH=' + str(fixture)] if fixture else []),
                       *(['-0', program] if program else []), str(self.dir / 'driver'), text]
            environment = os.environ.copy()
        else:
            command = [program or str(self.dir / 'driver'), text]
            environment = dict(os.environ, **self.jack_env,
                               NLS_AUDIO_CAPTURE_PROMPTS='1' if prompts else '0',
                               NLS_AUDIO_CAPTURE_SOCKET=str(path or self.path))
            if private:
                environment['LD_LIBRARY_PATH'] = '/opt/lib/nls-editors/lib'
            else:
                environment.pop('LD_LIBRARY_PATH', None)
            if fixture: environment['LD_LIBRARY_PATH'] = str(fixture)
            environment['LD_PRELOAD'] = str(self.library) + ':' + str(self.audio_library) + ':' + self.jack_env['LD_PRELOAD']
        result = subprocess.run(command, executable=None if ARM_TEST else str(self.dir / 'driver'),
                                env=environment, timeout=2, capture_output=True)
        self.assertEqual(result.returncode, expected, result.stderr.decode(errors='replace'))
        return result

    def receive(self):
        packet = self.listener.recv(8192)
        magic, kind, flags, reserved, pid = struct.unpack('<4sBBHI', packet[:12])
        self.assertEqual(magic, b'NLA1')
        self.assertEqual(reserved, 0)
        self.assertGreater(pid, 0)
        return kind, flags, packet[12:].decode('utf-8')

    def test_existing_library_call_is_interposed_and_keeps_unicode(self):
        self.run_driver('menu: café ⠁')
        self.assertEqual(self.receive(), (1, 2, 'menu: café ⠁'))

    def test_missing_listener_preserves_errno_and_does_not_block(self):
        self.run_driver(path=self.dir / 'absent.sock')

    def test_full_listener_queue_does_not_block_the_application(self):
        sender = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM)
        self.addCleanup(sender.close)
        sender.setblocking(False)
        while True:
            try:
                sender.sendto(b'filler', str(self.path))
            except BlockingIOError:
                break
        self.run_driver()

    def test_accepted_editor_input_echoes_even_with_all_native_echo_callbacks_disabled(self):
        for editor in ('Keypad', 'Keybrf'):
            result = self.run_driver('outer-key-character', program=editor)
            self.assertIn(b'original=1 result=1', result.stdout)
            self.assertEqual(self.receive(), (6, 0, 'x'))

    def test_editor_braille_input_reaches_worker_for_active_table_backtranslation(self):
        self.run_driver('outer-key-braille', program='Keybrf')
        self.assertEqual(self.receive(), (6, 0, '\u2801'))

    def test_editor_password_policy_and_rejected_input_are_preserved(self):
        for mode in ('outer-key-password', 'outer-key-rejected'):
            self.run_driver(mode, program='Keybrf')
            with self.assertRaises(socket.timeout): self.listener.recv(8192)

    def test_editor_native_echo_is_not_duplicated(self):
        self.run_driver('outer-key-native', program='Keypad')
        self.assertEqual(self.receive(), (6, 0, 'native echo'))
        with self.assertRaises(socket.timeout): self.listener.recv(8192)

    def test_editor_space_shortcut_is_announced(self):
        self.run_driver('outer-key-space', program='Keybrf')
        self.assertEqual(self.receive(), (6, 0, 'space'))

    def test_editor_backspace_announces_only_successful_action(self):
        self.run_driver('outer-key-backspace', program='Keybrf')
        self.assertEqual(self.receive(), (7, 0, 'backspace'))

    def test_stock_and_nonprivate_editors_keep_original_policy(self):
        for editor, private in [('appmenu', True), ('Keypad', False)]:
            result = self.run_driver('outer-key-character', program=editor, private=private)
            self.assertIn(b'original=1 result=1', result.stdout)
            with self.assertRaises(socket.timeout): self.listener.recv(8192)

    def test_character_call_uses_utf8(self):
        self.run_driver('character')
        self.assertEqual(self.receive(), (2, 0, '😀'))

    def test_visible_prompt_uses_speech_label_and_preserves_original_call(self):
        self.run_driver('prompt')
        self.assertEqual(self.receive(), (8, 0, 'Time and date'))

    def test_speech_adapter_with_its_own_audio_client_hooks_still_captures_without_firmware_speech(self):
        # nls-speech's audioclient.cpp is in the same adapter and defines playMixed itself;
        # the firmware here (3.0.1) has no audio client, so prompts are still captured.
        extra = self.dir / 'audioclient.cpp'
        extra.write_text('extern "C" const int nls_speech_firmware_speech = 1;\n'
                         'extern "C" void mixed() asm("_ZN14libaudioclient20DBusAudioServerProxy9playMixed'
                         'ENS_15MessagePriorityERKSt6vectorIhSaIhEERKb");\nextern "C" void mixed() {}\n')
        self.library = self.dir / 'speech-adapter.so'
        subprocess.run([COMPILER, '-shared', '-fPIC', '-O2', '-fno-rtti', str(ROOT / 'capture.cpp'), str(extra),
                        '-ldl', '-o', str(self.library)], check=True)
        self.run_driver('prompt')
        self.assertEqual(self.receive(), (8, 0, 'Time and date'))

    def test_edit_field_keyboard_echo_is_captured_where_the_firmware_does_not_speak_it(self):
        self.run_driver('word-echo')
        self.assertEqual(self.receive(), (6, 0, 'ab'))

    def test_edit_field_keyboard_echo_keeps_password_silence_and_native_echo(self):
        for mode in ('word-echo-password', 'word-echo-native'):
            with self.subTest(mode=mode):
                self.run_driver(mode)
                with self.assertRaises(socket.timeout):
                    self.listener.recv(8192)

    def test_native_choice_override_announces_title_and_selected_display_label(self):
        self.run_driver('choice-visible')
        self.assertEqual(self.receive(), (8, 0, 'Synthesizer: eSpeak'))

    def test_keyboard_echo_defaults_to_words_without_firmware_settings(self):
        # The driver exits with the Displayer's keyboard echo mode after a prompt refresh.
        for mode, fixture, expected in [('echo-mode-0', None, 1), ('echo-mode-2', None, 2),
                                        ('echo-mode-0', self.with_settings, 0)]:
            with self.subTest(mode=mode, settings=fixture is not None):
                self.run_driver(mode, fixture=fixture, expected=expected)
                self.receive()

    def test_navigation_echo_repeated_within_one_key_is_captured_once(self):
        self.run_driver('navigation-twice')
        self.assertEqual([self.receive() for _ in range(2)], [(3, 0, 'Second paragraph.')] * 2)
        with self.assertRaises(socket.timeout): self.listener.recv(8192)

    def test_toggle_announces_title_and_value_and_its_flip(self):
        self.run_driver('toggle')
        self.assertEqual([self.receive() for _ in range(2)],
                         [(8, 0, 'format markers: off'), (8, 0, 'format markers: on')])

    def test_choice_missing_public_getter_falls_back_to_title(self):
        self.run_driver('choice-visible', fixture=self.no_choice_getter)
        self.assertEqual(self.receive(), (8, 0, 'Synthesizer'))

    def test_choice_value_changes_are_announced_and_identical_refreshes_are_deduplicated(self):
        self.run_driver('choice-sequence')
        self.assertEqual([self.receive() for _ in range(3)],
                         [(8, 0, 'Synthesizer: ' + value) for value in ('eSpeak', 'DECtalk', 'eSpeak')])
        with self.assertRaises(socket.timeout): self.listener.recv(8192)

    def test_choice_regaining_focus_announces_same_value(self):
        self.run_driver('choice-refocused')
        self.assertEqual([self.receive() for _ in range(2)], [(8, 0, 'Synthesizer: eSpeak')] * 2)

    def test_choice_label_handles_unicode_and_empty_parts(self):
        for mode, expected in [('choice-unicode', 'Synthesizer: Français — voix'),
                               ('choice-no-title', 'eSpeak'), ('choice-no-value', 'Synthesizer')]:
            self.run_driver(mode)
            self.assertEqual(self.receive(), (8, 0, expected))

    def test_hidden_disabled_and_failed_choice_capture_preserve_native_result_and_errno(self):
        for mode, prompts in [('choice-hidden', True), ('choice-visible', False), ('choice-getter-failure', True)]:
            self.run_driver(mode, prompts=prompts)
            with self.assertRaises(socket.timeout): self.listener.recv(8192)

    def test_animated_prompt_emits_once_without_restarting_speech(self):
        self.run_driver('sequence:animated-prompt')
        self.assertEqual(self.receive(), (8, 0, 'Loading.'))
        with self.assertRaises(socket.timeout): self.listener.recv(8192)

    def test_real_label_changes_and_returning_to_label_are_announced(self):
        self.run_driver('sequence:changed-prompt')
        self.assertEqual([self.receive() for _ in range(3)],
                         [(8, 0, 'Loading.'), (8, 0, 'Ready'), (8, 0, 'Loading.')])
        with self.assertRaises(socket.timeout): self.listener.recv(8192)

    def test_new_prompt_with_same_stable_label_is_announced(self):
        self.run_driver('sequence:new-prompt')
        self.assertEqual([self.receive() for _ in range(2)],
                         [(8, 0, 'Loading.'), (8, 0, 'Loading...')])
        with self.assertRaises(socket.timeout): self.listener.recv(8192)

    def test_same_prompt_regaining_focus_is_announced(self):
        self.run_driver('sequence:refocused-prompt')
        self.assertEqual([self.receive() for _ in range(2)],
                         [(8, 0, 'Loading.'), (8, 0, 'Loading...')])
        with self.assertRaises(socket.timeout): self.listener.recv(8192)

    def test_blank_label_ends_the_previous_announcement_context(self):
        self.run_driver('sequence:blank-prompt')
        self.assertEqual([self.receive() for _ in range(2)],
                         [(8, 0, 'Loading.'), (8, 0, 'Loading.')])
        with self.assertRaises(socket.timeout): self.listener.recv(8192)

    def test_new_process_announces_the_same_label(self):
        self.run_driver('sequence:animated-prompt')
        self.assertEqual(self.receive(), (8, 0, 'Loading.'))
        self.run_driver('sequence:animated-prompt')
        self.assertEqual(self.receive(), (8, 0, 'Loading.'))
        with self.assertRaises(socket.timeout): self.listener.recv(8192)

    def test_explicit_phrase_repeat_survives_animated_prompt_filter(self):
        self.run_driver('sequence:repeat-phrase')
        self.assertEqual([self.receive() for _ in range(2)],
                         [(8, 0, 'Loading.'), (1, 2, 'Loading..')])
        with self.assertRaises(socket.timeout): self.listener.recv(8192)

    def test_numeric_punctuation_and_decimal_changes_are_preserved(self):
        self.run_driver('sequence:numeric-prompts')
        self.assertEqual([self.receive() for _ in range(4)],
                         [(8, 0, text) for text in
                          ['Value 1.', 'Value 1..', 'Value 1.2.', 'Value 1.3.']])

    def test_hidden_prompt_does_not_produce_a_menu_announcement(self):
        self.run_driver('hidden-prompt')
        with self.assertRaises(socket.timeout):
            self.listener.recv(8192)

    def test_empty_phrase_sends_nothing(self):
        self.run_driver('')
        with self.assertRaises(socket.timeout):
            self.listener.recv(8192)

    def test_headphone_volume_is_handled_without_stock_error_beep(self):
        self.run_driver('key-volume-up', expected=10)
        self.assertEqual(self.receive(), (10, 0, 'volume'))

    def test_unplugged_volume_keeps_stock_beep(self):
        self.jack.write_text('0')
        self.run_driver('key-volume-up')
        with self.assertRaises(socket.timeout): self.listener.recv(8192)

    def test_volume_falls_back_when_worker_is_absent(self):
        self.run_driver('key-volume-up', path=self.dir / 'absent.sock')

    def test_jack_read_error_preserves_stock_feedback(self):
        self.jack.write_text('?')
        self.run_driver('key-volume-up')
        with self.assertRaises(socket.timeout): self.listener.recv(8192)

    def test_unrelated_keys_and_character_s_are_preserved(self):
        self.run_driver('key-other')
        self.run_driver('key-character')
        with self.assertRaises(socket.timeout): self.listener.recv(8192)

    def test_chameleon_rate_shortcuts_send_control_requests(self):
        self.run_driver('key-rate-up', expected=10)
        self.assertEqual(self.receive(), (9, 0, 'rate-up'))
        self.run_driver('key-rate-down', expected=10)
        self.assertEqual(self.receive(), (9, 0, 'rate-down'))

    def test_stop_speech_key_stops_every_queue_without_firmware_speech(self):
        self.run_driver('key-stop-speech', expected=10)
        packet = self.listener.recv(8192)
        self.assertEqual(packet[:8], b'NLA1\x0e\x00\xff\x00')

    def test_rate_hold_and_release_do_not_apply_an_extra_step(self):
        self.run_driver('key-rate-up-held')
        self.run_driver('key-rate-up-release')
        with self.assertRaises(socket.timeout): self.listener.recv(8192)

    def test_audio_adapter_alone_does_not_capture_speech_or_rate(self):
        self.library = self.audio_library
        self.run_driver('main menu')
        self.run_driver('key-rate-up')
        self.run_driver('choice-visible')
        with self.assertRaises(socket.timeout): self.listener.recv(8192)
        self.run_driver('key-volume-up', expected=10)
        self.assertEqual(self.receive(), (10, 0, 'volume'))

    def test_speech_adapter_alone_preserves_volume(self):
        self.audio_library = self.library
        self.run_driver('key-volume-up')
        with self.assertRaises(socket.timeout): self.listener.recv(8192)

    def test_long_phrase_is_bounded_at_a_utf8_boundary(self):
        self.run_driver('a' * 4095 + '😀tail')
        self.assertEqual(self.receive()[2], 'a' * 4095)


HW_LABEL_FIXTURE = r'''
#include <vector>
static unsigned live_hw_labels = 0;
// The 3.1 ABI is a vptr, three vector pointers, and a tail word (20 bytes on ARM).
// Native code manages the vector representation: the adapter must invoke D1,
// never assume an element type or delete a borrowed label.
struct HWLabel {
    std::vector<std::string> text;
    unsigned flags = 0;
    explicit HWLabel(const std::string &value) : text{value} { ++live_hw_labels; }
    HWLabel(const HWLabel &other) : text(other.text) { ++live_hw_labels; }
    virtual ~HWLabel() { --live_hw_labels; }
};
extern "C" std::string hw_tts(const void *) asm("_ZNK7HWLabel12getTTSStringB5cxx11Ev");
extern "C" std::string hw_tts(const void *object) {
    const auto &label = *static_cast<const HWLabel *>(object);
    if (label.text.front() == "throw-label") throw std::runtime_error("label resolution failed");
    errno = EINVAL;
    return label.text.front();
}
extern "C" void hw_play(void *, const void *, bool) asm("_ZN9Displayer14playAudioLabelERK7HWLabelb");
'''

FIXTURE_31 = FIXTURE.replace('struct Label {', HW_LABEL_FIXTURE + '\nstruct Label {')
FIXTURE_31 = FIXTURE_31.replace(
    'static std::shared_ptr<Label> get_label(void *object) {\n'
    '    return static_cast<TestPrompt *>(object)->label;\n}',
    'static HWLabel get_label(void *object) {\n'
    '    return HWLabel(static_cast<TestPrompt *>(object)->label->text);\n}')
FIXTURE_31 = FIXTURE_31.replace(
    'std::string choice_key(const void *) asm("_ZNK19MultipleValuePrompt13getCurrentKeyB5cxx11Ev")',
    'HWLabel choice_key(const void *) asm("_ZNK19MultipleValuePrompt13getCurrentKeyEv")')
FIXTURE_31 = FIXTURE_31.replace('std::string choice_key(const void *object)', 'HWLabel choice_key(const void *object)')
FIXTURE_31 = FIXTURE_31.replace('return prompt.value;', 'return HWLabel(prompt.value);')
FIXTURE_31 = FIXTURE_31.replace('prompt.getter_throws = mode ==',
    'if (mode == "choice-native-speech") prompt.value = "Nested native";\n    prompt.getter_throws = mode ==')
FIXTURE_31 = FIXTURE_31.replace('++prompt.choice_calls; prompt.choice_forced = force;',
    '++prompt.choice_calls; prompt.choice_forced = force;\n'
    '    if (prompt.value == "Nested native") { HWLabel label(prompt.value); hw_play(nullptr, &label, true); }')
FIXTURE_31 = FIXTURE_31.replace('if (prompt.calls != 0 ||', 'if (live_hw_labels || prompt.calls != 0 ||')
FIXTURE_31 = FIXTURE_31.replace('return prompt.calls == 1 &&', 'return !live_hw_labels && prompt.calls == 1 &&')
FIXTURE_31 += r'''
static unsigned stock_speech_calls = 0;
extern "C" void hw_play(void *, const void *, bool) asm("_ZN9Displayer14playAudioLabelERK7HWLabelb");
extern "C" void hw_play(void *, const void *, bool) { ++stock_speech_calls; }
extern "C" void hw_priority(void *, int, const void *, bool)
    asm("_ZN9Displayer14playAudioLabelEN14libaudioclient15MessagePriorityERK7HWLabelb");
extern "C" void hw_priority(void *, int, const void *, bool) { ++stock_speech_calls; }
extern "C" void hw_navigation(void *, const std::string &, bool, bool, bool)
    asm("_ZN9Displayer14navigationEchoERKNSt7__cxx1112basic_stringIcSt11char_traitsIcESaIcEEEbbb");
extern "C" void hw_navigation(void *, const std::string &, bool, bool, bool) { ++stock_speech_calls; }
extern "C" int hw_from_firmware(const std::string &mode) {
    const std::string text = mode == "hw-empty" ? "" : mode == "hw-character" ? "\xf0\x9f\x98\x80" :
        mode == "hw-failed" ? "throw-label" : "Native 3.1 speech";
    {
        HWLabel label(text);
        errno = EDOM;
        if (mode == "hw-priority") hw_priority(nullptr, 3, &label, true);
        else if (mode == "hw-navigation") hw_navigation(nullptr, text, true, false, true);
        else hw_play(nullptr, &label, mode != "hw-queued");
        if (errno != EDOM || live_hw_labels != 1) return 28;
    }
    return live_hw_labels == 0 && stock_speech_calls == 0 ? 0 : 29;
}
'''
DRIVER_31 = DRIVER.replace('int main(', 'extern "C" int hw_from_firmware(const std::string &);\nint main(')
DRIVER_31 = DRIVER_31.replace(
    'if (argc > 1 && std::string(argv[1]).find("choice-") == 0)',
    'if (argc > 1 && std::string(argv[1]).find("hw-") == 0) return hw_from_firmware(argv[1]);\n'
    '    if (argc > 1 && std::string(argv[1]).find("choice-") == 0)')


class HwLabelCaptureTests(unittest.TestCase):
    fixture_source = FIXTURE_31
    driver_source = DRIVER_31
    setUpClass = classmethod(CaptureTests.setUpClass.__func__)
    setUp = CaptureTests.setUp
    run_driver = CaptureTests.run_driver
    receive = CaptureTests.receive

    def test_hwlabel_phrase_overloads_preserve_borrowed_label_and_errno(self):
        for mode, flags in [('hw-phrase', 2), ('hw-priority', 2), ('hw-queued', 0)]:
            self.run_driver(mode)
            self.assertEqual(self.receive(), (1, flags, 'Native 3.1 speech'))
            with self.assertRaises(socket.timeout): self.listener.recv(8192)

    def test_hwlabel_character_and_new_navigation_signature(self):
        self.run_driver('hw-character')
        self.assertEqual(self.receive(), (1, 2, '\U0001f600'))
        self.run_driver('hw-navigation')
        self.assertEqual(self.receive(), (3, 0, 'Native 3.1 speech'))

    def test_hwlabel_resolution_error_and_empty_label_stay_silent(self):
        for mode in ('hw-failed', 'hw-empty'):
            self.run_driver(mode)
            with self.assertRaises(socket.timeout): self.listener.recv(8192)

    def test_hwlabel_prompt_return_is_destroyed_and_original_refresh_is_preserved(self):
        self.run_driver('prompt')
        self.assertEqual(self.receive(), (8, 0, 'Time and date'))

    def test_hwlabel_choice_return_is_resolved_and_destroyed(self):
        self.run_driver('choice-sequence')
        self.assertEqual([self.receive() for _ in range(3)],
                         [(8, 0, 'Synthesizer: ' + value) for value in ('eSpeak', 'DECtalk', 'eSpeak')])
        with self.assertRaises(socket.timeout): self.listener.recv(8192)

    def test_hwlabel_missing_choice_getter_keeps_title(self):
        self.run_driver('choice-visible', fixture=self.no_choice_getter)
        self.assertEqual(self.receive(), (8, 0, 'Synthesizer'))

    def test_hwlabel_throwing_choice_getter_destroys_the_title(self):
        self.run_driver('choice-getter-failure')
        with self.assertRaises(socket.timeout): self.listener.recv(8192)

    def test_hwlabel_choice_native_speech_is_not_duplicated(self):
        self.run_driver('choice-native-speech')
        self.assertEqual(self.receive(), (8, 0, 'Synthesizer: Nested native'))
        with self.assertRaises(socket.timeout): self.listener.recv(8192)

    def test_hwlabel_adapter_disabled_prompt_capture_keeps_original_behavior(self):
        self.run_driver('choice-visible', prompts=False)
        with self.assertRaises(socket.timeout): self.listener.recv(8192)
        self.run_driver('choice-native-speech', prompts=False)
        self.assertEqual(self.receive(), (1, 2, 'Nested native'))


BUILD = Path(os.environ.get('NLS_AUDIO_BUILD_OUTPUT', ROOT / 'dist'))
LIMITS = {'GLIBC': (2, 26), 'GLIBCXX': (3, 4, 24), 'CXXABI': (1, 3, 11)}


@unittest.skipUnless((BUILD / 'nls-audio-keys.so').exists(),
                     'no ARM build in NLS_AUDIO_BUILD_OUTPUT')
class TargetBuildTests(unittest.TestCase):
    def test_arm_adapters_stay_inside_the_reader_library_versions(self):
        import re
        for name in ['nls-audio-keys.so']:
            path = BUILD / name
            if not path.exists():
                continue
            with self.subTest(name=name):
                output = subprocess.check_output(
                    ['arm-linux-gnueabihf-readelf', '-d', '-V', '--wide', str(path)], text=True)
                self.assertEqual(set(re.findall(r'Shared library: \[([^]]+)\]', output)),
                                 {'libstdc++.so.6', 'libdl.so.2', 'libc.so.6', 'libgcc_s.so.1'})
                self.assertNotRegex(output, r'RPATH|RUNPATH|GLIBC_PRIVATE|__isoc23')
                for family, version in re.findall(r'(GLIBCXX|GLIBC|CXXABI)_([0-9.]+)', output):
                    self.assertLessEqual(tuple(map(int, version.split('.'))), LIMITS[family],
                                         family + '_' + version)


if __name__ == '__main__':
    unittest.main()
