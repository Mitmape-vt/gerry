#include <limits.h>
#include <string.h>
#include "scheduler_internal.h"

/* Null model: one sequential scheduler owns every state variable and one fixed
   resource pool. It never partitions tasks, federates, or defederates. Task
   execution may overlap when aggregate resources and power permit it; sequential
   describes the scheduler implementation, not a one-task-at-a-time policy. */
int64_t sequential_score(const int task[][task_prototype], int count,
                         const int constraints[][CONSTRAINT_COLUMNS], int rows, int64_t resource_capacity)
{
    ScheduleData data;
    if (resource_capacity <= 0 || prepare_schedule(task, count, constraints, rows, &data) < 0)
        return -1;
    return score_schedule(task, count, constraints, rows, &data, resource_capacity);
}

int64_t sequential_schedule_scan(int task[][task_prototype], int count,
                            const int constraints[][CONSTRAINT_COLUMNS], int rows,
                            int64_t resource_capacity, SchedulerStats *stats)
{
    ScheduleData data;
    int64_t function_start = scheduler_clock_tick();
    int64_t frequency = scheduler_clock_frequency();
    SchedulerStats local_stats;
    if (!stats) stats = &local_stats;
    memset(stats, 0, sizeof(*stats));
    int round_start[MAX_TASKS][task_prototype];
    if (resource_capacity <= 0 || prepare_schedule(task, count, constraints, rows, &data) < 0)
        return -1;
    stats->timing.validation_ms = scheduler_elapsed_ms(function_start, scheduler_clock_tick(), frequency);

    /* Match the federated scheduler's pass budget and constraint order. The
       fixed pool is available throughout the run, without membership decisions. */
    for (int pass = 0; pass < count; ++pass)
    {
        memcpy(round_start, task, (size_t)count * sizeof(task[0]));
        int moved = 0;
        if (stats)
            ++stats->repair_passes;
        int64_t phase_start = scheduler_clock_tick();
        for (int row = 0; row < rows; ++row)
        {
            if (constraints[row][0] != TIME_WINDOW && constraints[row][0] != TASK_RELATION)
                continue;
            int64_t shift;
            temporal_conflict(task, constraints[row], data.targets[row], data.references[row], &shift);
            if (stats)
                ++stats->temporal_checks;
            if (shift_task(task[data.targets[row]], shift))
            {
                moved = 1;
                record_shift(stats, shift, 0);
            }
        }
        stats->timing.temporal_repair_ms += scheduler_elapsed_ms(phase_start, scheduler_clock_tick(), frequency);
        phase_start = scheduler_clock_tick();
        for (int index = 0; index < count; ++index)
        {
            int64_t resources, power;
            const TaskRequirements *req = &data.requirements[index];
            prior_usage(task, count, index, &data, &resources, &power);
            if (stats)
                ++stats->capacity_checks;
            int resource_conflict = resources + req->resources > resource_capacity;
            int power_conflict = power + req->power > POWER_CAPACITY;
            if ((!resource_conflict && !power_conflict) ||
                req->resources > resource_capacity || req->power > POWER_CAPACITY)
                continue;
            int64_t next_end = INT64_MAX;
            for (int other = 0; other < count; ++other)
                if (earlier_active(task, index, other) &&
                    ((resource_conflict && data.requirements[other].resources > 0) ||
                     (power_conflict && data.requirements[other].power > 0)) &&
                    task[other][TASK_END] < next_end)
                    next_end = task[other][TASK_END];
            if (next_end != INT64_MAX)
            {
                int64_t shift = next_end - task[index][TASK_START];
                if (shift_task(task[index], shift))
                {
                    moved = 1;
                    record_shift(stats, shift, 1);
                }
            }
        }
        stats->timing.global_capacity_ms += scheduler_elapsed_ms(phase_start, scheduler_clock_tick(), frequency);
        /* Match the parallel engine's deterministic full-round fixed point. */
        if (!moved || memcmp(round_start, task, (size_t)count * sizeof(task[0])) == 0)
            break;
    }
    int64_t phase_start = scheduler_clock_tick();
    int64_t score = score_schedule(task, count, constraints, rows, &data, resource_capacity);
    stats->timing.scoring_ms = scheduler_elapsed_ms(phase_start, scheduler_clock_tick(), frequency);
    stats->timing.total_ms = scheduler_elapsed_ms(function_start, scheduler_clock_tick(), frequency);
    stats->timing.bookkeeping_ms = stats->timing.total_ms - stats->timing.validation_ms -
        stats->timing.temporal_repair_ms - stats->timing.global_capacity_ms - stats->timing.scoring_ms;
    if (stats->timing.bookkeeping_ms < 0) stats->timing.bookkeeping_ms = 0;
    return score;
}
