/* The worker retains a private playback child; requests follow speech lifetimes. */
#ifndef NLS_AUDIO_PULSE_CLIENT_H
#define NLS_AUDIO_PULSE_CLIENT_H
#include "pulse-proto.h"
#include <dirent.h>
#include <sys/prctl.h>

static int pp_channel = -1;
static pid_t pp_pid;
static void pp_stop(void);
static void pp_close_inherited(void) {
    if (pp_channel >= 0) { close(pp_channel); pp_channel = -1; }
}
static void pp_close_descriptors(int keep) {
    DIR *directory = opendir("/proc/self/fd");
    if (!directory) return;
    struct dirent *entry;
    while ((entry = readdir(directory))) {
        char *end; long fd = strtol(entry->d_name, &end, 10);
        if (!*end && fd >= 3 && fd != keep && fd != dirfd(directory)) close((int)fd);
    }
    closedir(directory);
}
static int pp_child_path(char *path, size_t size) {
    char release_path[PATH_MAX], product[64], version[64], extra[2];
    if (np_path(release_path, sizeof release_path, "/etc/sw-versions") < 0) return -1;
    FILE *file = fopen(release_path, "r");
    if (!file) return -1;
    int fields = fscanf(file, "%63s %63s %1s", product, version, extra);
    fclose(file);
    if (fields != 2 || strcmp(product, "NLS_eReader")) return -1;
    int alsa = !strcmp(version, "3.0.1_build3486");
    if (!alsa && strcmp(version, "3.1.0_build4432")) return -1;
    const char *override = getenv(alsa ? "NLS_AUDIO_ALSA_CHILD" : "NLS_AUDIO_PULSE_CHILD");
    if (!override) return np_path(path, size, alsa ? "/opt/lib/nls-audio/alsa" : "/opt/lib/nls-audio/pulse");
    if (!*override || strlen(override) >= size) return -1;
    strcpy(path, override); return 0;
}
static int pp_allowed(void) {
    char path[PATH_MAX], product[64], version[64], extra[2];
    if (np_path(path, sizeof path, "/etc/sw-versions") < 0) return 0;
    FILE *file = fopen(path, "r");
    if (!file) return 0;
    int fields = fscanf(file, "%63s %63s %1s", product, version, extra);
    fclose(file);
    if (fields != 2 || strcmp(product, "NLS_eReader") ||
        (strcmp(version, "3.1.0_build4432") && strcmp(version, "3.0.1_build3486"))) return 0;
    const char *player = getenv("NLS_AUDIO_APLAY");
    if (np_path(path, sizeof path, "/opt/lib/nls-audio/play") < 0) return 0;
    if (player && *player && strcmp(player, path)) return 0;
    struct stat state;
    if (!strcmp(version, "3.1.0_build4432") &&
        (np_path(path, sizeof path, "/tmp/pulse-socket") < 0 ||
         stat(path, &state) < 0 || !S_ISSOCK(state.st_mode))) return 0;
    return pp_child_path(path, sizeof path) == 0 && access(path, X_OK) == 0;
}
static void pp_ensure(void) {
    if (pp_pid > 0) {
        pid_t reaped = waitpid(pp_pid, NULL, WNOHANG);
        if (reaped == pp_pid || (reaped < 0 && errno == ECHILD)) { pp_pid = 0; pp_close_inherited(); }
    }
    if (pp_pid > 0 || !pp_allowed()) return;
    int pair[2];
    if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, pair)) return;
    pid_t parent = getpid(), child = fork();
    if (!child) {
        close(pair[0]);
        if (pair[1] != 3) { if (dup2(pair[1], 3) < 0) _exit(126); close(pair[1]); }
        if (fcntl(3, F_SETFD, 0) < 0) _exit(126);
        pp_close_descriptors(3);
        signal(SIGINT, SIG_DFL); signal(SIGTERM, SIG_DFL);
        prctl(PR_SET_PDEATHSIG, SIGTERM);
        if (getppid() != parent) _exit(126);
        char path[PATH_MAX];
        if (pp_child_path(path, sizeof path) < 0) _exit(126);
        execl(path, path, "3", (char *)NULL); _exit(127);
    }
    close(pair[1]);
    if (child < 0) { close(pair[0]); return; }
    pp_channel = pair[0]; pp_pid = child;
    /* No request descriptors are accepted before exec and connection succeed. */
    struct pollfd ready = {pp_channel, POLLIN, 0}; unsigned char ack = 0;
    if (poll(&ready, 1, 1000) <= 0 || recv(pp_channel, &ack, 1, MSG_DONTWAIT) != 1 || ack != 'R') pp_stop();
}
/* Called by a per-utterance process, never the worker parent. Success exits. */
static int pp_dispatch(int input) {
    if (pp_channel < 0) return -1;
    int control[2];
    if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, control)) return -1;
    struct pp_request request = {PP_MAGIC, 1}; struct iovec iov = {&request, sizeof request};
    union { struct cmsghdr align; unsigned char bytes[CMSG_SPACE(2 * sizeof(int))]; } ancillary;
    memset(&ancillary, 0, sizeof ancillary);
    struct msghdr message = {.msg_iov = &iov, .msg_iovlen = 1,
        .msg_control = ancillary.bytes, .msg_controllen = sizeof ancillary.bytes};
    struct cmsghdr *header = CMSG_FIRSTHDR(&message);
    header->cmsg_level = SOL_SOCKET; header->cmsg_type = SCM_RIGHTS; header->cmsg_len = CMSG_LEN(2 * sizeof(int));
    int descriptors[2] = {input, control[1]}; memcpy(CMSG_DATA(header), descriptors, sizeof descriptors);
    ssize_t sent;
    do { sent = sendmsg(pp_channel, &message, MSG_NOSIGNAL | MSG_DONTWAIT); } while (sent < 0 && errno == EINTR);
    close(control[1]); pp_close_inherited();
    if (sent != (ssize_t)sizeof request) { close(control[0]); return -1; }
    close(input); pp_close_descriptors(control[0]);
    unsigned char done = 0; ssize_t received;
    do { received = read(control[0], &done, 1); } while (received < 0 && errno == EINTR);
    close(control[0]);
    /* Acceptance transfers the request: never replay partially consumed audio. */
    _exit(received == 1 && done == 'D' ? 0 : 125);
}
static int pp_reaped(void) {
    pid_t result = waitpid(pp_pid, NULL, WNOHANG);
    if (result == pp_pid || (result < 0 && errno == ECHILD)) { pp_pid = 0; return 1; }
    return 0;
}
static void pp_stop(void) {
    pp_close_inherited();
    if (pp_pid <= 0) return;
    for (unsigned i = 0; i < 50; ++i) { if (pp_reaped()) return; usleep(10000); }
    kill(pp_pid, SIGTERM);
    for (unsigned i = 0; i < 50; ++i) { if (pp_reaped()) return; usleep(10000); }
    kill(pp_pid, SIGKILL);
    while (waitpid(pp_pid, NULL, 0) < 0 && errno == EINTR) {}
    pp_pid = 0;
}
#endif
