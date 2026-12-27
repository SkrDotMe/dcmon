/* main.c - dcmon: single-threaded event loop.
 *
 * One poll() waits on: a signalfd (INT/TERM/HUP/QUIT/WINCH/TSTP/CONT),
 * stdin, a timerfd armed with an absolute CLOCK_MONOTONIC deadline, the
 * mountinfo fd (POLLPRI = mount table changed) and, while a network
 * filesystem probe runs, its result pipe.  Nothing busy-waits.  While
 * paused, no source is sampled and only the keyboard, signals and the
 * status message timer wake the loop. */
#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/resource.h>
#include <sys/signalfd.h>
#include <sys/timerfd.h>
#include <time.h>
#include <unistd.h>

#include "alert.h"
#include "app.h"
#include "dckit.h"
#include "renderer.h"
#include "report.h"
#include "terminal.h"
#include "util.h"

#define SLACK_NS     (20 * NS_PER_MS) /* coalesce timers due within 20 ms */
#define SLOW_IV_MS   1000u            /* GPU (NVML ioctls), CPU frequency  */
#define TEMP_IV_MS   2000u
#define DISK_IV_MS   10000u
#define MI_MIN_GAP   NS_PER_SEC       /* rediscover mounts at most 1/s     */
#define MSG_NS       (3 * NS_PER_SEC) /* status message lifetime           */

static app_t A;

static const unsigned STEPS[] = {100, 200, 250, 500, 1000, 2000, 3000, 5000, 10000, 30000, 60000};

static unsigned slow_iv(const app_t *a) { return a->interval_ms > SLOW_IV_MS ? a->interval_ms : SLOW_IV_MS; }
static unsigned temp_iv(const app_t *a) { return a->interval_ms > TEMP_IV_MS ? a->interval_ms : TEMP_IV_MS; }
static unsigned disk_iv(const app_t *a) { return a->interval_ms > DISK_IV_MS ? a->interval_ms : DISK_IV_MS; }

static uint64_t advance(uint64_t t, uint64_t iv, uint64_t now)
{
    t += iv;
    if (t <= now) /* fell behind (suspend, slow mount): resynchronise */
        t = now + iv;
    return t;
}

static int detect_utf8(void)
{
    const char *v = getenv("LC_ALL");
    if (!v || !*v)
        v = getenv("LC_CTYPE");
    if (!v || !*v)
        v = getenv("LANG");
    if (!v || !*v)
        return 1; /* no locale configured: modern terminals are UTF-8 */
    return strcasestr(v, "utf-8") || strcasestr(v, "utf8");
}

static int detect_colors(const config_t *c)
{
    const char *nc = getenv("NO_COLOR"), *t = getenv("TERM"), *ct = getenv("COLORTERM");
    if (c->no_colors || (nc && *nc) || !t || !strcmp(t, "dumb"))
        return CM_NONE;
    if (c->color >= 0)
        return c->color == 24 ? CM_TRUE : c->color == 8 ? CM_256 : c->color ? CM_16 : CM_NONE;
    if ((ct && (strstr(ct, "truecolor") || strstr(ct, "24bit"))) || strstr(t, "direct"))
        return CM_TRUE;
    if (strstr(t, "256"))
        return CM_256;
    return CM_16;
}

static void change_speed(app_t *a, int faster)
{
    unsigned cur = a->interval_ms, nv = cur;
    if (faster) {
        for (size_t i = 0; i < ARRAY_LEN(STEPS); i++)
            if (STEPS[i] < cur)
                nv = STEPS[i];
    } else {
        for (size_t i = ARRAY_LEN(STEPS); i-- > 0;)
            if (STEPS[i] > cur)
                nv = STEPS[i];
    }
    a->interval_ms = nv;
}

enum { K_NONE, K_QUIT, K_SPEED, K_SAMPLE_TEMP, K_SAMPLE_NET, K_VIEW, K_PAUSE };

static void set_msg(app_t *a, const char *s)
{
    snprintf(a->msg, sizeof a->msg, "%s", s);
    a->msg_until = mono_ns() + MSG_NS;
}

static void show_theme(app_t *a, int pick)
{
    a->theme_pick = pick;
    a->theme = dk_choice_theme(pick);
}

/* The theme that was chosen is written to the configuration file of dcmon, or
 * for all to the settings shared by the dc programs. */
static void keep_theme(app_t *a, int for_all)
{
    char m[160], how[64], path[512], name[80];
    if (a->cfg.no_config) {
        snprintf(how, sizeof how, "not saved: --no-config");
    } else {
        cli_config_path(path, sizeof path);
        int now = dk_choice_save(a->cfg.config ? a->cfg.config : path, a->theme_pick, for_all, how, sizeof how);
        if (now != DK_NO_THEME)
            show_theme(a, now);
    }
    snprintf(m, sizeof m, "theme %s, %s", dk_choice_name(a->theme_pick, name, sizeof name), how);
    set_msg(a, m);
}

/* A key while a theme is chosen: c, or for a sequence its last byte + 256. */
static int pick_key(app_t *a, int c)
{
    switch (c) {
    case 't': case 'j': case ' ': case 'B' + 256: case 'C' + 256: show_theme(a, dk_choice_next(a->theme_pick, 1)); break;
    case 'T': case 'k': case 'A' + 256: case 'D' + 256: show_theme(a, dk_choice_next(a->theme_pick, -1)); break;
    case '\r': case '\n': case 's':
        a->picking = 0;
        keep_theme(a, c == 's');
        break;
    case 0x1b: case 'q':
        a->picking = 0;
        show_theme(a, a->theme_was);
        break;
    default: break;
    }
    return K_NONE;
}

static int set_view(app_t *a, int v)
{
    a->view = a->view == v ? VIEW_MAIN : v;
    a->scroll = 0;
    return K_VIEW;
}

/* The info and battery views read their data only while open. */
static void load_view(app_t *a)
{
    if (a->view == VIEW_INFO) {
        if (!a->si.loaded)
            sysinfo_load(&a->si);
        sysinfo_ip(&a->si, a->net.sel);
    }
    if (a->view == VIEW_INFO || a->view == VIEW_BAT)
        battery_scan(&a->bat);
}

static int handle_key(app_t *a, int c)
{
    switch (c) {
    case 'q': case 'Q': return K_QUIT;
    case 'p': case 'P': case ' ': a->paused = !a->paused; return K_PAUSE;
    case 't':
        if (a->color_mode == CM_NONE) {
            set_msg(a, "colors are off");
            break;
        }
        a->picking = 1;
        a->theme_was = a->theme_pick;
        show_theme(a, a->theme_pick); /* the shared one may have changed */
        a->msg[0] = '\0';
        break;
    case '+': case '=': change_speed(a, 1); return K_SPEED;
    case '-': case '_': change_speed(a, 0); return K_SPEED;
    case 'r': case 'R':
        hist_clear(&a->cpu.hist);
        hist_clear(&a->mem.hist);
        hist_clear(&a->net.hrx);
        hist_clear(&a->net.htx);
        hist_clear(&a->dio.hist);
        for (unsigned i = 0; i < a->gpu.n; i++)
            hist_clear(&a->gpu.d[i].hist);
        break;
    case 'h': case 'H': case '?': return set_view(a, VIEW_HELP);
    case 'i': case 'I': return set_view(a, VIEW_INFO);
    case 'b': case 'B': return set_view(a, VIEW_BAT);
    case 'n': case 'N': net_cycle(&a->net); return K_SAMPLE_NET;
    case 'd': case 'D': a->disk_detail = !a->disk_detail; break;
    case 'c': case 'C': a->cores = !a->cores; break;
    case 'T': a->temp_detail = !a->temp_detail; return K_SAMPLE_TEMP;
    case 'g': case 'G':
        if (a->gpu.n)
            a->gpu_on = !a->gpu_on;
        break;
    case 'k': a->scroll--; break;
    case 'j': a->scroll++; break;
    default: break;
    }
    return K_NONE;
}

/* Returns the strongest action requested by the bytes read. */
static int handle_input(app_t *a, int *hup)
{
    unsigned char b[64];
    ssize_t n;
    int act = K_NONE;
    do
        n = read(STDIN_FILENO, b, sizeof b);
    while (n < 0 && errno == EINTR);
    if (n <= 0) {
        if (n == 0 || (errno != EAGAIN && errno != EWOULDBLOCK))
            *hup = 1;
        return K_NONE;
    }
    for (ssize_t i = 0; i < n; i++) {
        int r = K_NONE;
        if (b[i] == 0x1b) {
            if (i + 2 < n && (b[i + 1] == '[' || b[i + 1] == 'O')) {
                ssize_t j = i + 2;
                while (j < n && !(b[j] >= 0x40 && b[j] <= 0x7e))
                    j++;
                if (j >= n)
                    break;
                unsigned char f = b[j], p = b[i + 2];
                if (a->picking) {
                    pick_key(a, f + 256);
                    i = j;
                    continue;
                }
                int page = a->rows > 4 ? a->rows - 3 : 1;
                if (f == 'A') a->scroll--;
                else if (f == 'B') a->scroll++;
                else if (f == 'P' || (f == '~' && p == '1' && b[i + 3] == '1')) /* F1 */
                    r = set_view(a, VIEW_HELP);
                else if (f == 'H') a->scroll = 0;
                else if (f == 'F') a->scroll = a->scroll_max;
                else if (f == '~' && p == '5') a->scroll -= page;
                else if (f == '~' && p == '6') a->scroll += page;
                i = j;
            } else if (a->picking) {
                pick_key(a, 0x1b);
            } else {
                a->view = VIEW_MAIN; /* lone Esc: back to the monitor */
                a->scroll = 0;
            }
        } else if (a->picking) {
            r = pick_key(a, b[i]);
        } else {
            r = handle_key(a, b[i]);
        }
        if (r == K_QUIT)
            return K_QUIT;
        if (r > act)
            act = r;
    }
    return act;
}

static void print_stats(uint64_t frames, uint64_t start_ns)
{
    struct rusage ru;
    getrusage(RUSAGE_SELF, &ru);
    double wall = (double)(mono_ns() - start_ns) / 1e9;
    double cpu = (double)ru.ru_utime.tv_sec + (double)ru.ru_utime.tv_usec / 1e6 +
                 (double)ru.ru_stime.tv_sec + (double)ru.ru_stime.tv_usec / 1e6;
    uint64_t out = ob_total();
    fprintf(stderr,
            "dcmon stats: wall %.1f s, frames %llu, output %llu bytes (%.0f B/frame, %.0f B/s)\n"
            "             cpu %.3f s (%.3f%% of one core), max RSS %ld KiB\n",
            wall, (unsigned long long)frames, (unsigned long long)out,
            frames ? (double)out / (double)frames : 0.0, wall > 0 ? (double)out / wall : 0.0, cpu,
            wall > 0 ? cpu * 100.0 / wall : 0.0, ru.ru_maxrss);
}

static void free_all(app_t *a)
{
    cpu_free(&a->cpu);
    mem_free(&a->mem);
    net_free(&a->net);
    disk_free(&a->disk);
    dio_free(&a->dio);
    temp_free(&a->temp);
    gpu_free(&a->gpu);
}

/* Sleep until end; network filesystem probes answer meanwhile. */
static void wait_until(app_t *a, uint64_t end)
{
    for (;;) {
        uint64_t now = mono_ns();
        if (now >= end)
            break;
        int ms = (int)((end - now + NS_PER_MS - 1) / NS_PER_MS);
        if (a->disk.pipe_fd >= 0) {
            struct pollfd pf = {a->disk.pipe_fd, POLLIN, 0};
            if (poll(&pf, 1, ms) > 0)
                disk_on_pipe(&a->disk);
        } else {
            struct timespec ts = {ms / 1000, (long)(ms % 1000) * 1000000L};
            nanosleep(&ts, NULL);
        }
    }
}

/* --once / --json: second sample one interval after the first (taken by the
 * init functions), then print and exit.  Network filesystems answer during
 * the wait or are reported as pending. */
static int run_report(app_t *a)
{
    sigset_t all;
    sigfillset(&all);
    pthread_sigmask(SIG_UNBLOCK, &all, NULL); /* no terminal to restore: Ctrl-C may kill */
    wait_until(a, mono_ns() + a->interval_ms * NS_PER_MS);
    cpu_sample(&a->cpu, 0);
    mem_sample(&a->mem, 0);
    net_sample(&a->net, 0);
    dio_sample(&a->dio, 0);
    cpu_freq_sample(&a->cpu);
    if (a->gpu.n)
        gpu_sample(&a->gpu, 0);
    if (a->temps_on)
        temp_sample(&a->temp, 0);
    battery_scan(&a->bat);
    if (a->cfg.json)
        report_json(a, stdout);
    else
        report_text(a, stdout);
    return fflush(stdout) == 0 && !ferror(stdout) ? 0 : 1;
}

/* --stream: one JSON object per line every interval (JSON Lines), with the
 * same schedules as the monitor: GPU, CPU frequency and batteries at most
 * once a second, temperatures every 2 s, filesystems every 10 s.  Ends on
 * --count, --duration, a signal or when the reader goes away (EPIPE). */
static int run_stream(app_t *a)
{
    sigset_t all;
    sigfillset(&all);
    pthread_sigmask(SIG_UNBLOCK, &all, NULL);
    uint64_t iv = a->interval_ms * NS_PER_MS, now = mono_ns();
    uint64_t next = now + iv, t_slow = 0, t_temp = 0, t_disk = now + disk_iv(a) * NS_PER_MS;
    uint64_t t_end = a->cfg.duration_s ? now + a->cfg.duration_s * NS_PER_SEC : UINT64_MAX;
    for (unsigned lines = 0;;) {
        wait_until(a, next < t_end ? next : t_end);
        now = mono_ns();
        if (now >= t_end)
            return 0;
        cpu_sample(&a->cpu, 0);
        mem_sample(&a->mem, 0);
        net_sample(&a->net, 0);
        dio_sample(&a->dio, 0);
        if (now >= t_slow) {
            cpu_freq_sample(&a->cpu);
            if (a->gpu.n)
                gpu_sample(&a->gpu, 0);
            battery_scan(&a->bat);
            t_slow = now + slow_iv(a) * NS_PER_MS - SLACK_NS;
        }
        if (a->temps_on && now >= t_temp) {
            temp_sample(&a->temp, 0);
            t_temp = now + temp_iv(a) * NS_PER_MS - SLACK_NS;
        }
        if (now >= t_disk) {
            disk_sample(&a->disk);
            t_disk = now + disk_iv(a) * NS_PER_MS - SLACK_NS;
        }
        report_json(a, stdout);
        if (fflush(stdout) != 0 || ferror(stdout))
            return errno == EPIPE ? 0 : 1;
        if (a->cfg.count && ++lines >= a->cfg.count)
            return 0;
        next = advance(next, iv, mono_ns());
    }
}

int main(int argc, char **argv)
{
    config_t cfg;
    struct dk_config shared;
    char err[256];
    dk_load(&shared); /* first, because options may name the user's themes */
    switch (cli_parse(argc, argv, &cfg, err, sizeof err)) {
    case CLI_HELP:
        fputs(cli_usage(), stdout);
        return 0;
    case CLI_VERSION:
        puts("dcmon " DCMON_VERSION);
        return 0;
    case CLI_ERROR:
        fprintf(stderr, "dcmon: %s\nTry 'dcmon --help' for more information.\n", err);
        return 2;
    default:
        break;
    }
    if (!cfg.no_config && cli_config(&cfg, cfg.config, err, sizeof err) != 0) {
        fprintf(stderr, "dcmon: %s\n", err);
        return 2;
    }
    if (!cfg.no_config)
        cli_shared(&cfg, &shared);
    int report = cfg.once || cfg.json || cfg.stream;
    if (!report && (!isatty(STDIN_FILENO) || !isatty(STDOUT_FILENO))) {
        fprintf(stderr, "dcmon: standard input and output must be a terminal "
                        "(use --once or --json for a snapshot)\n");
        return 1;
    }

    app_t *a = &A;
    a->cfg = cfg;
    a->interval_ms = cfg.interval_ms;
    a->cores = cfg.ui_cores != 0;
    a->disk_detail = cfg.ui_disk_details != 0;
    a->temp_detail = cfg.ui_temp_details == 1;
    a->temps_on = !cfg.no_temps;
    a->utf8 = !cfg.ascii && detect_utf8();
    a->color_mode = detect_colors(&cfg);
    show_theme(a, cfg.no_config && cfg.theme < 0 ? 0 : cfg.theme);
    theme_paint(cfg.background != 0);
    if (a->cfg.alert < 0)
        a->cfg.alert = AL_FLASH;
    if (gethostname(a->host, sizeof a->host - 1) != 0)
        a->host[0] = '\0';

    /* Block the signals before anything can start a thread: NVML creates
     * worker threads in nvmlInit(), and threads inherit the signal mask.  If
     * they did not, SIGINT/SIGTERM could be delivered to such a thread and
     * kill dcmon without restoring the terminal. */
    sigset_t set;
    sigemptyset(&set);
    static const int sigs[] = {SIGINT, SIGTERM, SIGHUP, SIGQUIT, SIGWINCH, SIGTSTP, SIGCONT};
    for (size_t i = 0; i < ARRAY_LEN(sigs); i++)
        sigaddset(&set, sigs[i]);
    pthread_sigmask(SIG_BLOCK, &set, NULL);
    signal(SIGPIPE, SIG_IGN);

    cpu_init(&a->cpu);
    mem_init(&a->mem);
    net_init(&a->net, cfg.iface);
    disk_init(&a->disk, cfg.mounts, cfg.nmounts, cfg.all_mounts);
    if (a->temps_on)
        temp_init(&a->temp, cfg.temp_warn, cfg.temp_hot);
    dio_init(&a->dio);
    cpu_freq_sample(&a->cpu);
    if (!cfg.no_gpu)
        a->gpu_on = gpu_init(&a->gpu, NULL) == 0 && cfg.ui_gpu != 0;

    if (report) {
        int rc = cfg.stream ? run_stream(a) : run_report(a);
        free_all(a);
        return rc;
    }

    int sfd = signalfd(-1, &set, SFD_NONBLOCK | SFD_CLOEXEC);
    int tfd = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);
    if (sfd < 0 || tfd < 0) {
        perror("dcmon: signalfd/timerfd");
        return 1;
    }
    if (term_open() != 0) {
        perror("dcmon: cannot configure terminal");
        return 1;
    }
    atexit(term_close);
    term_install_fatal_handlers();
    term_size(&a->cols, &a->rows);

    uint64_t start = mono_ns(), now = start;
    uint64_t iv = a->interval_ms * NS_PER_MS;
    uint64_t t_fast = now + (iv < 250 * NS_PER_MS ? iv : 250 * NS_PER_MS); /* quick first sample */
    uint64_t t_slow = t_fast; /* first GPU sample together with the first fast tick */
    uint64_t t_temp = now + temp_iv(a) * NS_PER_MS;
    uint64_t t_disk = now + disk_iv(a) * NS_PER_MS;
    uint64_t t_end = cfg.duration_s ? now + cfg.duration_s * NS_PER_SEC : UINT64_MAX;
    uint64_t t_mi = UINT64_MAX, armed = 0, frames = 0;
    int quit = 0, dirty = 1;

    while (!quit) {
        now = mono_ns();
        /* Slower sources due within half a refresh are sampled together with
         * the fast tick: one wake-up and one frame instead of two. */
        uint64_t slack = SLACK_NS;
        int sampled = 0;
        if (a->msg[0] && now + SLACK_NS >= a->msg_until) {
            a->msg[0] = '\0';
            dirty = 1;
        }
        int shares = a->theme_pick == DK_SHARED && !a->picking;
        if (shares && dk_changed()) { /* another dc program has saved a theme for all */
            show_theme(a, DK_SHARED);
            dirty = 1;
        }
        if (a->paused)
            goto idle;
        if (now + SLACK_NS >= t_fast) {
            cpu_sample(&a->cpu, 1);
            mem_sample(&a->mem, 1);
            net_sample(&a->net, 1);
            dio_sample(&a->dio, 1);
            t_fast = advance(t_fast, iv, now);
            dirty = 1;
            sampled = 1;
            slack = iv / 2;
        }
        if (now + slack >= t_slow) {
            if (a->gpu_on) /* hidden GPU section costs nothing */
                gpu_sample(&a->gpu, 1);
            cpu_freq_sample(&a->cpu); /* no syscalls where cpufreq is absent */
            if (a->view == VIEW_INFO || a->view == VIEW_BAT)
                battery_scan(&a->bat);
            t_slow = advance(t_slow, slow_iv(a) * NS_PER_MS, now);
            dirty = 1;
        }
        if (a->temps_on && now + slack >= t_temp) {
            temp_sample(&a->temp, a->temp_detail);
            t_temp = advance(t_temp, temp_iv(a) * NS_PER_MS, now);
            dirty |= a->temp.avail;
        }
        if (now + SLACK_NS >= t_mi) {
            disk_discover(&a->disk);
            disk_sample(&a->disk);
            t_mi = UINT64_MAX;
            dirty = 1;
        }
        if (now + slack >= t_disk) {
            disk_sample(&a->disk);
            t_disk = advance(t_disk, disk_iv(a) * NS_PER_MS, now);
            dirty = 1;
        }
        if (sampled && a->cfg.alert != AL_OFF) {
            unsigned risen = alert_eval(a);
            if (risen && (a->cfg.alert & AL_BELL))
                ob_str("\a"); /* sent with the next frame */
        }
    idle:
        if (now >= t_end)
            break;
        if (dirty) {
            render_frame(a);
            frames++;
            dirty = 0;
            if (term_dead())
                break;
        }

        uint64_t dl = t_end;
        if (!a->paused) {
            if (t_fast < dl) dl = t_fast;
            if (t_slow < dl) dl = t_slow;
            if (a->temps_on && t_temp < dl) dl = t_temp;
            if (t_disk < dl) dl = t_disk;
            if (t_mi < dl) dl = t_mi;
        }
        if (a->msg[0] && a->msg_until < dl) dl = a->msg_until;
        if (shares && now + 500 * NS_PER_MS < dl) dl = now + 500 * NS_PER_MS;
        if (dl != armed) {
            struct itimerspec its;
            memset(&its, 0, sizeof its);
            its.it_value.tv_sec = (time_t)(dl / NS_PER_SEC);
            its.it_value.tv_nsec = (long)(dl % NS_PER_SEC);
            timerfd_settime(tfd, TFD_TIMER_ABSTIME, &its, NULL);
            armed = dl;
        }

        struct pollfd pf[5];
        int np = 0, mi_i = -1, pp_i = -1;
        pf[np++] = (struct pollfd){sfd, POLLIN, 0};
        pf[np++] = (struct pollfd){STDIN_FILENO, POLLIN, 0};
        pf[np++] = (struct pollfd){tfd, POLLIN, 0};
        if (a->disk.fd_mi >= 0 && !a->disk.nonly) {
            mi_i = np;
            pf[np++] = (struct pollfd){a->disk.fd_mi, POLLPRI, 0};
        }
        if (a->disk.pipe_fd >= 0) {
            pp_i = np;
            pf[np++] = (struct pollfd){a->disk.pipe_fd, POLLIN, 0};
        }
        if (poll(pf, (nfds_t)np, -1) < 0) {
            if (errno == EINTR)
                continue;
            break;
        }

        if (pf[0].revents & POLLIN) {
            struct signalfd_siginfo si;
            while (read(sfd, &si, sizeof si) == (ssize_t)sizeof si) {
                switch (si.ssi_signo) {
                case SIGWINCH:
                    term_size(&a->cols, &a->rows);
                    render_invalidate(1);
                    dirty = 1;
                    break;
                case SIGTSTP:
                    term_close();
                    kill(getpid(), SIGSTOP); /* resumes here after SIGCONT */
                    term_open();
                    term_size(&a->cols, &a->rows);
                    render_invalidate(1);
                    dirty = 1;
                    break;
                case SIGCONT:
                    render_invalidate(1);
                    dirty = 1;
                    break;
                default:
                    quit = 1;
                    break;
                }
            }
        }
        if (pf[1].revents & (POLLIN | POLLHUP | POLLERR)) {
            int hup = 0;
            int act = handle_input(a, &hup);
            if (hup || act == K_QUIT || (pf[1].revents & (POLLHUP | POLLERR) && !(pf[1].revents & POLLIN)))
                quit = 1;
            if (act == K_SPEED) {
                iv = a->interval_ms * NS_PER_MS;
                now = mono_ns();
                if (t_fast > now + iv)
                    t_fast = now + iv;
            } else if (act == K_SAMPLE_TEMP && a->temps_on) {
                temp_sample(&a->temp, a->temp_detail);
            } else if (act == K_VIEW) {
                load_view(a);
            } else if (act == K_PAUSE && !a->paused) {
                /* resume: new baseline, so the first rates after the pause
                 * do not average over it; the next tick a full interval on */
                cpu_sample(&a->cpu, 0);
                mem_sample(&a->mem, 0);
                net_sample(&a->net, 0);
                dio_sample(&a->dio, 0);
                t_fast = mono_ns() + iv;
            }
            dirty = 1;
        }
        if (pf[2].revents & POLLIN) {
            uint64_t x;
            ssize_t r = read(tfd, &x, sizeof x);
            (void)r;
        }
        if (mi_i >= 0 && (pf[mi_i].revents & (POLLPRI | POLLERR))) {
            /* Mount table changed: rediscover, but at most once a second. */
            uint64_t earliest = a->disk.last_discover + MI_MIN_GAP;
            now = mono_ns();
            t_mi = earliest > now ? earliest : now;
        }
        if (pp_i >= 0 && (pf[pp_i].revents & (POLLIN | POLLHUP | POLLERR)))
            dirty |= disk_on_pipe(&a->disk);
    }

    term_close();
    if (cfg.stats)
        print_stats(frames, start);
    free_all(a);
    render_free();
    close(sfd);
    close(tfd);
    return 0;
}
