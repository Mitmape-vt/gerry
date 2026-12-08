#include <assert.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include "../scheduler_internal.h"

static void verify_trace(const SchedulerThreadTrace *trace, const SchedulerStats *stats)
{
    assert(trace->count > 0 && trace->omitted == 0 && trace->ticks_per_second > 0);
    int peak_overlap = 0;
    for (size_t i = 0; i < trace->count; ++i)
    {
        const SchedulerDispatch *entry = &trace->items[i];
        assert(entry->thread_id && entry->states && entry->tasks > 0);
        assert(entry->start_tick >= trace->origin_tick && entry->end_tick >= entry->start_tick);
        assert(entry->temporal_ticks + entry->resource_ticks + entry->other_ticks == entry->end_tick - entry->start_tick);
        int found = 0;
        for (int w = 0; w < SCHEDULER_COUNT; ++w)
            found |= stats->workers[w].thread_id == entry->thread_id;
        assert(found);
        int overlap = 0;
        for (size_t j = 0; j < trace->count; ++j)
            if (trace->items[j].round == entry->round && trace->items[j].phase == entry->phase &&
                trace->items[j].start_tick <= entry->start_tick &&
                entry->start_tick < trace->items[j].end_tick)
                ++overlap;
        if (overlap > peak_overlap) peak_overlap = overlap;
        for (size_t j = i + 1; j < trace->count && trace->items[j].round == entry->round; ++j)
        {
            if (trace->items[j].phase != entry->phase) continue;
            assert(!(entry->states & trace->items[j].states));
            assert(entry->thread_id != trace->items[j].thread_id);
        }
    }
    assert(peak_overlap == stats->peak_overlapping_worker_jobs);
    const SchedulerTimings *timing = &stats->timing;
    double sum = timing->validation_ms + timing->worker_startup_ms + timing->federation_grouping_ms +
        timing->temporal_repair_ms + timing->worker_rounds_ms + timing->global_capacity_ms +
        timing->scoring_ms + timing->federation_plan_ms + timing->worker_shutdown_ms + timing->bookkeeping_ms;
    assert(timing->total_ms > 0 && fabs(sum - timing->total_ms) < 0.00001);
}

static void independent_workers(void)
{
    int tasks[MAX_TASKS][task_prototype];
    int reference[MAX_TASKS][task_prototype];
    int constraints[MAX_CONSTRAINTS][CONSTRAINT_COLUMNS];
    SchedulerDispatch dispatches[SCHEDULER_COUNT * 4];
    SchedulerThreadTrace trace = {0};
    trace.items = dispatches;
    trace.capacity = sizeof(dispatches) / sizeof(dispatches[0]);
    for (int i = 0; i < MAX_TASKS; ++i)
    {
        int task[task_prototype] = {i + 1, 0, 5, 5};
        int window[CONSTRAINT_COLUMNS] = {TIME_WINDOW, i + 1, 100 + (i / 4) * 10, 110 + (i / 4) * 10, 100, -1};
        int state[CONSTRAINT_COLUMNS] = {STATE_VARIABLE, i + 1, 1 << (i % 4), 0, 100, -1};
        memcpy(tasks[i], task, sizeof(task));
        memcpy(constraints[2 * i], window, sizeof(window));
        memcpy(constraints[2 * i + 1], state, sizeof(state));
    }
    memcpy(reference, tasks, sizeof(tasks));
    assert(serial_federated_schedule_with_stats(reference, MAX_TASKS, constraints, 2 * MAX_TASKS, NULL) == 0);
    SchedulerStats stats;
    assert(parallel_schedule(tasks, MAX_TASKS, constraints, 2 * MAX_TASKS, &stats, &trace) == 0);
    assert(memcmp(tasks, reference, sizeof(tasks)) == 0);
    assert(stats.worker_threads_created == 4 && stats.worker_threads_used == 4);
    assert(stats.peak_workers_dispatched == 4 && stats.repair_passes == 2);
    assert(stats.temporal_shifts == MAX_TASKS && trace.count == 8);
    assert(stats.resource_comparisons == 0 && stats.calendar_queries > 0);
    assert(stats.resource_dispatches == 0);
    for (int w = 0; w < SCHEDULER_COUNT; ++w)
    {
        assert(stats.workers[w].jobs == 2 && stats.workers[w].tasks_visited == MAX_TASKS / 2);
        assert(stats.workers[w].states_seen == (1u << w));
    }
    verify_trace(&trace, &stats);
}

static void merge_split_and_global_power(void)
{
    const int input[][task_prototype] = {{1, 0, 10, 10}, {2, 0, 10, 10}, {3, 0, 10, 10},
                                        {4, 0, 10, 10}, {5, 0, 10, 10}};
    int constraints[][CONSTRAINT_COLUMNS] = {
        {STATE_VARIABLE, 1, 1, 0, 100, -1}, {STATE_VARIABLE, 2, 1, 0, 100, -1},
        {STATE_VARIABLE, 3, 2, 0, 100, -1}, {STATE_VARIABLE, 4, 4, 0, 100, -1},
        {STATE_VARIABLE, 5, 8, 0, 100, -1},
        {RESOURCE_USAGE, 1, 400000000, 0, 100, -1}, {RESOURCE_USAGE, 2, 400000000, 0, 100, -1},
        {RESOURCE_USAGE, 3, 100000000, 0, 100, -1}, {RESOURCE_USAGE, 4, 100000000, 0, 100, -1},
        {RESOURCE_USAGE, 5, 100000000, 0, 100, -1},
        {POWER_USAGE, 1, 50, 0, 100, -1}, {POWER_USAGE, 2, 50, 0, 100, -1},
        {TIME_WINDOW, 1, 0, 30, 100, -1}, {TIME_WINDOW, 2, 0, 30, 100, -1},
        {TIME_WINDOW, 3, 0, 30, 100, -1}, {TIME_WINDOW, 4, 0, 30, 100, -1},
        {TIME_WINDOW, 5, 0, 30, 100, -1}};
    int rows = (int)(sizeof(constraints) / sizeof(constraints[0]));
    for (int repeat = 0; repeat < 64; ++repeat)
    {
        int tasks[5][task_prototype];
        int reference[5][task_prototype];
        SchedulerStats stats;
        SchedulerDispatch dispatches[20];
        SchedulerThreadTrace trace = {0};
        trace.items = dispatches;
        trace.capacity = 20;
        memcpy(tasks, input, sizeof(tasks));
        memcpy(reference, input, sizeof(reference));
        assert(serial_federated_schedule_with_stats(reference, 5, constraints, rows, NULL) == 0);
        assert(parallel_schedule(tasks, 5, constraints, rows, &stats, &trace) == 0);
        assert(memcmp(tasks, reference, sizeof(tasks)) == 0);
        assert(tasks[1][TASK_START] == 10 && stats.capacity_shifts == 1);
        assert(stats.worker_federation_joins == 1 && stats.worker_federation_splits == 1);
        assert(stats.worker_threads_used == 4 && stats.peak_workers_dispatched == 4);
        assert(trace.count == 11 && trace.items[0].states == 1u && trace.items[0].phase == 1);
        assert(trace.items[4].phase == 2 && trace.items[4].states == 3u);
        verify_trace(&trace, &stats);
    }
}

static void relations_and_failure_paths(void)
{
    int tasks[][task_prototype] = {{1, 0, 5, 5}, {2, 0, 5, 5}, {3, 0, 5, 5}, {4, 0, 5, 5}};
    int constraints[][CONSTRAINT_COLUMNS] = {{STATE_VARIABLE, 1, 1, 0, 100, -1}, {STATE_VARIABLE, 2, 2, 0, 100, -1},
                            {STATE_VARIABLE, 3, 4, 0, 100, -1}, {STATE_VARIABLE, 4, 8, 0, 100, -1},
                            {TASK_RELATION, 2, 1, AFTER, 2, 100},
                            {TASK_RELATION, 3, 2, AFTER, 2, 100},
                            {TASK_RELATION, 4, 3, AFTER, 2, 100}};
    SchedulerStats stats;
    assert(parallel_schedule(tasks, 4, constraints, 7, &stats, NULL) == 0);
    assert(stats.worker_threads_used == 1 && stats.peak_workers_dispatched == 1);
    assert(stats.workers[0].states_seen == 15u && tasks[3][TASK_START] == 21);
    assert(parallel_schedule(NULL, 0, NULL, 0, &stats, NULL) == 0);
    assert(stats.worker_threads_created == 0);
    int bad[][CONSTRAINT_COLUMNS] = {{TASK_RELATION, 1, 99, AFTER, 2, 100}};
    assert(parallel_schedule(tasks, 4, bad, 1, &stats, NULL) == -1);
    assert(stats.worker_threads_created == 0);
    SchedulerThreadTrace bad_trace = {0};
    bad_trace.capacity = 1;
    assert(parallel_schedule(tasks, 4, constraints, 7, &stats, &bad_trace) == -1);

    SchedulerDispatch short_buffer[1];
    SchedulerThreadTrace short_trace = {0};
    short_trace.items = short_buffer;
    short_trace.capacity = 1;
    /* Drop the relations: four independent owners exceed the one-entry buffer. */
    assert(parallel_schedule(tasks, 4, constraints, 4, &stats, &short_trace) == 0);
    assert(short_trace.count == 1 && short_trace.omitted == 3);
}

static void power_cache_invalidation(void)
{
    int temporal[][task_prototype] = {{1, 0, 10, 10}, {2, 10, 20, 10}};
    int constraints[][CONSTRAINT_COLUMNS] = {{STATE_VARIABLE, 1, 1, 0, 100, -1},
                            {STATE_VARIABLE, 2, 2, 0, 100, -1},
                            {TIME_WINDOW, 1, 10, 30, 100, -1},
                            {TIME_WINDOW, 2, 10, 30, 100, -1},
                            {POWER_USAGE, 1, 50, 0, 100, -1},
                            {POWER_USAGE, 2, 50, 0, 100, -1}};
    SchedulerStats stats;
    assert(parallel_schedule(temporal, 2, constraints, 6, &stats, NULL) == 0);
    assert(temporal[0][TASK_START] == 10 && temporal[1][TASK_START] == 20);
    assert(stats.capacity_shifts == 1 && stats.worker_capacity_proposals == 4);

    int capacity[][task_prototype] = {{1, 0, 10, 10}, {2, 0, 10, 10}, {3, 10, 20, 10}};
    int powers[][CONSTRAINT_COLUMNS] = {{STATE_VARIABLE, 1, 1, 0, 100, -1},
                       {STATE_VARIABLE, 2, 2, 0, 100, -1},
                       {STATE_VARIABLE, 3, 4, 0, 100, -1},
                       {POWER_USAGE, 1, 50, 0, 100, -1},
                       {POWER_USAGE, 2, 50, 0, 100, -1},
                       {POWER_USAGE, 3, 50, 0, 100, -1}};
    assert(parallel_schedule(capacity, 3, powers, 6, &stats, NULL) == 0);
    assert(capacity[1][TASK_START] == 10 && capacity[2][TASK_START] == 20);
    assert(stats.capacity_shifts == 2);
}

static void explicit_temporal_cross_check(void)
{
    int tasks[][task_prototype] = {{1, 0, 5, 5}, {2, 0, 5, 5}, {3, 0, 5, 5}, {4, 0, 5, 5}};
    int constraints[][CONSTRAINT_COLUMNS] = {{STATE_VARIABLE, 1, 1, 0, 100, -1},
                            {STATE_VARIABLE, 2, 2, 0, 100, -1},
                            {STATE_VARIABLE, 3, 4, 0, 100, -1},
                            {STATE_VARIABLE, 4, 8, 0, 100, -1},
                            {TASK_RELATION, 2, 1, AFTER, 2, 100}};
    SchedulerDispatch dispatches[24];
    SchedulerThreadTrace trace = {0};
    trace.items = dispatches;
    trace.capacity = 24;
    SchedulerStats stats;
    assert(parallel_schedule(tasks, 4, constraints, 5, &stats, &trace) == 0);
    assert(stats.peak_workers_dispatched == 3 && stats.resource_dispatches == 0);
    assert(tasks[1][TASK_START] == 7 && tasks[2][TASK_START] == 0 && tasks[3][TASK_START] == 0);
    for (size_t i = 0; i < trace.count; ++i)
        assert(trace.items[i].states == 3 || trace.items[i].states == 4 || trace.items[i].states == 8);
    FederationState state;
    assert(federation_at_time(tasks, 4, constraints, 5, 7, &state) == 0);
    assert(state.members[CAMERA] == 3u && state.members[RADIO] == 3u);
    verify_trace(&trace, &stats);
}

static void generated_bin_partitions(void)
{
    int tasks[MAX_TASKS][task_prototype];
    int constraints[MAX_CONSTRAINTS][CONSTRAINT_COLUMNS];
    unsigned int masks[MAX_TASKS];
    for (int setting = 0; setting < 3; ++setting)
    {
        unsigned int rate = setting == 0 ? 0 : setting == 1 ? DEFAULT_CROSS_STATE_PERMILLE : 1000;
        task_id = 1;
        srand(1);
        int rows = generate_tasks_with_cross_rate(tasks, MAX_TASKS, constraints, rate);
        assert(rows > 0 && rows <= MAX_CONSTRAINTS);
        for (int r = 0; r < rows; ++r)
            if (constraints[r][0] == STATE_VARIABLE)
                masks[constraints[r][1] - 1] = (unsigned int)constraints[r][2];
        int previous_partition = -1, cross = 0;
        int previous_in_bin[SCHEDULER_COUNT] = {-1, -1, -1, -1};
        for (int i = 0; i < MAX_TASKS; ++i)
        {
            int bin = 0;
            while (!(masks[i] & (1u << bin))) ++bin;
            if (previous_in_bin[bin] >= 0)
            {
                int found = 0;
                for (int r = 0; r < rows; ++r)
                    found |= constraints[r][0] == TASK_RELATION && constraints[r][1] == tasks[i][TASK_ID] &&
                             constraints[r][2] == tasks[previous_in_bin[bin]][TASK_ID];
                assert(found);
            }
            previous_in_bin[bin] = i;
        }
        for (int r = 0; r < rows; ++r)
        {
            assert(constraints[r][REQUIRED_STATE_MASK] > 0 && constraints[r][REQUIRED_STATE_MASK] < 16);
            int partition = 0;
            unsigned int mask = masks[constraints[r][1] - 1];
            while (!(mask & (1u << partition))) ++partition;
            if (constraints[r][0] == TASK_RELATION && mask != masks[constraints[r][2] - 1])
            {
                partition = SCHEDULER_COUNT;
                ++cross;
            }
            assert(partition >= previous_partition);
            previous_partition = partition;
        }
        if (rate == 0) assert(cross == 0 && rows == 4996);
        if (rate == DEFAULT_CROSS_STATE_PERMILLE) assert(cross < 10);
        if (rate == 1000) assert(cross > 990);
    }
    assert(generate_tasks_with_cross_rate(tasks, 1, constraints, 1001) == -1);
}

static void detailed_profile_reconciliation(void)
{
    int input[][task_prototype] = {{1, 0, 10, 10}, {2, 0, 10, 10}, {3, 0, 10, 10}, {4, 0, 10, 10}};
    int tasks[4][task_prototype], reference[4][task_prototype];
    int constraints[][CONSTRAINT_COLUMNS] = {{STATE_VARIABLE, 1, 1, 0, 100, -1}, {STATE_VARIABLE, 2, 2, 0, 100, -1},
                            {STATE_VARIABLE, 3, 4, 0, 100, -1}, {STATE_VARIABLE, 4, 8, 0, 100, -1},
                            {RESOURCE_USAGE, 1, 700000000, 0, 100, -1},
                            {POWER_USAGE, 1, 50, 0, 100, -1}, {POWER_USAGE, 2, 50, 0, 100, -1}};
    SchedulerStats stats, plain;
    SchedulerDispatch dispatches[32];
    SchedulerThreadTrace trace = {0};
    trace.items = dispatches;
    trace.capacity = 32;
    memcpy(reference, input, sizeof(reference));
    memcpy(tasks, input, sizeof(tasks));
    int64_t score = parallel_schedule(reference, 4, constraints, 7, &plain, NULL);
    assert(parallel_schedule_profiled(tasks, 4, constraints, 7, &stats, &trace, 1) == score);
    assert(memcmp(tasks, reference, sizeof(tasks)) == 0);
    assert(stats.temporal_checks == plain.temporal_checks && stats.capacity_shifts == plain.capacity_shifts);
    assert(stats.profile.enabled && !plain.profile.enabled);
    double dispatched_ms = 0;
    for (int phase = 0; phase < 2; ++phase)
    {
        const SchedulerPhaseProfile *p = &stats.profile.phases[phase];
        assert(p->batches > 0 && p->jobs > 0);
        double sum = p->before_first_job_ms + p->job_coverage_ms + p->between_jobs_ms + p->after_last_job_ms;
        assert(fabs(sum - p->dispatch_ms) < 0.00001);
        double job_sum = 0;
        int64_t comparisons = 0;
        for (size_t j = 0; j < trace.count; ++j)
            if (trace.items[j].phase == phase + 1)
            {
                job_sum += scheduler_elapsed_ms(trace.items[j].start_tick, trace.items[j].end_tick, trace.ticks_per_second);
                comparisons += trace.items[j].resource_comparisons;
            }
        assert(fabs(job_sum - p->summed_temporal_ms - p->summed_resource_ms - p->summed_other_ms) < 0.00001);
        assert(comparisons == p->resource_comparisons);
        dispatched_ms += p->dispatch_ms;
    }
    assert(fabs(dispatched_ms - stats.timing.worker_rounds_ms) < 0.00001);
    assert(stats.profile.power_queries == stats.repair_passes * 4);
    assert(stats.profile.power_demand_comparisons == 0 && stats.calendar_queries > stats.profile.power_queries);
    assert(stats.profile.power_shifts > 0 && stats.profile.timeline_resource_scan_calls == 0);
    verify_trace(&trace, &stats);
}

int main(void)
{
    independent_workers();
    merge_split_and_global_power();
    relations_and_failure_paths();
    power_cache_invalidation();
    explicit_temporal_cross_check();
    generated_bin_partitions();
    detailed_profile_reconciliation();
    puts("Parallel worker, ownership transfer, shared power, and timing checks passed.");
    return 0;
}
