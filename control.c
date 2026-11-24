#include "preferences.h"
#include <sys/socket.h>
#include <sys/un.h>

static void notify_worker(void) {
    char path[PATH_MAX];
    const char *specified = getenv("NLS_AUDIO_CAPTURE_SOCKET");
    if (specified && *specified) {
        if (strlen(specified) >= sizeof path) return;
        strcpy(path, specified);
    } else if (np_path(path, sizeof path, "/run/nls-audio/capture.sock") < 0) return;
    struct sockaddr_un address = { .sun_family = AF_UNIX };
    if (strlen(path) >= sizeof address.sun_path) return;
    strcpy(address.sun_path, path);
    const int fd = socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (fd < 0) return;
    const unsigned char packet[] = "NLA1\013\0\0\0\0\0\0\0reload-settings";
    (void)sendto(fd, packet, sizeof packet - 1, MSG_NOSIGNAL, (struct sockaddr *)&address, sizeof address);
    close(fd);
}

int main(int argc, char **argv) {
    np_preferences prefs;
    int key, value, mode;
    if (argc == 3 && !strcmp(argv[1], "get")) {
        key = np_key(argv[2]);
        if (key < 0 || np_load(&prefs) < 0) return 1;
        printf("%d\n", prefs.value[key]); return 0;
    }
    if (argc >= 2 && !strcmp(argv[1], "import") && !(argc % 2)) {
        int imports[NP_COUNT] = {0}; unsigned mask = 0;
        for (int i = 2; i < argc; i += 2) {
            key = np_key(argv[i]);
            if (np_integer(argv[i + 1], &value) < 0 || !np_valid(key, value)) return 2;
            imports[key] = value; mask |= 1U << key;
        }
        if (np_update(-1, 0, 2, imports, mask, &prefs) < 0) { perror("settings import"); return 1; }
        notify_worker(); return 0;
    }
    if (argc != 4 || (strcmp(argv[1], "set") && strcmp(argv[1], "adjust"))) return 2;
    key = np_key(argv[2]); mode = !strcmp(argv[1], "adjust");
    const char *number = argv[3]; int negative = mode && *number == '-';
    if (negative) ++number;
    if (np_integer(number, &value) < 0 || key < 0) return 2;
    if (negative) value = -value;
    if (!mode && !np_valid(key, value)) return 2;
    if (np_update(key, value, mode, NULL, 0, &prefs) < 0) { perror("settings write"); return 1; }
    notify_worker();
    if (mode) printf("%d\n", prefs.value[key]);
    return 0;
}
