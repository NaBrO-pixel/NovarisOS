#ifndef PIPE64_H
#define PIPE64_H

#include <stdint.h>

/* Pipes: a byte stream between two descriptors.
 *
 * This exists because the wineserver could not start without it - it
 * makes a pipe for its own shutdown signalling before it does anything
 * else - but the thing it is really for is the one after that. Every
 * Wine process talks to the server over a socketpair, and a socketpair
 * is two of these crossed: what makes it bidirectional is not a
 * different object but a second pipe pointing the other way.
 *
 * So a descriptor does not hold "a pipe". It holds a direction: which
 * pipe it may read from and which it may write to, either of which may
 * be absent. A read end of a pipe(2) is read-only, a write end is
 * write-only, and a socketpair endpoint is both - and the same read()
 * and write() serve all three.
 *
 * The buffer is a ring in the kernel heap. 64KB is Linux's default pipe
 * capacity and the number matters: the wineserver writes a request and
 * waits for a reply, so a capacity smaller than a request would deadlock
 * a protocol that works everywhere else.
 */

/* Every pipe and every socketpair direction in the system.
 *
 * It was 64, sized when a pipe was something a test program made one of.
 * Measured against the host - `wineboot -u` under strace, tracking each
 * pipe2 and socketpair end to its close - a run that completes peaks at
 * 90 concurrent pipe objects, so 64 is below the floor rather than near
 * the ceiling.
 *
 * What running out looks like: socketpair(2) returns -ENFILE, which is
 * how a new process fails to get its wineserver connection, which is why
 * NtCreateUserProcess refuses to start explorer.exe, which surfaces
 * several layers later as `err:win:get_desktop_window failed to create
 * desktop window`. Nothing in that chain says "pipe".
 *
 * The buffers are allocated per live pipe rather than up front, so the
 * cost of the headroom is the descriptor array; the heap grows to 256MB
 * and 256 live pipes want 16MB of it. */
/* 256 was sized against a host peak of 90, and the same arithmetic that
 * sized the descriptor table says it is now the binding one: a
 * wineserver client connection is a socketpair, which is two pipe
 * objects, so PROC64_MAX of 128 wants 256 for connections alone and
 * leaves nothing for the pipes a process makes for itself. 512, at 3.2KB
 * of in-flight table apiece and buffers still allocated per live pipe. */
/* And 2048 since a headless Chromium: the wineserver alone held 328.
 * Buffers are still allocated per live pipe, 64KB each from a heap
 * capped at 256MB, so 2048 in use at once is half of it. */
#define PIPE64_MAX 2048
#define PIPE64_BUF 65536

/* Descriptors in flight (Milestone 76).
 *
 * SCM_RIGHTS sends a *descriptor*, not a number: the receiver gets the
 * thing the sender's number referred to, at a number of its own
 * choosing. So what travels is this - everything a descriptor is, minus
 * the parts that belong to the process holding it.
 *
 * It rides beside the bytes rather than in them. Linux ties a control
 * message to a point in the stream; this keeps a queue per pipe and
 * hands the oldest batch to the next recvmsg, which is the same thing
 * for a protocol that sends one message at a time and reads it whole -
 * and Wine's is exactly that. A protocol that coalesced would notice
 * the difference, so it is written down rather than assumed. */
#define PIPE64_INFLIGHT 16

typedef struct {
    int      kind;              /* FD64_FILE, FD64_PIPE, FD64_SOCKET */
    int      node;
    uint64_t pos;
    int      rx, tx;
    int      sock;              /* FD64_INET: the socket in inet64.c */
    int      nonblock;          /* O_NONBLOCK, which travels with it */
} fdpass64_t;

/* Gives back every reference sendmsg took for one passed descriptor that
 * will never be installed (syscall64.c): its node and /dev/wm window, or
 * its pipe ends, and the inet socket, epoll set or eventfd it carries. */
void syscall64_fdpass_release(const fdpass64_t* f);

void pipe64_init(void);

/* A new pipe with no ends attached yet, or -1 if the table or the heap
 * is full. The caller attaches ends with pipe64_ref. */
int  pipe64_create(void);

/* Ends are counted, not owned: fork duplicates a descriptor and both
 * copies are real, so what decides whether a pipe is finished is how
 * many readers and writers are left rather than who created it. */
void pipe64_ref(int p, int reader, int writer);
void pipe64_unref(int p, int reader, int writer);

/* read: 0 at end of file, which for a pipe means "empty and no writer
 * left". -EAGAIN if there is a writer but nothing to read yet and the
 * caller asked not to block; the blocking case is the caller's, because
 * only the syscall layer can park a task.
 *
 * write: -EPIPE when every reader has gone, which is what makes a
 * server notice that its client died. A short write is a real answer -
 * the ring is finite - and callers must handle it. */
int64_t pipe64_read(int p, void* buf, uint64_t n);
int64_t pipe64_peek(int p, void* buf, uint64_t n);   /* read, leaving it there */
int64_t pipe64_write(int p, const void* buf, uint64_t n);

uint64_t pipe64_available(int p);   /* bytes ready to read           */
uint64_t pipe64_space(int p);       /* bytes that would fit          */
int      pipe64_readers(int p);
int      pipe64_writers(int p);
int      pipe64_valid(int p);

/* Queue a batch of descriptors behind whatever is already in flight.
 * Returns 0 if there is no room. The caller has already taken whatever
 * references the descriptors need; if the pipe dies first, they are
 * given back by pipe64_unref. */
int pipe64_send_fds(int p, const fdpass64_t* in, int n);

/* Take the oldest batch, or 0 if there is none. */
int pipe64_recv_fds(int p, fdpass64_t* out, int max);

/* How many batches are waiting, for the assertions. */
int pipe64_inflight(int p);

/* Live pipes, for the assertions: a layer that leaks one descriptor per
 * connection is not visible any other way. */
uint64_t pipe64_live(void);

int64_t pipe64_write_all(int p, const void* const* bufs, const uint64_t* lens,
                         int cnt, uint64_t n);

/* epoll64.c's: entry `fd` of instance `ep` is told of every change to
 * pipe `p`. 0 if the pipe has no room for another watcher. */
int      pipe64_watch(int p, int ep, int fd);
void     pipe64_unwatch(int p, int ep, int fd);
uint64_t pipe64_lock(void);
void     pipe64_unlock(uint64_t fl);

#endif
