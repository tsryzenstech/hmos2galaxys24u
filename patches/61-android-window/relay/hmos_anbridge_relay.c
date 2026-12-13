/*
 * hmos-anbridge-relay — HarmonyOS guest-side (netns=own) Unix socket relay.
 *
 * Bridges abstract sockets in the guest network namespace (which Android's
 * One UI host agent cannot bind into because of netns=own) to the shared
 * filesystem sockets under /dev/hmos/ (bind-mounted from
 * /data/local/tmp/oneios/session/sock):
 *
 *   1) SOCK_STREAM  "\0anbridge.ctl"      <-> /dev/hmos/anbridge_ctl.sock (One UI agent)
 *   2) SOCK_STREAM  "\0anbridge.up"       <-> /dev/hmos/anbridge_up.sock  (hmos-host: "UP"/"DOWN"
 *                                             starts/stops One UI's framework + the agent)
 *   3) SOCK_SEQPACKET "\0anbridge.<pkg>"  <-> /dev/hmos/anbridge_<pkg>.sock
 *
 * Watches /dev/hmos with inotify so whenever One UI's agent spawns
 * anbridge_<pkg>.sock on LAUNCH, the corresponding abstract "\0anbridge.<pkg>"
 * listener is bound immediately, and relays SCM_RIGHTS dma-buf fds verbatim.
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/inotify.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#define SHARED_DIR      "/dev/hmos"
#define CTL_SOCK_PATH   "/dev/hmos/anbridge_ctl.sock"
#define CTL_ABS_NAME    "anbridge.ctl"
#define UP_SOCK_PATH    "/dev/hmos/anbridge_up.sock"
#define UP_ABS_NAME     "anbridge.up"
#define APP_SOCK_PREFIX "anbridge_"
#define APP_SOCK_SUFFIX ".sock"
#define MAX_LISTENERS   64
#define MAX_CONNS       128
#define MAX_FDS         8
#define BUF_SZ          4096

struct listener {
    int  fd;
    bool is_ctl;
    char pkg[128];
    char host_path[256];
};

struct conn {
    int  a_fd;       /* accepted guest client */
    int  b_fd;       /* connected host /dev/hmos socket */
    bool seqpacket;
};

static volatile sig_atomic_t g_stop = 0;
static struct listener g_listeners[MAX_LISTENERS];
static struct conn     g_conns[MAX_CONNS];

static void on_sig(int s) { (void)s; g_stop = 1; }

static void set_nonblock(int fd) {
    int fl = fcntl(fd, F_GETFL, 0);
    if (fl >= 0) fcntl(fd, F_SETFL, fl | O_NONBLOCK);
}

static int listen_abstract(const char *name, int type) {
    int fd = socket(AF_UNIX, type | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0) return -1;
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    size_t nlen = strlen(name);
    if (nlen + 1 >= sizeof(addr.sun_path)) { close(fd); errno = ENAMETOOLONG; return -1; }
    addr.sun_path[0] = '\0';
    memcpy(addr.sun_path + 1, name, nlen);
    socklen_t slen = (socklen_t)(offsetof(struct sockaddr_un, sun_path) + 1 + nlen);
    if (bind(fd, (struct sockaddr *)&addr, slen) < 0 || listen(fd, 16) < 0) {
        int e = errno;
        close(fd);
        errno = e;
        return -1;
    }
    return fd;
}

static int connect_unix_path(const char *path, int type) {
    int fd = socket(AF_UNIX, type | SOCK_CLOEXEC, 0);
    if (fd < 0) return -1;
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    if (strlen(path) >= sizeof(addr.sun_path)) { close(fd); errno = ENAMETOOLONG; return -1; }
    strcpy(addr.sun_path, path);
    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        int e = errno;
        close(fd);
        errno = e;
        return -1;
    }
    set_nonblock(fd);
    return fd;
}

static void add_app_listener(const char *filename) {
    if (strcmp(filename, "anbridge_ctl.sock") == 0 || strcmp(filename, "anbridge_up.sock") == 0) return;
    size_t flen = strlen(filename);
    size_t plen = strlen(APP_SOCK_PREFIX);
    size_t slen = strlen(APP_SOCK_SUFFIX);
    if (flen <= plen + slen) return;
    if (strncmp(filename, APP_SOCK_PREFIX, plen) != 0) return;
    if (strcmp(filename + flen - slen, APP_SOCK_SUFFIX) != 0) return;

    char pkg[128];
    size_t pkglen = flen - plen - slen;
    if (pkglen == 0 || pkglen >= sizeof(pkg)) return;
    memcpy(pkg, filename + plen, pkglen);
    pkg[pkglen] = '\0';

    char abs_name[160];
    snprintf(abs_name, sizeof(abs_name), "anbridge.%s", pkg);

    for (int i = 0; i < MAX_LISTENERS; i++) {
        if (g_listeners[i].fd >= 0 && !g_listeners[i].is_ctl &&
            strcmp(g_listeners[i].pkg, pkg) == 0) {
            return; /* already bound */
        }
    }
    int slot = -1;
    for (int i = 0; i < MAX_LISTENERS; i++) {
        if (g_listeners[i].fd < 0) { slot = i; break; }
    }
    if (slot < 0) return;

    int lfd = listen_abstract(abs_name, SOCK_SEQPACKET);
    if (lfd < 0) {
        fprintf(stderr, "hmos-anbridge-relay: bind @%s failed: %s\n", abs_name, strerror(errno));
        return;
    }
    g_listeners[slot].fd = lfd;
    g_listeners[slot].is_ctl = false;
    snprintf(g_listeners[slot].pkg, sizeof(g_listeners[slot].pkg), "%s", pkg);
    snprintf(g_listeners[slot].host_path, sizeof(g_listeners[slot].host_path), "%s/%s", SHARED_DIR, filename);
    fprintf(stderr, "hmos-anbridge-relay: bound @%s -> %s\n", abs_name, g_listeners[slot].host_path);
}

static void remove_app_listener(const char *filename) {
    for (int i = 0; i < MAX_LISTENERS; i++) {
        if (g_listeners[i].fd >= 0 && !g_listeners[i].is_ctl) {
            const char *base = strrchr(g_listeners[i].host_path, '/');
            if (base && strcmp(base + 1, filename) == 0) {
                fprintf(stderr, "hmos-anbridge-relay: unbind @anbridge.%s\n", g_listeners[i].pkg);
                close(g_listeners[i].fd);
                g_listeners[i].fd = -1;
            }
        }
    }
}

static void scan_shared_dir(void) {
    DIR *d = opendir(SHARED_DIR);
    if (!d) return;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        add_app_listener(de->d_name);
    }
    closedir(d);
}

static void close_conn(struct conn *c) {
    if (c->a_fd >= 0) close(c->a_fd);
    if (c->b_fd >= 0) close(c->b_fd);
    c->a_fd = -1;
    c->b_fd = -1;
}

static int forward_msg(int src, int dst, bool seqpacket) {
    uint8_t buf[BUF_SZ];
    struct iovec iov = { .iov_base = buf, .iov_len = sizeof(buf) };
    union {
        struct cmsghdr align;
        uint8_t data[CMSG_SPACE(sizeof(int) * MAX_FDS)];
    } cmsg_buf;

    struct msghdr msg = {0};
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    msg.msg_control = cmsg_buf.data;
    msg.msg_controllen = sizeof(cmsg_buf.data);

    ssize_t n = recvmsg(src, &msg, MSG_CMSG_CLOEXEC);
    if (n == 0) return -1; /* EOF */
    if (n < 0) {
        if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) return 0;
        return -1;
    }

    int fds[MAX_FDS];
    int nfds = 0;
    for (struct cmsghdr *cm = CMSG_FIRSTHDR(&msg); cm; cm = CMSG_NXTHDR(&msg, cm)) {
        if (cm->cmsg_level == SOL_SOCKET && cm->cmsg_type == SCM_RIGHTS) {
            size_t bytes = cm->cmsg_len - CMSG_LEN(0);
            int count = (int)(bytes / sizeof(int));
            const int *in = (const int *)CMSG_DATA(cm);
            for (int i = 0; i < count; i++) {
                if (nfds < MAX_FDS) fds[nfds++] = in[i];
                else close(in[i]);
            }
        }
    }

    int flags = MSG_NOSIGNAL;
    if (seqpacket && (msg.msg_flags & MSG_EOR)) flags |= MSG_EOR;

    ssize_t sent = 0;
    while (sent < n) {
        struct iovec siov = { .iov_base = buf + sent, .iov_len = (size_t)(n - sent) };
        union {
            struct cmsghdr align;
            uint8_t data[CMSG_SPACE(sizeof(int) * MAX_FDS)];
        } out_cmsg;
        struct msghdr smsg = {0};
        smsg.msg_iov = &siov;
        smsg.msg_iovlen = 1;
        if (sent == 0 && nfds > 0) {
            memset(&out_cmsg, 0, sizeof(out_cmsg));
            smsg.msg_control = out_cmsg.data;
            smsg.msg_controllen = CMSG_SPACE(sizeof(int) * (size_t)nfds);
            struct cmsghdr *cm = CMSG_FIRSTHDR(&smsg);
            cm->cmsg_level = SOL_SOCKET;
            cm->cmsg_type = SCM_RIGHTS;
            cm->cmsg_len = CMSG_LEN(sizeof(int) * (size_t)nfds);
            memcpy(CMSG_DATA(cm), fds, sizeof(int) * (size_t)nfds);
        }
        ssize_t w = sendmsg(dst, &smsg, flags);
        if (w < 0) {
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                struct pollfd p = { .fd = dst, .events = POLLOUT };
                if (poll(&p, 1, 200) > 0) continue;
            }
            for (int i = 0; i < nfds; i++) close(fds[i]);
            return -1;
        }
        if (seqpacket) break; /* SEQPACKET sends whole packet at once */
        sent += w;
    }

    for (int i = 0; i < nfds; i++) close(fds[i]);
    return 1;
}

int main(void) {
    signal(SIGPIPE, SIG_IGN);
    signal(SIGINT, on_sig);
    signal(SIGTERM, on_sig);

    for (int i = 0; i < MAX_LISTENERS; i++) g_listeners[i].fd = -1;
    for (int i = 0; i < MAX_CONNS; i++) { g_conns[i].a_fd = -1; g_conns[i].b_fd = -1; }

    /* Bind control abstract listener */
    int ctl_fd = listen_abstract(CTL_ABS_NAME, SOCK_STREAM);
    if (ctl_fd < 0) {
        fprintf(stderr, "hmos-anbridge-relay: bind @%s failed: %s\n", CTL_ABS_NAME, strerror(errno));
        return 1;
    }
    g_listeners[0].fd = ctl_fd;
    g_listeners[0].is_ctl = true;
    snprintf(g_listeners[0].host_path, sizeof(g_listeners[0].host_path), "%s", CTL_SOCK_PATH);
    fprintf(stderr, "hmos-anbridge-relay: bound @%s -> %s\n", CTL_ABS_NAME, CTL_SOCK_PATH);

    /* Bring-up requests for hmos-host: a stream like the control socket */
    int up_fd = listen_abstract(UP_ABS_NAME, SOCK_STREAM);
    if (up_fd >= 0) {
        g_listeners[1].fd = up_fd;
        g_listeners[1].is_ctl = true;
        snprintf(g_listeners[1].host_path, sizeof(g_listeners[1].host_path), "%s", UP_SOCK_PATH);
        fprintf(stderr, "hmos-anbridge-relay: bound @%s -> %s\n", UP_ABS_NAME, UP_SOCK_PATH);
    } else {
        fprintf(stderr, "hmos-anbridge-relay: bind @%s failed: %s\n", UP_ABS_NAME, strerror(errno));
    }

    int inot = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    int wd = -1;
    if (inot >= 0) {
        wd = inotify_add_watch(inot, SHARED_DIR, IN_CREATE | IN_DELETE | IN_MOVED_TO | IN_MOVED_FROM);
    }
    scan_shared_dir();

    uint64_t tick = 0;
    while (!g_stop) {
        struct pollfd pfds[1 + MAX_LISTENERS + MAX_CONNS * 2];
        int pmap[1 + MAX_LISTENERS + MAX_CONNS * 2]; /* >=0 listener idx, <0 conn */
        int pdir[1 + MAX_LISTENERS + MAX_CONNS * 2];
        int np = 0;

        int inot_idx = -1;
        if (inot >= 0) {
            inot_idx = np;
            pfds[np].fd = inot;
            pfds[np].events = POLLIN;
            pfds[np].revents = 0;
            np++;
        }
        for (int i = 0; i < MAX_LISTENERS; i++) {
            if (g_listeners[i].fd >= 0) {
                pfds[np].fd = g_listeners[i].fd;
                pfds[np].events = POLLIN;
                pfds[np].revents = 0;
                pmap[np] = i;
                np++;
            }
        }
        for (int i = 0; i < MAX_CONNS; i++) {
            if (g_conns[i].a_fd >= 0 && g_conns[i].b_fd >= 0) {
                pfds[np].fd = g_conns[i].a_fd;
                pfds[np].events = POLLIN;
                pfds[np].revents = 0;
                pmap[np] = -1 - i;
                pdir[np] = 0;
                np++;

                pfds[np].fd = g_conns[i].b_fd;
                pfds[np].events = POLLIN;
                pfds[np].revents = 0;
                pmap[np] = -1 - i;
                pdir[np] = 1;
                np++;
            }
        }

        int rc = poll(pfds, (nfds_t)np, 1000);
        if (rc < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if ((++tick % 5) == 0 || inot < 0 || wd < 0) {
            if (inot >= 0 && wd < 0) {
                wd = inotify_add_watch(inot, SHARED_DIR, IN_CREATE | IN_DELETE | IN_MOVED_TO | IN_MOVED_FROM);
            }
            scan_shared_dir();
        }
        if (rc == 0) continue;

        if (inot_idx >= 0 && (pfds[inot_idx].revents & POLLIN)) {
            uint8_t ibuf[2048];
            ssize_t r;
            while ((r = read(inot, ibuf, sizeof(ibuf))) > 0) {
                ssize_t pos = 0;
                while (pos < r) {
                    struct inotify_event *ev = (struct inotify_event *)(ibuf + pos);
                    if (ev->len > 0) {
                        if (ev->mask & (IN_CREATE | IN_MOVED_TO)) add_app_listener(ev->name);
                        else if (ev->mask & (IN_DELETE | IN_MOVED_FROM)) remove_app_listener(ev->name);
                    }
                    pos += (ssize_t)(sizeof(*ev) + ev->len);
                }
            }
        }

        for (int p = (inot_idx >= 0 ? 1 : 0); p < np; p++) {
            if (!pfds[p].revents) continue;
            int id = pmap[p];
            if (id >= 0) {
                struct listener *l = &g_listeners[id];
                int cfd = accept4(l->fd, NULL, NULL, SOCK_NONBLOCK | SOCK_CLOEXEC);
                if (cfd < 0) continue;
                int hfd = connect_unix_path(l->host_path, l->is_ctl ? SOCK_STREAM : SOCK_SEQPACKET);
                if (hfd < 0) {
                    fprintf(stderr, "hmos-anbridge-relay: connect %s failed: %s\n", l->host_path, strerror(errno));
                    close(cfd);
                    continue;
                }
                int cslot = -1;
                for (int c = 0; c < MAX_CONNS; c++) {
                    if (g_conns[c].a_fd < 0) { cslot = c; break; }
                }
                if (cslot < 0) {
                    close(cfd);
                    close(hfd);
                    continue;
                }
                g_conns[cslot].a_fd = cfd;
                g_conns[cslot].b_fd = hfd;
                g_conns[cslot].seqpacket = !l->is_ctl;
            } else {
                int cidx = -1 - id;
                struct conn *c = &g_conns[cidx];
                if (c->a_fd < 0 || c->b_fd < 0) continue;
                int src = (pdir[p] == 0) ? c->a_fd : c->b_fd;
                int dst = (pdir[p] == 0) ? c->b_fd : c->a_fd;
                if (pfds[p].revents & (POLLIN | POLLERR | POLLHUP)) {
                    int r = forward_msg(src, dst, c->seqpacket);
                    if (r < 0 || ((pfds[p].revents & (POLLERR | POLLHUP)) && !(pfds[p].revents & POLLIN))) {
                        close_conn(c);
                    }
                }
            }
        }
    }

    for (int i = 0; i < MAX_CONNS; i++) close_conn(&g_conns[i]);
    for (int i = 0; i < MAX_LISTENERS; i++) if (g_listeners[i].fd >= 0) close(g_listeners[i].fd);
    if (inot >= 0) close(inot);
    return 0;
}
