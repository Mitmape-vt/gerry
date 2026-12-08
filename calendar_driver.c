/******************************************************************************

Welcome to GDB Online.
  GDB online is an online compiler and debugger tool for C, C++, Python, PHP, Ruby, 
  C#, OCaml, VB, Perl, Swift, Prolog, Javascript, Pascal, COBOL, HTML, CSS, JS
  Code, Compile, Run and Debug online from anywhere in world.

*******************************************************************************/
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <inttypes.h>
#include <limits.h>
#include <errno.h>
#include <time.h>
#include "schedule_gen.h"
#include "scheduler_internal.h"
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <psapi.h>
#else
#include <sys/resource.h>
#endif

void print_array(int rows, int cols, const int arr[][task_prototype]);
static int member_count(unsigned int mask);


int64_t scheduler_clock_tick(void)
{
#ifdef _WIN32
    LARGE_INTEGER ticks;
    QueryPerformanceCounter(&ticks);
    return ticks.QuadPart;
#else
    struct timespec now;
    if (clock_gettime(CLOCK_MONOTONIC, &now) != 0)
        abort();
    return (int64_t)now.tv_sec * INT64_C(1000000000) + now.tv_nsec;
#endif
}

int64_t scheduler_clock_frequency(void)
{
#ifdef _WIN32
    LARGE_INTEGER frequency;
    QueryPerformanceFrequency(&frequency);
    return frequency.QuadPart;
#else
    return INT64_C(1000000000);
#endif
}

#ifndef GERRY_NO_MAIN
static double execution_time(void)
{
    return (double)scheduler_clock_tick() / (double)scheduler_clock_frequency();
}

static void print_run_details(const int before[][task_prototype],
                               const int task[][task_prototype], int count,
                               const int constraints[][CONSTRAINT_COLUMNS], int rows,
                               int federated, int64_t resource_capacity);

#define MAX_RUNS 1000
typedef struct RunResult {
    int task[MAX_TASKS][task_prototype];
    SchedulerStats stats;
    int64_t initial_score;
    int64_t final_score;
    double seconds[MAX_RUNS];
    SchedulerThreadTrace trace;
} RunResult;

static void print_states(unsigned int mask);

static int write_thread_trace(const SchedulerThreadTrace *trace, const char *path)
{
    FILE *file = NULL;
#ifdef _WIN32
    if (fopen_s(&file, path, "w") != 0)
        return -1;
#else
    file = fopen(path, "w");
    if (!file)
        return -1;
#endif
    fprintf(file, "round,phase,thread_id,state_mask,assigned_tasks,temporal_checks,temporal_shifts,capacity_proposals,resource_comparisons,"
                  "start_tick,end_tick,ticks_per_second,start_us,end_us,job_wall_us,"
                  "temporal_us,resource_us,other_us,cpu_cycles,cycles_available,calendar_queries,calendar_node_visits,calendar_reservations\n");
    for (size_t i = 0; i < trace->count; ++i)
    {
        const SchedulerDispatch *entry = &trace->items[i];
        double scale = 1000000.0 / (double)trace->ticks_per_second;
        fprintf(file, "%d,%s,%" PRIu64 ",%u,%d,%" PRId64 ",%" PRId64 ",%" PRId64 ",%" PRId64 ",%" PRId64 ",%" PRId64
                      ",%" PRId64 ",%.3f,%.3f,%.3f", entry->round,
                entry->phase == 1 ? "temporal" : "resources", entry->thread_id, entry->states, entry->tasks,
                entry->temporal_checks, entry->temporal_shifts,
                entry->capacity_proposals, entry->resource_comparisons,
                entry->start_tick, entry->end_tick, trace->ticks_per_second,
                (double)(entry->start_tick - trace->origin_tick) * scale,
                (double)(entry->end_tick - trace->origin_tick) * scale,
                (double)(entry->end_tick - entry->start_tick) * scale);
        fprintf(file, ",%.3f,%.3f,%.3f,%" PRIu64 ",%d,%" PRId64 ",%" PRId64 ",%" PRId64 "\n",
                (double)entry->temporal_ticks * scale, (double)entry->resource_ticks * scale,
                (double)entry->other_ticks * scale, entry->cpu_cycles, entry->cpu_cycles_available,
                entry->calendar_queries, entry->calendar_node_visits, entry->calendar_reservations);
    }
    int failed = ferror(file);
    if (fclose(file) != 0)
        failed = 1;
    return failed ? -1 : 0;
}

static int independent_workload(int constraints[][CONSTRAINT_COLUMNS], int rows)
{
    int kept = 0;
    for (int r = 0; r < rows; ++r)
    {
        if (constraints[r][0] == TASK_RELATION)
            continue;
        if (constraints[r][0] == RESOURCE_USAGE)
            constraints[r][2] = (int)(((int64_t)constraints[r][2] - 1) % RESOURCE_CAPACITY + 1);
        if (kept != r)
            memcpy(constraints[kept], constraints[r], sizeof(constraints[0]));
        ++kept;
    }
    return kept;
}

static int compare_seconds(const void *left, const void *right)
{
    double a = *(const double *)left, b = *(const double *)right;
    return (a > b) - (a < b);
}

static double median_seconds(const RunResult *result, int runs)
{
    return runs % 2 ? result->seconds[runs / 2] :
           (result->seconds[runs / 2 - 1] + result->seconds[runs / 2]) / 2;
}

static void print_execution_result(const RunResult *result, const int before[][task_prototype],
                                    int count, const int constraints[][CONSTRAINT_COLUMNS], int rows,
                                    int federated, int64_t resource_capacity, int runs);
static void print_generation_scope(const int task[][task_prototype], int count,
                                    const int constraints[][CONSTRAINT_COLUMNS], int rows);

int calendar_main(int argc, char **argv)
{
    double program_start = execution_time();
#ifdef _WIN32
    SYSTEMTIME started_utc;
    GetSystemTime(&started_utc);
#endif
    int task[MAX_TASKS][task_prototype] = {0};
    int before[MAX_TASKS][task_prototype] = {0};
    int constraints[MAX_CONSTRAINTS][CONSTRAINT_COLUMNS] = {0};
    int number_of_tasks = 100;
    unsigned int seed = 1;
    int break_requested = 0;
    int profiling = 0;
    int independent = 0;
    unsigned int cross_state_permille = DEFAULT_CROSS_STATE_PERMILLE;
    const char *thread_log = "build/thread_activity.csv";
    /* 0: federated, 1: sequential baseline, 2: paired comparison. */
#ifdef GERRY_DEFAULT_SEQUENTIAL
    int mode = 1;
#else
    int mode = 0;
#endif
    int runs = 1;
    int64_t baseline_capacity = RESOURCE_CAPACITY * SCHEDULER_COUNT;
    RunResult results[2] = {0};

    for (int i = 1; i < argc; ++i)
    {
        if (strcmp(argv[i], "--break") == 0)
            break_requested = 1;
        else if (strcmp(argv[i], "--profile") == 0)
            profiling = 1;
        else if (strcmp(argv[i], "--independent") == 0)
            independent = 1;
        else if (strcmp(argv[i], "--thread-log") == 0 && i + 1 < argc)
            thread_log = argv[++i];
        else if (strcmp(argv[i], "--scheduler") == 0 && i + 1 < argc)
        {
            const char *scheduler = argv[++i];
            if (strcmp(scheduler, "federated") == 0) mode = 0;
            else if (strcmp(scheduler, "sequential") == 0) mode = 1;
            else if (strcmp(scheduler, "compare") == 0) mode = 2;
            else
            {
                fprintf(stderr, "Unknown scheduler: %s\n", scheduler);
                return 2;
            }
        }
        else if ((strcmp(argv[i], "--tasks") == 0 || strcmp(argv[i], "--seed") == 0 ||
                  strcmp(argv[i], "--runs") == 0 || strcmp(argv[i], "--baseline-resources") == 0 ||
                  strcmp(argv[i], "--cross-state-permille") == 0)
                 && i + 1 < argc)
        {
            int is_count = strcmp(argv[i], "--tasks") == 0;
            int is_runs = strcmp(argv[i], "--runs") == 0;
            int is_capacity = strcmp(argv[i], "--baseline-resources") == 0;
            int is_cross = strcmp(argv[i], "--cross-state-permille") == 0;
            char *end;
            const char *value = argv[++i];
            errno = 0;
            unsigned long parsed = strtoul(value, &end, 10);
            if (errno || *value == '\0' || *value == '-' || *end != '\0' ||
                (is_count ? parsed == 0 || parsed > MAX_TASKS :
                 is_runs ? parsed == 0 || parsed > MAX_RUNS :
                 is_capacity ? parsed == 0 || parsed > (uint64_t)RESOURCE_CAPACITY * SCHEDULER_COUNT :
                 is_cross ? parsed > 1000 :
                 parsed > UINT_MAX))
            {
                fprintf(stderr, "Invalid value: %s\n", value);
                return 2;
            }
            if (is_count)
                number_of_tasks = (int)parsed;
            else if (is_runs)
                runs = (int)parsed;
            else if (is_capacity)
                baseline_capacity = (int64_t)parsed;
            else if (is_cross)
                cross_state_permille = (unsigned int)parsed;
            else
                seed = (unsigned int)parsed;
        }
        else
        {
            fprintf(stderr, "Usage: %s [--tasks 1..1000] [--seed N] [--break]\n"
                    "  [--scheduler federated|sequential|compare] [--runs 1..1000]\n"
                    "  [--baseline-resources 1..2400000000] [--independent]\n"
                    "  [--cross-state-permille 0..1000] (default 1 = 0.1%%)\n"
                    "  [--thread-log PATH] [--profile]\n", argv[0]);
            return 2;
        }
    }

    double generation_start = execution_time();
    srand(seed);
    int number_of_constraints = generate_tasks_with_cross_rate(task, number_of_tasks, constraints, cross_state_permille);
    if (number_of_constraints < 0)
        return 2;
    if (independent)
        number_of_constraints = independent_workload(constraints, number_of_constraints);
    if (break_requested)
        break_schedule(task, number_of_tasks);
    double generation_end = execution_time();
    double generation_seconds = generation_end - generation_start;
    memcpy(before, task, (size_t)number_of_tasks * sizeof(task[0]));
    int first = mode == 1 ? 1 : 0;
    int last = mode == 0 ? 0 : 1;
    if (first == 0)
    {
        results[0].trace.capacity = (size_t)number_of_tasks * SCHEDULER_COUNT * 2;
        results[0].trace.items = calloc(results[0].trace.capacity, sizeof(SchedulerDispatch));
        if (!results[0].trace.items)
        {
            fprintf(stderr, "Unable to allocate worker trace.\n");
            return 2;
        }
    }
    for (int kind = first; kind <= last; ++kind)
        results[kind].initial_score = kind ?
            sequential_score(before, number_of_tasks, constraints, number_of_constraints, baseline_capacity) :
            getConflicts(before, number_of_tasks, constraints, number_of_constraints);
    double benchmark_start = execution_time();
    for (int run = 0; run < runs; ++run)
        for (int order = first; order <= last; ++order)
        {
            /* Alternate execution order in comparisons. Every run starts from
               the identical generated schedule; copying and output are untimed. */
            int kind = mode == 2 && run % 2 ? 1 - order : order;
            RunResult *result = &results[kind];
            memcpy(result->task, before, (size_t)number_of_tasks * sizeof(task[0]));
            double solver_start = execution_time();
            result->final_score = kind ?
                sequential_schedule(result->task, number_of_tasks, constraints, number_of_constraints,
                                    baseline_capacity, &result->stats) :
                parallel_schedule_profiled(result->task, number_of_tasks, constraints,
                                            number_of_constraints, &result->stats, &result->trace, profiling);
            result->seconds[run] = execution_time() - solver_start;
            if (result->final_score < 0)
            {
                fprintf(stderr, "%s scheduler failed (%" PRId64 "). No serial fallback was used.\n",
                        kind ? "Sequential" : "Parallel", result->final_score);
                free(results[0].trace.items);
                return 2;
            }
        }
    double benchmark_end = execution_time();
    for (int kind = first; kind <= last; ++kind)
        qsort(results[kind].seconds, (size_t)runs, sizeof(double), compare_seconds);

    double report_start = execution_time();
    printf("GERRY run | seed=%u | tasks=%d | constraints=%d | overruns=%s | runs per scheduler=%d\n",
           seed, number_of_tasks, number_of_constraints, break_requested ? "enabled" : "disabled", runs);
    printf("Generation/overrun time: %.3f microseconds (generated once)\n", generation_seconds * 1000000.0);
    printf("Federated mode uses native OS worker threads; each active federation has one owner thread per round.\n");
    printf("Sequential baseline uses only the calling thread. Only the shared 80 W power check spans independent bins.\n");
    if (independent)
        printf("Independent workload: removed cross-task relations and bounded each task's resources to 600000000.\n");
    else
        printf("Four bin-local timing streams; cross-state temporal probability=%u/1000 (%.2f%%).\n",
               cross_state_permille, (double)cross_state_permille / 10.0);
    print_generation_scope(before, number_of_tasks, constraints, number_of_constraints);
    if (mode == 2)
    {
        printf("\nPaired comparison: identical input, constraints, durations, and repair-pass budget.\n");
        printf("Resource budgets: federated=%" PRId64 " sequential=%" PRId64 " | global power=%d W\n",
               RESOURCE_CAPACITY * SCHEDULER_COUNT, baseline_capacity, POWER_CAPACITY);
        if (baseline_capacity != RESOURCE_CAPACITY * SCHEDULER_COUNT)
            printf("Budgets differ: this comparison includes a resource-capacity difference.\n");
        printf("Scheduler       min_us       median_us    max_us       initial_score    final_score\n");
        for (int kind = 0; kind < 2; ++kind)
            printf("%-14s %12.3f %12.3f %12.3f %16" PRId64 " %14" PRId64 "\n",
                   kind ? "Sequential" : "Federated", results[kind].seconds[0] * 1000000.0,
                   median_seconds(&results[kind], runs) * 1000000.0,
                   results[kind].seconds[runs - 1] * 1000000.0,
                   results[kind].initial_score, results[kind].final_score);
        int differences = 0;
        for (int i = 0; i < number_of_tasks; ++i)
            differences += memcmp(results[0].task[i], results[1].task[i], sizeof(task[0])) != 0;
        printf("Tasks with different final placement/duration between schedulers: %d/%d\n", differences, number_of_tasks);
        printf("Repeated timings describe this workload; they do not establish statistical significance.\n");
    }
    int exit_status = 0;
    if (first == 0)
    {
        if (write_thread_trace(&results[0].trace, thread_log) < 0)
        {
            fprintf(stderr, "Unable to write worker trace: %s\n", thread_log);
            exit_status = 2;
        }
        else
            printf("Worker dispatch CSV: %s | entries=%zu omitted=%zu (final repetition)\n",
                   thread_log, results[0].trace.count, results[0].trace.omitted);
    }
    for (int kind = first; kind <= last; ++kind)
    {
        print_execution_result(&results[kind], before, number_of_tasks, constraints, number_of_constraints,
                               !kind, kind ? baseline_capacity : RESOURCE_CAPACITY * SCHEDULER_COUNT, runs);
        if (results[kind].final_score < 0) exit_status = 2;
        else if (results[kind].final_score > 0 && exit_status == 0) exit_status = 1;
    }
    free(results[0].trace.items);
    fflush(stdout);
    double program_end = execution_time();
    printf("\n=== Start-to-end elapsed time ===\n");
#ifdef _WIN32
    SYSTEMTIME ended_utc;
    GetSystemTime(&ended_utc);
    printf("Start UTC: %04u-%02u-%02u %02u:%02u:%02u.%03u\n",
           started_utc.wYear, started_utc.wMonth, started_utc.wDay, started_utc.wHour,
           started_utc.wMinute, started_utc.wSecond, started_utc.wMilliseconds);
    printf("End UTC:   %04u-%02u-%02u %02u:%02u:%02u.%03u\n",
           ended_utc.wYear, ended_utc.wMonth, ended_utc.wDay, ended_utc.wHour,
           ended_utc.wMinute, ended_utc.wSecond, ended_utc.wMilliseconds);
#endif
    printf("Startup/argument parsing:       %12.6f ms\n", (generation_start - program_start) * 1000.0);
    printf("Generate workload/overruns:      %12.6f ms\n", generation_seconds * 1000.0);
    printf("Input copy/initial scores/setup: %12.6f ms\n", (benchmark_start - generation_end) * 1000.0);
    printf("All scheduler repetitions:      %12.6f ms\n", (benchmark_end - benchmark_start) * 1000.0);
    printf("Timing aggregation:             %12.6f ms\n", (report_start - benchmark_end) * 1000.0);
    printf("Reports/CSV/cleanup/output flush:%12.6f ms\n", (program_end - report_start) * 1000.0);
    printf("TOTAL main entry to report flush:%11.6f ms\n", (program_end - program_start) * 1000.0);
    printf("Total includes every repetition and both modes when comparing; this timing footer and OS process startup are excluded.\n");
    return exit_status;
}

static void print_execution_result(const RunResult *result, const int before[][task_prototype],
                                    int count, const int constraints[][CONSTRAINT_COLUMNS], int rows,
                                    int federated, int64_t resource_capacity, int runs)
{
    const SchedulerStats *stats = &result->stats;
    double solver_seconds = median_seconds(result, runs);
    printf("\n=== %s ===\n", federated ? "Federated GERRY" : "Sequential null baseline (no federation)");
    printf("Solver median time: %.3f microseconds (%.6f ms; includes validation and final scoring)\n",
           solver_seconds * 1000000.0, solver_seconds * 1000.0);
    if (federated)
    {
        printf("Solver timing includes worker creation, synchronization, shutdown, and federation planning.\n");
        printf("Worker details below describe the final repetition.\n");
        printf("Worker threads: created=%d used=%d | peak dispatched=%d | peak overlapping job intervals=%d\n",
               stats->worker_threads_created, stats->worker_threads_used,
               stats->peak_workers_dispatched, stats->peak_overlapping_worker_jobs);
        printf("Worker ownership transitions between rounds: joins=%" PRId64 " splits=%" PRId64 "\n",
               stats->worker_federation_joins, stats->worker_federation_splits);
        printf("Dispatch scope: temporal/local-bin=%" PRId64 " requested resource federation=%" PRId64
               " | local/federated resource comparisons=%" PRId64 "\n",
               stats->temporal_dispatches, stats->resource_dispatches, stats->resource_comparisons);
        for (int s = 0; s < SCHEDULER_COUNT; ++s)
        {
            const SchedulerWorkerStats *worker = &stats->workers[s];
            printf("  Thread %" PRIu64 " | jobs=%" PRId64 " | task assignments across rounds=%" PRId64,
                   worker->thread_id, worker->jobs, worker->tasks_visited);
            printf(" | checks=%" PRId64 " | shifts=%" PRId64 " | local resource checks=%" PRId64
                   " | resource comparisons=%" PRId64 " | job wall=%.6f ms | CPU=%.6f ms | states seen=",
                   worker->temporal_checks, worker->temporal_shifts, worker->capacity_proposals,
                   worker->resource_comparisons, worker->job_wall_ms, worker->thread_cpu_ms);
            if (worker->states_seen) print_states(worker->states_seen);
            else printf("none (parked)");
            printf("\n");
            printf("    Calendar interval queries=%" PRId64 " event-tree visits=%" PRId64 "\n",
                   worker->calendar_queries, worker->calendar_node_visits);
        }
        printf("Overlapping job intervals do not measure simultaneous CPU cores. Short-job CPU accounting can round to zero.\n");
    }
    printf("Timing excludes output; simulated schedule times below are arbitrary time units.\n");
    const SchedulerTimings *timing = &stats->timing;
    printf("Solver phase breakdown for the final repetition (elapsed wall time):\n");
    printf("  Validate/allocate/setup: %12.6f ms\n", timing->validation_ms);
    printf("  Worker startup:         %12.6f ms\n", timing->worker_startup_ms);
    printf("  Federation grouping:    %12.6f ms\n", timing->federation_grouping_ms);
    printf("  Serial temporal repair: %12.6f ms\n", timing->temporal_repair_ms);
    printf("  Worker dispatch/wait:   %12.6f ms\n", timing->worker_rounds_ms);
    printf("  %-24s%12.6f ms\n", federated ? "Power/scoped commits:" : "Pool resources/power:", timing->global_capacity_ms);
    printf("  Final violation scoring:%12.6f ms\n", timing->scoring_ms);
    printf("  Final federation plan:  %12.6f ms\n", timing->federation_plan_ms);
    printf("  Worker shutdown:        %12.6f ms\n", timing->worker_shutdown_ms);
    printf("  Other bookkeeping:      %12.6f ms\n", timing->bookkeeping_ms);
    printf("  SOLVER TOTAL:           %12.6f ms\n", timing->total_ms);
    if (federated && stats->profile.enabled)
    {
        const SchedulerDetailedProfile *profile = &stats->profile;
        printf("\nDetailed parallel profile (final repetition; instrumentation adds overhead):\n");
        printf("Batch wall times below partition worker dispatch/wait; they are not added to it again.\n");
        for (int phase = 0; phase < 2; ++phase)
        {
            const SchedulerPhaseProfile *p = &profile->phases[phase];
            printf("  %s batches: %" PRId64 " | jobs=%" PRId64 " | single-worker batches=%" PRId64
                   " | all-four-state jobs=%" PRId64 "\n", phase ? "Resource-federation" : "Temporal/local-bin",
                   p->batches, p->jobs, p->single_worker_batches, p->all_four_state_jobs);
            printf("    Group selection=%.6f ms | task/constraint lists=%.6f ms\n", p->group_build_ms, p->index_lists_ms);
            printf("    DISPATCH ELAPSED=%.6f ms\n", p->dispatch_ms);
            printf("      Before first worker=%.6f ms | worker interval coverage=%.6f ms\n",
                   p->before_first_job_ms, p->job_coverage_ms);
            printf("      Gaps between workers=%.6f ms | completion/acknowledgements=%.6f ms\n",
                   p->between_jobs_ms, p->after_last_job_ms);
            printf("    Overlapping worker sums (not wall totals): temporal=%.6f ms resources=%.6f ms other=%.6f ms\n",
                   p->summed_temporal_ms, p->summed_resource_ms, p->summed_other_ms);
            printf("    Resource comparisons=%" PRId64 " | measured worker CPU cycles=%" PRIu64 "\n",
                   p->resource_comparisons, p->cpu_cycles);
            printf("    Calendar interval queries=%" PRId64 " event-tree visits=%" PRId64 "\n",
                   p->calendar_queries, p->calendar_node_visits);
        }
        printf("  Power interval checks: %.6f ms | candidates=%" PRId64 " task-pair comparisons=%" PRId64 "\n",
               profile->power_demand_ms, profile->power_queries, profile->power_demand_comparisons);
        printf("  Joint calendar fit searches: %.6f ms | searches=%" PRId64 " task-pair comparisons=%" PRId64 "\n",
               profile->power_search_ms, profile->power_searches, profile->power_search_comparisons);
        printf("  Reservation commits: %.6f ms | shifts=%" PRId64 " conflicts=%" PRId64 "\n",
               profile->power_commit_ms, profile->power_shifts, profile->power_conflicts);
        double power_other = timing->global_capacity_ms - profile->power_demand_ms -
                             profile->power_search_ms - profile->power_commit_ms;
        printf("  Reservation decisions/timer bookkeeping: %.6f ms\n", power_other > 0 ? power_other : 0);
        printf("  Power calendar interval queries=%" PRId64 " event-tree visits=%" PRId64 "\n",
               profile->power_calendar_queries, profile->power_calendar_node_visits);
        printf("  Diagnostic timeline: sort=%.6f ms compute=%.6f ms | snapshots=%" PRId64 "\n",
               profile->timeline_sort_ms, profile->timeline_compute_ms, stats->federation_snapshots);
        printf("  Diagnostic events applied=%" PRId64 " | repeated resource task checks=%" PRId64 " | task scans=%" PRId64 "\n",
               profile->timeline_active_checks, profile->timeline_resource_task_checks, profile->timeline_resource_scan_calls);
        printf("CPU cycles are raw counts, not elapsed time. Job coverage includes OS preemption.\n\n");
    }
#ifdef _WIN32
    PROCESS_MEMORY_COUNTERS_EX memory;
    memset(&memory, 0, sizeof(memory));
    memory.cb = sizeof(memory);
    if (GetProcessMemoryInfo(GetCurrentProcess(), (PROCESS_MEMORY_COUNTERS *)&memory, sizeof(memory)))
    printf("Shared process memory at report time: working_set=%zu bytes | private_commit=%zu bytes | "
               "process_lifetime_peak_working_set=%zu bytes\n",
               (size_t)memory.WorkingSetSize, (size_t)memory.PrivateUsage, (size_t)memory.PeakWorkingSetSize);
#else
    struct rusage usage;
    if (getrusage(RUSAGE_SELF, &usage) == 0)
        printf("Process lifetime peak resident memory: %zu bytes\n", (size_t)usage.ru_maxrss * 1024);
#endif
    printf("Active task/constraint data: %zu bytes (excludes stack capacity and solver workspace)\n",
           (size_t)count * sizeof(result->task[0]) + (size_t)rows * sizeof(constraints[0]));
    printf("Repair passes: %d/%d | temporal checks: %" PRId64 " | capacity checks: %" PRId64 "\n",
           stats->repair_passes, count, stats->temporal_checks, stats->capacity_checks);
    printf("Shifts: temporal=%" PRId64 " capacity=%" PRId64
           " | cumulative absolute shift=%" PRId64 " | largest shift=%" PRId64 "\n",
           stats->temporal_shifts, stats->capacity_shifts, stats->total_absolute_shift, stats->largest_absolute_shift);
    printf("Federation planning: snapshots=%" PRId64 " joins=%" PRId64 " splits=%" PRId64 "\n",
           stats->federation_snapshots, stats->federation_join_events, stats->federation_split_events);
    printf("Checks count repair work; final scoring is additional.\n");
    printf("Violation score: initial=%" PRId64 " final=%" PRId64 "\n", result->initial_score, result->final_score);
    printf("Calendar operations: interval queries=%" PRId64 " event-tree visits=%" PRId64 " reservations=%" PRId64 "\n",
           stats->calendar_queries, stats->calendar_node_visits, stats->calendar_reservations);
    printf("Reservations check the complete [start,end) interval; boundaries use sparse event calendars.\n");
    print_run_details(before, result->task, count, constraints, rows, federated, resource_capacity);
    if (federated)
    {
        printf("Federation timeline:\n");
        int transitions = print_federation_timeline(result->task, count, constraints, rows, stdout);
        printf("Federation membership changes: %d\n", transitions);
    }
    else
        printf("Federation: disabled; one fixed resource pool owns all state variables.\n");
    printf("Violation score: %" PRId64 "\n", result->final_score);
}
#endif


void print_array(int rows, int cols, const int arr[][task_prototype]) {
    for (int i = 0; i < rows; i++) {
        for (int j = 0; j < cols; j++) {
            printf("%d ", arr[i][j]);
        }
        printf("\n");
    }
    
    
}

/*  Function getConflicts
    
    Searches a schedule from a given starting point (currentS) and creates a list of conflicts found, noting the type of conflict and the priority
    
    Types of conflicts:
        Task failure
        Task runs too long (halting problem, cannot predict when or if it will end)
        Task runs too long (ends after the next task's deadline to start)
        Task runs too long (ends after the next task is currently scheduled to start)
        Task completes early (ends before next task is released to run)
        Task completes early (ends before next task is currently scheduled to start)
        Temporal constraint violation: violates min time between tasks
        Violates the minimum value of a resource
        Violates the maximum value of a resource
        Violates a task's preConstraint of a resource
        Violates a task's maintainConstraint of a resource
        Violates a task's preConstraint state variable requirement
        Violates a task's maintainConstraint state variable requirement
*/


/* 
    Each task gets put into 4 different bins (individual parrallel instances of gerry
    depending on the state variable that the task effects)
*/ 

/* If a task effects more than one type of state varaible, two or more parallel instances of GERRY are federated */

/* If a task takes more than the net allocated power, the schedulers it gives an according 
error, power is stored in an array that assigns power to its corresponding task, 
if at any given momemnt 80 watts are surpassed rescheduling is attempted*/ 

/* Schedulers are federated if more than 600,000,000 resources are used, if two schedulers are 
federated, 1.2 billion resources can now be used, for 3 it is 1.8billion etc.*/ 

int64_t violation_score = 0;

int task_index_scan(const int task[][task_prototype], int count, int id)
{
    for (int i = 0; i < count; ++i)
        if (task[i][TASK_ID] == id)
            return i;
    return -1;
}

typedef struct TaskLookup { int id, index; } TaskLookup;
static int compare_task_ids(const void *a, const void *b)
{
    int left = ((const TaskLookup *)a)->id, right = ((const TaskLookup *)b)->id;
    return (left > right) - (left < right);
}
static int find_task(const TaskLookup *lookup, int count, int id)
{
    int first = 0, last = count;
    while (first < last)
    {
        int middle = first + (last - first) / 2;
        if (lookup[middle].id == id) return lookup[middle].index;
        if (lookup[middle].id < id) first = middle + 1;
        else last = middle;
    }
    return -1;
}
static void compile_union(unsigned int groups[4], unsigned int mask)
{
    unsigned int combined = mask;
    for (int s = 0; s < 4; ++s) if (mask & (1u << s)) combined |= groups[s];
    for (int s = 0; s < 4; ++s) if (combined & (1u << s)) groups[s] = combined;
}

int prepare_schedule(const int task[][task_prototype], int count,
                            const int constraints[][CONSTRAINT_COLUMNS], int rows, ScheduleData *data)
{
    if (count < 0 || count > MAX_TASKS || rows < 0 || rows > MAX_CONSTRAINTS ||
        (count && !task) || (rows && !constraints))
        return -1;
    memset(data, 0, sizeof(*data));
    TaskLookup lookup[MAX_TASKS];
    for (int i = 0; i < count; ++i)
    {
        int64_t actual_duration = (int64_t)task[i][TASK_END] - task[i][TASK_START];
        if (task[i][TASK_ID] <= 0 || actual_duration <= 0 ||
            actual_duration != task[i][TASK_DURATION])
            return -1;
        lookup[i] = (TaskLookup){task[i][TASK_ID], i};
    }
    qsort(lookup, (size_t)count, sizeof(lookup[0]), compare_task_ids);
    for (int i = 1; i < count; ++i) if (lookup[i].id == lookup[i - 1].id) return -1;
    for (int i = 0; i < rows; ++i)
    {
        const int *row = constraints[i];
        int index = find_task(lookup, count, row[1]);
        if (index < 0 || row[0] < TIME_WINDOW || row[0] > STATE_VARIABLE)
            return -1;
        data->targets[i] = index;
        TaskRequirements *req = &data->requirements[index];
        if ((row[0] == TASK_RELATION ? row[5] : row[4]) < 0)
            return -1;
        switch (row[0])
        {
        case TIME_WINDOW:
            if (row[3] < row[2])
                return -1;
            break;
        case TASK_RELATION:
            data->references[i] = find_task(lookup, count, row[2]);
            if (data->references[i] < 0 || (row[3] != BEFORE && row[3] != AFTER))
                return -1;
            break;
        case RESOURCE_USAGE:
            if (row[2] < 0 || req->has_resources)
                return -1;
            req->resources = row[2];
            req->resource_score = row[4];
            req->has_resources = 1;
            break;
        case POWER_USAGE:
            if (row[2] < 0 || req->has_power)
                return -1;
            req->power = row[2];
            req->power_score = row[4];
            req->has_power = 1;
            break;
        case STATE_VARIABLE:
            if (row[2] <= 0 || (unsigned int)row[2] >= (1u << SCHEDULER_COUNT))
                return -1;
            req->states |= (unsigned int)row[2];
            break;
        }
    }
    for (int i = 0; i < count; ++i)
        if (!data->requirements[i].states)
            data->requirements[i].states = 1u << CAMERA;
    for (int s = 0; s < 4; ++s) data->temporal_groups[s] = data->resource_groups[s] = 1u << s;
    for (int i = 0; i < count; ++i) compile_union(data->temporal_groups, data->requirements[i].states);
    for (int r = 0; r < rows; ++r)
    {
        TaskRequirements *req = &data->requirements[data->targets[r]];
        unsigned int minimum = req->states;
        if (constraints[r][0] == TASK_RELATION) minimum |= data->requirements[data->references[r]].states;
        int declared = constraints[r][REQUIRED_STATE_MASK];
        if (declared < 0 || declared >= 16 || (declared && ((unsigned int)declared & minimum) != minimum)) return -1;
        unsigned int mask = declared ? (unsigned int)declared : minimum;
        if ((constraints[r][0] == STATE_VARIABLE || constraints[r][0] == POWER_USAGE) && mask != minimum) return -1;
        data->required_masks[r] = mask;
        if (constraints[r][0] == TIME_WINDOW || constraints[r][0] == TASK_RELATION)
        { req->temporal_states |= mask; compile_union(data->temporal_groups, mask); }
        if (constraints[r][0] == RESOURCE_USAGE) req->resource_states |= mask;
    }
    memcpy(data->resource_groups, data->temporal_groups, sizeof(data->resource_groups));
    for (int i = 0; i < count; ++i)
        if (data->requirements[i].resource_states) compile_union(data->resource_groups, data->requirements[i].resource_states);
    return 0;
}

static int64_t positive(int64_t value)
{
    return value > 0 ? value : 0;
}

static void add_score(int64_t *total, int64_t amount, int weight)
{
    /* Saturate rather than wrap on extreme scores or times. */
    if (amount <= 0 || weight <= 0)
        return;
    if (amount > (INT64_MAX - *total) / weight)
        *total = INT64_MAX;
    else
        *total += amount * weight;
}

int shift_task(int task[task_prototype], int64_t shift)
{
    int64_t start = task[TASK_START] + shift;
    int64_t end = task[TASK_END] + shift;
    if (!shift || start < INT_MIN || start > INT_MAX || end < INT_MIN || end > INT_MAX)
        return 0;
    task[TASK_START] = (int)start;
    task[TASK_END] = (int)end;
    return 1;
}

int64_t temporal_conflict(const int task[][task_prototype], const int row[CONSTRAINT_COLUMNS],
                                 int index, int reference, int64_t *shift)
{
    int64_t start = task[index][TASK_START];
    int64_t end = task[index][TASK_END];
    *shift = 0;
    if (row[0] == TIME_WINDOW)
    {
        int64_t release = row[2], limit = row[3];
        if (end - start <= limit - release)
        {
            if (start < release)
                *shift = release - start;
            else if (end > limit)
                *shift = limit - end;
        }
        return positive(release - start) + positive(end - limit);
    }
    if (row[0] == TASK_RELATION)
    {
        if (row[3] == AFTER)
        {
            int64_t conflict = positive((int64_t)task[reference][TASK_END] + row[4] - start);
            *shift = conflict;
            return conflict;
        }
        int64_t conflict = positive(end - ((int64_t)task[reference][TASK_START] - row[4]));
        *shift = -conflict;
        return conflict;
    }
    return 0;
}

/* Intervals are [start, end): a task ending at time t releases its resources
   before a task starting at t. Array order breaks ties between simultaneous starts. */
int earlier_active(const int task[][task_prototype], int candidate, int other)
{
    int time = task[candidate][TASK_START];
    return (task[other][TASK_START] < time ||
            (task[other][TASK_START] == time && other < candidate)) &&
           task[other][TASK_END] > time;
}

void prior_usage(const int task[][task_prototype], int count, int index,
                        const ScheduleData *data, int64_t *resources, int64_t *power)
{
    *resources = 0;
    *power = 0;
    for (int j = 0; j < count; ++j)
        if (earlier_active(task, index, j))
        {
            *resources += data->requirements[j].resources;
            *power += data->requirements[j].power;
        }
}

int64_t score_schedule_scan(const int task[][task_prototype], int count,
                       const int constraints[][CONSTRAINT_COLUMNS], int rows, const ScheduleData *data,
                       int64_t resource_capacity)
{
    int64_t total = 0;
    for (int i = 0; i < rows; ++i)
    {
        int64_t shift;
        int64_t amount = temporal_conflict(task, constraints[i], data->targets[i],
                                           data->references[i], &shift);
        int weight = constraints[i][0] == TASK_RELATION ? constraints[i][5] : constraints[i][4];
        add_score(&total, amount, weight);
    }
    /* Capacity penalties are weighted incremental excess at task starts. A
       federation can pool at most four schedulers (2.4 billion resources).
       The 80 W limit is global and never increases through federation. */
    /* The monolithic baseline supplies its fixed pool as resource_capacity. */
    for (int i = 0; i < count; ++i)
    {
        int64_t resources, power;
        const TaskRequirements *req = &data->requirements[i];
        prior_usage(task, count, i, data, &resources, &power);
        int64_t capacity = resource_capacity;
        add_score(&total, positive(resources + req->resources - capacity) -
                          positive(resources - capacity), req->resource_score);
        add_score(&total, positive(power + req->power - POWER_CAPACITY) -
                          positive(power - POWER_CAPACITY), req->power_score);
    }
    return total;
}

int64_t getConflicts(const int task[][task_prototype], int number_of_tasks,
                    const int constraints[][CONSTRAINT_COLUMNS], int number_of_constraints)
{
    ScheduleData data;
    if (prepare_schedule(task, number_of_tasks, constraints, number_of_constraints, &data) < 0)
        return -1;
    return score_federated_schedule(task, number_of_tasks, constraints, number_of_constraints, &data);
}

int64_t score_federated_schedule_scan(const int task[][task_prototype], int count,
                                const int constraints[][CONSTRAINT_COLUMNS], int rows, const ScheduleData *data)
{
    unsigned int groups[SCHEDULER_COUNT];
    int heads[SCHEDULER_COUNT] = {-1, -1, -1, -1};
    int next[MAX_TASKS], owners[MAX_TASKS];
    build_state_groups(task, count, constraints, rows, data, 1, groups);
    for (int i = count - 1; i >= 0; --i)
    {
        int state = 0;
        while (!(data->requirements[i].states & (1u << state))) ++state;
        int owner = 0;
        while (!(groups[state] & (1u << owner))) ++owner;
        owners[i] = owner;
        next[i] = heads[owner];
        heads[owner] = i;
    }
    int64_t total = 0;
    for (int r = 0; r < rows; ++r)
    {
        if (constraints[r][0] != TIME_WINDOW && constraints[r][0] != TASK_RELATION) continue;
        int64_t shift;
        int64_t amount = temporal_conflict(task, constraints[r], data->targets[r], data->references[r], &shift);
        add_score(&total, amount, constraints[r][0] == TASK_RELATION ? constraints[r][5] : constraints[r][4]);
    }
    for (int i = 0; i < count; ++i)
    {
        int64_t resources = 0, power = 0;
        for (int j = heads[owners[i]]; j >= 0; j = next[j])
            if (earlier_active(task, i, j)) resources += data->requirements[j].resources;
        /* Power is deliberately global; resource comparison never visits an
           unrelated bin's task list. A federation counts every task once. */
        for (int j = 0; j < count; ++j)
            if (earlier_active(task, i, j)) power += data->requirements[j].power;
        int64_t capacity = RESOURCE_CAPACITY * member_count(groups[owners[i]]);
        add_score(&total, positive(resources + data->requirements[i].resources - capacity) -
                          positive(resources - capacity), data->requirements[i].resource_score);
        add_score(&total, positive(power + data->requirements[i].power - POWER_CAPACITY) -
                          positive(power - POWER_CAPACITY), data->requirements[i].power_score);
    }
    return total;
}

int64_t constraints_processor(int task[][task_prototype], int number_of_tasks,
                            const int constraints[][CONSTRAINT_COLUMNS], int number_of_constraints)
{
    return constraints_processor_with_stats(task, number_of_tasks, constraints,
                                             number_of_constraints, NULL);
}

void record_shift(SchedulerStats *stats, int64_t shift, int capacity)
{
    if (!stats)
        return;
    int64_t amount = shift < 0 ? -shift : shift;
    if (capacity)
        ++stats->capacity_shifts;
    else
        ++stats->temporal_shifts;
    stats->total_absolute_shift += amount;
    if (amount > stats->largest_absolute_shift)
        stats->largest_absolute_shift = amount;
}

int64_t constraints_processor_with_stats(int task[][task_prototype], int number_of_tasks,
                                        const int constraints[][CONSTRAINT_COLUMNS], int number_of_constraints,
                                        SchedulerStats *stats)
{
    return violation_score = parallel_schedule(task, number_of_tasks, constraints,
                                               number_of_constraints, stats, NULL);
}

int64_t serial_federated_schedule_with_stats(int task[][task_prototype], int number_of_tasks,
                                             const int constraints[][CONSTRAINT_COLUMNS], int number_of_constraints,
                                             SchedulerStats *stats)
{
    ScheduleData data;
    SchedulerStats local_stats;
    if (!stats)
        stats = &local_stats;
    memset(stats, 0, sizeof(*stats));
    if (prepare_schedule(task, number_of_tasks, constraints, number_of_constraints, &data) < 0)
        return violation_score = -1;

    /* As in the sequential prototype, permit one repair pass per task. The
       final score is always computed from the complete, unchanged final schedule. */
    for (int pass = 0; pass < number_of_tasks; ++pass)
    {
        int moved = 0;
        if (stats)
            ++stats->repair_passes;
        for (int i = 0; i < number_of_constraints; ++i)
        {
            int64_t shift;
            temporal_conflict(task, constraints[i], data.targets[i], data.references[i], &shift);
            if (stats && constraints[i][0] <= TASK_RELATION)
                ++stats->temporal_checks;
            if (shift_task(task[data.targets[i]], shift))
            {
                moved = 1;
                record_shift(stats, shift, 0);
            }
        }
        for (int i = 0; i < number_of_tasks; ++i)
        {
            int64_t resources, power;
            const TaskRequirements *req = &data.requirements[i];
            prior_usage(task, number_of_tasks, i, &data, &resources, &power);
            if (stats)
                ++stats->capacity_checks;
            int resource_conflict = resources + req->resources > RESOURCE_CAPACITY * SCHEDULER_COUNT;
            int power_conflict = power + req->power > POWER_CAPACITY;
            if ((!resource_conflict && !power_conflict) || req->power > POWER_CAPACITY ||
                req->resources > RESOURCE_CAPACITY * SCHEDULER_COUNT)
                continue;
            /* Delay the newest task until a conflicting active task completes.
               Repeated passes recheck its time window and all other constraints. */
            int64_t earliest_end = INT64_MAX;
            for (int j = 0; j < number_of_tasks; ++j)
                if (earlier_active(task, i, j) &&
                    ((resource_conflict && data.requirements[j].resources > 0) ||
                     (power_conflict && data.requirements[j].power > 0)) &&
                    task[j][TASK_END] < earliest_end)
                    earliest_end = task[j][TASK_END];
            if (earliest_end != INT64_MAX)
            {
                int64_t shift = earliest_end - task[i][TASK_START];
                if (shift_task(task[i], shift))
                {
                    moved = 1;
                    record_shift(stats, shift, 1);
                }
            }
        }
        if (!moved)
            break;
    }
    violation_score = score_schedule(task, number_of_tasks, constraints, number_of_constraints, &data,
                                     RESOURCE_CAPACITY * SCHEDULER_COUNT);
    /* Include construction of the final federation plan in solver execution
       time. Text formatting and console output remain outside that interval. */
    plan_federations(task, number_of_tasks, &data, stats);
    return violation_score;
}

static int member_count(unsigned int mask)
{
    int count = 0;
    for (; mask; mask >>= 1)
        count += (int)(mask & 1u);
    return count;
}

static void join_groups(unsigned int groups[SCHEDULER_COUNT], unsigned int mask)
{
    unsigned int combined = mask;
    for (int i = 0; i < SCHEDULER_COUNT; ++i)
        if (mask & (1u << i))
            combined |= groups[i];
    for (int i = 0; i < SCHEDULER_COUNT; ++i)
        if (combined & (1u << i))
            groups[i] = combined;
}

static int active_at(const int task[task_prototype], int time)
{
    return task[TASK_START] <= time && time < task[TASK_END];
}

static int64_t group_usage(const int task[][task_prototype], int count,
                           const ScheduleData *data, int time, unsigned int mask,
                           SchedulerDetailedProfile *profile)
{
    if (profile)
    {
        ++profile->timeline_resource_scan_calls;
        profile->timeline_resource_task_checks += count;
    }
    int64_t resources = 0;
    for (int i = 0; i < count; ++i)
        if (active_at(task[i], time) && (data->requirements[i].states & mask))
            resources += data->requirements[i].resources;
    return resources;
}

static void compute_federation_measured(const int task[][task_prototype], int count,
                                        const ScheduleData *data, int time, FederationState *state,
                                        SchedulerDetailedProfile *profile)
{
    if (profile) profile->timeline_active_checks += count;
    memset(state, 0, sizeof(*state));
    for (int i = 0; i < SCHEDULER_COUNT; ++i)
        state->members[i] = 1u << i;
    /* Defederation scheme: rebuild from the active tasks at each start/end.
       First retain all mandatory multi-state dependencies, then pool capacity.
       Ended tasks no longer hold a federation together. No running task is
       split across independent groups, and each task's usage is counted once. */
    for (int i = 0; i < count; ++i)
        if (active_at(task[i], time))
        {
            join_groups(state->members, data->requirements[i].states | data->requirements[i].temporal_states |
                                       data->requirements[i].resource_states);
            state->power_watts += data->requirements[i].power;
            ++state->active_tasks;
        }
    for (int i = 0; i < SCHEDULER_COUNT; ++i)
    {
        for (;;)
        {
            unsigned int mask = state->members[i];
            int64_t usage = group_usage(task, count, data, time, mask, profile);
            int64_t capacity = RESOURCE_CAPACITY * member_count(mask);
            if (usage <= capacity)
                break;
            int partner = -1;
            int64_t largest_spare = INT64_MIN;
            for (int j = 0; j < SCHEDULER_COUNT; ++j)
                if (!(mask & (1u << j)))
                {
                    unsigned int other = state->members[j];
                    int64_t spare = RESOURCE_CAPACITY * member_count(other) -
                                    group_usage(task, count, data, time, other, profile);
                    if (spare > largest_spare)
                    {
                        largest_spare = spare;
                        partner = j;
                    }
                }
            if (partner < 0)
            {
                state->capacity_exceeded = 1;
                break;
            }
            join_groups(state->members, mask | state->members[partner]);
        }
    }
    for (int i = 0; i < SCHEDULER_COUNT; ++i)
        state->resources[i] = group_usage(task, count, data, time, state->members[i], profile);
    if (state->power_watts > POWER_CAPACITY)
        state->capacity_exceeded = 1;
}

void compute_federation_scan(const int task[][task_prototype], int count,
                        const ScheduleData *data, int time, FederationState *state)
{
    compute_federation_measured(task, count, data, time, state, NULL);
}

int federation_at_time(const int task[][task_prototype], int number_of_tasks,
                       const int constraints[][CONSTRAINT_COLUMNS], int number_of_constraints,
                       int time, FederationState *state)
{
    ScheduleData data;
    if (!state || prepare_schedule(task, number_of_tasks, constraints, number_of_constraints, &data) < 0)
        return -1;
    compute_federation(task, number_of_tasks, &data, time, state);
    return 0;
}

static int compare_times(const void *left, const void *right)
{
    int a = *(const int *)left, b = *(const int *)right;
    return (a > b) - (a < b);
}

void plan_federations_scan(const int task[][task_prototype], int count,
                              const ScheduleData *data, SchedulerStats *stats)
{
    plan_federations_profiled_scan(task, count, data, stats, NULL);
}

void plan_federations_profiled_scan(const int task[][task_prototype], int count,
                               const ScheduleData *data, SchedulerStats *stats,
                               SchedulerDetailedProfile *profile)
{
    int times[MAX_TASKS * 2];
    unsigned int previous[SCHEDULER_COUNT];
    for (int s = 0; s < SCHEDULER_COUNT; ++s)
        previous[s] = 1u << s;
    for (int i = 0; i < count; ++i)
    {
        times[2 * i] = task[i][TASK_START];
        times[2 * i + 1] = task[i][TASK_END];
    }
    int64_t frequency = profile ? scheduler_clock_frequency() : 1;
    int64_t started = profile ? scheduler_clock_tick() : 0;
    qsort(times, (size_t)count * 2, sizeof(times[0]), compare_times);
    if (profile) profile->timeline_sort_ms += scheduler_elapsed_ms(started, scheduler_clock_tick(), frequency);
    for (int t = 0; t < count * 2; ++t)
    {
        if (t && times[t] == times[t - 1])
            continue;
        FederationState state;
        int joined = 0, split = 0;
        started = profile ? scheduler_clock_tick() : 0;
        compute_federation_measured(task, count, data, times[t], &state, profile);
        if (profile) profile->timeline_compute_ms += scheduler_elapsed_ms(started, scheduler_clock_tick(), frequency);
        ++stats->federation_snapshots;
        for (int s = 0; s < SCHEDULER_COUNT; ++s)
        {
            joined |= (state.members[s] & ~previous[s]) != 0;
            split |= (previous[s] & ~state.members[s]) != 0;
        }
        stats->federation_join_events += joined;
        stats->federation_split_events += split;
        memcpy(previous, state.members, sizeof(previous));
    }
}

int print_federation_timeline_scan(const int task[][task_prototype], int number_of_tasks,
                              const int constraints[][CONSTRAINT_COLUMNS], int number_of_constraints,
                              FILE *output)
{
    static const char *names[SCHEDULER_COUNT] = {"Camera", "Radio", "Heater", "Thruster"};
    ScheduleData data;
    int times[MAX_TASKS * 2];
    unsigned int previous[SCHEDULER_COUNT];
    int transitions = 0;
    if (!output || prepare_schedule(task, number_of_tasks, constraints, number_of_constraints, &data) < 0)
        return -1;
    for (int i = 0; i < SCHEDULER_COUNT; ++i)
        previous[i] = 1u << i;
    for (int i = 0; i < number_of_tasks; ++i)
    {
        times[2 * i] = task[i][TASK_START];
        times[2 * i + 1] = task[i][TASK_END];
    }
    qsort(times, (size_t)number_of_tasks * 2, sizeof(times[0]), compare_times);
    for (int t = 0; t < number_of_tasks * 2; ++t)
    {
        FederationState state;
        int joined = 0, split = 0;
        if (t > 0 && times[t] == times[t - 1])
            continue;
        compute_federation(task, number_of_tasks, &data, times[t], &state);
        for (int i = 0; i < SCHEDULER_COUNT; ++i)
            for (int j = i + 1; j < SCHEDULER_COUNT; ++j)
            {
                int was_joined = (previous[i] & (1u << j)) != 0;
                int is_joined = (state.members[i] & (1u << j)) != 0;
                joined |= !was_joined && is_joined;
                split |= was_joined && !is_joined;
            }
        if (joined || split)
        {
            fprintf(output, "Time %d: %s; groups:", times[t],
                    joined && split ? "federate/defederate" : joined ? "federate" : "defederate");
            unsigned int printed = 0;
            for (int i = 0; i < SCHEDULER_COUNT; ++i)
                if (!(printed & (1u << i)))
                {
                    unsigned int mask = state.members[i];
                    const char *separator = "";
                    fprintf(output, " [");
                    for (int j = 0; j < SCHEDULER_COUNT; ++j)
                        if (mask & (1u << j))
                        {
                            fprintf(output, "%s%s", separator, names[j]);
                            separator = "+";
                        }
                    fprintf(output, "; resources=%" PRId64 "/%" PRId64 "; tasks=",
                            state.resources[i], RESOURCE_CAPACITY * member_count(mask));
                    const char *task_separator = "";
                    for (int j = 0; j < number_of_tasks; ++j)
                        if (active_at(task[j], times[t]) && (data.requirements[j].states & mask))
                        {
                            fprintf(output, "%s%d", task_separator, task[j][TASK_ID]);
                            task_separator = ",";
                        }
                    if (!*task_separator)
                        fprintf(output, "none");
                    fprintf(output, "]");
                    printed |= mask;
                }
            fprintf(output, " | active=%d power=%" PRId64 "/%d W%s\n",
                    state.active_tasks, state.power_watts, POWER_CAPACITY,
                    state.capacity_exceeded ? " CAPACITY EXCEEDED" : "");
            ++transitions;
        }
        memcpy(previous, state.members, sizeof(previous));
    }
    return transitions;
}

#ifndef GERRY_NO_MAIN
static void print_states(unsigned int mask)
{
    static const char *names[SCHEDULER_COUNT] = {"Camera", "Radio", "Heater", "Thruster"};
    const char *separator = "";
    for (int s = 0; s < SCHEDULER_COUNT; ++s)
        if (mask & (1u << s))
        {
            printf("%s%s", separator, names[s]);
            separator = "+";
        }
}

static void print_generation_scope(const int task[][task_prototype], int count,
                                    const int constraints[][CONSTRAINT_COLUMNS], int rows)
{
    ScheduleData data;
    int local[SCHEDULER_COUNT] = {0}, windows[SCHEDULER_COUNT] = {0};
    int tasks[SCHEDULER_COUNT] = {0}, cross = 0;
    if (prepare_schedule(task, count, constraints, rows, &data) < 0) return;
    for (int i = 0; i < count; ++i)
        for (int s = 0; s < SCHEDULER_COUNT; ++s)
            tasks[s] += (data.requirements[i].states & (1u << s)) != 0;
    for (int r = 0; r < rows; ++r)
    {
        unsigned int mask = data.requirements[data.targets[r]].states;
        if (constraints[r][0] == TASK_RELATION &&
            mask != data.requirements[data.references[r]].states)
        {
            ++cross;
            continue;
        }
        for (int s = 0; s < SCHEDULER_COUNT; ++s)
            if (mask & (1u << s))
            {
                windows[s] += constraints[r][0] == TIME_WINDOW;
                local[s] += constraints[r][0] == TASK_RELATION;
            }
    }
    printf("Generation partitions (separate task/temporal streams):\n");
    for (int s = 0; s < SCHEDULER_COUNT; ++s)
    {
        printf("  "); print_states(1u << s);
        printf(": tasks=%d windows=%d local temporal relations=%d\n", tasks[s], windows[s], local[s]);
    }
    printf("Explicit cross-state temporal checks requiring federation: %d\n", cross);
    int declared = 0;
    for (int r = 0; r < rows; ++r) declared += constraints[r][REQUIRED_STATE_MASK] != 0;
    printf("Predeclared constraint federation masks: %d/%d (column %d)\n", declared, rows, REQUIRED_STATE_MASK + 1);
    printf("Resource-only federation jobs do not merge independent temporal work.\n");
}

static void print_run_details(const int before[][task_prototype],
                               const int task[][task_prototype], int count,
                               const int constraints[][CONSTRAINT_COLUMNS], int rows,
                               int federated, int64_t resource_capacity)
{
    ScheduleData data;
    if (prepare_schedule(task, count, constraints, rows, &data) < 0)
        return;
    printf("Limits: global power=%d W; total resource pool=%" PRId64 "\n", POWER_CAPACITY, resource_capacity);
    if (federated)
        printf("Resources per independent state scheduler=%" PRId64 "\n", RESOURCE_CAPACITY);
    printf("Resource units and watts are schedule demands, independent of actual process memory.\n");
    printf("\nTask allocations (before -> after repair):\n");
    int moved = 0;
    int64_t total_resources = 0, total_duration = 0;
    for (int i = 0; i < count; ++i)
    {
        const TaskRequirements *req = &data.requirements[i];
        int64_t shift = (int64_t)task[i][TASK_START] - before[i][TASK_START];
        printf("Task %d | states=", task[i][TASK_ID]);
        print_states(req->states);
        printf(" | resources=%" PRId64 " | power=%" PRId64 " W\n", req->resources, req->power);
        if (req->temporal_states & ~req->states)
        {
            printf("  explicit temporal cross-check requires states=");
            print_states(req->states | req->temporal_states);
            printf("\n");
        }
        printf("  start=%d -> %d | end=%d -> %d | duration=%d | net shift=%" PRId64 "\n",
               before[i][TASK_START], task[i][TASK_START], before[i][TASK_END],
               task[i][TASK_END], task[i][TASK_DURATION], shift);
        for (int r = 0; r < rows; ++r)
            if (data.targets[r] == i)
            {
                if (constraints[r][0] == TIME_WINDOW)
                    printf("  window=[%d,%d] | release slack=%" PRId64 " | deadline slack=%" PRId64 "\n",
                           constraints[r][2], constraints[r][3],
                           (int64_t)task[i][TASK_START] - constraints[r][2],
                           (int64_t)constraints[r][3] - task[i][TASK_END]);
                else if (constraints[r][0] == TASK_RELATION)
                    printf("  relation=%s task %d | offset=%d | weight=%d\n",
                           constraints[r][3] == AFTER ? "AFTER" : "BEFORE",
                           constraints[r][2], constraints[r][4], constraints[r][5]);
            }
        moved += shift != 0;
        total_resources += req->resources;
        total_duration += task[i][TASK_DURATION];
    }
    printf("\nTasks with changed final placement: %d/%d | sum of task durations=%" PRId64 "\n",
           moved, count, total_duration);
    printf("Sum of resource demands across all tasks=%" PRId64 " (not simultaneous usage)\n", total_resources);
    printf("%s (multi-state tasks count in every affected state):\n",
           federated ? "State scheduler allocations" : "State annotations; all tasks use the same sequential scheduler");
    for (int s = 0; s < SCHEDULER_COUNT; ++s)
    {
        int assignments = 0;
        int64_t resources = 0;
        for (int i = 0; i < count; ++i)
            if (data.requirements[i].states & (1u << s))
            {
                ++assignments;
                resources += data.requirements[i].resources;
            }
        printf("  ");
        print_states(1u << s);
        printf(": %d tasks | sum of task resource demands=%" PRId64 "\n", assignments, resources);
    }
    for (int phase = 0; phase < 2; ++phase)
    {
        const int (*schedule)[task_prototype] = phase ? task : before;
        int peak_active = 0, peak_federation = 1;
        int64_t peak_resources = 0, peak_power = 0;
        int first = count ? schedule[0][TASK_START] : 0;
        int last = count ? schedule[0][TASK_END] : 0;
        for (int i = 0; i < count; ++i)
        {
            FederationState state;
            if (federated)
                compute_federation(schedule, count, &data, schedule[i][TASK_START], &state);
            else
            {
                memset(&state, 0, sizeof(state));
                for (int s = 0; s < SCHEDULER_COUNT; ++s)
                    state.members[s] = (1u << SCHEDULER_COUNT) - 1u;
                for (int j = 0; j < count; ++j)
                    if (active_at(schedule[j], schedule[i][TASK_START]))
                    {
                        ++state.active_tasks;
                        state.power_watts += data.requirements[j].power;
                        state.resources[0] += data.requirements[j].resources;
                    }
            }
            int64_t resources = 0;
            unsigned int seen = 0;
            for (int s = 0; s < SCHEDULER_COUNT; ++s)
                if (!(seen & (1u << s)))
                {
                    resources += state.resources[s];
                    seen |= state.members[s];
                    int size = member_count(state.members[s]);
                    if (federated && size > peak_federation)
                        peak_federation = size;
                }
            if (resources > peak_resources) peak_resources = resources;
            if (state.power_watts > peak_power) peak_power = state.power_watts;
            if (state.active_tasks > peak_active) peak_active = state.active_tasks;
            if (schedule[i][TASK_START] < first) first = schedule[i][TASK_START];
            if (schedule[i][TASK_END] > last) last = schedule[i][TASK_END];
        }
        printf("%s: horizon=[%d,%d] span=%" PRId64 " | peak active tasks=%d | "
               "peak resources=%" PRId64 " | peak power=%" PRId64 " W",
               phase ? "After repair" : "Before repair", first, last, (int64_t)last - first,
               peak_active, peak_resources, peak_power);
        if (federated) printf(" | largest federation=%d\n", peak_federation);
        else printf(" | federation=disabled\n");
    }
    printf("\nRemaining temporal violations:\n");
    int conflicts = 0;
    for (int i = 0; i < rows; ++i)
    {
        int64_t shift;
        int64_t amount = temporal_conflict(task, constraints[i], data.targets[i], data.references[i], &shift);
        if (amount > 0)
        {
            printf("  constraint=%d task=%d type=%s excess=%" PRId64 " weight=%d\n",
                   i + 1, constraints[i][1], constraints[i][0] == TIME_WINDOW ? "TIME_WINDOW" : "TASK_RELATION",
                   amount, constraints[i][0] == TIME_WINDOW ? constraints[i][4] : constraints[i][5]);
            ++conflicts;
        }
    }
    if (!conflicts) printf("  none\n");
}
#endif




