/**
 * @file pdm_supervisor.c
 * @brief QNX supervisor for pdm_gateway: shared memory, /dev/pdm, watchdog, restart.
 *
 *  - Creates the shared memory /pdm_shm (pdm_shm.h). It outlives the worker, so a
 *    restarted worker continues with the same health score and counters.
 *  - Starts pdm_gateway -s and restarts it when it dies (SIGCHLD, noticed at once)
 *    or when one of its heartbeats stops (watchdog: dsp thread 3 s, net thread 30 s;
 *    e.g. after `kill -STOP`). Measures death -> new worker ready.
 *  - Serves /dev/pdm (QNX resource manager): `cat /dev/pdm` prints the live status,
 *    and keeps working while the worker is down because it reads only shared memory.
 *
 * Runs as root (attaching a path under /dev needs the pathspace ability).
 * Usage: pdm_supervisor -n <node_id> [-b broker] [-p port] [-q 0|1] [-r dsp_prio] [-R net_prio]
 *                       [-w path/to/pdm_gateway] [-t dsp_watchdog_ms]
 */
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <libgen.h>
#include <limits.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/dispatch.h>
#include <sys/iofunc.h>
#include <sys/mman.h>
#include <sys/neutrino.h>
#include <sys/wait.h>
#include <unistd.h>

#include "esp_timer.h"
#include "pdm_shm.h"

#define SUPERVISOR_PRIO   40      /* above the worker's threads: the watchdog must run */
#define NET_WATCHDOG_MS   30000   /* MQTT connect can block for a while */
#define DEV_PATH          "/dev/pdm"

static pdm_shm_t *s_shm;
static char s_node[32];
static int64_t s_sup_start_us;

/* Worker state, owned by the main thread; read by the resmgr thread (informational). */
static volatile pid_t s_worker = -1;
static volatile int64_t s_worker_spawn_us;

extern char **environ;

/* ------------------------------------------------------------------ /dev/pdm */

static const char *sig_name(int sig)
{
    switch (sig) {
    case SIGKILL: return "SIGKILL";
    case SIGSEGV: return "SIGSEGV";
    case SIGTERM: return "SIGTERM";
    case SIGABRT: return "SIGABRT";
    case SIGBUS: return "SIGBUS";
    case SIGFPE: return "SIGFPE";
    case SIGINT: return "SIGINT";
    default: return "signal";
    }
}

static int format_status(char *buf, size_t cap)
{
    pdm_snapshot_t s;
    const bool have = pdm_shm_read(s_shm, &s);
    const int64_t now = esp_timer_get_time();
    const pid_t pid = s_worker;
    int n = 0;
#define OUT(...) do { if ((size_t)n < cap) n += snprintf(buf + n, cap - (size_t)n, __VA_ARGS__); } while (0)
    OUT("QNX predictive-maintenance gateway (node %s)\n", s_node);
    if (!have) {
        OUT("state        : waiting for the first window\n");
    } else {
        OUT("state        : %s\n", s.state);
        OUT("health       : %.1f %%\n", (double)s.health);
        OUT("last window  : %" PRIu32 "  nn=%s  tree=%s  p(normal,imbalance,loose)=%.2f %.2f %.2f\n",
            s.window_id, s.cls[0] ? s.cls : "-", s.tree[0] ? s.tree : "-", (double)s.p[0], (double)s.p[1],
            (double)s.p[2]);
        OUT("windows      : %" PRIu32 " (idle %" PRIu32 ", gaps %" PRIu32 ", duplicates %" PRIu32 ", dropped %" PRIu32
            ", bad %" PRIu32 ")  faults raised: %" PRIu32 "\n",
            s.engine.windows, s.engine.idle, s.engine.gaps, s.engine.duplicates, s.dropped, s.bad, s.engine.faults);
        OUT("mqtt         : %s  rx %" PRIu32 "  reconnects %" PRIu32 "\n",
            s.mqtt_connected ? "connected" : "DISCONNECTED", s.rx, s.reconnects);
        OUT("timing (10 s): features avg %u max %u us | nn avg %u max %u us\n", s.feat_us.avg, s.feat_us.max,
            s.nn_us.avg, s.nn_us.max);
        OUT("               wake-up avg %u max %u us | rx->result avg %u max %u us\n", s.wake_us.avg,
            s.wake_us.max, s.proc_us.avg, s.proc_us.max);
        OUT("               worst since worker start: wake-up %u us, rx->result %u us\n", s.wake_max_all_us,
            s.proc_max_all_us);
        OUT("priorities   : dsp %s %d, net %s %d, supervisor SCHED_FIFO %d\n",
            s.dsp_prio ? "SCHED_FIFO" : "default", s.dsp_prio, s.net_prio ? "SCHED_FIFO" : "default",
            s.net_prio, SUPERVISOR_PRIO);
    }
    if (pid > 0) {
        OUT("worker       : pid %d, up %" PRId64 " s\n", (int)pid, (now - s_worker_spawn_us) / 1000000);
    } else {
        OUT("worker       : DOWN (restarting)\n");
    }
    OUT("supervisor   : up %" PRId64 " s, restarts %" PRIu32, (now - s_sup_start_us) / 1000000, s_shm->restarts);
    if (s_shm->restarts) {
        OUT(", last: %s\n               worker ready in %.1f ms, ", s_shm->last_death_reason,
            (double)s_shm->last_recovery_us / 1000.0);
        if (s_shm->last_online_us > 0) {
            OUT("back on MQTT in %.0f ms (the broker held the windows meanwhile)",
                (double)s_shm->last_online_us / 1000.0);
        } else {
            OUT("reconnecting to MQTT ...");
        }
    }
    OUT("\n");
#undef OUT
    return n < (int)cap ? n : (int)cap - 1;
}

static int io_read(resmgr_context_t *ctp, io_read_t *msg, RESMGR_OCB_T *ocb)
{
    int status = iofunc_read_verify(ctp, msg, ocb, NULL);
    if (status != EOK) {
        return status;
    }
    if ((msg->i.xtype & _IO_XTYPE_MASK) != _IO_XTYPE_NONE) {
        return ENOSYS;
    }
    static char buf[2048];   /* only the resmgr thread uses it */
    const int len = format_status(buf, sizeof(buf));
    iofunc_ocb_t *o = (iofunc_ocb_t *)ocb;   /* RESMGR_OCB_T is void unless overridden */
    const off_t off = o->offset;
    int nbytes = 0;
    if (off < len) {
        nbytes = len - (int)off;
        if ((size_t)nbytes > msg->i.nbytes) {
            nbytes = (int)msg->i.nbytes;
        }
    }
    o->offset += nbytes;
    MsgReply(ctp->rcvid, nbytes, buf + off, (size_t)nbytes);
    return _RESMGR_NOREPLY;
}

static void *resmgr_thread(void *arg)
{
    (void)arg;
    static resmgr_connect_funcs_t cfuncs;
    static resmgr_io_funcs_t iofuncs;
    static iofunc_attr_t attr;

    dispatch_t *dpp = dispatch_create();
    if (dpp == NULL) {
        perror("dispatch_create");
        return NULL;
    }
    iofunc_func_init(_RESMGR_CONNECT_NFUNCS, &cfuncs, _RESMGR_IO_NFUNCS, &iofuncs);
    iofuncs.read = io_read;
    iofunc_attr_init(&attr, S_IFCHR | 0444, NULL, NULL);

    resmgr_attr_t rattr;
    memset(&rattr, 0, sizeof(rattr));
    rattr.nparts_max = 1;
    rattr.msg_max_size = 2048;
    if (resmgr_attach(dpp, &rattr, DEV_PATH, _FTYPE_ANY, 0, &cfuncs, &iofuncs, &attr) == -1) {
        perror("resmgr_attach " DEV_PATH " (run as root)");
        return NULL;
    }
    printf("supervisor: serving %s\n", DEV_PATH);
    dispatch_context_t *ctp = dispatch_context_alloc(dpp);
    for (;;) {
        if ((ctp = dispatch_block(ctp)) == NULL) {
            continue;
        }
        dispatch_handler(ctp);
    }
    return NULL;
}

/* ------------------------------------------------------------------ worker control */

static char s_worker_path[PATH_MAX];
static char *s_worker_argv[16];

static pid_t spawn_worker(void)
{
    posix_spawnattr_t sa;
    posix_spawnattr_init(&sa);
    sigset_t empty;
    sigemptyset(&empty);
    posix_spawnattr_setsigmask(&sa, &empty);   /* the supervisor blocks signals; the worker must not */
    posix_spawnattr_setflags(&sa, POSIX_SPAWN_SETSIGMASK);
    s_shm->worker_ready_us = 0;
    s_shm->worker_online_us = 0;
    s_shm->worker_pid = 0;
    pid_t pid;
    int err = posix_spawn(&pid, s_worker_path, NULL, &sa, s_worker_argv, environ);
    posix_spawnattr_destroy(&sa);
    if (err != 0) {
        fprintf(stderr, "supervisor: cannot start %s: %s\n", s_worker_path, strerror(err));
        return -1;
    }
    s_worker_spawn_us = esp_timer_get_time();
    printf("supervisor: started worker pid %d\n", (int)pid);
    return pid;
}

static int open_shm(void)
{
    int fd = shm_open(PDM_SHM_NAME, O_RDWR | O_CREAT, 0600);
    if (fd < 0 || ftruncate(fd, sizeof(pdm_shm_t)) != 0) {
        perror("shm " PDM_SHM_NAME);
        return -1;
    }
    void *p = mmap(NULL, sizeof(pdm_shm_t), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);
    if (p == MAP_FAILED) {
        perror("mmap");
        return -1;
    }
    s_shm = p;
    if (s_shm->magic != PDM_SHM_MAGIC || s_shm->version != PDM_SHM_VERSION) {
        memset(s_shm, 0, sizeof(*s_shm));
        s_shm->magic = PDM_SHM_MAGIC;
        s_shm->version = PDM_SHM_VERSION;
        printf("supervisor: new shared memory %s (%zu bytes)\n", PDM_SHM_NAME, sizeof(pdm_shm_t));
    } else {
        printf("supervisor: reusing shared memory %s (restarts so far: %" PRIu32 ")\n", PDM_SHM_NAME,
               s_shm->restarts);
    }
    return 0;
}

static void usage(const char *prog)
{
    fprintf(stderr,
            "usage: %s -n <node_id> [-b broker] [-p port] [-q 0|1] [-r dsp_prio] [-R net_prio]\n"
            "          [-w path/to/pdm_gateway] [-t dsp_watchdog_ms]\n", prog);
}

int main(int argc, char **argv)
{
    const char *broker = "broker.emqx.io", *port = "1883", *dsp_prio = "30", *net_prio = "20", *qos = "1";
    int wd_ms = 3000;
    s_worker_path[0] = '\0';
    int opt;
    while ((opt = getopt(argc, argv, "n:b:p:q:r:R:w:t:h")) != -1) {
        switch (opt) {
        case 'n': snprintf(s_node, sizeof(s_node), "%s", optarg); break;
        case 'b': broker = optarg; break;
        case 'p': port = optarg; break;
        case 'q': qos = optarg; break;
        case 'r': dsp_prio = optarg; break;
        case 'R': net_prio = optarg; break;
        case 'w': snprintf(s_worker_path, sizeof(s_worker_path), "%s", optarg); break;
        case 't': wd_ms = atoi(optarg); break;
        default: usage(argv[0]); return 2;
        }
    }
    if (s_node[0] == '\0') {
        usage(argv[0]);
        return 2;
    }
    if (s_worker_path[0] == '\0') {   /* default: pdm_gateway next to this binary */
        char self[PATH_MAX];
        snprintf(self, sizeof(self), "%s", argv[0]);
        snprintf(s_worker_path, sizeof(s_worker_path), "%s/pdm_gateway", dirname(self));
    }
    int a = 0;
    s_worker_argv[a++] = "pdm_gateway";
    s_worker_argv[a++] = "-s";
    s_worker_argv[a++] = "-n"; s_worker_argv[a++] = s_node;
    s_worker_argv[a++] = "-b"; s_worker_argv[a++] = (char *)broker;
    s_worker_argv[a++] = "-p"; s_worker_argv[a++] = (char *)port;
    s_worker_argv[a++] = "-q"; s_worker_argv[a++] = (char *)qos;
    s_worker_argv[a++] = "-r"; s_worker_argv[a++] = (char *)dsp_prio;
    s_worker_argv[a++] = "-R"; s_worker_argv[a++] = (char *)net_prio;
    s_worker_argv[a] = NULL;
    setvbuf(stdout, NULL, _IOLBF, 0);
    s_sup_start_us = esp_timer_get_time();

    if (open_shm() != 0) {
        return 1;
    }

    /* All signals we care about are handled synchronously by the main thread. */
    sigset_t set;
    sigemptyset(&set);
    sigaddset(&set, SIGCHLD);
    sigaddset(&set, SIGTERM);
    sigaddset(&set, SIGINT);
    pthread_sigmask(SIG_BLOCK, &set, NULL);

    struct sched_param sp = { .sched_priority = SUPERVISOR_PRIO };
    if (pthread_setschedparam(pthread_self(), SCHED_FIFO, &sp) != 0) {
        fprintf(stderr, "supervisor: could not set priority %d\n", SUPERVISOR_PRIO);
    }

    pthread_t rm;
    pthread_create(&rm, NULL, resmgr_thread, NULL);

    s_worker = spawn_worker();
    uint32_t last_hb_dsp = s_shm->hb_dsp, last_hb_net = s_shm->hb_net;
    int64_t hb_dsp_change = esp_timer_get_time(), hb_net_change = hb_dsp_change;
    char pending_reason[48] = "";
    bool recovery_pending = false, online_pending = false;
    int64_t death_us = 0;
    int64_t storm_window_start = 0;
    int storm_count = 0;

    for (;;) {
        const struct timespec tmo = { 0, 50 * 1000 * 1000 };   /* 50 ms */
        siginfo_t info;
        const int sig = sigtimedwait(&set, &info, &tmo);
        const int64_t now = esp_timer_get_time();

        if (sig == SIGTERM || sig == SIGINT) {
            printf("supervisor: stopping\n");
            if (s_worker > 0) {
                kill(s_worker, SIGTERM);
                for (int i = 0; i < 30 && waitpid(s_worker, NULL, WNOHANG) == 0; i++) {
                    usleep(100000);
                }
                kill(s_worker, SIGKILL);
                waitpid(s_worker, NULL, WNOHANG);
            }
            return 0;
        }

        if (sig == SIGCHLD) {
            int st;
            pid_t pid;
            while ((pid = waitpid(-1, &st, WNOHANG)) > 0) {
                if (pid != s_worker) {
                    continue;
                }
                char reason[48];
                if (pending_reason[0]) {
                    snprintf(reason, sizeof(reason), "%s", pending_reason);
                } else if (WIFSIGNALED(st)) {
                    snprintf(reason, sizeof(reason), "killed by %s (%d)", sig_name(WTERMSIG(st)), WTERMSIG(st));
                } else {
                    snprintf(reason, sizeof(reason), "exited with status %d", WEXITSTATUS(st));
                }
                pending_reason[0] = '\0';
                printf("supervisor: worker %d %s -> restarting\n", (int)pid, reason);
                snprintf(s_shm->last_death_reason, sizeof(s_shm->last_death_reason), "%s", reason);
                death_us = now;
                s_shm->last_death_us = now;
                s_worker = -1;

                /* Restart-storm guard: more than 5 deaths in 10 s -> wait 2 s first. */
                if (now - storm_window_start > 10000000) {
                    storm_window_start = now;
                    storm_count = 0;
                }
                if (++storm_count > 5) {
                    printf("supervisor: worker keeps dying, waiting 2 s before restarting\n");
                    sleep(2);
                }
                s_worker = spawn_worker();
                s_shm->restarts++;
                recovery_pending = true;
                online_pending = true;
                s_shm->last_online_us = 0;
                last_hb_dsp = s_shm->hb_dsp;
                last_hb_net = s_shm->hb_net;
                hb_dsp_change = hb_net_change = esp_timer_get_time();
            }
        }

        if (recovery_pending && s_shm->worker_ready_us > death_us) {
            s_shm->last_recovery_us = s_shm->worker_ready_us - death_us;
            recovery_pending = false;
            printf("supervisor: worker %d ready %.1f ms after the failure (state restored from shared memory)\n",
                   (int)s_worker, (double)s_shm->last_recovery_us / 1000.0);
        }

        if (online_pending && s_shm->worker_online_us > death_us) {
            s_shm->last_online_us = s_shm->worker_online_us - death_us;
            online_pending = false;
            printf("supervisor: worker %d back on MQTT %.0f ms after the failure\n", (int)s_worker,
                   (double)s_shm->last_online_us / 1000.0);
        }

        /* Watchdog: heartbeats only count once the worker has finished starting. */
        if (s_worker > 0 && s_shm->worker_ready_us != 0 && pending_reason[0] == '\0') {
            if (s_shm->hb_dsp != last_hb_dsp) {
                last_hb_dsp = s_shm->hb_dsp;
                hb_dsp_change = now;
            }
            if (s_shm->hb_net != last_hb_net) {
                last_hb_net = s_shm->hb_net;
                hb_net_change = now;
            }
            const char *why = NULL;
            if (now - hb_dsp_change > (int64_t)wd_ms * 1000) {
                why = "watchdog: dsp thread stopped";
            } else if (now - hb_net_change > (int64_t)NET_WATCHDOG_MS * 1000) {
                why = "watchdog: net thread stopped";
            }
            if (why) {
                printf("supervisor: %s -> killing worker %d\n", why, (int)s_worker);
                snprintf(pending_reason, sizeof(pending_reason), "%s", why);
                kill(s_worker, SIGKILL);   /* SIGCHLD follows; restarted above */
            }
        }
    }
}
