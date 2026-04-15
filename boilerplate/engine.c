/*
 * engine.c - Supervised Multi-Container Runtime (User Space)
 *
 * Architecture:
 *   Path A (logging): container stdout/stderr -> pipe -> producer thread
 *                     -> bounded buffer -> consumer thread -> log files
 *   Path B (control): CLI process -> UNIX domain socket -> supervisor
 *
 * Synchronization:
 *   - bounded_buffer: mutex + 2 condition variables (not_full, not_empty)
 *     Without them concurrent producers could overwrite the same slot and
 *     concurrent consumers could read partially-written entries.
 *   - metadata_lock: mutex protecting the container linked list so that
 *     concurrent SIGCHLD handling, CLI requests, and ps queries do not
 *     corrupt the list or read torn state.
 */

#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "monitor_ioctl.h"

#define STACK_SIZE          (1024 * 1024)
#define CONTAINER_ID_LEN    32
#define CONTROL_PATH        "/tmp/mini_runtime.sock"
#define LOG_DIR             "logs"
#define CONTROL_MESSAGE_LEN 256
#define CHILD_COMMAND_LEN   256
#define LOG_CHUNK_SIZE      4096
#define LOG_BUFFER_CAPACITY 16
#define DEFAULT_SOFT_LIMIT  (40UL << 20)
#define DEFAULT_HARD_LIMIT  (64UL << 20)

/* ---------------------------------------------------------------
 * Type definitions
 * --------------------------------------------------------------- */
typedef enum {
    CMD_SUPERVISOR = 0,
    CMD_START,
    CMD_RUN,
    CMD_PS,
    CMD_LOGS,
    CMD_STOP
} command_kind_t;

typedef enum {
    CONTAINER_STARTING = 0,
    CONTAINER_RUNNING,
    CONTAINER_STOPPED,
    CONTAINER_KILLED,
    CONTAINER_EXITED
} container_state_t;

typedef enum {
    STOP_REASON_NONE = 0,
    STOP_REASON_NORMAL_EXIT,
    STOP_REASON_STOPPED,
    STOP_REASON_HARD_LIMIT
} stop_reason_t;

typedef struct container_record {
    char               id[CONTAINER_ID_LEN];
    pid_t              host_pid;
    time_t             started_at;
    container_state_t  state;
    stop_reason_t      stop_reason;
    int                stop_requested;
    unsigned long      soft_limit_bytes;
    unsigned long      hard_limit_bytes;
    int                exit_code;
    int                exit_signal;
    char               log_path[PATH_MAX];
    int                pipe_read_fd;
    struct container_record *next;
} container_record_t;

typedef struct {
    char   container_id[CONTAINER_ID_LEN];
    size_t length;
    char   data[LOG_CHUNK_SIZE];
} log_item_t;

typedef struct {
    log_item_t      items[LOG_BUFFER_CAPACITY];
    size_t          head;
    size_t          tail;
    size_t          count;
    int             shutting_down;
    pthread_mutex_t mutex;
    pthread_cond_t  not_empty;
    pthread_cond_t  not_full;
} bounded_buffer_t;

typedef struct {
    command_kind_t kind;
    char           container_id[CONTAINER_ID_LEN];
    char           rootfs[PATH_MAX];
    char           command[CHILD_COMMAND_LEN];
    unsigned long  soft_limit_bytes;
    unsigned long  hard_limit_bytes;
    int            nice_value;
} control_request_t;

typedef struct {
    int  status;
    char message[CONTROL_MESSAGE_LEN];
} control_response_t;

typedef struct {
    char id[CONTAINER_ID_LEN];
    char rootfs[PATH_MAX];
    char command[CHILD_COMMAND_LEN];
    int  nice_value;
    int  log_write_fd;
} child_config_t;

typedef struct {
    int                server_fd;
    int                monitor_fd;
    volatile int       should_stop;
    pthread_t          logger_thread;
    bounded_buffer_t   log_buffer;
    pthread_mutex_t    metadata_lock;
    container_record_t *containers;
} supervisor_ctx_t;

/* Global pointer for signal handlers */
static supervisor_ctx_t *g_ctx = NULL;

/* ---------------------------------------------------------------
 * Usage
 * --------------------------------------------------------------- */
static void usage(const char *prog)
{
    fprintf(stderr,
            "Usage:\n"
            "  %s supervisor <base-rootfs>\n"
            "  %s start <id> <container-rootfs> <command>"
            " [--soft-mib N] [--hard-mib N] [--nice N]\n"
            "  %s run   <id> <container-rootfs> <command>"
            " [--soft-mib N] [--hard-mib N] [--nice N]\n"
            "  %s ps\n"
            "  %s logs <id>\n"
            "  %s stop <id>\n",
            prog, prog, prog, prog, prog, prog);
}

/* ---------------------------------------------------------------
 * Argument parsing
 * --------------------------------------------------------------- */
static int parse_mib_flag(const char *flag,
                          const char *value,
                          unsigned long *target_bytes)
{
    char *end = NULL;
    unsigned long mib;

    errno = 0;
    mib = strtoul(value, &end, 10);
    if (errno != 0 || end == value || *end != '\0') {
        fprintf(stderr, "Invalid value for %s: %s\n", flag, value);
        return -1;
    }
    if (mib > ULONG_MAX / (1UL << 20)) {
        fprintf(stderr, "Value for %s is too large: %s\n", flag, value);
        return -1;
    }
    *target_bytes = mib * (1UL << 20);
    return 0;
}

static int parse_optional_flags(control_request_t *req,
                                int argc, char *argv[],
                                int start_index)
{
    int i;
    for (i = start_index; i < argc; i += 2) {
        char *end = NULL;
        long nv;
        if (i + 1 >= argc) {
            fprintf(stderr, "Missing value for option: %s\n", argv[i]);
            return -1;
        }
        if (strcmp(argv[i], "--soft-mib") == 0) {
            if (parse_mib_flag("--soft-mib", argv[i+1],
                               &req->soft_limit_bytes) != 0)
                return -1;
            continue;
        }
        if (strcmp(argv[i], "--hard-mib") == 0) {
            if (parse_mib_flag("--hard-mib", argv[i+1],
                               &req->hard_limit_bytes) != 0)
                return -1;
            continue;
        }
        if (strcmp(argv[i], "--nice") == 0) {
            errno = 0;
            nv = strtol(argv[i+1], &end, 10);
            if (errno != 0 || end == argv[i+1] || *end != '\0' ||
                nv < -20 || nv > 19) {
                fprintf(stderr,
                        "Invalid value for --nice (expected -20..19): %s\n",
                        argv[i+1]);
                return -1;
            }
            req->nice_value = (int)nv;
            continue;
        }
        fprintf(stderr, "Unknown option: %s\n", argv[i]);
        return -1;
    }
    if (req->soft_limit_bytes > req->hard_limit_bytes) {
        fprintf(stderr,
                "Invalid limits: soft limit cannot exceed hard limit\n");
        return -1;
    }
    return 0;
}

static const char *state_to_string(container_state_t s)
{
    switch (s) {
    case CONTAINER_STARTING: return "starting";
    case CONTAINER_RUNNING:  return "running";
    case CONTAINER_STOPPED:  return "stopped";
    case CONTAINER_KILLED:   return "killed";
    case CONTAINER_EXITED:   return "exited";
    default:                 return "unknown";
    }
}

static const char *reason_to_string(stop_reason_t r)
{
    switch (r) {
    case STOP_REASON_NONE:        return "none";
    case STOP_REASON_NORMAL_EXIT: return "normal_exit";
    case STOP_REASON_STOPPED:     return "stopped";
    case STOP_REASON_HARD_LIMIT:  return "hard_limit_killed";
    default:                      return "unknown";
    }
}

/* ---------------------------------------------------------------
 * Bounded Buffer (producer-consumer, mutex + cond vars)
 *
 * Race conditions prevented:
 *   1. Two producers writing to same tail slot -> mutex serialises
 *   2. Consumer reading half-written entry     -> mutex serialises
 *   3. Busy-wait on full/empty                 -> cond vars block
 *   4. Deadlock on shutdown                    -> broadcast wakes all
 * --------------------------------------------------------------- */
static int bounded_buffer_init(bounded_buffer_t *b)
{
    int rc;
    memset(b, 0, sizeof(*b));
    if ((rc = pthread_mutex_init(&b->mutex, NULL)) != 0) return rc;
    if ((rc = pthread_cond_init(&b->not_empty, NULL)) != 0) {
        pthread_mutex_destroy(&b->mutex);
        return rc;
    }
    if ((rc = pthread_cond_init(&b->not_full, NULL)) != 0) {
        pthread_cond_destroy(&b->not_empty);
        pthread_mutex_destroy(&b->mutex);
        return rc;
    }
    return 0;
}

static void bounded_buffer_destroy(bounded_buffer_t *b)
{
    pthread_cond_destroy(&b->not_full);
    pthread_cond_destroy(&b->not_empty);
    pthread_mutex_destroy(&b->mutex);
}

static void bounded_buffer_begin_shutdown(bounded_buffer_t *b)
{
    pthread_mutex_lock(&b->mutex);
    b->shutting_down = 1;
    pthread_cond_broadcast(&b->not_empty);
    pthread_cond_broadcast(&b->not_full);
    pthread_mutex_unlock(&b->mutex);
}

/*
 * Push a log item into the buffer. Blocks while full.
 * Returns 0 on success, -1 if shutting down.
 */
static int bounded_buffer_push(bounded_buffer_t *b, const log_item_t *item)
{
    pthread_mutex_lock(&b->mutex);
    while (b->count == LOG_BUFFER_CAPACITY && !b->shutting_down)
        pthread_cond_wait(&b->not_full, &b->mutex);
    if (b->shutting_down) {
        pthread_mutex_unlock(&b->mutex);
        return -1;
    }
    b->items[b->tail] = *item;
    b->tail = (b->tail + 1) % LOG_BUFFER_CAPACITY;
    b->count++;
    pthread_cond_signal(&b->not_empty);
    pthread_mutex_unlock(&b->mutex);
    return 0;
}

/*
 * Pop a log item from the buffer. Blocks while empty.
 * Returns 1 on success, 0 when shutting down and buffer empty.
 */
static int bounded_buffer_pop(bounded_buffer_t *b, log_item_t *item)
{
    pthread_mutex_lock(&b->mutex);
    while (b->count == 0 && !b->shutting_down)
        pthread_cond_wait(&b->not_empty, &b->mutex);
    if (b->count == 0 && b->shutting_down) {
        pthread_mutex_unlock(&b->mutex);
        return 0;
    }
    *item = b->items[b->head];
    b->head = (b->head + 1) % LOG_BUFFER_CAPACITY;
    b->count--;
    pthread_cond_signal(&b->not_full);
    pthread_mutex_unlock(&b->mutex);
    return 1;
}

/* ---------------------------------------------------------------
 * Consumer thread: drains buffer -> per-container log files.
 * Exits only after shutdown AND buffer fully drained (no data loss).
 * --------------------------------------------------------------- */
static void *logging_thread(void *arg)
{
    bounded_buffer_t *b = (bounded_buffer_t *)arg;
    log_item_t item;
    char path[PATH_MAX];
    int fd;

    while (bounded_buffer_pop(b, &item)) {
        snprintf(path, sizeof(path), "%s/%s.log", LOG_DIR, item.container_id);
        fd = open(path, O_WRONLY | O_CREAT | O_APPEND, 0644);
        if (fd >= 0) {
            ssize_t w = 0, total = (ssize_t)item.length;
            while (w < total) {
                ssize_t n = write(fd, item.data + w, (size_t)(total - w));
                if (n <= 0) break;
                w += n;
            }
            close(fd);
        }
    }
    return NULL;
}

/* ---------------------------------------------------------------
 * Producer thread: reads pipe from container, pushes to buffer
 * --------------------------------------------------------------- */
typedef struct {
    int              pipe_fd;
    char             container_id[CONTAINER_ID_LEN];
    bounded_buffer_t *buffer;
} producer_args_t;

static void *producer_thread(void *arg)
{
    producer_args_t *pa = (producer_args_t *)arg;
    log_item_t item;
    ssize_t n;

    while ((n = read(pa->pipe_fd, item.data, LOG_CHUNK_SIZE - 1)) > 0) {
        item.data[n] = '\0';
        item.length = (size_t)n;
        strncpy(item.container_id, pa->container_id, CONTAINER_ID_LEN - 1);
        item.container_id[CONTAINER_ID_LEN - 1] = '\0';
        bounded_buffer_push(pa->buffer, &item);
    }
    close(pa->pipe_fd);
    free(pa);
    return NULL;
}

/* ---------------------------------------------------------------
 * Container child entrypoint (runs inside clone())
 *
 * Isolation: PID namespace (CLONE_NEWPID), UTS namespace
 * (CLONE_NEWUTS), mount namespace (CLONE_NEWNS).
 * Filesystem isolation via chroot into container-specific rootfs.
 * /proc mounted so ps and similar tools work.
 * --------------------------------------------------------------- */
static int child_fn(void *arg)
{
    child_config_t *cfg = (child_config_t *)arg;
    char *argv[4];

    /* redirect stdout and stderr to the logging pipe */
    if (cfg->log_write_fd >= 0) {
        dup2(cfg->log_write_fd, STDOUT_FILENO);
        dup2(cfg->log_write_fd, STDERR_FILENO);
        close(cfg->log_write_fd);
    }

    /* UTS namespace: set hostname */
    sethostname(cfg->id, strlen(cfg->id));

    /* filesystem isolation via chroot */
    if (chroot(cfg->rootfs) != 0) {
        perror("chroot");
        return 1;
    }
    if (chdir("/") != 0) {
        perror("chdir");
        return 1;
    }

    /* mount /proc inside container */
    mkdir("/proc", 0555);
    if (mount("proc", "/proc", "proc", 0, NULL) != 0)
        perror("mount /proc");

    /* apply nice value for scheduling experiments */
    if (cfg->nice_value != 0) {
        errno = 0;
        if (nice(cfg->nice_value) == -1 && errno != 0)
            perror("nice");
    }

    /* exec via /bin/sh -c <command> */
    argv[0] = "/bin/sh";
    argv[1] = "-c";
    argv[2] = cfg->command;
    argv[3] = NULL;
    execv("/bin/sh", argv);
    perror("execv");
    return 1;
}

/* ---------------------------------------------------------------
 * Kernel monitor ioctl helpers
 * --------------------------------------------------------------- */
static int register_with_monitor(int fd, const char *cid,
                                 pid_t pid, unsigned long soft,
                                 unsigned long hard)
{
    struct monitor_request req;
    if (fd < 0) return 0;
    memset(&req, 0, sizeof(req));
    req.pid = pid;
    req.soft_limit_bytes = soft;
    req.hard_limit_bytes = hard;
    strncpy(req.container_id, cid, sizeof(req.container_id) - 1);
    return (ioctl(fd, MONITOR_REGISTER, &req) < 0) ? -1 : 0;
}

static int unregister_from_monitor(int fd, const char *cid, pid_t pid)
{
    struct monitor_request req;
    if (fd < 0) return 0;
    memset(&req, 0, sizeof(req));
    req.pid = pid;
    strncpy(req.container_id, cid, sizeof(req.container_id) - 1);
    return (ioctl(fd, MONITOR_UNREGISTER, &req) < 0) ? -1 : 0;
}

/* ---------------------------------------------------------------
 * Metadata helpers
 * --------------------------------------------------------------- */
static container_record_t *find_container(supervisor_ctx_t *ctx,
                                          const char *id)
{
    container_record_t *c;
    for (c = ctx->containers; c; c = c->next)
        if (strncmp(c->id, id, CONTAINER_ID_LEN) == 0)
            return c;
    return NULL;
}

static container_record_t *alloc_record(const control_request_t *req)
{
    container_record_t *c = calloc(1, sizeof(*c));
    if (!c) return NULL;
    strncpy(c->id, req->container_id, CONTAINER_ID_LEN - 1);
    c->started_at       = time(NULL);
    c->state            = CONTAINER_STARTING;
    c->soft_limit_bytes = req->soft_limit_bytes;
    c->hard_limit_bytes = req->hard_limit_bytes;
    c->pipe_read_fd     = -1;
    snprintf(c->log_path, sizeof(c->log_path),
             "%s/%s.log", LOG_DIR, c->id);
    return c;
}

/* ---------------------------------------------------------------
 * Signal handlers
 * --------------------------------------------------------------- */
static void sigchld_handler(int sig) { (void)sig; }

static void sigterm_handler(int sig)
{
    (void)sig;
    if (g_ctx) g_ctx->should_stop = 1;
}

/* ---------------------------------------------------------------
 * Supervisor: start a container
 * --------------------------------------------------------------- */
static int supervisor_start_container(supervisor_ctx_t *ctx,
                                      const control_request_t *req,
                                      control_response_t *resp)
{
    int pfd[2];
    pid_t pid;
    char *stack;
    child_config_t *cfg;
    container_record_t *rec;
    producer_args_t *pa;
    pthread_t ptid;

    /* duplicate-ID check */
    pthread_mutex_lock(&ctx->metadata_lock);
    if (find_container(ctx, req->container_id)) {
        pthread_mutex_unlock(&ctx->metadata_lock);
        resp->status = -1;
        snprintf(resp->message, CONTROL_MESSAGE_LEN,
                 "Container '%s' already exists", req->container_id);
        return -1;
    }
    pthread_mutex_unlock(&ctx->metadata_lock);

    rec = alloc_record(req);
    if (!rec) {
        resp->status = -1;
        snprintf(resp->message, CONTROL_MESSAGE_LEN, "Out of memory");
        return -1;
    }

    if (pipe(pfd) != 0) {
        free(rec);
        resp->status = -1;
        snprintf(resp->message, CONTROL_MESSAGE_LEN,
                 "pipe: %s", strerror(errno));
        return -1;
    }

    cfg = calloc(1, sizeof(*cfg));
    if (!cfg) {
        close(pfd[0]); close(pfd[1]); free(rec);
        resp->status = -1;
        snprintf(resp->message, CONTROL_MESSAGE_LEN, "Out of memory");
        return -1;
    }
    strncpy(cfg->id, req->container_id, CONTAINER_ID_LEN - 1);
    strncpy(cfg->rootfs, req->rootfs, PATH_MAX - 1);
    strncpy(cfg->command, req->command, CHILD_COMMAND_LEN - 1);
    cfg->nice_value   = req->nice_value;
    cfg->log_write_fd = pfd[1];

    stack = malloc(STACK_SIZE);
    if (!stack) {
        close(pfd[0]); close(pfd[1]); free(cfg); free(rec);
        resp->status = -1;
        snprintf(resp->message, CONTROL_MESSAGE_LEN, "Out of memory");
        return -1;
    }

    /* clone with PID + UTS + mount namespaces */
    pid = clone(child_fn, stack + STACK_SIZE,
                CLONE_NEWPID | CLONE_NEWUTS | CLONE_NEWNS | SIGCHLD, cfg);

    if (pid < 0) {
        int e = errno;
        free(stack); close(pfd[0]); close(pfd[1]); free(cfg); free(rec);
        resp->status = -1;
        snprintf(resp->message, CONTROL_MESSAGE_LEN,
                 "clone: %s", strerror(e));
        return -1;
    }

    /* parent: close write end, keep read end for producer */
    close(pfd[1]);
    free(stack);

    rec->host_pid     = pid;
    rec->state        = CONTAINER_RUNNING;
    rec->pipe_read_fd = pfd[0];

    /* insert into metadata list */
    pthread_mutex_lock(&ctx->metadata_lock);
    rec->next = ctx->containers;
    ctx->containers = rec;
    pthread_mutex_unlock(&ctx->metadata_lock);

    mkdir(LOG_DIR, 0755);

    /* register with kernel monitor */
    register_with_monitor(ctx->monitor_fd, req->container_id, pid,
                          req->soft_limit_bytes, req->hard_limit_bytes);

    /* spawn producer thread for this container pipe */
    pa = malloc(sizeof(*pa));
    if (pa) {
        pa->pipe_fd = pfd[0];
        strncpy(pa->container_id, req->container_id, CONTAINER_ID_LEN - 1);
        pa->container_id[CONTAINER_ID_LEN - 1] = '\0';
        pa->buffer = &ctx->log_buffer;
        if (pthread_create(&ptid, NULL, producer_thread, pa) == 0)
            pthread_detach(ptid);
        else { free(pa); close(pfd[0]); }
    } else {
        close(pfd[0]);
    }

    resp->status = 0;
    snprintf(resp->message, CONTROL_MESSAGE_LEN,
             "Container '%s' started (pid %d)", req->container_id, pid);
    fprintf(stderr, "[supervisor] started container '%s' pid=%d\n",
            req->container_id, pid);
    return 0;
}

/* ---------------------------------------------------------------
 * Reap exited children, update metadata
 * --------------------------------------------------------------- */
static void reap_children(supervisor_ctx_t *ctx)
{
    int status;
    pid_t pid;

    while ((pid = waitpid(-1, &status, WNOHANG)) > 0) {
        container_record_t *c;
        pthread_mutex_lock(&ctx->metadata_lock);
        for (c = ctx->containers; c; c = c->next) {
            if (c->host_pid != pid) continue;
            unregister_from_monitor(ctx->monitor_fd, c->id, pid);
            if (WIFEXITED(status)) {
                c->exit_code   = WEXITSTATUS(status);
                c->exit_signal = 0;
                if (c->stop_requested) {
                    c->state       = CONTAINER_STOPPED;
                    c->stop_reason = STOP_REASON_STOPPED;
                } else {
                    c->state       = CONTAINER_EXITED;
                    c->stop_reason = STOP_REASON_NORMAL_EXIT;
                }
            } else if (WIFSIGNALED(status)) {
                c->exit_code   = 0;
                c->exit_signal = WTERMSIG(status);
                if (c->stop_requested) {
                    c->state       = CONTAINER_STOPPED;
                    c->stop_reason = STOP_REASON_STOPPED;
                } else if (c->exit_signal == SIGKILL) {
                    c->state       = CONTAINER_KILLED;
                    c->stop_reason = STOP_REASON_HARD_LIMIT;
                } else {
                    c->state       = CONTAINER_KILLED;
                    c->stop_reason = STOP_REASON_STOPPED;
                }
            }
            fprintf(stderr,
                    "[supervisor] reaped '%s' pid=%d state=%s reason=%s\n",
                    c->id, pid, state_to_string(c->state),
                    reason_to_string(c->stop_reason));
            break;
        }
        pthread_mutex_unlock(&ctx->metadata_lock);
    }
}

/* ---------------------------------------------------------------
 * Handle PS
 * --------------------------------------------------------------- */
static void handle_ps(supervisor_ctx_t *ctx, int cfd)
{
    container_record_t *c;
    char buf[8192];
    int off = 0;

    pthread_mutex_lock(&ctx->metadata_lock);
    off += snprintf(buf + off, sizeof(buf) - (size_t)off,
                    "%-16s %-7s %-10s %-18s %-10s %-10s %-5s %-8s\n",
                    "ID", "PID", "STATE", "REASON",
                    "SOFT_MiB", "HARD_MiB", "EXIT", "STARTED");
    for (c = ctx->containers; c && off < (int)sizeof(buf) - 200; c = c->next) {
        char tb[32];
        struct tm *tm = localtime(&c->started_at);
        strftime(tb, sizeof(tb), "%H:%M:%S", tm);
        off += snprintf(buf + off, sizeof(buf) - (size_t)off,
                        "%-16s %-7d %-10s %-18s %-10lu %-10lu %-5d %-8s\n",
                        c->id, c->host_pid,
                        state_to_string(c->state),
                        reason_to_string(c->stop_reason),
                        c->soft_limit_bytes >> 20,
                        c->hard_limit_bytes >> 20,
                        c->exit_signal
                            ? (128 + c->exit_signal) : c->exit_code,
                        tb);
    }
    pthread_mutex_unlock(&ctx->metadata_lock);

    if (off > 0) {
        ssize_t w = 0;
        while (w < off) {
            ssize_t n = write(cfd, buf + w, (size_t)(off - w));
            if (n <= 0) break;
            w += n;
        }
    }
}

/* ---------------------------------------------------------------
 * Handle LOGS
 * --------------------------------------------------------------- */
static void handle_logs(supervisor_ctx_t *ctx, int cfd, const char *id)
{
    char lp[PATH_MAX];
    char buf[4096];
    ssize_t n;
    int fd;
    container_record_t *c;

    pthread_mutex_lock(&ctx->metadata_lock);
    c = find_container(ctx, id);
    if (!c) {
        pthread_mutex_unlock(&ctx->metadata_lock);
        dprintf(cfd, "Error: container '%s' not found\n", id);
        return;
    }
    strncpy(lp, c->log_path, PATH_MAX - 1);
    lp[PATH_MAX - 1] = '\0';
    pthread_mutex_unlock(&ctx->metadata_lock);

    fd = open(lp, O_RDONLY);
    if (fd < 0) {
        dprintf(cfd, "Log file not found for '%s'\n", id);
        return;
    }
    while ((n = read(fd, buf, sizeof(buf))) > 0)
        write(cfd, buf, (size_t)n);
    close(fd);
}

/* ---------------------------------------------------------------
 * Handle STOP
 * --------------------------------------------------------------- */
static void handle_stop(supervisor_ctx_t *ctx, int cfd, const char *id)
{
    container_record_t *c;
    pid_t target;

    pthread_mutex_lock(&ctx->metadata_lock);
    c = find_container(ctx, id);
    if (!c) {
        pthread_mutex_unlock(&ctx->metadata_lock);
        dprintf(cfd, "Error: container '%s' not found\n", id);
        return;
    }
    if (c->state != CONTAINER_RUNNING && c->state != CONTAINER_STARTING) {
        pthread_mutex_unlock(&ctx->metadata_lock);
        dprintf(cfd, "Container '%s' is not running (state=%s)\n",
                id, state_to_string(c->state));
        return;
    }
    /* set flag BEFORE signaling - attribution requirement */
    c->stop_requested = 1;
    target = c->host_pid;
    pthread_mutex_unlock(&ctx->metadata_lock);

    kill(target, SIGTERM);

    /* give it a moment then force-kill if still alive */
    usleep(500000);
    if (kill(target, 0) == 0)
        kill(target, SIGKILL);

    dprintf(cfd, "Stopped container '%s' (pid %d)\n", id, target);
}

/* ---------------------------------------------------------------
 * Supervisor event loop
 * --------------------------------------------------------------- */
static void supervisor_loop(supervisor_ctx_t *ctx)
{
    while (!ctx->should_stop) {
        fd_set rfds;
        struct timeval tv;
        int rc;
        struct sockaddr_un ca;
        socklen_t clen;
        int cfd;
        control_request_t req;
        control_response_t resp;

        tv.tv_sec = 0;
        tv.tv_usec = 200000;
        FD_ZERO(&rfds);
        FD_SET(ctx->server_fd, &rfds);

        rc = select(ctx->server_fd + 1, &rfds, NULL, NULL, &tv);
        if (rc < 0 && errno != EINTR) { perror("select"); break; }
        reap_children(ctx);
        if (rc <= 0) continue;

        clen = sizeof(ca);
        cfd = accept(ctx->server_fd, (struct sockaddr *)&ca, &clen);
        if (cfd < 0) continue;

        memset(&req,  0, sizeof(req));
        memset(&resp, 0, sizeof(resp));

        if (read(cfd, &req, sizeof(req)) != (ssize_t)sizeof(req)) {
            close(cfd); continue;
        }

        switch (req.kind) {
        case CMD_START:
            supervisor_start_container(ctx, &req, &resp);
            write(cfd, &resp, sizeof(resp));
            break;

        case CMD_RUN: {
            int s = supervisor_start_container(ctx, &req, &resp);
            write(cfd, &resp, sizeof(resp));
            if (s == 0) {
                pid_t tp = -1;
                container_record_t *rc2;
                int ws;

                pthread_mutex_lock(&ctx->metadata_lock);
                rc2 = find_container(ctx, req.container_id);
                if (rc2) tp = rc2->host_pid;
                pthread_mutex_unlock(&ctx->metadata_lock);
                if (tp > 0) {
                    waitpid(tp, &ws, 0);
                    pthread_mutex_lock(&ctx->metadata_lock);
                    rc2 = find_container(ctx, req.container_id);
                    if (rc2) {
                        if (WIFEXITED(ws)) {
                            rc2->exit_code = WEXITSTATUS(ws);
                            rc2->state = CONTAINER_EXITED;
                            rc2->stop_reason = STOP_REASON_NORMAL_EXIT;
                        } else if (WIFSIGNALED(ws)) {
                            rc2->exit_signal = WTERMSIG(ws);
                            rc2->state = rc2->stop_requested
                                ? CONTAINER_STOPPED : CONTAINER_KILLED;
                            rc2->stop_reason = rc2->stop_requested
                                ? STOP_REASON_STOPPED
                                : STOP_REASON_HARD_LIMIT;
                        }
                        resp.status = rc2->exit_signal
                            ? 128 + rc2->exit_signal : rc2->exit_code;
                        snprintf(resp.message, CONTROL_MESSAGE_LEN,
                                 "Container '%s' finished: code=%d sig=%d"
                                 " reason=%s",
                                 rc2->id, rc2->exit_code, rc2->exit_signal,
                                 reason_to_string(rc2->stop_reason));
                    }
                    pthread_mutex_unlock(&ctx->metadata_lock);
                    write(cfd, &resp, sizeof(resp));
                }
            }
            break;
        }

        case CMD_PS:   handle_ps(ctx, cfd);                    break;
        case CMD_LOGS: handle_logs(ctx, cfd, req.container_id); break;
        case CMD_STOP: handle_stop(ctx, cfd, req.container_id); break;

        default:
            resp.status = -1;
            snprintf(resp.message, CONTROL_MESSAGE_LEN, "Unknown command");
            write(cfd, &resp, sizeof(resp));
            break;
        }
        close(cfd);
    }
}

/* ---------------------------------------------------------------
 * Supervisor main
 * --------------------------------------------------------------- */
static int run_supervisor(const char *rootfs)
{
    supervisor_ctx_t ctx;
    struct sockaddr_un addr;
    struct sigaction sa;
    int rc;

    memset(&ctx, 0, sizeof(ctx));
    ctx.server_fd  = -1;
    ctx.monitor_fd = -1;
    g_ctx = &ctx;

    /* open kernel monitor (non-fatal if absent) */
    ctx.monitor_fd = open("/dev/container_monitor", O_RDWR);
    if (ctx.monitor_fd < 0)
        fprintf(stderr,
                "[supervisor] /dev/container_monitor not available\n");

    if ((rc = pthread_mutex_init(&ctx.metadata_lock, NULL)) != 0) {
        errno = rc; perror("mutex_init"); return 1;
    }
    if ((rc = bounded_buffer_init(&ctx.log_buffer)) != 0) {
        errno = rc; perror("buffer_init");
        pthread_mutex_destroy(&ctx.metadata_lock);
        return 1;
    }

    mkdir(LOG_DIR, 0755);

    /* control socket (Path B) */
    ctx.server_fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (ctx.server_fd < 0) { perror("socket"); goto cleanup; }

    unlink(CONTROL_PATH);
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    strncpy(addr.sun_path, CONTROL_PATH, sizeof(addr.sun_path) - 1);

    if (bind(ctx.server_fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        perror("bind"); goto cleanup;
    }
    if (listen(ctx.server_fd, 32) < 0) {
        perror("listen"); goto cleanup;
    }

    /* signal handlers */
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = sigchld_handler;
    sa.sa_flags   = SA_RESTART | SA_NOCLDSTOP;
    sigaction(SIGCHLD, &sa, NULL);

    sa.sa_handler = sigterm_handler;
    sa.sa_flags   = SA_RESTART;
    sigaction(SIGINT,  &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);

    /* start consumer (logger) thread */
    if ((rc = pthread_create(&ctx.logger_thread, NULL,
                             logging_thread, &ctx.log_buffer)) != 0) {
        errno = rc; perror("pthread_create logger"); goto cleanup;
    }

    fprintf(stderr, "[supervisor] Running. rootfs=%s socket=%s\n",
            rootfs, CONTROL_PATH);

    supervisor_loop(&ctx);

    /* orderly shutdown */
    fprintf(stderr, "[supervisor] Shutting down...\n");
    {
        container_record_t *c;
        pthread_mutex_lock(&ctx.metadata_lock);
        for (c = ctx.containers; c; c = c->next)
            if (c->state == CONTAINER_RUNNING ||
                c->state == CONTAINER_STARTING) {
                c->stop_requested = 1;
                kill(c->host_pid, SIGTERM);
            }
        pthread_mutex_unlock(&ctx.metadata_lock);
    }

    /* reap remaining children */
    {
        int st;
        while (waitpid(-1, &st, WNOHANG) > 0)
            ;
    }

    bounded_buffer_begin_shutdown(&ctx.log_buffer);
    pthread_join(ctx.logger_thread, NULL);
    fprintf(stderr, "[supervisor] Logger thread joined.\n");

cleanup:
    bounded_buffer_destroy(&ctx.log_buffer);
    pthread_mutex_destroy(&ctx.metadata_lock);
    if (ctx.server_fd >= 0) { close(ctx.server_fd); unlink(CONTROL_PATH); }
    if (ctx.monitor_fd >= 0) close(ctx.monitor_fd);
    {
        container_record_t *c = ctx.containers;
        while (c) { container_record_t *n = c->next; free(c); c = n; }
    }
    fprintf(stderr, "[supervisor] Clean exit.\n");
    return 0;
}

/* ---------------------------------------------------------------
 * Client: send request to supervisor over UNIX socket (Path B)
 * --------------------------------------------------------------- */
static int send_control_request(const control_request_t *req)
{
    int fd;
    struct sockaddr_un addr;
    char buf[4096];
    ssize_t n;

    fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) { perror("socket"); return 1; }

    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    strncpy(addr.sun_path, CONTROL_PATH, sizeof(addr.sun_path) - 1);

    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        perror("connect: is supervisor running?");
        close(fd);
        return 1;
    }

    if (write(fd, req, sizeof(*req)) != (ssize_t)sizeof(*req)) {
        perror("write"); close(fd); return 1;
    }

    /* PS, LOGS, STOP: supervisor responds with free-form text */
    if (req->kind == CMD_PS || req->kind == CMD_LOGS ||
        req->kind == CMD_STOP) {
        while ((n = read(fd, buf, sizeof(buf))) > 0)
            fwrite(buf, 1, (size_t)n, stdout);
        close(fd);
        return 0;
    }

    /* START, RUN: structured response */
    {
        control_response_t resp;
        memset(&resp, 0, sizeof(resp));
        if (read(fd, &resp, sizeof(resp)) == (ssize_t)sizeof(resp))
            printf("%s\n", resp.message);
        if (req->kind == CMD_RUN && resp.status == 0) {
            memset(&resp, 0, sizeof(resp));
            if (read(fd, &resp, sizeof(resp)) == (ssize_t)sizeof(resp))
                printf("%s\n", resp.message);
        }
    }
    close(fd);
    return 0;
}

/* ---------------------------------------------------------------
 * CLI handlers
 * --------------------------------------------------------------- */
static int cmd_start(int argc, char *argv[])
{
    control_request_t req;
    if (argc < 5) {
        fprintf(stderr,
                "Usage: %s start <id> <rootfs> <cmd>"
                " [--soft-mib N] [--hard-mib N] [--nice N]\n", argv[0]);
        return 1;
    }
    memset(&req, 0, sizeof(req));
    req.kind = CMD_START;
    strncpy(req.container_id, argv[2], CONTAINER_ID_LEN - 1);
    strncpy(req.rootfs,       argv[3], PATH_MAX - 1);
    strncpy(req.command,      argv[4], CHILD_COMMAND_LEN - 1);
    req.soft_limit_bytes = DEFAULT_SOFT_LIMIT;
    req.hard_limit_bytes = DEFAULT_HARD_LIMIT;
    if (parse_optional_flags(&req, argc, argv, 5) != 0) return 1;
    return send_control_request(&req);
}

static int cmd_run(int argc, char *argv[])
{
    control_request_t req;
    if (argc < 5) {
        fprintf(stderr,
                "Usage: %s run <id> <rootfs> <cmd>"
                " [--soft-mib N] [--hard-mib N] [--nice N]\n", argv[0]);
        return 1;
    }
    memset(&req, 0, sizeof(req));
    req.kind = CMD_RUN;
    strncpy(req.container_id, argv[2], CONTAINER_ID_LEN - 1);
    strncpy(req.rootfs,       argv[3], PATH_MAX - 1);
    strncpy(req.command,      argv[4], CHILD_COMMAND_LEN - 1);
    req.soft_limit_bytes = DEFAULT_SOFT_LIMIT;
    req.hard_limit_bytes = DEFAULT_HARD_LIMIT;
    if (parse_optional_flags(&req, argc, argv, 5) != 0) return 1;
    return send_control_request(&req);
}

static int cmd_ps(void)
{
    control_request_t req;
    memset(&req, 0, sizeof(req));
    req.kind = CMD_PS;
    return send_control_request(&req);
}

static int cmd_logs(int argc, char *argv[])
{
    control_request_t req;
    if (argc < 3) {
        fprintf(stderr, "Usage: %s logs <id>\n", argv[0]);
        return 1;
    }
    memset(&req, 0, sizeof(req));
    req.kind = CMD_LOGS;
    strncpy(req.container_id, argv[2], CONTAINER_ID_LEN - 1);
    return send_control_request(&req);
}

static int cmd_stop(int argc, char *argv[])
{
    control_request_t req;
    if (argc < 3) {
        fprintf(stderr, "Usage: %s stop <id>\n", argv[0]);
        return 1;
    }
    memset(&req, 0, sizeof(req));
    req.kind = CMD_STOP;
    strncpy(req.container_id, argv[2], CONTAINER_ID_LEN - 1);
    return send_control_request(&req);
}

/* ---------------------------------------------------------------
 * main
 * --------------------------------------------------------------- */
int main(int argc, char *argv[])
{
    if (argc < 2) { usage(argv[0]); return 1; }

    if (strcmp(argv[1], "supervisor") == 0) {
        if (argc < 3) {
            fprintf(stderr, "Usage: %s supervisor <base-rootfs>\n",
                    argv[0]);
            return 1;
        }
        return run_supervisor(argv[2]);
    }
    if (strcmp(argv[1], "start") == 0) return cmd_start(argc, argv);
    if (strcmp(argv[1], "run")   == 0) return cmd_run(argc, argv);
    if (strcmp(argv[1], "ps")    == 0) return cmd_ps();
    if (strcmp(argv[1], "logs")  == 0) return cmd_logs(argc, argv);
    if (strcmp(argv[1], "stop")  == 0) return cmd_stop(argc, argv);

    usage(argv[0]);
    return 1;
}
