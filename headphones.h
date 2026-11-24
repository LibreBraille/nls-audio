#ifndef NLS_HEADPHONES_H
#define NLS_HEADPHONES_H
#include <errno.h>
#include <fcntl.h>
#include <glob.h>
#include <linux/input.h>
#include <stdlib.h>
#include <sys/ioctl.h>
#include <unistd.h>

static int headphone_device(void) {
    const char *specified = getenv("NLS_AUDIO_JACK_DEVICE");
    if (specified && *specified) return open(specified, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    glob_t devices;
    if (glob("/dev/input/event*", 0, NULL, &devices) != 0) return -1;
    int found = -1;
    for (size_t i = 0; i < devices.gl_pathc; ++i) {
        int fd = open(devices.gl_pathv[i], O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        if (fd < 0) continue;
        unsigned char switches[(SW_MAX + 8) / 8] = {0};
        if (ioctl(fd, EVIOCGBIT(EV_SW, sizeof switches), switches) >= 0 &&
            (switches[SW_HEADPHONE_INSERT / 8] & (1U << (SW_HEADPHONE_INSERT % 8)))) {
            found = fd;
            break;
        }
        close(fd);
    }
    globfree(&devices);
    return found;
}

static int headphones_connected(void) {
    const int saved_errno = errno;
    const int fd = headphone_device();
    unsigned char switches[(SW_MAX + 8) / 8] = {0};
    const int connected = fd >= 0 && ioctl(fd, EVIOCGSW(sizeof switches), switches) >= 0 &&
        (switches[SW_HEADPHONE_INSERT / 8] & (1U << (SW_HEADPHONE_INSERT % 8)));
    if (fd >= 0) close(fd);
    errno = saved_errno;
    return connected;
}
#endif
