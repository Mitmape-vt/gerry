#include <limits.h>
#include <string.h>
#include "scheduler_internal.h"

static int64_t positive(int64_t value) { return value > 0 ? value : 0; }
static void score_add(int64_t *score, int64_t amount, int weight)
{
    if (amount <= 0 || weight <= 0) return;
    if (amount > (INT64_MAX - *score) / weight) *score = INT64_MAX;
    else *score += amount * weight;
}
static int first_state(unsigned int mask)
{
    int state = 0;
    while (!(mask & (1u << state))) ++state;
    return state;
}
static int population(unsigned int mask)
{
    int count = 0;
    for (; mask; mask >>= 1) count += (int)(mask & 1u);
    return count;
}

/* Scoring retains the original start-event weighted-excess definition. Ends
   precede starts; simultaneous starts use task-row order. No task-pair scans. */
static int64_t event_score(const int task[][task_prototype], int count,
                           const int constraints[][CONSTRAINT_COLUMNS], int rows,
                           const ScheduleData *data, int64_t capacity, const unsigned int *groups)
{
    FederationEvent events[MAX_TASKS * 2];
    int owner[MAX_TASKS];
    int64_t resource_usage[4] = {0}, limits[4] = {capacity, capacity, capacity, capacity};
    for (int i = 0; i < count; ++i)
    {
        owner[i] = groups ? first_state(groups[first_state(data->requirements[i].states)]) : 0;
        if (groups) limits[owner[i]] = RESOURCE_CAPACITY * population(groups[owner[i]]);
    }
    int64_t score = 0, power = 0;
    for (int r = 0; r < rows; ++r)
        if (constraints[r][0] == TIME_WINDOW || constraints[r][0] == TASK_RELATION)
        {
            int64_t shift;
            int64_t amount = temporal_conflict(task, constraints[r], data->targets[r], data->references[r], &shift);
            score_add(&score, amount, constraints[r][0] == TASK_RELATION ? constraints[r][5] : constraints[r][4]);
        }
    federation_sort_events(task, count, events);
    for (int e = 0; e < count * 2; ++e)
    {
        int i = events[e].index, group = owner[i];
        const TaskRequirements *req = &data->requirements[i];
        if (!events[e].starting)
        { resource_usage[group] -= req->resources; power -= req->power; continue; }
        score_add(&score, positive(resource_usage[group] + req->resources - limits[group]) -
                          positive(resource_usage[group] - limits[group]), req->resource_score);
        score_add(&score, positive(power + req->power - POWER_CAPACITY) - positive(power - POWER_CAPACITY), req->power_score);
        resource_usage[group] += req->resources;
        power += req->power;
    }
    return score;
}
int64_t score_schedule(const int task[][task_prototype], int count,
                       const int constraints[][CONSTRAINT_COLUMNS], int rows, const ScheduleData *data,
                       int64_t resource_capacity)
{
    return event_score(task, count, constraints, rows, data, resource_capacity, NULL);
}
int64_t score_federated_schedule(const int task[][task_prototype], int count,
                                const int constraints[][CONSTRAINT_COLUMNS], int rows, const ScheduleData *data)
{
    unsigned int groups[4];
    build_state_groups(task, count, constraints, rows, data, 1, groups);
    return event_score(task, count, constraints, rows, data, RESOURCE_CAPACITY * 4, groups);
}

int64_t sequential_schedule(int task[][task_prototype], int count,
                            const int constraints[][CONSTRAINT_COLUMNS], int rows,
                            int64_t resource_capacity, SchedulerStats *stats)
{
    int64_t started = scheduler_clock_tick(), frequency = scheduler_clock_frequency();
    SchedulerStats local;
    if (!stats) stats = &local;
    memset(stats, 0, sizeof(*stats));
    ScheduleData data;
    if (resource_capacity <= 0 || prepare_schedule(task, count, constraints, rows, &data) < 0) return -1;
    ReservationCalendar *resources = calendar_create(), *power = calendar_create();
    if (!resources || !power) { calendar_destroy(resources); calendar_destroy(power); return -2; }
    stats->timing.validation_ms = scheduler_elapsed_ms(started, scheduler_clock_tick(), frequency);
    int before[MAX_TASKS][task_prototype], failed = 0;
    for (int pass = 0; pass < count; ++pass)
    {
        memcpy(before, task, (size_t)count * sizeof(task[0]));
        ++stats->repair_passes;
        int moved = 0;
        int64_t phase = scheduler_clock_tick();
        for (int r = 0; r < rows; ++r)
            if (constraints[r][0] == TIME_WINDOW || constraints[r][0] == TASK_RELATION)
            {
                int64_t shift;
                temporal_conflict(task, constraints[r], data.targets[r], data.references[r], &shift);
                ++stats->temporal_checks;
                if (shift_task(task[data.targets[r]], shift)) { moved = 1; record_shift(stats, shift, 0); }
            }
        stats->timing.temporal_repair_ms += scheduler_elapsed_ms(phase, scheduler_clock_tick(), frequency);
        phase = scheduler_clock_tick();
        calendar_reset(resources); calendar_reset(power);
        for (int i = 0; i < count; ++i)
        {
            ++stats->capacity_checks;
            const TaskRequirements *req = &data.requirements[i];
            int candidate = task[i][TASK_START], duration = task[i][TASK_DURATION];
            if (req->resources <= resource_capacity && req->power <= POWER_CAPACITY)
                for (;;)
                {
                    int resource_start, power_start;
                    if (!calendar_find_fit(resources, candidate, duration, req->resources, resource_capacity, &resource_start) ||
                        !calendar_find_fit(power, resource_start, duration, req->power, POWER_CAPACITY, &power_start)) break;
                    if (resource_start == power_start)
                    {
                        int64_t shift = (int64_t)power_start - task[i][TASK_START];
                        if (shift_task(task[i], shift)) { moved = 1; record_shift(stats, shift, 1); }
                        break;
                    }
                    candidate = power_start;
                }
            if (!calendar_reserve(resources, task[i][TASK_START], task[i][TASK_END], req->resources) ||
                !calendar_reserve(power, task[i][TASK_START], task[i][TASK_END], req->power)) { failed = 1; break; }
        }
        calendar_collect_stats(resources, stats); calendar_collect_stats(power, stats);
        stats->timing.global_capacity_ms += scheduler_elapsed_ms(phase, scheduler_clock_tick(), frequency);
        if (failed || !moved || memcmp(before, task, (size_t)count * sizeof(task[0])) == 0) break;
    }
    calendar_destroy(resources); calendar_destroy(power);
    int64_t phase = scheduler_clock_tick();
    int64_t score = failed ? -2 : score_schedule(task, count, constraints, rows, &data, resource_capacity);
    stats->timing.scoring_ms = scheduler_elapsed_ms(phase, scheduler_clock_tick(), frequency);
    stats->timing.total_ms = scheduler_elapsed_ms(started, scheduler_clock_tick(), frequency);
    stats->timing.bookkeeping_ms = stats->timing.total_ms - stats->timing.validation_ms - stats->timing.temporal_repair_ms -
                                 stats->timing.global_capacity_ms - stats->timing.scoring_ms;
    if (stats->timing.bookkeeping_ms < 0) stats->timing.bookkeeping_ms = 0;
    return score;
}
