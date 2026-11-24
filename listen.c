#define _GNU_SOURCE
// Speech and physical volume-key worker for the NLS firmware adapter.
#include <errno.h>
#include <fcntl.h>
#include <glob.h>
#include <linux/input.h>
#include <poll.h>
#include <signal.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/ioctl.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>
#include <time.h>
#include "headphones.h"
#include "preferences.h"
#include "pulse-client.h"

static volatile sig_atomic_t stopping;
static void stop(int signal_number) { (void)signal_number; stopping = 1; }
static pid_t speaker;
static int volume = 32;
static np_preferences preferences;
static void speak(const unsigned char *text, size_t size, int with_blip);
static void boundary_beep(void);

static void announce_volume(int delta) {
    if (!headphones_connected()) return;
    if (delta > 0 && volume == 57) { boundary_beep(); return; }
    const char *text = delta > 0 ? "Volume up" : "Volume down";
    speak((const unsigned char *)text, strlen(text), 1);
}

static long long milliseconds(void) {
    struct timespec time;
    clock_gettime(CLOCK_MONOTONIC, &time);
    return (long long)time.tv_sec * 1000 + time.tv_nsec / 1000000;
}

static int volume_keys(void) {
    const char *specified = getenv("NLS_AUDIO_INPUT");
    if (specified && *specified) return open(specified, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    glob_t devices;
    if (glob("/dev/input/event*", 0, NULL, &devices) != 0) return -1;
    int found = -1;
    for (size_t i = 0; i < devices.gl_pathc; ++i) {
        int fd = open(devices.gl_pathv[i], O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        if (fd < 0) continue;
        char name[128] = {0};
        unsigned char keys[(KEY_MAX + 8) / 8] = {0};
        if (ioctl(fd, EVIOCGNAME(sizeof name), name) >= 0 && strcmp(name, "gpio_keys") == 0 &&
            ioctl(fd, EVIOCGBIT(EV_KEY, sizeof keys), keys) >= 0 &&
            (keys[KEY_VOLUMEUP / 8] & (1U << (KEY_VOLUMEUP % 8))) &&
            (keys[KEY_VOLUMEDOWN / 8] & (1U << (KEY_VOLUMEDOWN % 8)))) {
            found = fd;
            fprintf(stderr, "Volume keys: %s\n", devices.gl_pathv[i]);
            break;
        }
        close(fd);
    }
    globfree(&devices);
    return found;
}

static int apply_volume(int level) {
    const pid_t child = fork();
    if (child == 0) {
        pp_close_inherited();
        char value[16];
        snprintf(value, sizeof value, "%d", level);
        const char *path = getenv("NLS_AUDIO_AMIXER");
        if (!path || !*path) path = "/usr/bin/amixer";
        execl(path, path, "-q", "-c", "0", "sset", "Headphone", value,
              level ? "unmute" : "mute", (char *)NULL);
        perror("amixer"); _exit(127);
    }
    if (child < 0) { perror("volume fork"); return -1; }
    int status = 0;
    while (waitpid(child, &status, 0) < 0 && errno == EINTR) {}
    if (WIFEXITED(status) && WEXITSTATUS(status) == 0) {
        volume = level;
        fprintf(stderr, "Headphone volume: %d\n", volume);
        return 0;
    }
    fputs("Could not set headphone volume\n", stderr);
    return -1;
}

static int apply_preference_volume(const np_preferences *changed) {
    const int level = changed->value[NP_VOLUME];
    return level == volume ? 0 : apply_volume(level);
}

static void change_volume(int delta) {
    np_preferences changed;
    if (np_update_apply(NP_VOLUME, delta, 1, NULL, 0, &changed, apply_preference_volume) < 0) {
        perror("persist headphone volume"); return;
    }
    preferences = changed;
    announce_volume(delta);
}

static void stop_speech(void) {
    if (speaker <= 0) return;
    kill(-speaker, SIGTERM);
    while (waitpid(speaker, NULL, 0) < 0 && errno == EINTR) {}
    speaker = 0;
}

static void reload_settings(void) {
    np_preferences changed;
    if (np_load(&changed) < 0) { perror("reload settings"); return; }
    if (preferences.value[NP_ENABLED] && !changed.value[NP_ENABLED]) stop_speech();
    if (changed.value[NP_VOLUME] != volume) (void)apply_volume(changed.value[NP_VOLUME]);
    preferences = changed;
}

static void play_file_child(const char *setting, const char *fallback) {
    const char *path = getenv("NLS_AUDIO_APLAY");
    const char *sound = getenv(setting);
    if (!path || !*path) path = "/usr/bin/aplay";
    if (!sound || !*sound) sound = fallback;
    if(pp_channel>=0){int input=open(sound,O_RDONLY|O_CLOEXEC);if(input>=0){pp_dispatch(input);close(input);}}
    pp_close_inherited();
    execl(path, path, "-q", "-D", "nls_headphones", sound, (char *)NULL);
    perror("volume tone"); _exit(127);
}

static void boundary_beep(void) {
    stop_speech();
    pp_ensure();
    const pid_t child = fork();
    if (child == 0) {
        setpgid(0, 0);
        signal(SIGINT, SIG_DFL);
        signal(SIGTERM, SIG_DFL);
        play_file_child("NLS_AUDIO_BOUNDARY_WAV", "/opt/lib/nls-audio/boundary.wav");
    }
    if (child < 0) { perror("boundary fork"); return; }
    setpgid(child, child);
    speaker = child;
}

static void speak(const unsigned char *text, size_t size, int with_blip) {
    if (!size) return;
    const char *backend = getenv("NLS_AUDIO_SYNTHESIZER");
    if (!preferences.value[NP_ENABLED]) backend = NULL;
    if ((!backend || !*backend) && !with_blip) return;
    stop_speech();
    pp_ensure();
    int input[2];
    if (pipe(input) < 0) { perror("speech input pipe"); return; }
    const pid_t child = fork();
    if (child == 0) {
        setpgid(0, 0);
        signal(SIGINT, SIG_DFL);
        signal(SIGTERM, SIG_DFL);
        close(input[1]);
        if (with_blip) {
            const pid_t tone = fork();
            if (tone == 0)
                play_file_child("NLS_AUDIO_STEP_WAV", "/opt/lib/nls-audio/step.wav");
            if (tone > 0) {
                while (waitpid(tone, NULL, 0) < 0 && errno == EINTR) {}
            } else perror("volume blip fork");
        }
        if (!backend || !*backend) { close(input[0]); _exit(0); }
        int audio[2];
        if (pipe(audio) < 0) _exit(126);
        const pid_t engine = fork();
        if (engine < 0) _exit(126);
        if (engine == 0) {
            pp_close_inherited();
            dup2(input[0], STDIN_FILENO);
            dup2(audio[1], STDOUT_FILENO);
            close(input[0]); close(audio[0]); close(audio[1]);
            execl(backend, backend, "say", (char *)NULL);
            perror("synthesizer"); _exit(127);
        }
        close(input[0]); close(audio[1]);
        dup2(audio[0], STDIN_FILENO);
        close(audio[0]);
        pp_dispatch(STDIN_FILENO);
        pp_close_inherited();
        const char *path = getenv("NLS_AUDIO_APLAY");
        if (!path || !*path) path = "/usr/bin/aplay";
        execl(path, path, "-q", "-D", "nls_headphones", (char *)NULL);
        perror("aplay"); _exit(127);
    }
    close(input[0]);
    if (child < 0) { perror("speech fork"); close(input[1]); return; }
    setpgid(child, child);
    speaker = child;
    // The bounded packet fits in an empty pipe; text is never a shell command.
    while (size && !stopping) {
        const ssize_t sent = write(input[1], text, size);
        if (sent < 0) { if (errno == EINTR) continue; break; }
        text += sent; size -= (size_t)sent;
    }
    close(input[1]);
}

static void change_rate(const char *command) {
    const char *backend = getenv("NLS_AUDIO_SYNTHESIZER");
    if (!backend || !*backend) return;
    // Commit each control before consuming the next packet. WAV production
    // remains cancellable, but a new prompt must never cancel a rate step.
    const pid_t control = fork();
    if (control == 0) {
        pp_close_inherited();
        execl(backend, backend, command, "--quiet", (char *)NULL);
        _exit(127);
    }
    if (control < 0) { perror("rate control fork"); return; }
    int status = 0;
    while (waitpid(control, &status, 0) < 0 && errno == EINTR) {}
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) return;
    stop_speech();
    const int connected = headphones_connected();
    if (!connected || !preferences.value[NP_ENABLED]) return;
    pp_ensure();
    const pid_t child = fork();
    if (child == 0) {
        setpgid(0, 0);
        signal(SIGINT, SIG_DFL);
        signal(SIGTERM, SIG_DFL);
        int audio[2];
        if (pipe(audio) < 0) _exit(126);
        const pid_t engine = fork();
        if (engine < 0) _exit(126);
        if (engine == 0) {
            pp_close_inherited();
            dup2(audio[1], STDOUT_FILENO);
            close(audio[0]); close(audio[1]);
            execl(backend, backend, "announce-rate", (char *)NULL);
            _exit(127);
        }
        dup2(audio[0], STDIN_FILENO);
        close(audio[0]); close(audio[1]);
        pp_dispatch(STDIN_FILENO);
        pp_close_inherited();
        const char *player = getenv("NLS_AUDIO_APLAY");
        if (!player || !*player) player = "/usr/bin/aplay";
        execl(player, player, "-q", "-D", "nls_headphones", (char *)NULL);
        _exit(127);
    }
    if (child < 0) { perror("rate fork"); return; }
    setpgid(child, child);
    speaker = child;
}

int main(int argc, char **argv) {
    if (np_load(&preferences) < 0) { perror("load settings"); return 1; }
    volume = preferences.value[NP_VOLUME];
    const char *initial = getenv("NLS_AUDIO_INITIAL_VOLUME");
    if (initial && *initial) {
        char *end;
        const long value = strtol(initial, &end, 10);
        if (!*end && value >= 0 && value <= 57) {
            volume = (int)value;
            if (np_update(NP_VOLUME, volume, 0, NULL, 0, &preferences) < 0) {
                perror("persist initial volume"); return 1;
            }
        }
    }
    const int speaking = argc > 1 && strcmp(argv[1], "--speak") == 0;
    const int path_index = speaking ? 2 : 1;
    const char *path = argc > path_index ? argv[path_index] : "/run/nls-audio/capture.sock";
    struct sockaddr_un address = { .sun_family = AF_UNIX };
    if (strlen(path) >= sizeof address.sun_path) return 2;
    strcpy(address.sun_path, path);
    const int fd = socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (fd < 0) { perror("socket"); return 1; }
    umask(077);
    if (bind(fd, (struct sockaddr *)&address, sizeof address) < 0) {
        perror("bind"); close(fd); return 1;
    }
    struct sigaction action = { .sa_handler = stop };
    sigemptyset(&action.sa_mask);
    sigaction(SIGINT, &action, NULL);
    sigaction(SIGTERM, &action, NULL);
    signal(SIGPIPE, SIG_IGN);
    const int keys = speaking ? volume_keys() : -1;
    int held = 0;
    long long repeat_at = 0;
    unsigned char previous[4108];
    ssize_t previous_size = 0;
    long long previous_at = 0;
    while (!stopping) {
        struct pollfd sources[2] = {{fd, POLLIN, 0}, {keys, POLLIN, 0}};
        // Notifications are a fast path: a nonblocking sender may encounter
        // a full capture queue. Durable preferences remain authoritative even
        // when that packet is dropped or no further text arrives.
        int timeout = speaking ? 200 : -1;
        if (held) {
            const long long remaining = repeat_at - milliseconds();
            const int repeat_timeout = remaining > 0 ? (int)remaining : 0;
            if (timeout < 0 || repeat_timeout < timeout) timeout = repeat_timeout;
        }
        if (poll(sources, 2, timeout) < 0) {
            if (errno == EINTR) continue;
            perror("audio poll"); break;
        }
        if (speaking) reload_settings();
        if (sources[1].revents & POLLIN) {
            struct input_event event;
            if (read(keys, &event, sizeof event) == sizeof event && event.type == EV_KEY &&
                (event.code == KEY_VOLUMEUP || event.code == KEY_VOLUMEDOWN)) {
                if (event.value == 1) {
                    held = event.code == KEY_VOLUMEUP ? 1 : -1;
                    change_volume(held);
                    repeat_at = milliseconds() + 450;
                } else if (event.value == 0) {
                    const int released = event.code == KEY_VOLUMEUP ? 1 : -1;
                    if (held == released) held = 0;
                }
            }
        }
        if (held && milliseconds() >= repeat_at) {
            change_volume(held);
            repeat_at = milliseconds() + 100;
        }
        if (!(sources[0].revents & POLLIN)) continue;
        unsigned char packet[4109];
        const ssize_t size = recv(fd, packet, sizeof packet, 0);
        if (size < 0) { if (errno == EINTR) continue; perror("recv"); break; }
        if (size < 12 || size > 4108 || memcmp(packet, "NLA1", 4) != 0) continue;
        if (speaking) {
            if (packet[4] == 11) {
                if (size == 27 && memcmp(packet + 12, "reload-settings", 15) == 0) reload_settings();
                continue;
            }
            if (packet[4] == 9) {
                const size_t length = (size_t)size - 12;
                if (length == 7 && memcmp(packet + 12, "rate-up", 7) == 0) change_rate("rate-up");
                if (length == 9 && memcmp(packet + 12, "rate-down", 9) == 0) change_rate("rate-down");
                continue;
            }
            if (packet[4] >= 1 && packet[4] <= 8) {
                if (!preferences.value[NP_ENABLED]) continue;
                if (!preferences.value[NP_KEYBOARD_ECHO] &&
                    (packet[4] == 2 || packet[4] == 6 || packet[4] == 7)) continue;
                const long long now = milliseconds();
                // A visible prompt can refresh twice as an app opens. Keep
                // real navigation and repeated keyboard characters audible.
                if (packet[4] == 8 && previous_size == size &&
                    now - previous_at < 300 && memcmp(previous, packet, size) == 0)
                    continue;
                memcpy(previous, packet, size);
                previous_size = size;
                previous_at = now;
                speak(packet + 12, (size_t)size - 12, 0);
            }
            continue;
        }
        unsigned pid = 0;
        for (unsigned i = 0; i < 4; ++i) pid |= (unsigned)packet[8 + i] << (i * 8);
        printf("{\"kind\":%u,\"flags\":%u,\"pid\":%u,\"text\":\"",
               packet[4], packet[5], pid);
        for (ssize_t i = 12; i < size; ++i) {
            const unsigned char c = packet[i];
            if (c == '"' || c == '\\') { putchar('\\'); putchar(c); }
            else if (c < 32 || c == 127) printf("\\u%04x", c);
            else putchar(c);
        }
        puts("\"}");
        fflush(stdout);
    }
    stop_speech();
    pp_stop();
    if (keys >= 0) close(keys);
    close(fd);
    unlink(path);
    return 0;
}
