#include <stdlib.h>
#include <string.h>
#include <inttypes.h>
#include "scheduler_internal.h"

static int population(unsigned int mask)
{
    int count = 0;
    for (; mask; mask >>= 1) count += (int)(mask & 1u);
    return count;
}
static void join(unsigned int groups[4], unsigned int mask)
{
    unsigned int combined = mask;
    for (int s = 0; s < 4; ++s) if (mask & (1u << s)) combined |= groups[s];
    for (int s = 0; s < 4; ++s) if (combined & (1u << s)) groups[s] = combined;
}
static int compare_events(const void *a, const void *b)
{
    const FederationEvent *left = a, *right = b;
    if (left->time != right->time) return (left->time > right->time) - (left->time < right->time);
    if (left->starting != right->starting) return left->starting - right->starting;
    return (left->index > right->index) - (left->index < right->index);
}
void federation_sort_events(const int task[][task_prototype], int count, FederationEvent events[])
{
    for (int i = 0; i < count; ++i)
    {
        events[2 * i] = (FederationEvent){task[i][TASK_START], i, 1};
        events[2 * i + 1] = (FederationEvent){task[i][TASK_END], i, 0};
    }
    qsort(events, (size_t)count * 2, sizeof(events[0]), compare_events);
}
void federation_apply_event(FederationSweep *sweep, const ScheduleData *data, FederationEvent event)
{
    const TaskRequirements *req = &data->requirements[event.index];
    int direction = event.starting ? 1 : -1;
    unsigned int required = req->states | req->temporal_states | req->resource_states;
    sweep->active += direction;
    sweep->power += direction * req->power;
    sweep->resources[req->states] += direction * req->resources;
    sweep->requirements[required] += direction;
}
static int64_t usage(const FederationSweep *sweep, unsigned int group)
{
    int64_t total = 0;
    for (unsigned int mask = 1; mask < 16; ++mask)
        if (group & mask) total += sweep->resources[mask];
    return total;
}
void federation_sweep_state(const FederationSweep *sweep, FederationState *state)
{
    memset(state, 0, sizeof(*state));
    state->active_tasks = sweep->active;
    state->power_watts = sweep->power;
    for (int s = 0; s < 4; ++s) state->members[s] = 1u << s;
    for (unsigned int mask = 1; mask < 16; ++mask)
        if (sweep->requirements[mask]) join(state->members, mask);
    for (int s = 0; s < 4; ++s)
        while (usage(sweep, state->members[s]) > RESOURCE_CAPACITY * population(state->members[s]))
        {
            int partner = -1;
            int64_t largest_spare = INT64_MIN;
            for (int other = 0; other < 4; ++other)
                if (!(state->members[s] & (1u << other)))
                {
                    int64_t spare = RESOURCE_CAPACITY * population(state->members[other]) - usage(sweep, state->members[other]);
                    if (spare > largest_spare) { largest_spare = spare; partner = other; }
                }
            if (partner < 0) { state->capacity_exceeded = 1; break; }
            join(state->members, state->members[s] | state->members[partner]);
        }
    for (int s = 0; s < 4; ++s) state->resources[s] = usage(sweep, state->members[s]);
    if (sweep->power > POWER_CAPACITY) state->capacity_exceeded = 1;
}

void compute_federation(const int task[][task_prototype], int count,
                        const ScheduleData *data, int time, FederationState *state)
{
    FederationSweep sweep = {0};
    for (int i = 0; i < count; ++i)
        if (task[i][TASK_START] <= time && time < task[i][TASK_END])
            federation_apply_event(&sweep, data, (FederationEvent){time, i, 1});
    federation_sweep_state(&sweep, state);
}

void plan_federations(const int task[][task_prototype], int count, const ScheduleData *data, SchedulerStats *stats)
{
    plan_federations_profiled(task, count, data, stats, NULL);
}
void plan_federations_profiled(const int task[][task_prototype], int count, const ScheduleData *data,
                               SchedulerStats *stats, SchedulerDetailedProfile *profile)
{
    FederationEvent events[MAX_TASKS * 2];
    FederationSweep sweep = {0};
    unsigned int previous[4] = {1, 2, 4, 8};
    int64_t frequency = profile ? scheduler_clock_frequency() : 1;
    int64_t started = profile ? scheduler_clock_tick() : 0;
    federation_sort_events(task, count, events);
    if (profile) profile->timeline_sort_ms += scheduler_elapsed_ms(started, scheduler_clock_tick(), frequency);
    for (int event = 0; event < count * 2;)
    {
        int time = events[event].time;
        started = profile ? scheduler_clock_tick() : 0;
        do
        {
            federation_apply_event(&sweep, data, events[event++]);
            if (profile) ++profile->timeline_active_checks;
        } while (event < count * 2 && events[event].time == time);
        FederationState state;
        federation_sweep_state(&sweep, &state);
        if (profile) profile->timeline_compute_ms += scheduler_elapsed_ms(started, scheduler_clock_tick(), frequency);
        ++stats->federation_snapshots;
        int joined = 0, split = 0;
        for (int s = 0; s < 4; ++s)
        {
            joined |= (state.members[s] & ~previous[s]) != 0;
            split |= (previous[s] & ~state.members[s]) != 0;
        }
        stats->federation_join_events += joined;
        stats->federation_split_events += split;
        memcpy(previous, state.members, sizeof(previous));
    }
}

int print_federation_timeline(const int task[][task_prototype], int count,
                              const int constraints[][CONSTRAINT_COLUMNS], int rows, FILE *output)
{
    static const char *names[4] = {"Camera", "Radio", "Heater", "Thruster"};
    ScheduleData data;
    if (!output || prepare_schedule(task, count, constraints, rows, &data) < 0) return -1;
    FederationEvent events[MAX_TASKS * 2];
    FederationSweep sweep = {0};
    unsigned int previous[4] = {1, 2, 4, 8};
    federation_sort_events(task, count, events);
    int transitions = 0;
    for (int event = 0; event < count * 2;)
    {
        int time = events[event].time;
        do { federation_apply_event(&sweep, &data, events[event++]); }
        while (event < count * 2 && events[event].time == time);
        FederationState state;
        federation_sweep_state(&sweep, &state);
        int joined = 0, split = 0;
        for (int s = 0; s < 4; ++s)
        {
            joined |= (state.members[s] & ~previous[s]) != 0;
            split |= (previous[s] & ~state.members[s]) != 0;
        }
        if (joined || split)
        {
            fprintf(output, "Time %d: %s; groups:", time, joined && split ? "federate/defederate" : joined ? "federate" : "defederate");
            unsigned int printed = 0;
            for (int s = 0; s < 4; ++s)
                if (!(printed & (1u << s)))
                {
                    unsigned int mask = state.members[s];
                    const char *separator = "";
                    fprintf(output, " [");
                    for (int bit = 0; bit < 4; ++bit)
                        if (mask & (1u << bit)) { fprintf(output, "%s%s", separator, names[bit]); separator = "+"; }
                    fprintf(output, "; resources=%" PRId64 "/%" PRId64 "; tasks=", state.resources[s], RESOURCE_CAPACITY * population(mask));
                    separator = "";
                    for (int i = 0; i < count; ++i)
                        if (task[i][TASK_START] <= time && time < task[i][TASK_END] && (data.requirements[i].states & mask))
                        { fprintf(output, "%s%d", separator, task[i][TASK_ID]); separator = ","; }
                    if (!*separator) fprintf(output, "none");
                    fprintf(output, "]");
                    printed |= mask;
                }
            fprintf(output, " | active=%d power=%" PRId64 "/%d W%s\n", state.active_tasks, state.power_watts,
                    POWER_CAPACITY, state.capacity_exceeded ? " CAPACITY EXCEEDED" : "");
            ++transitions;
        }
        memcpy(previous, state.members, sizeof(previous));
    }
    return transitions;
}
