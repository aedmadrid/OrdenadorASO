// aso-hotkey — demonio raíz que escucha Meta+Espacio (Win/Cmd+Espacio) en
// /dev/input y avisa al lanzador «Buscar e Instalar» de cada usuario mediante
// su socket Unix (/tmp/aso-buscar-<uid>.sock). No captura ni registra teclas:
// solo reenvía un aviso cuando detecta la combinación.
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/input.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#define MAX_FDS 40

static int g_fds[MAX_FDS];
static int g_nfds = 0;
static int g_meta = 0;
static int g_last_space = 0;

static void add_device(const char *path) {
    if (g_nfds >= MAX_FDS) return;
    for (int i = 0; i < g_nfds; ++i) {
        char link[64], target[256];
        snprintf(link, sizeof(link), "/proc/self/fd/%d", g_fds[i]);
        ssize_t n = readlink(link, target, sizeof(target) - 1);
        if (n > 0) {
            target[n] = 0;
            if (strcmp(target, path) == 0) return;
        }
    }
    int fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    if (fd >= 0) g_fds[g_nfds++] = fd;
}

static void scan_devices(void) {
    DIR *d = opendir("/dev/input");
    if (!d) return;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (strncmp(de->d_name, "event", 5) != 0) continue;
        char path[256];
        snprintf(path, sizeof(path), "/dev/input/%s", de->d_name);
        add_device(path);
    }
    closedir(d);
}

static void remove_fd(int idx) {
    close(g_fds[idx]);
    g_fds[idx] = g_fds[--g_nfds];
}

static void notify_users(void) {
    DIR *d = opendir("/tmp");
    if (!d) return;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (strncmp(de->d_name, "aso-buscar-", 11) != 0) continue;
        size_t len = strlen(de->d_name);
        if (len < 5 || strcmp(de->d_name + len - 5, ".sock") != 0) continue;
        char path[256];
        snprintf(path, sizeof(path), "/tmp/%s", de->d_name);
        int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
        if (fd < 0) continue;
        struct sockaddr_un addr;
        memset(&addr, 0, sizeof(addr));
        addr.sun_family = AF_UNIX;
        snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", path);
        if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) == 0) {
            const char msg[] = "toggle\n";
            (void)!write(fd, msg, sizeof(msg) - 1);
        }
        close(fd);
    }
    closedir(d);
}

int main(void) {
    scan_devices();
    struct pollfd pfds[MAX_FDS];
    time_t last_scan = time(NULL);
    for (;;) {
        for (int i = 0; i < g_nfds; ++i) {
            pfds[i].fd = g_fds[i];
            pfds[i].events = POLLIN;
            pfds[i].revents = 0;
        }
        int r = poll(pfds, g_nfds, 1500);
        if (r > 0) {
            // Recorremos hacia atrás para poder retirar descriptores cerrados.
            for (int i = g_nfds - 1; i >= 0; --i) {
                if (i >= g_nfds || pfds[i].revents == 0) continue;
                if (pfds[i].revents & (POLLERR | POLLHUP | POLLNVAL)) {
                    remove_fd(i);
                    continue;
                }
                if (!(pfds[i].revents & POLLIN)) continue;
                struct input_event ev;
                ssize_t n;
                int dead = 0;
                while ((n = read(g_fds[i], &ev, sizeof(ev))) == (ssize_t)sizeof(ev)) {
                    if (ev.type != EV_KEY) continue;
                    if (ev.code == KEY_LEFTMETA || ev.code == KEY_RIGHTMETA) {
                        g_meta = (ev.value != 0);
                        if (ev.value == 0) g_last_space = 0;
                    } else if (ev.code == KEY_SPACE && ev.value != 0) {
                        if (g_meta && !g_last_space) notify_users();
                        g_last_space = 1;
                    } else if (ev.value == 0) {
                        g_last_space = 0;
                    }
                }
                if (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK) dead = 1;
                if (n == 0) dead = 1;
                if (dead) remove_fd(i);
            }
        }
        time_t now = time(NULL);
        if (now - last_scan >= 3) {
            last_scan = now;
            scan_devices();
        }
    }
    return 0;
}
