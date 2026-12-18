#define _POSIX_C_SOURCE 200809L

#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <signal.h>
#include <errno.h>
#include <string.h>
#include <fcntl.h>
#include <time.h>

#include "process_manager.h"
#include "production_input.h"
#include "production_output.h"
#include "quality_control.h"
#include "messages.h"
#include "display.h"

#define TIMING_FILE "/tmp/olive_factory_timing"

static double get_elapsed_time(struct timespec start,
                               struct timespec end)
{
    return (double)(end.tv_sec - start.tv_sec)
         + (double)(end.tv_nsec - start.tv_nsec) / 1000000000.0;
}

/*
 * Store the execution time of one stage.
 */
static void record_stage_timing(const char *stage_name,
                                struct timespec start,
                                struct timespec end)
{
    if (!stage_name)
        return;

    double elapsed = get_elapsed_time(start, end);

    int fd = open(TIMING_FILE,
                  O_WRONLY | O_CREAT | O_APPEND,
                  0644);

    if (fd < 0)
        return;

    char buffer[256];

    int len = snprintf(buffer,
                       sizeof(buffer),
                       "%s|%.6f\n",
                       stage_name,
                       elapsed);

    if (len > 0) {
        ssize_t written;

        do {
            written = write(fd, buffer, (size_t)len);
        } while (written < 0 && errno == EINTR);
    }

    close(fd);
}

static void reset_child_signals(void)
{
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = SIG_DFL;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);
}

static void cleanup_created_processes(ProcessInfo processes[])
{
    for (int i = 0; i < STAGE_SUPERVISOR; i++) {
        if (processes[i].pid > 0)
            kill(processes[i].pid, SIGTERM);
    }

    for (int i = 0; i < STAGE_SUPERVISOR; i++) {
        if (processes[i].pid > 0) {
            while (waitpid(processes[i].pid, NULL, 0) == -1) {
                if (errno == EINTR)
                    continue;

                if (errno == ECHILD)
                    break;

                break;
            }

            processes[i].pid = -1;
        }
    }
}

static void send_qc_result(const Batch *batch,
                           int message_type,
                           const char *text)
{
    if (!batch)
        return;

    ProcessMessage msg = {0};

    msg.process_id = getpid();
    msg.stage_id = STAGE_QUALITY_CONTROL;
    msg.message_type = message_type;
    msg.batch_id = batch->batch_id;
    msg.temperature = batch->temperature;
    msg.pressure = batch->pressure;
    msg.oil_quantity = batch->oil_quantity;
    msg.water_quantity = batch->water_quantity;
    msg.pomace_quantity = batch->pomace_quantity;
    msg.status = batch->status;

    snprintf(msg.message,
             sizeof(msg.message),
             "%s",
             text);

    int fd = open(STATUS_FIFO,
                  O_WRONLY | O_NONBLOCK);

    if (fd < 0)
        return;

    ssize_t n;

    do {
        n = write(fd, &msg, sizeof(msg));
    } while (n < 0 && errno == EINTR);

    (void)n;

    close(fd);
}

/*
 * ------------------------------------------------------------
 * exec() based stage launching
 * ------------------------------------------------------------
 * Every stage is started with fork() followed by execv() of this
 * same executable (/proc/self/exe) in "stage mode":
 *
 *     Olive_Factory --stage <NAME> <read_fd> <write_fd>
 *
 * Pipe file descriptors are NOT close-on-exec, so the descriptors
 * the stage needs survive exec(); all others are closed before it.
 * The configuration path travels in OLIVE_CONFIG_FILE (environment
 * is also preserved by exec).  -1 means "no descriptor".
 */
#define STAGE_FLAG "--stage"
#define SELF_EXE   "/proc/self/exe"

typedef struct {
    const char *name;
    void (*run)(int read_fd, int write_fd);
} StageEntry;

static void run_reception(int r, int w) { (void)r; reception_process(w); }
static void run_cleaning(int r, int w)  { cleaning_process(r, w); }
static void run_washing(int r, int w)   { washing_process(r, w); }
static void run_crushing(int r, int w)  { crushing_process(r, w); }
static void run_malaxation(int r, int w){ malaxation_process(r, w); }
static void run_separation(int r, int w){ separation_process(r, w); }

static void run_quality_control(int r, int w)
{
    (void)w;

    FactoryConfig config;
    const char *filename = getenv("OLIVE_CONFIG_FILE");

    set_default_config(&config);

    if (!filename || load_config(filename, &config) != 0) {
        fprintf(stderr,
                "[Quality Control] Cannot load configuration; "
                "using defaults.\n");
        set_default_config(&config);
    }

    Batch batch;

    while (read(r, &batch, sizeof(Batch)) == (ssize_t)sizeof(Batch)) {

        int score = calculate_quality_score(&batch);

        print_quality_report(&batch, score);

        QualityResult result = check_batch_quality(
            &batch,
            config.min_quality_score,
            config.max_temperature,
            config.max_pressure
        );

        if (result == QUALITY_ACCEPTED) {
            batch.status = BATCH_COMPLETED;

            printf("[Quality Control] Batch %d ACCEPTED\n",
                   batch.batch_id);

            send_qc_result(&batch,
                           MSG_BATCH_ACCEPTED,
                           "Quality Control: batch ACCEPTED");
        } else {
            batch.status = BATCH_REJECTED;

            printf("[Quality Control] Batch %d REJECTED\n",
                   batch.batch_id);

            send_qc_result(&batch,
                           MSG_BATCH_REJECTED,
                           "Quality Control: batch REJECTED");
        }

        fflush(stdout);
    }

    close(r);
}

static void run_graphics(int r, int w)
{
    (void)r;
    (void)w;

    char *gui_argv[] = { (char *)"olive_gui", NULL };

    display_init(1, gui_argv);
    display_run();
    display_close();
}

static const StageEntry STAGE_TABLE[] = {
    { "RECEPTION",       run_reception       },
    { "CLEANING",        run_cleaning        },
    { "WASHING",         run_washing         },
    { "CRUSHING",        run_crushing        },
    { "MALAXATION",      run_malaxation      },
    { "SEPARATION",      run_separation      },
    { "QUALITY CONTROL", run_quality_control },
    { "GUI",             run_graphics        },
};

#define STAGE_TABLE_SIZE (sizeof(STAGE_TABLE) / sizeof(STAGE_TABLE[0]))

/*
 * Entry point of an exec()'d stage.
 * Returns -1 if argv is not in stage mode, otherwise the exit code.
 */
int run_stage_from_args(int argc, char *argv[])
{
    if (argc < 5 || strcmp(argv[1], STAGE_FLAG) != 0)
        return -1;

    const char *name = argv[2];
    int read_fd  = atoi(argv[3]);
    int write_fd = atoi(argv[4]);

    for (size_t i = 0; i < STAGE_TABLE_SIZE; i++) {

        if (strcmp(STAGE_TABLE[i].name, name) != 0)
            continue;

        struct timespec start;
        struct timespec end;

        reset_child_signals();

        clock_gettime(CLOCK_MONOTONIC, &start);

        STAGE_TABLE[i].run(read_fd, write_fd);

        clock_gettime(CLOCK_MONOTONIC, &end);

        if (strcmp(name, "GUI") != 0)
            record_stage_timing(name, start, end);

        fflush(stdout);

        return EXIT_SUCCESS;
    }

    fprintf(stderr, "[Process Manager] Unknown stage '%s'\n", name);

    return EXIT_FAILURE;
}

/*
 * Replace the current (forked) child image with a stage process.
 * Never returns.
 */
static void exec_stage(const char *name, int read_fd, int write_fd)
{
    char rbuf[16];
    char wbuf[16];

    snprintf(rbuf, sizeof(rbuf), "%d", read_fd);
    snprintf(wbuf, sizeof(wbuf), "%d", write_fd);

    char *args[] = {
        (char *)"Olive_Factory",
        (char *)STAGE_FLAG,
        (char *)name,
        rbuf,
        wbuf,
        NULL
    };

    execv(SELF_EXE, args);

    perror("[Process Manager] execv");

    _exit(127);
}

/*
 * Launch the production process for one stage with fork() + exec().
 * Only read_fd / write_fd (either may be -1) stay open in the child.
 */
static pid_t spawn_stage(const char *name,
                         int pipes[][2],
                         int qc_pipe[2],
                         int read_fd,
                         int write_fd)
{
    pid_t pid = fork();

    if (pid != 0)
        return pid;

    reset_child_signals();

    for (int i = 0; i < NUM_PIPES; i++) {
        for (int end = 0; end < 2; end++) {
            int fd = pipes[i][end];

            if (fd >= 0 && fd != read_fd && fd != write_fd)
                close(fd);
        }
    }

    for (int end = 0; end < 2; end++) {
        int fd = qc_pipe[end];

        if (fd >= 0 && fd != read_fd && fd != write_fd)
            close(fd);
    }

    exec_stage(name, read_fd, write_fd);

    return -1; /* not reached */
}

int create_factory_processes(ProcessInfo processes[],
                             int pipes[][2],
                             int qc_pipe[2],
                             const FactoryConfig *config)
{
    (void)config; /* stages reload it from OLIVE_CONFIG_FILE after exec */

    if (!processes || !pipes || !qc_pipe)
        return -1;

    for (int i = 0; i < NUM_PIPES; i++) {
        pipes[i][0] = -1;
        pipes[i][1] = -1;
    }

    qc_pipe[0] = qc_pipe[1] = -1;

    for (int i = 0; i < NUM_STAGES; i++) {
        processes[i].pid = -1;
        processes[i].stage = i;
    }

    for (int i = 0; i < NUM_PIPES; i++) {
        if (pipe(pipes[i]) == -1) {
            perror("[Process Manager] pipe");
            close_all_pipes(pipes, qc_pipe);
            return -1;
        }
    }

    if (pipe(qc_pipe) == -1) {
        perror("[Process Manager] QC pipe");
        close_all_pipes(pipes, qc_pipe);
        return -1;
    }

    const struct {
        StageID stage;
        const char *name;
        int read_fd;
        int write_fd;
    } plan[] = {
        { STAGE_RECEPTION,       "RECEPTION",       -1,            pipes[0][1] },
        { STAGE_CLEANING,        "CLEANING",        pipes[0][0],   pipes[1][1] },
        { STAGE_WASHING,         "WASHING",         pipes[1][0],   pipes[2][1] },
        { STAGE_CRUSHING,        "CRUSHING",        pipes[2][0],   pipes[3][1] },
        { STAGE_MALAXATION,      "MALAXATION",      pipes[3][0],   pipes[4][1] },
        { STAGE_SEPARATION,      "SEPARATION",      pipes[4][0],   qc_pipe[1]  },
        { STAGE_QUALITY_CONTROL, "QUALITY CONTROL", qc_pipe[0],    -1          },
    };

    for (size_t i = 0; i < sizeof(plan) / sizeof(plan[0]); i++) {

        pid_t pid = spawn_stage(plan[i].name,
                                pipes,
                                qc_pipe,
                                plan[i].read_fd,
                                plan[i].write_fd);

        if (pid == -1) {
            perror("[Process Manager] fork");

            cleanup_created_processes(processes);
            close_all_pipes(pipes, qc_pipe);

            return -1;
        }

        processes[plan[i].stage].pid = pid;
    }

    close_all_pipes(pipes, qc_pipe);

    return 0;
}

void close_all_pipes(int pipes[][2],
                     int qc_pipe[2])
{
    for (int i = 0; i < NUM_PIPES; i++) {

        if (pipes[i][0] >= 0) {
            close(pipes[i][0]);
            pipes[i][0] = -1;
        }

        if (pipes[i][1] >= 0) {
            close(pipes[i][1]);
            pipes[i][1] = -1;
        }
    }

    if (qc_pipe[0] >= 0) {
        close(qc_pipe[0]);
        qc_pipe[0] = -1;
    }

    if (qc_pipe[1] >= 0) {
        close(qc_pipe[1]);
        qc_pipe[1] = -1;
    }
}

void wait_for_processes(ProcessInfo processes[])
{
    if (!processes)
        return;

    for (int i = 0; i < STAGE_SUPERVISOR; i++) {

        if (processes[i].pid > 0) {

            while (waitpid(processes[i].pid,
                           NULL,
                           0) == -1) {

                if (errno == EINTR)
                    continue;

                if (errno == ECHILD)
                    break;

                perror("[Process Manager] waitpid");
                break;
            }

            processes[i].pid = -1;
        }
    }
}