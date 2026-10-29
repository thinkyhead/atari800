/*
 * remote.c - RPC control interface for atari800 (headless agentic debugging).
 *
 * See remote.h for the protocol and command reference.
 *
 * Threading model:
 *   - A listener thread (started lazily on the first Atari800_Frame()) binds a
 *     UNIX socket and spawns one reader thread per connection.
 *   - Reader threads parse a request line, enqueue a RPC_Message into a mailbox,
 *     then block on a condition variable until the executor fills the response.
 *   - The executor runs ONLY on the emulator thread, from REMOTE_Frame() at the
 *     top of Atari800_Frame(). It drains the mailbox and applies the
 *     pause / run-count state machine. No emulator state is ever touched by the
 *     network threads, so there are no data races on the machine.
 *   - Single-stepping arms REMOTE_StepTick(), which is called inside the 6502
 *     instruction loop (cpu.c); when the count is exhausted it requests a
 *     graceful bail-out of CPU_GO at the next instruction boundary.
 *
 * CC0 / public domain.
 */
#include "config.h"

#include <errno.h>
#include <stdarg.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include "akey.h"
#include "atari.h"
#include "cpu.h"
#include "input.h"
#include "log.h"
#include "memory.h"
#include "monitor.h"
#include "remote.h"

#ifdef RPC_ENABLED

/* Forward declarations used before their definitions below. */
static void rpc_arm_skip(void);
static int rpc_bp_count(void);
static int rpc_bp_add(UWORD addr);
static int rpc_bp_remove(UWORD addr);
static int rpc_start_listener(void);
static void *rpc_accept_loop(void *arg);
static void *rpc_client(void *arg);
static ssize_t rpc_read_line(int fd, char *buf, size_t bufsz);
static int rpc_write_all(int fd, const char *buf, size_t len);

/* ------------------------------------------------------------------ */
/* Emulator-thread state (only touched inside REMOTE_Frame / executor) */

#define RPC_MODE_RUNNING 0   /* machine freely running */
#define RPC_MODE_PAUSED  1   /* machine frozen; commands serviced only */
#define RPC_MODE_RUNCOUNT 2  /* running, will pause after N frames */

static int rpc_enabled = 0;
static char rpc_path[256];

static int rpc_started = 0;
static pthread_t rpc_listener_thread;
static int rpc_listen_fd = -1;

static int rpc_mode = RPC_MODE_RUNNING;
static long rpc_run_n = 0;          /* frames to run (RUNCOUNT) */
static long rpc_run_base = 0;       /* Atari800_nframes when run N issued */
static int rpc_steps_active = 0;    /* a step is in progress */
static long rpc_steps_remaining = 0;
static volatile int rpc_break_pending = 0;
static int rpc_quit = 0;

/* ------------------------------------------------------------------ */
/* Command mailbox (guarded; touched by reader threads and the executor) */

typedef struct RPC_Message {
    char line[512];
    pthread_mutex_t mu;
    pthread_cond_t cv;
    int done;
    char *resp;               /* malloc'd complete response */
    size_t resp_len;
    struct RPC_Message *next;
} RPC_Message;

static pthread_mutex_t rpc_queue_mu = PTHREAD_MUTEX_INITIALIZER;
static RPC_Message *rpc_queue_head = NULL;
static RPC_Message *rpc_queue_tail = NULL;

/* ------------------------------------------------------------------ */
/* Small helpers */

static int hexval(int c)
{
    if (c >= '0' && c <= '9')
        return c - '0';
    if (c >= 'a' && c <= 'f')
        return c - 'a' + 10;
    if (c >= 'A' && c <= 'F')
        return c - 'A' + 10;
    return -1;
}

static long hexparse(const char *s, int *ok)
{
    long v = 0;
    int n = 0;
    *ok = 1;
    if (s == NULL) { *ok = 0; return 0; }
    while (*s) {
        int d = hexval(*s);
        if (d < 0) { *ok = 0; return 0; }
        v = v * 16 + d;
        s++;
        n++;
        if (n > 6) { *ok = 0; return 0; }  /* keep within a byte-ish range for protection */
    }
    if (n == 0) *ok = 0;
    return v;
}

/* Fill m->resp with status + length-prefixed body. Called by the executor. */
static void reply(RPC_Message *m, const char *status, const void *body, size_t blen)
{
    char hdr[96];
    int hs = snprintf(hdr, sizeof hdr, "%s\n%zu\n", status, blen);
    m->resp_len = (size_t) hs + blen;
    m->resp = malloc(m->resp_len);
    if (m->resp != NULL) {
        memcpy(m->resp, hdr, (size_t) hs);
        if (blen > 0)
            memcpy(m->resp + hs, body, blen);
    } else {
        m->resp_len = 0;
    }
    pthread_mutex_lock(&m->mu);
    m->done = 1;
    pthread_cond_signal(&m->cv);
    pthread_mutex_unlock(&m->mu);
}

static void reply_ok(RPC_Message *m, const char *text)
{
    reply(m, "ok", text, text != NULL ? strlen(text) : 0);
}

static void reply_err(RPC_Message *m, const char *fmt, ...)
{
    char buf[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    reply(m, "err", buf, strlen(buf));
}

/* ------------------------------------------------------------------ */
/* Command execution (runs only on the emulator thread) */

enum {
    CMD_PING, CMD_PAUSE, CMD_RUN, CMD_STEP, CMD_PEEK, CMD_DUMP,
    CMD_POKE, CMD_FILL, CMD_REGS, CMD_SETREG, CMD_BP, CMD_RESET,
    CMD_QUIT
};

static int lookup_cmd(const char *t)
{
    static const char *names[] = {
        "ping", "pause", "run", "step", "peek", "dump", "poke",
        "fill", "regs", "setreg", "bp", "reset", "quit"
    };
    for (size_t i = 0; i < sizeof names / sizeof names[0]; i++)
        if (strcasecmp(t, names[i]) == 0)
            return (int) i;
    return -1;
}

static void cmd_pokebyte(UWORD addr, UBYTE val)
{
    MEMORY_PutByte(addr, val);
}

static int rpc_execute(RPC_Message *m, char *line)
{
    /* Break into tokens (space separated). First token is the command. */
    char *saveptr = NULL;
    char *tok = strtok_r(line, " \t\r\n", &saveptr);
    char *a1 = strtok_r(NULL, " \t\r\n", &saveptr);
    char *a2 = strtok_r(NULL, " \t\r\n", &saveptr);
    int have1 = a1 != NULL, have2 = a2 != NULL;

    if (tok == NULL) { reply_err(m, "empty command"); return 0; }
    if (strcasecmp(tok, "setpc") == 0) {   /* alias: setpc ADDR == setreg PC ADDR */
        a2 = a1; have2 = have1; a1 = "PC"; have1 = 1; tok = "setreg";
    }

    /* Force current CPU flags into CPU_regP so `regs` reflects live state. */
    CPU_GetStatus();

    switch (lookup_cmd(tok)) {
        case CMD_PING:
            reply_ok(m, "pong");
            return 0;

        case CMD_PAUSE:
            rpc_mode = RPC_MODE_PAUSED;
            reply_ok(m, "paused");
            return 0;

        case CMD_RUN: {
            if (have1) {
                int ok;
                long n = hexparse(a1, &ok);
                if (!ok) { reply_err(m, "run: bad frame count"); return 0; }
                rpc_mode = RPC_MODE_RUNCOUNT;
                rpc_run_n = n;
                rpc_run_base = Atari800_nframes;
                char b[32];
                snprintf(b, sizeof b, "running %ld frames", n);
                reply_ok(m, b);
            } else {
                rpc_mode = RPC_MODE_RUNNING;
                reply_ok(m, "running");
            }
            rpc_steps_active = 0;
            rpc_arm_skip();
            return 0;
        }

        case CMD_STEP: {
            long n = 1;
            if (have1) {
                int ok;
                n = hexparse(a1, &ok);
                if (!ok || n < 1) n = 1;
            }
            rpc_steps_active = 1;
            rpc_steps_remaining = n;
            rpc_mode = RPC_MODE_RUNNING;
            rpc_arm_skip();
            reply_ok(m, "stepping");
            return 0;
        }

        case CMD_PEEK: {
            int ok;
            long addr = hexparse(a1 ? a1 : "0", &ok);
            if (!have1 || !ok) { reply_err(m, "peek: need address"); return 0; }
            long len = have2 ? hexparse(a2, &ok) : 1;
            if (!ok || len < 0 || len > 0xffff) { reply_err(m, "peek: bad length"); return 0; }
            static char hex[65536 * 3 + 8];   /* 0xffff bytes -> hex text */
            size_t o = 0;
            for (long i = 0; i < len && i < 0xffff; i++) {
                UBYTE b = MEMORY_SafeGetByte((UWORD) ((addr + i) & 0xffff));
                o += (size_t) snprintf(hex + o, sizeof hex - o, i ? " %02X" : "%02X", (int) b);
            }
            reply(m, "ok", hex, o);
            return 0;
        }

        case CMD_DUMP: {
            int ok;
            long addr = hexparse(a1 ? a1 : "0", &ok);
            if (!have1 || !ok) { reply_err(m, "dump: need address"); return 0; }
            long len = have2 ? hexparse(a2, &ok) : 256;
            if (!ok || len < 0 || len > 0xffff) { reply_err(m, "dump: bad length"); return 0; }
            static UBYTE raw[65536 + 2];
            for (long i = 0; i < len; i++)
                raw[i] = MEMORY_SafeGetByte((UWORD) ((addr + i) & 0xffff));
            reply(m, "ok", raw, (size_t) len);
            return 0;
        }

        case CMD_POKE: {
            int ok;
            long addr = hexparse(a1 ? a1 : "0", &ok);
            if (!have1 || !ok) { reply_err(m, "poke: need address"); return 0; }
            int wrote = 0;
            for (char *t = a2; t != NULL; t = strtok_r(NULL, " \t\r\n", &saveptr)) {
                long v = hexparse(t, &ok);
                if (!ok || v < 0 || v > 255) { reply_err(m, "poke: bad byte"); return 0; }
                cmd_pokebyte((UWORD) ((addr + wrote) & 0xffff), (UBYTE) v);
                wrote++;
            }
            if (wrote == 0) { reply_err(m, "poke: no bytes"); return 0; }
            reply_ok(m, "ok");
            return 0;
        }

        case CMD_FILL: {
            int ok;
            long addr = hexparse(a1 ? a1 : "0", &ok);
            if (!have1 || !ok) { reply_err(m, "fill: need address"); return 0; }
            long len = have2 ? hexparse(a2, &ok) : 0;
            long val = 0;
            if (!have2 || !ok || len < 0 || len > 0xffff) { reply_err(m, "fill: bad length"); return 0; }
            char *a3 = strtok_r(NULL, " \t\r\n", &saveptr);
            if (a3 != NULL) val = hexparse(a3, &ok);
            if (!ok || val < 0 || val > 255) { reply_err(m, "fill: bad value"); return 0; }
            for (long i = 0; i < len; i++)
                cmd_pokebyte((UWORD) ((addr + i) & 0xffff), (UBYTE) val);
            reply_ok(m, "ok");
            return 0;
        }

        case CMD_REGS: {
            char out[160];
            CPU_GetStatus();
            snprintf(out, sizeof out, "PC=%04x A=%02x X=%02x Y=%02x S=%02x P=%02x %c%c%c%c%c%c",
                     (unsigned) CPU_regPC, (unsigned) CPU_regA, (unsigned) CPU_regX,
                     (unsigned) CPU_regY, (unsigned) CPU_regS, (unsigned) CPU_regP,
                     (CPU_regP & CPU_N_FLAG) ? 'N' : '-',
                     (CPU_regP & CPU_V_FLAG) ? 'V' : '-',
                     (CPU_regP & CPU_D_FLAG) ? 'D' : '-',
                     (CPU_regP & CPU_I_FLAG) ? 'I' : '-',
                     (CPU_regP & CPU_Z_FLAG) ? 'Z' : '-',
                     (CPU_regP & CPU_C_FLAG) ? 'C' : '-');
            reply_ok(m, out);
            return 0;
        }

        case CMD_SETREG: {
            if (!have1) { reply_err(m, "setreg: need register"); return 0; }
            int ok;
            long v = hexparse(a2 ? a2 : "", &ok);
            if (!have2 || !ok) { reply_err(m, "setreg: need value"); return 0; }
            if (strcasecmp(a1, "PC") == 0) {
                CPU_regPC = (UWORD) (v & 0xffff);
            } else if (strcasecmp(a1, "A") == 0) {
                CPU_regA = (UBYTE) (v & 0xff);
            } else if (strcasecmp(a1, "X") == 0) {
                CPU_regX = (UBYTE) (v & 0xff);
            } else if (strcasecmp(a1, "Y") == 0) {
                CPU_regY = (UBYTE) (v & 0xff);
            } else if (strcasecmp(a1, "S") == 0) {
                CPU_regS = (UBYTE) (v & 0xff);
            } else if (strcasecmp(a1, "P") == 0) {
                CPU_regP = (UBYTE) (v & 0xff);
            } else {
                reply_err(m, "setreg: unknown register %s", a1);
                return 0;
            }
            reply_ok(m, "ok");
            return 0;
        }

        case CMD_BP: {
            if (!have1) {
                /* list breakpoints */
                if (rpc_bp_count() == 0) {
                    reply_ok(m, "no breakpoints");
                } else {
                    char out[512];
                    int o = 0;
                    o += snprintf(out + o, sizeof out - o, "%d breakpoints:", rpc_bp_count());
                    for (int i = 0; i < MONITOR_breakpoint_table_size && o < (int) sizeof out - 8; i++) {
                        if (MONITOR_breakpoint_table[i].enabled &&
                            (MONITOR_breakpoint_table[i].condition & MONITOR_BREAKPOINT_PC))
                            o += snprintf(out + o, sizeof out - o, " %04X",
                                          (unsigned) MONITOR_breakpoint_table[i].value);
                    }
                    reply_ok(m, out);
                }
                return 0;
            }
            if (strcasecmp(a1, "clear") == 0) {
                MONITOR_breakpoint_table_size = 0;
                reply_ok(m, "all breakpoints cleared");
                return 0;
            }
            if (have2 && strcasecmp(a2, "clear") == 0) {
                int ok;
                long addr = hexparse(a1 ? a1 : "", &ok);
                if (!ok) { reply_err(m, "bp: bad address"); return 0; }
                int removed = rpc_bp_remove((UWORD) addr);
                reply_ok(m, removed ? "breakpoint removed" : "not found");
                return 0;
            }
            /* add breakpoint */
            int ok;
            long addr = hexparse(a1 ? a1 : "", &ok);
            if (!ok) { reply_err(m, "bp: bad address"); return 0; }
            if (rpc_bp_add((UWORD) addr)) {
                reply_ok(m, "breakpoint set");
            } else {
                reply_err(m, "bp: table full");
            }
            return 0;
        }

        case CMD_RESET: {
            if (have1 && strcasecmp(a1, "warm") == 0) {
                Atari800_Warmstart();
                reply_ok(m, "warm reset");
            } else {
                Atari800_Coldstart();
                reply_ok(m, "cold reset");
            }
            return 0;
        }

        case CMD_QUIT:
            rpc_quit = 1;
            reply_ok(m, "bye");
            return 1;                     /* tell drain loop to stop pulling */

        default:
            reply_err(m, "unknown command: %s", tok ? tok : "?");
            return 0;
    }
}

/* Breakpoint helpers using the existing monitor table. */
static int rpc_bp_count(void)
{
    int n = 0;
    for (int i = 0; i < MONITOR_breakpoint_table_size; i++) {
        MONITOR_breakpoint_cond *e = &MONITOR_breakpoint_table[i];
        if (e->enabled && (e->condition & MONITOR_BREAKPOINT_PC))
            n++;
    }
    return n;
}

static int rpc_bp_add(UWORD addr)
{
    for (int i = 0; i < MONITOR_breakpoint_table_size; i++) {
        MONITOR_breakpoint_cond *e = &MONITOR_breakpoint_table[i];
        if (e->enabled && (e->condition & MONITOR_BREAKPOINT_PC) && e->value == addr)
            return 1;   /* already present */
    }
    if (MONITOR_breakpoint_table_size >= MONITOR_BREAKPOINT_TABLE_MAX)
        return 0;
    MONITOR_breakpoint_cond *e = &MONITOR_breakpoint_table[MONITOR_breakpoint_table_size++];
    e->enabled = TRUE;
    e->condition = MONITOR_BREAKPOINT_PC | MONITOR_BREAKPOINT_EQUAL;
    e->value = addr;
    e->m_addr = 0;
    return 1;
}

static int rpc_bp_remove(UWORD addr)
{
    for (int i = 0; i < MONITOR_breakpoint_table_size; i++) {
        MONITOR_breakpoint_cond *e = &MONITOR_breakpoint_table[i];
        if (e->enabled && (e->condition & MONITOR_BREAKPOINT_PC) && e->value == addr) {
            for (int j = i; j < MONITOR_breakpoint_table_size - 1; j++)
                MONITOR_breakpoint_table[j] = MONITOR_breakpoint_table[j + 1];
            MONITOR_breakpoint_table_size--;
            return 1;
        }
    }
    return 0;
}

/* Drain the mailbox: execute every queued command. Emulator thread only. */
static void rpc_drain(void)
{
    if (!rpc_enabled)
        return;
    for (;;) {
        RPC_Message *m = NULL;
        pthread_mutex_lock(&rpc_queue_mu);
        m = rpc_queue_head;
        if (m != NULL) {
            rpc_queue_head = m->next;
            if (rpc_queue_head == NULL)
                rpc_queue_tail = NULL;
        }
        pthread_mutex_unlock(&rpc_queue_mu);
        if (m == NULL)
            break;
        char work[sizeof m->line];
        strcpy(work, m->line);
        if (rpc_execute(m, work))
            ;   /* quit requested; keep draining so the reader gets its reply */
        if (rpc_quit)
            break;
    }
}

/* ------------------------------------------------------------------ */
/* Public hooks used from atari.c and cpu.c */

int REMOTE_Enabled(void)
{
    return rpc_enabled;
}

void REMOTE_OnBreak(void)
{
    rpc_break_pending = 1;
}

static int rpc_skip_stage = 0;   /* 1 armed, 2 = first instruction after resume */
static unsigned rpc_skip_pc = 0;

static void rpc_arm_skip(void)
{
    rpc_skip_pc = CPU_regPC;
    rpc_skip_stage = 1;
}

int REMOTE_SkipBreak(unsigned pc)
{
    return rpc_skip_stage == 2 && pc == rpc_skip_pc;
}

int REMOTE_StepTick(unsigned pc)
{
    (void) pc;
    if (rpc_break_pending || rpc_mode == RPC_MODE_PAUSED)
        return 1;                       /* stopped: bail out of CPU_GO at once */
    if (rpc_skip_stage == 2)
        rpc_skip_stage = 0;
    else if (rpc_skip_stage == 1)
        rpc_skip_stage = 2;
    if (!rpc_steps_active)
        return 0;
    if (rpc_steps_remaining <= 0) {
        rpc_steps_active = 0;
        rpc_break_pending = 1;
        return 1;
    }
    rpc_steps_remaining--;
    return 0;
}

int REMOTE_Frame(void)
{
    if (!rpc_enabled)
        return 0;
    if (rpc_quit) {                     /* deferred so the "bye" reply is flushed */
        usleep(100000);
        unlink(rpc_path);
        Atari800_Exit(FALSE);
        exit(0);
    }
    if (!rpc_started) {
        rpc_started = 1;
        rpc_start_listener();
    }
    rpc_drain();
    if (rpc_break_pending) {
        rpc_break_pending = 0;
        rpc_mode = RPC_MODE_PAUSED;
    }
    if (rpc_mode == RPC_MODE_PAUSED)
        return 1;                       /* skip this frame: machine is frozen */
    if (rpc_mode == RPC_MODE_RUNCOUNT) {
        if (Atari800_nframes - rpc_run_base >= rpc_run_n) {
            rpc_mode = RPC_MODE_PAUSED;
            return 1;
        }
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* Sockets */

static int rpc_start_listener(void)
{
    struct sockaddr_un sa;
    socklen_t len;

    if (rpc_listen_fd >= 0)
        return 0;

    rpc_listen_fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (rpc_listen_fd < 0) {
        Log_print("RPC: cannot create socket: %s", strerror(errno));
        return -1;
    }

    unlink(rpc_path);
    memset(&sa, 0, sizeof sa);
    sa.sun_family = AF_UNIX;
    strncpy(sa.sun_path, rpc_path, sizeof sa.sun_path - 1);
    len = (socklen_t) SUN_LEN(&sa);

    if (bind(rpc_listen_fd, (struct sockaddr *) &sa, len) < 0) {
        Log_print("RPC: bind %s failed: %s", rpc_path, strerror(errno));
        close(rpc_listen_fd);
        rpc_listen_fd = -1;
        return -1;
    }
    if (listen(rpc_listen_fd, 4) < 0) {
        Log_print("RPC: listen failed: %s", strerror(errno));
        close(rpc_listen_fd);
        rpc_listen_fd = -1;
        return -1;
    }

    if (pthread_create(&rpc_listener_thread, NULL, rpc_accept_loop, NULL) != 0) {
        Log_print("RPC: cannot start listener thread");
        close(rpc_listen_fd);
        rpc_listen_fd = -1;
        return -1;
    }

    Log_print("RPC: control socket open at %s", rpc_path);
    return 0;
}

static void *rpc_accept_loop(void *arg)
{
    (void) arg;
    for (;;) {
        struct sockaddr_un csa;
        socklen_t clen = (socklen_t) sizeof csa;
        int fd = accept(rpc_listen_fd, (struct sockaddr *) &csa, &clen);
        if (fd < 0) {
            if (errno == EINTR)
                continue;
            break;
        }
        pthread_t t;
        if (pthread_create(&t, NULL, rpc_client, (void *) (intptr_t) fd) != 0) {
            close(fd);
        } else {
            pthread_detach(t);
        }
    }
    return NULL;
}

/* Read one \n-terminated line (no leading length prefix). */
static ssize_t rpc_read_line(int fd, char *buf, size_t bufsz)
{
    size_t i = 0;
    while (i + 1 < bufsz) {
        ssize_t n = read(fd, buf + i, 1);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            return -1;
        }
        if (n == 0)
            break;
        if (buf[i] == '\n') {
            buf[i] = '\0';
            return (ssize_t) i;
        }
        i++;
    }
    buf[i] = '\0';
    return i > 0 ? (ssize_t) i : -1;
}

static int rpc_write_all(int fd, const char *buf, size_t len)
{
    while (len > 0) {
        ssize_t n = write(fd, buf, len);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            return -1;
        }
        if (n == 0)
            return -1;
        buf += n;
        len -= (size_t) n;
    }
    return 0;
}

static void *rpc_client(void *arg)
{
    int fd = (int) (intptr_t) arg;

    for (;;) {
        RPC_Message *m = calloc(1, sizeof *m);
        if (m == NULL)
            break;
        pthread_mutex_init(&m->mu, NULL);
        pthread_cond_init(&m->cv, NULL);

        ssize_t n = rpc_read_line(fd, m->line, sizeof m->line);
        if (n <= 0) {
            close(fd);
            pthread_mutex_destroy(&m->mu);
            pthread_cond_destroy(&m->cv);
            free(m);
            return NULL;
        }

        pthread_mutex_lock(&rpc_queue_mu);
        if (rpc_queue_tail != NULL)
            rpc_queue_tail->next = m;
        else
            rpc_queue_head = m;
        rpc_queue_tail = m;
        pthread_mutex_unlock(&rpc_queue_mu);

        /* Wait for the executor (emulator thread) to fill the response. */
        pthread_mutex_lock(&m->mu);
        while (!m->done)
            pthread_cond_wait(&m->cv, &m->mu);
        if (m->resp_len > 0)
            rpc_write_all(fd, m->resp, m->resp_len);
        pthread_mutex_unlock(&m->mu);

        free(m->resp);
        pthread_mutex_destroy(&m->mu);
        pthread_cond_destroy(&m->cv);
        free(m);
    }
    return NULL;
}

/* ------------------------------------------------------------------ */

void REMOTE_Init(const char *path)
{
    if (path == NULL)
        return;
    strncpy(rpc_path, path, sizeof rpc_path - 1);
    rpc_path[sizeof rpc_path - 1] = '\0';
    rpc_enabled = 1;
    rpc_mode = RPC_MODE_RUNNING;
    Log_print("RPC: control socket configured at %s", rpc_path);
}

#endif /* RPC_ENABLED */
