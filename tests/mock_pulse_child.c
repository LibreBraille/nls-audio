/* Exercise the real worker's FD handoff and lifetime without a host Pulse server. */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <sys/socket.h>
#include <unistd.h>
#include <string.h>
static void record(const char *line) {
    char path[4096];
    snprintf(path, sizeof path, "%s/pulse-events", getenv("NLS_AUDIO_ROOT"));
    FILE *file = fopen(path, "a");
    if (file) { fprintf(file, "%s\n", line); fclose(file); }
}
int main(void) {
    char line[100];
    snprintf(line, sizeof line, "START %ld", (long)getpid()); record(line);
    if (getenv("NLS_PULSE_TEST_READY_FAIL")) return 7;
    if (getenv("NLS_PULSE_TEST_READY_STALL")) sleep(30);
    if (send(3, "R", 1, 0) != 1) return 1;
    for (;;) {
        char bytes[16], ancillary[CMSG_SPACE(2 * sizeof(int))];
        struct iovec input = {bytes, sizeof bytes};
        struct msghdr message = {.msg_iov = &input, .msg_iovlen = 1,
            .msg_control = ancillary, .msg_controllen = sizeof ancillary};
        ssize_t n = recvmsg(3, &message, 0);
        if (!n) { record("EOF"); return 0; }
        if (n < 0) return 1;
        if (getenv("NLS_PULSE_TEST_CRASH_AFTER_ACCEPT")) { record("ACCEPT"); return 9; }
        struct cmsghdr *header = CMSG_FIRSTHDR(&message);
        int fds[2];
        if (!header || header->cmsg_len != CMSG_LEN(sizeof fds)) return 2;
        memcpy(fds, CMSG_DATA(header), sizeof fds);
        size_t total = 0; char pcm[65536];
        while ((n = read(fds[0], pcm, sizeof pcm)) > 0) total += (size_t)n;
        close(fds[0]);
        snprintf(line, sizeof line, "JOB %zu", total); record(line);
        send(fds[1], "D", 1, MSG_NOSIGNAL); close(fds[1]);
    }
}
