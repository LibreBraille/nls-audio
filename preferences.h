#ifndef NLS_AUDIO_PREFERENCES_H
#define NLS_AUDIO_PREFERENCES_H

/* Audio stores preferences, including when the optional speech package is absent.
 * A stable lock file serializes read/modify/rename across the worker and CLI. */
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

enum { NP_ENABLED, NP_RATE, NP_VOLUME, NP_KEYBOARD_ECHO, NP_COUNT };
static const char *const np_names[] = {"enabled", "rate", "volume", "keyboard_echo"};
static const int np_defaults[] = {1, 145, 32, 1};
static const int np_min[] = {0, 80, 0, 0};
static const int np_max[] = {1, 450, 57, 1};
typedef struct { int value[NP_COUNT]; unsigned present; } np_preferences;

static inline int np_key(const char *name) {
    for (int i = 0; i < NP_COUNT; ++i) if (!strcmp(name, np_names[i])) return i;
    return -1;
}

static inline int np_integer(const char *text, int *value) {
    if (!text || !*text) return -1;
    long result = 0;
    for (const unsigned char *p = (const unsigned char *)text; *p; ++p) {
        if (*p < '0' || *p > '9' || result > (INT_MAX - (*p - '0')) / 10) return -1;
        result = result * 10 + *p - '0';
    }
    *value = (int)result;
    return 0;
}

static inline int np_valid(int key, int value) {
    return key >= 0 && key < NP_COUNT && value >= np_min[key] && value <= np_max[key];
}

static inline int np_path(char *path, size_t size, const char *suffix) {
    const char *root = getenv("NLS_AUDIO_ROOT");
    int length = snprintf(path, size, "%s%s", root ? root : "", suffix);
    if (length < 0 || (size_t)length >= size) { errno = ENAMETOOLONG; return -1; }
    return 0;
}

static inline int np_mkdirs(const char *path) {
    char copy[PATH_MAX];
    if (strlen(path) >= sizeof copy) { errno = ENAMETOOLONG; return -1; }
    strcpy(copy, path);
    for (char *p = copy + 1; ; ++p) {
        if (*p && *p != '/') continue;
        const char saved = *p;
        *p = 0;
        if (mkdir(copy, 0755) < 0 && errno != EEXIST) return -1;
        *p = saved;
        if (!saved) return 0;
    }
}

static inline int np_line_key(const char *line, int *value) {
    for (int i = 0; i < NP_COUNT; ++i) {
        const size_t size = strlen(np_names[i]);
        if (strncmp(line, np_names[i], size) || line[size] != '=') continue;
        char number[32];
        const size_t length = strcspn(line + size + 1, "\r\n");
        if (length >= sizeof number) return -1;
        memcpy(number, line + size + 1, length); number[length] = 0;
        if (np_integer(number, value) < 0 || !np_valid(i, *value)) return -1;
        return i;
    }
    return -1;
}

static inline void np_legacy_rate(np_preferences *prefs) {
    char path[PATH_MAX];
    const char *run = getenv("NLS_SPEECH_RUN");
    if (run && *run) {
        if (snprintf(path, sizeof path, "%s/rate", run) >= (int)sizeof path) return;
    } else if (np_path(path, sizeof path, "/run/nls-speech/rate") < 0) return;
    FILE *file = fopen(path, "r");
    if (!file) return;
    char line[32]; int value;
    if (fgets(line, sizeof line, file)) {
        line[strcspn(line, "\r\n")] = 0;
        if (!np_integer(line, &value) && np_valid(NP_RATE, value)) prefs->value[NP_RATE] = value;
    }
    fclose(file);
}

static inline int np_load(np_preferences *prefs) {
    memcpy(prefs->value, np_defaults, sizeof np_defaults); prefs->present = 0;
    np_legacy_rate(prefs);
    char path[PATH_MAX];
    if (np_path(path, sizeof path, "/opt/etc/nls-audio.conf") < 0) return -1;
    FILE *file = fopen(path, "r");
    if (!file) return errno == ENOENT ? 0 : -1;
    char *line = NULL; size_t size = 0;
    while (getline(&line, &size, file) >= 0) {
        int value; const int key = np_line_key(line, &value);
        if (key >= 0) { prefs->value[key] = value; prefs->present |= 1U << key; }
    }
    const int failed = ferror(file);
    free(line); fclose(file);
    return failed ? -1 : 0;
}

static inline int np_sync_directory(const char *path) {
    int fd = open(path, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0) return -1;
    const int result = fsync(fd); close(fd); return result;
}

static inline void np_sync_rate(int rate) {
    char directory[PATH_MAX], path[PATH_MAX], temporary[PATH_MAX];
    const char *run = getenv("NLS_SPEECH_RUN");
    if (run && *run) {
        if (strlen(run) >= sizeof directory) return;
        strcpy(directory, run);
    } else if (np_path(directory, sizeof directory, "/run/nls-speech") < 0) return;
    if (np_mkdirs(directory) < 0 || snprintf(path, sizeof path, "%s/rate", directory) >= (int)sizeof path ||
        snprintf(temporary, sizeof temporary, "%s/rate.tmp.XXXXXX", directory) >= (int)sizeof temporary) return;
    int fd = mkstemp(temporary);
    if (fd < 0) return;
    char number[16]; const int size = snprintf(number, sizeof number, "%d\n", rate);
    if (write(fd, number, (size_t)size) == size && fsync(fd) == 0) {
        if (rename(temporary, path) == 0) (void)np_sync_directory(directory);
    }
    close(fd); unlink(temporary);
}

/* mode 0 sets, mode 1 adds with clamping, mode 2 imports missing keys only.
 * key < 0 in import mode imports defaults plus legacy runtime rate. */
static inline int np_update_apply(int key, int value, int mode, const int *imports, unsigned import_mask,
                                  np_preferences *result, int (*apply)(const np_preferences *)) {
    char directory[PATH_MAX], path[PATH_MAX], lock_path[PATH_MAX], temporary[PATH_MAX] = "";
    if (np_path(directory, sizeof directory, "/opt/etc") < 0 || np_mkdirs(directory) < 0 ||
        np_path(path, sizeof path, "/opt/etc/nls-audio.conf") < 0 ||
        np_path(lock_path, sizeof lock_path, "/opt/etc/nls-audio.conf.lock") < 0 ||
        np_path(temporary, sizeof temporary, "/opt/etc/nls-audio.conf.tmp.XXXXXX") < 0) return -1;
    const int lock = open(lock_path, O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    if (lock < 0) return -1;
    int status = -1, fd = -1;
    FILE *out = NULL, *old = NULL;
    np_preferences prefs;
    if (flock(lock, LOCK_EX) < 0 || np_load(&prefs) < 0) goto done;
    if (mode == 2) {
        for (int i = 0; i < NP_COUNT; ++i)
            if (!(prefs.present & (1U << i)) && (import_mask & (1U << i))) prefs.value[i] = imports[i];
    } else {
        if (key < 0 || key >= NP_COUNT) { errno = EINVAL; goto done; }
        if (mode == 1) {
            long long changed = (long long)prefs.value[key] + value;
            if (changed < np_min[key]) changed = np_min[key];
            if (changed > np_max[key]) changed = np_max[key];
            value = (int)changed;
        }
        if (!np_valid(key, value)) { errno = EINVAL; goto done; }
        prefs.value[key] = value;
    }
    fd = mkstemp(temporary);
    if (fd < 0) goto done;
    out = fdopen(fd, "w");
    if (!out) goto done;
    old = fopen(path, "r");
    if (old) {
        char *line = NULL; size_t size = 0;
        while (getline(&line, &size, old) >= 0) {
            /* Preserve comments and unknown keys, but replace even malformed
             * known keys so a later read cannot revive stale values. */
            int known = 0;
            for (int i = 0; i < NP_COUNT; ++i) {
                size_t length = strlen(np_names[i]);
                if (!strncmp(line, np_names[i], length) && line[length] == '=') known = 1;
            }
            if (!known) {
                if (fputs(line, out) == EOF) { free(line); goto done; }
                if (*line && line[strlen(line) - 1] != '\n' && fputc('\n', out) == EOF) { free(line); goto done; }
            }
        }
        free(line);
        if (ferror(old)) goto done;
        fclose(old); old = NULL;
    } else if (errno != ENOENT) goto done;
    for (int i = 0; i < NP_COUNT; ++i)
        if (fprintf(out, "%s=%d\n", np_names[i], prefs.value[i]) < 0) goto done;
    if (fflush(out) < 0 || fsync(fd) < 0) goto done;
    if (fclose(out) < 0) { out = NULL; fd = -1; goto done; }
    out = NULL; fd = -1;
    /* A physical key changes hardware under the same lock as its preference
     * transaction; failed mixer commands cannot advance the saved level. */
    if (apply && apply(&prefs) < 0) goto done;
    if (rename(temporary, path) < 0 || np_sync_directory(directory) < 0) goto done;
    np_sync_rate(prefs.value[NP_RATE]);
    if (result) *result = prefs;
    status = 0;
done:
    if (old) fclose(old);
    if (out) fclose(out); else if (fd >= 0) close(fd);
    if (*temporary) unlink(temporary);
    flock(lock, LOCK_UN); close(lock);
    return status;
}

static inline int np_update(int key, int value, int mode, const int *imports, unsigned import_mask,
                            np_preferences *result) {
    return np_update_apply(key, value, mode, imports, import_mask, result, NULL);
}
#endif
