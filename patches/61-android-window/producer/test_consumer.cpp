/*
 * Standalone Stage C/D verifier running on One UI: connects to anbridge
 * producer socket, completes HELLO handshake, receives live dma-buf frames via
 * SCM_RIGHTS (logging geometry, stride, modifier, fd), and sends test input.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stddef.h>
#include <unistd.h>
#include <sys/socket.h>
#include <sys/un.h>

#include "../protocol/anbridge_proto.h"

int main(int argc, char **argv) {
    const char *sname = argc > 1 ? argv[1] : "anbridge";
    int max_frames = argc > 2 ? atoi(argv[2]) : 10;

    int s = socket(AF_UNIX, SOCK_SEQPACKET, 0);
    if (s < 0) { perror("socket"); return 1; }
    struct sockaddr_un sa = {};
    sa.sun_family = AF_UNIX;
    socklen_t slen = 0;
    size_t nl = strlen(sname);
    if (sname[0] == '/') {
        memcpy(sa.sun_path, sname, nl + 1);
        slen = (socklen_t)(offsetof(struct sockaddr_un, sun_path) + nl + 1);
    } else {
        sa.sun_path[0] = '\0';
        memcpy(sa.sun_path + 1, sname, nl);
        slen = (socklen_t)(offsetof(struct sockaddr_un, sun_path) + 1 + nl);
    }
    if (connect(s, (struct sockaddr *)&sa, slen) < 0) {
        perror("connect");
        close(s);
        return 1;
    }

    anbridge_msg hello = {};
    hello.magic = ANBRIDGE_MAGIC;
    hello.version = ANBRIDGE_VERSION;
    hello.type = ANBRIDGE_HELLO;
    hello.u.hello = { 1080, 2340, 420, 60000 };
    send(s, &hello, sizeof(hello), 0);

    for (int i = 0; i < max_frames; i++) {
        anbridge_msg m = {};
        int fds[ANBRIDGE_MAX_PLANES] = { -1 };
        char cbuf[CMSG_SPACE(sizeof(int) * ANBRIDGE_MAX_PLANES)];
        struct iovec io = { &m, sizeof(m) };
        struct msghdr mh = {};
        mh.msg_iov = &io; mh.msg_iovlen = 1;
        mh.msg_control = cbuf; mh.msg_controllen = sizeof(cbuf);
        ssize_t r = recvmsg(s, &mh, 0);
        if (r <= 0) { perror("recvmsg"); break; }
        int nfds = 0;
        for (struct cmsghdr *c = CMSG_FIRSTHDR(&mh); c; c = CMSG_NXTHDR(&mh, c)) {
            if (c->cmsg_level == SOL_SOCKET && c->cmsg_type == SCM_RIGHTS) {
                int k = (int)((c->cmsg_len - CMSG_LEN(0)) / sizeof(int));
                int *p = (int *)CMSG_DATA(c);
                for (int j = 0; j < k && nfds < ANBRIDGE_MAX_PLANES; j++) fds[nfds++] = p[j];
            }
        }
        printf("frame #%d magic=0x%08x type=%u %ux%u fourcc=0x%08x mod=0x%llx stride=%u nfds=%d fd0=%d\n",
               i + 1, m.magic, m.type, m.u.frame.width, m.u.frame.height,
               m.u.frame.fourcc, (unsigned long long)m.u.frame.modifier,
               m.u.frame.planes[0].stride, nfds, nfds > 0 ? fds[0] : -1);
        for (int j = 0; j < nfds; j++) close(fds[j]);
        if (i == 2) {
            anbridge_msg inp = {};
            inp.magic = ANBRIDGE_MAGIC;
            inp.version = ANBRIDGE_VERSION;
            inp.type = ANBRIDGE_INPUT;
            inp.u.input.kind = ANBRIDGE_IN_DOWN;
            inp.u.input.x = 540; inp.u.input.y = 1170;
            send(s, &inp, sizeof(inp), 0);
            inp.u.input.kind = ANBRIDGE_IN_UP;
            send(s, &inp, sizeof(inp), 0);
            printf("sent test tap (540, 1170)\n");
        }
    }
    close(s);
    return 0;
}
