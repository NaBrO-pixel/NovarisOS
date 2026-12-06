/* syscall64.c - the MSRs that make SYSCALL work, and what it dispatches to.
 *
 * This is the bring-up half of Milestone 44's item 4, and it is worth
 * being clear about what it is not. Novaris's 32-bit kernel implements
 * *Linux's i386 syscall ABI* - the numbers, the register convention and
 * the structure layouts - and that is precisely what lets real glibc and
 * real Wine run on it unmodified. None of that transfers to x86-64, which
 * has different numbers, a different register convention and different
 * structures. What is here is the mechanism: ring 3 is reachable, a
 * syscall arrives in C, and a value comes back. The ABI on top of it is
 * still to be written. */

#include "syscall64.h"
#include "gdt64.h"
#include "serial64.h"
#include "uspace64.h"
#include "win32_64.h"
#include "sched64.h"
#include "signal64.h"
#include "ramfs64.h"
#include "wmdev64.h"
#include "paging64.h"
#include "kstring.h"
#include "proc64.h"
#include "pipe64.h"
#include "kheap64.h"
#include "epoll64.h"
#include "sock64.h"
#include "clock64.h"
#include "elf64.h"
#include "initrd64.h"
#include "pmm64.h"
#include "input64.h"
#include "fb64.h"
#include "inet64.h"
#include "smp64.h"

#define IA32_EFER   0xC0000080u
#define IA32_STAR   0xC0000081u
#define IA32_LSTAR  0xC0000082u
#define IA32_FMASK  0xC0000084u

#define EFER_SCE    (1ULL << 0)

extern void syscall64_entry(void);

static uint64_t call_count;

/* Where the time goes, by process and by syscall number.
 *
 * chrome.exe spends a 300-second budget inside Chromium's startup and
 * times out before it reaches the DLL load, and "it is slow" is not a
 * diagnosis - it does not say whether chrome is doing a great deal of
 * work or being starved by something else that is. A global call count
 * cannot tell those apart; a per-process one can, and a histogram of
 * syscall numbers shows a spin for what it is. */
static uint64_t calls_by_slot[PROC64_MAX];
static uint64_t calls_by_nr[512];
static int      pid_of_slot[PROC64_MAX];
static uint64_t last_arg;
static uint64_t exit_code;

static inline uint64_t read_msr(uint32_t msr) {
    uint32_t lo, hi;
    __asm__ __volatile__("rdmsr" : "=a"(lo), "=d"(hi) : "c"(msr));
    return ((uint64_t)hi << 32) | lo;
}

static inline void write_msr(uint32_t msr, uint64_t value) {
    __asm__ __volatile__("wrmsr"
                         :: "c"(msr),
                            "a"((uint32_t)value),
                            "d"((uint32_t)(value >> 32)));
}

/* An application processor's half of syscall64_init: the MSRs are per
 * CPU, and IA32_LSTAR points at this CPU's own entry stub. */
extern const uint64_t syscall64_entry_table[];
void syscall64_init_cpu(int cpu) {
    write_msr(IA32_EFER, read_msr(IA32_EFER) | EFER_SCE);
    /* sysret: cs = STAR[63:48] + 16, ss = + 8 - so the 32-bit user code
     * selector, below data and 64-bit code, as on Linux. */
    write_msr(IA32_STAR, ((uint64_t)GDT64_KCODE_SEL << 32) |
                         ((uint64_t)USER_CS32 << 48));
    write_msr(IA32_LSTAR, syscall64_entry_table[cpu]);
    write_msr(IA32_FMASK, (1ULL << 9) | (1ULL << 10) | (1ULL << 8));
}

void syscall64_int80(registers64_t* r);
void syscall64_init(void) {
    uint64_t star;

    register_interrupt_handler64(128, syscall64_int80);

    call_count = last_arg = exit_code = 0;

    /* Without SCE the instruction raises #UD rather than doing anything,
     * and the fault looks like a bad opcode rather than a missing bit. */
    write_msr(IA32_EFER, read_msr(IA32_EFER) | EFER_SCE);

    /* STAR[47:32] is the SYSCALL base, STAR[63:48] the SYSRET base. See
     * syscall64.h for how each expands into a CS/SS pair; the values are
     * 0x08 and 0x23 because of how gdt64.c orders its descriptors, and
     * changing that order silently changes which selectors land here -
     * as it did once in Milestone 114, when this second copy kept the
     * old base and sysret handed ring 3 an ss of 0x1b, a null slot. */
    star = ((uint64_t)GDT64_KCODE_SEL << 32)
         | ((uint64_t)USER_CS32 << 48);
    write_msr(IA32_STAR, star);

    write_msr(IA32_LSTAR, (uint64_t)&syscall64_entry);

    /* Bits set here are *cleared* in RFLAGS on entry. IF, so the handler
     * does not run with interrupts on while it is still sorting out its
     * stack; DF, so the string instructions in any C it calls count
     * upwards, which the SysV ABI requires and a ring-3 program is under
     * no obligation to leave true; TF, so a single-stepping debugger in
     * ring 3 does not trap inside the kernel. */
    write_msr(IA32_FMASK, (1ULL << 9) | (1ULL << 10) | (1ULL << 8));
}

static uint64_t bytes_written;

uint64_t syscall64_bytes_written(void) { return bytes_written; }

/* The number of the last call that had no implementation, and how many
 * there were. Discovering what a real program needs is done by running
 * it and reading these, since this kernel has no strace. */
static uint64_t unimpl_count, last_unimpl;

/* How many threads ended through exit(2) without ending the process. */
static uint64_t thread_exits;

/* syscall64.s records the caller's ring-3 stack here on every entry, and
 * it is the only place that value exists - the frame the stub builds
 * describes the registers but not the stack they came off. */
extern uint64_t saved_user_rsp;

/* Open files belong to the process, not to the kernel. Until Milestone
 * 64 this was a static table, which is indistinguishable from correct
 * while there is one program and wrong the moment a fork produces two.
 * 0-2 are never allocated, so stdin/stdout/stderr keep meaning what
 * they mean. */
#define FD_MAX PROC64_FD_MAX
#define fds    (proc64_current()->fds)

static int srv_pid = -1;        /* the wineserver, for its profile */

/* Gives this process descriptors 0, 1 and 2.
 *
 * They used to be recognised by number and have no table entry at all,
 * which is enough for `write` and for nothing else. Wine turns a Unix
 * descriptor into a Windows handle by *sending it to the wineserver*
 * over SCM_RIGHTS, and the standard streams are among the first it
 * sends - so a descriptor with no entry is one the kernel says it does
 * not have. What that looks like from outside is
 *
 *     wine client error:24: sendmsg: Bad file descriptor
 *
 * naming the socket, which was fine, and saying nothing about the
 * passenger, which was not.
 *
 * stdin is /dev/null rather than nothing: a read of end-of-file is what
 * a program with no input expects, and a descriptor that is simply
 * absent is not. */
void syscall64_open_std(void) {
    int null_node = ramfs64_lookup("/dev/null");
    int con_node  = ramfs64_lookup("/dev/console");

    for (int i = 0; i < 3; i++) {
        int node = (i == 0) ? null_node : con_node;
        if (node < 0) continue;
        fds[i].kind     = FD64_FILE;
        fds[i].node     = node;
        fds[i].pos      = 0;
        fds[i].rx       = -1;
        fds[i].tx       = -1;
        fds[i].sock     = -1;
        fds[i].nonblock = 0;
        fds[i].cloexec  = 0;
        fds[i].used     = 1;
        ramfs64_ref_node(node);
    }
}

void syscall64_reset_files(void) {
    /* Through the macro rather than a local pointer: `fds` expands to a
     * member access, so `p->fds` would expand inside itself. */
    if (!proc64_current()) return;
    for (int i = 0; i < FD_MAX; i++) fds[i].used = 0;
    syscall64_open_std();
}

/* What /proc/self/exe resolves to. Per process, because execve replaces
 * it and a child must not answer with its parent's path. */
void syscall64_set_exe_path(const char* path) {
    proc64_t* p = proc64_current();
    if (!p) return;
    kstrlcpy(p->exe_path, path, PROC64_PATH_MAX);
}

/* Every path a program hands this kernel goes through here first.
 *
 * Until Milestone 68 a relative path was answered -ENOENT, and the
 * comment on openat said why: there was no working directory to measure
 * one against. That is not an obscure gap - `configure`, `ld.so`, make,
 * and Wine all spend most of their path handling relative to where they
 * are, and Wine's very first act on a prefix is to chdir into it.
 *
 * The result is absolute but not textually normalised: "." , ".." and
 * doubled slashes are left for ramfs64's walker, which has to handle
 * them anyway because an absolute path can contain them too. Resolving
 * them here as text would also be wrong - ".." after a symlink is not
 * the parent directory of the link.
 *
 * Returns 0, or a negative errno.
 */
static int64_t abs_path(const char* in, char* out) {
    proc64_t* p = proc64_current();
    uint64_t n = 0, i;

    if (!in) return -14;                               /* -EFAULT */
    if (!in[0]) return -2;                             /* -ENOENT */

    if (in[0] == '/') {
        for (i = 0; in[i]; i++) {
            if (n + 1 >= PROC64_PATH_MAX) return -36;  /* -ENAMETOOLONG */
            out[n++] = in[i];
        }
        out[n] = 0;
        return 0;
    }

    if (!p) return -2;

    for (i = 0; p->cwd[i]; i++) {
        if (n + 1 >= PROC64_PATH_MAX) return -36;
        out[n++] = p->cwd[i];
    }
    /* "/" already ends in one; anything else needs the separator. */
    if (n == 0 || out[n - 1] != '/') {
        if (n + 1 >= PROC64_PATH_MAX) return -36;
        out[n++] = '/';
    }
    for (i = 0; in[i]; i++) {
        if (n + 1 >= PROC64_PATH_MAX) return -36;
        out[n++] = in[i];
    }
    out[n] = 0;
    return 0;
}

/* --- the descriptor layer (Milestone 74) --------------------------- *
 *
 * The address a task blocks on while waiting for a pipe. A third
 * namespace beside PROC64_WAIT_KEY and PROC64_VFORK_KEY, and for the
 * same reason: a reader waiting for bytes and a parent waiting for a
 * child must not wake each other. */
#define PIPE64_WAIT_KEY(p) (0x3000000000000000ULL + (uint64_t)(p))

/* Declared here because a blocking read has to rebuild its own frame to
 * be restarted with, and the definition sits with fork further down. */
static void frame_from_args(const syscall64_args_t* args, uint64_t rax,
                            registers64_t* out);

/* Lowest free descriptor at or above `from`. Linux promises the lowest,
 * and it is not a detail: a program that closes 0 and then opens
 * something expects the new descriptor to *be* 0. dup2 relies on it too. */
static void fds_full(const proc64_fd_t* t);

static int fd_alloc(int from) {
    if (from < 0) from = 0;
    for (int fd = from; fd < FD_MAX; fd++) if (!fds[fd].used) return fd;
    fds_full(fds);
    return -1;
}

/* Says once that a process has run out of descriptors, and what it
 * spent them on.
 *
 * The two tables before this one - pipes and processes - both filled,
 * and in each case the useful question was not "is the number too
 * small" but "what is holding the slots". A descriptor table full of
 * open files is a different bug from one full of client connections:
 * the first is a leak or a working set, the second scales with how many
 * processes are alive and is a number that has to grow with them.
 *
 * Measured here rather than argued, because both look like EMFILE. */
static void fds_full(const proc64_fd_t* t) {
    static int said;
    int files = 0, pipes = 0, socks = 0;
    if (said) return;
    said = 1;
    for (int k = 0; k < FD_MAX; k++) {
        if (!t[k].used) continue;
        if      (t[k].kind == FD64_FILE)   files++;
        else if (t[k].kind == FD64_SOCKET) socks++;
        else                               pipes++;
    }
    serial64_puts("NOVARIS64: [fd] pid ");
    serial64_putdec((uint64_t)proc64_current_pid());
    serial64_puts(" used all ");
    serial64_putdec((uint64_t)FD_MAX);
    serial64_puts(" descriptors - ");
    serial64_putdec((uint64_t)files);
    serial64_puts(" files, ");
    serial64_putdec((uint64_t)pipes);
    serial64_puts(" pipes, ");
    serial64_putdec((uint64_t)socks);
    serial64_puts(" sockets; open now returns -EMFILE\n");
}

static void fd_init_pipe(int fd, int rx, int tx, int nonblock, int cloexec) {
    fds[fd].kind     = FD64_PIPE;
    fds[fd].node     = -1;
    fds[fd].pos      = 0;
    fds[fd].rx       = rx;
    fds[fd].tx       = tx;
    fds[fd].sock     = -1;
    fds[fd].nonblock = nonblock;
    fds[fd].cloexec  = cloexec;
    fds[fd].used     = 1;
    pipe64_ref(rx, 1, 0);
    pipe64_ref(tx, 0, 1);
}

/* A descriptor whose two ends were handed over already referenced - by
 * connect, on behalf of a server, or by accept taking them off the
 * queue. Distinct from fd_init_pipe precisely because it must NOT take
 * a reference: the one connect already took is the one being moved in
 * here, and taking another would leave every accepted connection
 * holding a count nobody ever drops. */
static void fd_adopt_pipe(int fd, int rx, int tx, int sock,
                          int nonblock, int cloexec) {
    fds[fd].kind     = sock >= 0 ? FD64_SOCKET : FD64_PIPE;
    fds[fd].node     = -1;
    fds[fd].pos      = 0;
    fds[fd].rx       = rx;
    fds[fd].tx       = tx;
    fds[fd].sock     = sock;
    fds[fd].nonblock = nonblock;
    fds[fd].cloexec  = cloexec;
    fds[fd].used     = 1;
}

/* Is this descriptor a byte stream - a pipe, or a socket that has been
 * connected? read and write ask, because from their point of view the
 * three things the descriptor layer makes are the same thing. */
static int fd_is_stream(int fd) {
    return fds[fd].kind == FD64_PIPE ||
           ((fds[fd].kind == FD64_SOCKET || fds[fd].kind == FD64_INET) &&
            (fds[fd].rx >= 0 || fds[fd].tx >= 0));
}

/* Closing a descriptor, from close(2) and from dup2 replacing one.
 *
 * The unref is the whole point. A pipe with no readers left makes the
 * next write -EPIPE, which is how a server notices its client is gone,
 * and a pipe with no writers left makes the next read return 0, which is
 * how a client notices the server is. Forget this and both sides wait
 * for each other forever - a hang with nothing in the log. */
/* A descriptor has just been copied into `fd`. Whatever it refers to now
 * has one more name, and everything that counts names has to hear about
 * it - which is the whole list, because getting it wrong in one place
 * looks like a file that vanished or a pipe that never reports end of
 * file. */
/* eventfd(2) counters (Milestone 111). A counter belongs to every
 * descriptor that names it - dup, fork and SCM_RIGHTS share it - so it
 * is here, counted, rather than in the descriptor. libwayland's event
 * loop makes one before anything else, which is how the driver's Wayland
 * compositor first found it missing. */
#define EVENTFD_MAX 256
#define EVENTFD_TOP 0xFFFFFFFFFFFFFFFEULL
static struct { int refs; int semaphore; uint64_t count; } efds[EVENTFD_MAX];

static int eventfd_valid(int id) { return id >= 0 && id < EVENTFD_MAX && efds[id].refs > 0; }

void syscall64_eventfd_ref(int id) { if (eventfd_valid(id)) efds[id].refs++; }

static void eventfd_unref(int id) { if (eventfd_valid(id)) efds[id].refs--; }

/* Gives back every reference sendmsg took for one passed descriptor: a
 * file's node - and its /dev/wm window, if it names one - or the pipe
 * ends of anything else, plus the inet socket, epoll set or eventfd it
 * carries. For a descriptor that is in flight and will never be installed:
 * sendmsg's queue was full, recvmsg had nowhere to put it, or the pipe it
 * was queued on died with it unread (pipe64.c). Releasing
 * only some of these left the rest counted once too many and never freed
 * - a refused window never left the screen. The window goes before the
 * node, as in close(), because the check reads the node. */
void syscall64_fdpass_release(const fdpass64_t* f) {
    if (f->kind == FD64_FILE) {
        if (f->node >= 0 && ramfs64_device(f->node) == RAMFS64_DEV_WM && f->pos)
            wmdev64_close((int)f->pos - 1);
        ramfs64_unref_node(f->node);
    } else {
        pipe64_unref(f->rx, 1, 0);
        pipe64_unref(f->tx, 0, 1);
    }
    if (f->kind == FD64_INET)    inet64_unref(f->sock);
    if (f->kind == FD64_EPOLL)   epoll64_unref(f->sock);
    if (f->kind == FD64_EVENTFD) eventfd_unref(f->sock);
}

static int64_t eventfd_write(int fd, const void* buf, uint64_t n);

static void fd_take_ref(int fd) {
    if (fd < 0 || fd >= FD_MAX || !fds[fd].used) return;
    if (fds[fd].kind == FD64_FILE) {
        ramfs64_ref_node(fds[fd].node);
        if (fds[fd].node >= 0 && ramfs64_device(fds[fd].node) == RAMFS64_DEV_WM &&
            fds[fd].pos)
            wmdev64_ref((int)fds[fd].pos - 1);
    } else {
        pipe64_ref(fds[fd].rx, 1, 0);
        pipe64_ref(fds[fd].tx, 0, 1);
        if (fds[fd].kind == FD64_INET) inet64_ref(fds[fd].sock);
        if (fds[fd].kind == FD64_EPOLL) epoll64_ref(fds[fd].sock);
        if (fds[fd].kind == FD64_EVENTFD) syscall64_eventfd_ref(fds[fd].sock);
    }
}

static void fd_release_body(int fd);

/* Under the pipes' lock, whole: a thread on another CPU may be reading or
 * writing this descriptor without the kernel lock (Milestone 106), and
 * finds it either as it was or gone, never half released. */
static void fd_release(int fd) {
    uint64_t fl = pipe64_lock();
    fd_release_body(fd);
    pipe64_unlock(fl);
}

static void fd_release_body(int fd) {
    if (fd < 0 || fd >= FD_MAX || !fds[fd].used) return;

    /* Out of any epoll set watching it, as Linux does when the last
     * descriptor of a file is closed - before its pipes are given back,
     * which the watch refers to. */
    epoll64_forget_fd(proc64_current_pid(), fd);
    if (fds[fd].kind == FD64_EPOLL) {
        epoll64_unref(fds[fd].sock);
        fds[fd].sock = -1;
    }
    if (fds[fd].kind == FD64_EVENTFD) {
        eventfd_unref(fds[fd].sock);
        fds[fd].sock = -1;
    }

    /* A listening socket goes first, and it matters that it does: its
     * queue may still hold connections nobody accepted, whose pipes were
     * referenced by connect on behalf of a server that is now not
     * coming. sock64_destroy gives those back, which is what makes the
     * caller at the other end see end of file rather than wait forever
     * for a reply. */
    if (fds[fd].kind == FD64_SOCKET && fds[fd].sock >= 0) {
        int s = fds[fd].sock;
        sched64_wake(sock64_wait_key(s), SCHED64_MAX_TASKS);
        sock64_destroy(s);
        fds[fd].sock = -1;
    }
    /* A window belongs to the descriptor that made it, so closing the
     * descriptor is what gives its pixels back. Before the node is
     * unreferenced, because the check needs the node to still say what
     * kind of device it was. */
    if (fds[fd].kind == FD64_FILE && fds[fd].node >= 0 &&
        ramfs64_device(fds[fd].node) == RAMFS64_DEV_WM && fds[fd].pos)
        wmdev64_close((int)fds[fd].pos - 1);

    if (fds[fd].kind == FD64_FILE && fds[fd].node >= 0)
        ramfs64_unref_node(fds[fd].node);

    if (fd_is_stream(fd)) {
        int rx = fds[fd].rx, tx = fds[fd].tx;
        pipe64_unref(rx, 1, 0);
        pipe64_unref(tx, 0, 1);
        /* Anyone parked on either pipe is now waiting on a fact that has
         * changed - end of file on one side, a dead reader on the
         * other - and has to be let go to find out. */
        if (rx >= 0) sched64_wake(PIPE64_WAIT_KEY(rx), SCHED64_MAX_TASKS);
        if (tx >= 0) sched64_wake(PIPE64_WAIT_KEY(tx), SCHED64_MAX_TASKS);
    }
    /* After the pipes, so the pump that runs next sees this descriptor's
     * ends gone along with its name. */
    if (fds[fd].kind == FD64_INET) {
        int s = fds[fd].sock;
        fds[fd].sock = -1;
        inet64_unref(s);
        inet64_poll();
    }
    fds[fd].used = 0;
    fds[fd].rx   = -1;
    fds[fd].tx   = -1;
}

/* --- AF_INET descriptors ------------------------------------------- *
 *
 * An inet descriptor names a socket in inet64.c by `sock`. Once that
 * socket is connected it has a pair of pipes, and the descriptor takes
 * its own ends of them the first time it is used afterwards - so a
 * connected socket is, to read, write and poll, a stream like any other.
 * `pos` remembers that it has, so a descriptor that shut one end down
 * does not quietly take it back. Every copy of the descriptor - dup,
 * fork, SCM_RIGHTS - copies `pos` and the ends together. */
static int user_range_ok(uint64_t addr, uint64_t len);

/* The descriptor's half of inet_fd_sync: take the socket's pipes if it
 * has them now. No polling - poll(2) turns the crank once for all its
 * descriptors and then attaches each. */
static void inet_fd_attach(int fd) {
    int s = fds[fd].sock;
    if (fds[fd].pos || inet64_rx(s) < 0) return;
    fds[fd].rx  = inet64_rx(s);
    fds[fd].tx  = inet64_tx(s);
    fds[fd].pos = 1;
    pipe64_ref(fds[fd].rx, 1, 0);
    pipe64_ref(fds[fd].tx, 0, 1);
}

static void inet_fd_sync(int fd) {
    inet64_poll();
    inet_fd_attach(fd);
}

static int fd_is_inet(uint64_t fd) {
    return fd < FD_MAX && fds[fd].used && fds[fd].kind == FD64_INET;
}

/* struct sockaddr_in, both ways. Addresses and ports are host order
 * inside the kernel and network order in the structure. */
static int64_t inet_addr_in(uint64_t addr, uint64_t len, uint32_t* ip,
                            uint16_t* port) {
    const uint8_t* a = (const uint8_t*)addr;
    if (!addr || len < 8 || !user_range_ok(addr, 8)) return -22;
    if (*(const uint16_t*)a != 2) return -97;          /* -EAFNOSUPPORT */
    *port = (uint16_t)((a[2] << 8) | a[3]);
    *ip   = ((uint32_t)a[4] << 24) | ((uint32_t)a[5] << 16) |
            ((uint32_t)a[6] << 8)  |  (uint32_t)a[7];
    return 0;
}

static int64_t inet_addr_out(uint64_t addr, uint64_t lenp, uint32_t ip,
                             uint16_t port) {
    uint8_t sa[16] = { 0 };
    uint32_t room;
    if (!addr || !lenp) return 0;
    if (!user_range_ok(lenp, 4)) return -14;
    room = *(uint32_t*)lenp;
    sa[0] = 2;
    sa[2] = (uint8_t)(port >> 8); sa[3] = (uint8_t)port;
    sa[4] = (uint8_t)(ip >> 24);  sa[5] = (uint8_t)(ip >> 16);
    sa[6] = (uint8_t)(ip >> 8);   sa[7] = (uint8_t)ip;
    if (room > 16) room = 16;
    if (room && !user_range_ok(addr, room)) return -14;
    kmemcpy((void*)addr, sa, room);
    *(uint32_t*)lenp = 16;
    return 0;
}

/* --- which clock is which ------------------------------------------ *
 *
 * One table, because clock_gettime, clock_getres and clock_nanosleep all
 * take a clock id and all have to agree about it. They did not: the id
 * list lived spelled out in clock_gettime, clock_getres ignored the
 * argument entirely and answered for anything, and clock_nanosleep never
 * looked at it. Milestone 86 cost a run to 5 being in one of those
 * places and not the others, so there is now one place.
 *
 * CLOCK_REALTIME and friends are a date - boot_epoch plus uptime. The
 * monotonic family measures from an unspecified point, and boot is one.
 * The two CPU-time clocks are answered from the monotonic counter rather
 * than from per-task accounting, which overstates them for a task that
 * has been descheduled; they are here so the id is recognised, not
 * because this kernel measures CPU time. */
#define CLOCK64_KIND_NONE 0                /* not a clock this kernel has */
#define CLOCK64_KIND_REAL 1                /* a date                      */
#define CLOCK64_KIND_MONO 2                /* an interval                 */

static int clock64_kind(uint64_t id) {
    switch (id) {
    case 0:                                /* CLOCK_REALTIME           */
    case 5:                                /* CLOCK_REALTIME_COARSE    */
    case 8:                                /* CLOCK_REALTIME_ALARM     */
        return CLOCK64_KIND_REAL;
    case 1:                                /* CLOCK_MONOTONIC          */
    case 2:                                /* CLOCK_PROCESS_CPUTIME_ID */
    case 3:                                /* CLOCK_THREAD_CPUTIME_ID  */
    case 4:                                /* CLOCK_MONOTONIC_RAW      */
    case 6:                                /* CLOCK_MONOTONIC_COARSE   */
    case 7:                                /* CLOCK_BOOTTIME           */
    case 9:                                /* CLOCK_BOOTTIME_ALARM     */
        return CLOCK64_KIND_MONO;
    default:
        return CLOCK64_KIND_NONE;
    }
}

/* Reads whichever clock the id names, so a caller comparing against an
 * absolute deadline compares against the clock it asked for. */
static void clock64_read(uint64_t id, uint64_t* sec, uint64_t* nsec) {
    if (clock64_kind(id) == CLOCK64_KIND_REAL) clock64_realtime(sec, nsec);
    else                                       clock64_now(sec, nsec);
}

/* Leave, and come back to the same call.
 *
 * Used by the two syscalls that have to wait for time rather than for an
 * event - nanosleep and poll. The frame is rewound over the two bytes of
 * `syscall` with the number back in rax, so returning to ring 3
 * re-executes the call.
 *
 * The deadline is kept here, per task, rather than in the caller's
 * registers. Carrying it in a callee-saved register would have been
 * tidier to write and wrong: the entry stub restores r12-r15 from this
 * frame when the call finally returns, so a deadline parked in one of
 * them is handed back to the caller in place of the value it had before
 * the call. Callee-saved means the caller is entitled to it.
 *
 * Then it hands the CPU to another task if there is one. If there is
 * not, it still returns to ring 3 - and that is the point rather than a
 * fallback: interrupts are off inside a syscall, so the timer only
 * advances out there, and a deadline can only be reached by going and
 * coming back.
 *
 * A deadline of 0 means "no timeout", which poll(-1) asks for. */
static uint64_t wait_deadline[SCHED64_MAX_TASKS];
static uint64_t wait_call[SCHED64_MAX_TASKS];
static int      wait_pending[SCHED64_MAX_TASKS];

static int wait_slot(void) {
    int t = sched64_current();
    return (t >= 0 && t < SCHED64_MAX_TASKS) ? t : 0;
}

/* Is this call a restart of one that already began waiting, and if so
 * has its deadline passed? Returns 1 when the caller should give up. */
static int wait_expired(void) {
    int t = wait_slot();
    if (!wait_pending[t]) return 0;
    if (wait_deadline[t] == 0) return 0;               /* no timeout */
    return clock64_ticks() >= wait_deadline[t];
}

static int wait_started(void) { return wait_pending[wait_slot()]; }

/* Forget whatever the previous occupant of this task slot was waiting
 * for.
 *
 * The bookkeeping above is indexed by task slot, and slots are
 * recycled. While a waiting thread always came back to ring 3 - which
 * is what yielding around a loop meant - it always cleared its own
 * entry on the way out. A thread that sleeps does not: it can block,
 * be woken, and exit without ever passing through wait_done, leaving
 * wait_pending set for whoever gets the slot next. That thread's first
 * timed wait then finds a deadline already in the past and returns at
 * once.
 *
 * Measured, not imagined: the wait4 differential's child was told to
 * sleep 400ms and exited immediately, and the kill differential's
 * child ran through five hundred sleeps without pausing long enough
 * for a signal to reach it. */
/* Each thread's clear_child_tid: the word the kernel zeroes and
 * futex-wakes when the thread is gone, set by clone(CLONE_CHILD_CLEARTID)
 * or set_tid_address. 0 for none.
 *
 * This is what pthread_join waits on - it sleeps until the thread's
 * pd->tid reads 0 - and it must be the kernel that writes it, after the
 * thread has left ring 3 for good, because the thread is still running
 * on the stack the joiner is about to free. Wine frees each exited
 * thread's stack and TEB as soon as pthread_join returns.
 *
 * Neither half existed. clone ignored CLONE_PARENT_SETTID too, so pd->tid
 * was 0 from the start and every pthread_join returned at once: Wine
 * freed a thread's stack while it was still unwinding in pthread_exit,
 * the thread faulted on its own stack, and Wine's SIGSEGV handler -
 * which reaches the TEB through that thread's now-missing thread block -
 * faulted in turn, forever. Measured: 5.8 million SIGSEGVs in one
 * process over one first wineboot, most of the time the run spent
 * outside syscalls. */
static uint64_t clear_child_tid[SCHED64_MAX_TASKS];

static int user_range_ok(uint64_t addr, uint64_t len);

static void wait_slot_reset(int t) {
    if (t < 0 || t >= SCHED64_MAX_TASKS) return;
    clear_child_tid[t] = 0;
    wait_pending[t]  = 0;
    wait_deadline[t] = 0;
    wait_call[t]     = 0;
    /* And anything tgkill(2) addressed to whoever held this slot
     * before. A new thread inheriting a dead one's pending SIGUSR1
     * would stop on a suspend nobody asked it for. Its signal mask is
     * the creating thread's, which is what clone and fork give on
     * Linux - the caller here is always that thread. */
    signal64_task_start(t, sched64_current());
}
static void wait_done(void)   { wait_pending[wait_slot()] = 0; }

/* Whether a signal is waiting that this thread would actually act on.
 *
 * A pending signal whose disposition is to ignore it is not one: it
 * would be dropped at the delivery point and the caller would have
 * returned -EINTR for nothing. */
static int signal_interrupts_wait(void) {
    int me = proc64_current_pid();
    uint64_t set;

    if (me < 0) return 0;
    set = signal64_pending_set_task(sched64_current()) |
          signal64_pending_set(me);
    if (!set) return 0;

    for (int sig = 1; sig < 64; sig++) {
        if (!(set & (1ull << sig))) continue;
        if (signal64_disposition(me, sig) != SIG64_DISP_IGNORE) return 1;
    }
    return 0;
}

static uint64_t wait_restart(const syscall64_args_t* args, uint64_t nr,
                             uint64_t deadline) {
    registers64_t self, next;
    vmspace64_t next_space;
    uint64_t next_fs;
    int t = wait_slot();

    /* A signal waiting for this thread ends the call here rather than
     * parking, because parking is where it would be lost: a task that
     * blocks leaves through the scheduler and never reaches the
     * delivery point at the end of syscall64_dispatch, so the handler
     * would not run until something else happened to wake it.
     *
     * Linux interrupts a blocking call for exactly this reason, and
     * Wine depends on it. The wineserver stops a thread by sending it
     * SIGUSR1 and the thread it stops is very often asleep in a read on
     * its wait descriptor; without this, the signal sits pending and
     * the thread sleeps through its own suspension.
     *
     * -EINTR is returned to the syscall's caller, and the signal is
     * delivered on the way out with that in rax - which is what a
     * handler installed without SA_RESTART sees on Linux. */
    if (signal_interrupts_wait()) {
        wait_pending[t] = 0;
        return (uint64_t)-4;                               /* -EINTR */
    }

    wait_deadline[t] = deadline;
    wait_call[t]     = nr;
    wait_pending[t]  = 1;

    frame_from_args(args, nr, &self);
    self.rip = args->ret_rip - 2;

    /* Sleep rather than yield around a loop.
     *
     * This handed the CPU on and came straight back, because
     * sched64_block_current had no deadline and a wait with a timeout
     * has to reach ring 3 to notice its own. The scheduler takes a
     * deadline now and halts when there is nothing to run, so the
     * thread parks and the clock wakes it.
     *
     * What that cost: a chrome.exe run made 13,975,980 syscalls and
     * 13,931,034 of them - 99% - were the wineserver re-running one
     * poll that never had anything ready, while chrome's own processes
     * got 0.3% of the machine and timed out. poll x13,870,656 here
     * against poll x9,465 in the layer before is not a busier
     * workload, it is a spin.
     *
     * The key is shared because a poll cannot name what it waits for,
     * so any wake anywhere releases it and it looks again - which is
     * what every caller of this does on re-entry regardless.
     *
     * Falling through to a yield keeps the old behaviour wherever
     * sleeping is not safe: the scheduler refuses when the timer is
     * masked or nothing is waiting on the clock. */
    sched64_guard_block();
    if (sched64_block_until(&self, SCHED64_COND_KEY, nr, deadline,
                            &next, &next_space, &next_fs)) {
        vmspace64_switch(&next_space);
        write_msr(0xC0000100u, next_fs);
        sched64_resume(&next);                         /* never returns */
    }

    if (sched64_yield_current(&self, &next, &next_space, &next_fs)) {
        vmspace64_switch(&next_space);
        write_msr(0xC0000100u, next_fs);
        sched64_resume(&next);                         /* never returns */
    }
    sched64_resume(&self);                             /* never returns */
    return 0;
}

/* Parks a connect, accept or UDP receive until the network has news,
 * then runs the call again from the start. The deadline is a backstop:
 * the pump wakes INET64_WAIT_KEY on every event it sees. */
static uint64_t inet_block(const syscall64_args_t* args, uint64_t nr) {
    registers64_t self, next;
    vmspace64_t next_space;
    uint64_t next_fs;

    if (signal_interrupts_wait()) return (uint64_t)-4;     /* -EINTR */
    frame_from_args(args, nr, &self);
    self.rip = args->ret_rip - 2;
    sched64_guard_block();
    if (!sched64_block_until(&self, INET64_WAIT_KEY, nr,
                             clock64_ticks() + 1000,
                             &next, &next_space, &next_fs))
        return (uint64_t)-11;
    vmspace64_switch(&next_space);
    write_msr(0xC0000100u, next_fs);
    sched64_resume(&next);                             /* never returns */
    return 0;
}

/* A datagram or a byte stream, read with nothing else to say about it:
 * read(2), recv(2), recvfrom(2) without an address. */
static int64_t inet_dgram_read(const syscall64_args_t* args, uint64_t nr,
                               int fd, void* buf, uint64_t n, int dontwait,
                               uint32_t* ip, uint16_t* port) {
    int64_t r = inet64_recvfrom(fds[fd].sock, buf, n, 0, ip, port);
    if (r == -11 && !fds[fd].nonblock && !dontwait)
        return (int64_t)inet_block(args, nr);
    return r;
}

/* sendmsg(2) on a UDP socket: the vectors gathered into one datagram,
 * to msg_name or to the connected peer. */
static int64_t inet_sendmsg_dgram(int fd, const msghdr64_t* msg) {
    static uint8_t dg[1472];
    uint64_t len = 0;
    uint32_t ip = 0;
    uint16_t port = 0;

    for (uint64_t i = 0; i < msg->msg_iovlen; i++) {
        const iovec64_t* v = &msg->msg_iov[i];
        if (!v->iov_len) continue;
        if (len + v->iov_len > sizeof(dg)) return -90;     /* -EMSGSIZE */
        if (!user_range_ok((uint64_t)v->iov_base, v->iov_len)) return -14;
        kmemcpy(dg + len, v->iov_base, v->iov_len);
        len += v->iov_len;
    }
    if (msg->msg_name) {
        int64_t e = inet_addr_in((uint64_t)msg->msg_name, msg->msg_namelen,
                                 &ip, &port);
        if (e) return e;
    }
    return inet64_sendto(fds[fd].sock, dg, len, ip, port);
}

/* Everything this process still had open, given back.
 *
 * Linux closes a process's descriptors when it exits, and until
 * Milestone 76 nothing here did - which was invisible for as long as
 * every test closed what it opened. It stops being invisible the moment
 * a process holds one end of something: a child that exits while
 * holding a socket leaves the pipe believing it still has a reader, so
 * the peer's next read waits for bytes from a process that no longer
 * exists. A leak in the table and a hang at the other end are the same
 * bug seen from two places. */
static void close_all_files(void) {
    if (!proc64_current()) return;

    /* What the process leaves behind on the way out.
     *
     * wineserver learns that a client died by seeing end of file on the
     * socket it shares with it: our poll reports POLLIN when a pipe has
     * no writers left, which is Linux's behaviour. Measured, that is not
     * happening - services.exe exits cleanly at 90% of a run, wineboot
     * blocks three percent later waiting to be told, and the server
     * polls to the end of the run without ever seeing anything ready.
     * So a reference on the write end outlives the process that owned
     * it, and the question is whose.
     *
     * Reported only when something is actually left, so a clean exit
     * stays silent and the line means what it says. */
    for (int fd = 0; fd < FD_MAX; fd++) {
        int tx = -1, inflight = 0;
        if (fds[fd].used && fd_is_stream(fd)) {
            tx = fds[fd].tx;
            if (tx >= 0) inflight = pipe64_inflight(tx);
        }
        fd_release(fd);
        if (tx >= 0 && (pipe64_writers(tx) > 0 || inflight > 0)) {
            serial64_puts("NOVARIS64: [exitfd] pid ");
            serial64_putdec((uint64_t)proc64_current_pid());
            serial64_puts(" fd ");
            serial64_putdec((uint64_t)fd);
            serial64_puts(" tx ");
            serial64_putdec((uint64_t)tx);
            serial64_puts(": writers still ");
            serial64_putdec((uint64_t)pipe64_writers(tx));
            serial64_puts(", ");
            serial64_putdec((uint64_t)inflight);
            serial64_puts(" descriptor batches never received\n");
        }
    }
}

static int64_t do_pipe_write(int fd, const void* buf, uint64_t n) {
    int64_t w;

    if (fds[fd].tx < 0) return -9;                     /* -EBADF: read end */
    w = pipe64_write(fds[fd].tx, buf, n);

    /* -EAGAIN here means the ring is full; stream_write below is what
     * waits for room. */
    if (w > 0) sched64_wake(PIPE64_WAIT_KEY(fds[fd].tx), SCHED64_MAX_TASKS);
    return w;
}

/* write(2) and writev(2) on a pipe or a connected socket, all of it.
 *
 * A blocking write to a pipe on Linux does not return until every byte
 * has gone, sleeping while the pipe is full. This one returned -EAGAIN
 * instead, on the reasoning - written down here at the time - that
 * Wine's requests are far smaller than the 64KB a pipe holds. They are
 * not always: a driver completing an IRP sends the IRP's output back to
 * the wineserver in the request, and Wine sends every request with one
 * writev and treats anything short of all of it as fatal. winedevice.exe
 * answered a headless Chromium's adapter query with more than 64KB,
 * got 0x10000 and then -EAGAIN, printed "wine client error: write:
 * Resource temporarily unavailable" and lost its dispatch thread with
 * the browser's IRP in hand. Three browser threads waited for that
 * answer for the rest of the run, and the page never printed.
 *
 * A blocked syscall here is restarted from the top when it wakes, so
 * the bytes already written are kept per thread, against the exact call
 * they belong to, and the restart skips them. A signal ends the wait as
 * on Linux: what has gone is the answer, or -EINTR if nothing has. */
static struct { int active; uint64_t nr, fd, buf, len, done; }
    wprog[SCHED64_MAX_TASKS];

static int64_t stream_write(const syscall64_args_t* args, uint64_t nr,
                            int fd, const iovec64_t* iov, uint64_t cnt) {
    registers64_t self, next;
    vmspace64_t next_space;
    uint64_t next_fs, done = 0, skip;
    int t = sched64_current();

    if (t >= 0 && t < SCHED64_MAX_TASKS && wprog[t].active &&
        wprog[t].nr == nr && wprog[t].fd == (uint64_t)fd &&
        wprog[t].buf == args->a2 && wprog[t].len == args->a3)
        done = wprog[t].done;
    if (t >= 0 && t < SCHED64_MAX_TASKS) wprog[t].active = 0;

    skip = done;
    for (uint64_t i = 0; i < cnt; i++) {
        const char* p = (const char*)iov[i].iov_base;
        uint64_t left = iov[i].iov_len;
        if (skip >= left) { skip -= left; continue; }
        p += skip; left -= skip; skip = 0;
        while (left) {
            int64_t w = do_pipe_write(fd, p, left);
            if (w == -11) goto full;
            if (w < 0) return done ? (int64_t)done : w;
            done += (uint64_t)w; p += w; left -= (uint64_t)w;
        }
    }
    return (int64_t)done;

full:
    if (fds[fd].nonblock) return done ? (int64_t)done : -11;
    if (signal_interrupts_wait()) return done ? (int64_t)done : -4;
    if (t < 0 || t >= SCHED64_MAX_TASKS) return done ? (int64_t)done : -11;
    wprog[t].active = 1;
    wprog[t].nr     = nr;
    wprog[t].fd     = (uint64_t)fd;
    wprog[t].buf    = args->a2;
    wprog[t].len    = args->a3;
    wprog[t].done   = done;

    frame_from_args(args, nr, &self);
    self.rip = args->ret_rip - 2;
    sched64_guard_block();
    if (!sched64_block_current(&self, PIPE64_WAIT_KEY(fds[fd].tx), nr,
                               &next, &next_space, &next_fs)) {
        /* Nothing else can run, so nothing will ever drain this. */
        wprog[t].active = 0;
        return done ? (int64_t)done : -11;
    }
    vmspace64_switch(&next_space);
    write_msr(0xC0000100u, next_fs);
    sched64_resume(&next);                             /* never returns */
    return 0;
}

/* read(2) on a pipe, including the part that waits.
 *
 * Restarted rather than resumed, the same way wait4 is: the frame is
 * rewound over the two bytes of the `syscall` instruction with the
 * number back in rax, so waking re-runs the call and re-reads the pipe.
 * There is no other way to return a count that was not known when the
 * caller blocked.
 *
 * `nr` is which call to restart *as*, and it is a parameter rather than
 * SYS64_READ because recvmsg reads through here too. Hardcoding read's
 * number worked for as long as read was the only caller and then failed
 * in the least obvious way available: a recvmsg that blocked came back
 * as `read(fd, &msghdr, flags)` - the same arguments, a different call -
 * so the payload landed in the message header instead of the buffer the
 * header pointed at, and Wine reported a protocol version of 4096.
 * sched64.c's own comment on wake_rax says exactly this: a syscall that
 * restarts needs its own number back there, "or the re-executed
 * `syscall` invokes whatever call 0 happens to be". */
static int64_t do_pipe_read_ex(const syscall64_args_t* args, uint64_t nr,
                               int fd, void* buf, uint64_t n, int peek) {
    registers64_t self, next;
    vmspace64_t next_space;
    uint64_t next_fs;
    int64_t r;

    if (fds[fd].rx < 0) return -9;                     /* -EBADF: write end */

    r = peek ? pipe64_peek(fds[fd].rx, buf, n) : pipe64_read(fds[fd].rx, buf, n);
    /* Room has been made, so a writer parked on a full pipe can go on.
     * Same key as the readers': a spurious wake costs one re-check. */
    if (r > 0) sched64_wake(PIPE64_WAIT_KEY(fds[fd].rx), SCHED64_MAX_TASKS);
    if (r != -11) return r;                            /* data, or EOF */
    if (fds[fd].nonblock) return -11;                  /* -EAGAIN */

    /* This is the read a Wine client sleeps in - the wineserver writes
     * a thread's wakeup to it - so it is the one that has to end when
     * the server signals that thread to stop. A signal that waits for
     * the sleeper to wake up by itself never arrives.
     *
     * Checked after the pipe, not before: data already there is
     * returned rather than discarded in favour of -EINTR, which is
     * Linux's order too. */
    if (signal_interrupts_wait()) return -4;           /* -EINTR */

    frame_from_args(args, nr, &self);
    self.rip = args->ret_rip - 2;

    sched64_guard_block();
    if (!sched64_block_current(&self, PIPE64_WAIT_KEY(fds[fd].rx),
                               nr, &next, &next_space, &next_fs)) {
        /* Nothing else can run, so nobody can ever fill this pipe.
         * Reporting it beats a machine that stops. */
        return -11;
    }
    vmspace64_switch(&next_space);
    write_msr(0xC0000100u, next_fs);
    sched64_resume(&next);                             /* never returns */
    return 0;
}

static int64_t do_pipe_read(const syscall64_args_t* args, uint64_t nr,
                            int fd, void* buf, uint64_t n) {
    return do_pipe_read_ex(args, nr, fd, buf, n, 0);
}

/* --- AF_NETLINK, NETLINK_ROUTE ------------------------------------ *
 *
 * How a Linux program learns what network interfaces exist. glibc's
 * if_nameindex() and getifaddrs() have no other way to ask: they open a
 * route socket, send an RTM_GETLINK or RTM_GETADDR dump request, and
 * read the answer back until NLMSG_DONE.
 *
 * Without it if_nameindex() returns NULL, and Wine's nsiproxy does not
 * check - Linux never fails here - so winedevice.exe took a null
 * dereference in update_if_table while holding if_list_lock. Every
 * later GetAdaptersAddresses in every process then slept on that lock
 * forever, and a headless Chromium with them: three of its threads were
 * in that call when the run ended, and the browser's main thread was
 * waiting behind them on a Mojo channel.
 *
 * The loopback is always there: lo, index 1, 127.0.0.1/8. With a card
 * brought up by inet64.c, eth0 is index 2 with its DHCP address. The answer is the same every time, so the
 * descriptor keeps only the request it is answering - its type and
 * sequence number, in `pos` - and the reply is built when it is read.
 * Nothing is shared, so fork and dup need nothing. A socket bound to
 * multicast groups, which is how nsiproxy waits for address changes, is
 * never told of one: this machine's addresses do not change. */
#define AF_NETLINK_     16
#define NLM_F_MULTI_    2
#define NLMSG_DONE_     3
#define RTM_NEWLINK_    16
#define RTM_GETLINK_    18
#define RTM_NEWADDR_    20
#define RTM_GETADDR_    22
#define NL_PENDING      (1ULL << 63)
#define NETLINK_WAIT_KEY 0x4000000000000000ULL

typedef struct { uint32_t len; uint16_t type, flags; uint32_t seq, pid; } nlhdr64_t;

static uint32_t nl_attr(uint8_t* out, uint32_t at, uint16_t type,
                        const void* data, uint16_t n) {
    uint16_t len = (uint16_t)(4 + n);
    *(uint16_t*)(out + at)     = len;
    *(uint16_t*)(out + at + 2) = type;
    kmemcpy(out + at + 4, data, n);
    for (uint32_t i = len; i < ((len + 3u) & ~3u); i++) out[at + i] = 0;
    return at + ((len + 3u) & ~3u);
}

/* One interface in an RTM_NEWLINK message at `at`; returns the end. */
static uint32_t nl_link(uint8_t* out, uint32_t at, uint32_t seq, uint32_t pid,
                        int index, uint16_t arptype, uint32_t flags,
                        const char* name, const uint8_t* mac,
                        const uint8_t* bcast, uint32_t mtu) {
    nlhdr64_t* h = (nlhdr64_t*)(out + at);
    uint32_t start = at;
    at += sizeof(*h);
    /* ifinfomsg: family, pad, type, index, flags, change. */
    out[at] = 0; out[at + 1] = 0;
    *(uint16_t*)(out + at + 2) = arptype;
    *(int32_t*)(out + at + 4)  = index;
    *(uint32_t*)(out + at + 8) = flags;
    *(uint32_t*)(out + at + 12) = 0;
    at += 16;
    at = nl_attr(out, at, 3, name, (uint16_t)(kstrlen(name) + 1)); /* IFLA_IFNAME */
    at = nl_attr(out, at, 1, mac, 6);           /* IFLA_ADDRESS  */
    at = nl_attr(out, at, 2, bcast, 6);         /* IFLA_BROADCAST*/
    at = nl_attr(out, at, 4, &mtu, 4);          /* IFLA_MTU      */
    h->len = at - start; h->type = RTM_NEWLINK_; h->flags = NLM_F_MULTI_;
    h->seq = seq; h->pid = pid;
    return at;
}

/* One IPv4 address in an RTM_NEWADDR message at `at`. */
static uint32_t nl_addr(uint8_t* out, uint32_t at, uint32_t seq, uint32_t pid,
                        int index, uint8_t prefix, uint8_t scope,
                        const uint8_t ip[4], const char* label) {
    nlhdr64_t* h = (nlhdr64_t*)(out + at);
    uint32_t start = at;
    at += sizeof(*h);
    /* ifaddrmsg: AF_INET, prefix, IFA_F_PERMANENT, scope, index. */
    out[at] = 2; out[at + 1] = prefix; out[at + 2] = 0x80; out[at + 3] = scope;
    *(uint32_t*)(out + at + 4) = (uint32_t)index;
    at += 8;
    at = nl_attr(out, at, 1, ip, 4);            /* IFA_ADDRESS */
    at = nl_attr(out, at, 2, ip, 4);            /* IFA_LOCAL   */
    at = nl_attr(out, at, 3, label, (uint16_t)(kstrlen(label) + 1)); /* IFA_LABEL */
    h->len = at - start; h->type = RTM_NEWADDR_; h->flags = NLM_F_MULTI_;
    h->seq = seq; h->pid = pid;
    return at;
}

/* The reply to one dump request, into `out`. Returns its length.
 *
 * The loopback always; eth0 as well once inet64.c has a card with an
 * address, index 2 as on any Linux machine with one card. */
static uint32_t nl_reply(uint16_t type, uint32_t seq, uint32_t pid,
                         uint8_t* out) {
    static const uint8_t zero6[6] = { 0 };
    static const uint8_t ones6[6] = { 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF };
    int eth = inet64_card_up();
    uint32_t at = 0;
    nlhdr64_t* h;

    if (type == RTM_GETLINK_) {
        /* IFF_UP|IFF_LOOPBACK|IFF_RUNNING|IFF_LOWER_UP */
        at = nl_link(out, at, seq, pid, 1, 772, 0x1u | 0x8u | 0x40u | 0x10000u,
                     "lo", zero6, zero6, 65536);
        /* IFF_UP|IFF_BROADCAST|IFF_RUNNING|IFF_MULTICAST|IFF_LOWER_UP */
        if (eth)
            at = nl_link(out, at, seq, pid, 2, 1,
                         0x1u | 0x2u | 0x40u | 0x1000u | 0x10000u,
                         "eth0", inet64_mac(), ones6, 1500);
    } else if (type == RTM_GETADDR_) {
        static const uint8_t lo4[4] = { 127, 0, 0, 1 };
        at = nl_addr(out, at, seq, pid, 1, 8, 254, lo4, "lo");
        if (eth) {
            uint32_t ip = inet64_ip(), mask = inet64_netmask();
            uint8_t ip4[4] = { (uint8_t)(ip >> 24), (uint8_t)(ip >> 16),
                               (uint8_t)(ip >> 8), (uint8_t)ip };
            uint8_t prefix = 0;
            while (prefix < 32 && (mask & (0x80000000u >> prefix))) prefix++;
            at = nl_addr(out, at, seq, pid, 2, prefix, 0, ip4, "eth0");
        }
    }
    /* Every dump ends the same way, including one for a table this
     * machine has nothing in. */
    h = (nlhdr64_t*)(out + at);
    h->len = sizeof(*h) + 4; h->type = NLMSG_DONE_; h->flags = NLM_F_MULTI_;
    h->seq = seq; h->pid = pid;
    *(int32_t*)(out + at + sizeof(*h)) = 0;
    return at + sizeof(*h) + 4;
}

static int64_t nl_send(int fd, const void* buf, uint64_t n) {
    const nlhdr64_t* h = (const nlhdr64_t*)buf;
    if (n < sizeof(*h) || !user_range_ok((uint64_t)buf, sizeof(*h)))
        return -22;                                    /* -EINVAL */
    fds[fd].pos = NL_PENDING | ((uint64_t)h->seq << 16) | h->type;
    return (int64_t)n;
}

/* Reads the pending reply, or waits for one that is never coming - which
 * is what a socket listening for address changes is for. `name` is a
 * sockaddr_nl to fill in: the reply is from the kernel, port 0, and
 * glibc discards anything that is not. */
static int64_t nl_recv(const syscall64_args_t* args, uint64_t nr, int fd,
                       void* buf, uint64_t n, uint64_t flags,
                       void* name, uint32_t* namelen, uint32_t* msgflags) {
    static uint8_t reply[512];
    registers64_t self, next;
    vmspace64_t next_space;
    uint64_t next_fs, p = fds[fd].pos;
    uint32_t len;

    if (!(p & NL_PENDING)) {
        if (fds[fd].nonblock || (flags & 0x40)) return -11;   /* -EAGAIN */
        if (signal_interrupts_wait()) return -4;               /* -EINTR  */
        frame_from_args(args, nr, &self);
        self.rip = args->ret_rip - 2;
        if (!sched64_block_current(&self, NETLINK_WAIT_KEY, nr,
                                   &next, &next_space, &next_fs))
            return -11;
        vmspace64_switch(&next_space);
        write_msr(0xC0000100u, next_fs);
        sched64_resume(&next);                         /* never returns */
    }

    len = nl_reply((uint16_t)(p & 0xFFFF), (uint32_t)(p >> 16),
                   (uint32_t)proc64_current_pid(), reply);
    if (n > len) n = len;
    if (!user_range_ok((uint64_t)buf, n)) return -14;  /* -EFAULT */
    kmemcpy(buf, reply, n);
    if (!(flags & 0x2)) fds[fd].pos = 0;               /* not MSG_PEEK */
    if (name && namelen && *namelen >= 12 && user_range_ok((uint64_t)name, 12)) {
        uint8_t* a = (uint8_t*)name;
        for (int i = 0; i < 12; i++) a[i] = 0;
        *(uint16_t*)a = AF_NETLINK_;
        *namelen = 12;
    } else if (namelen) {
        *namelen = 0;
    }
    if (msgflags) *msgflags = n < len ? 0x20 : 0;      /* MSG_TRUNC */
    /* MSG_TRUNC asks for the real length back, which is how a caller
     * sizes its buffer for a second try. */
    return (flags & 0x20) ? (int64_t)len : (int64_t)n;
}

/* Writing to one descriptor, whatever it turns out to be.
 *
 * Factored out because write and writev must not be able to disagree.
 * They did: writev served only stdout and stderr, so the same
 * descriptor accepted a write and refused a writev, which is not a
 * missing feature but two answers to one question.
 *
 * `buf` is a ring-3 pointer dereferenced directly - the kernel runs in
 * the caller's address space - and it is unchecked, which is the honest
 * state of this ABI.
 */
static int64_t fd_write_bytes(uint64_t fd, const char* buf, uint64_t n) {
    /* A descriptor with a table entry is answered from it, whatever its
     * number. The rule below is what is left for a program set up by a
     * layer that never opened the standard three. */
    if (fd < FD_MAX && fds[fd].used) {
        int64_t w;
        if (fd >= FD_MAX || !fds[fd].used) return -9;  /* -EBADF */
        if (fd_is_stream((int)fd)) return do_pipe_write((int)fd, buf, n);
        if (fds[fd].kind == FD64_SOCKET) return -107;  /* -ENOTCONN */
        if (fds[fd].kind == FD64_INET) {
            if (inet64_type(fds[fd].sock) == INET64_DGRAM)
                return inet64_sendto(fds[fd].sock, buf, n, 0, 0);
            return -107;
        }
        if (fds[fd].kind == FD64_SIGNALFD) return -22; /* -EINVAL, as Linux */
        if (fds[fd].kind == FD64_EVENTFD) return eventfd_write((int)fd, buf, n);
        if (fds[fd].kind == FD64_EPOLL) return -22;    /* -EINVAL, as Linux */
        if (fds[fd].kind == FD64_NETLINK) return nl_send((int)fd, buf, n);
        /* /dev/null takes everything and keeps none of it; the console
         * is the serial port, which is where this kernel's idea of
         * stdout has always gone. */
        if (ramfs64_device(fds[fd].node) == RAMFS64_DEV_NULL)
            return (int64_t)n;
        if (ramfs64_device(fds[fd].node) == RAMFS64_DEV_CON) {
            for (uint64_t i = 0; i < n; i++) serial64_putc(buf[i]);
            bytes_written += n;
            return (int64_t)n;
        }
        w = ramfs64_write(fds[fd].node, fds[fd].pos, buf, n);
        if (w > 0) fds[fd].pos += (uint64_t)w;
        return w;
    }

    /* 0-2 are never allocated, so stdout and stderr are told apart by
     * number rather than by a table entry. */
    if (fd != 1 && fd != 2) return -9;
    for (uint64_t i = 0; i < n; i++) serial64_putc(buf[i]);
    bytes_written += n;
    return (int64_t)n;
}

/* And reading from one. `nr` is the call to restart as if this blocks -
 * see do_pipe_read. */
/* read(2) on a signalfd: one struct signalfd_siginfo, 128 bytes, per
 * signal in its mask that is pending for the reader - the thread's own
 * first, then its process's - taken off the pending set, as many as fit.
 * Nothing pending parks the reader until a kill or tgkill wakes it, or
 * is -EAGAIN on a non-blocking descriptor. A buffer too small for one
 * record is -EINVAL, as on Linux.
 *
 * The reader's signals, not the creator's: a signalfd inherited across
 * fork reads the child's, which is Linux's rule too. */
static int64_t signalfd_read(const syscall64_args_t* args, uint64_t nr,
                             int fd, void* buf, uint64_t n) {
    uint8_t* out = (uint8_t*)buf;
    uint64_t done = 0;

    if (n < 128) return -22;                           /* -EINVAL */
    if (!user_range_ok((uint64_t)buf, n)) return -14;  /* -EFAULT */

    while (done + 128 <= n) {
        int to_thread = 0, sender = 0;
        int sig = signal64_take_in_set(fds[fd].sigmask, &to_thread, &sender);
        if (!sig) break;
        for (int i = 0; i < 128; i++) out[done + i] = 0;
        *(uint32_t*)(out + done + 0)  = (uint32_t)sig;          /* ssi_signo */
        *(int32_t*)(out + done + 8)   = to_thread ? -6 : 0;     /* ssi_code  */
        *(uint32_t*)(out + done + 12) = (uint32_t)sender;       /* ssi_pid   */
        done += 128;
    }
    if (done) { wait_done(); return (int64_t)done; }
    if (fds[fd].nonblock) return -11;                  /* -EAGAIN */
    return (int64_t)wait_restart(args, nr, 0);
}

/* An eventfd read: the count, and zero left - or, as a semaphore, one
 * and one fewer left. Nothing to read blocks, or is -EAGAIN. */
static int64_t eventfd_read(const syscall64_args_t* args, uint64_t nr,
                            int fd, void* buf, uint64_t n) {
    int id = fds[fd].sock;
    uint64_t v;

    if (n < 8) return -22;                             /* -EINVAL */
    if (!user_range_ok((uint64_t)buf, 8)) return -14;  /* -EFAULT */
    if (!eventfd_valid(id)) return -9;
    if (!efds[id].count) {
        if (fds[fd].nonblock) return -11;              /* -EAGAIN */
        return (int64_t)wait_restart(args, nr, 0);
    }
    v = efds[id].semaphore ? 1 : efds[id].count;
    efds[id].count -= v;
    *(uint64_t*)buf = v;
    wait_done();
    sched64_wake(SCHED64_COND_KEY, SCHED64_MAX_TASKS);  /* a writer that was full */
    return 8;
}

static int64_t eventfd_write(int fd, const void* buf, uint64_t n) {
    int id = fds[fd].sock;
    uint64_t v;

    if (n < 8) return -22;
    if (!user_range_ok((uint64_t)buf, 8)) return -14;
    if (!eventfd_valid(id)) return -9;
    v = *(const uint64_t*)buf;
    if (v == ~0ULL) return -22;
    if (v > EVENTFD_TOP - efds[id].count) return -11;  /* would overflow: -EAGAIN */
    efds[id].count += v;
    /* Anything parked in poll, epoll_wait or a read looks again. */
    sched64_wake(SCHED64_COND_KEY, SCHED64_MAX_TASKS);
    return 8;
}

static int64_t fd_read_bytes(const syscall64_args_t* args, uint64_t nr,
                             uint64_t fd, void* buf, uint64_t n) {
    int64_t r;
    int dev;

    if (fd >= FD_MAX) return -9;
    if (!fds[fd].used) return fd < 3 ? 0 : -9;         /* stdin: end of file */

    if (fd_is_stream((int)fd))
        return do_pipe_read(args, nr, (int)fd, buf, n);
    if (fds[fd].kind == FD64_SOCKET) return -107;      /* -ENOTCONN */
    if (fds[fd].kind == FD64_INET) {
        if (inet64_type(fds[fd].sock) == INET64_DGRAM)
            return inet_dgram_read(args, nr, (int)fd, buf, n, 0, 0, 0);
        return -107;
    }
    if (fds[fd].kind == FD64_EPOLL) return -22;        /* -EINVAL, as Linux */
    if (fds[fd].kind == FD64_SIGNALFD)
        return signalfd_read(args, nr, (int)fd, buf, n);
    if (fds[fd].kind == FD64_EVENTFD)
        return eventfd_read(args, nr, (int)fd, buf, n);
    if (fds[fd].kind == FD64_NETLINK)
        return nl_recv(args, nr, (int)fd, buf, n, 0, 0, 0, 0);

    dev = ramfs64_device(fds[fd].node);
    if (dev == RAMFS64_DEV_NULL) return 0;             /* end of file */

    /* An input device is a stream of events, not a file with a
     * position: there is no offset to advance and nothing to seek to.
     * Whole records only, which is evdev's contract - a reader that got
     * half a struct would resynchronise by guessing. */
    if (dev == RAMFS64_DEV_KBD || dev == RAMFS64_DEV_MOUSE)
        return input64_read(dev == RAMFS64_DEV_KBD ? INPUT64_KBD
                                                   : INPUT64_MOUSE, buf, n);

    r = ramfs64_read(fds[fd].node, fds[fd].pos, buf, n);
    if (r > 0) fds[fd].pos += (uint64_t)r;
    return r;
}

/* /proc/meminfo, written fresh every time it is opened.
 *
 * Wine has no other way to learn how much memory is free on Linux: its
 * NtQuerySystemInformation reads MemFree, MemAvailable, Buffers and
 * Cached out of this file and nothing else, and without it reports zero
 * bytes available - of a total it does get, from sysinfo. A headless
 * Chromium asked GlobalMemoryStatusEx, was told it had 12GB and none of
 * it free, decided it was under critical memory pressure, and discarded
 * pages every five seconds: it killed its own toolbar renderers
 * (RESULT_CODE_KILLED, exit 1), rejected the messages they still had in
 * flight ("Message 2 rejected by interface blink.mojom.FrameWidgetHost")
 * and reported the omnibox popup as crashed.
 *
 * The fields are Linux's, in kB. Free memory is what the frame
 * allocator has; this kernel keeps no page cache and no swap, so
 * MemAvailable is the same number and the rest are zero. */
static char* put_kb_line(char* o, const char* name, uint64_t kb) {
    char digits[24];
    int n = 0;
    while (*name) *o++ = *name++;
    do { digits[n++] = (char)('0' + kb % 10); kb /= 10; } while (kb);
    for (int pad = 15 - n; pad > 0; pad--) *o++ = ' ';
    while (n) *o++ = digits[--n];
    *o++ = ' '; *o++ = 'k'; *o++ = 'B'; *o++ = '\n';
    return o;
}

static void refresh_meminfo(void) {
    static char text[512];
    uint64_t total = pmm64_total_frames() * (PAGE64_SIZE / 1024);
    uint64_t freek = pmm64_free_frames() * (PAGE64_SIZE / 1024);
    char* o = text;
    int node;

    o = put_kb_line(o, "MemTotal:", total);
    o = put_kb_line(o, "MemFree:", freek);
    o = put_kb_line(o, "MemAvailable:", freek);
    o = put_kb_line(o, "Buffers:", 0);
    o = put_kb_line(o, "Cached:", 0);
    o = put_kb_line(o, "SwapTotal:", 0);
    o = put_kb_line(o, "SwapFree:", 0);

    node = ramfs64_lookup("/proc/meminfo");
    if (node < 0) {
        ramfs64_mkdirp("/proc");
        node = ramfs64_create("/proc/meminfo", 0);
        if (node < 0) return;
        ramfs64_set_mode(node, 0444);
    }
    ramfs64_truncate(node);
    ramfs64_write(node, 0, text, (uint64_t)(o - text));
}

/* Why a name could not be created: its parent is missing (ENOENT) or is
 * not a directory (ENOTDIR). 0 when the parent is a directory, and the
 * failure was something else. Linux reports these and ramfs64_create's -1
 * does not say which, so a failed mkdir used to be ENOSPC whatever went
 * wrong - which libNovaC's target test, the first program here to ask,
 * found. */
static int64_t parent_error(const char* path) {
    char parent[PROC64_PATH_MAX];
    int64_t i, last = -1;
    int node;

    for (i = 0; path[i] && i < PROC64_PATH_MAX - 1; i++)
        if (path[i] == '/') last = i;
    if (last < 0) return 0;
    if (last == 0) { parent[0] = '/'; parent[1] = 0; }
    else {
        for (i = 0; i < last; i++) parent[i] = path[i];
        parent[last] = 0;
    }
    node = ramfs64_lookup(parent);
    if (node < 0) return -2;                           /* -ENOENT  */
    if (!ramfs64_is_dir(node)) return -20;             /* -ENOTDIR */
    return 0;
}

/* mkdir(2) and mkdirat(2): EEXIST for a name that is there - a directory
 * or anything else - and the parent's error for one whose parent is not.
 * It used to succeed on an existing path, because ramfs64_create hands
 * back what is already there. The mode is kept: the wineserver creates
 * its socket directory 0700 and refuses to start if stat says otherwise. */
static uint64_t do_mkdir(const char* path, uint32_t mode) {
    int64_t pe;
    int node;
    if (ramfs64_lookup_nofollow(path) >= 0) return (uint64_t)-17;  /* -EEXIST */
    pe = parent_error(path);
    if (pe) return (uint64_t)pe;
    node = ramfs64_create(path, 1);
    if (node < 0) return (uint64_t)-28;                /* -ENOSPC */
    ramfs64_set_mode(node, mode);
    return 0;
}

/* /proc/net/route and /proc/net/dev, rebuilt on every open like
 * /proc/meminfo: Wine's nsiproxy reads the routes for the adapters'
 * gateways and the counters for their statistics. */
static void refresh_proc_net(const char* path) {
    static char text[1024];
    int len, node;
    if (kstrcmp(path, "/proc/net/route") == 0) len = inet64_proc_route(text);
    else if (kstrcmp(path, "/proc/net/dev") == 0) len = inet64_proc_dev(text);
    else return;
    node = ramfs64_lookup(path);
    if (node < 0) {
        ramfs64_mkdirp("/proc/net");
        node = ramfs64_create(path, 0);
        if (node < 0) return;
        ramfs64_set_mode(node, 0444);
    }
    ramfs64_truncate(node);
    ramfs64_write(node, 0, text, (uint64_t)len);
}

static uint64_t do_open(const char* path, uint64_t flags, uint32_t mode) {
    if (kstrcmp(path, "/proc/meminfo") == 0) refresh_meminfo();
    refresh_proc_net(path);
    int node = ramfs64_lookup(path);
    int fd;

    if (node < 0) {
        if (!(flags & O_CREAT)) return (uint64_t)-2;   /* -ENOENT */
        node = ramfs64_create(path, 0);
        if (node < 0) {
            int64_t pe = parent_error(path);
            return (uint64_t)(pe ? pe : -28);          /* -ENOSPC */
        }
        ramfs64_set_mode(node, mode);
    } else {
        /* O_CREAT|O_EXCL is "create, or fail": the name being there is
         * the failure. And O_DIRECTORY is "only if this is a directory",
         * which is how opendir(3) tells a directory from a file without
         * a separate stat - libNovaC's does exactly that. Both were
         * ignored, so both opens succeeded. */
        if ((flags & O_CREAT) && (flags & 0x0080)) return (uint64_t)-17;  /* O_EXCL: -EEXIST */
        if ((flags & 0x10000) && !ramfs64_is_dir(node)) return (uint64_t)-20; /* O_DIRECTORY: -ENOTDIR */
        if (flags & O_TRUNC) ramfs64_truncate(node);
    }

    for (fd = 3; fd < FD_MAX; fd++) if (!fds[fd].used) break;
    if (fd == FD_MAX) { fds_full(fds); return (uint64_t)-24; }  /* -EMFILE */

    fds[fd].kind     = FD64_FILE;
    fds[fd].node     = node;
    ramfs64_ref_node(node);
    fds[fd].pos      = (flags & O_APPEND) ? ramfs64_size(node) : 0;
    fds[fd].rx       = -1;
    fds[fd].tx       = -1;
    fds[fd].sock     = -1;
    fds[fd].nonblock = (flags & O_NONBLOCK) ? 1 : 0;
    fds[fd].cloexec  = (flags & O_CLOEXEC)  ? 1 : 0;
    fds[fd].used     = 1;
    return (uint64_t)fd;
}

/* st_dev and st_ino, and they are not decoration.
 *
 * ld.so identifies an already-loaded object by the (device, inode) pair
 * it gets back from fstat, so that opening the same library twice by two
 * different paths does not map it twice. Reporting 0/0 for every file
 * makes every file look like the same file: ld.so opens libc, compares
 * it against the main executable it already has, decides they are the
 * same object, and closes it without mapping. What that looks like from
 * outside is "undefined symbol: __libc_start_main" - a symbol error, a
 * long way from the stat that caused it.
 *
 * The node index is a perfectly good inode number: it is unique per file
 * and stable for as long as the file exists. */
static void fill_ids(uint8_t* st, int node) {
    *(uint64_t*)(st + 0) = 1;                          /* st_dev */
    *(uint64_t*)(st + 8) = (uint64_t)node + 1;         /* st_ino */
    *(uint64_t*)(st + 16) = 1;                         /* st_nlink */
}

/* struct stat, x86-64. Only the fields anything here reads are filled;
 * the offsets are the kernel's and must not be tidied.
 *   0 st_dev  8 st_ino  16 st_nlink  24 st_mode  48 st_size  56 st_blksize */
static uint64_t do_stat(const char* path, void* out, int follow) {
    int node = follow ? ramfs64_lookup(path)
                      : ramfs64_lookup_nofollow(path);
    uint8_t* st = (uint8_t*)out;

    if (node < 0) return (uint64_t)-2;                 /* -ENOENT */
    for (int i = 0; i < 144; i++) st[i] = 0;
    fill_ids(st, node);

    /* S_IFDIR, S_IFLNK or S_IFREG. ld.so checks this to decide whether a
     * path it is about to search is a directory at all, and anything
     * walking a tree checks it to decide whether to recurse - an lstat
     * that reported a symlink as an ordinary file would send `cp -r`
     * and Wine's prefix updater into the target instead of copying the
     * link. */
    /* The type bits are the kernel's; the permission bits are whatever
     * the file was created with, which mkdir and open now record rather
     * than this inventing them. A symlink's own mode is not meaningful
     * and Linux reports 0777 for it. */
    /* S_IFSOCK is not decoration either: Wine's client lstats the
     * server's socket and refuses to connect - "'%s/%s' is not a
     * socket" - unless the type bits say so. */
    *(uint32_t*)(st + 24) =
          ramfs64_is_dir(node)                     ? 0040000u | ramfs64_mode(node)
        : ramfs64_is_link(node)                    ? 0120777u
        : ramfs64_device(node) == RAMFS64_DEV_SOCK ? 0140000u | ramfs64_mode(node)
                                                   : 0100000u | ramfs64_mode(node);
    *(uint64_t*)(st + 48) = ramfs64_size(node);
    *(uint64_t*)(st + 56) = 4096;
    return 0;
}

/* readlink(path, buf, bufsiz).
 *
 * Two kinds of answer. /proc/self/exe is synthesised - there is no /proc
 * here, so the path is remembered when the program is loaded - and it
 * earns its place because it is how a program finds out where it was
 * installed: Wine uses it to locate its own lib directory, and without
 * it Wine computes the path to ntdll.so as (null) and stops.
 *
 * The other kind is a real symlink, which this filesystem has had since
 * Milestone 68. A prefix is held together with them: dosdevices/c: is a
 * link to ../drive_c, and Wine reaches drive C by reading it.
 *
 * readlink does not NUL-terminate, and a caller that assumed it did
 * would read past what it was given.
 */
static uint64_t do_readlink(const char* given, char* buf, uint64_t size) {
    char path[PROC64_PATH_MAX];
    proc64_t* me = proc64_current();
    const char* target;
    uint64_t n;
    int node;
    int64_t e;

    if (!buf) return (uint64_t)-14;                    /* -EFAULT */

    if (kstrcmp(given, "/proc/self/exe") == 0) {
        if (!me || !me->exe_path[0]) return (uint64_t)-2;
        target = me->exe_path;
    } else {
        e = abs_path(given, path);
        if (e) return (uint64_t)e;

        node = ramfs64_lookup_nofollow(path);
        if (node < 0) return (uint64_t)-2;             /* -ENOENT */

        target = ramfs64_readlink(node);
        /* Not a symlink. -EINVAL, which is how a caller tells "there is
         * nothing here" from "the thing here is not a link". */
        if (!target) return (uint64_t)-22;
    }

    n = kstrlen(target);
    if (n > size) n = size;
    kmemcpy(buf, target, n);
    return n;
}

static uint64_t forks, execs, vforks;
static uint64_t pipes_made, socketpairs_made, sockets_made;
static uint64_t sendmsgs, recvmsgs, fds_passed, renames, shared_maps;

/* The process a layer started, as opposed to anything it spawned. See
 * syscall64_set_leader. */
static int leader_pid = -1;
/* The last leader, which the deadline report still needs after the
 * layer has disarmed leader_pid. */
static int report_pid = -1;
static void mods_forget(int pid);

/* A wall-clock bound on a run, in timer ticks, or 0. See
 * syscall64_set_run_ticks. */
static uint64_t run_deadline;
static int      run_expired;


/* syscall64.s */
extern void enter_user_mode64_abort(void) __attribute__((noreturn));
static int leader_exited;
int syscall64_leader_pid(void);

/* Where a run's end goes back to kernel_main: on the bootstrap CPU, whose
 * stack it is, directly. On another CPU - the leader's threads may be
 * anywhere now (Milestone 105) - the bootstrap CPU is asked to, if it was
 * the leader that ended; otherwise there was only nothing left to run
 * here, and this CPU idles. */
static void run_ends_here(void) __attribute__((noreturn));
static void run_ends_here(void) {
    if (smp64_this() == 0) enter_user_mode64_abort();
    if (leader_exited) smp64_run_ended_elsewhere();
    smp64_ap_idle();
}
static uint64_t last_fork_frames;

static void frame_from_args(const syscall64_args_t* args, uint64_t rax,
                            registers64_t* out);

/* fork(2). The child is the parent with a different address space, a
 * different pid, and 0 where the parent gets the child's pid.
 *
 * Reached from two syscalls: SYS_fork, and SYS_clone without CLONE_VM,
 * which is what glibc's fork() actually issues.
 *
 * Ordering matters: the address space is the part that can fail, so it
 * happens before anything is committed. A half-built process is worse
 * than a failed fork.
 */
/* Wakes a parent suspended in vfork. Called from execve and from exit -
 * the two ways a vfork child stops being the thing its parent is waiting
 * on - and harmless on a process that was not vforked. */
static void vfork_release(proc64_t* child) {
    if (!child || !child->vfork_parent) return;
    child->vfork_parent = 0;
    sched64_wake(PROC64_VFORK_KEY(child->pid), SCHED64_MAX_TASKS);
}

/* fork, and the two shapes of clone that are really fork.
 *
 * `child_stack` is 0 for a plain fork - the child resumes on its own
 * copy of the parent's stack - and an address for a clone that supplied
 * one, which is how glibc's posix_spawn hands its child a scratch stack.
 *
 * `vfork` suspends the caller until the child execve's or exits. Linux
 * does that by sharing the address space outright, so the child's writes
 * are the parent's. This copies instead - the same choice the 32-bit
 * tree made, and the same honest consequence: a vfork child here can
 * report back through its exit status but not through memory. What it
 * preserves is the part a spawn depends on, which is that the parent
 * does not resume, and therefore does not free the stack the child is
 * standing on, until the child is gone.
 *
 * The copy is cheap here in a way it is not on the 32-bit side, because
 * fork has been copy-on-write since Milestone 69 - a vfork pays for page
 * tables and for whatever the child touches before it execs, which for
 * posix_spawn is a few pages of glibc. */
static uint64_t do_fork_common(const syscall64_args_t* args,
                               uint64_t child_stack, int vfork) {
    registers64_t child;
    int child_pid;
    proc64_t* cp;
    /* What the fork itself cost, in frames. This is the only place the
     * difference between sharing and copying is visible: both produce a
     * correct child, and only one of them charges the resident size of
     * the process for it. */
    uint64_t free_before = pmm64_free_frames();

    child_pid = proc64_fork_from(proc64_current_pid());
    /* The child starts with the parent's handlers, which is what Linux
     * does and what Wine's loader depends on: it installs them once and
     * every process forked from it expects to still have them. */
    if (child_pid > 0) signal64_fork(proc64_current_pid(), child_pid);
    if (child_pid < 0) return (uint64_t)-11;           /* -EAGAIN */
    cp = proc64_get(child_pid);

    if (!vmspace64_create(&cp->space)) {
        proc64_exit(child_pid, 0);
        proc64_reap_child_pid(proc64_current_pid(), child_pid, 0);
        return (uint64_t)-12;                          /* -ENOMEM */
    }
    /* Shared, not copied (Milestone 69). The eager clone is still there
     * and still correct; it cost the whole resident size of the process
     * and stopped at 16MB, which is not a fork anything the size of
     * Wine can use. */
    if (!vmspace64_clone_cow(vmspace64_current_phys(), &cp->space)) {
        vmspace64_destroy(&cp->space);
        proc64_exit(child_pid, 0);
        proc64_reap_child_pid(proc64_current_pid(), child_pid, 0);
        return (uint64_t)-12;
    }
    /* The parent's pages are read-only now, and its other CPUs may still
     * hold them writable (Milestone 105): flushed before the lock goes,
     * which a vfork parent's sleep also lets go. */
    smp64_mm_dirty();

    /* The child resumes exactly where the parent is about to, with a 0
     * in rax - which is the whole of how the two tell each other
     * apart. */
    frame_from_args(args, 0, &child);

    /* A clone that supplied a stack runs the child there instead of on
     * its copy of the parent's. The copy is still made - the child needs
     * everything else the parent had - but its first instruction runs on
     * the stack it was given, which is where glibc's clone stub expects
     * to find the function it is about to call. */
    if (child_stack) child.rsp = child_stack;

    /* The child inherits the parent's thread pointer.
     *
     * Passing 0 here - "a task that has never run has no TLS yet" - is
     * right for a brand new program, which will call arch_prctl before
     * it touches TLS, and wrong for a fork, which is a copy of a
     * process that already did. The child comes back from clone inside
     * glibc, whose very next act is to read the thread descriptor at
     * fs:0x10; with FS_BASE at 0 that is a read of linear address 0x10
     * and the child dies on a null dereference that has nothing
     * visibly to do with fork. */
    {
        int slot = sched64_add_frame_for(&child, &cp->space,
                                         read_msr(0xC0000100u), child_pid);
        if (slot < 0) {
            vmspace64_destroy(&cp->space);
            return (uint64_t)-11;
        }
        wait_slot_reset(slot);
        /* A fork's only thread is a copy of the calling one, alternate
         * signal stack and all; a new thread's is not. */
        signal64_task_inherit_altstack(slot, sched64_current());
        /* And its TLS descriptors, as Linux copies them (Milestone 114). */
        sched64_copy_tls(slot, sched64_current());

        /* The tid words, which glibc's fork asks for - it is
         * clone(CLONE_CHILD_SETTID|CLONE_CHILD_CLEARTID|SIGCHLD) with
         * &THREAD_SELF->tid - and which were ignored. The child then
         * carried its parent's tid in pd->tid, so raise() in a forked
         * child - tgkill(getpid(), pd->tid) - named a thread of another
         * process and got -ESRCH. SYS_fork itself has no flags.
         *
         * The child's word is in the child's copy of the parent's
         * memory, shared copy-on-write, so it is written through the
         * child's page tables and breaks the share for the child. */
        {
            uint64_t cflags = args->nr == SYS64_CLONE ? args->a1 : 0;
            uint32_t ctid = (uint32_t)(slot + 1);

            if (cflags & CLONE_CHILD_SETTID)
                vmspace64_write_u32(&cp->space, args->a4, ctid);
            if ((cflags & CLONE_PARENT_SETTID) && user_range_ok(args->a3, 4))
                *(volatile uint32_t*)args->a3 = ctid;
            if (cflags & CLONE_CHILD_CLEARTID)
                clear_child_tid[slot] = args->a4;
        }
    }
    forks++;
    {
        uint64_t now = pmm64_free_frames();
        last_fork_frames = free_before > now ? free_before - now : 0;
    }

    if (vfork) {
        registers64_t self, next;
        vmspace64_t next_space;
        uint64_t next_fs;

        cp->vfork_parent = proc64_current_pid();
        vforks++;

        /* Parked on the child's key until it execs or exits. Unlike
         * wait4 this is not restarted: the answer is already known, so
         * the frame is built with the child's pid in rax and the parent
         * simply carries on from the instruction after its `syscall`
         * when it is woken.
         *
         * If nothing else is runnable the block fails, and the caller
         * gets that same pid without ever having waited - which cannot
         * happen here, because the child was made runnable above, and
         * which is the right answer anyway. */
        frame_from_args(args, (uint64_t)child_pid, &self);
        /* The third argument is what rax holds when the task is woken,
         * not the syscall number: wait4 passes its own number there
         * because it is *restarted*, and this is not. Passing SYS64_CLONE
         * here made the parent's clone() return 56, and posix_spawn
         * reported 56 as the child's pid - a plausible number that
         * nothing could then wait for. */
        if (sched64_block_current(&self, PROC64_VFORK_KEY(child_pid),
                                  (uint64_t)child_pid, &next, &next_space,
                                  &next_fs)) {
            vmspace64_switch(&next_space);
            write_msr(0xC0000100u, next_fs);
            sched64_resume(&next);                     /* never returns */
        }
    }

    return (uint64_t)child_pid;
}

static uint64_t do_fork(const syscall64_args_t* args) {
    return do_fork_common(args, 0, 0);
}

uint64_t syscall64_forks(void) { return forks; }
uint64_t syscall64_execs(void) { return execs; }
uint64_t syscall64_vforks(void) { return vforks; }
uint64_t syscall64_pipes(void) { return pipes_made; }
uint64_t syscall64_socketpairs(void) { return socketpairs_made; }
uint64_t syscall64_sockets(void) { return sockets_made; }
uint64_t syscall64_sendmsgs(void) { return sendmsgs; }
uint64_t syscall64_recvmsgs(void) { return recvmsgs; }
uint64_t syscall64_fds_passed(void) { return fds_passed; }
uint64_t syscall64_renames(void) { return renames; }
uint64_t syscall64_shared_maps(void) { return shared_maps; }
uint64_t syscall64_last_fork_frames(void) { return last_fork_frames; }

/* The calling thread's complete user state, as a frame it could be
 * resumed from, with `rax` set to what the syscall will return.
 *
 * This is what makes a blocking syscall possible without a per-task
 * kernel stack: a thread that blocks does not leave a half-finished
 * kernel call behind, it leaves *this*, and waking it is resuming it. */
static void frame_from_args(const syscall64_args_t* args, uint64_t rax,
                            registers64_t* out) {
    out->rax = rax;
    out->rbx = args->rbx;
    out->rcx = 0;              /* SYSCALL destroyed it on the way in */
    out->rdx = args->a3;
    out->rsi = args->a2;
    out->rdi = args->a1;
    out->rbp = args->rbp;
    out->r8  = args->a5;
    out->r9  = args->a6;
    out->r10 = args->a4;
    out->r11 = 0;
    out->r12 = args->r12;
    out->r13 = args->r13;
    out->r14 = args->r14;
    out->r15 = args->r15;
    out->int_no   = 0;
    out->err_code = 0;
    out->rip    = args->ret_rip;
    out->cs     = USER_CS;
    out->rflags = args->ret_rflags | 0x200;
    out->rsp    = saved_user_rsp;
    out->ss     = USER_DS;
}

uint64_t syscall64_thread_exits(void) { return thread_exits; }

/* Used when the kernel ends a program itself - a fault with no handler -
 * so that the status a test reads is the one the kernel decided on
 * rather than whatever the last program to exit left behind. */
void syscall64_set_exit_code(uint64_t code) { exit_code = code; }

/* Threads that actually slept, and wakeups that actually woke one.
 * Counted because "the futex worked" and "the futex was never contended"
 * look identical from outside, and only the first is worth claiming. */
static uint64_t futex_timed, futex_shared;
static uint64_t futex_waits, futex_wakes;

/* The last futex calls, for the deadline report.
 *
 * A thread asleep in futex at the deadline says only that nobody woke
 * it, and that has two very different explanations: a wake was issued
 * and went somewhere else (the kernel's bug), or nobody ever issued one
 * (the program's deadlock, or something upstream of it). This ring
 * says which: for each such thread, the waits and wakes on its own
 * word, by whom and with what result. */
#define FTRACE_N 4096
static struct {
    uint64_t tick, addr;
    uint32_t val;
    int16_t  pid, slot;
    char     op;          /* 'W' blocked, 'A' -EAGAIN, 'K' wake */
    int16_t  n;
} ftrace[FTRACE_N];
static uint32_t ftrace_next;

static void ftrace_note(char op, uint64_t addr, uint32_t val, int n) {
    uint32_t i = ftrace_next++ % FTRACE_N;
    ftrace[i].tick = clock64_ticks();
    ftrace[i].addr = addr;
    ftrace[i].val  = val;
    ftrace[i].pid  = (int16_t)proc64_current_pid();
    ftrace[i].slot = (int16_t)sched64_current();
    ftrace[i].op   = op;
    ftrace[i].n    = (int16_t)n;
}

void syscall64_report_futex_waits(void) {
    for (int t = 0; t < SCHED64_MAX_TASKS; t++) {
        uint64_t key = sched64_blocked_on(t);
        int pid = sched64_blocked_pid(t), shown = 0;
        if (!key || key >= 0x1000000000000000ULL) continue;
        serial64_puts("NOVARIS64: [futex] slot ");
        serial64_putdec((uint64_t)t);
        serial64_puts(" pid ");
        serial64_putdec((uint64_t)pid);
        serial64_puts(" asleep on ");
        serial64_puthex(key);
        serial64_puts(", latest calls on that word:\n");
        for (uint32_t k = 1; k <= FTRACE_N && k <= ftrace_next && shown < 8; k++) {
            uint32_t i = (ftrace_next - k) % FTRACE_N;
            if (ftrace[i].addr != key || ftrace[i].pid != pid) continue;
            shown++;
            serial64_puts("NOVARIS64: [futex]   tick ");
            serial64_putdec(ftrace[i].tick);
            serial64_puts(" slot ");
            serial64_putdec((uint64_t)(int64_t)ftrace[i].slot);
            serial64_putc(' ');
            serial64_putc(ftrace[i].op);
            serial64_puts(" val ");
            serial64_putdec(ftrace[i].val);
            serial64_puts(" n ");
            serial64_putdec((uint64_t)(int64_t)ftrace[i].n);
            serial64_putc('\n');
        }
        if (!shown) serial64_puts("NOVARIS64: [futex]   (none in the last 4096)\n");
    }
}

/* File-backed mappings made. Counted for the same reason the futex
 * counters are: a program can be handed a correct-looking pointer by
 * the anonymous path and never notice the file was not involved. */
static uint64_t file_maps;

uint64_t syscall64_file_maps(void) { return file_maps; }

uint64_t syscall64_futex_waits(void) { return futex_waits; }
uint64_t syscall64_futex_timed(void)  { return futex_timed; }
uint64_t syscall64_futex_shared(void) { return futex_shared; }
uint64_t syscall64_futex_wakes(void) { return futex_wakes; }

uint64_t syscall64_unimplemented(void) { return last_unimpl; }
uint64_t syscall64_unimplemented_count(void) { return unimpl_count; }

/* Off by default: it prints on every call, so leaving it on would bury
 * the program's own output in the transcript the tests match against. */
static int trace;

void syscall64_set_trace(int on) { trace = on; }

/* Which process a layer is actually waiting for.
 *
 * enter_user_mode64 returns when the *last* runnable task exits, which
 * was right while every program this kernel ran was the only one. It
 * stops being right the moment a program starts a daemon: wineboot
 * finishes and the wineserver goes on polling for the next client
 * forever, exactly as it is supposed to, so the run never ends and the
 * layer never gets to report what happened.
 *
 * Naming the leader makes "the thing I started has finished" the end of
 * the run, and leaves whatever it started behind - which is also what a
 * shell does. -1 restores the old behaviour. */
int syscall64_leader_pid(void) { return leader_pid; }

/* Whether a leader that exits hands the run on (Milestone 113).
 *
 * A launcher's first process is often not the program: Steam's
 * bootstrapper updates the client, starts it again as a new process and
 * exits with 42 - and with the run ending on that exit, the layer judged
 * Steam's window a moment after it had been asked for and then killed the
 * client that was about to draw it. With this on, a leader that exits
 * while a newer process is alive passes the run to the oldest of them,
 * and the run goes on until the last one exits or its time runs out. */
static int leader_follow;
void syscall64_set_leader_follow(int on) { leader_follow = on; }

/* 1 if the run was handed on and the exiting leader should leave as any
 * other process does; 0 if the run ends here. */
static int leader_hands_on(void) {
    int next;

    if (!leader_follow) return 0;
    next = sched64_lowest_pid_above(leader_pid);
    if (next < 0) return 0;
    serial64_puts("NOVARIS64: [leader] pid ");
    serial64_putdec((uint64_t)leader_pid);
    serial64_puts(" exited; the run follows pid ");
    serial64_putdec((uint64_t)next);
    serial64_putc('\n');
    leader_pid = next;
    return 1;
}

void syscall64_set_leader(int pid) {
    leader_pid = pid;
    if (pid >= 0) report_pid = pid;
    /* Only *arming* clears the verdict, for exactly the reason spelled
     * out under set_run_ticks below - and this is the same bug, which
     * was fixed there and left here.
     *
     * The layer disarms before it reports:
     *
     *     syscall64_set_leader(-1);
     *     ...
     *     if (syscall64_leader_exited()) ... else "did not exit"
     *
     * so clearing on disarm made syscall64_leader_exited() answer false
     * every time it was ever asked. "wineboot did not exit" was not a
     * measurement, it was a constant - and Milestone 80 recorded it as
     * a finding, as did several runs of Milestone 81 before the trace
     * showed pid 1, the leader, calling exit_group as its last act. */
    if (pid >= 0) leader_exited = 0;
}

/* Ends a run after `ticks` whether or not anything has finished.
 *
 * A layer that runs a real program cannot assume the program ends. This
 * one runs wineboot, which starts a server that is *supposed* to keep
 * running, and if wineboot itself stops making progress there is nothing
 * to notice it - the machine looks exactly like a healthy idle system.
 * The bound turns "it never finished" into a reported fact rather than a
 * test that hangs, and it is checked at the syscall boundary because
 * that is the only place this kernel is ever in.
 *
 * 0 disables it. */
void syscall64_set_run_ticks(uint64_t ticks) {
    run_deadline = ticks ? clock64_ticks() + ticks : 0;
    /* Only an armed watchdog clears the verdict. Clearing it on disarm
     * as well threw away the answer: the layer disarms before it reports,
     * so a run that had just timed out described itself as having ended
     * on its own. */
    if (ticks) run_expired = 0;
}

int syscall64_run_expired(void) { return run_expired; }
int syscall64_leader_exited(void) { return leader_exited; }

static uint64_t dispatch(syscall64_args_t* args);

/* set_thread_area(2) and get_thread_area(2) (Milestone 114): a TLS
 * descriptor in one of the thread's three GDT slots, 12-14. Wine's WoW64
 * makes the 32-bit TEB's %fs this way - through int 0x80, i386 number
 * 243, from 64-bit code, as on Linux. struct user_desc is entry_number,
 * base_addr, limit, then the flag bits: seg_32bit, contents (2),
 * read_exec_only, limit_in_pages, seg_not_present, useable, lm. */
struct user_desc64 { uint32_t entry, base, limit, flags; };

static uint64_t make_tls_desc(const struct user_desc64* u) {
    uint32_t f = u->flags;
    uint64_t d = 0;
    int seg_32bit = f & 1, contents = (f >> 1) & 3, read_exec_only = (f >> 3) & 1;
    int limit_in_pages = (f >> 4) & 1, not_present = (f >> 5) & 1, useable = (f >> 6) & 1;
    int lm = (f >> 7) & 1;
    uint8_t access, flags4;

    /* The "empty" descriptor clears the slot, as Linux's LDT_empty. */
    if (!u->base && !u->limit && contents == 0 && read_exec_only && !seg_32bit &&
        !limit_in_pages && not_present && !useable)
        return 0;
    access = (uint8_t)((not_present ? 0 : 0x80) | 0x60 | 0x10 |
                       (contents << 2) | ((read_exec_only ^ 1) << 1) | 1);
    flags4 = (uint8_t)((limit_in_pages << 3) | (seg_32bit << 2) | (lm << 1) | useable);
    d |= (uint64_t)(u->limit & 0xFFFF);
    d |= (uint64_t)(u->base & 0xFFFFFF) << 16;
    d |= (uint64_t)access << 40;
    d |= (uint64_t)((u->limit >> 16) & 0xF) << 48;
    d |= (uint64_t)flags4 << 52;
    d |= (uint64_t)((u->base >> 24) & 0xFF) << 56;
    return d;
}

static uint64_t tls_area(uint64_t uptr, int set) {
    struct user_desc64 u;
    uint64_t* tls = sched64_tls(sched64_current());
    int idx;

    if (!tls) return (uint64_t)-3;                    /* -ESRCH */
    if (!user_range_ok(uptr, sizeof(u))) return (uint64_t)-14;
    kmemcpy(&u, (const void*)uptr, sizeof(u));
    idx = (int)u.entry;
    if (set && idx == -1) {
        for (idx = 0; idx < GDT64_TLS_COUNT; idx++)
            if (!tls[idx]) break;
        if (idx == GDT64_TLS_COUNT) return (uint64_t)-3;   /* -ESRCH: full */
        idx += GDT64_TLS_FIRST;
        ((struct user_desc64*)uptr)->entry = (uint32_t)idx;
    }
    if (idx < GDT64_TLS_FIRST || idx >= GDT64_TLS_FIRST + GDT64_TLS_COUNT)
        return (uint64_t)-22;                          /* -EINVAL */
    if (set) {
        tls[idx - GDT64_TLS_FIRST] = make_tls_desc(&u);
        gdt64_load_tls(tls);
        return 0;
    }
    {
        uint64_t d = tls[idx - GDT64_TLS_FIRST];
        struct user_desc64* o = (struct user_desc64*)uptr;
        uint8_t access = (uint8_t)(d >> 40), fl = (uint8_t)(d >> 52);
        o->base  = (uint32_t)(((d >> 16) & 0xFFFFFF) | (((d >> 56) & 0xFF) << 24));
        o->limit = (uint32_t)((d & 0xFFFF) | (((d >> 48) & 0xF) << 16));
        o->flags = (uint32_t)(((fl >> 2) & 1) | (((access >> 2) & 3) << 1) |
                              ((((access >> 1) & 1) ^ 1) << 3) | (((fl >> 3) & 1) << 4) |
                              ((((access >> 7) & 1) ^ 1) << 5) | ((fl & 1) << 6) |
                              (((fl >> 1) & 1) << 7));
        if (!d) o->flags = 0x28;                       /* the empty one */
        return 0;
    }
}

/* int 0x80 from ring 3: Linux's i386 entry, of which only the TLS calls
 * are answered - all WoW64 uses it for. Anything else is -ENOSYS. */
void syscall64_int80(registers64_t* r) {
    uint32_t nr = (uint32_t)r->rax;
    uint64_t ebx = (uint32_t)r->rbx;
    if (nr == 243)      r->rax = tls_area(ebx, 1);    /* set_thread_area */
    else if (nr == 244) r->rax = tls_area(ebx, 0);    /* get_thread_area */
    else                r->rax = (uint64_t)-38;
    r->rax = (uint32_t)r->rax | ((int64_t)(int32_t)r->rax < 0 ? 0xFFFFFFFF00000000ULL : 0);
}

/* --- the KUSER_SHARED_DATA canary (Milestone 81) --------------------- */

/* The physical address of KUSER_SHARED_DATA.SystemCall, learned when the
 * page is first mapped shared at 0x7ffe0000. Read through the direct
 * map, so it reports the frame's contents whatever the current process
 * has mapped - including from a process that never mapped it at all. */
static uint64_t usd_byte_phys;
static uint8_t  usd_last;

void syscall64_watch_usd(uint64_t frame0) {
    usd_byte_phys = frame0 + 0x308;
    usd_last = *(volatile uint8_t*)phys64_to_virt(usd_byte_phys);
}

/* Says whether the byte changed, and reports the change once.
 *
 * The byte is written 1 by every process that starts, and every Windows
 * syscall stub tests it. Measured across a prefix run it goes back to 0
 * and stays there, and the frame is neither freed nor reallocated while
 * that happens - so a store is doing it. Checking on both sides of every
 * system call narrows "a store somewhere in the system" down to one
 * call in one process, which is as close as the kernel can get to
 * naming the instruction. */
static void usd_check(const char* when, syscall64_args_t* args) {
    uint8_t now;
    if (!usd_byte_phys) return;
    now = *(volatile uint8_t*)phys64_to_virt(usd_byte_phys);
    if (now == usd_last) return;
    serial64_puts("NOVARIS64: [usd ");
    serial64_puts(when);
    serial64_puts("] ");
    serial64_putdec(usd_last);
    serial64_puts(" -> ");
    serial64_putdec(now);
    serial64_puts(" pid ");
    serial64_putdec((uint64_t)proc64_current_pid());
    serial64_puts(" syscall ");
    serial64_putdec(args->nr);
    serial64_puts(" rip=");
    serial64_puthex(args->ret_rip);
    serial64_putc('\n');
    usd_last = now;
}

/* The wrapper exists only so that the canary sees both sides of the
 * call: the body below has a dozen return points and a store that
 * happens inside any of them must be attributed to that call, not to
 * whichever call happens to run next. */
static uint64_t syscall64_dispatch_inner(syscall64_args_t* args);

/* End the calling process because a signal nothing caught says to.
 *
 * Returns only when there was no other thread to hand the CPU to, which
 * the caller reports as an ordinary syscall return; every other path out
 * of here resumes somebody else and never comes back. Shared by tgkill,
 * which is a process asking for this about itself, and by kill(2)
 * delivery, where another process asked for it. */
/* The run's leader has ended, and the layer is about to end with it.
 *
 * Every other ending of a process takes its threads out of the scheduler
 * on the way to resuming somebody else. The leader's ending did not: it
 * went straight back to the layer, so its tasks - the very thread that
 * called exit_group among them - stayed in the table, runnable, with the
 * frame the last timer tick had saved for each. The next layer's
 * scheduler then resumed them: a process with every descriptor already
 * closed, picking up from somewhere before its own exit.
 *
 * That was the crash at the start of every chromeprobe run. winegui64.exe
 * had exited, and its main thread came back in the next layer, wrote to
 * a wineserver socket that close_all_files had closed ("wine client
 * error: write: Bad file descriptor"), and died on the way out at rip 0.
 *
 * Taken out here, not resumed: the layer is ending and there is nothing
 * to switch to. */
static void leader_leaves_scheduler(void) {
    sched64_remove_pid(proc64_current_pid());
}

static void die_by_signal(int sig);
static uint64_t oom_kills;
static void reclaim_report(const char* why, uint64_t before);

/* Takes whatever the calling thread has pending and does not block, and
 * acts on it with `self` as the interrupted frame: ignored ones are
 * dropped, the first one with a handler is entered (and this does not
 * return), and one whose default is to end the process ends it.
 * Returns when nothing deliverable was left.
 *
 * Shared by the end of every syscall and by rt_sigreturn, which resumes
 * directly rather than through the end of a syscall - and which is the
 * moment a signal blocked for the handler's duration becomes
 * deliverable again. */
static void deliver_pending(registers64_t* self) {
    int me = proc64_current_pid();
    int sig;

    if (me < 0) return;
    while ((sig = signal64_take_pending_task(sched64_current())) > 0 ||
           (sig = signal64_take_pending(me)) > 0) {
        int disp = signal64_disposition(me, sig);

        if (disp == SIG64_DISP_IGNORE) continue;

        if (disp == SIG64_DISP_HANDLER) {
            int code, from;
            signal64_last_taken(&code, &from);
            if (signal64_deliver_from(sig, self, code, from))
                sched64_resume(self);                  /* never returns */
            /* Fell through: a handler is installed but no frame could
             * be built for it. Treated as uncaught, which is what
             * signal64_deliver returning 0 means. */
        }

        die_by_signal(sig);
        return;
    }
}

static void die_by_signal(int sig) {
    exit_code = 128 + sig;
    vfork_release(proc64_current());
    close_all_files();
    /* Recorded as a death rather than as an exit, so the parent's
     * wait(2) can say WIFSIGNALED. 128+sig stays the exit_status for
     * everything that only reads that. */
    {
        proc64_t* me = proc64_current();
        int parent = me ? me->parent : 0;

        proc64_exit_signalled(proc64_current_pid(), sig);
        if (leader_pid >= 0 && proc64_current_pid() == leader_pid && !leader_hands_on()) {
            leader_exited = 1;
            leader_leaves_scheduler();
            run_ends_here();                 /* never returns */
        }
        /* The parent may be parked in wait4 for exactly this; exit_group
         * wakes it and a death by signal is no less an ending. */
        if (parent) sched64_wake(PROC64_WAIT_KEY(parent), SCHED64_MAX_TASKS);
    }
    /* Every thread of the process, not just this one: a signal's default
     * action ends the process. Ending only the calling thread left its
     * siblings running in a process already recorded as dead - and the
     * address space with them, so it was never given back. */
    {
        registers64_t next; vmspace64_t ns; uint64_t nfs;
        if (sched64_exit_process(proc64_current_pid(), &next, &ns, &nfs)) {
            vmspace64_t dying = { vmspace64_current_phys() };
            vmspace64_switch(&ns);
            write_msr(0xC0000100u, nfs);
            if (!sched64_space_in_use(dying.pml4_phys)) {
                uint64_t before = pmm64_free_frames();
                vmspace64_destroy(&dying);
                reclaim_report("signal", before);
            }
            sched64_resume(&next);                     /* never returns */
        }
    }
}

/* A fault ring 3 did not handle, in a run of several processes.
 *
 * The fault handlers' answer to an uncaught fault is to end the run,
 * which is right for the bring-up tests - one program, whose death is
 * the result - and wrong for a Wine prefix, where it is one process of
 * dozens and Linux would end that process and nothing else. So in a run
 * with a leader, a process other than the leader dies of the signal the
 * way kill(2)'s default action would end it, and the rest carry on.
 *
 * This became reachable rather than theoretical with signal masks: a
 * fault inside a SIGSEGV handler now finds SIGSEGV blocked and is not
 * delivered, where it used to be delivered again forever.
 *
 * Returns 0 when it does not apply - no leader, or the leader itself -
 * and the caller ends the run as before. Otherwise does not return. */
int syscall64_fault_kill(int sig, uint64_t rip, uint64_t addr) {
    int me = proc64_current_pid();

    if (leader_pid < 0 || me < 0 || me == leader_pid) return 0;

    serial64_puts("NOVARIS64: [fatal signal ");
    serial64_putdec((uint64_t)sig);
    serial64_puts(" pid ");
    serial64_putdec((uint64_t)me);
    serial64_puts("] rip=");
    serial64_puthex(rip);
    serial64_puts(" addr=");
    serial64_puthex(addr);
    serial64_putc('\n');

    die_by_signal(sig);
    /* Nothing else to run. Ending the run is all that is left. */
    run_ends_here();                         /* never returns */
    return 1;
}

/* The out-of-memory kill.
 *
 * A page a process may have - in a range it reserved, touched for the
 * first time, or a copy-on-write copy - and no frame to put behind it.
 * That used to be reported as a SIGSEGV, which is the wrong signal for
 * it: Wine installs a SIGSEGV handler, and a handler that returns retries
 * the same access into the same empty allocator; and in a bring-up layer
 * an unhandled fault ends the whole run, not the one process. Linux's
 * answer is SIGKILL, which nothing catches, from its OOM killer.
 *
 * This kills the process that asked rather than the largest one, which
 * is simpler than Linux and enough for the property that matters: the
 * machine survives, the process's memory comes back, and whoever is
 * waiting for it is told it died. The allocator refuses user frames
 * while a reserve is left (PMM64_USER_RESERVE), so the kernel still has
 * memory for the page tables and heap this teardown needs. */
void syscall64_oom_kill(uint64_t addr) {
    proc64_t* me = proc64_current();

    serial64_puts("NOVARIS64: [oom-kill] pid ");
    serial64_putdec((uint64_t)proc64_current_pid());
    serial64_puts(" ");
    serial64_puts(me ? me->comm : "?");
    serial64_puts(" at ");
    serial64_puthex(addr);
    serial64_puts(", free=");
    serial64_putdec(pmm64_free_frames());
    serial64_puts("/");
    serial64_putdec(pmm64_total_frames());
    serial64_putc('\n');
    oom_kills++;
    die_by_signal(SIG64_KILLSIG);
    run_ends_here();                         /* never returns */
}

uint64_t syscall64_oom_kills(void) { return oom_kills; }

static uint64_t syscall64_dispatch_locked(syscall64_args_t* args);

/* Every system call comes through here first, from the per-CPU entry
 * stubs (syscall64.s), and takes the kernel lock (smp64.c) for its whole
 * length. The user's rsp is in the frame, above the arguments, rather
 * than in saved_user_rsp: two CPUs can be entering at once. It is copied
 * to saved_user_rsp - which the code below reads - once this CPU holds
 * the lock, and back afterwards.
 *
 * The calls that do not come back to ring 3 keep the lock: the bootstrap
 * CPU's goes back to kernel_main, which runs holding it, and on another
 * CPU there is nothing to go back to, so it parks. */
/* --- calls that do not need the kernel lock ------------------------------
 *
 * With more than one CPU, every syscall took the one lock (smp64.c), and
 * half of all syscalls Chromium makes are clock reads and signal-mask
 * changes: 503,000 clock_gettime and 503,000 rt_sigprocmask in one run
 * against 2.5 million calls of every kind. Each reads the clock or the
 * calling thread's own state and nothing else - a thread's mask is only
 * ever written by that thread - so they run here, before the lock, on
 * whichever CPU the caller is on. If that leaves a signal deliverable (an
 * unblocking sigprocmask), the lock is taken and it is delivered the usual
 * way, by delivery_tail. */
static uint64_t delivery_tail(syscall64_args_t* args, uint64_t r);
static int lockfree_epoll_wait(const syscall64_args_t* args, uint64_t* out_r);

static int signal_waiting(void) {
    int me = proc64_current_pid();
    return me >= 0 && (signal64_has_pending_task(sched64_current()) ||
                       signal64_has_pending(me));
}

static uint64_t lockfree_hits;
uint64_t syscall64_lockfree_hits(void) { return lockfree_hits; }

/* A pipe, or a socket made of pipes, that a call may read or write
 * without the kernel lock. Not an AF_INET one, whose pipes the network
 * pump also tends. */
static int lockfree_stream(uint64_t fd) {
    return fd < FD_MAX && fds[fd].used &&
           (fds[fd].kind == FD64_PIPE ||
            (fds[fd].kind == FD64_SOCKET && (fds[fd].rx >= 0 || fds[fd].tx >= 0)));
}

/* read(2) on such a stream, when there is something to read or nothing
 * will ever come. An empty pipe with a writer is the locked path's, which
 * knows how to wait. */
static int lockfree_read(uint64_t fd, uint64_t buf, uint64_t n, uint64_t* out) {
    int rx;
    int64_t r;
    if (!lockfree_stream(fd) || (rx = fds[fd].rx) < 0) return 0;
    if (pipe64_available(rx) == 0 && pipe64_writers(rx) > 0) return 0;
    if (n > PIPE64_BUF) n = PIPE64_BUF;
    if (!vmspace64_user_ready(buf, n, 1)) return 0;
    r = pipe64_read(rx, (void*)buf, n);
    if (r == -11 || r < 0) return 0;
    if (r > 0) sched64_wake(PIPE64_WAIT_KEY(rx), SCHED64_MAX_TASKS);
    *out = (uint64_t)r;
    return 1;
}

/* write(2) and writev(2) on such a stream, when all of it fits now. Any
 * of it not fitting, a reader gone, or a write already part done and
 * being restarted, is the locked path's (stream_write). */
static int lockfree_write(uint64_t fd, const iovec64_t* iov, uint64_t cnt,
                          uint64_t* out) {
    const void* bufs[8];
    uint64_t lens[8], total = 0;
    int tx, t = sched64_current();
    int64_t r;

    if (!lockfree_stream(fd) || (tx = fds[fd].tx) < 0) return 0;
    if (cnt > 8 || t < 0 || t >= SCHED64_MAX_TASKS || wprog[t].active) return 0;
    for (uint64_t i = 0; i < cnt; i++) {
        bufs[i] = iov[i].iov_base;
        lens[i] = iov[i].iov_len;
        total += lens[i];
        if (!vmspace64_user_ready((uint64_t)bufs[i], lens[i], 0)) return 0;
    }
    if (total > pipe64_space(tx)) return 0;
    r = pipe64_write_all(tx, bufs, lens, (int)cnt, total);
    if (r < 0) return 0;
    if (r > 0) sched64_wake(PIPE64_WAIT_KEY(tx), SCHED64_MAX_TASKS);
    *out = (uint64_t)r;
    return 1;
}

/* The same two for a process whose threads are on several CPUs
 * (Milestone 106). A sibling may close the descriptor meanwhile, so it is
 * looked up and used under the pipes' lock, which close takes too; and the
 * user's memory is copied through a buffer of this CPU's own, outside that
 * lock, so a page fault in the copy - which may need the kernel lock -
 * never happens while it is held. */
static uint8_t spread_bounce[SMP64_MAX_CPUS][PIPE64_BUF];

static int lockfree_read_spread(uint64_t fd, uint64_t buf, uint64_t n, uint64_t* out) {
    uint8_t* b = spread_bounce[smp64_this()];
    uint64_t fl;
    int rx;
    int64_t r;
    if (n > PIPE64_BUF) n = PIPE64_BUF;
    if (!user_range_ok(buf, n) || !vmspace64_user_ready(buf, n, 1)) return 0;
    fl = pipe64_lock();
    if (!lockfree_stream(fd) || (rx = fds[fd].rx) < 0 ||
        (pipe64_available(rx) == 0 && pipe64_writers(rx) > 0)) {
        pipe64_unlock(fl);
        return 0;
    }
    r = pipe64_read(rx, b, n);
    pipe64_unlock(fl);
    if (r < 0) return 0;
    kmemcpy((void*)buf, b, (uint64_t)r);
    if (r > 0) sched64_wake(PIPE64_WAIT_KEY(rx), SCHED64_MAX_TASKS);
    *out = (uint64_t)r;
    return 1;
}

static int lockfree_write_spread(uint64_t fd, const iovec64_t* iov, uint64_t cnt,
                                 uint64_t* out) {
    uint8_t* b = spread_bounce[smp64_this()];
    const void* one[1];
    uint64_t len[1], total = 0, fl;
    int tx, t = sched64_current();
    int64_t r;

    if (cnt > 8 || t < 0 || t >= SCHED64_MAX_TASKS || wprog[t].active) return 0;
    for (uint64_t i = 0; i < cnt; i++) {
        if (iov[i].iov_len > PIPE64_BUF - total) return 0;
        if (!user_range_ok((uint64_t)iov[i].iov_base, iov[i].iov_len) ||
            !vmspace64_user_ready((uint64_t)iov[i].iov_base, iov[i].iov_len, 0))
            return 0;
        kmemcpy(b + total, iov[i].iov_base, iov[i].iov_len);
        total += iov[i].iov_len;
    }
    one[0] = b;
    len[0] = total;
    fl = pipe64_lock();
    if (!lockfree_stream(fd) || (tx = fds[fd].tx) < 0 || total > pipe64_space(tx)) {
        pipe64_unlock(fl);
        return 0;
    }
    r = pipe64_write_all(tx, one, len, 1, total);
    pipe64_unlock(fl);
    if (r < 0) return 0;
    if (r > 0) sched64_wake(PIPE64_WAIT_KEY(tx), SCHED64_MAX_TASKS);
    *out = (uint64_t)r;
    return 1;
}

static int lockfree_syscall(syscall64_args_t* args, uint64_t* out) {
    uint64_t nr = args->nr, a1 = args->a1, a2 = args->a2, a3 = args->a3;
    uint64_t r;

    if (sched64_current() < 0) return 0;
    /* Threads on several CPUs (Milestone 105): the descriptor table, the
     * epoll sets and the pipes' copies assume the caller's process is on
     * one, so those take the lock. The clock and the thread's own mask
     * do not care where its siblings are. */
    int spread = proc64_current_spread();
    if (spread && nr == SYS64_EPOLL_WAIT) return 0;
    switch (nr) {
    case SYS64_READ:
        if (!(spread ? lockfree_read_spread(a1, a2, a3, &r)
                     : lockfree_read(a1, a2, a3, &r))) return 0;
        break;
    case SYS64_WRITE: {
        iovec64_t one = { (void*)a2, a3 };
        if (!a3 || !(spread ? lockfree_write_spread(a1, &one, 1, &r)
                            : lockfree_write(a1, &one, 1, &r))) return 0;
        break;
    }
    case SYS64_EPOLL_WAIT:
        if (!lockfree_epoll_wait(args, &r)) return 0;
        break;
    /* The anonymous memory calls (Milestone 107), for a process on one
     * CPU: they change only its own page tables and reservations, which
     * nothing else touches meanwhile but another process's
     * process_vm_readv/writev - and that takes this one's memory-map lock,
     * as these do. A spread process's need TLB shootdowns, which only the
     * kernel lock's holder may start. */
    case SYS64_MMAP: case SYS64_MUNMAP: case SYS64_MPROTECT:
    case SYS64_BRK: case SYS64_MADVISE: {
        proc64_t* me = proc64_current();
        if (spread || !me) return 0;
        if (nr == SYS64_MMAP && !(args->a4 & MAP_ANONYMOUS)) return 0;
        smp64_mm_lock(me);
        switch (nr) {
        case SYS64_MMAP:   r = uspace64_mmap(a1, a2, a3, args->a4); break;
        case SYS64_MUNMAP: r = uspace64_munmap(a1, a2); break;
        case SYS64_BRK:    r = uspace64_brk(a1); break;
        case SYS64_MPROTECT:
            if (a1 & (PAGE64_SIZE - 1)) r = (uint64_t)-22;
            else { uspace64_protect(a1, a2, a3); r = 0; }
            break;
        default:                                    /* madvise */
            if (a1 & (PAGE64_SIZE - 1)) r = (uint64_t)-22;
            else { if (a3 == 4 || a3 == 8) uspace64_discard(a1, a2); r = 0; }
            break;
        }
        smp64_mm_unlock(me);
        break;
    }
    case SYS64_WRITEV:
        if (!a2 || !a3 || a3 > 8 || !user_range_ok(a2, a3 * sizeof(iovec64_t)) ||
            !vmspace64_user_ready(a2, a3 * sizeof(iovec64_t), 0))
            return 0;
        if (!(spread ? lockfree_write_spread(a1, (const iovec64_t*)a2, a3, &r)
                     : lockfree_write(a1, (const iovec64_t*)a2, a3, &r))) return 0;
        break;
    case SYS64_CLOCK_GETTIME: {
        struct { uint64_t sec, nsec; }* ts = (void*)a2;
        if (clock64_kind(a1) == CLOCK64_KIND_NONE) r = (uint64_t)-22;
        else if (!ts || !user_range_ok(a2, 16)) r = (uint64_t)-14;
        else { clock64_read(a1, &ts->sec, &ts->nsec); r = 0; }
        break;
    }
    case SYS64_GETTIMEOFDAY: {
        struct { uint64_t sec, usec; }* tv = (void*)a1;
        if (tv && !user_range_ok(a1, 16)) return 0;
        if (tv) {
            uint64_t sec, ns;
            clock64_realtime(&sec, &ns);
            tv->sec  = sec;
            tv->usec = ns / 1000;
        }
        r = 0;
        break;
    }
    case SYS64_GETPID: r = (uint64_t)proc64_current_pid();  break;
    case SYS64_GETTID: r = (uint64_t)sched64_current() + 1; break;
    case SYS64_GETUID: case SYS64_GETEUID:
    case SYS64_GETGID: case SYS64_GETEGID: r = 0; break;
    case SYS64_RT_SIGPROCMASK: {
        uint64_t set, old;
        int rc;
        if (a2 && !user_range_ok(a2, 8)) { r = (uint64_t)-14; break; }
        if (a3 && !user_range_ok(a3, 8)) { r = (uint64_t)-14; break; }
        if (a2) set = *(const uint64_t*)a2;
        rc = signal64_sigprocmask((int)a1, a2 ? &set : 0, a3 ? &old : 0, args->a4);
        if (rc) { r = (uint64_t)(int64_t)rc; break; }
        if (a3) *(uint64_t*)a3 = old;
        r = 0;
        break;
    }
    default:
        return 0;
    }
    __atomic_fetch_add(&calls_by_nr[nr], 1, __ATOMIC_RELAXED);
    __atomic_fetch_add(&lockfree_hits, 1, __ATOMIC_RELAXED);
    *out = r;
    return 1;
}

uint64_t syscall64_dispatch(syscall64_args_t* args) {
    uint64_t r, nr = args->nr;
    uint64_t* user_rsp_slot = (uint64_t*)args + 16;

    if (smp64_active && lockfree_syscall(args, &r)) {
        if (!signal_waiting()) return r;
        smp64_enter();
        saved_user_rsp = *user_rsp_slot;
        r = delivery_tail(args, r);
        *user_rsp_slot = saved_user_rsp;
        smp64_exit();
        return r;
    }

    smp64_enter();
    /* This thread was ended while it waited for the lock - its process
     * exited on another CPU (Milestone 105). */
    if (smp64_take_dead_pending()) sched64_continue_after_death();
    smp64_mm_hold_current();          /* a spread process's memory map */
    sched64_note_entry();
    saved_user_rsp = *user_rsp_slot;
    r = syscall64_dispatch_locked(args);
    *user_rsp_slot = saved_user_rsp;
    /* A spread process's mappings changed: its other CPUs flush before
     * the lock goes (smp64.c). */
    switch (nr) {
    case SYS64_MMAP: case SYS64_MPROTECT: case SYS64_MUNMAP: case SYS64_BRK:
    case 25: case 28: case 30: case 67:          /* mremap madvise shmat shmdt */
    case SYS64_CLONE: case SYS64_FORK: case 58:
        smp64_mm_dirty();
        break;
    case SYS64_PROCESS_VM_WRITEV: {
        proc64_t* t = proc64_get((int)args->a1);
        if (t && t->spread) smp64_shootdown(t->space.pml4_phys);
        break;
    }
    }

    if (nr == SYS64_EXIT || nr == SYS64_EXIT_GROUP || nr == WIN32_64_EXIT) {
        if (smp64_this() != 0) smp64_ap_idle();
        return r;
    }
    smp64_exit();
    return r;
}

static uint64_t syscall64_dispatch_locked(syscall64_args_t* args) {
    uint64_t r;

    usd_check("before", args);
    r = syscall64_dispatch_inner(args);
    usd_check("after", args);
    return delivery_tail(args, r);
}

static uint64_t delivery_tail(syscall64_args_t* args, uint64_t r) {

    /* Anything kill(2) left for this process, taken on the way out.
     *
     * This is where Linux acts on an asynchronous signal too: not when
     * it is sent, but when the target next crosses back into user mode.
     * Here rather than in the timer interrupt because the default action
     * has to be expressible - ending a process needs close_all_files, a
     * vfork release and a successor to resume, none of which belong in
     * an interrupt handler.
     *
     * What that costs: a process making no syscalls does not notice a
     * signal until it makes one. A process spinning in user code is
     * therefore unkillable here, where Linux would stop it at the next
     * tick. Everything in this system is a Wine process making thousands
     * of calls a second, so the gap is real and never reached - said
     * plainly rather than left for somebody to discover.
     *
     * A process that has already exited is skipped: the dispatch it just
     * came out of may have been its exit, and the frame below would be
     * built from a thread that is gone. */
    {
        int me = proc64_current_pid();
        proc64_t* p = proc64_current();

        /* Two sets are drained here, the thread's before the process's.
         * A signal sent with tgkill(2) names this thread and no other,
         * so it is kept against the task slot; one sent with kill(2)
         * belongs to the process and may be taken by whichever thread
         * gets here first. Linux keeps them apart for the same reason
         * and takes the thread's first. */
        if (me >= 0 && p && !p->exited &&
            (signal64_has_pending_task(sched64_current()) ||
             signal64_has_pending(me))) {
            registers64_t self;

            /* rax = r, so a handler that returns lands after the
             * syscall with the value the syscall produced. The signal
             * interrupted the return, not the call. */
            frame_from_args(args, r, &self);
            deliver_pending(&self);
        }

        /* A call that replaced the mask and is ending with no handler to
         * carry the old one in its frame gives it back here. Then
         * anything the old mask allows and the temporary one did not -
         * none, for every caller there is today, but cheap to be right
         * about. */
        if (me >= 0 && p && !p->exited && signal64_pop_mask() &&
            (signal64_has_pending_task(sched64_current()) ||
             signal64_has_pending(me))) {
            registers64_t self;
            frame_from_args(args, r, &self);
            deliver_pending(&self);
        }
    }

    return r;
}

/* Where each process's modules are, for reading stacks at the deadline.
 *
 * A return address is a number until it is known what was mapped
 * there. A process's file mappings at offset 0 give every ELF and PE
 * module's base, and a page-aligned pread from offset 0 gives the ones
 * Wine reads rather than maps - chrome.dll among them, whose sections
 * the kernel cannot map. A later entry over the same address wins, and
 * execve forgets a process's earlier ones. Kept for every process
 * because the thread a stuck program waits on is often in another one:
 * a browser asking winedevice.exe for the network adapters. */
#define MODS_MAX 8192
static struct { uint64_t va, size; int pid; char path[76]; } mods[MODS_MAX];
static int nmods;

static void mods_forget(int pid) {
    for (int i = 0; i < nmods; i++) if (mods[i].pid == pid) mods[i].pid = -1;
}

static void note_module(const syscall64_args_t* a, uint64_t r) {
    int node;
    uint64_t va;

    if ((int64_t)r < 0 && (int64_t)r > -4096) return;
    if (a->nr == SYS64_MMAP && !(a->a4 & MAP_ANONYMOUS) && a->a6 == 0) {
        int64_t fd = (int64_t)a->a5;
        if (fd < 3 || fd >= FD_MAX || !fds[fd].used ||
            fds[fd].kind != FD64_FILE) return;
        node = fds[fd].node;
        va = r;
    } else if (a->nr == SYS64_PREAD64 && a->a4 == 0 && r >= 64 &&
               !(a->a2 & (PAGE64_SIZE - 1))) {
        if (a->a1 < 3 || a->a1 >= FD_MAX || !fds[a->a1].used) return;
        node = fds[a->a1].node;
        va = a->a2;
    } else {
        return;
    }
    if (nmods >= MODS_MAX) {
        /* Full: squeeze out what execve and exit have orphaned. */
        int j = 0;
        for (int i = 0; i < nmods; i++)
            if (mods[i].pid >= 0 && proc64_get(mods[i].pid)) mods[j++] = mods[i];
        nmods = j;
        if (nmods >= MODS_MAX) return;
    }
    mods[nmods].va   = va;
    mods[nmods].size = ramfs64_size(node);
    mods[nmods].pid  = proc64_current_pid();
    if (ramfs64_path(node, mods[nmods].path, sizeof(mods[nmods].path)) < 0)
        mods[nmods].path[0] = 0;
    nmods++;
}

static int module_of(int pid, uint64_t v) {
    for (int i = nmods - 1; i >= 0; i--)
        if (mods[i].pid == pid && v >= mods[i].va && v < mods[i].va + mods[i].size)
            return i;
    return -1;
}

static int peek_u64(vmspace64_t* vs, uint64_t va, uint64_t* out) {
    uint64_t f;
    if (va & 7) return 0;
    f = vmspace64_user_frame(vs, va, 0);
    if (!f) return 0;
    *out = *(const uint64_t*)((const uint8_t*)phys64_to_virt(f) +
                             (va & (PAGE64_SIZE - 1)));
    return 1;
}

/* Every thread of one process, with its Wine syscall frame - the
 * Windows-side return address and stack of the call it is in - and the
 * values above each stack pointer that land in one of its modules. Then
 * the modules those were in, so the numbers can be read. */
static void report_stacks_of(int which) {
    static uint8_t used_mod[MODS_MAX];

    for (int i = 0; i < nmods; i++) used_mod[i] = 0;
    for (int t = 0; t < SCHED64_MAX_TASKS; t++) {
        int pid, hits;
        uint64_t wait, gs, rsp, fp = 0, rip = 0, ursp = 0, id = 0;
        vmspace64_t vs;

        if (!sched64_task_peek(t, &pid, &wait, &gs, &rsp, &vs)) continue;
        if (pid != which) continue;
        serial64_puts("NOVARIS64: [stack] slot ");
        serial64_putdec((uint64_t)t);
        serial64_puts(" pid ");
        serial64_putdec((uint64_t)pid);
        serial64_puts(" on ");
        serial64_puthex(wait);
        serial64_puts(" teb ");
        serial64_puthex(gs);
        if (gs && peek_u64(&vs, gs + 0x378, &fp) && fp &&
            peek_u64(&vs, fp + 0x70, &rip) && peek_u64(&vs, fp + 0x88, &ursp)) {
            int m = module_of(pid, rip);
            peek_u64(&vs, fp + 0xb0, &id);
            serial64_puts(" syscall ");
            serial64_puthex(id & 0xffffffffu);
            serial64_puts(" from ");
            serial64_puthex(rip);
            if (m >= 0) used_mod[m] = 1;
        }
        serial64_putc('\n');
        /* The Windows stack above the call, then the Unix one. */
        for (int pass = 0; pass < 2; pass++) {
            uint64_t base = pass ? rsp : ursp;
            hits = 0;
            if (!base) continue;
            for (uint64_t a = base & ~7ULL;
                 a < (base & ~7ULL) + 0x4000 && hits < 32; a += 8) {
                uint64_t v;
                int m;
                if (!peek_u64(&vs, a, &v)) break;
                m = module_of(pid, v);
                if (m < 0) continue;
                used_mod[m] = 1;
                serial64_puts(pass ? "NOVARIS64: [stack]   u " :
                                     "NOVARIS64: [stack]   w ");
                serial64_puthex(v);
                serial64_putc('\n');
                hits++;
            }
        }
    }
    for (int i = 0; i < nmods; i++) {
        if (!used_mod[i]) continue;
        serial64_puts("NOVARIS64: [stack] pid ");
        serial64_putdec((uint64_t)which);
        serial64_puts(" m ");
        serial64_puthex(mods[i].va);
        serial64_putc(' ');
        serial64_puts(mods[i].path);
        serial64_putc('\n');
    }
}

/* The leader, and every other process with a thread asleep in futex -
 * the waits a server round trip cannot explain. */
void syscall64_report_leader_stacks(void) {
    static uint8_t done[PROC64_MAX];

    for (int i = 0; i < PROC64_MAX; i++) done[i] = 0;
    if (report_pid >= 0) {
        report_stacks_of(report_pid);
        if (proc64_slot_of(report_pid) >= 0) done[proc64_slot_of(report_pid)] = 1;
    }
    for (int t = 0; t < SCHED64_MAX_TASKS; t++) {
        uint64_t key = sched64_blocked_on(t);
        int pid = sched64_blocked_pid(t), slot;
        if (!key || key >= 0x1000000000000000ULL) continue;
        slot = proc64_slot_of(pid);
        if (slot < 0 || done[slot]) continue;
        done[slot] = 1;
        report_stacks_of(pid);
    }
}

/* One process traced, by name, while a measured run is going: what
 * winedevice.exe did with the requests a stuck program sent it is a few
 * hundred calls, and the whole machine's trace buries them under the
 * program's own hundreds of thousands. Build with
 * -DTRACE64_COMM='"winedevice.exe"'. */
static int trace_this_process(void) {
#ifdef TRACE64_COMM
    proc64_t* p = proc64_current();
    return leader_pid >= 0 && p && kstrcmp(p->comm, TRACE64_COMM) == 0;
#else
    return 0;
#endif
}

static uint64_t syscall64_dispatch_inner(syscall64_args_t* args) {
    uint64_t r;

#ifdef CHROME64_STALL_SECS
    /* An experiment's shortcut (make chrome-net): a run whose connection
     * has carried nothing for this long is stuck, so end it now - the
     * deadline report below then runs at once rather than at the end of
     * the budget. Checked once a second, not on every call. */
    {
        static uint64_t next_check;
        uint64_t now = clock64_ticks();
        if (CHROME64_STALL_SECS && run_deadline && now >= next_check) {
            next_check = now + CLOCK64_HZ;
            if (inet64_stalled((uint64_t)CHROME64_STALL_SECS * CLOCK64_HZ))
                run_deadline = 1;
        }
    }
#endif

    /* On the bootstrap CPU only: the way out goes back to kernel_main, on
     * that CPU's stack. Another CPU's next call there finds it. */
    if (run_deadline && clock64_ticks() > run_deadline && smp64_this() == 0) {
        run_expired = 1;
        run_deadline = 0;
        serial64_puts("\nNOVARIS64: *** the run reached its time limit\n");
        /* The one instant the whole system is known to be stuck, which
         * is the only time this graph means anything. */
        sched64_dump_blocked();
        run_ends_here();                     /* never returns */
    }

    if (!trace && !trace_this_process()) {
        r = dispatch(args);
        note_module(args, r);
        return r;
    }

    /* A call that is being restarted is not a new call, and printing it
     * again says nothing that the first line did not. It matters here
     * rather than being tidiness: the wineserver's idle loop is a poll
     * with a thirty-second timeout, and a timeout is reached by leaving
     * and coming back - thousands of times. Traced, one idle server
     * produced a hundred megabytes of log saying the same thing.
     *
     * The first entry is traced, and the line is finished by whatever
     * the call eventually returns, so a restarted call still reads as
     * one call with one answer. */
    if (wait_started() && args->nr == wait_call[wait_slot()])
        return dispatch(args);

    /* Which process is asking.
     *
     * Without it a trace of a Wine prefix is four programs' syscalls
     * interleaved on one line-oriented log, and the question that
     * matters - which of them stopped making progress - cannot be asked
     * of it at all. wineboot spawns the wineserver and a rundll32 per
     * wine.inf section, and "the last thing in the log is a poll loop"
     * describes both a healthy idle server and a wedged client. */
    serial64_puts("NOVARIS64: [call pid ");
    serial64_putdec((uint64_t)proc64_current_pid());
    serial64_puts("] ");
    serial64_putdec(args->nr);

    /* Path-taking calls print their path. Without this a trace of a
     * dynamic loader is a wall of pointers, and the whole question -
     * which file could it not find - is the one thing it does not
     * answer. The argument holding the path differs per call. */
    if (args->nr == SYS64_OPEN || args->nr == SYS64_ACCESS ||
        args->nr == SYS64_STAT || args->nr == SYS64_UNLINK ||
        args->nr == SYS64_LSTAT || args->nr == SYS64_CHDIR ||
        args->nr == SYS64_MKDIR || args->nr == SYS64_RMDIR ||
        args->nr == SYS64_READLINK || args->nr == SYS64_EXECVE) {
        serial64_puts(" \"");
        serial64_puts((const char*)args->a1);
        serial64_puts("\"");
    } else if (args->nr == SYS64_OPENAT || args->nr == SYS64_NEWFSTATAT ||
               args->nr == SYS64_READLINKAT || args->nr == SYS64_UNLINKAT ||
               args->nr == SYS64_MKDIRAT) {
        serial64_puts(" \"");
        serial64_puts((const char*)args->a2);
        serial64_puts("\"");
    }

    /* And execve prints its arguments, not just its path.
     *
     * Every Wine process on this machine execs the same file - the
     * loader, /usr/bin/wine - so the path answers nothing about which
     * program a pid is. The Windows program is argv[1] and what it was
     * asked to do is the rest, which is the difference between "pid 5
     * is a Wine process" and "pid 5 is rundll32 running wine.inf's
     * DefaultInstall section". Four arguments is enough for that and
     * short enough not to bury the line. */
    if (args->nr == SYS64_EXECVE && args->a2) {
        const char* const* av = (const char* const*)args->a2;
        for (int i = 0; i < 4 && av[i]; i++) {
            serial64_puts(i ? " " : " [");
            serial64_puts(av[i]);
        }
        if (av[0]) serial64_puts("]");
    }

    serial64_puts("(");
    serial64_puthex(args->a1);
    serial64_puts(", ");
    serial64_puthex(args->a2);
    serial64_puts(", ");
    serial64_puthex(args->a3);
    /* mmap's interesting arguments are the ones past the third: whether
     * it is anonymous, which file, and at what offset. A trace of a
     * loader without them cannot be compared to what the ELF says. */
    if (args->nr == SYS64_MMAP) {
        serial64_puts(" flags=");
        serial64_puthex(args->a4);
        serial64_puts(" fd=");
        serial64_putdec(args->a5);
        serial64_puts(" off=");
        serial64_puthex(args->a6);
    }

    serial64_puts(")");
    r = dispatch(args);
    serial64_puts(" = ");
    serial64_puthex(r);
    serial64_putc('\n');
    return r;
}

/* Called from syscall64_entry with a pointer to the pushed arguments. */
/* execve(2).
 *
 * The hard part is that there is no going back. Once the old address
 * space is gone the caller's stack, code and arguments are gone with
 * it - including the strings execve was passed - so everything needed
 * from the old process is copied out first, and the new space is built
 * before the old one is discarded. A failure after that point cannot
 * return an error to a caller that no longer exists.
 */
/* How much of an argument list execve will carry.
 *
 * It was 8 entries of 128 bytes, and it truncated silently, which is
 * the combination that cost Milestone 81 its five minutes.
 *
 * Wine's loader re-execs itself to pick the right loader for the target
 * machine, and it stops the recursion by telling the next image not to
 * do it again:
 *
 *     static char noexec[] = "WINELOADERNOEXEC=1";
 *     putenv( noexec );
 *     ... preloader_exec( argv );
 *
 * putenv appends. The layer supplies six variables - HOME, USER,
 * WINEPREFIX, WINEDEBUG, WINEDLLPATH, WINEBOOTSTRAPMODE - and Wine adds
 * three of its own: WINELOADERNOEXEC, WINEPRELOADRESERVE and
 * WINESERVERSOCKET. Nine, against a ceiling of eight, and the one that
 * fell off the end was the guard. The child re-execed, was told nothing,
 * re-execed again, and after eight rounds of that gave up with 127 -
 * while wineboot sat waiting for it.
 *
 * 128 entries because a real environment is that size: the same
 * wineboot run on Linux carries 140 variables through execve, and a
 * ceiling below what the host does is a ceiling this kernel will meet
 * again. 512 bytes an entry for the same reason - PROC64_PATH_MAX is
 * 1024, and an argument naming a path was being cut at 128.
 *
 * It costs 128KB of bss, in two static stores, and it is not silent any
 * more: over either limit is -E2BIG, which is what Linux says. */
#define EXECVE_MAX_ARGS 128
#define EXECVE_ARG_MAX  512

/* Is a user pointer safe to read or write for `len` bytes?
 *
 * The kernel reaches into user memory all over this file, and until now
 * it did so on trust. That is survivable while every caller is a test
 * program the same tree wrote, and it stops being survivable the moment
 * a real one passes a value it got from somewhere else: Wine handed
 * nanosleep -38 - an -ENOSYS return used as a struct timespec * - and
 * the read of req->tv_sec faulted in ring 0 and halted the machine.
 * Linux answers -EFAULT and stays up.
 *
 * A page-table walk rather than a range check, because the address is
 * only meaningful in the current space and that is what is mapped. */
static int user_range_ok(uint64_t addr, uint64_t len) {
    uint64_t p, phys;

    if (!addr || !len) return 0;
    /* Nothing user-space owns lives at or above the kernel half, and a
     * sign-extended small negative - which is what a stray errno looks
     * like as a pointer - lands there. */
    if (addr >= 0x0000800000000000ULL) return 0;
    if (addr + len < addr) return 0;                   /* wrapped */
    /* A page not there yet may be anonymous memory never touched: back
     * it now, so the caller can use the range as it stands. */
    (void)pmm64_take_user_oom();
    for (p = addr & ~0xFFFULL; p < addr + len; p += 0x1000)
        if (paging64_translate(p, &phys) != 0 && !uspace64_fault(p, 0)) {
            /* Not a bad pointer: no memory to put behind a good one.
             * Linux's answer is the OOM killer, not an EFAULT the
             * caller would retry. */
            if (pmm64_take_user_oom()) syscall64_oom_kill(addr);
            return 0;
        }
    return 1;
}

/* How much an address-space teardown actually gave back.
 *
 * Three separate leaks have been fixed here and the run still reaches
 * zero free frames, so the question is no longer "is something
 * leaking" but "is the reclaim doing anything". A teardown that returns
 * a handful of frames is a teardown that is not working; one that
 * returns thousands while memory still runs out means the memory is
 * held somewhere these paths never touch. The two answers point in
 * opposite directions and cannot be told apart from an out-of-memory
 * count. */
static void reclaim_report(const char* why, uint64_t before) {
    uint64_t after = pmm64_free_frames();
    serial64_puts("NOVARIS64: [reclaim ");
    serial64_puts(why);
    serial64_puts("] pid ");
    serial64_putdec((uint64_t)proc64_current_pid());
    serial64_puts(" gave back ");
    serial64_putdec(after > before ? after - before : 0);
    serial64_puts(" frames, free=");
    serial64_putdec(after);
    serial64_putc('\n');
}

static uint64_t do_execve(const char* path, const char* const* argv,
                          const char* const* envp,
                          const syscall64_args_t* args) {
    /* Copied into the kernel while the old space still exists. */
    static char  kpath[PROC64_PATH_MAX];
    static char  kargv_store[EXECVE_MAX_ARGS][EXECVE_ARG_MAX];
    static char  kenvp_store[EXECVE_MAX_ARGS][EXECVE_ARG_MAX];
    static const char* kargv[EXECVE_MAX_ARGS + 1];
    static const char* kenvp[EXECVE_MAX_ARGS + 1];
    const uint64_t STACK_TOP   = 0x00007FFFFFFF0000ULL;
    const uint64_t STACK_PAGES = 64;
    const uint64_t EXE_BIAS    = 0x0000555555554000ULL;
    const uint64_t INTERP_BASE = 0x00007FFFF7000000ULL;
    static char  kinterp[PROC64_PATH_MAX];
    const void* image;
    uint64_t len, rsp;
    uint64_t exe_bias = 0, interp_base = 0;
    vmspace64_t fresh, old_space;
    elf64_info_t info, interp;
    registers64_t entry;
    proc64_t* p = proc64_current();
    int nargv = 0, nenvp = 0;

    if (!p) return (uint64_t)-1;
    (void)args;

    /* Made absolute against the working directory here, so that
     * execve("./configure") works and so that /proc/self/exe answers
     * with a path that still means something after a chdir. */
    if (abs_path(path, kpath) != 0) return (uint64_t)-2;
    /* Counted before copying, and refused rather than trimmed. A list
     * that does not fit is -E2BIG on Linux; quietly delivering a
     * shorter one is how a loop guard goes missing. */
    for (; argv && argv[nargv]; nargv++) {
        if (nargv >= EXECVE_MAX_ARGS) return (uint64_t)-7;      /* -E2BIG */
        if (kstrlen(argv[nargv]) >= EXECVE_ARG_MAX) return (uint64_t)-7;
        kstrlcpy(kargv_store[nargv], argv[nargv], sizeof(kargv_store[0]));
        kargv[nargv] = kargv_store[nargv];
    }
    kargv[nargv] = 0;
    for (; envp && envp[nenvp]; nenvp++) {
        if (nenvp >= EXECVE_MAX_ARGS) return (uint64_t)-7;      /* -E2BIG */
        if (kstrlen(envp[nenvp]) >= EXECVE_ARG_MAX) return (uint64_t)-7;
        kstrlcpy(kenvp_store[nenvp], envp[nenvp], sizeof(kenvp_store[0]));
        kenvp[nenvp] = kenvp_store[nenvp];
    }
    kenvp[nenvp] = 0;

    /* The path is looked up before anything is torn down, so a missing
     * program is an ordinary -ENOENT rather than a dead process. From
     * the filesystem rather than the initrd, so a program that was
     * written at run time is as executable as one that shipped. */
    {
        int node = ramfs64_lookup(kpath);
        if (node < 0) return (uint64_t)-2;             /* -ENOENT */
        image = ramfs64_data(node);
        len   = ramfs64_size(node);
        if (!image || !len) return (uint64_t)-8;       /* -ENOEXEC */
    }

    if (!vmspace64_create(&fresh)) return (uint64_t)-12;

    /* A dynamically linked program cannot simply be loaded and jumped
     * into (Milestone 71).
     *
     * Everything execve had run until now was static, so entering at
     * e_entry was right. A PIE that names an interpreter asks to be
     * placed somewhere and expects ld.so to be mapped alongside it and
     * entered *instead*; jumping to its own e_entry lands in relocated
     * nonsense. What that looks like is a fault at a single-digit RIP,
     * and it is exactly where Wine's loader died - it re-execs itself
     * as /usr/bin/wine, which is a PIE.
     *
     * e_type is read from the header rather than from a load, because
     * the bias has to be chosen before the load rather than after it.
     * ET_DYN is 3. */
    {
        uint16_t e_type = (uint16_t)((const uint8_t*)image)[16]
                        | (uint16_t)(((const uint8_t*)image)[17] << 8);
        exe_bias = (e_type == 3) ? EXE_BIAS : 0;
    }

    if (elf64_load_at(image, len, &fresh, exe_bias, &info) != ELF64_OK) {
        vmspace64_destroy(&fresh);
        return (uint64_t)-8;                           /* -ENOEXEC */
    }

    if (info.has_interp) {
        const void* iimage;
        uint64_t ilen;
        int inode;

        if (!elf64_interp(image, len, kinterp, sizeof(kinterp))) {
            vmspace64_destroy(&fresh);
            return (uint64_t)-8;
        }
        inode = ramfs64_lookup(kinterp);
        if (inode < 0) {
            /* The interpreter is a file like any other, and a missing
             * one is -ENOENT against the *program*, which is what
             * Linux reports too. */
            vmspace64_destroy(&fresh);
            return (uint64_t)-2;
        }
        iimage = ramfs64_data(inode);
        ilen   = ramfs64_size(inode);
        if (!iimage || !ilen ||
            elf64_load_at(iimage, ilen, &fresh, INTERP_BASE, &interp)
                != ELF64_OK) {
            vmspace64_destroy(&fresh);
            return (uint64_t)-8;
        }
        interp_base = INTERP_BASE;
    }

    for (uint64_t i = 0; i < STACK_PAGES; i++) {
        uint64_t f = pmm64_alloc_frame();
        if (!f || vmspace64_map(&fresh, STACK_TOP - (i + 1) * PAGE64_SIZE,
                                f, PAGE64_PRESENT | PAGE64_WRITE |
                                PAGE64_USER) != PAGING64_OK) {
            vmspace64_destroy(&fresh);
            return (uint64_t)-12;
        }
    }

    /* Past this line the old process is being replaced, and there is
     * nothing left to return an error to. */
    /* A caught signal goes back to its default here, and an ignored one
     * stays ignored. The new image has never seen the old program's
     * handler addresses, so entering one lands wherever the new image
     * happens to put that address - and a process that installed no
     * handler of its own must get the default action rather than
     * somebody else's. */
    signal64_exec();
    /* A new image starts with no TLS descriptors (Milestone 114). */
    sched64_copy_tls(sched64_current(), -1);
    gdt64_load_tls(0);

    /* Close-on-exec, which nothing was doing.
     *
     * Every path that opens a descriptor records FD_CLOEXEC - open(2),
     * fcntl, dup3, even one arriving over SCM_RIGHTS with
     * MSG_CMSG_CLOEXEC - and no path ever acted on it. So exec handed on
     * the whole table, and a descriptor a program had explicitly marked
     * "not for my children" went to every one of them.
     *
     * Wine marks its wineserver socket close-on-exec, and that is what
     * makes a process's death visible: the server notices a client is
     * gone by seeing end of file on that socket, and end of file needs
     * the last writer to let go. Measured at wineboot's exit, its
     * sockets still had six writers - the services.exe, explorer and
     * rundll32 it had exec'd, each holding a copy it should never have
     * been given. So the server never learned wineboot had died, never
     * signalled the parent waiting on its process handle, and a prefix
     * run that actually finished at 87% of its budget sat there until
     * the deadline and then reported that wineboot never exited.
     *
     * Closed here, past the point of no return: a failure before this
     * still has to return to a caller that owns them. */
    for (int fd = 0; fd < FD_MAX; fd++)
        if (fds[fd].used && fds[fd].cloexec) fd_release(fd);

    old_space = p->space;
    p->space = fresh;
    proc64_set_current(p->pid);

    /* A parent suspended in vfork is waiting for exactly this moment -
     * not for the child to exit. The child has stopped standing on
     * anything the parent owns, so the parent may run again, and a
     * posix_spawn that waited for its child to *finish* would be a
     * fork/exec/wait rather than a spawn: wineboot starts the wineserver
     * and then talks to it. */
    vfork_release(p);
    p->brk_base = p->brk_current = info.brk_start;
    p->mmap_next = USPACE64_MMAP_BASE;
    p->nresv = 0;
    {
        int t = sched64_current();
        if (t >= 0 && t < SCHED64_MAX_TASKS) clear_child_tid[t] = 0;
    }
    kstrlcpy(p->exe_path, kpath, PROC64_PATH_MAX);

    /* In a run of several processes, what each one became: its command
     * line, which for a Wine process names the Windows program and, for
     * Chromium, the --type= of the child. Paired with the [exit] line
     * below, it says which child of a program went away, and how. */
    mods_forget(proc64_current_pid());

    if (leader_pid >= 0) {
        int total = 0;
        serial64_puts("NOVARIS64: [exec] pid ");
        serial64_putdec((uint64_t)proc64_current_pid());
        serial64_puts(":");
        for (int i = 0; kargv[i] && total < 300; i++) {
            serial64_putc(' ');
            for (const char* c = kargv[i]; *c && total < 300; c++, total++)
                serial64_putc(*c);
        }
        serial64_putc('\n');
    }

    /* And the name, which execve resets to the new program's basename.
     * Measured on the host: a process that called PR_SET_NAME and then
     * exec'd reads back the name of what it became, not what it chose.
     * The old name belonged to the old image. */
    {
        const char* base = kpath;
        for (const char* c = kpath; *c; c++)
            if (*c == '/') base = c + 1;
        kstrlcpy(p->comm, base, sizeof(p->comm));
        if (kstrcmp(p->comm, "wineserver") == 0) srv_pid = proc64_current_pid();
    }

    /* The exe's own info either way - AT_PHDR and friends describe the
     * program, not the interpreter - plus where ld.so was put, which is
     * AT_BASE and how it finds itself. */
    rsp = uspace64_build_stack(&fresh, STACK_TOP, STACK_PAGES,
                               kargv, &info, interp_base, kenvp);

    for (uint64_t i = 0; i < sizeof(entry) / 8; i++)
        ((uint64_t*)&entry)[i] = 0;
    /* Into the interpreter when there is one: ld.so relocates the
     * program and calls its entry point itself. */
    entry.rip    = interp_base ? interp.entry : info.entry;
    entry.rsp    = rsp;
    entry.cs     = USER_CS;
    entry.ss     = USER_DS;
    entry.rflags = 0x202;

    sched64_set_current_space(&fresh);
    execs++;
    vmspace64_switch(&fresh);
    /* The image that was replaced.
     *
     * execve builds the new space, points the process at it and jumps
     * in; nothing ever gave the old one back. That is a whole address
     * space per exec, and Wine execs constantly - the loader re-execs
     * itself to pick the loader for the target machine, the wineserver
     * is exec'd, and every process a prefix run starts is a fork
     * followed by one of these.
     *
     * After the switch, for the reason vmspace64_destroy refuses to do
     * it any other way: the old tables cannot be walked while they are
     * the tables being used to walk. And behind the same question the
     * exit path asks, because a vfork child stands in its parent's
     * space until exactly this moment - the parent's task still names
     * it, so sched64_space_in_use says so and the space survives. */
    if (!sched64_space_in_use(old_space.pml4_phys)) {
        uint64_t before = pmm64_free_frames();
        vmspace64_destroy(&old_space);
        reclaim_report("exec", before);
    }

    /* Where the process runs from now on (smp64_pick_cpu_for): with a
     * fresh address space and one thread there is nothing tying it to
     * this CPU, and this is the moment Wine's launchers become the
     * programs they launch. */
    /* Not the run's leader: its exit returns to kernel_main, whose stack
     * is the bootstrap CPU's. */
    if (proc64_current_pid() != leader_pid) {
        int cpu = smp64_pick_cpu_for(proc64_current_pid());
        if (cpu >= 0 && cpu != smp64_this()) {
            registers64_t next;
            vmspace64_t next_space;
            uint64_t next_fs;
            int m = sched64_migrate_current(&entry, cpu, &next, &next_space, &next_fs);
            if (m > 0) {
                vmspace64_switch(&next_space);
                write_msr(0xC0000100u, next_fs);
                sched64_resume(&next);                 /* never returns */
            }
            if (m < 0 && smp64_this() != 0) smp64_ap_idle();
        }
    }
    sched64_resume(&entry);                            /* never returns */
    return 0;
}

static uint64_t dispatch_body(syscall64_args_t* args);

/* What each syscall number costs the kernel in TSC cycles, beside how
 * often it is made - printed with the counts by syscall64_report_calls().
 *
 * Counted around the dispatch because nothing else can see it: syscall
 * enters with interrupts masked, so a timer tick during kernel work is
 * delivered on the way back to ring 3 and charged to the program. A call
 * that parks its task switches away inside and does not come back
 * through here; what it spent before parking goes uncounted, which is
 * small, and the time it then waits is not the kernel's anyway. */
static uint64_t cycles_by_nr[512];
/* The same, for the wineserver alone: the process whose kernel work holds
 * the kernel lock longest (Milestone 104). */
static uint64_t srv_calls[512], srv_cycles[512];
static uint64_t rw_locked[2][10], rw_cycles[2][10];
static uint64_t calls_reset_tsc;
static uint64_t faults_at_reset[3];

void kmain64_fault_stats(uint64_t* faults, uint64_t* cow, uint64_t* segv);
void kmain64_segv_reset(void);
void kmain64_segv_report(void);

/* mmap is several different operations behind one number, and they do
 * not cost the same: a PROT_NONE reservation maps the shared zero page,
 * an anonymous mapping allocates and zeroes every page up front, and a
 * private file mapping at an offset copies the file in. So its cycles
 * are split by which of them a call was, along with how many pages it
 * asked for - which is what each of them scales with. */
enum { MAPK_RESERVE, MAPK_ANON, MAPK_DEVICE, MAPK_SHARED, MAPK_FILE_COW,
       MAPK_FILE_COPY, MAPK_UNMAP, MAPK_N };
static const char* const mapk_name[MAPK_N] = {
    "reserve", "anon", "device", "shared", "file-cow", "file-copy", "munmap"
};
static int mmap_kind;
static uint64_t mapk_cycles[MAPK_N], mapk_calls[MAPK_N], mapk_pages[MAPK_N];

extern volatile uint64_t pf_cycles_total, pf_count_total;
extern volatile uint64_t sched64_idle_cycles;

static inline uint64_t tsc64(void) {
    uint32_t lo, hi;
    __asm__ __volatile__("rdtsc" : "=a"(lo), "=d"(hi));
    return ((uint64_t)hi << 32) | lo;
}

static uint64_t dispatch(syscall64_args_t* args) {
    uint64_t nr = args->nr;
    uint64_t t0 = tsc64();
    uint64_t r;
#ifdef CHROME64_STALL_SECS
    /* For make chrome-net: every call on a TCP socket to another machine,
     * by whom and with what result, for the first few hundred. A call
     * that parks is not seen returning; the next one is. */
    int watched = fd_is_inet(args->a1) && inet64_watched(fds[args->a1].sock);
#endif
    mmap_kind = -1;
    r = dispatch_body(args);
#ifdef CHROME64_STALL_SECS
    if (watched) {
        static int lines;
        if (lines++ < 400) {
            serial64_puts("NOVARIS64: [inet-call] pid ");
            serial64_putdec((uint64_t)proc64_current_pid());
            serial64_puts(" nr ");
            serial64_putdec(nr);
            serial64_puts(" fd ");
            serial64_putdec(args->a1);
            serial64_puts(" a2 ");
            serial64_puthex(args->a2);
            serial64_puts(" a3 ");
            serial64_puthex(args->a3);
            serial64_puts(" -> ");
            serial64_puthex(r);
            serial64_putc('\n');
        }
    }
#endif
    if (nr == SYS64_WRITE || nr == SYS64_READ) {
        /* Which kinds of descriptor still read and write under the lock
         * (Milestone 107): [rw] in the report. */
        int k = 7;
        uint64_t fd = args->a1;
        if (fd < FD_MAX && fds[fd].used) {
            k = fds[fd].kind;
            if (k == FD64_FILE && ramfs64_device(fds[fd].node) == RAMFS64_DEV_CON) k = 8;
            if ((k == FD64_PIPE || k == FD64_SOCKET) && fds[fd].rx < 0 && fds[fd].tx < 0) k = 9;
        }
        if (k > 9) k = 9;
        rw_locked[nr == SYS64_WRITE][k]++;
        rw_cycles[nr == SYS64_WRITE][k] += tsc64() - t0;
    }
    if (nr < 512) {
        uint64_t dt = tsc64() - t0;
        cycles_by_nr[nr] += dt;
        proc64_t* sp = proc64_current();
        if (sp && sp->comm[0] == 'w' && sp->comm[4] == 's' &&
            kstrcmp(sp->comm, "wineserver") == 0) {
            srv_calls[nr]++;
            srv_cycles[nr] += dt;
        }
    }
    if ((nr == SYS64_MMAP || nr == SYS64_MUNMAP) && mmap_kind >= 0) {
        int k = nr == SYS64_MUNMAP ? MAPK_UNMAP : mmap_kind;
        mapk_cycles[k] += tsc64() - t0;
        mapk_calls[k]++;
        mapk_pages[k] += (args->a2 + PAGE64_SIZE - 1) / PAGE64_SIZE;
    }
    return r;
}

/* poll(2)'s body, shared with ppoll(2): checks the descriptors, and if
 * none is ready parks the caller until something might have changed or
 * `timeout` milliseconds have gone - negative for no limit, 0 for not at
 * all. A parked call is re-issued from the start when it wakes, so this
 * is re-entered with the same arguments and finds its deadline in the
 * wait bookkeeping. */
struct pollfd64 { int fd; short events; short revents; };

/* The descriptor table looked up once for the whole poll, not once per
 * field per descriptor: a wineserver polls a few hundred at a time, and
 * each `fds[...]` is a proc64_current(). Same test as fd_is_stream. */
static proc64_fd_t* current_fd_table(void) { return &fds[0]; }
#undef fds
#define fds poll_fds
#define fd_is_stream(f) \
    (fds[f].kind == FD64_PIPE || \
     ((fds[f].kind == FD64_SOCKET || fds[f].kind == FD64_INET) && \
      (fds[f].rx >= 0 || fds[f].tx >= 0)))

/* The network pumped for a poll that has an AF_INET descriptor in it, at
 * most once a clock tick. The timer pumps it every tick anyway; the
 * wineserver, which holds a descriptor for every socket Chromium opens,
 * was pumping it again on every wait - NIC registers, TCP timers and all
 * - and that was most of what its waits cost under the kernel lock. */
static uint64_t net_pumps, net_pumps_skipped, net_pump_cycles;

static void poll_pump_net(void) {
    static uint64_t last_tick = ~0ULL;
    uint64_t now = clock64_ticks(), t0;
    if (now == last_tick) { net_pumps_skipped++; return; }
    last_tick = now;
    t0 = tsc64();
    inet64_poll();
    net_pump_cycles += tsc64() - t0;
    net_pumps++;
}

/* How ready one descriptor is, as poll(2) bits: poll's question, and
 * epoll's (epoll64.c). `polled_net` is whether the network has been
 * pumped yet in this call - once is enough. */
static short poll_one(proc64_fd_t* poll_fds, int fd, short want, int* polled_net) {
    short got = 0;
    if (fd < 0 || fd >= FD_MAX || !fds[fd].used) return POLL64_NVAL;

    if (fds[fd].kind == FD64_INET) {
        int s = fds[fd].sock;
        /* The stack was polled once for this whole call, above:
         * once per inet descriptor cost the wineserver, which polls
         * a copy of every socket its clients hold, most of a poll. */
        if (!*polled_net) { poll_pump_net(); *polled_net = 1; }
        inet_fd_attach(fd);
        if (inet64_type(s) == INET64_DGRAM) {
            if (inet64_dgram_ready(s)) got |= POLL64_IN;
            got |= POLL64_OUT;
        } else if (inet64_is_listening(s)) {
            if (inet64_accept_ready(s)) got |= POLL64_IN;
        } else if (fd_is_stream(fd)) {
            int rx = fds[fd].rx, tx = fds[fd].tx;
            if (rx >= 0 && (pipe64_available(rx) > 0 ||
                            pipe64_writers(rx) == 0)) got |= POLL64_IN;
            if (tx >= 0 && pipe64_space(tx) > 0)      got |= POLL64_OUT;
            if (tx >= 0 && pipe64_readers(tx) == 0)   got |= POLL64_HUP;
        } else if (!inet64_connecting(s)) {
            /* Never connected, or a connect that failed: Linux says
             * writable and hung up, and an error if there is one. */
            got |= POLL64_OUT | POLL64_HUP | 0x008;     /* POLLERR */
        }
        inet64_note_poll(s, proc64_current_pid(), (want & POLL64_OUT) != 0,
                         (want & got & POLL64_OUT) != 0);
    } else if (fds[fd].kind == FD64_EVENTFD) {
        int id = fds[fd].sock;
        if (id >= 0 && id < EVENTFD_MAX && efds[id].refs > 0) {
            if (efds[id].count) got |= POLL64_IN;
            if (efds[id].count < EVENTFD_TOP) got |= POLL64_OUT;
        }
    } else if (fds[fd].kind == FD64_SIGNALFD) {
        /* Readable while a signal it reports is pending for the
         * poller; never writable. */
        if (signal64_pending_in_set(fds[fd].sigmask)) got |= POLL64_IN;
    } else if (fds[fd].kind == FD64_NETLINK) {
        /* Readable while a reply is waiting; a request can always
         * be sent. */
        if (fds[fd].pos & NL_PENDING) got |= POLL64_IN;
        got |= POLL64_OUT;
    } else if (fds[fd].kind == FD64_SOCKET && fds[fd].sock >= 0 &&
        sock64_state(fds[fd].sock) == SOCK64_LISTENING) {
        /* A listening socket is readable when somebody is
         * waiting to be accepted. That is the event the whole
         * server loop turns on. */
        if (sock64_pending(fds[fd].sock)) got |= POLL64_IN;
    } else if (fd_is_stream(fd)) {
        int rx = fds[fd].rx, tx = fds[fd].tx;
        if (rx >= 0 && (pipe64_available(rx) > 0 ||
                        pipe64_writers(rx) == 0)) got |= POLL64_IN;
        if (tx >= 0 && pipe64_space(tx) > 0)      got |= POLL64_OUT;
        if (tx >= 0 && pipe64_readers(tx) == 0)   got |= POLL64_HUP;
    } else if (fds[fd].node >= 0 && ramfs64_device(fds[fd].node) == RAMFS64_DEV_WM) {
        /* /dev/wm is readable while its process has input waiting: the
         * wineserver polls it as a thread's queue descriptor, and "always
         * ready" would wake that thread forever. */
        got |= POLL64_OUT;
        if (fds[fd].pos && wmdev64_readable((int)fds[fd].pos - 1)) got |= POLL64_IN;
    } else {
        /* A file is always ready, which is what Linux says too. */
        got |= POLL64_IN | POLL64_OUT;
    }

    return got;
}

static uint64_t do_poll(const syscall64_args_t* args, uint64_t nr,
                        struct pollfd64* pfds, uint64_t n, int64_t timeout) {
    uint64_t ready = 0;
    int polled_net = 0;
    proc64_fd_t* poll_fds = current_fd_table();

    if (n > FD_MAX * 2) return (uint64_t)-22;      /* -EINVAL */

    for (uint64_t i = 0; i < n; i++) {
        int fd = pfds[i].fd;
        short want = pfds[i].events, got;

        pfds[i].revents = 0;
        if (fd < 0) continue;
        got = poll_one(poll_fds, fd, want, &polled_net);
        if (got == POLL64_NVAL) { pfds[i].revents = POLL64_NVAL; ready++; continue; }
        got &= (short)(want | POLL64_HUP | POLL64_NVAL | 0x008);
        if (got) { pfds[i].revents = got; ready++; }
    }

    if (ready) { wait_done(); return ready; }
    if (timeout == 0) return 0;

    if (wait_started()) {
        if (wait_expired()) { wait_done(); return 0; }
        return wait_restart(args, nr, wait_deadline[wait_slot()]);
    }
    return wait_restart(args, nr,
                        timeout < 0 ? 0    /* forever */
                                    : clock64_ticks() + (uint64_t)timeout);
}
#undef fd_is_stream
#undef fds
#define fds    (proc64_current()->fds)

/* epoll_wait(epfd, events, maxevents, timeout): the ready entries, or a
 * wait for some exactly as poll waits - parked on the shared condition
 * key, re-run when anything is woken, with the same deadline bookkeeping
 * and the same guard against a wake-up landing just before it parks. */
struct epoll_ctx { proc64_fd_t* table; int polled_net; int lockfree; };

static short epoll_ready(int fd, short want, void* ctx) {
    struct epoll_ctx* c = (struct epoll_ctx*)ctx;
    /* Without the kernel lock: no network pump (the timer's is at most a
     * tick old) and no first attach of a socket's pipes, which changes
     * the descriptor - such a socket reads as not ready, and the locked
     * wait that follows an empty one sees to it. */
    if (c->lockfree && fd >= 0 && fd < FD_MAX && c->table[fd].used &&
        c->table[fd].kind == FD64_INET) {
        int pumped = 1;
        if (!c->table[fd].pos) return 0;
        return poll_one(c->table, fd, want, &pumped);
    }
    return poll_one(c->table, fd, want, &c->polled_net);
}

/* epoll_wait without the kernel lock, when something is ready. The
 * instance is its owner's, and the owner's threads share one CPU, so
 * nothing else walks it meanwhile; what other CPUs do to the pipes it
 * watches arrives through the dirty queue, under the pipes' lock. */
static int lockfree_epoll_wait(const syscall64_args_t* args, uint64_t* out_r) {
    struct epoll_ctx ctx;
    uint64_t epfd = args->a1, max = (uint64_t)(int64_t)(int32_t)args->a3;
    epoll64_event_t* out = (epoll64_event_t*)args->a2;
    int n;

    if (epfd >= FD_MAX || !fds[epfd].used || fds[epfd].kind != FD64_EPOLL) return 0;
    if ((int64_t)max <= 0 || !out) return 0;
    if (max > 1024) max = 1024;
    if (!user_range_ok((uint64_t)out, max * sizeof(*out)) ||
        !vmspace64_user_ready((uint64_t)out, max * sizeof(*out), 1)) return 0;
    if (epoll64_owner(fds[epfd].sock) != proc64_current_pid()) return 0;

    ctx.table = &fds[0];
    ctx.polled_net = 1;
    ctx.lockfree = 1;
    n = epoll64_collect(fds[epfd].sock, epoll_ready, &ctx, out, (int)max);
    if (n <= 0) return 0;
    wait_done();
    *out_r = (uint64_t)n;
    return 1;
}

static uint64_t do_epoll_wait(const syscall64_args_t* args, uint64_t nr,
                              uint64_t epfd, epoll64_event_t* out,
                              int64_t max, int64_t timeout) {
    struct epoll_ctx ctx;
    int n;

    if (epfd >= FD_MAX || !fds[epfd].used || fds[epfd].kind != FD64_EPOLL)
        return (uint64_t)-9;                           /* -EBADF */
    if (max <= 0) return (uint64_t)-22;
    if (max > 1024) max = 1024;
    if (!out || !user_range_ok((uint64_t)out, (uint64_t)max * sizeof(*out)))
        return (uint64_t)-14;
    if (epoll64_owner(fds[epfd].sock) != proc64_current_pid())
        return (uint64_t)-22;          /* another process's descriptors */

    ctx.table = &fds[0];
    ctx.polled_net = 0;
    ctx.lockfree = 0;
    n = epoll64_collect(fds[epfd].sock, epoll_ready, &ctx, out, (int)max);
    if (n > 0) { wait_done(); return (uint64_t)n; }
    if (timeout == 0) return 0;
    if (wait_started()) {
        if (wait_expired()) { wait_done(); return 0; }
        return wait_restart(args, nr, wait_deadline[wait_slot()]);
    }
    return wait_restart(args, nr,
                        timeout < 0 ? 0 : clock64_ticks() + (uint64_t)timeout);
}

static uint64_t dispatch_body(syscall64_args_t* args) {
    uint64_t nr = args->nr;
    uint64_t a1 = args->a1, a2 = args->a2, a3 = args->a3;

    call_count++;
    {
        int sl = proc64_current_slot();
        if (sl >= 0 && sl < PROC64_MAX) {
            calls_by_slot[sl]++;
            pid_of_slot[sl] = proc64_current_pid();
        }
        if (nr < 512) calls_by_nr[nr]++;
    }

    /* A Win32 import, arriving through one of pe64.c's thunks. Checked
     * before the switch because the range is contiguous and has nothing
     * to do with Linux's numbering. */
    if (nr >= WIN32_64_BASE && nr <= WIN32_64_EXIT) {
        if (nr == WIN32_64_EXIT) {
            exit_code = a1;
            return a1;
        }
        return win32_64_call(nr, a1, a2, a3, args->a4);
    }

    /* An inet descriptor catches up with its socket before anything is
     * asked of it - see inet_fd_sync. Every call whose first argument
     * names one, which costs one comparison for the rest. */
    if (fd_is_inet(a1)) inet_fd_sync((int)a1);

    switch (nr) {
    case SYS64_WRITE:
        if (a1 < FD_MAX && fds[a1].used && fd_is_stream((int)a1)) {
            iovec64_t one = { (void*)a2, a3 };
            return (uint64_t)stream_write(args, nr, (int)a1, &one, 1);
        }
        return (uint64_t)fd_write_bytes(a1, (const char*)a2, a3);

    /* writev(fd, iov, iovcnt).
     *
     * This used to serve stdout and stderr and answer -EBADF for
     * anything else, on the reasoning that glibc's stdio was the only
     * thing that ever used it. The wineserver is the thing that proved
     * otherwise, and it did so in the most expensive way available: its
     * send_reply writes a reply with `write` when the reply carries no
     * extra data and with `writev` when it does, and a failed writev
     * takes the branch that kills the client's thread. So every reply
     * that fitted in the header worked, the prefix was built out of
     * them, and the first reply with a payload attached silently ended
     * the conversation - leaving wineboot blocked in recvmsg waiting
     * for an answer from a thread the server had already killed. */
    case SYS64_WRITEV: {
        const iovec64_t* iov = (const iovec64_t*)a2;
        int64_t total = 0;

        if (!iov && a3) return (uint64_t)-14;          /* -EFAULT */
        if (a1 < FD_MAX && fds[a1].used && fd_is_stream((int)a1))
            return (uint64_t)stream_write(args, nr, (int)a1, iov, a3);
        for (uint64_t i = 0; i < a3; i++) {
            int64_t w;
            if (!iov[i].iov_len) continue;
            w = fd_write_bytes(a1, (const char*)iov[i].iov_base,
                               iov[i].iov_len);
            /* An error on the first vector is the call's error; after
             * that, what has already gone is the answer. */
            if (w < 0) return total ? (uint64_t)total : (uint64_t)w;
            total += w;
            if ((uint64_t)w < iov[i].iov_len) break;   /* a short write */
        }
        return (uint64_t)total;
    }

    /* readv(fd, iov, iovcnt), for the same reason and by the same
     * route. */
    case SYS64_READV: {
        const iovec64_t* iov = (const iovec64_t*)a2;
        int64_t total = 0;

        if (!iov && a3) return (uint64_t)-14;
        for (uint64_t i = 0; i < a3; i++) {
            int64_t r;
            if (!iov[i].iov_len) continue;
            r = fd_read_bytes(args, nr, a1, iov[i].iov_base, iov[i].iov_len);
            if (r < 0) return total ? (uint64_t)total : (uint64_t)r;
            total += r;
            if (r == 0) break;                          /* end of file */
            if ((uint64_t)r < iov[i].iov_len) break;
        }
        return (uint64_t)total;
    }

    case SYS64_BRK:
        return uspace64_brk(a1);

    /* mmap(addr, length, prot, flags, fd, offset) */
    case SYS64_MMAP: {
        uint64_t flags = args->a4;
        uint64_t off   = args->a6;
        int64_t  fd    = (int64_t)args->a5;
        uint64_t mapped;
        int node;

        if (flags & MAP_ANONYMOUS) {
            mmap_kind = a3 == 0 ? MAPK_RESERVE : MAPK_ANON;
            return uspace64_mmap(a1, a2, a3, flags);
        }

        if (fd < 3 || fd >= FD_MAX || !fds[fd].used) return (uint64_t)-9;
        if (off & (PAGE64_SIZE - 1)) return (uint64_t)-22;  /* -EINVAL */
        node = fds[fd].node;
        mmap_kind = MAPK_DEVICE;

        /* /dev/fb0, decided before the rule below rather than after.
         *
         * This is the one mapping in this kernel that is genuinely
         * shared rather than copied: the whole point of mapping a
         * framebuffer is that the process's stores land on the screen,
         * so MAP_SHARED here is real and MAP_PRIVATE would be useless.
         * Ordering matters and is the bug this comment replaces - with
         * the file rule first, every writable MAP_SHARED was refused
         * before anyone asked what was being mapped, so /dev/fb0 could
         * be opened and described but never mapped.
         *
         * This is what a display driver above the kernel needs: Wine's
         * would open /dev/fb0, mmap it, and composite into it. */
        if (ramfs64_device(node) == RAMFS64_DEV_FB) {
            uint64_t span = fb64_bytes();
            if (!fb64_ready()) return (uint64_t)-19;        /* -ENODEV */
            if (off >= span) return (uint64_t)-22;
            if (a2 > span - off) return (uint64_t)-22;
            return uspace64_map_phys(a2, fb64_phys() + off, a3);
        }

        /* A window's pixels. The driver maps these once, at
         * WMIO_CREATE, and draws into them until the window is closed.
         *
         * Not uspace64_map_phys, because a window is a list of frames
         * rather than a run of physical memory - the allocator hands
         * them out one at a time and they are not adjacent.
         * uspace64_map_frames is the same call a shared file mapping
         * uses, and it takes the reference that keeps the frames alive
         * while the process has them mapped. */
        if (ramfs64_device(node) == RAMFS64_DEV_WM) {
            const uint64_t* frames;
            uint64_t n = 0, bytes = 0;
            int win = (int)fds[fd].pos - 1;

            frames = wmdev64_frames(win, &n, &bytes);
            if (!frames) return (uint64_t)-9;              /* -EBADF */
            if (off) return (uint64_t)-22;
            if (!a2 || a2 > bytes) return (uint64_t)-22;
            n = (a2 + PAGE64_SIZE - 1) / PAGE64_SIZE;
            return uspace64_map_frames(a1, (flags & MAP_FIXED) != 0,
                                       frames, n, a3);
        }

        /* --- an ordinary file mapping ---
         *
         * MAP_PRIVATE is a copy: the pages are the process's own, and
         * writing them does not change the file. That is exactly what a
         * loader wants, and it is what makes this implementable by
         * copying rather than by sharing frames - the filesystem keeps
         * a file's bytes in a heap allocation, which is not page
         * aligned and cannot be mapped directly.
         *
         * MAP_SHARED is genuinely shared (Milestone 78).
         *
         * It used to be refused whenever it was writable, on the
         * reasoning above: a file lives in a heap allocation, which is
         * not page aligned and cannot be mapped, so there was nothing to
         * share and nowhere to write back to. That is a statement about
         * how this filesystem stores a file, not about what MAP_SHARED
         * means, and the wineserver needs what it means - it hands every
         * client a descriptor for its session data and all of them map
         * it read-write and expect to see each other's stores.
         *
         * So the file is given physical frames and every process maps
         * those same frames. There is no writing back because there is
         * nowhere else for the bytes to live: the frames are the file.
         * A copy here would satisfy the call and lose the entire point,
         * which is the failure this kernel keeps producing and is worth
         * refusing to produce again. */
        if (flags & MAP_SHARED) {
            const uint64_t* frames;
            uint64_t nframes = 0, want, skip = off / PAGE64_SIZE;

            /* From the middle of the file: the same frames, starting
             * further in. Refused until a caller turned up, and the
             * caller was the one that mattered - Wine maps a view of a
             * section at an offset this way, and Chromium's IPC is built
             * on views of shared sections. -EINVAL sent Wine to its
             * fallback, which reads the bytes into private memory: a
             * snapshot that never sees the other side's later writes.
             * The renderers and the storage service rejected what came
             * through as VALIDATION_ERROR_ILLEGAL_MEMORY_RANGE and quit,
             * and a headless Chromium kept starting new ones. */
            frames = ramfs64_frames(node, off + a2, &nframes);
            if (!frames) return (uint64_t)-12;         /* -ENOMEM */
            if (nframes <= skip) return (uint64_t)-22; /* past the end */
            frames  += skip;
            nframes -= skip;

            want = (a2 + PAGE64_SIZE - 1) / PAGE64_SIZE;
            if (nframes > want) nframes = want;
            shared_maps++;
            mmap_kind = MAPK_SHARED;
            /* The frame behind KUSER_SHARED_DATA, named by what actually
             * backs it rather than by a constant: which frame ramfs
             * hands out depends on everything allocated before it, so
             * hard-coding the address measured in one run would watch
             * the wrong page in the next. */
            if (a1 == 0x7ffe0000ULL && nframes) {
                pmm64_watch_frame(frames[0]);
                syscall64_watch_usd(frames[0]);
            }
            /* Which file, and which physical frame it starts at.
             *
             * A shared mapping is only shared if two mappings of the
             * same file land on the same frames, and that is exactly
             * what cannot be read off an address. Wine maps its
             * KUSER_SHARED_DATA read-only at 0x7ffe0000 and then maps
             * the same section again read-write somewhere else, purely
             * to store one byte - SystemCall = 1 - which every PE
             * syscall stub then tests to decide whether to call Wine's
             * dispatcher or execute a real `syscall` instruction. The
             * guest is taking the second branch, so that byte is
             * reading 0, and whether the two mappings share a frame is
             * the question that decides why. */
            if (trace) {
                uint64_t res_dbg = uspace64_map_frames(a1,
                                       (flags & MAP_FIXED) != 0,
                                       frames, nframes, a3);
                serial64_puts("NOVARIS64: [shmap node ");
                serial64_putdec((uint64_t)node);
                serial64_puts(" frame0 ");
                serial64_puthex(nframes ? frames[0] : 0);
                serial64_puts(" -> ");
                serial64_puthex(res_dbg);
                /* The byte the Wine syscall stubs test, read through
                 * the mapping that was just made. Following it across
                 * processes says who writes it and who sees it, which
                 * is the whole question: it must be 1 by the time any
                 * PE stub runs, and it is reading 0. */
                if ((int64_t)res_dbg > 0 && nframes &&
                    user_range_ok(res_dbg + 0x308, 1)) {
                    serial64_puts(" byte308=");
                    serial64_putdec(*(volatile uint8_t*)(res_dbg + 0x308));
                }
                /* The first eight bytes of whatever was just mapped.
                 *
                 * win32u maps Wine's session shared memory and then
                 * reports that every object it looks up there has the
                 * wrong id - many different expected ids, none of them
                 * found, which is what a page of zeros looks like from
                 * the far side. The frame is shared: every process maps
                 * the same one, and three of them map it writable. So
                 * the question is whether anything is ever written into
                 * it, and the frame can simply be read to find out. */
                if ((int64_t)res_dbg > 0 && nframes &&
                    user_range_ok(res_dbg, 8)) {
                    serial64_puts(" head=");
                    serial64_puthex(*(volatile uint64_t*)res_dbg);
                }
                serial64_putc('\n');
                return res_dbg;
            }
            return uspace64_map_frames(a1, (flags & MAP_FIXED) != 0,
                                       frames, nframes, a3);
        }

        /* MAP_PRIVATE of a file, copy-on-write, which is what it means.
         *
         * The bytes used to be read out of the file here, once, and the
         * mapping was a snapshot from then on. That is not what Linux
         * does and the difference is not academic: a reader that never
         * writes goes on seeing the file's current contents, and Wine
         * depends on it. wineserver keeps its session shared memory in
         * a file, maps it MAP_SHARED read-write and writes objects into
         * it; every client maps that same file MAP_PRIVATE and only
         * reads. Measured, one prefix run: seventy-one clients, each
         * given a copy taken before the objects existed. What it looked
         * like was `Session object id doesn't match expected id`, a
         * different id every time, 1,026 window classes that could not
         * be registered, no desktop window, and a mapping that reported
         * success throughout.
         *
         * At any page-aligned offset, from that page of the file's
         * frame list. It used to be from the start of the file only, and
         * a PE section mapped at an offset took the copy below instead -
         * "wasteful and correct", this comment said, because a module
         * does not change under its reader. Wasteful turned out to be
         * the whole machine: Wine maps every section of chrome.dll at
         * its file offset, so each Chromium process copied ~330MB of
         * code it would never write - 200,000 pages a process, measured
         * by sampling first-touch faults, all of them kernel writes into
         * the DLL's range - and five of them ran 3GB out of memory. Now
         * the code is shared with the file and every other process that
         * maps it, and only a page somebody writes is copied. */
        /* A writable private mapping belongs here too, and is in fact
         * the case that matters: Wine maps the session PROT_READ |
         * PROT_WRITE and then only reads it. Copy-on-write is exactly
         * that bargain - the permission is real, and the copy is taken
         * when it is used rather than before. PAGE64_COW_RW carries the
         * permission so break_cow can tell that write from a fault. */
        {
            uint64_t nframes = 0;
            uint64_t first = off / PAGE64_SIZE;
            const uint64_t* frames = ramfs64_frames(node, off + a2, &nframes);
            uint64_t want = (a2 + PAGE64_SIZE - 1) / PAGE64_SIZE;

            /* All of it, or none of it. A mapping that runs past the end
             * of the file needs zero pages for the tail, and mixing the
             * two here would leave a half-built mapping to unpick on
             * failure. */
            if (frames && nframes >= first + want) {
                uint64_t r = uspace64_map_frames_cow(a1,
                                 (flags & MAP_FIXED) != 0,
                                 frames + first, want, a3);
                if ((int64_t)r > 0) {
                    mmap_kind = MAPK_FILE_COW;
                    file_maps++;
                    return r;
                }
            }
        }

        /* Mapped writable whatever the caller asked for, because the
         * kernel is about to write the file's contents into it. */
        mmap_kind = MAPK_FILE_COPY;
        mapped = uspace64_mmap(a1, a2, PROT_READ | PROT_WRITE,
                               flags | MAP_ANONYMOUS);
        if ((int64_t)mapped < 0) return mapped;

        /* The pages arrive zeroed, so a mapping that runs past the end
         * of the file reads as zeros there - which is what Linux does
         * for the tail of the last page. Beyond that last page Linux
         * raises SIGBUS; this does not, and simply keeps reading zeros. */
        {
            uint64_t avail = ramfs64_size(node);
            uint64_t want  = a2;
            if (off < avail) {
                if (off + want > avail) want = avail - off;
                ramfs64_read(node, off, (void*)mapped, want);
            }
        }

        if (!(a3 & PROT_WRITE))
            uspace64_protect(mapped, a2, a3);

        /* Which file was copied, and how much of it.
         *
         * This branch is a snapshot: the bytes are read out of the file
         * once, here, and a later write by anyone else is invisible to
         * the mapping. Linux's MAP_PRIVATE is copy-on-write, so a reader
         * that never writes goes on seeing the file's current contents -
         * and a program that maps a file another process keeps updating,
         * read-only, is relying on exactly that.
         *
         * win32u maps Wine's session shared memory read-only and then
         * cannot find a single object in it, with the ids it expects
         * changing every time. A frozen copy would look precisely like
         * that. The trace says whether the session is one of the files
         * arriving here, which is the difference between that being the
         * explanation and being a plausible story. */
        if (trace) {
            serial64_puts("NOVARIS64: [privmap node ");
            serial64_putdec((uint64_t)node);
            serial64_puts(" len ");
            serial64_puthex(a2);
            serial64_puts(" size ");
            serial64_puthex(ramfs64_size(node));
            serial64_puts(" prot ");
            serial64_puthex(a3);
            serial64_puts(" -> ");
            serial64_puthex(mapped);
            serial64_putc('\n');
        }

        file_maps++;
        return mapped;
    }

    case SYS64_MUNMAP:
        mmap_kind = MAPK_UNMAP;
        return uspace64_munmap(a1, a2);

    case SYS64_MPROTECT:
        /* This used to be accepted and ignored, on the reasoning that
         * every mapping is already readable and writable so the only
         * thing left to implement was taking permissions away. That was
         * wrong in both directions, and Wine found the other one:
         * mappings made read-only - a loader's file mapping, or a page
         * left shared by fork - are made writable again through here,
         * and answering "done" without doing it turns the next store
         * into an unexplained fault a long way from this call.
         *
         * uspace64_protect says what it does and does not honour. */
        if (a1 & (PAGE64_SIZE - 1)) return (uint64_t)-22;   /* -EINVAL */
        uspace64_protect(a1, a2, a3);
        return 0;

    /* arch_prctl(ARCH_SET_FS, addr) is how a thread pointer is set on
     * x86-64, and glibc does it before it can touch a single piece of
     * thread-local storage - errno included. Nothing works before this. */
    /* prctl(2), and only the two options anything here asks for.
     *
     * Wine calls it in three places and two of them are PR_SET_NAME:
     * env.c when a process learns what it is called, and the preloader,
     * which is the only one of the three that looks at the answer -
     * `if (wld_prctl(15, name) == -1) return;`. chrome.exe's run asked
     * for prctl three times and got -ENOSYS every time.
     *
     * The third is PR_SET_PTRACER, Wine's comment calling it a work
     * around for "Ubuntu's ptrace breakage". That is a Yama option, and
     * a kernel built without Yama answers EINVAL - measured on the host,
     * which does exactly that - so falling through to the default below
     * is not a gap, it is the same answer Linux gives.
     *
     * Everything else is EINVAL, which is what Linux says about an
     * option it does not implement. Reported once per option, because
     * EINVAL from a syscall that exists is much harder to notice than
     * ENOSYS from one that does not, and the next program to want
     * PR_SET_PDEATHSIG should not have to be guessed at. */
    case SYS64_PRCTL: {
        proc64_t* p = proc64_current();

        switch ((int)a1) {
        case PRCTL64_SET_NAME: {
            char tmp[PRCTL64_COMM_LEN];

            /* NULL is the EFAULT this can catch. A pointer that is not
             * null but is not mapped either would fault in ring 0
             * instead of returning EFAULT, because this kernel has no
             * copy-from-user: every syscall here reads user memory
             * directly. That is the tree's existing bargain, not
             * something prctl introduces, and it is the same for wait4's
             * status pointer two hundred lines up. Named so the next
             * person does not have to discover it. */
            if (!a2) return (uint64_t)-14;             /* -EFAULT */
            if (!p)  return (uint64_t)-22;

            /* Truncated, not refused: Linux copies at most fifteen
             * characters and terminates, and returns 0 either way. */
            kstrlcpy(tmp, (const char*)a2, PRCTL64_COMM_LEN);
            kstrlcpy(p->comm, tmp, sizeof(p->comm));
            return 0;
        }

        case PRCTL64_GET_NAME: {
            if (!a2) return (uint64_t)-14;             /* -EFAULT */
            if (!p)  return (uint64_t)-22;

            /* Sixteen bytes, because that is what the caller is
             * required to provide and what Linux writes. */
            kmemset((void*)a2, 0, PRCTL64_COMM_LEN);
            kstrlcpy((char*)a2, p->comm, PRCTL64_COMM_LEN);
            return 0;
        }

        default: {
            static int said[8];
            static int nsaid;
            int already = 0;

            for (int i = 0; i < nsaid; i++)
                if (said[i] == (int)a1) { already = 1; break; }
            if (!already && nsaid < 8) {
                said[nsaid++] = (int)a1;
                serial64_puts("NOVARIS64: [prctl] option ");
                serial64_putdec((uint64_t)(uint32_t)a1);
                serial64_puts(" is not implemented - EINVAL\n");
            }
            return (uint64_t)-22;                      /* -EINVAL */
        }
        }
    }

    case SYS64_ARCH_PRCTL:
        switch (a1) {
        case 0x1002:                                   /* ARCH_SET_FS */
            write_msr(0xC0000100u, a2);
            return 0;
        case 0x1001:                                   /* ARCH_SET_GS */
            write_msr(0xC0000101u, a2);
            return 0;

        /* And the getters, which were missing.
         *
         * Wine reads the GS base from inside its own signal handler -
         * GS is where the Windows TEB lives on x86-64, and a handler
         * that has been entered on an alternate stack has to recover it
         * from somewhere. arch_prctl(ARCH_GET_GS) answering -EINVAL
         * means it recovers nothing, and what follows is a rt_sigreturn
         * that restores a register set built around the answer it did
         * not get:
         *
         *     158(0x1004, ...) = -22        ARCH_GET_GS
         *     15(...)                       rt_sigreturn
         *     35(0xffffffffffffffda, ...)   nanosleep(-38, ...)
         *
         * -38 being -ENOSYS, used as a struct timespec *, one syscall
         * after the context was restored. */
        case 0x1003:                                   /* ARCH_GET_FS */
            if (!a2) return (uint64_t)-14;             /* -EFAULT */
            *(uint64_t*)a2 = read_msr(0xC0000100u);
            return 0;
        case 0x1004:                                   /* ARCH_GET_GS */
            if (!a2) return (uint64_t)-14;             /* -EFAULT */
            *(uint64_t*)a2 = read_msr(0xC0000101u);
            return 0;
        default:
            return (uint64_t)-22;                      /* -EINVAL */
        }

    /* clone(flags, child_stack, parent_tid, child_tid, tls)
     *
     * Threads only - the CLONE_VM|CLONE_THREAD case. A fork, which is
     * the same syscall without CLONE_VM, would have to copy the address
     * space; nothing here does that, so it is refused rather than
     * silently producing a second thread where a child process was
     * asked for.
     *
     * The child is its parent with three differences, which is exactly
     * what Linux specifies: a different stack, a thread pointer of its
     * own, and rax = 0 so the two can tell each other apart on return.
     * Everything else is inherited, which is why the entry stub saves
     * the callee-saved registers it is otherwise entitled to ignore. */
    case SYS64_CLONE: {
        registers64_t child;
        const vmspace64_t* space;
        int tid;

        /* clone without CLONE_VM is a fork, and this is not a corner
         * case: it is how glibc implements fork(2). There is no
         * fork(2) in glibc's source - it calls
         * clone(CLONE_CHILD_SETTID|CLONE_CHILD_CLEARTID|SIGCHLD) - so a
         * kernel that answers -ENOSYS here has no fork as far as any
         * ordinary C program is concerned, however complete its
         * SYS_fork happens to be. That is exactly what this kernel
         * was: the raw-assembly fork test passed and every glibc
         * program's fork() failed. */
        if (!(a1 & CLONE_VM)) return do_fork(args);

        /* CLONE_VM with CLONE_VFORK is not a thread, it is a spawn.
         * glibc's posix_spawn issues exactly this, and it is how Wine
         * starts the wineserver - so answering it the way the thread
         * path below does produces a tid that wait4 cannot find, and a
         * parent that gives up with -ECHILD. That is precisely where
         * Milestone 72 left wineboot.
         *
         * The child needs a pid of its own and a parent that stays out
         * of its way, which is a fork, and the stack it was handed. */
        if (a1 & CLONE_VFORK) return do_fork_common(args, a2, 1);

        if (!a2)                 return (uint64_t)-22;  /* -EINVAL       */

        space = sched64_current_space();
        if (!space) return (uint64_t)-38;

        child.rax = 0;            /* how the child knows it is the child */
        child.rbx = args->rbx;
        child.rcx = 0;            /* SYSCALL destroyed it in the parent too */
        child.rdx = a3;
        child.rsi = a2;
        child.rdi = a1;
        child.rbp = args->rbp;
        child.r8  = args->a5;
        child.r9  = args->a6;
        child.r10 = args->a4;
        child.r11 = 0;
        child.r12 = args->r12;
        child.r13 = args->r13;
        child.r14 = args->r14;
        child.r15 = args->r15;

        child.int_no   = 0;
        child.err_code = 0;
        child.rip      = args->ret_rip;      /* just after its `syscall` */
        child.cs       = USER_CS;
        child.rflags   = args->ret_rflags | 0x200;   /* IF, or it never
                                                      * yields the CPU  */
        child.rsp      = a2;
        child.ss       = USER_DS;

        tid = sched64_add_frame(&child, space,
                                (a1 & CLONE_SETTLS) ? args->a5 : 0);
        if (tid < 0) return (uint64_t)-11;              /* -EAGAIN */
        wait_slot_reset(tid);
        sched64_copy_tls(tid, sched64_current());       /* Milestone 114 */

        /* The three tid words. glibc passes &pd->tid as both pointers,
         * and the first is how pthread_create learns the tid at all. A
         * thread shares its parent's memory, so "in the child" and "in
         * the parent" are the same store. */
        if ((a1 & CLONE_PARENT_SETTID) && user_range_ok(a3, 4))
            *(volatile uint32_t*)a3 = (uint32_t)(tid + 1);
        if ((a1 & CLONE_CHILD_SETTID) && user_range_ok(args->a4, 4))
            *(volatile uint32_t*)args->a4 = (uint32_t)(tid + 1);
        if (a1 & CLONE_CHILD_CLEARTID) clear_child_tid[tid] = args->a4;

        /* The parent gets the child's tid; the child gets 0 above. */
        return (uint64_t)tid + 1;
    }

    /* fork(2). The child is the parent with a different address space,
     * a different pid, and 0 where the parent gets the child's pid.
     *
     * Ordering matters: the address space copy is the expensive part
     * and the part that can fail, so it happens before anything is
     * committed. A half-built process is worse than a failed fork. */
    case SYS64_FORK:
        return do_fork(args);

    /* execve(path, argv, envp). Replaces the calling process rather
     * than returning to it, so on success there is nothing to return
     * to: the syscall ends by entering the new program. */
    case SYS64_SET_THREAD_AREA:
        return tls_area(a1, 1);
    case SYS64_GET_THREAD_AREA:
        return tls_area(a1, 0);

    case SYS64_EXECVE: {
        /* A failure is said, with the path and the error (Milestone 113):
         * a successful exec prints its [exec] line and a failed one used
         * to print nothing, so "wine: could not exec the wine loader"
         * had no kernel side to read. */
        uint64_t r = do_execve((const char*)a1, (const char* const*)a2,
                               (const char* const*)a3, args);
        if ((int64_t)r < 0) {
            uint64_t used = 0, total = 0;
            kheap64_stats(&used, &total);
            serial64_puts("NOVARIS64: [exec failed] pid ");
            serial64_putdec((uint64_t)proc64_current_pid());
            serial64_puts(" error ");
            serial64_putdec((uint64_t)-(int64_t)r);
            if (a1 && user_range_ok(a1, 1)) {
                serial64_puts(" path ");
                serial64_puts((const char*)a1);
            }
            serial64_puts(", heap ");
            serial64_putdec(used >> 20);
            serial64_puts("MB used of ");
            serial64_putdec(total >> 20);
            serial64_puts("MB, ");
            serial64_putdec(pipe64_live());
            serial64_puts(" pipes, ");
            serial64_putdec(pmm64_free_frames());
            serial64_puts(" frames free\n");
        }
        return r;
    }

    /* wait4(pid, status, options, rusage).
     *
     * Both of the first and third arguments used to be read and thrown
     * away, which made this "reap whichever child has exited, and block
     * until one does" wearing the name of a call that means neither.
     *
     * WNOHANG is the one that gets noticed, because a poll loop written
     * against it does not poll - it blocks on the first turn, and a
     * supervisor that meant "has anything finished?" asks "wait until
     * something does". Chromium's child management is exactly that loop.
     *
     * The pid is the quieter of the two and the worse: waitpid(child_a)
     * would reap child_b, report child_b's pid, and destroy the status
     * child_a's parent was waiting for.
     */
    case SYS64_WAIT4: {
        int want    = (int)(int32_t)a1;
        int options = (int)(int32_t)a3;
        int status  = 0;
        int reaped;
        registers64_t self, next;
        vmspace64_t next_space;
        uint64_t next_fs;

        /* pid < -1 waits on a process group, and 0 on the caller's own.
         * There are no process groups here and no way to invent one
         * honestly, so: 0 is treated as "any child", which is what it
         * means on a system where everything shares one group, and a
         * named group is -ECHILD rather than a wrong answer. */
        if (want < -1) return (uint64_t)-10;           /* -ECHILD */
        if (want == 0) want = -1;

        /* WUNTRACED and WCONTINUED ask to hear about children that
         * stopped or continued. Nothing stops here - see the note on
         * the stopping signals in signal64.c - so there is never such a
         * child to report, and honouring the flags is the same as
         * ignoring them. That is true today and would stop being true
         * the moment job control arrived. */

        reaped = proc64_reap_child_pid(proc64_current_pid(), want, &status);

        if (reaped >= 0) {
            /* wait4 reports a *wait status*, not an exit code: the low
             * byte says how it died and the next says with what. A
             * caller using WEXITSTATUS shifts it back down. */
            /* A process killed by a signal is not a process that
             * exited, and wait(2) encodes the two differently: the
             * signal goes in the low seven bits, where WIFSIGNALED
             * looks, and an exit code goes in the second byte, where
             * WEXITSTATUS looks. Reporting a killed child as having
             * exited with 128+sig is what a *shell* prints; a parent
             * reading the raw status - which is what Chromium does to
             * manage its children - would see a clean exit. */
            {
                int tsig = proc64_reaped_signal();
                if (a2) *(int*)a2 = tsig ? (tsig & 0x7F)
                                         : ((status & 0xFF) << 8);
            }
            return (uint64_t)reaped;
        }

        /* Nothing to reap. If there are no children at all that is
         * -ECHILD; if there are, the caller has to *wait* - which is
         * the entire point of the call, and returning -ECHILD to a
         * parent whose child simply has not been scheduled yet is the
         * difference between a working fork and a racing one. */
        if (!proc64_has_child(proc64_current_pid(), want))
            return (uint64_t)-10;                      /* -ECHILD */

        /* There is a child and it has not finished. WNOHANG says to
         * report that and return rather than wait for it, and 0 is how
         * wait4 says "nothing to report": not an error, not a pid. */
        if (options & WAIT64_NOHANG) return 0;

        /* A signal waiting for this thread ends the call rather than
         * parking it, because parking is where it would be lost: a
         * task that blocks leaves through the scheduler and never
         * reaches the delivery point at the end of syscall64_dispatch.
         * See the longer note in wait_restart. */
        if (signal_interrupts_wait()) return (uint64_t)-4;  /* -EINTR */

        /* Blocked, and restarted rather than resumed: rewind rip by the
         * two bytes of the `syscall` instruction and put the number
         * back in rax, so waking re-executes the call and re-checks.
         * Linux does the same thing for a restartable syscall, for the
         * same reason - there is no other way to return a value that
         * was not known when the caller blocked. */
        frame_from_args(args, SYS64_WAIT4, &self);
        self.rip = args->ret_rip - 2;

        if (!sched64_block_current(&self, PROC64_WAIT_KEY(proc64_current_pid()), SYS64_WAIT4,
                                   &next, &next_space, &next_fs))
            return (uint64_t)-10;

        vmspace64_switch(&next_space);
        write_msr(0xC0000100u, next_fs);
        sched64_resume(&next);                         /* never returns */
    }

    case SYS64_GETPID:
        return (uint64_t)proc64_current_pid();

    case SYS64_GETPPID: {
        proc64_t* p = proc64_current();
        return p ? (uint64_t)p->parent : 0;
    }

    /* Who the process is. There is one user here and it is root, which
     * is also the owner do_stat reports for every file - and the two
     * answers have to agree, because that comparison is how Wine decides
     * whether it may create its prefix:
     *
     *     if (!stat( config_dir, &st ) && st.st_uid != getuid())
     *         fatal_error( "'%s' is not owned by you, refusing to
     *                       create a configuration directory there" );
     *
     * These are the syscalls Linux specifies as never failing, so glibc
     * does not check them and hands back whatever the kernel returned.
     * Left unimplemented, getuid() returned -ENOSYS as a uid, which is
     * not 0, and wineboot refused to build a prefix in a directory it
     * owned. A refusal, reported clearly, from a missing four-line
     * syscall. */
    case SYS64_GETUID:
    case SYS64_GETEUID:
    case SYS64_GETGID:
    case SYS64_GETEGID:
        return 0;

    case SYS64_GETTID:
        return (uint64_t)sched64_current() + 1;

    case SYS64_SET_TID_ADDRESS: {
        int t = sched64_current();
        if (t >= 0 && t < SCHED64_MAX_TASKS) clear_child_tid[t] = a1;
        return (uint64_t)t + 1;
    }

    case SYS64_SET_ROBUST_LIST:
        return 0;

    case SYS64_IOCTL: {
        /* The interface queries. Asked of any socket on Linux; Wine asks
         * a UDP one. */
        if (fd_is_inet(a1) && ((a2 & 0xFF00) == 0x8900 || a2 == 0x8B01)) {
            if (a2 == 0x8912) {                        /* SIOCGIFCONF */
                struct { int32_t len; int32_t pad; uint64_t buf; }* ic = (void*)a3;
                if (!a3 || !user_range_ok(a3, 16)) return (uint64_t)-14;
                if (!ic->buf) { ic->len = 40 * (inet64_card_up() ? 2 : 1); return 0; }
                if (ic->len < 0 || !user_range_ok(ic->buf, (uint64_t)ic->len))
                    return (uint64_t)-14;
                ic->len = inet64_ifconf((uint8_t*)ic->buf, ic->len);
                return 0;
            }
            if (!a3 || !user_range_ok(a3, 40)) return (uint64_t)-14;
            return (uint64_t)(int64_t)inet64_ifreq(a2, (uint8_t*)a3);
        }
        if (fd_is_inet(a1) && (a2 == 0x541B || a2 == 0x5421)) {
            if (!a3 || !user_range_ok(a3, 4)) return (uint64_t)-14;
            if (a2 == 0x5421) {                        /* FIONBIO */
                fds[a1].nonblock = *(const int*)a3 != 0;
                return 0;
            }
            /* FIONREAD: what a read would return now. For UDP the size
             * of the next datagram is not known without taking it, and
             * the largest one is the safe answer for sizing a buffer. */
            if (inet64_type(fds[a1].sock) == INET64_DGRAM)
                *(int*)a3 = inet64_dgram_ready(fds[a1].sock) ? 1472 : 0;
            else
                *(int*)a3 = fds[a1].rx >= 0 ? (int)pipe64_available(fds[a1].rx) : 0;
            return 0;
        }
        /* The two fbdev queries, with Linux's own structure layouts -
         * offsets taken from <linux/fb.h> for x86-64. A program asks the
         * driver what the screen is rather than being told out of band,
         * because that is the interface everything from SDL to Wine's
         * fbdev path already speaks.
         *
         * Getting these offsets wrong is the classic way to produce a
         * driver that "works" and paints diagonal stripes: xres and
         * line_length land in the wrong fields and every scanline is
         * placed from a wrong stride. The differential test in
         * userland/fbdraw64.c checks the values, not just the call. */
        /* /dev/wm, which is how a display driver above this kernel asks
         * for a surface. The window is the descriptor's, so it is kept
         * in the descriptor: each open of /dev/wm is one window, which
         * is winenovaris.drv's own model - its win_data holds one fd per
         * window - and it means two windows in one process cannot be
         * confused for each other. `pos` is the file offset for an
         * ordinary file and unused for a device, so it carries the
         * window index, biased by one so that zero still means "no
         * window yet" on a descriptor that has only just been opened. */
        if (a1 >= 3 && a1 < FD_MAX && fds[a1].used &&
            ramfs64_device(fds[a1].node) == RAMFS64_DEV_WM) {
            int win = (int)fds[a1].pos - 1;
            int r;

            if (!a3) return (uint64_t)-14;                /* -EFAULT */
            if (!user_range_ok(a3, sizeof(struct wm64_stack))) return (uint64_t)-14;

            switch ((uint32_t)a2) {
            case WMIO64_LISTEN:
                if (win >= 0) return (uint64_t)-22;
                r = wmdev64_listen();
                if (r < 0) return (uint64_t)(int64_t)r;
                fds[a1].pos = (uint64_t)(r + 1);
                return 0;
            case WMIO64_ATTACH:
                if (win >= 0) return (uint64_t)-22;
                r = wmdev64_attach(*(const uint64_t*)a3);
                if (r < 0) return (uint64_t)(int64_t)r;
                fds[a1].pos = (uint64_t)(r + 1);
                return 0;
            case WMIO64_MOVE:
                return (uint64_t)(int64_t)wmdev64_move(win, (const struct wm64_rect*)a3);
            case WMIO64_SHOW:
                return (uint64_t)(int64_t)wmdev64_show(win, *(const int*)a3);
            case WMIO64_STACK:
                return (uint64_t)(int64_t)wmdev64_stack(win, (const struct wm64_stack*)a3);
            case WMIO64_SETID:
                return (uint64_t)(int64_t)wmdev64_setid(win, *(const uint64_t*)a3);
            case WMIO64_INJECT:
                return (uint64_t)(int64_t)wmdev64_inject((const struct wm64_inject*)a3);
            case WMIO64_PEEK:
                return (uint64_t)(int64_t)wmdev64_peek((struct wm64_rect*)a3);
            case WMIO64_SCREEN:
                return (uint64_t)(int64_t)wmdev64_screen(
                           (struct wm64_rect*)a3);
            case WMIO64_CREATE:
                if (win >= 0) return (uint64_t)-22;       /* already has one */
                r = wmdev64_create((const struct wm64_create*)a3);
                if (r < 0) return (uint64_t)(int64_t)r;
                fds[a1].pos = (uint64_t)(r + 1);
                return 0;
            case WMIO64_GETINFO:
                return (uint64_t)(int64_t)wmdev64_getinfo(
                           win, (struct wm64_info*)a3);
            case WMIO64_GETSIZE:
                return (uint64_t)(int64_t)wmdev64_getsize(
                           win, (struct wm64_rect*)a3);
            case WMIO64_TITLE:
                return (uint64_t)(int64_t)wmdev64_title(win, (const char*)a3);
            case WMIO64_DAMAGE:
                return (uint64_t)(int64_t)wmdev64_damage(
                           win, (const struct wm64_rect*)a3);
            case WMIO64_POLL:
                return (uint64_t)(int64_t)wmdev64_poll(
                           win, (struct wm64_event*)a3);
            default:
                return (uint64_t)-25;                     /* -ENOTTY */
            }
        }

        #define FBIOGET_VSCREENINFO 0x4600
        #define FBIOGET_FSCREENINFO 0x4602

        if ((a2 == FBIOGET_VSCREENINFO || a2 == FBIOGET_FSCREENINFO) &&
            a1 >= 3 && a1 < FD_MAX && fds[a1].used &&
            ramfs64_device(fds[a1].node) == RAMFS64_DEV_FB) {
            uint8_t* out = (uint8_t*)a3;
            uint32_t i;

            if (!fb64_ready()) return (uint64_t)-19;       /* -ENODEV */
            if (!out) return (uint64_t)-14;               /* -EFAULT */

            if (a2 == FBIOGET_VSCREENINFO) {
                for (i = 0; i < 160; i++) out[i] = 0;
                *(uint32_t*)(out +  0) = fb64_width();     /* xres */
                *(uint32_t*)(out +  4) = fb64_height();    /* yres */
                *(uint32_t*)(out +  8) = fb64_width();     /* xres_virtual */
                *(uint32_t*)(out + 12) = fb64_height();    /* yres_virtual */
                *(uint32_t*)(out + 24) = fb64_bpp();       /* bits_per_pixel */
                /* The colour layout, as bit offsets into a pixel. This
                 * is what says 0x00RRGGBB rather than leaving a caller
                 * to guess from the depth. */
                *(uint32_t*)(out + 32) = 16; *(uint32_t*)(out + 36) = 8; /* red */
                *(uint32_t*)(out + 44) =  8; *(uint32_t*)(out + 48) = 8; /* green */
                *(uint32_t*)(out + 56) =  0; *(uint32_t*)(out + 60) = 8; /* blue */
                /* transp length stays 0: the fourth byte is padding this
                 * driver writes as zero, not an alpha channel. */
                return 0;
            }

            for (i = 0; i < 80; i++) out[i] = 0;
            {
                static const char id[] = "novarisfb";
                for (i = 0; id[i]; i++) out[i] = (uint8_t)id[i];
            }
            *(uint64_t*)(out + 16) = fb64_phys();          /* smem_start */
            *(uint32_t*)(out + 24) = (uint32_t)fb64_bytes(); /* smem_len */
            *(uint32_t*)(out + 28) = 0;                    /* PACKED_PIXELS */
            *(uint32_t*)(out + 36) = 2;                    /* TRUECOLOR */
            *(uint32_t*)(out + 48) = fb64_pitch();         /* line_length */
            return 0;
        }

        /* glibc asks whether fd 1 is a terminal to choose line
         * buffering. -ENOTTY makes it a fully buffered stream, which is
         * correct here: this is a serial port, not a tty. */
        return (uint64_t)-25;
    }

    case SYS64_FSTAT: {
        uint8_t* st = (uint8_t*)a2;
        for (int i = 0; i < 144; i++) st[i] = 0;

        /* A real file has to report itself as one. Until Milestone 61
         * this answered "character device, size 0" for every descriptor,
         * which is fine for stdout and fatal for a library: ld.so fstats
         * the file it has just opened, sees something unmappable with no
         * length, and gives up without ever mapping libc - which
         * presents much later as an undefined symbol. */
        if (fd_is_inet(a1)) {
            *(uint32_t*)(st + 24) = 0140777u;          /* S_IFSOCK */
            *(uint64_t*)(st + 56) = 4096;
            return 0;
        }
        if (a1 >= 3) {
            if (a1 >= FD_MAX || !fds[a1].used) return (uint64_t)-9;
            fill_ids(st, fds[a1].node);
            *(uint32_t*)(st + 24) = ramfs64_is_dir(fds[a1].node)
                                    ? 0040755u : 0100644u;
            *(uint64_t*)(st + 48) = ramfs64_size(fds[a1].node);
            *(uint64_t*)(st + 56) = 4096;
            return 0;
        }

        /* stdin/stdout/stderr: a character device, which is what makes
         * glibc's stdio choose the buffering it does. */
        *(uint32_t*)(st + 24) = 0020620u;  /* S_IFCHR | 0620 */
        *(uint64_t*)(st + 56) = 1024;
        return 0;
    }

    case SYS64_GETRANDOM: {
        /* Not random. It is deterministic and it is documented as such,
         * because a kernel with no entropy source that pretends
         * otherwise is worse than one that says so. glibc uses this for
         * the stack guard, which this makes predictable. */
        uint8_t* buf = (uint8_t*)a1;
        static uint64_t seed = 0x2545F4914F6CDD1DULL;
        for (uint64_t i = 0; i < a2; i++) {
            seed ^= seed << 13; seed ^= seed >> 7; seed ^= seed << 17;
            buf[i] = (uint8_t)seed;
        }
        return a2;
    }

    /* futex(uaddr, op, val, timeout, uaddr2, val3)
     *
     * Two operations, which is what a thread library actually needs:
     * WAIT blocks until somebody WAKEs the same address.
     *
     * FUTEX_PRIVATE_FLAG is masked off rather than acted on. It tells
     * Linux the futex is not shared between processes, which lets it
     * skip looking the page up in a global hash - an optimisation, not a
     * semantic. With one address space per process and no shared memory
     * here, private and shared behave identically. */
    case SYS64_FUTEX: {
        uint32_t op = (uint32_t)a2 & ~(uint32_t)(FUTEX_PRIVATE_FLAG |
                                                 FUTEX_CLOCK_REALTIME);
        /* The bitset forms, which are what glibc's pthread_join and its
         * clock-based waits use. With every bit set - the only mask
         * anything here passes - a bitset wait is a plain wait whose
         * deadline is absolute rather than relative, on CLOCK_MONOTONIC
         * or, with FUTEX_CLOCK_REALTIME, CLOCK_REALTIME; and a bitset
         * wake is a plain wake. A narrower mask is treated as all of
         * them, which can only wake too much, never too little.
         *
         * Unreachable until clone set pd->tid: pthread_join had never
         * had a non-zero tid to wait on. The first join that did got
         * -ENOSYS and glibc aborted with "The futex facility returned an
         * unexpected error code". */
        int absolute = 0;
        /* The bitset: val3 for the _BITSET forms, every bit for the
         * plain ones. A wake releases a waiter only if their masks share
         * a bit - which is what lets one futex word carry two kinds of
         * waiter, readers and writers say, and wake only one kind. 0
         * matches nothing and Linux refuses it. */
        uint32_t bits = 0xFFFFFFFFu;
        if (op == FUTEX_WAIT_BITSET || op == FUTEX_WAKE_BITSET) {
            bits = (uint32_t)args->a6;
            if (!bits) return (uint64_t)-22;           /* -EINVAL */
        }
        if (op == FUTEX_WAIT_BITSET) { op = FUTEX_WAIT; absolute = 1; }
        if (op == FUTEX_WAKE_BITSET) op = FUTEX_WAKE;

        if (op == FUTEX_WAIT) {
            registers64_t self, next;
            vmspace64_t next_space;
            uint64_t next_fs;

            /* Whether this wait was given a deadline, and whether it was
             * shared between processes.
             *
             * This kernel has no timeout for FUTEX_WAIT at all -
             * sched64_block_current takes an address and a wake value
             * and nothing else - so a wait that Linux would expire
             * blocks here forever. And the key is the *virtual*
             * address, which is right for a private futex and wrong for
             * one in memory two processes map at different addresses.
             *
             * Both would deadlock exactly as observed: services.exe and
             * winedevice.exe parked in futex while the system idles.
             * Counting says which, and whether either is even reached,
             * before either is built. */
            if (args->a4) futex_timed++;
            if (!((uint32_t)a2 & (uint32_t)FUTEX_PRIVATE_FLAG)) futex_shared++;

            /* A timed wait that has already begun.
             *
             * Measured across a prefix run: 223 of 251 waits carry a
             * timeout, and this kernel had none - sched64_block_current
             * takes an address and a wake value and has no deadline at
             * all - so every one of them was a wait that Linux would
             * expire and this kernel would not. That is what stopped
             * services.exe: it and winedevice.exe sat in futex while
             * the wineserver idled and wineboot waited, INFINITE, for
             * the started event neither would ever set.
             *
             * The value is re-checked on each turn because that is the
             * contract the interface is built on - a waker changes the
             * word and then wakes, which is why FUTEX_WAIT is given the
             * value it expects to find. Restarting rather than blocking
             * means a deadline can be noticed at all; the cost is that
             * the thread yields around the loop instead of sleeping,
             * which is what nanosleep and poll already do here.
             *
             * Every futex in the run is PRIVATE - zero without the flag
             * - so the virtual address is the right key and is left
             * alone. It would be the wrong key for a futex two
             * processes map at different addresses, and nothing here
             * has one. */
            if (wait_started() && wait_call[wait_slot()] == nr) {
                if (*(volatile uint32_t*)a1 != (uint32_t)a3) {
                    wait_done();
                    return 0;                      /* woken */
                }
                if (wait_expired()) {
                    wait_done();
                    return (uint64_t)-110;         /* -ETIMEDOUT */
                }
                return wait_restart(args, nr, wait_deadline[wait_slot()]);
            }

            /* The comparison is the whole point of the interface, and
             * it is why futex has no race: between the caller deciding
             * to sleep and this check, the waker may already have run
             * and changed the value. If it has, do not sleep. */
            if (*(volatile uint32_t*)a1 != (uint32_t)a3) {
                ftrace_note('A', a1, (uint32_t)a3, 0);
                return (uint64_t)-11;              /* -EAGAIN */
            }
            ftrace_note('W', a1, (uint32_t)a3, args->a4 ? 1 : 0);

            if (args->a4) {
                const struct { uint64_t sec, nsec; }* ts =
                    (const void*)args->a4;
                uint64_t want;

                if (!user_range_ok(args->a4, sizeof(*ts)))
                    return (uint64_t)-14;          /* -EFAULT */
                if (absolute) {
                    /* Made relative against the clock it names; a
                     * deadline already gone is a zero timeout. */
                    uint64_t ns_s, ns_n, at, now;
                    clock64_read(((uint32_t)a2 & FUTEX_CLOCK_REALTIME)
                                     ? 0 : 1, &ns_s, &ns_n);
                    at  = ts->sec * 1000000000ull + ts->nsec;
                    now = ns_s * 1000000000ull + ns_n;
                    want = at > now
                         ? (at - now) / (1000000000ull / CLOCK64_HZ) : 0;
                } else {
                    want = ts->sec * CLOCK64_HZ
                         + ts->nsec / (1000000000ull / CLOCK64_HZ);
                }
                /* A deadline already past still gets one turn, so that
                 * a zero timeout polls once rather than reporting a
                 * timeout for a word it never looked at. */
                futex_waits++;

                /* Asleep on the word itself, with the deadline - so a
                 * wake releases exactly the waiters it names, and the
                 * clock ending the wait reads as -ETIMEDOUT rather than
                 * as a wake.
                 *
                 * It used to park on the shared poll key and re-check
                 * the word on every wake anywhere. That cannot honour a
                 * bitset, and it lost a FUTEX_WAKE that left the word
                 * unchanged: the waiter re-checked, saw the same value,
                 * and went back to sleep until its timeout. The old way
                 * stays as the fallback for when sleeping is refused -
                 * the timer masked, as in some bring-up layers. */
                if (signal_interrupts_wait())
                    return (uint64_t)-4;           /* -EINTR */
                frame_from_args(args, 0, &self);
                sched64_signal_restart(nr);
                if (sched64_block_until_ex(&self, a1, 0, (uint64_t)-110,
                                           clock64_ticks() + (want ? want : 1),
                                           bits, &next, &next_space,
                                           &next_fs)) {
                    vmspace64_switch(&next_space);
                    write_msr(0xC0000100u, next_fs);
                    sched64_resume(&next);         /* never returns */
                }
                return wait_restart(args, nr,
                                    clock64_ticks() + (want ? want : 1));
            }

            if (signal_interrupts_wait())
                return (uint64_t)-4;               /* -EINTR */

            futex_waits++;
            frame_from_args(args, 0, &self);
            sched64_signal_restart(nr);
            if (!sched64_block_until_ex(&self, a1, 0, 0, 0, bits,
                                        &next, &next_space, &next_fs))
                return (uint64_t)-35;              /* -EDEADLK */

            vmspace64_switch(&next_space);
            write_msr(0xC0000100u, next_fs);
            sched64_resume(&next);                 /* never returns */
        }

        if (op == FUTEX_WAKE) {
            int n = sched64_wake_futex(a1, (int)(uint32_t)a3, bits,
                        ((uint32_t)a2 & (uint32_t)FUTEX_PRIVATE_FLAG)
                            ? proc64_current_pid() : -1);
            futex_wakes += (uint64_t)n;
            ftrace_note('K', a1, user_range_ok(a1, 4)
                                     ? *(volatile uint32_t*)a1 : 0, n);
            return (uint64_t)n;
        }

        /* FUTEX_REQUEUE, FUTEX_WAIT_BITSET, priority inheritance and
         * the rest are not implemented; -ENOSYS is what lets a library
         * fall back rather than assume they worked. */
        return (uint64_t)-38;
    }

    case SYS64_RT_SIGACTION:
        /* Real since Milestone 58: a handler installed here is a handler
         * a fault will actually reach. */
        return (uint64_t)(int64_t)signal64_sigaction(
                   (int)a1, (const ksigaction64_t*)a2,
                   (ksigaction64_t*)a3);

    /* sigaltstack(ss, oss).
     *
     * Wine asks for one in init_thread_pipe, at every thread start, and
     * does not check the answer - so -ENOSYS here was invisible until a
     * thread overflowed its stack and the kernel tried to write the
     * signal frame below the stack pointer that had just faulted. See
     * signal64_deliver. */
    case SYS64_SIGALTSTACK:
        return (uint64_t)(int64_t)signal64_sigaltstack(
                   (const altstack64_t*)a1, (altstack64_t*)a2,
                   saved_user_rsp);

    case SYS64_RT_SIGRETURN: {
        registers64_t resumed;
        /* The frame sits on the thread's own stack, which is where the
         * handler is returning from. Resuming it is the same trick as
         * futex: this syscall does not return, the thread does. */
        signal64_sigreturn(saved_user_rsp, &resumed);
        /* The handler's mask is gone and the old one is back, so a
         * signal that arrived while it ran - blocked then - is taken
         * now, before the interrupted code runs another instruction. */
        deliver_pending(&resumed);
        /* The scheduler's saved copy for this task is stale now, and
         * harmlessly so: the next timer tick overwrites it from the
         * live frame before anything switches away. */
        sched64_resume(&resumed);                 /* never returns */
    }

    /* rt_sigprocmask(how, set, oldset, sigsetsize). Real now - see the
     * blocked sets in signal64.c. Unblocking something pending needs no
     * more than returning: the end of this syscall delivers it. */
    case SYS64_RT_SIGPROCMASK: {
        uint64_t set, old;
        int rc;

        if (a2 && !user_range_ok(a2, 8)) return (uint64_t)-14;  /* -EFAULT */
        if (a3 && !user_range_ok(a3, 8)) return (uint64_t)-14;
        if (a2) set = *(const uint64_t*)a2;
        rc = signal64_sigprocmask((int)a1, a2 ? &set : 0,
                                  a3 ? &old : 0, args->a4);
        if (rc) return (uint64_t)(int64_t)rc;
        if (a3) *(uint64_t*)a3 = old;
        return 0;
    }

    case SYS64_RT_SIGPENDING:
        if (a2 != 8) return (uint64_t)-22;                       /* -EINVAL */
        if (!user_range_ok(a1, 8)) return (uint64_t)-14;         /* -EFAULT */
        *(uint64_t*)a1 = signal64_sigpending();
        return 0;

    /* --- files ---------------------------------------------------- */

    case SYS64_OPEN: {
        char path[PROC64_PATH_MAX];
        int64_t e = abs_path((const char*)a1, path);
        if (e) return (uint64_t)e;
        return do_open(path, a2, (uint32_t)a3);
    }

    case SYS64_OPENAT: {
        /* openat(dirfd, path, flags, mode). glibc uses this in
         * preference to open(2).
         *
         * AT_FDCWD means "relative to the working directory", which is
         * now a thing this kernel has. A real dirfd - relative to some
         * other open directory - is answered for the case that actually
         * occurs, an absolute path, where the dirfd is ignored by
         * definition; anything else is -EBADF rather than silently
         * resolved against the wrong directory. */
        char path[PROC64_PATH_MAX];
        const char* given = (const char*)a2;
        int64_t e;

        if ((int64_t)(int32_t)a1 != AT_FDCWD_ && given && given[0] != '/')
            return (uint64_t)-9;                       /* -EBADF */

        e = abs_path(given, path);
        if (e) return (uint64_t)e;
        return do_open(path, a3, (uint32_t)args->a4);
    }

    /* chdir(path). Wine's first act on a prefix is to chdir into it, and
     * the 32-bit tree's log is full of "chdir to /disk/.wine : No such
     * file or directory" from before it had one. */
    case SYS64_CHDIR: {
        char path[PROC64_PATH_MAX];
        proc64_t* me = proc64_current();
        int node;
        int64_t e;

        if (!me) return (uint64_t)-2;
        e = abs_path((const char*)a1, path);
        if (e) return (uint64_t)e;

        node = ramfs64_lookup(path);
        if (node < 0) return (uint64_t)-2;             /* -ENOENT */
        if (!ramfs64_is_dir(node)) return (uint64_t)-20; /* -ENOTDIR */

        /* Stored as the canonical path built back up from the node, not
         * as the text the program supplied - so that getcwd after
         * chdir("a/../b") answers "/b", and after a chdir through a
         * symlink answers where it landed rather than how it got
         * there. */
        if (ramfs64_path(node, me->cwd, PROC64_PATH_MAX) < 0)
            return (uint64_t)-36;                      /* -ENAMETOOLONG */
        return 0;
    }

    case SYS64_FCHDIR: {
        proc64_t* me = proc64_current();
        if (!me) return (uint64_t)-2;
        if (a1 < 3 || a1 >= FD_MAX || !fds[a1].used) return (uint64_t)-9;
        if (!ramfs64_is_dir(fds[a1].node)) return (uint64_t)-20;
        if (ramfs64_path(fds[a1].node, me->cwd, PROC64_PATH_MAX) < 0)
            return (uint64_t)-36;
        return 0;
    }

    /* getcwd(buf, size). Returns the length including the NUL, which is
     * the kernel's contract and not glibc's - glibc returns the pointer
     * and gets the length from here. */
    case SYS64_GETCWD: {
        proc64_t* me = proc64_current();
        char* buf = (char*)a1;
        uint64_t n;

        if (!me || !buf) return (uint64_t)-14;         /* -EFAULT */
        n = kstrlen(me->cwd) + 1;
        if (a2 < n) return (uint64_t)-34;              /* -ERANGE */
        kmemcpy(buf, me->cwd, n);
        return n;
    }

    case SYS64_SYMLINK: {
        /* symlink(target, linkpath) - the target is not a path this
         * kernel resolves, so only the second argument is made
         * absolute. */
        char path[PROC64_PATH_MAX];
        int64_t e = abs_path((const char*)a2, path);
        if (e) return (uint64_t)e;
        e = ramfs64_symlink(path, (const char*)a1);
        return e < 0 ? (uint64_t)e : 0;
    }

    case SYS64_SYMLINKAT: {
        char path[PROC64_PATH_MAX];
        int64_t e;
        if ((int64_t)(int32_t)a2 != AT_FDCWD_
            && ((const char*)a3)[0] != '/') return (uint64_t)-9;
        e = abs_path((const char*)a3, path);
        if (e) return (uint64_t)e;
        e = ramfs64_symlink(path, (const char*)a1);
        return e < 0 ? (uint64_t)e : 0;
    }

    case SYS64_CLOSE:
        if (a1 < 3 || a1 >= FD_MAX || !fds[a1].used) return (uint64_t)-9;
        fd_release(a1);
        return 0;

    /* pipe2(int fds[2], flags). The wineserver's first act, and where
     * Milestone 73 stopped. glibc's pipe(2) is this with flags 0. */
    case SYS64_PIPE2: {
        int* out = (int*)a1;
        int p, rd, wr;

        if (!out) return (uint64_t)-14;                /* -EFAULT */

        p = pipe64_create();
        if (p < 0) return (uint64_t)-23;               /* -ENFILE */

        rd = fd_alloc(3);
        if (rd < 0) { pipe64_unref(p, 0, 0); return (uint64_t)-24; }
        /* Claimed before the second allocation, or both ends come back
         * as the same descriptor. */
        fd_init_pipe(rd, p, -1, (a2 & O_NONBLOCK) != 0, (a2 & O_CLOEXEC) != 0);

        wr = fd_alloc(3);
        if (wr < 0) { fd_release(rd); return (uint64_t)-24; }
        fd_init_pipe(wr, -1, p, (a2 & O_NONBLOCK) != 0, (a2 & O_CLOEXEC) != 0);

        out[0] = rd;
        out[1] = wr;
        pipes_made++;
        return 0;
    }

    /* --- the listening socket (Milestone 75) ---------------------- *
     *
     * A socketpair is two ends handed to somebody who already holds
     * both. These five calls are the other arrangement: a name in the
     * filesystem that two processes which have never met can find, a
     * queue of callers waiting at it, and an accept that makes a fresh
     * crossed pair per caller. Once the pair exists it is the descriptor
     * layer from Milestone 74 and nothing here is involved again. */
    case SYS64_SOCKET: {
        int s, fd;

        if (a1 == AF_NETLINK_) {
            /* SOCK_RAW or SOCK_DGRAM, which Linux treats alike here;
             * only the route family. */
            if ((a2 & 0xFF) != 3 && (a2 & 0xFF) != 2) return (uint64_t)-94;
            if (a3 != 0) return (uint64_t)-93;         /* -EPROTONOSUPPORT */
            fd = fd_alloc(3);
            if (fd < 0) return (uint64_t)-24;
            fds[fd].kind     = FD64_NETLINK;
            fds[fd].node     = -1;
            fds[fd].pos      = 0;
            fds[fd].rx       = -1;
            fds[fd].tx       = -1;
            fds[fd].sock     = -1;
            fds[fd].sigmask  = 0;
            fds[fd].nonblock = (a2 & O_NONBLOCK) != 0;
            fds[fd].cloexec  = (a2 & O_CLOEXEC) != 0;
            fds[fd].used     = 1;
            return (uint64_t)fd;
        }
        if (a1 == 2) {                                 /* AF_INET */
            int type = (int)(a2 & 0xFF);
            if (type != 1 && type != 2) return (uint64_t)-94; /* -ESOCKTNOSUPPORT */
            if (a3 != 0 && !(type == 1 && a3 == 6) && !(type == 2 && a3 == 17))
                return (uint64_t)-93;                  /* -EPROTONOSUPPORT */
            s = inet64_socket(type == 1 ? INET64_STREAM : INET64_DGRAM);
            if (s < 0) return (uint64_t)(int64_t)s;
            fd = fd_alloc(3);
            if (fd < 0) { inet64_unref(s); return (uint64_t)-24; }
            fds[fd].kind     = FD64_INET;
            fds[fd].node     = -1;
            fds[fd].pos      = 0;
            fds[fd].rx       = -1;
            fds[fd].tx       = -1;
            fds[fd].sock     = s;
            fds[fd].sigmask  = 0;
            fds[fd].nonblock = (a2 & O_NONBLOCK) != 0;
            fds[fd].cloexec  = (a2 & O_CLOEXEC) != 0;
            fds[fd].used     = 1;
            return (uint64_t)fd;
        }
        if (a1 != AF_UNIX_) return (uint64_t)-97;      /* -EAFNOSUPPORT */
        if ((int)(a2 & 0xFF) != SOCK_STREAM_) return (uint64_t)-94;

        s = sock64_create();
        if (s < 0) return (uint64_t)-23;               /* -ENFILE */
        fd = fd_alloc(3);
        if (fd < 0) { sock64_destroy(s); return (uint64_t)-24; }

        fd_adopt_pipe(fd, -1, -1, s,
                      (a2 & O_NONBLOCK) != 0, (a2 & O_CLOEXEC) != 0);
        sockets_made++;
        return (uint64_t)fd;
    }

    /* bind(fd, addr, addrlen). The name becomes a node in the
     * filesystem, and it is the node rather than the text that
     * identifies the socket - so a client that reaches it by a different
     * but equivalent path finds the same listener. */
    case SYS64_BIND: {
        const sockaddr_un64_t* addr = (const sockaddr_un64_t*)a2;
        char path[PROC64_PATH_MAX];
        int64_t e;
        int node;

        if (a1 >= FD_MAX || !fds[a1].used) return (uint64_t)-9;
        if (fds[a1].kind == FD64_INET) {
            uint32_t ip; uint16_t port;
            int64_t e2 = inet_addr_in(a2, a3, &ip, &port);
            if (e2) return (uint64_t)e2;
            return (uint64_t)(int64_t)inet64_bind(fds[a1].sock, ip, port);
        }
        if (fds[a1].kind == FD64_NETLINK) {
            /* The groups are remembered and nothing is ever sent to
             * them; the port is always the process's own pid. */
            if (!addr || a3 < 12 || !user_range_ok(a2, 12)) return (uint64_t)-22;
            fds[a1].sigmask = *(const uint32_t*)((const uint8_t*)a2 + 8);
            return 0;
        }
        if (fds[a1].kind != FD64_SOCKET || fds[a1].sock < 0)
            return (uint64_t)-88;                      /* -ENOTSOCK */
        if (!addr || addr->sun_family != AF_UNIX_) return (uint64_t)-22;

        e = abs_path(addr->sun_path, path);
        if (e) return (uint64_t)e;

        /* Already there. Wine unlinks a stale socket before binding and
         * treats -EADDRINUSE as "somebody else got the lock", so this
         * has to be the error rather than a silent replacement. */
        if (ramfs64_lookup_nofollow(path) >= 0) return (uint64_t)-98;

        node = ramfs64_create(path, 0);
        if (node < 0) return (uint64_t)-28;            /* -ENOSPC */
        ramfs64_set_device(node, RAMFS64_DEV_SOCK);
        ramfs64_set_mode(node, 0755);

        return (uint64_t)sock64_bind(fds[a1].sock, node);
    }

    case SYS64_LISTEN:
        if (a1 >= FD_MAX || !fds[a1].used) return (uint64_t)-9;
        if (fds[a1].kind == FD64_INET)
            return (uint64_t)(int64_t)inet64_listen(fds[a1].sock);
        if (fds[a1].kind != FD64_SOCKET || fds[a1].sock < 0)
            return (uint64_t)-88;
        return (uint64_t)sock64_listen(fds[a1].sock, (int)a2);

    /* connect(fd, addr, addrlen).
     *
     * Completes immediately or not at all: the pair is made here and the
     * far half left on the listener's queue, so there is no state in
     * which a connection is half open. Linux can return -EINPROGRESS on
     * a non-blocking socket; nothing here ever does, which is a
     * simplification rather than a lie - the connection really is
     * established when this returns 0. */
    case SYS64_CONNECT: {
        const sockaddr_un64_t* addr = (const sockaddr_un64_t*)a2;
        char path[PROC64_PATH_MAX];
        int64_t e;
        int node, listener, rx = -1, tx = -1, rc;

        if (a1 >= FD_MAX || !fds[a1].used) return (uint64_t)-9;
        if (fds[a1].kind == FD64_INET) {
            uint32_t ip; uint16_t port;
            int was = inet64_connecting(fds[a1].sock);
            int64_t e2 = inet_addr_in(a2, a3, &ip, &port);
            if (e2) return (uint64_t)e2;
            rc = inet64_connect(fds[a1].sock, ip, port);
            /* Said once per connection - on the first call, not each
             * time a blocked connect is run again - because "did the
             * program even try" is the first question about a network
             * that seems not to work. */
            if (!was) {
                serial64_puts("NOVARIS64: [inet] pid ");
                serial64_putdec((uint64_t)proc64_current_pid());
                serial64_puts(inet64_type(fds[a1].sock) == INET64_DGRAM
                              ? " udp connect " : " tcp connect ");
                for (int b = 3; b >= 0; b--) {
                    serial64_putdec((ip >> (b * 8)) & 0xFF);
                    if (b) serial64_putc('.');
                }
                serial64_putc(':');
                serial64_putdec(port);
                serial64_puts(rc == 0 ? " ok\n" : rc == -115 ? " started\n"
                                                         : " failed\n");
            }
            /* A non-blocking TCP connect never finishes in the call on
             * Linux, however fast the handshake: it is EINPROGRESS, and
             * poll's POLLOUT says when it is done. Here the handshake
             * can complete inside the call - QEMU's network answers in
             * microseconds - and returning 0 for that is what stopped
             * Chromium's first page load. Wine's server takes an
             * immediate 0 as "connected" and posts no FD_CONNECT, and
             * Chromium, which had already been told WSAEWOULDBLOCK by
             * its own non-blocking connect, waited on the event, found
             * no FD_CONNECT bit in it, and hit NOTREACHED in
             * tcp_socket_win.cc. */
            if (rc == 0 && !was && fds[a1].nonblock &&
                inet64_type(fds[a1].sock) == INET64_STREAM) {
                inet_fd_sync((int)a1);
                return (uint64_t)-115;                 /* -EINPROGRESS */
            }
            if (rc == -115) {
                /* A second connect on a non-blocking socket still
                 * shaking hands is -EALREADY, the first -EINPROGRESS. */
                if (fds[a1].nonblock) return (uint64_t)(was ? -114 : -115);
                return inet_block(args, nr);
            }
            if (rc == 0) inet_fd_sync((int)a1);
            return (uint64_t)(int64_t)rc;
        }
        if (fds[a1].kind != FD64_SOCKET || fds[a1].sock < 0)
            return (uint64_t)-88;
        if (!addr || addr->sun_family != AF_UNIX_) return (uint64_t)-22;

        e = abs_path(addr->sun_path, path);
        if (e) return (uint64_t)e;

        node = ramfs64_lookup_nofollow(path);
        if (node < 0) return (uint64_t)-2;             /* -ENOENT */
        if (ramfs64_device(node) != RAMFS64_DEV_SOCK)
            return (uint64_t)-111;                     /* -ECONNREFUSED */

        listener = sock64_listener_for_node(node);
        if (listener < 0) return (uint64_t)-111;

        rc = sock64_connect(fds[a1].sock, listener, &rx, &tx);
        if (rc != 0) return (uint64_t)(int64_t)rc;

        /* The caller's descriptor stops being a bare socket and becomes
         * a connection. The references were taken by sock64_connect. */
        fds[a1].rx = rx;
        fds[a1].tx = tx;

        /* A server parked in accept is waiting on exactly this. */
        sched64_wake(sock64_wait_key(listener), SCHED64_MAX_TASKS);
        return 0;
    }

    /* accept4(fd, addr, addrlen, flags), and accept(2) which is the same
     * call with no flags. Blocks when the queue is empty, and is
     * restarted rather than resumed for the same reason a pipe read is:
     * the descriptor it must return was not known when the caller
     * blocked. */
    case SYS64_ACCEPT:
    case SYS64_ACCEPT4: {
        int rx = -1, tx = -1, nfd, rc, flags;
        registers64_t self, next;
        vmspace64_t next_space;
        uint64_t next_fs;

        if (a1 >= FD_MAX || !fds[a1].used) return (uint64_t)-9;
        flags = (nr == SYS64_ACCEPT4) ? (int)args->a4 : 0;
        if (fds[a1].kind == FD64_INET) {
            int ns = inet64_accept(fds[a1].sock);
            uint32_t ip = 0; uint16_t port = 0;
            if (ns == -11) {
                if (fds[a1].nonblock) return (uint64_t)-11;
                return inet_block(args, nr);
            }
            if (ns < 0) return (uint64_t)(int64_t)ns;
            nfd = fd_alloc(3);
            if (nfd < 0) { inet64_unref(ns); return (uint64_t)-24; }
            fds[nfd].kind     = FD64_INET;
            fds[nfd].node     = -1;
            fds[nfd].pos      = 0;
            fds[nfd].rx       = -1;
            fds[nfd].tx       = -1;
            fds[nfd].sock     = ns;
            fds[nfd].sigmask  = 0;
            fds[nfd].nonblock = (flags & O_NONBLOCK) != 0;
            fds[nfd].cloexec  = (flags & O_CLOEXEC) != 0;
            fds[nfd].used     = 1;
            inet_fd_sync(nfd);
            inet64_peer(ns, &ip, &port);
            if (a2 && a3) {
                int64_t e2 = inet_addr_out(a2, a3, ip, port);
                if (e2) return (uint64_t)e2;
            }
            return (uint64_t)nfd;
        }
        if (fds[a1].kind != FD64_SOCKET || fds[a1].sock < 0)
            return (uint64_t)-88;

        rc = sock64_accept(fds[a1].sock, &rx, &tx);

        if (rc == -11) {                               /* -EAGAIN */
            if (fds[a1].nonblock) return (uint64_t)-11;
            if (signal_interrupts_wait()) return (uint64_t)-4;  /* -EINTR */

            frame_from_args(args, nr, &self);
            self.rip = args->ret_rip - 2;
            if (!sched64_block_current(&self, sock64_wait_key(fds[a1].sock),
                                       nr, &next, &next_space, &next_fs))
                return (uint64_t)-11;
            vmspace64_switch(&next_space);
            write_msr(0xC0000100u, next_fs);
            sched64_resume(&next);                     /* never returns */
        }
        if (rc != 0) return (uint64_t)(int64_t)rc;

        nfd = fd_alloc(3);
        if (nfd < 0) {
            /* Nowhere to put it. The connection is already made, so the
             * ends have to be released rather than dropped - the caller
             * at the far side is entitled to find out. */
            pipe64_unref(rx, 1, 0);
            pipe64_unref(tx, 0, 1);
            return (uint64_t)-24;                      /* -EMFILE */
        }
        /* A connected socket rather than a plain pipe, because
         * setsockopt and shutdown are still asked about it. Adopted, not
         * referenced: sock64_connect already counted these. */
        fd_adopt_pipe(nfd, rx, tx, -1,
                      (flags & O_NONBLOCK) != 0, (flags & O_CLOEXEC) != 0);
        fds[nfd].kind = FD64_SOCKET;

        /* The peer of a Unix socket has no address to report, and Linux
         * says so by setting the returned length to the family alone. */
        if (a3) *(uint32_t*)a3 = 2;
        return (uint64_t)nfd;
    }

    /* --- sendmsg and recvmsg, and the descriptors they carry --------- *
     *
     * SCM_RIGHTS is how Wine passes handles. Every Windows object a
     * process holds is, underneath, a file descriptor the wineserver
     * handed it over this socket - so this is not one more syscall, it
     * is the mechanism the whole Windows side is built on.
     *
     * What travels is the descriptor, not the number. The sender names
     * one of its own; the receiver gets the thing that number referred
     * to, at a number the receiver picks. That is the first operation in
     * this tree that touches two processes' descriptor tables, and the
     * reason it can be written at all is that a descriptor here is a
     * small record - a kind, a node or a pair of pipes - rather than a
     * pointer into the owner. */
    /* sendto(fd, buf, len, flags, addr, addrlen) and recvfrom: only a
     * route socket answers them. A connected stream socket would take
     * them too on Linux, but nothing here has asked. */
    case SYS64_SENDTO:
        if (a1 >= FD_MAX || !fds[a1].used) return (uint64_t)-9;
        if (fds[a1].kind == FD64_INET && inet64_type(fds[a1].sock) == INET64_DGRAM) {
            uint32_t ip = 0; uint16_t port = 0;
            if (args->a5) {
                int64_t e2 = inet_addr_in(args->a5, args->a6, &ip, &port);
                if (e2) return (uint64_t)e2;
            }
            if (a3 && !user_range_ok(a2, a3)) return (uint64_t)-14;
            return (uint64_t)inet64_sendto(fds[a1].sock, (const void*)a2, a3,
                                           ip, port);
        }
        if (fds[a1].kind == FD64_INET && !fd_is_stream((int)a1))
            return (uint64_t)-107;                     /* -ENOTCONN */
        if (fds[a1].kind == FD64_NETLINK)
            return (uint64_t)nl_send((int)a1, (const void*)a2, a3);
        /* A connected stream socket ignores the address, and send(2) is
         * sendto with none: both are write(2) with flags. */
        if (fd_is_stream((int)a1)) {
            iovec64_t one = { (void*)a2, a3 };
            if (args->a4 & 0x40) {                     /* MSG_DONTWAIT */
                int64_t w = do_pipe_write((int)a1, (const void*)a2, a3);
                return (uint64_t)w;
            }
            return (uint64_t)stream_write(args, nr, (int)a1, &one, 1);
        }
        return (uint64_t)-88;                          /* -ENOTSOCK */

    case SYS64_RECVFROM: {
        uint32_t nlen = 0;
        int64_t r;
        if (a1 >= FD_MAX || !fds[a1].used) return (uint64_t)-9;
        if (fds[a1].kind == FD64_INET && inet64_type(fds[a1].sock) == INET64_DGRAM) {
            uint32_t ip = 0; uint16_t port = 0;
            int64_t rr;
            if (a3 && !user_range_ok(a2, a3)) return (uint64_t)-14;
            rr = inet_dgram_read(args, nr, (int)a1, (void*)a2, a3,
                                 (args->a4 & 0x40) != 0, &ip, &port);
            if (rr >= 0 && args->a5) {
                int64_t e2 = inet_addr_out(args->a5, args->a6, ip, port);
                if (e2) return (uint64_t)e2;
            }
            return (uint64_t)rr;
        }
        if (fds[a1].kind == FD64_INET && !fd_is_stream((int)a1))
            return (uint64_t)-107;
        /* recv(2) is recvfrom with no address, and on a connected stream
         * socket it is read(2) with flags - end of file included, which
         * is how a peer learns the other end died. */
        if (fds[a1].kind != FD64_NETLINK) {
            int64_t rr;
            int saved;
            if (!fd_is_stream((int)a1)) return (uint64_t)-88; /* -ENOTSOCK */
            if (args->a6 && user_range_ok(args->a6, 4)) *(uint32_t*)args->a6 = 0;
            /* MSG_DONTWAIT is this one call non-blocking - and a call
             * that would block returns here rather than parking, so the
             * flag is put back on the way out either way. MSG_PEEK
             * leaves what it read where it was. */
            saved = fds[a1].nonblock;
            if (args->a4 & 0x40) fds[a1].nonblock = 1;
            rr = do_pipe_read_ex(args, nr, (int)a1, (void*)a2, a3,
                                 (args->a4 & 0x2) != 0);
            fds[a1].nonblock = saved;
            return (uint64_t)rr;
        }
        if (args->a6) {
            if (!user_range_ok(args->a6, 4)) return (uint64_t)-14;
            nlen = *(uint32_t*)args->a6;
        }
        r = nl_recv(args, nr, (int)a1, (void*)a2, a3, args->a4,
                    (void*)args->a5, args->a6 ? &nlen : 0, 0);
        if (r >= 0 && args->a6) *(uint32_t*)args->a6 = nlen;
        return (uint64_t)r;
    }

    case SYS64_SENDMSG: {
        const msghdr64_t* msg = (const msghdr64_t*)a2;
        fdpass64_t carried[8];
        int ncarried = 0;
        int64_t total = 0;

        if (a1 < FD_MAX && fds[a1].used && fds[a1].kind == FD64_NETLINK) {
            if (!msg || !user_range_ok(a2, sizeof(*msg)) || !msg->msg_iovlen)
                return (uint64_t)-22;
            return (uint64_t)nl_send((int)a1, msg->msg_iov[0].iov_base,
                                     msg->msg_iov[0].iov_len);
        }
        if (fd_is_inet(a1) && inet64_type(fds[a1].sock) == INET64_DGRAM) {
            if (!msg || !user_range_ok(a2, sizeof(*msg))) return (uint64_t)-14;
            return (uint64_t)inet_sendmsg_dgram((int)a1, msg);
        }

        /* Said out loud while tracing, because "bad file descriptor" is
         * the same answer to four different questions and the useful
         * one is which. */
        if (a1 >= FD_MAX || !fds[a1].used) {
            if (trace) { serial64_puts("\nNOVARIS64: [sendmsg] fd ");
                         serial64_putdec(a1);
                         serial64_puts(" is not open\n"); }
            return (uint64_t)-9;
        }
        if (!fd_is_stream(a1)) {
            if (trace) { serial64_puts("\nNOVARIS64: [sendmsg] fd ");
                         serial64_putdec(a1);
                         serial64_puts(" kind "); serial64_putdec(fds[a1].kind);
                         serial64_puts(" is not a stream\n"); }
            return (uint64_t)-88;                      /* -ENOTSOCK */
        }
        if (!msg) return (uint64_t)-14;
        if (fds[a1].tx < 0) {
            if (trace) { serial64_puts("\nNOVARIS64: [sendmsg] fd ");
                         serial64_putdec(a1);
                         serial64_puts(" has no write end (rx ");
                         serial64_putdec((uint64_t)(int64_t)fds[a1].rx);
                         serial64_puts(")\n"); }
            return (uint64_t)-9;
        }

        /* The control data first, because a failure here must not send
         * half a message: the descriptors and the bytes they describe
         * have to arrive together or not at all. */
        if (msg->msg_control && msg->msg_controllen >= sizeof(cmsghdr64_t)) {
            const uint8_t* base = (const uint8_t*)msg->msg_control;
            uint64_t off = 0;

            while (off + sizeof(cmsghdr64_t) <= msg->msg_controllen) {
                const cmsghdr64_t* c = (const cmsghdr64_t*)(base + off);
                if (c->cmsg_len < sizeof(cmsghdr64_t)) break;
                if (c->cmsg_level == SOL_SOCKET_ && c->cmsg_type == SCM_RIGHTS_) {
                    const int* sent = (const int*)(base + off + CMSG64_ALIGN(sizeof(cmsghdr64_t)));
                    uint64_t bytes = c->cmsg_len - CMSG64_ALIGN(sizeof(cmsghdr64_t));
                    int n = (int)(bytes / sizeof(int));

                    if (n > (int)(sizeof(carried)/sizeof(carried[0])))
                        return (uint64_t)-22;
                    for (int k = 0; k < n; k++) {
                        int sfd = sent[k];
                        if (sfd < 0 || sfd >= FD_MAX || !fds[sfd].used) {
                            /* The descriptor being *sent*, not the one
                             * being sent down. Distinguished because
                             * both are EBADF and Wine reports the call,
                             * so the message names the socket and says
                             * nothing about the passenger. */
                            if (trace) {
                                serial64_puts("\nNOVARIS64: [sendmsg] fd ");
                                serial64_putdec(a1);
                                serial64_puts(" cannot carry fd ");
                                serial64_putdec((uint64_t)(int64_t)sfd);
                                serial64_puts(": not open\n");
                            }
                            return (uint64_t)-9;       /* -EBADF */
                        }
                        /* A listening or unconnected socket carries
                         * state this record cannot describe, and Wine
                         * never sends one. Refused rather than sent as
                         * something subtly different. */
                        if (fds[sfd].kind == FD64_SOCKET && fds[sfd].sock >= 0)
                            return (uint64_t)-22;      /* -EINVAL */

                        carried[ncarried].kind = fds[sfd].kind;
                        carried[ncarried].node = fds[sfd].node;
                        carried[ncarried].pos  = fds[sfd].pos;
                        carried[ncarried].rx   = fds[sfd].rx;
                        carried[ncarried].tx   = fds[sfd].tx;
                        /* The inet socket, epoll set or eventfd behind
                         * it. An eventfd used to travel as -1 and arrive
                         * as a counter that was no counter. */
                        carried[ncarried].sock = (fds[sfd].kind == FD64_INET ||
                                                  fds[sfd].kind == FD64_EPOLL ||
                                                  fds[sfd].kind == FD64_EVENTFD)
                                               ? fds[sfd].sock : -1;
                        /* O_NONBLOCK belongs to the open file on Linux,
                         * so a passed descriptor arrives with it. Wine's
                         * server makes its sockets non-blocking and
                         * hands them to the client, whose first peek
                         * at a quiet connection blocked forever when it
                         * arrived without it - and Chromium's request
                         * was never sent. */
                        carried[ncarried].nonblock = fds[sfd].nonblock;
                        if (fds[sfd].kind == FD64_INET)
                            inet64_ref(fds[sfd].sock);
                        if (fds[sfd].kind == FD64_EPOLL)
                            epoll64_ref(fds[sfd].sock);
                        if (fds[sfd].kind == FD64_EVENTFD)
                            syscall64_eventfd_ref(fds[sfd].sock);
                        /* Referenced for the receiver now. The sender is
                         * free to close its own copy the moment this
                         * returns - and does - so a reference taken only
                         * on arrival would be taken on a pipe that had
                         * already been given back. */
                        if (fds[sfd].kind == FD64_FILE) {
                            ramfs64_ref_node(fds[sfd].node);
                            if (fds[sfd].node >= 0 &&
                                ramfs64_device(fds[sfd].node) == RAMFS64_DEV_WM &&
                                fds[sfd].pos)
                                wmdev64_ref((int)fds[sfd].pos - 1);
                        }
                        else {
                            pipe64_ref(fds[sfd].rx, 1, 0);
                            pipe64_ref(fds[sfd].tx, 0, 1);
                        }
                        ncarried++;
                    }
                }
                if (c->cmsg_len == 0) break;
                off += CMSG64_ALIGN(c->cmsg_len);
            }
        }

        if (ncarried && !pipe64_send_fds(fds[a1].tx, carried, ncarried)) {
            /* Undone the same way it was done. The loop above takes a
             * node reference for a file and a pipe reference for
             * anything else, so releasing everything as a pipe leaks the
             * node and gives back ends that were never taken. */
            for (int k = 0; k < ncarried; k++) syscall64_fdpass_release(&carried[k]);
            /* Worth a line whether or not tracing is on. Wine's
             * send_fd() treats anything but success as fatal, and the
             * receiving wineserver has no way to tell a descriptor that
             * was never sent from one that arrived: it records the
             * server side as -1 and answers the next init_thread with
             * STATUS_TOO_MANY_OPENED_FILES, several layers away from
             * here. */
            serial64_puts("NOVARIS64: [fdpass] queue full on fd ");
            serial64_putdec(a1);
            serial64_puts(", ");
            serial64_putdec((uint64_t)ncarried);
            serial64_puts(" descriptors refused\n");
            return (uint64_t)-11;                      /* -EAGAIN */
        }

        for (uint64_t i = 0; i < msg->msg_iovlen; i++) {
            const iovec64_t* v = &msg->msg_iov[i];
            int64_t w;
            if (!v->iov_len) continue;
            w = do_pipe_write((int)a1, v->iov_base, v->iov_len);
            if (w < 0) return (uint64_t)w;
            total += w;
            if ((uint64_t)w < v->iov_len) break;        /* a short write */
        }
        sendmsgs++;
        return (uint64_t)total;
    }

    /* sendmmsg(fd, msgvec, vlen, flags): glibc's resolver sends the A
     * and AAAA questions together with it. UDP only - it is what
     * anything here would use it for. */
    case SYS64_SENDMMSG: {
        typedef struct { msghdr64_t hdr; uint32_t len; uint32_t pad; } mmsg64_t;
        mmsg64_t* v = (mmsg64_t*)a2;
        uint64_t sent = 0;
        if (!fd_is_inet(a1) || inet64_type(fds[a1].sock) != INET64_DGRAM)
            return (uint64_t)-38;                      /* -ENOSYS */
        if (a3 > 1024) a3 = 1024;
        if (a3 && !user_range_ok(a2, a3 * sizeof(mmsg64_t))) return (uint64_t)-14;
        for (uint64_t i = 0; i < a3; i++) {
            int64_t w = inet_sendmsg_dgram((int)a1, &v[i].hdr);
            if (w < 0) return sent ? sent : (uint64_t)w;
            v[i].len = (uint32_t)w;
            sent++;
        }
        return sent;
    }

    case SYS64_RECVMSG: {
        msghdr64_t* msg = (msghdr64_t*)a2;
        fdpass64_t got[8];
        int ngot, installed = 0;
        int64_t total = 0;

        if (fd_is_inet(a1) && inet64_type(fds[a1].sock) == INET64_DGRAM) {
            static uint8_t dg[1472];
            uint32_t ip = 0; uint16_t port = 0;
            int64_t rr, left;
            if (!msg || !user_range_ok(a2, sizeof(*msg))) return (uint64_t)-14;
            rr = inet_dgram_read(args, nr, (int)a1, dg, sizeof(dg),
                                 (a3 & 0x40) != 0, &ip, &port);
            if (rr < 0) return (uint64_t)rr;
            left = rr;
            for (uint64_t i = 0; i < msg->msg_iovlen && left > 0; i++) {
                uint64_t take = msg->msg_iov[i].iov_len;
                if (take > (uint64_t)left) take = (uint64_t)left;
                if (take && !user_range_ok((uint64_t)msg->msg_iov[i].iov_base, take))
                    return (uint64_t)-14;
                kmemcpy(msg->msg_iov[i].iov_base, dg + (rr - left), take);
                left -= (int64_t)take;
            }
            if (msg->msg_name) {
                uint32_t nl = msg->msg_namelen;
                inet_addr_out((uint64_t)msg->msg_name, (uint64_t)&nl, ip, port);
                msg->msg_namelen = nl;
            }
            msg->msg_controllen = 0;
            msg->msg_flags = left > 0 ? 0x20 : 0;          /* MSG_TRUNC */
            return (uint64_t)(rr - left);
        }
        if (fd_is_inet(a1) && !fd_is_stream((int)a1)) return (uint64_t)-107;

        if (a1 < FD_MAX && fds[a1].used && fds[a1].kind == FD64_NETLINK) {
            uint32_t nlen, mflags = 0;
            int64_t r;
            if (!msg || !user_range_ok(a2, sizeof(*msg)) || !msg->msg_iovlen)
                return (uint64_t)-22;
            nlen = msg->msg_name ? msg->msg_namelen : 0;
            r = nl_recv(args, nr, (int)a1, msg->msg_iov[0].iov_base,
                        msg->msg_iov[0].iov_len, a3, msg->msg_name, &nlen,
                        &mflags);
            if (r < 0) return (uint64_t)r;
            msg->msg_namelen    = nlen;
            msg->msg_flags      = mflags;
            msg->msg_controllen = 0;
            return (uint64_t)r;
        }

        if (a1 >= FD_MAX || !fds[a1].used) return (uint64_t)-9;
        if (!fd_is_stream(a1)) return (uint64_t)-88;
        if (!msg) return (uint64_t)-14;
        if (fds[a1].rx < 0) return (uint64_t)-9;

        /* The bytes first, and through the same path an ordinary read
         * takes - so an empty connection blocks and is restarted here
         * exactly as it is there, rather than having a second, subtly
         * different waiting rule. */
        /* MSG_DONTWAIT and MSG_PEEK as recvfrom takes them. A peek
         * fills the first vector only: what Wine's try_recv peeks with
         * is one byte in one buffer. */
        {
            int saved = fds[a1].nonblock, peek = (a3 & 0x2) != 0;
            if (a3 & 0x40) fds[a1].nonblock = 1;
            for (uint64_t i = 0; i < msg->msg_iovlen; i++) {
                const iovec64_t* v = &msg->msg_iov[i];
                int64_t r;
                if (!v->iov_len) continue;
                r = do_pipe_read_ex(args, nr, (int)a1, v->iov_base, v->iov_len, peek);
                if (r < 0) { fds[a1].nonblock = saved; return (uint64_t)r; }
                total += r;
                if (r == 0 || peek) break;              /* end of file */
                if ((uint64_t)r < v->iov_len) break;
            }
            fds[a1].nonblock = saved;
        }

        msg->msg_flags = 0;
        msg->msg_namelen = 0;

        ngot = pipe64_recv_fds(fds[a1].rx, got, 8);
        /* A receiver that asked for ancillary data, got bytes, and got no
         * descriptor.
         *
         * wineserver's receive_fd() reads exactly one `struct send_fd`
         * - eight bytes - and expects the descriptor those bytes
         * describe to arrive with them. When it does not, the server
         * records the server side as -1, and the next init_thread on
         * that thread answers STATUS_TOO_MANY_OPENED_FILES: the failure
         * surfaces as NtCreateUserProcess refusing to start explorer.exe,
         * with nothing in between naming a descriptor.
         *
         * So the anomaly is worth a line by itself. Silence here means
         * every receiver that wanted an fd got one, and the explorer
         * failure is somewhere else entirely. */
        if (ngot == 0 && total > 0 && msg->msg_control
                && msg->msg_controllen >= sizeof(cmsghdr64_t)) {
            serial64_puts("NOVARIS64: [fdrecv] pid ");
            serial64_putdec((uint64_t)proc64_current_pid());
            serial64_puts(" fd ");
            serial64_putdec(a1);
            serial64_puts(": ");
            serial64_putdec((uint64_t)total);
            serial64_puts(" bytes, no descriptor\n");
        }
        if (ngot > 0 && !msg->msg_control) {
            serial64_puts("NOVARIS64: [fdrecv] pid ");
            serial64_putdec((uint64_t)proc64_current_pid());
            serial64_puts(" fd ");
            serial64_putdec(a1);
            serial64_puts(": ");
            serial64_putdec((uint64_t)ngot);
            serial64_puts(" descriptors dropped, receiver asked for none\n");
        }
        if (ngot > 0 && msg->msg_control) {
            uint8_t* base = (uint8_t*)msg->msg_control;
            cmsghdr64_t* c = (cmsghdr64_t*)base;
            int* out = (int*)(base + CMSG64_ALIGN(sizeof(cmsghdr64_t)));
            uint64_t need = CMSG64_ALIGN(sizeof(cmsghdr64_t))
                          + (uint64_t)ngot * sizeof(int);

            if (msg->msg_controllen < need) {
                /* No room. The descriptors are already the receiver's -
                 * the sender gave them away - so they are closed rather
                 * than lost, and MSG_CTRUNC says what happened. */
                for (int k = 0; k < ngot; k++) syscall64_fdpass_release(&got[k]);
                msg->msg_flags = MSG_CTRUNC_;
                msg->msg_controllen = 0;
            } else {
                for (int k = 0; k < ngot; k++) {
                    int nfd = fd_alloc(3);
                    if (nfd < 0) {
                        syscall64_fdpass_release(&got[k]);
                        msg->msg_flags = MSG_CTRUNC_;
                        continue;
                    }
                    /* Adopted: the reference sendmsg took on this
                     * receiver's behalf is the one being installed. */
                    fds[nfd].kind     = got[k].kind;
                    fds[nfd].node     = got[k].node;
                    fds[nfd].pos      = got[k].pos;
                    fds[nfd].rx       = got[k].rx;
                    fds[nfd].tx       = got[k].tx;
                    fds[nfd].sock     = (got[k].kind == FD64_INET ||
                                         got[k].kind == FD64_EPOLL ||
                                         got[k].kind == FD64_EVENTFD)
                                      ? got[k].sock : -1;
#ifdef CHROME64_STALL_SECS
                    if (got[k].kind == FD64_INET && inet64_watched(got[k].sock)) {
                        serial64_puts("NOVARIS64: [inet-pass] pid ");
                        serial64_putdec((uint64_t)proc64_current_pid());
                        serial64_puts(" received sock ");
                        serial64_putdec((uint64_t)got[k].sock);
                        serial64_puts(" as fd ");
                        serial64_putdec((uint64_t)nfd);
                        serial64_puts(got[k].rx >= 0 ? " with its pipes\n" : " without pipes\n");
                    }
#endif
                    fds[nfd].nonblock = got[k].nonblock;
                    fds[nfd].cloexec  = (a3 & MSG_CMSG_CLOEXEC_) ? 1 : 0;
                    fds[nfd].used     = 1;
                    out[installed++]  = nfd;
                }
                c->cmsg_len   = CMSG64_ALIGN(sizeof(cmsghdr64_t))
                              + (uint64_t)installed * sizeof(int);
                c->cmsg_level = SOL_SOCKET_;
                c->cmsg_type  = SCM_RIGHTS_;
                msg->msg_controllen = installed ? c->cmsg_len : 0;
            }
        } else {
            msg->msg_controllen = 0;
        }

        recvmsgs++;
        fds_passed += (uint64_t)installed;
        return (uint64_t)total;
    }

    /* shutdown(fd, how). 0 = no more reading, 1 = no more writing,
     * 2 = both. Dropping the end is the whole of it: a writer whose
     * reader has shut down gets -EPIPE, which is how the far side finds
     * out, and that is the machinery Milestone 74 already built. */
    case SYS64_SHUTDOWN: {
        int rx, tx;
        if (a1 >= FD_MAX || !fds[a1].used) return (uint64_t)-9;
        /* The socket's, not this descriptor's: shutdown says the
         * connection is finished sending, however many names it has. */
        if (fds[a1].kind == FD64_INET)
            return (uint64_t)(int64_t)inet64_shutdown(fds[a1].sock, (int)a2);
        if (!fd_is_stream(a1)) return (uint64_t)-88;

        rx = fds[a1].rx;
        tx = fds[a1].tx;
        if (a2 == 0 || a2 == 2) {
            if (rx >= 0) { pipe64_unref(rx, 1, 0); fds[a1].rx = -1;
                           sched64_wake(PIPE64_WAIT_KEY(rx), SCHED64_MAX_TASKS); }
        }
        if (a2 == 1 || a2 == 2) {
            if (tx >= 0) { pipe64_unref(tx, 0, 1); fds[a1].tx = -1;
                           sched64_wake(PIPE64_WAIT_KEY(tx), SCHED64_MAX_TASKS); }
        }
        return 0;
    }

    /* Socket options. Accepted and not acted on, and the reason this is
     * not the kind of lie Milestone 72 removed is that none of them
     * describes behaviour this kernel could get wrong: SO_PASSCRED asks
     * for credentials nobody checks, SO_REUSEADDR is about a binding
     * conflict that cannot arise with one machine and one prefix, and
     * the buffer sizes are advice about a 64KB ring. What would be a lie
     * is reporting a value that was never stored, so GETSOCKOPT reports
     * zero rather than inventing one. */
    case SYS64_SETSOCKOPT:
        if (a1 >= FD_MAX || !fds[a1].used) return (uint64_t)-9;
        return 0;

    case SYS64_GETSOCKOPT:
        if (a1 >= FD_MAX || !fds[a1].used) return (uint64_t)-9;
        /* TCP_INFO (Milestone 113): a zeroed struct tcp_info with the
         * state set, as long as the caller's buffer, up to Linux's 232
         * bytes. Answering it as an int of 0 said "no such state" for
         * every socket - Wine's server maps that to CLOSED in the TCP
         * table Steam's client checks before accepting its UI. */
        if (fds[a1].kind == FD64_INET && args->a4 && args->a5 && a2 == 6 && a3 == 11) {
            uint32_t n;
            if (!user_range_ok(args->a5, 4)) return (uint64_t)-14;
            n = *(uint32_t*)args->a5;
            if (n > 232) n = 232;
            if (n && !user_range_ok(args->a4, n)) return (uint64_t)-14;
            for (uint32_t k = 0; k < n; k++) ((uint8_t*)args->a4)[k] = 0;
            if (n) ((uint8_t*)args->a4)[0] = (uint8_t)inet64_tcp_state(fds[a1].sock);
            *(uint32_t*)args->a5 = n;
            return 0;
        }
        if (fds[a1].kind == FD64_INET && args->a4 && args->a5) {
            int v = 0, s2 = fds[a1].sock;
            if (!user_range_ok(args->a4, 4) || !user_range_ok(args->a5, 4))
                return (uint64_t)-14;
            if (a2 == 1) {                             /* SOL_SOCKET */
                if (a3 == 4)  v = inet64_take_error(s2);     /* SO_ERROR */
                if (a3 == 3)  v = inet64_type(s2);           /* SO_TYPE  */
                if (a3 == 39) v = 2;                         /* SO_DOMAIN */
                if (a3 == 30) v = inet64_is_listening(s2);   /* SO_ACCEPTCONN */
                if (a3 == 7 || a3 == 8) v = 65536;           /* SNDBUF/RCVBUF */
            }
            *(int*)args->a4 = v;
            *(uint32_t*)args->a5 = sizeof(int);
            return 0;
        }
        if (args->a4 && args->a5) {
            *(int*)args->a4 = 0;
            *(uint32_t*)args->a5 = sizeof(int);
        }
        return 0;

    case SYS64_GETPEERNAME:
        if (a1 >= FD_MAX || !fds[a1].used) return (uint64_t)-9;
        if (fds[a1].kind == FD64_INET) {
            uint32_t ip; uint16_t port;
            int e2 = inet64_peer(fds[a1].sock, &ip, &port);
            if (e2) return (uint64_t)(int64_t)e2;
            return (uint64_t)inet_addr_out(a2, a3, ip, port);
        }
        if (fds[a1].kind != FD64_SOCKET) return (uint64_t)-88;
        if (!fd_is_stream((int)a1)) return (uint64_t)-107;
        if (a2 && a3 && user_range_ok(a2, 2) && user_range_ok(a3, 4)) {
            *(uint16_t*)a2 = AF_UNIX_;
            *(uint32_t*)a3 = 2;
        }
        return 0;

    case SYS64_GETSOCKNAME: {
        sockaddr_un64_t* addr = (sockaddr_un64_t*)a2;
        if (a1 >= FD_MAX || !fds[a1].used) return (uint64_t)-9;
        if (fds[a1].kind == FD64_INET) {
            uint32_t ip; uint16_t port;
            int e2 = inet64_local(fds[a1].sock, &ip, &port);
            if (e2) return (uint64_t)(int64_t)e2;
            return (uint64_t)inet_addr_out(a2, a3, ip, port);
        }
        if (fds[a1].kind == FD64_NETLINK) {
            uint8_t* nl = (uint8_t*)a2;
            if (!a2 || !a3 || !user_range_ok(a2, 12) || !user_range_ok(a3, 4))
                return (uint64_t)-14;
            for (int i = 0; i < 12; i++) nl[i] = 0;
            *(uint16_t*)nl = AF_NETLINK_;
            *(uint32_t*)(nl + 4) = (uint32_t)proc64_current_pid();
            *(uint32_t*)(nl + 8) = (uint32_t)fds[a1].sigmask;
            *(uint32_t*)a3 = 12;
            return 0;
        }
        if (fds[a1].kind != FD64_SOCKET) return (uint64_t)-88;
        if (!addr) return (uint64_t)-14;
        addr->sun_family = AF_UNIX_;
        addr->sun_path[0] = 0;
        if (a3) *(uint32_t*)a3 = 2;
        return 0;
    }

    /* chmod(path, mode) and fchmod(fd, mode). Wine chmods its socket to
     * 0600 immediately after binding, having refused to start over the
     * same bits earlier - see Milestone 73. */
    case SYS64_CHMOD: {
        char path[PROC64_PATH_MAX];
        int64_t e = abs_path((const char*)a1, path);
        int node;
        if (e) return (uint64_t)e;
        node = ramfs64_lookup(path);
        if (node < 0) return (uint64_t)-2;
        ramfs64_set_mode(node, (uint32_t)a2);
        return 0;
    }

    case SYS64_FCHMOD:
        if (a1 >= FD_MAX || !fds[a1].used) return (uint64_t)-9;
        if (fds[a1].kind != FD64_FILE) return (uint64_t)-9;
        ramfs64_set_mode(fds[a1].node, (uint32_t)a2);
        return 0;

    /* setsid(2). The wineserver calls it to detach from the process
     * group it was spawned in, so that a signal to the shell does not
     * take the server with it. There are no sessions here and nothing
     * sends such a signal, so the honest implementation is to report the
     * caller's own pid - which is what a real setsid returns, because a
     * new session's id is the pid of the process that made it. */
    case SYS64_SETSID:
        return (uint64_t)proc64_current_pid();

    case SYS64_UMASK:
        return 0;

    /* rename(old, new), and renameat with the working directory.
     *
     * This is how a program replaces a file without anybody ever seeing
     * it half written - write a temporary, then move it into place in
     * one step. The wineserver saves its registry that way, and without
     * it wineboot writes reg30000.tmp, cannot install it, and never
     * finishes. */
    case SYS64_RENAME:
    case SYS64_RENAMEAT: {
        char oldp[PROC64_PATH_MAX], newp[PROC64_PATH_MAX];
        const char* o = (const char*)(nr == SYS64_RENAME ? a1 : a2);
        const char* n = (const char*)(nr == SYS64_RENAME ? a2 : args->a4);
        int64_t e;

        if (nr == SYS64_RENAMEAT) {
            /* Answered for the case that occurs - AT_FDCWD, or an
             * absolute path where the dirfd is ignored by definition -
             * rather than resolved against the wrong directory. */
            if ((int64_t)(int32_t)a1 != AT_FDCWD_ && o && o[0] != '/')
                return (uint64_t)-9;
            if ((int64_t)(int32_t)a3 != AT_FDCWD_ && n && n[0] != '/')
                return (uint64_t)-9;
        }
        if ((e = abs_path(o, oldp)) != 0) return (uint64_t)e;
        if ((e = abs_path(n, newp)) != 0) return (uint64_t)e;
        renames++;
        return (uint64_t)(int64_t)ramfs64_rename(oldp, newp);
    }

    case SYS64_FTRUNCATE:
        if (a1 >= FD_MAX || !fds[a1].used) return (uint64_t)-9;
        if (fds[a1].kind != FD64_FILE) return (uint64_t)-22;   /* -EINVAL */
        return (uint64_t)(int64_t)ramfs64_resize(fds[a1].node, a2);

    /* fallocate(fd, mode, offset, len). Mode 0 only - make sure the
     * file is at least offset+len long - which is what posix_fallocate
     * asks for, and all a file that is already its frames can mean.
     * The hole-punching and range modes are -EOPNOTSUPP, as on a
     * filesystem without them. */
    case SYS64_FALLOCATE: {
        uint64_t end = args->a3 + args->a4;
        if (a1 >= FD_MAX || !fds[a1].used) return (uint64_t)-9;
        if (fds[a1].kind != FD64_FILE) return (uint64_t)-19;   /* -ENODEV */
        if (a2) return (uint64_t)-95;                         /* -EOPNOTSUPP */
        if ((int64_t)args->a3 < 0 || (int64_t)args->a4 <= 0 || end < args->a3)
            return (uint64_t)-22;
        if (end <= ramfs64_size(fds[a1].node)) return 0;
        return (uint64_t)(int64_t)ramfs64_resize(fds[a1].node, end);
    }

    /* memfd_create(name, flags): a file with no name, for memory that
     * two mappings - or two processes, through SCM_RIGHTS - see alike
     * (Milestone 110). Mesa's llvmpipe and lavapipe allocate device
     * memory this way and have no fallback; without it lavapipe's first
     * host-visible allocation came back unmapped and the program
     * jumped through it.
     *
     * It is an ordinary file made and unlinked at once, which this
     * filesystem already keeps alive for as long as a descriptor holds
     * it, so ftruncate, mmap MAP_SHARED, read and write are the file
     * calls they always were. */
    case SYS64_MEMFD_CREATE: {
        static uint64_t memfd_seq;
        char path[40] = "/.memfd-";
        char digits[24];
        uint64_t n = ++memfd_seq, r;
        int len = 0, at = 8;

        if (a2 & ~0x7ULL) return (uint64_t)-22;   /* CLOEXEC, ALLOW_SEALING, HUGETLB */
        do { digits[len++] = (char)('0' + n % 10); n /= 10; } while (n);
        while (len) path[at++] = digits[--len];
        path[at] = 0;
        r = do_open(path, 2 | 0x40 | 0x80 | ((a2 & 1) ? 0x80000 : 0), 0600);
        if ((int64_t)r >= 0) ramfs64_unlink(path);
        return r;
    }

    case SYS64_TRUNCATE: {
        char path[PROC64_PATH_MAX];
        int64_t e = abs_path((const char*)a1, path);
        int node;
        if (e) return (uint64_t)e;
        node = ramfs64_lookup(path);
        if (node < 0) return (uint64_t)-2;
        return (uint64_t)(int64_t)ramfs64_resize(node, a2);
    }

    /* --- time ------------------------------------------------------- *
     *
     * The epoch here is when the timer was installed, not 1970, and
     * that is written down rather than hidden: nothing reads an RTC, so
     * a plausible-looking date would be a fabrication, and a file
     * stamped with a fabricated date is worse than one stamped with an
     * obviously small number. What the wineserver needs is that time
     * advances and that two readings subtract correctly. */
    /* clock_gettime(clkid, ts).
     *
     * The distinction is not decoration. CLOCK_REALTIME is a date and
     * CLOCK_MONOTONIC is an interval, and answering a date with "seconds
     * since the timer started" puts it in 1970 - which Milestone 81
     * found Wine acting on.
     *
     * The ids have to be right one at a time, because getting one of
     * them wrong is indistinguishable from not having a wall clock at
     * all. Milestone 86 had 8 written down as REALTIME_COARSE. 8 is
     * REALTIME_ALARM; REALTIME_COARSE is 5, and 5 is the one that
     * matters, because NtQuerySystemTime asks clock_getres whether
     * REALTIME_COARSE resolves to a millisecond or better and uses it
     * for every date it ever reports if it does. Ours does, so every
     * date Wine read came off the uptime counter while the wineserver,
     * which calls gettimeofday, read the RTC. The two then disagreed by
     * fifty-six years, and MsgWaitForMultipleObjects - which sends the
     * server an absolute deadline of "now plus the timeout" - handed it
     * deadlines in 1970 and got WAIT_TIMEOUT back at once, every time.
     *
     * Which id is which now lives in clock64_kind, above, because
     * clock_getres and clock_nanosleep have to answer for the same set. */
    case SYS64_CLOCK_GETTIME: {
        struct { uint64_t sec, nsec; }* ts = (void*)a2;
        if (clock64_kind(a1) == CLOCK64_KIND_NONE) return (uint64_t)-22;
        if (!ts) return (uint64_t)-14;
        clock64_read(a1, &ts->sec, &ts->nsec);
        return 0;
    }

    /* gettimeofday is a wall clock and has never been anything else. */
    case SYS64_GETTIMEOFDAY: {
        struct { uint64_t sec, usec; }* tv = (void*)a1;
        if (tv) {
            uint64_t s, ns;
            clock64_realtime(&s, &ns);
            tv->sec  = s;
            tv->usec = ns / 1000;
        }
        return 0;
    }

    /* time(NULL) - whole seconds since the epoch, off the same wall
     * clock gettimeofday answers from, so the two cannot disagree.
     * Linux lets the result be written through the pointer as well as
     * returned, and callers use both spellings.
     *
     * It must not answer 0, and that is not a style point. Wine caches
     * the DOS drive table for one second, in get_drives_info:
     *
     *     static time_t last_update;        // zero-initialised
     *     static unsigned int nb_drives;    // zero-initialised
     *     time_t now = time(NULL);
     *     if (now != last_update) { ...scan the drives...  }
     *
     * A time() that says 0 on the first call equals last_update, so the
     * scan never runs, nb_drives stays 0, and the prefix has no C:
     * drive. What that looks like is "could not load kernel32.dll,
     * status c0000135" about a file that is present, and it cost this
     * milestone five runs. Answering -ENOSYS was better than answering
     * 0, because -1 differs from 0; answering the real time is better
     * than either. */
    case SYS64_TIME: {
        uint64_t sec, ns;
        clock64_realtime(&sec, &ns);
        if (a1) *(uint64_t*)a1 = sec;
        return sec;
    }

    /* clock_getres(clkid, res).
     *
     * The tick is the answer, because the tick is what the clock is: a
     * counter incremented CLOCK64_HZ times a second with nothing finer
     * underneath it. That is worth stating plainly rather than rounding
     * down to look good, because Wine acts on it - NtQuerySystemTime
     * asks this about CLOCK_REALTIME_COARSE and, if the answer is a
     * millisecond or better, uses that clock for every date it reports
     * for the rest of the process's life. In this prefix it is the only
     * question anything asks: nineteen calls, all of them about id 5.
     *
     * What it must not do is answer for a clock this kernel does not
     * have. A resolution for every id, valid or not, is the same lie as
     * a time for every id - it tells the caller the clock is there, and
     * the caller believes it. res may be NULL: then the call is only
     * asking whether the clock exists, and the id check is the whole
     * answer. */
    case SYS64_CLOCK_GETRES: {
        struct { uint64_t sec, nsec; }* ts = (void*)a2;
        if (clock64_kind(a1) == CLOCK64_KIND_NONE) return (uint64_t)-22;
        if (ts) { ts->sec = 0; ts->nsec = 1000000000ull / CLOCK64_HZ; }
        return 0;
    }

    /* nanosleep(req, rem), and poll(2), which wait the same way.
     *
     * Neither can wait inside the kernel. Syscalls run with interrupts
     * off - see sched64_yield_current - so the tick that would end the
     * wait cannot arrive while the waiter is holding the CPU. So both
     * are written as: look, and if the answer is "not yet", hand the
     * CPU to somebody else and *restart the call*. The frame is rewound
     * over the two bytes of `syscall` with the number back in rax, the
     * same restart wait4 and a blocking pipe read use.
     *
     * When there is nobody else to run, the restart still happens - the
     * task returns to ring 3 and re-enters immediately, which is a busy
     * loop, but a busy loop with interrupts enabled between the
     * iterations. That is the whole point: the timer advances there and
     * nowhere else, so a deadline that is checked here can only be
     * reached by going out and coming back. */
    case SYS64_NANOSLEEP:
    case SYS64_CLOCK_NANOSLEEP: {
        /* The two calls differ in where their arguments sit and in one
         * flag. nanosleep(req, rem) is always relative to now.
         * clock_nanosleep(clkid, flags, req, rem) names a clock, and
         * with TIMER_ABSTIME the request is not a length at all - it is
         * a point on that clock.
         *
         * The flag used to be ignored, and ignoring it is not a small
         * approximation. An absolute deadline read as a length turns
         * "wake at 09:15" into "sleep until 09:15 from now", which on a
         * REALTIME deadline is a sleep of fifty-six years. Nothing in
         * this prefix calls either syscall today - the count is zero
         * across a full run - so this is a trap set for the first caller
         * that does, which is exactly the kind that gets blamed on
         * something else. */
        int      abstime = 0;
        const struct { uint64_t sec, nsec; }* req =
            (const void*)(nr == SYS64_NANOSLEEP ? a1 : args->a3);
        uint64_t want;

        if (nr == SYS64_CLOCK_NANOSLEEP) {
            if (clock64_kind(a1) == CLOCK64_KIND_NONE)
                return (uint64_t)-22;                  /* -EINVAL */
            /* The two CPU-time clocks are refused rather than answered.
             * Linux refuses CLOCK_THREAD_CPUTIME_ID the same way, and
             * sleeps on CLOCK_PROCESS_CPUTIME_ID until the process has
             * burned the requested CPU - which, for a process that is
             * asleep, is never. This kernel does not measure CPU time
             * per task, so it has nothing to wait for and says so
             * instead of sleeping forever. */
            if (a1 == 2 || a1 == 3) return (uint64_t)-95;  /* -ENOTSUP */
            /* Only TIMER_ABSTIME is read. Bits Linux does not know it
             * ignores rather than rejects - measured, not assumed - so
             * rejecting them here would be this kernel being stricter
             * than the one it is copying. */
            abstime = (a2 & 1) != 0;
        }

        /* Checked, because this is the call that proved it was needed. */
        if (!user_range_ok((uint64_t)req, sizeof(*req)))
            return (uint64_t)-14;                      /* -EFAULT */

        if (wait_started()) {
            if (!wait_expired()) return wait_restart(args, nr,
                                                     wait_deadline[wait_slot()]);
            wait_done();
            /* rem is deliberately not written. Linux only fills it in
             * when the sleep was cut short by a signal, and leaves
             * whatever the caller had there alone when the sleep ran to
             * completion - checked against the host, which leaves a
             * remainder of -1.-1 exactly as it found it. Nothing here
             * ends a sleep early, so there is never a remainder to
             * report. */
            return 0;
        }

        if (!req) return (uint64_t)-14;
        if (abstime) {
            /* Subtract on the clock the caller named, then convert. A
             * REALTIME deadline counts from boot_epoch and a MONOTONIC
             * one does not, so comparing either against the other is
             * wrong by the epoch - which is the whole of the bug this
             * fixes. Taking the difference first also keeps the sleep
             * the same length whichever clock was named. */
            uint64_t ns = 0, ss = 0, dsec;
            int64_t  dns;

            clock64_read(a1, &ss, &ns);
            if (req->sec < ss || (req->sec == ss && req->nsec <= ns))
                return 0;                              /* already past */

            dsec = req->sec - ss;
            dns  = (int64_t)req->nsec - (int64_t)ns;
            if (dns < 0) { dns += 1000000000; dsec--; }
            want = dsec * CLOCK64_HZ
                 + (uint64_t)dns / (1000000000ull / CLOCK64_HZ);
        } else {
            want = req->sec * CLOCK64_HZ
                 + req->nsec / (1000000000ull / CLOCK64_HZ);
        }
        if (want == 0) return 0;
        return wait_restart(args, nr, clock64_ticks() + want);
    }

    /* poll(fds, nfds, timeout_ms).
     *
     * The wineserver's main loop. It configures epoll first, gets
     * -ENOSYS, and falls back to this - which is the older interface and
     * the easier one to answer honestly, because it asks the question
     * fresh every time instead of keeping a set in the kernel.
     *
     * Only the three events that mean anything here: readable, writable,
     * and hung up. POLLIN on a stream is "there is a byte, or there will
     * never be one again" - end of file has to report readable, or a
     * server waiting on a client that has gone never notices. */
    case SYS64_POLL:
        return do_poll(args, nr, (struct pollfd64*)a1, a2,
                       (int64_t)(int32_t)a3);

    /* epoll(7) (epoll64.c, Milestone 104): what the wineserver waits for
     * its clients with when it can. epoll_create's size is a hint and
     * must be positive; epoll_create1 takes EPOLL_CLOEXEC, which is
     * O_CLOEXEC. */
    case SYS64_EPOLL_CREATE:
    case SYS64_EPOLL_CREATE1: {
        int fd, ep;
        if (nr == SYS64_EPOLL_CREATE && (int64_t)(int32_t)a1 <= 0) return (uint64_t)-22;
        if (nr == SYS64_EPOLL_CREATE1 && (a1 & ~0x80000ULL)) return (uint64_t)-22;
        fd = fd_alloc(3);
        if (fd < 0) return (uint64_t)-24;               /* -EMFILE */
        ep = epoll64_create(proc64_current_pid());
        if (ep < 0) return (uint64_t)-12;               /* -ENOMEM */
        fds[fd].kind     = FD64_EPOLL;
        fds[fd].node     = -1;
        fds[fd].pos      = 0;
        fds[fd].rx       = -1;
        fds[fd].tx       = -1;
        fds[fd].sock     = ep;
        fds[fd].nonblock = 0;
        fds[fd].cloexec  = nr == SYS64_EPOLL_CREATE1 && (a1 & 0x80000ULL);
        fds[fd].used     = 1;
        return (uint64_t)fd;
    }

    /* epoll_ctl(epfd, op, fd, event). Which pipes `fd` is made of is
     * taken now, and whether every change to its readiness is a change
     * to them: true for a pipe or a connected Unix socket, which is every
     * wineserver client. */
    case SYS64_EPOLL_CTL: {
        const epoll64_event_t* ev = (const epoll64_event_t*)args->a4;
        uint32_t events = 0;
        uint64_t data = 0;
        int watchable;
        if (a1 >= FD_MAX || !fds[a1].used || fds[a1].kind != FD64_EPOLL) return (uint64_t)-9;
        if (a3 >= FD_MAX || !fds[a3].used) return (uint64_t)-9;
        if (a3 == a1) return (uint64_t)-22;
        /* Linux refuses a regular file, which is always ready, and
         * takes a device that can say when it is: /dev/wm is one - the
         * wineserver watches a GUI thread's listener with epoll, and
         * refusing it meant no click ever woke anybody. */
        if (fds[a3].kind == FD64_FILE &&
            !(fds[a3].node >= 0 && ramfs64_device(fds[a3].node) == RAMFS64_DEV_WM))
            return (uint64_t)-1;                               /* -EPERM, as Linux */
        if (a2 != EPOLL64_CTL_DEL) {
            if (!ev || !user_range_ok(args->a4, sizeof(*ev))) return (uint64_t)-14;
            events = ev->events;
            data   = ev->data;
        }
        watchable = fds[a3].kind == FD64_PIPE ||
                    (fds[a3].kind == FD64_SOCKET && fd_is_stream((int)a3));
        return (uint64_t)(int64_t)epoll64_ctl(fds[a1].sock, (int)a2, (int)a3,
                                              events, data, fds[a3].rx,
                                              fds[a3].tx, watchable);
    }

    case SYS64_EPOLL_WAIT:
        return do_epoll_wait(args, nr, a1, (epoll64_event_t*)a2,
                             (int64_t)(int32_t)a3, (int64_t)(int32_t)args->a4);

    /* epoll_pwait with no mask is epoll_wait; one with a mask would need
     * ppoll's swap, which nothing here has asked for yet. */
    case SYS64_EPOLL_PWAIT:
        if (args->a5) return (uint64_t)-38;             /* -ENOSYS */
        return do_epoll_wait(args, nr, a1, (epoll64_event_t*)a2,
                             (int64_t)(int32_t)a3, (int64_t)(int32_t)args->a4);

    /* Wine tries this first and falls back to epoll_wait on -ENOSYS. */
    case SYS64_EPOLL_PWAIT2:
        return (uint64_t)-38;

    /* ppoll(fds, nfds, timeout, sigmask, sigsetsize): poll with a
     * timespec, and with the thread's signal mask replaced by `sigmask`
     * for exactly the length of the wait.
     *
     * That second part is the reason it exists. A program that wants to
     * sleep until a descriptor is ready *or* a signal arrives cannot do
     * it with sigprocmask and poll: a signal landing between the unblock
     * and the poll is handled before the poll starts, and the poll then
     * sleeps through it. ppoll makes the swap and the sleep one step.
     *
     * Interrupted by a signal, it returns -EINTR and the handler runs
     * under the temporary mask, with the old one saved in its frame.
     * Any other return puts the old mask back first, as Linux does, so
     * a signal the temporary mask let through but the real one blocks
     * is not delivered on the way out.
     *
     * And it writes the time left back into *timeout, however it ends -
     * ready, timed out (zero), or interrupted - which is what Linux does
     * and what a caller that loops on EINTR uses to keep its total wait
     * the same. glibc's own ppoll() hides it, copying the timeout to a
     * local first; the raw syscall sees it.
     *
     * Only a call that actually waited has anything to subtract. One
     * that returns on its first pass leaves *timeout as it was, which is
     * Linux's answer to within the microseconds this clock cannot see. */
    case SYS64_PPOLL: {
        int64_t timeout = -1;
        uint64_t r;
        int waited = wait_started();
        uint64_t deadline = waited ? wait_deadline[wait_slot()] : 0;

        if (a3) {
            const struct { int64_t sec, nsec; }* ts = (const void*)a3;
            if (!user_range_ok(a3, sizeof(*ts))) return (uint64_t)-14;
            if (ts->sec < 0 || ts->nsec < 0 || ts->nsec >= 1000000000)
                return (uint64_t)-22;                  /* -EINVAL */
            /* Rounded up, as Linux rounds: a timeout is a minimum. */
            timeout = ts->sec * (int64_t)CLOCK64_HZ
                    + (ts->nsec + (1000000000 / CLOCK64_HZ) - 1)
                      / (1000000000 / CLOCK64_HZ);
        }
        if (args->a4) {
            if (args->a5 != 8) return (uint64_t)-22;
            if (!user_range_ok(args->a4, 8)) return (uint64_t)-14;
            signal64_push_mask(*(const uint64_t*)args->a4);
        }

        r = do_poll(args, nr, (struct pollfd64*)a1, a2, timeout);
        if (r != (uint64_t)-4) signal64_pop_mask();     /* not -EINTR */

        if (a3 && waited && deadline) {
            struct { int64_t sec, nsec; }* ts = (void*)a3;
            uint64_t now = clock64_ticks();
            uint64_t left = deadline > now ? deadline - now : 0;
            ts->sec  = (int64_t)(left / CLOCK64_HZ);
            ts->nsec = (int64_t)(left % CLOCK64_HZ)
                     * (1000000000 / CLOCK64_HZ);
        }
        return r;
    }

    /* msync(addr, len, flags): a shared mapping here is the file's own
     * frames, so there is nothing between the mapping and the file to
     * write back, and it is already done. Wine's NtFlushVirtualMemory -
     * FlushViewOfFile - is this, and Chromium's browser asks for it. */
    case SYS64_MSYNC:
        if (a1 & (PAGE64_SIZE - 1)) return (uint64_t)-22;   /* -EINVAL */
        return 0;

    /* madvise(addr, len, advice). DONTNEED (4) and FREE (8) give the
     * anonymous pages in the range back; every other piece of advice is
     * about how memory will be used, which this kernel does not act on,
     * and is accepted. It was -ENOSYS, which glibc and Chromium treat as
     * "could not discard" - Chromium's browser asked for it every few
     * seconds of a headless run. */
    case SYS64_MADVISE:
        if (a1 & (PAGE64_SIZE - 1)) return (uint64_t)-22;   /* -EINVAL */
        if (a3 == 4 || a3 == 8) uspace64_discard(a1, a2);
        return 0;

    /* getcpu(cpu, node, cache): one CPU and one node, both 0. Chromium
     * asks it in a loop, from its thread pool, to spread work across
     * processors; -ENOSYS is not an answer it expects. */
    case SYS64_GETCPU:
        if (a1) { if (!user_range_ok(a1, 4)) return (uint64_t)-14;
                  *(uint32_t*)a1 = 0; }
        if (a2) { if (!user_range_ok(a2, 4)) return (uint64_t)-14;
                  *(uint32_t*)a2 = 0; }
        return 0;

    /* fsync(fd) and fdatasync(fd): the file is in memory and stays
     * there, so there is nothing to make durable and the answer is that
     * it is done.
     *
     * They were -ENOSYS, and SQLite treats a failed sync as an I/O error:
     * Chromium's profile databases - its login database, its UKM store -
     * all failed to commit ("disk I/O error", "Unable to commit a
     * transaction") in the guest and not on the host. */
    case SYS64_FSYNC:
    case SYS64_FDATASYNC:
        if (a1 >= FD_MAX || !fds[a1].used) return (uint64_t)-9; /* -EBADF */
        return 0;

    /* times(buf): CPU time used, in clock ticks of 100 a second, and the
     * time since an arbitrary point as the result. This kernel does not
     * account CPU time per process, so the four times are the elapsed
     * time for the caller and zero for its children - an overstatement,
     * where Linux would be exact, but monotonic, which is what callers
     * measure intervals with. */
    case SYS64_TIMES: {
        uint64_t t = clock64_ticks() * 100 / CLOCK64_HZ;
        if (a1) {
            if (!user_range_ok(a1, 32)) return (uint64_t)-14;
            ((uint64_t*)a1)[0] = t;     /* tms_utime  */
            ((uint64_t*)a1)[1] = 0;     /* tms_stime  */
            ((uint64_t*)a1)[2] = 0;     /* tms_cutime */
            ((uint64_t*)a1)[3] = 0;     /* tms_cstime */
        }
        return t;
    }

    /* process_vm_readv(pid, local, liovcnt, remote, riovcnt, flags) and
     * process_vm_writev: copy between this process's memory and
     * another's, without either stopping.
     *
     * The wineserver's ReadProcessMemory and WriteProcessMemory are
     * these. It tries them first and, on -ENOSYS, decides they will
     * never work and falls back to ptrace - which this kernel does not
     * have - so every cross-process read and write a Windows program
     * asked for failed. Chromium makes them on its own children as it
     * starts them.
     *
     * The other process's memory is reached through its page tables and
     * the direct map, a page at a time, so it need not be loaded. A write
     * breaks copy-on-write for that process as its own write would, and
     * a page it has never touched is backed in it first; a page it may
     * not write is not written, as on Linux. Copying stops at the first
     * page that cannot be reached, and the count so far is the answer -
     * -EFAULT only if that is nothing. */
    case SYS64_PROCESS_VM_READV:
    case SYS64_PROCESS_VM_WRITEV: {
        struct iov64 { uint64_t base, len; };
        const struct iov64* liov = (const void*)a2;
        const struct iov64* riov = (const void*)args->a4;
        uint64_t lcnt = a3, rcnt = args->a5, done = 0;
        uint64_t li = 0, ri = 0, loff = 0, roff = 0;
        int writing = nr == SYS64_PROCESS_VM_WRITEV;
        int pid = (int)(int64_t)a1;
        proc64_t* target;

        if (args->a6) return (uint64_t)-22;                   /* -EINVAL */
        if (lcnt > 1024 || rcnt > 1024) return (uint64_t)-22;
        if ((lcnt && !user_range_ok(a2, lcnt * sizeof(*liov))) ||
            (rcnt && !user_range_ok(args->a4, rcnt * sizeof(*riov))))
            return (uint64_t)-14;
        target = proc64_get(pid);
        if (!target || !target->used || target->exited)
            return (uint64_t)-3;                              /* -ESRCH */
        for (uint64_t k = 0; k < lcnt; k++)
            if (liov[k].len && !user_range_ok(liov[k].base, liov[k].len))
                return (uint64_t)-14;

        /* The other process's memory map: it may be changing it without
         * the kernel lock - mmap and friends (Milestone 107), or page
         * faults if its threads are on several CPUs (Milestone 106). */
        {
        int locked = target != proc64_current() && smp64_mm_lock(target);
        while (li < lcnt && ri < rcnt) {
            uint64_t lleft = liov[li].len - loff;
            uint64_t rleft = riov[ri].len - roff;
            uint64_t rva, in_page, n, frame;
            uint8_t* local;

            if (!lleft) { li++; loff = 0; continue; }
            if (!rleft) { ri++; roff = 0; continue; }

            rva = riov[ri].base + roff;
            in_page = PAGE64_SIZE - (rva & (PAGE64_SIZE - 1));
            n = lleft < rleft ? lleft : rleft;
            if (n > in_page) n = in_page;

            frame = vmspace64_user_frame(&target->space, rva, writing);
            if (!frame && uspace64_back_in(pid, rva, writing))
                frame = vmspace64_user_frame(&target->space, rva, writing);
            if (!frame) break;

            local = (uint8_t*)(liov[li].base + loff);
            if (writing)
                kmemcpy((uint8_t*)phys64_to_virt(frame)
                            + (rva & (PAGE64_SIZE - 1)), local, n);
            else
                kmemcpy(local, (const uint8_t*)phys64_to_virt(frame)
                                   + (rva & (PAGE64_SIZE - 1)), n);
            done += n;
            loff += n;
            roff += n;
        }
        if (locked) smp64_mm_unlock(target);
        }
        if (!done && li < lcnt && ri < rcnt) return (uint64_t)-14;
        return done;
    }

    /* signalfd(fd, mask, size) and signalfd4(fd, mask, size, flags): a
     * descriptor that reads signals. -1 makes a new one; an existing
     * signalfd has its mask replaced; anything else is -EINVAL. The mask
     * does not block anything - the caller blocks the signals itself,
     * or they are delivered as usual before a read can see them - and
     * SIGKILL and SIGSTOP are dropped from it, as Linux drops them.
     *
     * A signalfd is how a program that waits on descriptors waits on
     * signals in the same loop: systemd and every event library built
     * on epoll or poll use it. */
    /* eventfd(initval) and eventfd2(initval, flags). */
    case SYS64_EVENTFD:
    case SYS64_EVENTFD2: {
        uint64_t flags = nr == SYS64_EVENTFD2 ? a2 : 0;
        int fd, id;

        if (flags & ~(uint64_t)(O_NONBLOCK | O_CLOEXEC | 1)) return (uint64_t)-22;
        for (id = 0; id < EVENTFD_MAX; id++) if (!efds[id].refs) break;
        if (id == EVENTFD_MAX) return (uint64_t)-23;           /* -ENFILE */
        fd = fd_alloc(3);
        if (fd < 0) return (uint64_t)-24;                      /* -EMFILE */
        efds[id].refs = 1;
        efds[id].count = (uint32_t)a1;
        efds[id].semaphore = (flags & 1) != 0;                 /* EFD_SEMAPHORE */
        fds[fd].kind     = FD64_EVENTFD;
        fds[fd].node     = -1;
        fds[fd].pos      = 0;
        fds[fd].rx       = -1;
        fds[fd].tx       = -1;
        fds[fd].sock     = id;
        fds[fd].sigmask  = 0;
        fds[fd].nonblock = (flags & O_NONBLOCK) != 0;
        fds[fd].cloexec  = (flags & O_CLOEXEC) != 0;
        fds[fd].used     = 1;
        return (uint64_t)fd;
    }

    case SYS64_SIGNALFD:
    case SYS64_SIGNALFD4: {
        int fd = (int)(int64_t)a1;
        uint64_t flags = nr == SYS64_SIGNALFD4 ? args->a4 : 0;
        uint64_t mask;

        if (a3 != 8) return (uint64_t)-22;                     /* -EINVAL */
        if (flags & ~(uint64_t)(O_NONBLOCK | O_CLOEXEC)) return (uint64_t)-22;
        if (!user_range_ok(a2, 8)) return (uint64_t)-14;       /* -EFAULT */
        mask = *(const uint64_t*)a2
             & ~((1ull << (SIG64_KILLSIG - 1)) | (1ull << (SIG64_STOP - 1)));

        if (fd != -1) {
            if (fd < 0 || fd >= FD_MAX || !fds[fd].used) return (uint64_t)-9;
            if (fds[fd].kind != FD64_SIGNALFD) return (uint64_t)-22;
            fds[fd].sigmask = mask;
            return (uint64_t)fd;
        }

        fd = fd_alloc(3);
        if (fd < 0) return (uint64_t)-24;                      /* -EMFILE */
        fds[fd].kind     = FD64_SIGNALFD;
        fds[fd].node     = -1;
        fds[fd].pos      = 0;
        fds[fd].rx       = -1;
        fds[fd].tx       = -1;
        fds[fd].sock     = -1;
        fds[fd].sigmask  = mask;
        fds[fd].nonblock = (flags & O_NONBLOCK) != 0;
        fds[fd].cloexec  = (flags & O_CLOEXEC) != 0;
        fds[fd].used     = 1;
        return (uint64_t)fd;
    }

    /* pselect6(nfds, readfds, writefds, exceptfds, timeout, sigmask):
     * select(2) with a timespec and a temporary signal mask - and, on
     * x86-64, select(2) itself, because that is what glibc's select()
     * calls (measured with strace on the host).
     *
     * Built on poll rather than beside it. The three sets become one
     * list for do_poll, so readiness and parking are poll's exactly; the
     * user's sets are rewritten only when the call really returns,
     * because a call that parks is re-issued with the same arguments and
     * must find them as they were. The list is a static scratch array:
     * a syscall runs to completion or parks with nothing left in it, and
     * the re-issue builds it again.
     *
     * Readable is POLLIN or a hangup, which is what makes end of file
     * readable; writable is POLLOUT, or a hangup on a descriptor asked
     * about for writing, which is Linux's POLLERR on a pipe with no
     * reader - select says yes so that the write fails at once. Nothing
     * here has out-of-band data, so exceptfds always comes back empty.
     *
     * The sixth argument is not a sigset but a pointer to { sigset*,
     * size }, and either half may be absent. The mask and the time left
     * in *timeout are handled exactly as ppoll's. */
    case SYS64_PSELECT6: {
        static struct pollfd64 sel[FD_MAX];
        int nfds = (int)(int64_t)a1;
        uint64_t rd = a2, wr = a3, ex = args->a4, tsp = args->a5,
                 smarg = args->a6;
        uint64_t setbytes, count = 0, r, n = 0, deadline;
        int64_t timeout = -1;
        int waited = wait_started();

        deadline = waited ? wait_deadline[wait_slot()] : 0;
        if (nfds < 0 || nfds > 1024) return (uint64_t)-22;     /* -EINVAL */
        setbytes = (uint64_t)((nfds + 63) / 64) * 8;
        if ((rd && setbytes && !user_range_ok(rd, setbytes)) ||
            (wr && setbytes && !user_range_ok(wr, setbytes)) ||
            (ex && setbytes && !user_range_ok(ex, setbytes)))
            return (uint64_t)-14;                              /* -EFAULT */

        if (tsp) {
            const struct { int64_t sec, nsec; }* ts = (const void*)tsp;
            if (!user_range_ok(tsp, sizeof(*ts))) return (uint64_t)-14;
            if (ts->sec < 0 || ts->nsec < 0 || ts->nsec >= 1000000000)
                return (uint64_t)-22;
            timeout = ts->sec * (int64_t)CLOCK64_HZ
                    + (ts->nsec + (1000000000 / CLOCK64_HZ) - 1)
                      / (1000000000 / CLOCK64_HZ);
        }

        /* The descriptors asked about, checked before anything waits:
         * one that is not open is -EBADF, as on Linux. */
        for (int fd = 0; fd < nfds; fd++) {
            uint64_t bit = 1ull << (fd % 64), w = (uint64_t)(fd / 64) * 8;
            short ev = 0;
            if (rd && (*(const uint64_t*)(rd + w) & bit)) ev |= POLL64_IN;
            if (wr && (*(const uint64_t*)(wr + w) & bit)) ev |= POLL64_OUT;
            if (ex && (*(const uint64_t*)(ex + w) & bit)) ev |= 0x002;  /* POLLPRI */
            if (!ev) continue;
            if (fd >= FD_MAX || !fds[fd].used) return (uint64_t)-9; /* -EBADF */
            sel[n].fd = fd;
            sel[n].events = ev;
            sel[n].revents = 0;
            n++;
        }

        if (smarg) {
            uint64_t ss, len;
            if (!user_range_ok(smarg, 16)) return (uint64_t)-14;
            ss  = *(const uint64_t*)smarg;
            len = *(const uint64_t*)(smarg + 8);
            if (ss) {
                if (len != 8) return (uint64_t)-22;
                if (!user_range_ok(ss, 8)) return (uint64_t)-14;
                signal64_push_mask(*(const uint64_t*)ss);
            }
        }

        r = do_poll(args, nr, sel, n, timeout);

        if (tsp && waited && deadline) {
            struct { int64_t sec, nsec; }* ts = (void*)tsp;
            uint64_t now = clock64_ticks();
            uint64_t left = deadline > now ? deadline - now : 0;
            ts->sec  = (int64_t)(left / CLOCK64_HZ);
            ts->nsec = (int64_t)(left % CLOCK64_HZ)
                     * (1000000000 / CLOCK64_HZ);
        }
        if ((int64_t)r < 0) {
            if (r != (uint64_t)-4) signal64_pop_mask();
            return r;              /* -EINTR keeps the mask for delivery */
        }
        signal64_pop_mask();

        /* The answer, written over the question. */
        for (uint64_t w = 0; w < setbytes; w += 8) {
            if (rd) *(uint64_t*)(rd + w) = 0;
            if (wr) *(uint64_t*)(wr + w) = 0;
            if (ex) *(uint64_t*)(ex + w) = 0;
        }
        for (uint64_t i = 0; i < n; i++) {
            int fd = sel[i].fd;
            uint64_t bit = 1ull << (fd % 64), w = (uint64_t)(fd / 64) * 8;
            short got = sel[i].revents, want = sel[i].events;
            if ((want & POLL64_IN) && (got & (POLL64_IN | POLL64_HUP))) {
                *(uint64_t*)(rd + w) |= bit;
                count++;
            }
            if ((want & POLL64_OUT) && (got & (POLL64_OUT | POLL64_HUP))) {
                *(uint64_t*)(wr + w) |= bit;
                count++;
            }
        }
        return count;
    }

    /* rt_sigtimedwait(set, info, timeout, sigsetsize): wait for one of
     * the signals in `set` and take it, rather than have it delivered.
     *
     * This is the other way to receive a signal - synchronously, as a
     * return value, with no handler - and the usual one for a thread
     * that blocks a set of signals and then sits waiting for them:
     * glibc's sigwait, sigwaitinfo and sigtimedwait are all this call.
     *
     * A signal in `set` that is already pending is taken at once,
     * whether or not it is blocked. Otherwise the call parks; each wake
     * re-issues it and looks again. Linux unblocks `set` for the length
     * of the wait so its members can wake the thread; here every kill
     * and tgkill wakes its target anyway, and the members are taken
     * here before delivery could see them. A signal not in `set` that
     * the thread does not block ends the wait with -EINTR and is
     * delivered on the way out. A timeout of zero is a poll, and one
     * that runs out is -EAGAIN.
     *
     * The siginfo says what this kernel knows: the signal, SI_TKILL or
     * SI_USER for whether it was sent to the thread or the process, and
     * the sender's pid. uid is 0, which is the only uid there is. */
    case SYS64_RT_SIGTIMEDWAIT: {
        uint64_t uset;
        int64_t timeout = -1;
        int sig, to_thread = 0, sender = 0;

        if (args->a4 != 8) return (uint64_t)-22;               /* -EINVAL */
        if (!user_range_ok(a1, 8)) return (uint64_t)-14;       /* -EFAULT */
        if (a2 && !user_range_ok(a2, 128)) return (uint64_t)-14;
        uset = *(const uint64_t*)a1;
        if (a3) {
            const struct { int64_t sec, nsec; }* ts = (const void*)a3;
            if (!user_range_ok(a3, sizeof(*ts))) return (uint64_t)-14;
            if (ts->sec < 0 || ts->nsec < 0 || ts->nsec >= 1000000000)
                return (uint64_t)-22;
            timeout = ts->sec * (int64_t)CLOCK64_HZ
                    + (ts->nsec + (1000000000 / CLOCK64_HZ) - 1)
                      / (1000000000 / CLOCK64_HZ);
        }

        sig = signal64_take_in_set(uset, &to_thread, &sender);
        if (sig) {
            wait_done();
            if (a2) {
                uint8_t* info = (uint8_t*)a2;
                for (int i = 0; i < 128; i++) info[i] = 0;
                *(int32_t*)(info + 0)  = sig;                  /* si_signo */
                *(int32_t*)(info + 8)  = to_thread ? -6 : 0;   /* SI_TKILL / SI_USER */
                *(int32_t*)(info + 16) = sender;               /* si_pid */
                *(uint32_t*)(info + 20) = 0;                   /* si_uid */
            }
            return (uint64_t)sig;
        }

        if (timeout == 0) return (uint64_t)-11;                /* -EAGAIN */
        if (wait_started()) {
            if (wait_expired()) { wait_done(); return (uint64_t)-11; }
            return wait_restart(args, nr, wait_deadline[wait_slot()]);
        }
        return wait_restart(args, nr,
                            timeout < 0 ? 0
                                        : clock64_ticks() + (uint64_t)timeout);
    }

    /* rt_sigsuspend(mask, sigsetsize): replace the mask and sleep until
     * a signal is taken. It only ever returns -EINTR, and only once a
     * handler is about to run - an ignored signal does not end it, and
     * one whose default is to end the process ends the process. The
     * handler runs under `mask` and puts the old one back when it
     * returns.
     *
     * glibc's sigsuspend and sigwaitinfo-free waiting loops are built
     * on this; so is the classic "block, check, sigsuspend" idiom,
     * which is the only race-free way to wait for a signal at all. */
    case SYS64_RT_SIGSUSPEND:
        if (a2 != 8) return (uint64_t)-22;                     /* -EINVAL */
        if (!user_range_ok(a1, 8)) return (uint64_t)-14;       /* -EFAULT */
        signal64_push_mask(*(const uint64_t*)a1);
        /* Parked until something wakes it, then re-issued; returns
         * -EINTR as soon as a signal is deliverable under `mask`. */
        return wait_restart(args, nr, 0);

    case SYS64_SOCKETPAIR: {
        int* sv = (int*)args->a4;
        int type = (int)(a2 & 0xFF);
        int p, q, s0, s1;

        if (a1 != 1) return (uint64_t)-97;             /* -EAFNOSUPPORT */
        if (type != 1) return (uint64_t)-94;           /* -ESOCKTNOSUPPORT */
        if (!sv) return (uint64_t)-14;

        p = pipe64_create();
        if (p < 0) return (uint64_t)-23;
        q = pipe64_create();
        if (q < 0) { pipe64_unref(p, 0, 0); return (uint64_t)-23; }

        s0 = fd_alloc(3);
        if (s0 < 0) { pipe64_unref(p,0,0); pipe64_unref(q,0,0);
                      return (uint64_t)-24; }
        fd_init_pipe(s0, p, q, (a2 & O_NONBLOCK) != 0, (a2 & O_CLOEXEC) != 0);

        s1 = fd_alloc(3);
        if (s1 < 0) { fd_release(s0); pipe64_unref(q,0,0);
                      return (uint64_t)-24; }
        /* Crossed: what s0 writes, s1 reads. */
        fd_init_pipe(s1, q, p, (a2 & O_NONBLOCK) != 0, (a2 & O_CLOEXEC) != 0);

        sv[0] = s0;
        sv[1] = s1;
        socketpairs_made++;
        return 0;
    }

    /* fcntl(fd, cmd, arg).
     *
     * Only the commands that are really about the descriptor. The file
     * locking ones are answered as success without locking anything,
     * which is a lie of exactly the kind Milestone 72 spent its whole
     * length removing - so it is confined to the case where it is
     * harmless and said out loud: there is one process holding the
     * prefix at a time here, so an advisory lock has nobody to advise. */
    case SYS64_FCNTL: {
        if (a1 >= FD_MAX || !fds[a1].used) return (uint64_t)-9;
        switch (a2) {
        case F_GETFD:
            return fds[a1].cloexec ? FD_CLOEXEC : 0;
        case F_SETFD:
            fds[a1].cloexec = (a3 & FD_CLOEXEC) ? 1 : 0;
            return 0;
        case F_GETFL:
            /* O_RDWR because nothing here tracks the access mode a file
             * was opened with; the flag callers actually test for is
             * O_NONBLOCK, which is tracked. */
            return (uint64_t)(O_RDWR | (fds[a1].nonblock ? O_NONBLOCK : 0));
        case F_SETFL:
            fds[a1].nonblock = (a3 & O_NONBLOCK) ? 1 : 0;
            return 0;
        case F_DUPFD:
        case F_DUPFD_CLOEXEC: {
            int nfd = fd_alloc((int)a3);
            if (nfd < 0) return (uint64_t)-24;         /* -EMFILE */
            fds[nfd] = fds[a1];
            fds[nfd].cloexec = (a2 == F_DUPFD_CLOEXEC);
            fd_take_ref(nfd);
            return (uint64_t)nfd;
        }
        case 1033:                 /* F_ADD_SEALS: kept by nobody, refused to nobody */
            return 0;
        case 1034:                 /* F_GET_SEALS: none */
            return 0;
        case F_GETLK:
        case F_SETLK:
        case F_SETLKW:
            return 0;
        default:
            return (uint64_t)-22;                      /* -EINVAL */
        }
    }

    case SYS64_DUP: {
        int nfd;
        if (a1 >= FD_MAX || !fds[a1].used) return (uint64_t)-9;
        nfd = fd_alloc(3);
        if (nfd < 0) return (uint64_t)-24;
        fds[nfd] = fds[a1];
        fds[nfd].cloexec = 0;                          /* dup never copies it */
        fd_take_ref(nfd);
        return (uint64_t)nfd;
    }

    /* dup2(old, new) and dup3(old, new, flags). The new descriptor is
     * closed first if it was open, which is the part that matters: this
     * is how a shell wires a pipe onto stdout, and how Wine hands a
     * socket to a child at a number it agreed in advance. */
    case SYS64_DUP2:
    case SYS64_DUP3: {
        if (a1 >= FD_MAX || !fds[a1].used) return (uint64_t)-9;
        if (a2 >= FD_MAX) return (uint64_t)-9;
        if (a1 == a2) return nr == SYS64_DUP3 ? (uint64_t)-22 : a2;
        fd_release((int)a2);
        fds[a2] = fds[a1];
        fds[a2].cloexec = (nr == SYS64_DUP3 && (a3 & O_CLOEXEC)) ? 1 : 0;
        fd_take_ref(a2);
        return a2;
    }

    case SYS64_LSEEK: {
        uint64_t base;
        if (a1 < 3 || a1 >= FD_MAX || !fds[a1].used) return (uint64_t)-9;
        switch (a3) {
        case SEEK_SET_: base = 0; break;
        case SEEK_CUR_: base = fds[a1].pos; break;
        case SEEK_END_: base = ramfs64_size(fds[a1].node); break;
        default: return (uint64_t)-22;
        }
        fds[a1].pos = base + a2;
        return fds[a1].pos;
    }

    /* access(path, mode). ld.so calls this before anything else, on
     * /etc/ld.so.preload, and treats -ENOSYS as fatal enough to stop
     * looking - so answering it is the difference between a loader that
     * searches for a library and one that gives up. */
    /* readlink(path, buf, bufsiz).
     *
     * Only /proc/self/exe, and that one earns its place: it is how a
     * program finds out where it was installed. Wine uses it to locate
     * its own lib directory, and without it Wine computes the path to
     * ntdll.so as (null) and stops - which is exactly how this came to
     * be implemented. There is no /proc here, so the answer is
     * remembered when the program is loaded.
     *
     * readlink does not NUL-terminate, and a caller that assumed it did
     * would read past what it was given. */
    case SYS64_READLINK:
        return do_readlink((const char*)a1, (char*)a2, a3);

    case SYS64_READLINKAT:
        if ((int64_t)(int32_t)a1 != AT_FDCWD_
            && ((const char*)a2)[0] != '/') return (uint64_t)-9;
        return do_readlink((const char*)a2, (char*)a3, args->a4);

    /* statfs(2) and fstatfs(2).
     *
     * 50,820 calls in one prefix run answered -ENOSYS. Wine asks how
     * much room a drive has every time it looks at one, and a drive
     * whose size cannot be read is one it keeps asking about.
     *
     * The layout is Linux's on x86-64, checked against the host rather
     * than written from memory: 120 bytes, f_type at 0 through f_flags
     * at 80, and TMPFS_MAGIC because that is what this filesystem most
     * nearly is - ramfs64 keeps a file's bytes in RAM, so the free space
     * it should report is the free space the frame allocator has. The
     * numbers are therefore real rather than invented: a program that
     * asks whether there is room to write gets an answer that becomes
     * false in the same way the host's does. */
    case SYS64_STATFS:
    case SYS64_FSTATFS: {
        uint8_t* out;
        uint64_t total, free_frames;

        if (nr == SYS64_STATFS) {
            char path[PROC64_PATH_MAX];
            int64_t e = abs_path((const char*)a1, path);
            if (e) return (uint64_t)e;
            if (ramfs64_lookup(path) < 0) return (uint64_t)-2;   /* -ENOENT */
            out = (uint8_t*)a2;
        } else {
            if (a1 >= FD_MAX || !fds[a1].used) return (uint64_t)-9;
            out = (uint8_t*)a2;
        }

        if (!out || !user_range_ok((uint64_t)out, 120)) return (uint64_t)-14;

        total       = pmm64_total_frames();
        free_frames = pmm64_free_frames();

        for (uint64_t i = 0; i < 120; i++) out[i] = 0;
        *(uint64_t*)(out +  0) = 0x01021994ULL;    /* f_type: TMPFS_MAGIC */
        *(uint64_t*)(out +  8) = PAGE64_SIZE;      /* f_bsize              */
        *(uint64_t*)(out + 16) = total;            /* f_blocks             */
        *(uint64_t*)(out + 24) = free_frames;      /* f_bfree              */
        *(uint64_t*)(out + 32) = free_frames;      /* f_bavail             */
        *(uint64_t*)(out + 40) = ramfs64_count();  /* f_files              */
        /* Inodes are not preallocated, so what is free is what the
         * allocator could still turn into one. */
        *(uint64_t*)(out + 48) = free_frames;      /* f_ffree              */
        *(uint64_t*)(out + 64) = RAMFS64_NAME_MAX - 1; /* f_namelen        */
        *(uint64_t*)(out + 72) = PAGE64_SIZE;      /* f_frsize             */
        return 0;
    }

    /* The extended-attribute writes and removals.
     *
     * A filesystem with no attributes cannot store one, and Linux says
     * so with -EOPNOTSUPP rather than -ENOSYS; removing one that was
     * never there is -ENODATA, the same answer the reads give. The
     * distinction is not pedantry - it is the reason these are here.
     * Wine passes an errno it does not recognise through
     * errno_to_status, and 38 is not one it maps, so every -ENOSYS
     * became a `Converting errno 38` and a failure several layers up. */
    case SYS64_SETXATTR:
    case SYS64_LSETXATTR:
    case SYS64_FSETXATTR:
        return (uint64_t)-95;                      /* -EOPNOTSUPP */

    case SYS64_REMOVEXATTR:
    case SYS64_LREMOVEXATTR:
    case SYS64_FREMOVEXATTR:
        return (uint64_t)-61;                      /* -ENODATA */

    /* kill(2).
     *
     * Chromium asks for this twice in a run and got -ENOSYS both times,
     * which is what a process tree gets from a kernel whose only signal
     * calls are tkill and tgkill - and both of those begin
     * `if (tid != proc64_current_pid()) return -ESRCH`, so until now
     * nothing here could signal anything but itself.
     *
     * To itself, the signal is delivered now, on this frame, exactly as
     * tgkill does it: raise() and abort() expect the handler to have run
     * by the time the call returns, not at some later syscall.
     *
     * To another process, there is no frame to rewrite - the target may
     * be blocked, or on no CPU at all - so the signal is recorded and
     * acted on where the target next returns from a syscall. See the
     * delivery point in syscall64_dispatch.
     */
    case SYS64_KILL: {
        int pid = (int)(int32_t)a1;
        int sig = (int)(int32_t)a2;
        proc64_t* target;
        registers64_t self;

        if (sig < 0 || sig >= 64) return (uint64_t)-22;    /* -EINVAL */

        /* pid <= 0 selects a process group, every process the caller may
         * signal, or the caller's own group. This kernel has no process
         * groups and no credentials to decide "may" with, so there is no
         * honest answer: refused rather than quietly signalling one
         * process and reporting that a group was signalled. */
        if (pid <= 0) return (uint64_t)-38;                /* -ENOSYS */

        target = proc64_get(pid);
        if (!target || !target->used || target->exited)
            return (uint64_t)-3;                           /* -ESRCH  */

        /* Signal 0 is the existence check and nothing else: the checks
         * above are the whole of its work. */
        if (sig == 0) return 0;

        /* To itself and blocked: pending, like any other blocked
         * signal, until the mask lets it through. */
        if (pid == proc64_current_pid() &&
            (signal64_blocked(sched64_current()) & (1ull << sig))) {
            int rc = signal64_raise(pid, sig);
            /* A sibling that does not block it may take it. */
            if (rc == 0) sched64_wake_pid(pid);
            return (uint64_t)(int64_t)rc;
        }

        if (pid == proc64_current_pid()) {
            frame_from_args(args, 0, &self);
            if (signal64_deliver_from(sig, &self, 0, pid))    /* SI_USER */
                sched64_resume(&self);                 /* never returns */
            if (signal64_disposition(pid, sig) == SIG64_DISP_IGNORE)
                return 0;
            die_by_signal(sig);
            return 0;
        }

        {
            int rc = signal64_raise(pid, sig);
            /* And wake it, because a sleeping process never reaches the
             * boundary where a pending signal is taken. Linux interrupts
             * a blocking syscall for exactly this reason. */
            if (rc == 0) sched64_wake_pid(pid);
            return (uint64_t)(int64_t)rc;
        }
    }

    /* tkill(2) and tgkill(2): a signal addressed to one thread.
     *
     * glibc's abort() is raise(SIGABRT), and raise is tgkill(getpid(),
     * gettid(), sig). With no tgkill it got -ENOSYS, and abort's
     * fallback for a signal it cannot send is an instruction the CPU
     * refuses - so a missing syscall arrived two steps later as a
     * general protection fault that halted the machine.
     *
     * That self-signal was all this used to do: `if (tid !=
     * proc64_current_pid()) return -ESRCH`, on the reasoning that every
     * tgkill measured in a prefix run was a thread naming itself. Two
     * things were wrong with it. A tid is not a pid - gettid(2) returns
     * a task slot and getpid(2) a process - so the comparison was
     * between different numbers that happened to agree for a
     * single-threaded process. And chrome.exe is not single-threaded:
     * its StackSamplingProfiler calls NtSuspendThread on the main
     * thread, the wineserver implements that by sending the target
     * SIGUSR1 and then asking it for its register context, and -ESRCH
     * to that tgkill left the server believing the thread had died -
     * it clears unix_pid and unix_tid on ESRCH - while the thread
     * itself ran on, permanently marked suspended. Every wait that
     * thread then made was answered with STATUS_PENDING by a server
     * that will not let a suspended thread acquire anything, which is
     * where chrome.exe stopped: waiting forever on an unowned mutex
     * that was signalled the whole time.
     *
     * So the target is a thread, named by slot, and the signal reaches
     * that thread and no other. */
    case SYS64_TKILL:
    case SYS64_TGKILL: {
        int tgid = (nr == SYS64_TGKILL) ? (int)(int32_t)a1 : -1;
        int tid  = (nr == SYS64_TGKILL) ? (int)(int32_t)a2 : (int)(int32_t)a1;
        int sig  = (nr == SYS64_TGKILL) ? (int)(int32_t)a3 : (int)(int32_t)a2;
        int slot, tpid;
        registers64_t self;

        if (sig < 0 || sig >= 64) return (uint64_t)-22;     /* -EINVAL */
        if (tid <= 0)             return (uint64_t)-22;     /* -EINVAL */
        if (nr == SYS64_TGKILL && tgid <= 0) return (uint64_t)-22;

        /* A tid here is a task slot counted from one, because that is
         * what gettid(2) returns. */
        slot = tid - 1;
        tpid = sched64_task_pid(slot);
        if (tpid < 0) return (uint64_t)-3;                  /* -ESRCH */

        /* tgkill's first argument names the thread group the tid must
         * belong to, and checking it is the whole reason the call
         * exists alongside tkill: a tid recycled into another process
         * must not be signalled by a caller that meant the old one.
         * Every thread of a process answers the same pid here, because
         * clone(2) gives a new task its creator's - so the group is
         * expressible and this is a real check rather than a skipped
         * one. */
        if (nr == SYS64_TGKILL && tpid != tgid) return (uint64_t)-3;

        if (sig == 0) return 0;                  /* the existence check */

        if (slot == sched64_current() &&
            (signal64_blocked(slot) & (1ull << sig))) {
            return (uint64_t)(int64_t)signal64_raise_task(slot, sig);
        }

        if (slot == sched64_current()) {
            /* Entered as if the signal had arrived on the way out of
             * this call: the frame is this syscall's, so a handler that
             * returns resumes after it, and one that does not returns
             * wherever it decides to. raise() and abort() want the
             * handler to have run by the time the call returns, not at
             * some later syscall. */
            frame_from_args(args, 0, &self);
            if (signal64_deliver_from(sig, &self, -6, tpid))   /* SI_TKILL */
                sched64_resume(&self);
            if (signal64_disposition(tpid, sig) == SIG64_DISP_IGNORE)
                return 0;

            /* Uncaught. The default action for the signals that get
             * here - SIGABRT among them - is to end the process, which
             * is what abort() is asking for in the first place. */
            die_by_signal(sig);
            return 0;
        }

        /* Another thread. There is no frame to rewrite - it may be
         * blocked, or on no CPU at all - so the signal is recorded
         * against its slot and acted on where that thread next returns
         * from a syscall, and the thread is woken so that it reaches
         * that point. See the delivery in syscall64_dispatch. */
        {
            int rc = signal64_raise_task(slot, sig);
            if (rc == 0) sched64_wake_tid(slot);
            return (uint64_t)(int64_t)rc;
        }
    }

    /* sched_yield(2).
     *
     * A caller spinning on a lock calls this to let the holder run, and
     * -ENOSYS turns that into a spin that never lets go of the CPU
     * until the timer takes it away. This scheduler already knows how
     * to hand the CPU on without blocking, so the answer was there;
     * only the number was missing.
     *
     * The frame is built with rax = 0 and the return address left where
     * it is, unlike the waiting calls above it, which set rip back by
     * two so the syscall re-executes. A yield does not want restarting:
     * it wants to come back having already succeeded. */
    case SYS64_SCHED_YIELD: {
        registers64_t self, next;
        vmspace64_t next_space;
        uint64_t next_fs;

        frame_from_args(args, 0, &self);
        if (sched64_yield_current(&self, &next, &next_space, &next_fs)) {
            vmspace64_switch(&next_space);
            write_msr(0xC0000100u, next_fs);
            sched64_resume(&next);                     /* never returns */
        }
        /* The only runnable task. Linux returns 0 here too - the call
         * succeeded, there was simply nobody to yield to. */
        return 0;
    }

    /* uname(2).
     *
     * Six fixed 65-byte fields, 390 bytes in all, checked against the
     * host: sysname at 0, nodename at 65, release at 130, version at
     * 195, machine at 260, domainname at 325.
     *
     * It says Linux because that is the ABI this kernel implements and
     * every caller reads the field to decide which one it is talking
     * to; answering "Novaris" would be truthful about the wrong
     * question and would send glibc and Wine down paths written for
     * nothing. The release is a version this kernel really does behave
     * like - modern enough that a caller does not go looking for
     * pre-2.6 fallbacks it would not find here.
     *
     * The nodename is the part that was costing something. Wine's RPC
     * runtime asks for the computer name before it will hand off a
     * named pipe, and -ENOSYS there became `rpcrt4_ncacn_np_handoff
     * Failed to retrieve the computer name, error 2`. */
    case SYS64_UNAME: {
        char* out = (char*)a1;
        static const char* const f[6] = {
            "Linux", "novaris", "6.1.0", "#1 SMP NovarisOS", "x86_64", "(none)"
        };
        if (!out || !user_range_ok(a1, 390)) return (uint64_t)-14;
        for (uint64_t i = 0; i < 390; i++) out[i] = 0;
        for (int k = 0; k < 6; k++) kstrlcpy(out + k * 65, f[k], 65);
        return 0;
    }

    /* getrusage(2). Zeroed rather than invented.
     *
     * This kernel does not account per-process CPU time, and a made-up
     * number is worse than a zero: a caller that divides by it, or
     * compares two samples to measure progress, gets nonsense instead
     * of an obvious nothing. The struct is 144 bytes and its first two
     * fields are the timevals every caller actually reads. */
    case SYS64_GETRUSAGE: {
        uint8_t* out = (uint8_t*)a2;
        if (!out || !user_range_ok(a2, 144)) return (uint64_t)-14;
        for (uint64_t i = 0; i < 144; i++) out[i] = 0;
        return 0;
    }

    /* setpriority(2). Accepted and ignored: this scheduler is round
     * robin and has no priorities to set, and a program that lowers its
     * own is asking to be polite rather than asking a question. */
    case SYS64_SETPRIORITY:
        return 0;

    /* sysinfo(2). The layout is Linux's on x86-64, checked against the
     * host: 112 bytes, uptime at 0, totalram at 32, mem_unit at 104.
     *
     * The memory figures are the frame allocator's, in units of a page,
     * which is what mem_unit is for - so a caller that multiplies gets
     * the real number of bytes rather than a number this kernel made
     * up. There is no swap on this machine and saying so is the honest
     * answer, not a placeholder. */
    case SYS64_SYSINFO: {
        uint8_t* out = (uint8_t*)a1;
        if (!out || !user_range_ok(a1, 112)) return (uint64_t)-14;
        for (uint64_t i = 0; i < 112; i++) out[i] = 0;
        {   /* Monotonic since boot, which is what uptime means - not
             * the wall clock, which clock64_realtime answers. */
            uint64_t sec = 0, nsec = 0;
            clock64_now(&sec, &nsec);
            *(uint64_t*)(out + 0) = sec;                     /* uptime  */
        }
        *(uint64_t*)(out +  32) = pmm64_total_frames();      /* totalram */
        *(uint64_t*)(out +  40) = pmm64_free_frames();       /* freeram  */
        *(uint16_t*)(out +  80) = (uint16_t)proc64_count();  /* procs    */
        *(uint32_t*)(out + 104) = PAGE64_SIZE;               /* mem_unit */
        return 0;
    }

    /* The affinity pair. One CPU, said plainly.
     *
     * getaffinity returns the number of bytes it wrote, which is what
     * glibc uses to size its own mask - returning 0 there makes a
     * caller believe it has no CPUs at all. setaffinity accepts any
     * mask that includes the only processor there is. */
    case SYS64_SCHED_GETAFFINITY: {
        uint8_t* out = (uint8_t*)a3;
        uint64_t len = a2 < 8 ? a2 : 8;
        if (!out || !user_range_ok(a3, len)) return (uint64_t)-14;
        if (a2 < 8) return (uint64_t)-22;                    /* -EINVAL */
        for (uint64_t i = 0; i < 8; i++) out[i] = 0;
        out[0] = 1;                                          /* CPU 0    */
        return 8;
    }

    case SYS64_SCHED_SETAFFINITY:
        return 0;

    /* prlimit64(2), which is how glibc answers getrlimit.
     *
     * wineserver asks for RLIMIT_NOFILE at startup and sizes its own
     * descriptor handling by the answer, so -ENOSYS there is not
     * harmless: it leaves the server guessing about the one number this
     * milestone spent two runs raising. The limits reported are this
     * kernel's real ones - the descriptor table, the process table -
     * rather than the large round numbers a stub would invent. */
    case SYS64_PRLIMIT64: {
        uint64_t* old = (uint64_t*)args->a4;
        uint64_t cur, max;

        switch ((int)a2) {
        case 7:  cur = max = PROC64_FD_MAX;   break;   /* RLIMIT_NOFILE */
        case 6:  cur = max = PROC64_MAX;      break;   /* RLIMIT_NPROC  */
        /* 64 pages, which is what execve builds - see STACK_PAGES in
         * do_execve. Reported rather than a round 8MB, because a caller
         * that believes the larger number and recurses will find the
         * guard page instead. */
        case 3:  cur = max = 64 * PAGE64_SIZE; break;          /* STACK */
        default: cur = max = ~0ULL;           break;   /* RLIM_INFINITY */
        }
        if (old) {
            if (!user_range_ok(args->a4, 16)) return (uint64_t)-14;
            old[0] = cur;
            old[1] = max;
        }
        /* A new limit is accepted and ignored: these are properties of
         * the kernel's tables, and a process cannot lower what it does
         * not own. Refusing would fail callers that only ever set the
         * soft limit to the hard one. */
        return 0;
    }

    /* The extended-attribute reads, which this filesystem does not have.
     *
     * -ENOSYS is the wrong refusal and it was costing something: Wine
     * converts an errno it does not recognise through errno_to_status,
     * and 38 is not one it maps. -ENODATA is what Linux answers for an
     * attribute that is not set, which is true of every attribute here,
     * and callers already handle it because it is the ordinary case on
     * a filesystem that supports attributes and simply has none. */
    case SYS64_GETXATTR:
    case SYS64_LGETXATTR:
    case SYS64_FGETXATTR:
        return (uint64_t)-61;                      /* -ENODATA */

    /* utimensat(2). Accepted, and it does not lie about more than it
     * has to: ramfs64 keeps no timestamps, so there is nothing to
     * store, and reporting failure is the worse answer of the two.
     * setupapi copies a file and then stamps it; -ENOSYS there turned
     * into 76 `Converting errno 38` and a copy error for every driver
     * .inf in the prefix. */
    case SYS64_UTIMENSAT:
        return 0;

    /* faccessat(2) and faccessat2(2), which is faccessat with flags.
     *
     * Both answer the question access(2) answers, and answer it the
     * same way: this kernel has no permission bits to test, so a path
     * that resolves is a path that is accessible. AT_FDCWD is the only
     * directory descriptor a caller uses here, and a relative path is
     * resolved against the working directory by abs_path, which is what
     * AT_FDCWD means. */
    case SYS64_FACCESSAT:
    case SYS64_FACCESSAT2: {
        char path[PROC64_PATH_MAX];
        int64_t e;
        /* -100 is AT_FDCWD. Anything else would need the descriptor's
         * directory, which nothing asks for; refused rather than
         * silently resolved against the wrong place. */
        if ((int)(int32_t)a1 != -100) return (uint64_t)-22;   /* -EINVAL */
        e = abs_path((const char*)a2, path);
        if (e) return (uint64_t)e;
        return ramfs64_lookup(path) >= 0 ? 0 : (uint64_t)-2;  /* -ENOENT */
    }

    case SYS64_ACCESS: {
        char path[PROC64_PATH_MAX];
        int64_t e = abs_path((const char*)a1, path);
        if (e) return (uint64_t)e;
        return ramfs64_lookup(path) >= 0 ? 0 : (uint64_t)-2;
    }

    case SYS64_STAT: {
        char path[PROC64_PATH_MAX];
        int64_t e = abs_path((const char*)a1, path);
        if (e) return (uint64_t)e;
        return do_stat(path, (void*)a2, 1);
    }

    case SYS64_LSTAT: {
        char path[PROC64_PATH_MAX];
        int64_t e = abs_path((const char*)a1, path);
        if (e) return (uint64_t)e;
        return do_stat(path, (void*)a2, 0);
    }

    case SYS64_NEWFSTATAT: {
        char path[PROC64_PATH_MAX];
        int64_t e;
        if ((int64_t)(int32_t)a1 != AT_FDCWD_
            && ((const char*)a2)[0] != '/') return (uint64_t)-9;
        e = abs_path((const char*)a2, path);
        if (e) return (uint64_t)e;
        return do_stat(path, (void*)a3,
                       !(args->a4 & AT_SYMLINK_NOFOLLOW_));
    }

    /* pread64/pwrite64(fd, buf, count, offset). A positioned read that
     * does not move the file offset - which is how ld.so reads a
     * library's program headers while keeping its place, and the first
     * thing it wanted once it could open the library at all. */
    case SYS64_PREAD64: {
        if (a1 < 3 || a1 >= FD_MAX || !fds[a1].used) return (uint64_t)-9;
        return (uint64_t)ramfs64_read(fds[a1].node, args->a4,
                                      (void*)a2, a3);
    }

    case SYS64_PWRITE64: {
        if (a1 < 3 || a1 >= FD_MAX || !fds[a1].used) return (uint64_t)-9;
        return (uint64_t)ramfs64_write(fds[a1].node, args->a4,
                                       (const void*)a2, a3);
    }

    /* getdents64(fd, buf, count). The one call a flat path table could
     * not have answered at all: it enumerates a directory, which needs
     * children to enumerate.
     *
     * The file offset counts entries rather than bytes, which is legal -
     * d_off is opaque to the caller and only ever fed back to lseek. */
    case SYS64_GETDENTS64: {
        uint8_t* out = (uint8_t*)a2;
        uint64_t written = 0;
        int dir;

        if (a1 < 3 || a1 >= FD_MAX || !fds[a1].used) return (uint64_t)-9;
        dir = fds[a1].node;
        if (!ramfs64_is_dir(dir)) return (uint64_t)-20;   /* -ENOTDIR */

        for (;;) {
            uint64_t index = fds[a1].pos;
            const char* name;
            uint64_t ino, reclen, namelen;
            uint8_t type;
            int child;

            /* "." and ".." are not stored as nodes; they are
             * synthesised here, the way a real filesystem does. */
            if (index == 0) {
                name = "."; ino = (uint64_t)dir + 1; type = 4;
            } else if (index == 1) {
                int up = ramfs64_parent(dir);
                name = ".."; ino = (uint64_t)(up < 0 ? dir : up) + 1;
                type = 4;
            } else if (ramfs64_child(dir, index - 2, &child)) {
                name = ramfs64_name(child);
                ino  = (uint64_t)child + 1;
                type = ramfs64_is_dir(child) ? 4 : 8;   /* DT_DIR/DT_REG */
            } else {
                break;                                   /* end of it */
            }

            namelen = kstrlen(name);
            /* d_ino(8) d_off(8) d_reclen(2) d_type(1) name+NUL, rounded
             * to 8 so the next record starts aligned. */
            reclen = (8 + 8 + 2 + 1 + namelen + 1 + 7) & ~7ULL;
            if (written + reclen > a3) break;

            *(uint64_t*)(out + written)      = ino;
            *(uint64_t*)(out + written + 8)  = (int64_t)index + 1;
            *(uint16_t*)(out + written + 16) = (uint16_t)reclen;
            *(uint8_t*)(out + written + 18)  = type;
            kmemcpy(out + written + 19, name, namelen);
            out[written + 19 + namelen] = 0;

            written += reclen;
            fds[a1].pos++;
        }
        return written;
    }

    case SYS64_RMDIR: {
        char path[PROC64_PATH_MAX];
        int64_t e = abs_path((const char*)a1, path);
        if (e) return (uint64_t)e;
        return (uint64_t)(int64_t)ramfs64_rmdir(path);
    }

    case SYS64_MKDIR: {
        char path[PROC64_PATH_MAX];
        int64_t e = abs_path((const char*)a1, path);
        if (e) return (uint64_t)e;
        return do_mkdir(path, (uint32_t)a2);
    }

    case SYS64_MKDIRAT: {
        char path[PROC64_PATH_MAX];
        int64_t e;
        if ((int64_t)(int32_t)a1 != AT_FDCWD_
            && ((const char*)a2)[0] != '/') return (uint64_t)-9;
        e = abs_path((const char*)a2, path);
        if (e) return (uint64_t)e;
        return do_mkdir(path, (uint32_t)a3);
    }

    case SYS64_UNLINK: {
        char path[PROC64_PATH_MAX];
        int64_t e = abs_path((const char*)a1, path);
        if (e) return (uint64_t)e;
        return (uint64_t)(int64_t)ramfs64_unlink(path);
    }

    /* unlinkat(dirfd, path, flags). One call for two operations: with
     * AT_REMOVEDIR it is rmdir and without it is unlink. glibc's
     * remove() and rmdir() both arrive here. */
    case SYS64_UNLINKAT: {
        char path[PROC64_PATH_MAX];
        int64_t e;
        if ((int64_t)(int32_t)a1 != AT_FDCWD_
            && ((const char*)a2)[0] != '/') return (uint64_t)-9;
        e = abs_path((const char*)a2, path);
        if (e) return (uint64_t)e;
        return (uint64_t)(int64_t)((a3 & AT_REMOVEDIR_)
                                   ? ramfs64_rmdir(path)
                                   : ramfs64_unlink(path));
    }

    case SYS64_READ:
        return (uint64_t)fd_read_bytes(args, nr, a1, (void*)a2, a3);

    case SYS64_ECHO:
        last_arg = a1;
        return a1 + 0x1111;
    /* exit(2) ends the calling THREAD. exit_group(2) ends the process.
     *
     * Treating them as the same thing is a real divergence and it was
     * observable: userland/thread64.s, run on Linux with exit(60), hung
     * - the parent thread ended and the parked child kept the process
     * alive. Novaris passed that same program, because it had only one
     * behaviour for both. */
    case SYS64_EXIT: {
        registers64_t next;
        vmspace64_t next_space;
        uint64_t next_fs;

        thread_exits++;

        /* clear_child_tid, now that this thread will never run in ring 3
         * again: zero the word and wake whoever is joining. Linux does
         * it in mm_release, at the same point and for the same reason. */
        {
            int t = sched64_current();
            if (t >= 0 && t < SCHED64_MAX_TASKS && clear_child_tid[t]) {
                uint64_t w = clear_child_tid[t];
                clear_child_tid[t] = 0;
                if (user_range_ok(w, 4)) {
                    *(volatile uint32_t*)w = 0;
                    futex_wakes += (uint64_t)sched64_wake_futex(
                                       w, 1, 0xFFFFFFFFu, proc64_current_pid());
                }
            }
        }

        /* Whether this is a thread ending or a process ending, asked of
         * the one table that knows.
         *
         * It used to be decided by sched64_exit_current's return value,
         * whose comment said "a sibling is still runnable" - and which
         * answers a different question: whether *any* task is runnable,
         * in any process. So the last thread of a process that exited
         * while anything else in the system had work to do took the
         * thread branch, and its process was never marked exited and
         * never had its files closed.
         *
         * That is not a leak, it is a deadlock, and it is what stopped
         * a prefix run finishing. wineboot starts services.exe and
         * waits - INFINITE - for it either to signal that it is up or
         * to die. services.exe reached exit(2) cleanly at 90% of a run.
         * Its socket to the wineserver stayed open because nothing
         * closed it, so the server never saw end of file, never learned
         * the process was gone, and never woke wineboot. Measured: the
         * server polled to the end of the run without one ready
         * descriptor, and wineboot never printed the "Unexpected
         * termination of services.exe" it prints when it does hear.
         *
         * Counting this process's own tasks separates the two cases.
         * The teardown happens before the switch, while this process is
         * still the current one - close_all_files and proc64_exit both
         * ask who that is. */
        if (sched64_pid_tasks(proc64_current_pid()) <= 1) {
            proc64_t* me = proc64_current();
            int parent = me ? me->parent : 0;

            exit_code = a1;
            vfork_release(me);
            close_all_files();
            proc64_exit(proc64_current_pid(), (int)a1);

            /* The same two things exit_group does once the process is
             * recorded as gone: end the run if this was the program the
             * layer was waiting for, and wake a parent parked in wait4.
             * A process that exits by exit(2) is exactly as finished as
             * one that exits by exit_group, and was being treated as
             * though it were neither. */
            if (leader_pid >= 0 && proc64_current_pid() == leader_pid && !leader_hands_on()) {
                leader_exited = 1;
                leader_leaves_scheduler();
                run_ends_here();             /* never returns */
            }
            if (parent) sched64_wake(PROC64_WAIT_KEY(parent),
                                     SCHED64_MAX_TASKS);
        }

        if (sched64_exit_current(&next, &next_space, &next_fs)) {
            /* Something else is runnable - a sibling of this thread, or
             * another process entirely. Either way there is no
             * returning to the caller: the thread it would return to is
             * gone. */
            vmspace64_switch(&next_space);
            write_msr(0xC0000100u, next_fs);        /* its own TLS */
            sched64_resume(&next);                  /* never returns */
        }
        /* Nothing left to run at all. Falling through leaves ring 3 the
         * way exit_group does. */
        exit_code = a1;
        return a1;
    }

    case SYS64_EXIT_GROUP: {
        registers64_t next;
        vmspace64_t next_space;
        uint64_t next_fs;

        exit_code = a1;
        if (leader_pid >= 0) {
            serial64_puts("NOVARIS64: [exit] pid ");
            serial64_putdec((uint64_t)proc64_current_pid());
            serial64_puts(" status ");
            serial64_putdec(a1 & 0xFF);
            serial64_putc('\n');
        }
        {
            proc64_t* me = proc64_current();
            int parent = me ? me->parent : 0;
            /* The other way a vfork child stops being what its parent is
             * waiting for: it never execs, it just dies. Released before
             * the exit is recorded, so a parent that goes straight from
             * vfork to wait4 finds the child already reapable. */
            vfork_release(me);
            close_all_files();
            proc64_exit(proc64_current_pid(), (int)a1);

            /* The program the layer was waiting for. Whatever else is
             * still running was started by it and is not what the layer
             * asked about. */
            if (leader_pid >= 0 && proc64_current_pid() == leader_pid && !leader_hands_on()) {
                exit_code     = a1;
                leader_exited = 1;
                leader_leaves_scheduler();
                run_ends_here();             /* never returns */
            }
            /* A parent blocked in wait4 is waiting on exactly this. */
            if (parent) sched64_wake(PROC64_WAIT_KEY(parent),
                                     SCHED64_MAX_TASKS);
        }

        /* If another process is runnable, this one ending is not the
         * end of the run - a parent waiting on it has to get its turn.
         * Same machinery as thread exit; the difference is only which
         * table records the status. */
        if (sched64_exit_process(proc64_current_pid(), &next, &next_space,
                                 &next_fs)) {
            /* The address space this process was standing in, freed now
             * that nothing is standing in it.
             *
             * It never was. vmspace64_destroy had call sites on fork's
             * and execve's failure paths and none on the path a process
             * actually leaves by, so every process that ran gave back
             * its descriptors and its slot and kept its memory. One
             * program at a time, that cost nothing and the frames came
             * back when the run ended. A Wine prefix is a hundred
             * processes, and this is what ran the machine out of RAM:
             * 2GB, 524,256 frames, none free, with mmap refusing even
             * the single page of KUSER_SHARED_DATA.
             *
             * Order matters twice. The switch has to come first because
             * destroying the space you are executing in unmaps the
             * tables being walked to do it - vmspace64_destroy refuses
             * that outright - and the check has to come at all because
             * threads share their process's space, as does a vfork
             * child until it execs or dies. Only the kernel half of the
             * mapping is still needed here, and that is the half
             * free_low_half_tables leaves alone. */
            vmspace64_t dying = { vmspace64_current_phys() };
            vmspace64_switch(&next_space);
            write_msr(0xC0000100u, next_fs);
            if (!sched64_space_in_use(dying.pml4_phys)) {
                uint64_t before = pmm64_free_frames();
                vmspace64_destroy(&dying);
                reclaim_report("exit", before);
            }
            sched64_resume(&next);                     /* never returns */
        }
        return a1;
    }
    default:
        /* Said out loud, because there is no strace here and the only
         * way to find out what a real program wants is to let it ask. */
        unimpl_count++;
        last_unimpl = nr;
        /* The first few of each number, and then every thousandth: a
         * program that asks again and again (the wineserver's ptrace, a
         * thousand times a run) was paying for a serial line each time,
         * under the kernel lock - half a million cycles a call. */
        {
            static uint32_t seen[512];
            uint32_t k = nr < 512 ? ++seen[nr] : 1;
            if (k > 3 && k % 1000 != 0) return (uint64_t)-38;
        }
        serial64_puts("NOVARIS64: [enosys pid ");
        serial64_putdec((uint64_t)proc64_current_pid());
        serial64_puts("] syscall ");
        serial64_putdec(nr);
        /* And where it came from, because the number alone cannot tell
         * a Linux syscall from a Windows one.
         *
         * Wine's PE stubs contain a real `syscall` instruction, taken
         * when KUSER_SHARED_DATA.SystemCall is 0, and Windows syscall
         * numbers are small: ntdll's are 0x00-0x1ff. So a stub for
         * NtSomething 0x2c arrives here indistinguishable from sendto,
         * and is reported as an unimplemented sendto with nonsense
         * arguments - one of which, in the run that prompted this, was
         * 0xc0000005, STATUS_ACCESS_VIOLATION.
         *
         * The return address settles it: PE code lives at 0x6fff...,
         * the Wine loader and libc at 0x1000..., so the caller's rip
         * says which world the number belongs to. */
        serial64_puts(" from rip=");
        serial64_puthex(args->ret_rip);
        /* And, for a call that came from PE code, the byte its stub
         * tested to get here.
         *
         * KUSER_SHARED_DATA.SystemCall at 0x7ffe0308 decides whether a
         * Wine syscall stub calls the dispatcher or executes a real
         * `syscall`. Every process maps that page from the same file
         * and - measured, not assumed - the same physical frame, so a
         * write through any mapping of it is visible to all of them.
         * Printing the byte says whether it is 0 because nobody wrote
         * it, or 1 with the stub having branched anyway, which would
         * mean the stub was read wrong rather than the memory. */
        if (args->ret_rip >= 0x00006F0000000000ULL &&
            args->ret_rip <  0x0000700000000000ULL &&
            user_range_ok(0x7ffe0308ULL, 1)) {
            serial64_puts(" SystemCall=");
            serial64_putdec(*(volatile uint8_t*)0x7ffe0308ULL);
            /* Which frame that read actually landed on.
             *
             * The byte reads 1 through this same virtual address at the
             * moment the page is mapped, and 0 here, in the same
             * process. Only two things can do that: the frame holding
             * the byte was overwritten, or this address stopped
             * resolving to that frame. Translating it says which -
             * `phys` against the 0x10a09000 the mapping reported - and
             * reading the byte a second time through the direct map,
             * which does not go through the process page tables at all,
             * says whether the two views of the same frame agree. */
            {
                uint64_t phys = 0;
                if (paging64_translate(0x7ffe0308ULL, &phys) == PAGING64_OK) {
                    serial64_puts(" phys=");
                    serial64_puthex(phys);
                    serial64_puts(" viaphys=");
                    serial64_putdec(*(volatile uint8_t*)phys64_to_virt(phys));
                } else {
                    serial64_puts(" phys=untranslatable");
                }
            }
        }
        serial64_putc('\n');
        /* Linux answers an unimplemented call with -ENOSYS, and programs
         * do check for it, so this is -38 rather than -1. */
        return (uint64_t)-38;
    }
}

uint64_t syscall64_count(void)     { return call_count; }

void syscall64_reset_calls(void) {
    for (int i = 0; i < PROC64_MAX; i++) { calls_by_slot[i] = 0; pid_of_slot[i] = 0; }
    for (int i = 0; i < 512; i++) { calls_by_nr[i] = 0; cycles_by_nr[i] = 0;
                                    srv_calls[i] = 0; srv_cycles[i] = 0; }
    for (int i = 0; i < MAPK_N; i++) mapk_cycles[i] = mapk_calls[i] = mapk_pages[i] = 0;
    calls_reset_tsc = tsc64();
    pf_cycles_total = 0;
    pf_count_total = 0;
    sched64_idle_cycles = 0;
    kmain64_fault_stats(&faults_at_reset[0], &faults_at_reset[1],
                        &faults_at_reset[2]);
    kmain64_segv_reset();
}

/* Who called, and what. Printed at the end of a layer rather than as it
 * happens, because the point is the shape of the run and not any one
 * call - and because printing per call is the syscall trace, which is
 * what made the run too slow to finish in the first place. */
/* For every thread parked on a pipe, whether what it waits for is
 * already in that pipe.
 *
 * This is the question a list of blocked threads cannot answer and the
 * one that decides where to look: a reader waiting on an empty pipe is
 * behaving correctly and the fault is upstream, in whoever should have
 * written. A reader waiting on a pipe that already holds bytes was
 * never woken, and the fault is here.
 *
 * chrome.exe's run ends with every Wine client blocked on a pipe and
 * only the wineserver runnable, so this says which of the two it is. */
void syscall64_report_pipe_waits(void) {
    int said = 0;

    for (int i = 0; i < SCHED64_MAX_TASKS; i++) {
        uint64_t key = sched64_blocked_on(i);
        int p;

        if (!key) continue;
        if ((key & 0xF000000000000000ULL) != 0x3000000000000000ULL) continue;
        p = (int)(key - 0x3000000000000000ULL);
        if (p < 0 || p >= PIPE64_MAX) continue;

        if (!said) {
            serial64_puts("NOVARIS64: [pipewait] who is waiting on what\n");
            said = 1;
        }
        serial64_puts("NOVARIS64: [pipewait] pid ");
        serial64_putdec((uint64_t)sched64_blocked_pid(i));
        serial64_puts(" on pipe ");
        serial64_putdec((uint64_t)p);
        serial64_puts(": ");
        serial64_putdec(pipe64_available(p));
        serial64_puts(" ready, ");
        serial64_putdec((uint64_t)pipe64_writers(p));
        serial64_puts(" writers, ");
        serial64_putdec((uint64_t)pipe64_readers(p));
        serial64_puts(" readers");
        if (pipe64_available(p) > 0)
            serial64_puts("   <- DATA IS THERE AND IT IS ASLEEP");
        serial64_putc('\n');
    }
}

/* Every pipe that has bytes nobody has taken.
 *
 * The pipe-wait report says what blocked readers are waiting for, and
 * found all of them waiting on empty pipes. That answers half the
 * question: the readers are correct and somebody upstream did not
 * write. The other half is whether anything was written that nobody
 * read - a request sitting unread in a pipe is a server that is not
 * listening, and it looks identical from the client side to a server
 * that heard and did not answer.
 *
 * So: every pipe with data in it, and whether any thread is parked on
 * it. Data with a waiter is a wakeup that has not happened yet. Data
 * with no waiter is somebody who should be reading and is not. */
void syscall64_report_unread_pipes(void) {
    int said = 0;

    for (int p = 0; p < PIPE64_MAX; p++) {
        uint64_t avail = pipe64_available(p);
        int waiter = 0;

        if (!avail) continue;

        for (int i = 0; i < SCHED64_MAX_TASKS; i++)
            if (sched64_blocked_on(i) == PIPE64_WAIT_KEY(p)) { waiter = 1; break; }

        if (!said) {
            serial64_puts("NOVARIS64: [unread] pipes holding bytes nobody"
                          " has taken\n");
            said = 1;
        }
        serial64_puts("NOVARIS64: [unread] pipe ");
        serial64_putdec((uint64_t)p);
        serial64_puts(": ");
        serial64_putdec(avail);
        serial64_puts(" bytes, ");
        serial64_putdec((uint64_t)pipe64_writers(p));
        serial64_puts(" writers, ");
        serial64_putdec((uint64_t)pipe64_readers(p));
        serial64_puts(" readers");
        serial64_puts(waiter ? "   <- a thread is parked on it"
                             : "   <- NOBODY IS WAITING FOR IT");
        serial64_putc('\n');
    }
    if (!said)
        serial64_puts("NOVARIS64: [unread] every pipe in the system is"
                      " empty\n");
}

void syscall64_report_calls(void) {
    uint64_t total = 0;

    for (int i = 0; i < PROC64_MAX; i++) total += calls_by_slot[i];
    if (!total) return;

    serial64_puts("NOVARIS64: [calls] ");
    serial64_putdec(total);
    serial64_puts(" total, by pid:");
    for (int i = 0; i < PROC64_MAX; i++) {
        if (!calls_by_slot[i]) continue;
        serial64_puts(" ");
        serial64_putdec((uint64_t)pid_of_slot[i]);
        serial64_puts("=");
        serial64_putdec(calls_by_slot[i]);
        /* Percent, because the absolute numbers are large and the
         * question is which process owns the machine. */
        serial64_puts("(");
        serial64_putdec(calls_by_slot[i] * 100 / total);
        serial64_puts("%)");
    }
    serial64_puts("\n");

    /* The five busiest syscall numbers. A spin shows up here as one
     * number with most of the run in it. */
    serial64_puts("NOVARIS64: [calls] busiest syscalls:");
    for (int k = 0; k < 5; k++) {
        int best = -1;
        uint64_t bestn = 0;
        static int taken[512];
        if (k == 0) for (int i = 0; i < 512; i++) taken[i] = 0;
        for (int i = 0; i < 512; i++) {
            if (taken[i] || calls_by_nr[i] <= bestn) continue;
            bestn = calls_by_nr[i]; best = i;
        }
        if (best < 0) break;
        taken[best] = 1;
        serial64_puts(" ");
        serial64_putdec((uint64_t)best);
        serial64_puts("x");
        serial64_putdec(bestn);
    }
    serial64_puts("\n");

    /* And where the kernel's time went: the share of the layer spent
     * inside syscalls, then the costliest numbers by total cycles, each
     * as nr:calls:cycles-per-call. The rest of the layer is the
     * programs' own work, page faults, and waiting. */
    {
        uint64_t elapsed = tsc64() - calls_reset_tsc, in_sys = 0;
        for (int i = 0; i < 512; i++) in_sys += cycles_by_nr[i];
        {
            static int tk[512];
            uint64_t tot = 0;
            for (int i = 0; i < 512; i++) { tk[i] = 0; tot += srv_cycles[i]; }
            {
                uint64_t w, d, a, r, o;
                epoll64_stats(&w, &d, &a, &r, &o);
                serial64_puts("NOVARIS64: [poll] network pumps for polls ");
                serial64_putdec(net_pumps);
                serial64_puts(" (");
                serial64_putdec(net_pumps ? net_pump_cycles / net_pumps : 0);
                serial64_puts(" cycles each), skipped as fresh ");
                serial64_putdec(net_pumps_skipped);
                serial64_putc('\n');
                net_pumps = net_pumps_skipped = net_pump_cycles = 0;
                serial64_puts("NOVARIS64: [epoll] waits ");
                serial64_putdec(w);
                serial64_puts(", entries looked at: dirty ");
                serial64_putdec(d);
                serial64_puts(", always ");
                serial64_putdec(a);
                serial64_puts(", ready ");
                serial64_putdec(r);
                serial64_puts("; reported ");
                serial64_putdec(o);
                serial64_putc('\n');
            }
            {
                static const char* const kn[10] = { "file", "pipe", "socket",
                    "signalfd", "netlink", "inet", "epoll", "badfd", "console", "unconnected" };
                for (int w = 0; w < 2; w++) {
                    serial64_puts(w ? "NOVARIS64: [rw] locked writes by kind:" :
                                      "NOVARIS64: [rw] locked reads by kind:");
                    for (int k = 0; k < 10; k++) {
                        if (!rw_locked[w][k]) continue;
                        serial64_puts(" ");
                        serial64_puts(kn[k]);
                        serial64_puts(":");
                        serial64_putdec(rw_locked[w][k]);
                        serial64_puts(":");
                        serial64_putdec(rw_cycles[w][k] / rw_locked[w][k]);
                        rw_locked[w][k] = rw_cycles[w][k] = 0;
                    }
                    serial64_putc('\n');
                }
            }
            serial64_puts("NOVARIS64: [server] wineserver syscalls under the lock: ");
            serial64_putdec(tot / 1000000u);
            serial64_puts("M cycles; nr:calls:cycles-each(M total):");
            for (int k = 0; k < 14; k++) {
                int b = -1;
                for (int i = 0; i < 512; i++)
                    if (!tk[i] && srv_cycles[i] && (b < 0 || srv_cycles[i] > srv_cycles[b])) b = i;
                if (b < 0) break;
                tk[b] = 1;
                serial64_puts(" ");
                serial64_putdec((uint64_t)b);
                serial64_puts(":");
                serial64_putdec(srv_calls[b]);
                serial64_puts(":");
                serial64_putdec(srv_cycles[b] / srv_calls[b]);
                serial64_puts("(");
                serial64_putdec(srv_cycles[b] / 1000000u);
                serial64_puts("M)");
            }
            serial64_putc('\n');
        }
        serial64_puts("NOVARIS64: [cycles] ");
        serial64_putdec(elapsed / 1000000u);
        serial64_puts("M elapsed, ");
        serial64_putdec(in_sys / 1000000u);
        serial64_puts("M in syscalls (");
        serial64_putdec(elapsed ? in_sys * 100 / elapsed : 0);
        serial64_puts("%), ");
        serial64_putdec(pf_cycles_total / 1000000u);
        serial64_puts("M in ");
        serial64_putdec(pf_count_total);
        serial64_puts(" page faults (");
        serial64_putdec(elapsed ? pf_cycles_total * 100 / elapsed : 0);
        serial64_puts("%, ");
        serial64_putdec(pf_count_total ? pf_cycles_total / pf_count_total : 0);
        serial64_puts(" each), ");
        serial64_putdec(sched64_idle_cycles / 1000000u);
        serial64_puts("M idle (");
        serial64_putdec(elapsed ? sched64_idle_cycles * 100 / elapsed : 0);
        serial64_puts("%); costliest:");
        static int took[512];
        for (int i = 0; i < 512; i++) took[i] = 0;
        for (int k = 0; k < 6; k++) {
            int best = -1;
            uint64_t bestc = 0;
            for (int i = 0; i < 512; i++) {
                if (took[i] || cycles_by_nr[i] <= bestc) continue;
                bestc = cycles_by_nr[i]; best = i;
            }
            if (best < 0) break;
            took[best] = 1;
            serial64_puts(" ");
            serial64_putdec((uint64_t)best);
            serial64_puts(":");
            serial64_putdec(calls_by_nr[best]);
            serial64_puts(":");
            serial64_putdec(calls_by_nr[best] ? bestc / calls_by_nr[best] : 0);
            serial64_puts("(");
            serial64_putdec(elapsed ? bestc * 100 / elapsed : 0);
            serial64_puts("%)");
        }
        serial64_puts("\n");

        /* Faults taken during the layer, and every syscall made at least
         * 5,000 times rather than only the top few. */
        {
            uint64_t f, c, g;
            kmain64_fault_stats(&f, &c, &g);
            serial64_puts("NOVARIS64: [faults] ");
            serial64_putdec((uint32_t)f - (uint32_t)faults_at_reset[0]);
            serial64_puts(" page faults, ");
            serial64_putdec(c - faults_at_reset[1]);
            serial64_puts(" copy-on-write, ");
            serial64_putdec(g - faults_at_reset[2]);
            serial64_puts(" SIGSEGV, ");
            {
                static uint64_t around_at_reset;
                uint64_t now = uspace64_faulted_around();
                serial64_putdec(now - around_at_reset);
                around_at_reset = now;
            }
            {
                extern uint64_t bp_cycles[3], bp_pages;
                serial64_puts(" pages faulted around (per page: alloc ");
                serial64_putdec(bp_pages ? bp_cycles[0] / bp_pages : 0);
                serial64_puts(", zero ");
                serial64_putdec(bp_pages ? bp_cycles[1] / bp_pages : 0);
                serial64_puts(", map ");
                serial64_putdec(bp_pages ? bp_cycles[2] / bp_pages : 0);
                serial64_puts(" cycles)");
                bp_cycles[0] = bp_cycles[1] = bp_cycles[2] = bp_pages = 0;
                {
                    uint64_t h, z; int held;
                    uspace64_zpool_stats(&h, &z, &held);
                    serial64_puts(", pre-zeroed ");
                    serial64_putdec(h);
                    serial64_puts(" taken of ");
                    serial64_putdec(z);
                    serial64_puts(" made, ");
                    serial64_putdec((uint64_t)held);
                    serial64_puts(" waiting");
                }
            }
            serial64_puts("; calls >= 5000:");
            for (int i = 0; i < 512; i++) {
                if (calls_by_nr[i] < 5000) continue;
                serial64_puts(" ");
                serial64_putdec((uint64_t)i);
                serial64_puts("x");
                serial64_putdec(calls_by_nr[i]);
            }
            serial64_puts("\n");
            kmain64_segv_report();
        }

        /* mmap and munmap by kind, as kind:calls:pages:cycles-per-page,
         * then how the reservation list held up. */
        serial64_puts("NOVARIS64: [maps] resv-peak ");
        serial64_putdec(uspace64_resv_peak());
        serial64_puts(" spilled ");
        serial64_putdec(uspace64_resv_spilled());
        serial64_puts(" first-touch ");
        serial64_putdec(uspace64_lazy_faults());
        for (int k = 0; k < MAPK_N; k++) {
            if (!mapk_calls[k]) continue;
            serial64_puts(" ");
            serial64_puts(mapk_name[k]);
            serial64_puts(":");
            serial64_putdec(mapk_calls[k]);
            serial64_puts(":");
            serial64_putdec(mapk_pages[k]);
            serial64_puts(":");
            serial64_putdec(mapk_pages[k] ? mapk_cycles[k] / mapk_pages[k] : 0);
            serial64_puts("(");
            serial64_putdec(elapsed ? mapk_cycles[k] * 100 / elapsed : 0);
            serial64_puts("%)");
        }
        serial64_puts("\n");
    }
}
uint64_t syscall64_last_arg(void)  { return last_arg; }
uint64_t syscall64_exit_code(void) { return exit_code; }
