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
static int wake[2] = {-1, -1};
static char state_path[sizeof ((struct sockaddr_un *)0)->sun_path];
static void child_exited(int signal_number) {
    (void)signal_number;
    const int saved_errno = errno;
    if (wake[1] >= 0) (void)!write(wake[1], "c", 1);
    errno = saved_errno;
}
static pid_t speaker;
static int volume = 32;
/* 3.1: the firmware's audio server owns the volume of every output; the
 * worker leaves the keys and the headphone mixer to it and only says the
 * steps the apps report (capture kind 10). */
static int firmware_volume;
static np_preferences preferences;
static void speak(const unsigned char *text, size_t size, int with_blip);
static void boundary_beep(void);

/* The firmware's speech queues: one per priority, 0 most important, shared
 * by every app. An interrupting phrase clears its own queue; a more important
 * queue cuts off a less important one, which says its phrase again after. A
 * queue that drains is reported to the apps that subscribed, and the state
 * file holds one byte per queue ('1' busy) for their queueIsEmpty. */
#define QUEUES 5
/* A reading connection's chunk (kind 16) keeps its sender, connection and
 * sequence; the app learns each chunk's end (kind 17), played or dropped. */
struct item { struct item *next; unsigned pid, connection, sequence; size_t size; unsigned char text[]; };
static struct item *queued[QUEUES], *current;
static int current_priority = -1, feedback, events = -1, state = -1;
/* An app's event socket: client-PID beside the worker's socket. (Not an
 * abstract name: those do not cross network namespaces.) */
static char socket_dir[sizeof ((struct sockaddr_un *)0)->sun_path];
static struct sockaddr_un subscribers[16];
static socklen_t subscriber_sizes[16];
static unsigned subscriber_count;
static struct { unsigned pid, connection; } paused[16];
static unsigned paused_count;
static void stop_queues(unsigned which);
static void feedback_interrupt(void);

static void announce_volume(int delta) {
    if (!headphones_connected()) return;
    if (delta > 0 && volume == 57) { boundary_beep(); return; }
    const char *text = delta > 0 ? "Volume up" : "Volume down";
    speak((const unsigned char *)text, strlen(text), 1);
}

/* A volume step the firmware made: "up", "down", or "top"/"bottom" when the
 * level was already at the end of its range. */
static void announce_firmware_volume(const unsigned char *step, size_t size) {
    if ((size == 3 && memcmp(step, "top", 3) == 0) || (size == 6 && memcmp(step, "bottom", 6) == 0)) {
        boundary_beep(); return;
    }
    const char *text = size == 2 && memcmp(step, "up", 2) == 0 ? "Volume up" :
        size == 4 && memcmp(step, "down", 4) == 0 ? "Volume down" : NULL;
    if (text) speak((const unsigned char *)text, strlen(text), 1);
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
    speaker = 0; feedback = 0;
}

static void reload_settings(void) {
    np_preferences changed;
    if (np_load(&changed) < 0) { perror("reload settings"); return; }
    if (preferences.value[NP_ENABLED] && !changed.value[NP_ENABLED]) { preferences = changed; stop_queues(255); stop_speech(); }
    if (!firmware_volume && changed.value[NP_VOLUME] != volume) (void)apply_volume(changed.value[NP_VOLUME]);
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
    feedback_interrupt();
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
    speaker = child; feedback = 1;
}

static int can_speak(size_t size, int with_blip) {
    const char *backend = getenv("NLS_AUDIO_SYNTHESIZER");
    if (!preferences.value[NP_ENABLED]) backend = NULL;
    return size && ((backend && *backend) || with_blip);
}

/* Starts one phrase's synthesis and playback; returns its process group. */
static pid_t start_speaker(const unsigned char *text, size_t size, int with_blip) {
    if (!can_speak(size, with_blip)) return 0;
    const char *backend = getenv("NLS_AUDIO_SYNTHESIZER");
    if (!preferences.value[NP_ENABLED]) backend = NULL;
    pp_ensure();
    int input[2];
    if (pipe(input) < 0) { perror("speech input pipe"); return 0; }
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
    if (child < 0) { perror("speech fork"); close(input[1]); return 0; }
    setpgid(child, child);
    // Text is never a shell command. A long phrase may not fit in the pipe;
    // a stopped engine's closed pipe ends the write (SIGPIPE is ignored).
    while (size && !stopping) {
        const ssize_t sent = write(input[1], text, size);
        if (sent < 0) { if (errno == EINTR) continue; break; }
        text += sent; size -= (size_t)sent;
    }
    close(input[1]);
    return child;
}

static void publish_state(void) {
    if (state < 0) return;
    char busy[QUEUES];
    for (int p = 0; p < QUEUES; ++p) busy[p] = queued[p] || current_priority == p ? '1' : '0';
    if (pwrite(state, busy, sizeof busy, 0) != (ssize_t)sizeof busy) perror("queue state");
}

static void notify_done(int priority) {
    unsigned char packet[12] = {'N', 'L', 'A', '1', 15, 0, (unsigned char)priority, 0};
    for (unsigned i = 0; i < subscriber_count;) {
        if (sendto(events, packet, sizeof packet, MSG_DONTWAIT | MSG_NOSIGNAL,
                   (struct sockaddr *)&subscribers[i], subscriber_sizes[i]) < 0 &&
            (errno == ECONNREFUSED || errno == ENOENT || errno == ENOTCONN)) {
            // A gone app's own socket file (client-PID beside ours) is removed.
            const size_t dir = strlen(socket_dir);
            if (errno == ECONNREFUSED && dir && !strncmp(subscribers[i].sun_path, socket_dir, dir) &&
                !strncmp(subscribers[i].sun_path + dir, "client-", 7))
                unlink(subscribers[i].sun_path);
            subscribers[i] = subscribers[--subscriber_count];
            subscriber_sizes[i] = subscriber_sizes[subscriber_count];
            continue;
        }
        ++i;
    }
}

static void subscribe(const unsigned char *name, size_t size) {
    if (!size || size >= sizeof subscribers[0].sun_path) return;
    struct sockaddr_un address = { .sun_family = AF_UNIX };
    memcpy(address.sun_path, name, size);
    const socklen_t length = (socklen_t)(offsetof(struct sockaddr_un, sun_path) + size);
    for (unsigned i = 0; i < subscriber_count; ++i)
        if (subscriber_sizes[i] == length && !memcmp(&subscribers[i], &address, length)) return;
    if (subscriber_count == sizeof subscribers / sizeof subscribers[0]) {
        memmove(subscribers, subscribers + 1, sizeof subscribers - sizeof subscribers[0]);
        memmove(subscriber_sizes, subscriber_sizes + 1, sizeof subscriber_sizes - sizeof subscriber_sizes[0]);
        --subscriber_count;
    }
    subscribers[subscriber_count] = address;
    subscriber_sizes[subscriber_count++] = length;
}

static int client_path(char *path, size_t size, unsigned pid) {
    const int length = snprintf(path, size, "%sclient-%u", socket_dir, pid);
    return length < 0 || (size_t)length >= size ? -1 : 0;
}

/* Apps subscribe once. When the worker starts again, take back the apps
 * whose client-PID sockets still answer, and remove the files of gone ones. */
static void adopt_clients(void) {
    char pattern[sizeof socket_dir + 8];
    if (snprintf(pattern, sizeof pattern, "%sclient-*", socket_dir) >= (int)sizeof pattern) return;
    glob_t clients;
    if (glob(pattern, 0, NULL, &clients) != 0) return;
    for (size_t i = 0; i < clients.gl_pathc; ++i) {
        const char *path = clients.gl_pathv[i];
        struct sockaddr_un address = { .sun_family = AF_UNIX };
        if (strlen(path) >= sizeof address.sun_path) continue;
        strcpy(address.sun_path, path);
        const int probe = socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0);
        if (probe < 0) break;
        if (connect(probe, (struct sockaddr *)&address, sizeof address) == 0)
            subscribe((const unsigned char *)path, strlen(path));
        else if (errno == ECONNREFUSED)
            unlink(path);
        close(probe);
    }
    globfree(&clients);
}

static void chunk_event(const struct item *item, int dropped) {
    if (!item->connection) return;
    unsigned char packet[21] = {'N', 'L', 'A', '1', 17, 0, (unsigned char)dropped, 0};
    for (unsigned i = 0; i < 4; ++i) {
        packet[12 + i] = (unsigned char)(item->connection >> (8 * i));
        packet[16 + i] = (unsigned char)(item->sequence >> (8 * i));
    }
    struct sockaddr_un address = { .sun_family = AF_UNIX };
    if (client_path(address.sun_path, sizeof address.sun_path, item->pid) < 0) return;
    if (sendto(events, packet, 20, MSG_DONTWAIT | MSG_NOSIGNAL, (struct sockaddr *)&address,
               (socklen_t)sizeof address) < 0 && errno == ECONNREFUSED)
        unlink(address.sun_path);   // its app is gone
}

static void drop(struct item *item) { chunk_event(item, 1); free(item); }

static int is_paused(const struct item *item) {
    for (unsigned i = 0; item->connection && i < paused_count; ++i)
        if (paused[i].pid == item->pid && paused[i].connection == item->connection) return 1;
    return 0;
}

/* The first item of a queue that may play: a paused connection's wait. */
static struct item **playable(int priority) {
    struct item **link = &queued[priority];
    while (*link && is_paused(*link)) link = &(*link)->next;
    return *link ? link : NULL;
}

static void clear_queue(int priority) {
    while (queued[priority]) { struct item *next = queued[priority]->next; drop(queued[priority]); queued[priority] = next; }
}

static void schedule(void) {
    int best = 0;
    while (best < QUEUES && !playable(best)) ++best;
    if (current) {
        if (best >= current_priority) return;
        // More important speech cuts this phrase off; it is said again after.
        stop_speech();
        current->next = queued[current_priority]; queued[current_priority] = current;
        current = NULL; current_priority = -1;
    }
    if (feedback && speaker > 0) return;
    while (best < QUEUES) {
        struct item **link = playable(best);
        current = *link; *link = current->next; current->next = NULL;
        current_priority = best;
        speaker = start_speaker(current->text, current->size, 0);
        if (speaker > 0) break;
        drop(current); current = NULL; current_priority = -1;
        if (!queued[best]) notify_done(best);
        while (best < QUEUES && !playable(best)) ++best;
    }
    publish_state();
}

/* The current phrase ended, by finishing or by being stopped. */
static void finish_current(void) {
    if (!current) return;
    const int priority = current_priority;
    chunk_event(current, 0);
    free(current); current = NULL; current_priority = -1;
    if (!queued[priority]) notify_done(priority);
}

static void enqueue(int priority, int flush, const unsigned char *text, size_t size,
                    unsigned pid, unsigned connection, unsigned sequence) {
    const int busy = queued[priority] || current_priority == priority;
    if (flush) {
        // The queue stays busy with the new phrase: no drained event between.
        clear_queue(priority);
        if (current_priority == priority) {
            stop_speech(); drop(current); current = NULL; current_priority = -1;
        }
    }
    unsigned count = 0;
    for (struct item *i = queued[priority]; i; i = i->next) ++count;
    struct item *item = count < 64 && size ? malloc(sizeof *item + size) : NULL;
    if (!item && connection) {
        const struct item refused = {NULL, pid, connection, sequence, 0};
        chunk_event(&refused, 1);
    }
    if (item) {
        item->next = NULL; item->size = size; memcpy(item->text, text, size);
        item->pid = pid; item->connection = connection; item->sequence = sequence;
        struct item **tail = &queued[priority];
        while (*tail) tail = &(*tail)->next;
        *tail = item;
    } else if (busy && !queued[priority] && current_priority != priority) notify_done(priority);
    schedule();
}

/* stopQueue(p), or every queue (255) or the applications' queues 1-3 (254). */
static void stop_queues(unsigned which) {
    for (int p = 0; p < QUEUES; ++p) {
        if (which < QUEUES ? (unsigned)p != which : which == 254 && (p < 1 || p > 3)) continue;
        const int busy = queued[p] || current_priority == p;
        clear_queue(p);
        if (current_priority == p) { stop_speech(); drop(current); current = NULL; current_priority = -1; }
        if (busy) notify_done(p);
    }
    schedule();
}

/* A reading connection stopped (18) drops its chunks; paused (19, flag 1)
 * its chunks wait, the one being said starting again on resume (flag 0). */
static void stop_connection(unsigned pid, unsigned connection) {
    for (int p = 0; p < QUEUES; ++p) {
        const int busy = queued[p] || current_priority == p;
        for (struct item **link = &queued[p]; *link;) {
            if ((*link)->pid == pid && (*link)->connection == connection) {
                struct item *gone = *link; *link = gone->next; drop(gone);
            } else link = &(*link)->next;
        }
        if (current && current_priority == p && current->pid == pid && current->connection == connection) {
            stop_speech(); drop(current); current = NULL; current_priority = -1;
        }
        if (busy && !queued[p] && current_priority != p) notify_done(p);
    }
    schedule();
}

static void pause_connection(unsigned pid, unsigned connection, int pause) {
    unsigned i = 0;
    while (i < paused_count && (paused[i].pid != pid || paused[i].connection != connection)) ++i;
    if (!pause) {
        if (i < paused_count) paused[i] = paused[--paused_count];
    } else if (i == paused_count && paused_count < sizeof paused / sizeof paused[0]) {
        paused[paused_count].pid = pid; paused[paused_count++].connection = connection;
        if (current && current->pid == pid && current->connection == connection) {
            stop_speech();
            current->next = queued[current_priority]; queued[current_priority] = current;
            current = NULL; current_priority = -1;
        }
    }
    schedule();
}

/* Volume and rate feedback cut queued speech off, like the firmware's own. */
static void feedback_interrupt(void) {
    stop_speech();
    finish_current();
    publish_state();
}

static void speak(const unsigned char *text, size_t size, int with_blip) {
    if (!can_speak(size, with_blip)) return;
    feedback_interrupt();
    speaker = start_speaker(text, size, with_blip);
    feedback = speaker > 0;
}

/* The firmware's speech toggle (baker's ToggleTTS) is the global TTSStatus
 * setting. 3.1's own speech applies it itself; captured speech (3.0.1, the
 * private editors) follows it here. Read again only when the file changes. */
static int speech_on(void) {
    static struct timespec seen;
    static int on = 1;
    char path[PATH_MAX];
    struct stat file;
    if (np_path(path, sizeof path, "/mnt/profile/userprofile/globalConfig.xml") < 0 || stat(path, &file) < 0)
        return on;
    if (file.st_mtim.tv_sec == seen.tv_sec && file.st_mtim.tv_nsec == seen.tv_nsec) return on;
    FILE *config = fopen(path, "r");
    if (!config) return on;
    char line[256];
    int found = 1;
    while (fgets(line, sizeof line, config))
        if (strstr(line, "<Setting name=\"TTSStatus\">")) { found = !strstr(line, ">false<"); break; }
    fclose(config);
    seen = file.st_mtim;
    on = found;
    return on;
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
    feedback_interrupt();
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
    speaker = child; feedback = 1;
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
    events = fd;
    if (speaking) {
        // Phrases end in their own process; a SIGCHLD wakes the loop for the next.
        if (pipe2(wake, O_CLOEXEC | O_NONBLOCK) < 0) { perror("wake pipe"); close(fd); unlink(path); return 1; }
        struct sigaction child_action = { .sa_handler = child_exited, .sa_flags = SA_NOCLDSTOP | SA_RESTART };
        sigemptyset(&child_action.sa_mask);
        sigaction(SIGCHLD, &child_action, NULL);
        const char *slash = strrchr(path, '/');
        if (slash && (size_t)(slash - path) + 1 < sizeof socket_dir) {
            memcpy(socket_dir, path, (size_t)(slash - path) + 1);
            adopt_clients();
        }
        if (slash && (size_t)(slash - path) + 8 < sizeof state_path) {
            memcpy(state_path, path, (size_t)(slash - path) + 1);
            strcpy(state_path + (slash - path) + 1, "queues");
            state = open(state_path, O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
            if (state < 0) perror("queue state");
            fchmod(state, 0644);
            publish_state();
        }
    }
    const char *owner = getenv("NLS_AUDIO_FIRMWARE_VOLUME");
    firmware_volume = owner && strcmp(owner, "1") == 0;
    const int keys = speaking && !firmware_volume ? volume_keys() : -1;
    int held = 0;
    long long repeat_at = 0;
    unsigned char previous[4108];
    ssize_t previous_size = 0;
    long long previous_at = 0;
    while (!stopping) {
        struct pollfd sources[3] = {{fd, POLLIN, 0}, {keys, POLLIN, 0}, {wake[0], POLLIN, 0}};
        // Notifications are a fast path: a nonblocking sender may encounter
        // a full capture queue. Durable preferences remain authoritative even
        // when that packet is dropped or no further text arrives.
        int timeout = speaking ? 200 : -1;
        if (held) {
            const long long remaining = repeat_at - milliseconds();
            const int repeat_timeout = remaining > 0 ? (int)remaining : 0;
            if (timeout < 0 || repeat_timeout < timeout) timeout = repeat_timeout;
        }
        if (poll(sources, 3, timeout) < 0) {
            if (errno == EINTR) continue;
            perror("audio poll"); break;
        }
        if (sources[2].revents & POLLIN) {
            char drained[64];
            while (read(wake[0], drained, sizeof drained) > 0) {}
        }
        if (speaker > 0 && waitpid(speaker, NULL, WNOHANG) == speaker) {
            speaker = 0;
            if (feedback) feedback = 0; else finish_current();
            schedule();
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
        static unsigned char packet[65549];
        const ssize_t size = recv(fd, packet, sizeof packet, 0);
        if (size < 0) { if (errno == EINTR) continue; perror("recv"); break; }
        if (size < 12 || size > 65548 || memcmp(packet, "NLA1", 4) != 0) continue;
        if (speaking && packet[4] >= 12 && packet[4] <= 19 && packet[4] != 15 && packet[4] != 17) {
            // 12: a phrase the firmware queued (byte 6 its priority, flags bit
            // 2 interrupt); 13: subscribe the sender's socket named by the
            // text to queue events; 14: stop queue byte 6. 16: a reading
            // chunk (u32 connection, u32 sequence, text) queued at byte 6;
            // 18: stop a connection; 19: pause (flags 1) or resume it.
            unsigned sender = 0, connection = 0, sequence = 0;
            for (unsigned i = 0; i < 4; ++i) {
                sender |= (unsigned)packet[8 + i] << (i * 8);
                if (size >= 16) connection |= (unsigned)packet[12 + i] << (i * 8);
                if (size >= 20) sequence |= (unsigned)packet[16 + i] << (i * 8);
            }
            const int priority = packet[6] < QUEUES ? packet[6] : 3;
            if (packet[4] == 12 && preferences.value[NP_ENABLED])
                enqueue(priority, packet[5] & 2, packet + 12, (size_t)size - 12, sender, 0, 0);
            if (packet[4] == 13) subscribe(packet + 12, (size_t)size - 12);
            if (packet[4] == 14) stop_queues(packet[6]);
            if (packet[4] == 16 && size >= 20 && connection)
                enqueue(priority, 0, packet + 20, preferences.value[NP_ENABLED] ? (size_t)size - 20 : 0,
                        sender, connection, sequence);
            if (packet[4] == 18 && size >= 16) stop_connection(sender, connection);
            if (packet[4] == 19 && size >= 16) pause_connection(sender, connection, packet[5] & 1);
            continue;
        }
        if (size > 4108) continue;
        if (speaking) {
            if (packet[4] == 11) {
                if (size == 27 && memcmp(packet + 12, "reload-settings", 15) == 0) reload_settings();
                continue;
            }
            if (packet[4] == 10) {
                if (firmware_volume) announce_firmware_volume(packet + 12, (size_t)size - 12);
                continue;
            }
            if (packet[4] == 9) {
                const size_t length = (size_t)size - 12;
                if (length == 7 && memcmp(packet + 12, "rate-up", 7) == 0) change_rate("rate-up");
                if (length == 9 && memcmp(packet + 12, "rate-down", 9) == 0) change_rate("rate-down");
                continue;
            }
            if (packet[4] >= 1 && packet[4] <= 8) {
                if (!preferences.value[NP_ENABLED] || !speech_on()) continue;
                if (!preferences.value[NP_KEYBOARD_ECHO] &&
                    (packet[4] == 2 || packet[4] == 6 || packet[4] == 7)) continue;
                const long long now = milliseconds();
                // A visible prompt can refresh twice as an app opens, and a
                // line can be captured as a refresh and as navigation at
                // once: the same text within 300 ms is said once. Keep
                // repeated keyboard characters and repeated moves (over
                // "ll", say) audible.
                const int keyboard = packet[4] == 2 || packet[4] == 6 || packet[4] == 7;
                if (!keyboard && (packet[4] == 8 || packet[4] != previous[4]) &&
                    previous_size == size && now - previous_at < 300 &&
                    memcmp(previous + 12, packet + 12, (size_t)size - 12) == 0)
                    continue;
                memcpy(previous, packet, size);
                previous_size = size;
                previous_at = now;
                // Captured speech interrupts what is being said, as the
                // firmware's own does, except a phrase (speakPhrase, kind 1)
                // that the firmware queues: its flags lack the interrupt bit.
                enqueue(3, packet[4] != 1 || (packet[5] & 2), packet + 12, (size_t)size - 12, 0, 0, 0);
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
    for (int p = 0; p < QUEUES; ++p) clear_queue(p);
    free(current);
    pp_stop();
    if (keys >= 0) close(keys);
    if (state >= 0) { close(state); unlink(state_path); }
    close(fd);
    unlink(path);
    return 0;
}
