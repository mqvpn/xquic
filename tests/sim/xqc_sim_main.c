/**
 * @copyright Copyright (c) 2026, mp0rta
 *
 * Runs scenarios, each one in a process of its own, and compares what they
 * violate with what is known of xquic.
 */

#include <errno.h>
#include <getopt.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>

#include "tests/sim/xqc_sim.h"

#define XQC_SIM_SEEDS 8
#define XQC_SIM_BIT(check) (1u << (check))

/* a run takes a few seconds, with a sanitizer too; one that loops is ended */
#define XQC_SIM_CPU_SECONDS 60

/*
 * The defects that the fixed runs have to show, so that the change that fixes
 * one also removes what xqc_sim_check.c knows about it. XQC_SIM_NEW ends it.
 */
static const xqc_sim_defect_t xqc_sim_shown[] = {
    XQC_SIM_NEW,
};

/* seeds that found something, which the fixed runs keep */
typedef struct {
    const char *scenario;
    uint64_t    seed;
} xqc_sim_extra_t;

static const xqc_sim_extra_t xqc_sim_extra[] = {
    /* WLB kept off every path, and held the ACKs bound to their path */
    {"handshake", 27},
};

#define XQC_SIM_EXTRA_N (sizeof(xqc_sim_extra) / sizeof(xqc_sim_extra[0]))

typedef struct {
    xqc_sim_opt_t    opt;
    xqc_bool_t       repeat; /* of the run before it, for the same trace */
    pid_t            pid;
    xqc_bool_t       looped;
    xqc_sim_result_t result;
} xqc_sim_run_t;

xqc_sim_t g_sim;

static void
xqc_sim_print_checks(const char *what, unsigned checks)
{
    int id;

    printf(" %s:", what);
    for (id = 0; id < XQC_SIM_CHECK_N; id++) {
        if (checks & XQC_SIM_BIT(id)) {
            printf(" %s", xqc_sim_check_name[id]);
        }
    }
}

/* one run, in its own process */
static void
xqc_sim_run(xqc_sim_run_t *run)
{
    xqc_sim_end_t *client = &g_sim.end[XQC_SIM_CLIENT];
    xqc_sim_end_t *server = &g_sim.end[XQC_SIM_SERVER];

    xqc_sim_begin(&run->opt);
    if (xqc_sim_traffic(xqc_sim_duration()) != XQC_OK) {
        exit(1);
    }
    xqc_sim_check_end();

    if (!run->repeat) {
        printf("seed=%" PRIu64 " %s/%s up=%" PRIu64 "/%" PRIu64 " down=%" PRIu64
               "/%" PRIu64 " stream=%" PRIu64 "/%" PRIu64 "+%" PRIu64
               "/%" PRIu64 " gap=%" PRIu64 "/%" PRIu64 "ms lost=%" PRIu64
               " removed=%" PRIu64 " violations=%" PRIu64 "\n",
               run->opt.seed, run->opt.sched->name, run->opt.scenario,
               server->dgram_recv, client->dgram_sent, client->dgram_recv,
               server->dgram_sent, server->stream_recv,
               client->stream_sent + client->stream_todo, client->stream_recv,
               server->stream_sent + server->stream_todo,
               server->dgram_gap / XQC_SIM_MS, client->dgram_gap / XQC_SIM_MS,
               g_sim.dropped, g_sim.paths_removed, g_sim.violations);
    }
    xqc_sim_end(&run->result);
}

/*
 * The repeat of a run starts the program anew, for a memory layout that
 * differs: a fork has that of its parent. It writes its result to the file
 * behind the runs.
 */
static void
xqc_sim_repeat(const char *prog, const xqc_sim_run_t *runs, size_t i, int fd)
{
    const xqc_sim_opt_t *opt = &runs[i].opt;
    char                 seed[32], result[64];

    snprintf(seed, sizeof(seed), "%" PRIu64, opt->seed);
    snprintf(result, sizeof(result), "%d:%zu", fd,
             (size_t)((const char *)&runs[i].result - (const char *)runs));
    execlp(prog, prog, "--seed", seed, "--scheduler", opt->sched->name,
           "--scenario", opt->scenario, "--result", result, (char *)NULL);
    perror(prog);
    _exit(1);
}

/* one run, for the program that started this one */
static int
xqc_sim_run_repeat(const xqc_sim_opt_t *opt, const char *result)
{
    xqc_sim_run_t run = {.opt = *opt, .repeat = XQC_TRUE};
    int           fd;
    size_t        at;

    if (sscanf(result, "%d:%zu", &fd, &at) != 2) {
        return 2;
    }
    xqc_sim_run(&run);
    return pwrite(fd, &run.result, sizeof(run.result), at)
                   == (ssize_t)sizeof(run.result)
               ? 0
               : 1;
}

/* returns the number of runs started: after one that loops, no other starts */
static size_t
xqc_sim_run_all(const char *prog, xqc_sim_run_t *runs, size_t n, unsigned jobs,
                int fd)
{
    struct rlimit limit = {XQC_SIM_CPU_SECONDS, XQC_SIM_CPU_SECONDS + 5};
    size_t        next = 0, i;
    unsigned      running = 0;
    pid_t         pid;
    int           status;

    while (next < n || running > 0) {
        if (next < n && running < jobs) {
            fflush(NULL);
            pid = fork();
            if (pid == 0) {
                setrlimit(RLIMIT_CPU, &limit);
                if (runs[next].repeat) {
                    xqc_sim_repeat(prog, runs, next, fd);
                }
                xqc_sim_run(&runs[next]);
                exit(0);
            }
            if (pid < 0) {
                perror("fork");
                exit(1);
            }
            runs[next++].pid = pid;
            running++;
            continue;
        }

        pid = wait(&status);
        if (pid < 0) {
            if (errno == EINTR) {
                continue;
            }
            perror("wait");
            exit(1);
        }
        running--;

        /* a sanitizer can fail the process after the run has ended */
        for (i = 0; status != 0 && i < next; i++) {
            if (runs[i].pid == pid) {
                runs[i].result.done = 0;
                if (WIFSIGNALED(status) && WTERMSIG(status) == SIGXCPU) {
                    runs[i].looped = XQC_TRUE;
                    n = next;
                }
            }
        }
    }
    return n;
}

/* returns the number of problems: a run that failed, a defect seen or gone */
static int
xqc_sim_report(const char *prog, const xqc_sim_run_t *runs, size_t n,
               xqc_bool_t fixed)
{
    unsigned             seen = 0;
    const xqc_sim_run_t *r;
    const char          *problem, *verbose;
    int                  failed = 0;
    size_t               i, k;

    for (i = 0; i < n; i++) {
        r = &runs[i];
        seen |= r->result.defects;
        problem = NULL;
        verbose = " --verbose";
        if (!r->result.done) {
            problem = r->looped ? "did not end" : "crashed";

        } else if (r->repeat
                   && (r->result.trace != runs[i - 1].result.trace
                       || r->result.violated != runs[i - 1].result.violated
                       || r->result.defects != runs[i - 1].result.defects))
        {
            problem = "not deterministic";
            verbose = ""; /* --verbose runs once */

        } else if (r->result.violated != 0 && !r->repeat) {
            problem = "violated";
        }

        if (problem != NULL) {
            failed++;
            printf("FAIL %s/%s", r->opt.sched->name, r->opt.scenario);
            xqc_sim_print_checks(problem, r->result.violated);
            printf("\n  %s --scheduler %s --scenario %s --seed %" PRIu64 "%s\n",
                   prog, r->opt.sched->name, r->opt.scenario, r->opt.seed,
                   verbose);
        }
    }

    /* a known defect is still a defect: the runs stay red until it is fixed */
    for (k = 1; k < XQC_SIM_DEFECT_N; k++) {
        if (seen & XQC_SIM_BIT(k)) {
            failed++;
            printf("FAIL %s: known defect\n", xqc_sim_defect_name[k]);
        }
    }

    for (k = 0; fixed && xqc_sim_shown[k] != XQC_SIM_NEW; k++) {
        if (!(seen & XQC_SIM_BIT(xqc_sim_shown[k]))) {
            failed++;
            printf("FAIL %s: not seen; if it is fixed, remove it from "
                   "xqc_sim_defect_t\n",
                   xqc_sim_defect_name[xqc_sim_shown[k]]);
        }
    }
    return failed;
}

static void
xqc_sim_add(xqc_sim_run_t *run, const xqc_sim_sched_t *sched,
            const char *scenario, uint64_t seed, int verbose)
{
    run->opt.sched = sched;
    run->opt.scenario = scenario;
    run->opt.seed = seed;
    run->opt.verbose = verbose;
}

static void
xqc_sim_usage(const char *prog)
{
    const xqc_sim_sched_t *s;
    int                    i;

    printf("%s [--seed N] [--seeds N] [--scheduler S] [--scenario S]\n"
           "  [--jobs N] [--verbose [--verbose]] [--self-test]\n"
           "no seed: the fixed runs, seeds 1 to %d and those that found "
           "something\n"
           "schedulers:",
           prog, XQC_SIM_SEEDS);
    for (s = xqc_sim_scheds; s->name != NULL; s++) {
        printf(" %s", s->name);
    }
    printf("\nscenarios:");
    for (i = 0; xqc_sim_scenarios[i] != NULL; i++) {
        printf(" %s", xqc_sim_scenarios[i]);
    }
    printf("\n");
}

int
main(int argc, char **argv)
{
    static const struct option options[] = {
        {"seed", required_argument, NULL, 's'},
        {"seeds", required_argument, NULL, 'n'},
        {"scheduler", required_argument, NULL, 'p'},
        {"scenario", required_argument, NULL, 'c'},
        {"jobs", required_argument, NULL, 'j'},
        {"verbose", no_argument, NULL, 'v'},
        {"self-test", no_argument, NULL, 't'},
        {"result", required_argument, NULL, 'r'}, /* a repeat: fd:offset */
        {"help", no_argument, NULL, 'h'},
        {NULL, 0, NULL, 0},
    };
    const char            *sched = NULL, *scenario = NULL, *result = NULL;
    const xqc_sim_sched_t *s;
    xqc_sim_run_t         *runs;
    uint64_t               first = 0, seeds = 0, k;
    unsigned               jobs = sysconf(_SC_NPROCESSORS_ONLN);
    int                    c, i, verbose = 0, failed;
    size_t                 n = 0, max = 0, size, started;
    xqc_bool_t             fixed;
    FILE                  *shared;

    while ((c = getopt_long(argc, argv, "", options, NULL)) != -1) {
        switch (c) {
        case 's':
            first = strtoull(optarg, NULL, 10);
            break;
        case 'n':
            seeds = strtoull(optarg, NULL, 10);
            break;
        case 'p':
            sched = optarg;
            break;
        case 'c':
            scenario = optarg;
            break;
        case 'j':
            jobs = xqc_max(atoi(optarg), 1);
            break;
        case 'r':
            result = optarg;
            break;
        case 'v':
            verbose++;
            break;
        case 't':
            return xqc_sim_self_test() == 0 ? 0 : 1;
        default:
            xqc_sim_usage(argv[0]);
            return c == 'h' ? 0 : 2;
        }
    }

    if (seeds == 0) {
        seeds = first == 0 ? XQC_SIM_SEEDS : 1;
    }
    first = xqc_max(first, 1);
    fixed = first == 1 && seeds == XQC_SIM_SEEDS;

    /* the seeds, one repeat and the extra seeds, of each combination */
    for (i = 0; xqc_sim_scenarios[i] != NULL; i++) {
        for (s = xqc_sim_scheds; s->name != NULL; s++) {
            max += seeds + 1 + XQC_SIM_EXTRA_N;
        }
    }

    size = max * sizeof(*runs);
    shared = tmpfile();
    if (shared == NULL || ftruncate(fileno(shared), size) != 0) {
        perror("tmpfile");
        return 1;
    }

    runs = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fileno(shared),
                0);
    if (runs == MAP_FAILED) {
        perror("mmap");
        return 1;
    }

    for (i = 0; xqc_sim_scenarios[i] != NULL; i++) {
        if (scenario != NULL && strcmp(scenario, xqc_sim_scenarios[i]) != 0) {
            continue;
        }

        for (s = xqc_sim_scheds; s->name != NULL; s++) {
            if (sched != NULL && strcmp(sched, s->name) != 0) {
                continue;
            }
            /*
             * WLB, which mqvpn runs: one path leaves the others nothing
             * else to schedule, and FEC takes of the rate
             */
            if (xqc_sim_is_download(xqc_sim_scenarios[i])
                && s->cb != &xqc_wlb_scheduler_cb)
            {
                continue;
            }

            for (k = 0; k < seeds; k++) {
                xqc_sim_add(&runs[n++], s, xqc_sim_scenarios[i], first + k,
                            verbose);
                if (k == 0 && !verbose) {
                    runs[n] = runs[n - 1];
                    runs[n++].repeat = XQC_TRUE;
                }
            }

            for (k = 0; fixed && k < XQC_SIM_EXTRA_N; k++) {
                if (strcmp(xqc_sim_extra[k].scenario, xqc_sim_scenarios[i])
                    == 0)
                {
                    xqc_sim_add(&runs[n++], s, xqc_sim_scenarios[i],
                                xqc_sim_extra[k].seed, verbose);
                }
            }
        }
    }

    if (n == 0) {
        xqc_sim_usage(argv[0]);
        return 2;
    }

    if (result != NULL) {
        return xqc_sim_run_repeat(&runs[0].opt, result);
    }

    started = xqc_sim_run_all(argv[0], runs, n, jobs, fileno(shared));
    fixed = fixed && sched == NULL && scenario == NULL && started == n;
    failed = xqc_sim_report(argv[0], runs, started, fixed);
    printf("%zu of %zu runs, %d problems\n", started, n, failed);
    munmap(runs, size);
    return failed == 0 ? 0 : 1;
}
