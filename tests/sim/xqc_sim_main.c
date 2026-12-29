/**
 * @copyright Copyright (c) 2026, mp0rta
 *
 * Runs scenarios, each one in a process of its own, and compares what they
 * violate with the list of the known violations.
 */

#include <errno.h>
#include <getopt.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

#include "tests/sim/xqc_sim.h"

#define XQC_SIM_DURATION (12000 * XQC_SIM_MS)
#define XQC_SIM_SEEDS 8
#define XQC_SIM_BIT(check) (1u << (check))

/*
 * What xquic violates today, by the defect behind it; README.md describes
 * them. The fixed runs have to show the entries marked "always", so that the
 * change that fixes a defect also removes its entries. The others take a
 * seed that happens to hit the defect. sched NULL: with any scheduler.
 */
typedef struct {
    const char *defect;
    const char *sched;
    const char *scenario;
    unsigned    checks;
    xqc_bool_t  always;
} xqc_sim_known_t;

#define XQC_SIM_LEAK                                                           \
    (XQC_SIM_BIT(XQC_SIM_REFCOUNT) | XQC_SIM_BIT(XQC_SIM_CLOSED_PATH))
#define XQC_SIM_KNOWN_STALL XQC_SIM_BIT(XQC_SIM_STALL)
#define XQC_SIM_KNOWN_RESUME XQC_SIM_BIT(XQC_SIM_RESUME)
#define XQC_SIM_KNOWN_AMPLIFY XQC_SIM_BIT(XQC_SIM_AMPLIFY)

static const xqc_sim_known_t xqc_sim_known[] = {
    {"copy-leak", NULL, "deadpath", XQC_SIM_LEAK, XQC_TRUE},
    {"copy-leak", NULL, "handshake", XQC_SIM_LEAK, XQC_FALSE},
    {"copy-leak", NULL, "readd", XQC_SIM_LEAK, XQC_FALSE},
    {"copy-leak", NULL, "mix", XQC_SIM_LEAK, XQC_FALSE},

    {"amplification", NULL, "bigcert", XQC_SIM_KNOWN_AMPLIFY, XQC_TRUE},
    {"amplification", NULL, "handshake", XQC_SIM_KNOWN_AMPLIFY, XQC_FALSE},

    {"bbr2-pacing", NULL, "blackout", XQC_SIM_KNOWN_STALL, XQC_TRUE},
    {"bbr2-pacing", NULL, "handshake", XQC_SIM_KNOWN_STALL, XQC_FALSE},

    {"wlb-stall", "wlb", "close", XQC_SIM_KNOWN_STALL, XQC_TRUE},
    {"wlb-stall", "wlb", "handshake", XQC_SIM_KNOWN_STALL, XQC_FALSE},
    {"wlb-stall", "wlb", "deadpath", XQC_SIM_KNOWN_STALL, XQC_FALSE},
    {"wlb-stall", "wlb", "readd", XQC_SIM_KNOWN_STALL, XQC_FALSE},
    {"wlb-stall", "wlb", "mix", XQC_SIM_KNOWN_STALL, XQC_FALSE},

    {"wlb-resume", "wlb", "blackout", XQC_SIM_KNOWN_RESUME, XQC_TRUE},

#if defined(XQC_ENABLE_FEC) && defined(XQC_ENABLE_XOR)
    {"backup-fec-dead-path", "backup_fec", "blackhole", XQC_SIM_KNOWN_RESUME,
     XQC_TRUE},
    {"backup-fec-dead-path", "backup_fec", "mix", XQC_SIM_KNOWN_RESUME,
     XQC_FALSE},
#endif
};

/* seeds that found something, which the fixed runs keep */
typedef struct {
    const char *scenario;
    uint64_t    seed;
} xqc_sim_extra_t;

static const xqc_sim_extra_t xqc_sim_extra[] = {
    {"blackout", 85},
};

#define XQC_SIM_KNOWN_N (sizeof(xqc_sim_known) / sizeof(xqc_sim_known[0]))
#define XQC_SIM_EXTRA_N (sizeof(xqc_sim_extra) / sizeof(xqc_sim_extra[0]))

typedef struct {
    xqc_sim_opt_t    opt;
    xqc_bool_t       repeat; /* of the run before it, for the same trace */
    pid_t            pid;
    xqc_sim_result_t result;
} xqc_sim_run_t;

xqc_sim_t g_sim;

static xqc_bool_t
xqc_sim_known_covers(const xqc_sim_known_t *k, const xqc_sim_opt_t *opt)
{
    return strcmp(k->scenario, opt->scenario) == 0
           && (k->sched == NULL || strcmp(k->sched, opt->sched->name) == 0);
}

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
    if (xqc_sim_traffic(XQC_SIM_DURATION) != XQC_OK) {
        exit(1);
    }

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
    exit(0);
}

static void
xqc_sim_run_all(xqc_sim_run_t *runs, size_t n, unsigned jobs)
{
    size_t   next = 0, i;
    unsigned running = 0;
    pid_t    pid;
    int      status;

    while (next < n || running > 0) {
        if (next < n && running < jobs) {
            fflush(NULL);
            pid = fork();
            if (pid == 0) {
                xqc_sim_run(&runs[next]);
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
            }
        }
    }
}

/* returns the number of problems: a run that failed, an entry not seen */
static int
xqc_sim_report(const char *prog, const xqc_sim_run_t *runs, size_t n,
               xqc_bool_t fixed)
{
    unsigned               seen[XQC_SIM_KNOWN_N] = {0}, unknown;
    const xqc_sim_run_t   *r;
    const xqc_sim_known_t *known;
    const char            *problem, *verbose;
    int                    failed = 0;
    size_t                 i, k;

    for (i = 0; i < n; i++) {
        r = &runs[i];
        unknown = r->result.violated;
        for (k = 0; k < XQC_SIM_KNOWN_N; k++) {
            if (xqc_sim_known_covers(&xqc_sim_known[k], &r->opt)) {
                seen[k] |= r->result.violated;
                unknown &= ~xqc_sim_known[k].checks;
            }
        }

        problem = NULL;
        verbose = " --verbose";
        if (!r->result.done) {
            problem = "crashed";

        } else if (r->repeat
                   && (r->result.trace != runs[i - 1].result.trace
                       || r->result.violated != runs[i - 1].result.violated))
        {
            problem = "not deterministic";
            verbose = ""; /* --verbose runs once */

        } else if (unknown != 0 && !r->repeat) {
            problem = "violated";
        }

        if (problem != NULL) {
            failed++;
            printf("FAIL %s/%s", r->opt.sched->name, r->opt.scenario);
            xqc_sim_print_checks(problem, unknown);
            printf("\n  %s --scheduler %s --scenario %s --seed %" PRIu64 "%s\n",
                   prog, r->opt.sched->name, r->opt.scenario, r->opt.seed,
                   verbose);
        }
    }

    for (k = 0; fixed && k < XQC_SIM_KNOWN_N; k++) {
        known = &xqc_sim_known[k];
        if (known->always && (known->checks & ~seen[k])) {
            failed++;
            printf("FAIL %s: %s/%s", known->defect,
                   known->sched ? known->sched : "any", known->scenario);
            xqc_sim_print_checks("not seen, if it is fixed remove its entries "
                                 "from xqc_sim_known[]",
                                 known->checks & ~seen[k]);
            printf("\n");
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
        {"help", no_argument, NULL, 'h'},
        {NULL, 0, NULL, 0},
    };
    const char            *sched = NULL, *scenario = NULL;
    const xqc_sim_sched_t *s;
    xqc_sim_run_t         *runs;
    uint64_t               first = 0, seeds = 0, k;
    unsigned               jobs = sysconf(_SC_NPROCESSORS_ONLN);
    int                    c, i, verbose = 0, failed;
    size_t                 n = 0, max = 0, size;
    xqc_bool_t             fixed;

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
    runs = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS,
                -1, 0);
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

    xqc_sim_run_all(runs, n, jobs);
    failed = xqc_sim_report(argv[0], runs, n,
                            fixed && sched == NULL && scenario == NULL);
    printf("%zu runs, %d problems\n", n, failed);
    munmap(runs, size);
    return failed == 0 ? 0 : 1;
}
