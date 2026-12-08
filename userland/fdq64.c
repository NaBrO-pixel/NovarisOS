/* fdq64.c - a refused descriptor gives back what it took.
 *
 * NovarisOS only: Linux queues far more passed descriptors than this
 * kernel does, so there is no host run to compare with (contrast
 * scm64.c). The kernel layer that runs this checks the result itself.
 *
 * sendmsg takes a reference on everything behind a descriptor it carries -
 * for a /dev/wm descriptor, its window or input listener - before it
 * knows the receiver's queue has room. When the queue is full it has to
 * give those back. It used to give back only some: a window kept the
 * reference of every refused send and was never freed, staying on the
 * desktop after its process had gone, and a listener the same. So this
 * makes a listener - the same reference as a window, and unlike a window
 * it paints nothing, so the screen the boot checks at the end is left
 * alone - sends its descriptor down a socketpair nobody reads until the
 * queue refuses, and exits; the kernel then counts what is left.
 */

#define _GNU_SOURCE
#include <stdio.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <sys/socket.h>

/* include/wmdev64.h, spelled out: this is a Linux program by construction. */
#define WMIO_LISTEN 0x570Cu

static int send_fd(int sock, int fd)
{
    struct msghdr msg;
    struct iovec vec;
    char tag = 'w';
    char cbuf[CMSG_SPACE(sizeof(int))];
    struct cmsghdr *c;

    memset(&msg, 0, sizeof(msg));
    memset(cbuf, 0, sizeof(cbuf));
    vec.iov_base = &tag;
    vec.iov_len = 1;
    msg.msg_iov = &vec;
    msg.msg_iovlen = 1;
    msg.msg_control = cbuf;
    msg.msg_controllen = sizeof(cbuf);
    c = CMSG_FIRSTHDR(&msg);
    c->cmsg_level = SOL_SOCKET;
    c->cmsg_type = SCM_RIGHTS;
    c->cmsg_len = CMSG_LEN(sizeof(int));
    memcpy(CMSG_DATA(c), &fd, sizeof(int));
    return (int)sendmsg(sock, &msg, MSG_DONTWAIT);
}

int main(void)
{
    int ignored = 0;
    int sv[2], wm, sent = 0, refused = 0, err = 0;

    printf("fdq64: passing a /dev/wm descriptor until the queue is full\n");
    wm = open("/dev/wm", O_RDWR);
    if (wm < 0 || ioctl(wm, WMIO_LISTEN, &ignored) != 0) {
        printf("FAIL no listener to pass\n");
        return 1;
    }
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0) {
        printf("FAIL no socketpair\n");
        return 1;
    }
    /* Until refused, then a few more refusals: each refused send is one
     * reference the kernel had to give back. */
    for (int i = 0; i < 64 && refused < 4; i++) {
        if (send_fd(sv[0], wm) >= 0) sent++;
        else { refused++; err = errno; }
    }
    printf("fdq64: %d sent, %d refused (errno %d)\n", sent, refused, err);
    printf("%s some were queued\n", sent > 0 ? "ok" : "FAIL");
    printf("%s and the queue refused the rest with EAGAIN\n",
           refused > 0 && err == EAGAIN ? "ok" : "FAIL");

    /* Everything closes: the listener's own descriptor, and both ends of
     * the socketpair - which drops the queued copies unread. What is
     * left of the listener after that is the kernel's to count. */
    close(wm);
    close(sv[0]);
    close(sv[1]);
    return sent > 0 && refused > 0 && err == EAGAIN ? 117 : 1;
}
