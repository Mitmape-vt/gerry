/* Native scheduler workers. The tasks are schedule records; this runs
   scheduling work concurrently, not the Camera/Radio/Heater/Thruster payloads. */
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include "scheduler_internal.h"
#include "gerry_platform.h"

typedef struct WorkerPool WorkerPool;
typedef struct FederationWorker {
    WorkerPool *pool;
    GerryThread thread;
    unsigned int thread_id;
    double thread_cpu_ms;
    int slot;
    unsigned int members;
    int tasks;
    int task_list[MAX_TASKS];
    int temporal_rows;
    int constraint_list[MAX_CONSTRAINTS];
    int needs_resources;
    int moved;
    SchedulerStats job_stats;
    int64_t start_tick;
    int64_t end_tick;
    int64_t temporal_ticks, resource_ticks, other_ticks;
    uint64_t cpu_cycles;
    int cycles_available;
    ReservationCalendar *calendar;
    int calendar_error;
    void (*external_run)(void *);
    void *external_context;
} FederationWorker;

struct WorkerPool {
    GerryMutex mutex;
    GerryCondition work_ready;
    GerryCondition work_done;
    unsigned int generation;
    int external_executor;
    int ready_workers;
    int stopping;
    int pending;
    int os_error;
    int (*task)[task_prototype];
    int count;
    const int (*constraints)[CONSTRAINT_COLUMNS];
    int rows;
    int phase;
    int profiling;
    int64_t frequency;
    SchedulerDetailedProfile *profile;
    ReservationCalendar *power_calendar;
    ScheduleData data;
    int owner[MAX_TASKS];
    int round_start[MAX_TASKS][task_prototype];
    /* Shared global power ledger for this scheduling run. Each index maps to
       the same task row in task[]. Immutable while any worker is running. */
    int64_t global_power_watts[MAX_TASKS];
    FederationWorker workers[SCHEDULER_COUNT];
};

typedef struct UsageEvent {
    int time;
    int index;
    int starting;
} UsageEvent;

static int first_member(unsigned int mask)
{
    for (int s = 0; s < SCHEDULER_COUNT; ++s)
        if (mask & (1u << s))
            return s;
    return 0;
}

static int population(unsigned int mask)
{
    int count = 0;
    for (; mask; mask >>= 1)
        count += (int)(mask & 1u);
    return count;
}

static void merge_members(unsigned int groups[SCHEDULER_COUNT], unsigned int mask)
{
    unsigned int combined = mask;
    for (int s = 0; s < SCHEDULER_COUNT; ++s)
        if (mask & (1u << s))
            combined |= groups[s];
    for (int s = 0; s < SCHEDULER_COUNT; ++s)
        if (combined & (1u << s))
            groups[s] = combined;
}

static int compare_events(const void *left, const void *right)
{
    const UsageEvent *a = left, *b = right;
    if (a->time != b->time)
        return (a->time > b->time) - (a->time < b->time);
    return a->starting - b->starting;
}

static int64_t masked_usage(const int64_t usage[SCHEDULER_COUNT], unsigned int mask)
{
    int64_t sum = 0;
    for (int s = 0; s < SCHEDULER_COUNT; ++s)
        if (mask & (1u << s))
            sum += usage[s];
    return sum;
}

void build_state_groups(const int task[][task_prototype], int count,
                         const int constraints[][CONSTRAINT_COLUMNS], int rows, const ScheduleData *data,
                         int include_resources, unsigned int groups[SCHEDULER_COUNT])
{
    UsageEvent events[MAX_TASKS * 2];
    int64_t usage[SCHEDULER_COUNT] = {0};
    memcpy(groups, include_resources ? data->resource_groups : data->temporal_groups, 4 * sizeof(groups[0]));
    /* A worker exclusively owns its tasks and all mutable timing references.
       Cross-state relations conservatively bind whole state schedulers for a
       repair round. This permits in-place repair without cross-thread reads. */
    /* Mandatory owners were validated and compiled once from column 7. */
    (void)constraints;
    (void)rows;

    /* Pool resources conservatively across the whole planning round. Rebuild
       from scratch at the next barrier, so resource-only unions can split when
       repairs remove the overlapping demand. Simulated execution-time joins
       and splits are still reported separately by the final schedule timeline. */
    /* Resource unions apply only to requested resource-check jobs. They do
       not combine otherwise independent temporal constraint lists. */
    if (include_resources && groups[0] != (1u << SCHEDULER_COUNT) - 1u)
    {
        for (int i = 0; i < count; ++i)
        {
            events[2 * i] = (UsageEvent){task[i][TASK_START], i, 1};
            events[2 * i + 1] = (UsageEvent){task[i][TASK_END], i, 0};
        }
        qsort(events, (size_t)count * 2, sizeof(events[0]), compare_events);
        for (int event = 0; event < count * 2;)
        {
            int time = events[event].time;
            do
            {
                int i = events[event].index;
                int s = first_member(data->requirements[i].states);
                usage[s] += events[event].starting ? data->requirements[i].resources :
                                                   -data->requirements[i].resources;
                ++event;
            } while (event < count * 2 && events[event].time == time);
            for (int s = 0; s < SCHEDULER_COUNT; ++s)
                while (masked_usage(usage, groups[s]) > RESOURCE_CAPACITY * population(groups[s]))
                {
                    int partner = -1;
                    int64_t spare_max = INT64_MIN;
                    for (int other = 0; other < SCHEDULER_COUNT; ++other)
                        if (!(groups[s] & (1u << other)))
                        {
                            int64_t spare = RESOURCE_CAPACITY * population(groups[other]) -
                                            masked_usage(usage, groups[other]);
                            if (spare > spare_max)
                            {
                                spare_max = spare;
                                partner = other;
                            }
                        }
                    if (partner < 0)
                        break;
                    merge_members(groups, groups[s] | groups[partner]);
                }
            if (groups[0] == (1u << SCHEDULER_COUNT) - 1u)
                break;
        }
    }
}

static void assign_federations(WorkerPool *pool, unsigned int groups[SCHEDULER_COUNT], int phase)
{
    int64_t started = pool->profiling ? scheduler_clock_tick() : 0;
    build_state_groups(pool->task, pool->count, pool->constraints, pool->rows, &pool->data,
                       phase == 2, groups);
    int64_t built = pool->profiling ? scheduler_clock_tick() : 0;
    pool->phase = phase;
    for (int s = 0; s < SCHEDULER_COUNT; ++s)
    {
        pool->workers[s].members = 0;
        pool->workers[s].tasks = 0;
        pool->workers[s].temporal_rows = 0;
    }
    for (int i = 0; i < pool->count; ++i)
    {
        int state = first_member(pool->data.requirements[i].states);
        int owner = first_member(groups[state]);
        pool->owner[i] = owner;
        pool->workers[owner].members = groups[state];
        FederationWorker *worker = &pool->workers[owner];
        worker->task_list[worker->tasks++] = i;
    }
    for (int r = 0; r < pool->rows; ++r)
        if (pool->constraints[r][0] == TIME_WINDOW || pool->constraints[r][0] == TASK_RELATION)
        {
            FederationWorker *worker = &pool->workers[pool->owner[pool->data.targets[r]]];
            worker->constraint_list[worker->temporal_rows++] = r;
        }
    if (pool->profiling)
    {
        SchedulerPhaseProfile *profile = &pool->profile->phases[phase - 1];
        profile->group_build_ms += scheduler_elapsed_ms(started, built, pool->frequency);
        profile->index_lists_ms += scheduler_elapsed_ms(built, scheduler_clock_tick(), pool->frequency);
    }
}

static void check_local_resources_scan(FederationWorker *worker)
{
    WorkerPool *pool = worker->pool;
    int64_t capacity = RESOURCE_CAPACITY * population(worker->members);
    for (int n = 0; n < worker->tasks; ++n)
    {
        int i = worker->task_list[n];
        int64_t resources = 0, next_end = INT64_MAX;
        for (int k = 0; k < worker->tasks; ++k)
        {
            int j = worker->task_list[k];
            if (j == i) continue;
            ++worker->job_stats.resource_comparisons;
            if (earlier_active(pool->task, i, j))
            {
                resources += pool->data.requirements[j].resources;
                if (pool->data.requirements[j].resources > 0 && pool->task[j][TASK_END] < next_end)
                    next_end = pool->task[j][TASK_END];
            }
        }
        ++worker->job_stats.capacity_checks;
        if (resources + pool->data.requirements[i].resources <= capacity)
            continue;
        worker->needs_resources = 1;
        if (pool->phase == 2 && pool->data.requirements[i].resources <= capacity && next_end != INT64_MAX)
        {
            int64_t shift = next_end - pool->task[i][TASK_START];
            if (shift_task(pool->task[i], shift))
            {
                worker->moved = 1;
                record_shift(&worker->job_stats, shift, 1);
            }
        }
    }
}

static void check_local_resources(FederationWorker *worker)
{
    (void)check_local_resources_scan;
    WorkerPool *pool = worker->pool;
    int64_t capacity = RESOURCE_CAPACITY * population(worker->members);
    ReservationCalendar *calendar = worker->calendar;
    calendar_reset(calendar);
    for (int n = 0; n < worker->tasks; ++n)
    {
        int i = worker->task_list[n];
        const TaskRequirements *req = &pool->data.requirements[i];
        if (req->resource_states & ~worker->members) worker->needs_resources = 1;
        ++worker->job_stats.capacity_checks;
        int64_t peak = calendar_peak(calendar, pool->task[i][TASK_START], pool->task[i][TASK_END]);
        if (req->resources > 0 && peak + req->resources > capacity)
        {
            worker->needs_resources = 1;
            if (pool->phase == 2)
            {
                int placement;
                if (calendar_find_fit(calendar, pool->task[i][TASK_START], pool->task[i][TASK_DURATION],
                                      req->resources, capacity, &placement))
                {
                    int64_t shift = (int64_t)placement - pool->task[i][TASK_START];
                    if (shift_task(pool->task[i], shift)) { worker->moved = 1; record_shift(&worker->job_stats, shift, 1); }
                }
            }
        }
        if (!calendar_reserve(calendar, pool->task[i][TASK_START], pool->task[i][TASK_END], req->resources))
        { worker->calendar_error = 1; break; }
    }
    calendar_collect_stats(calendar, &worker->job_stats);
}

static void worker_main(void *argument)
{
    FederationWorker *worker = argument;
    WorkerPool *pool = worker->pool;
    worker->thread_id = gerry_thread_id();
    unsigned int observed_generation = 0;
    if (pool->external_executor)
    {
        gerry_mutex_lock(&pool->mutex);
        if (++pool->ready_workers == SCHEDULER_COUNT)
            gerry_condition_broadcast(&pool->work_done);
        gerry_mutex_unlock(&pool->mutex);
    }
    for (;;)
    {
        gerry_mutex_lock(&pool->mutex);
        while (!pool->stopping && pool->generation == observed_generation)
            if (!gerry_condition_wait(&pool->work_ready, &pool->mutex))
            {
                pool->os_error = 1;
                pool->stopping = 1;
                gerry_condition_broadcast(&pool->work_done);
                gerry_condition_broadcast(&pool->work_ready);
            }
        if (pool->stopping)
        {
            gerry_mutex_unlock(&pool->mutex);
            break;
        }
        observed_generation = pool->generation;
        int has_job = worker->members != 0;
        gerry_mutex_unlock(&pool->mutex);
        if (!has_job)
        {
            /* Idle slots must acknowledge the generation too. Otherwise an
               idle worker could read new ownership before the next dispatch. */
            gerry_mutex_lock(&pool->mutex);
            --pool->pending;
            if (pool->pending == 0)
                gerry_condition_broadcast(&pool->work_done);
            gerry_mutex_unlock(&pool->mutex);
            continue;
        }

        worker->start_tick = scheduler_clock_tick();
        uint64_t cycles_start = 0, cycles_end = 0;
        worker->cycles_available = pool->profiling && gerry_thread_cycles(&cycles_start);
        memset(&worker->job_stats, 0, sizeof(worker->job_stats));
        worker->moved = 0;
        worker->needs_resources = 0;
        worker->calendar_error = 0;
        int64_t temporal_start = pool->profiling ? scheduler_clock_tick() : 0;
        if (worker->external_run) worker->external_run(worker->external_context);
        for (int row = 0; !worker->external_run && pool->phase == 1 && row < worker->temporal_rows; ++row)
        {
            int r = worker->constraint_list[row];
            int target = pool->data.targets[r];
            int64_t shift;
            temporal_conflict(pool->task, pool->constraints[r], target, pool->data.references[r], &shift);
            ++worker->job_stats.temporal_checks;
            if (shift_task(pool->task[target], shift))
            {
                worker->moved = 1;
                record_shift(&worker->job_stats, shift, 0);
            }
        }
        int64_t temporal_end = pool->profiling ? scheduler_clock_tick() : 0;
        /* Resource comparisons visit only this bin/federation's task list.
           Power is the sole global exception and is checked after the barrier. */
        if (!worker->external_run) check_local_resources(worker);
        worker->end_tick = scheduler_clock_tick();
        worker->temporal_ticks = pool->profiling && pool->phase == 1 ? temporal_end - temporal_start : 0;
        worker->resource_ticks = pool->profiling ? worker->end_tick - temporal_end : 0;
        worker->other_ticks = worker->end_tick - worker->start_tick - worker->temporal_ticks - worker->resource_ticks;
        worker->cycles_available = worker->cycles_available && gerry_thread_cycles(&cycles_end);
        worker->cpu_cycles = worker->cycles_available ? cycles_end - cycles_start : 0;
        gerry_mutex_lock(&pool->mutex);
        --pool->pending;
        if (pool->pending == 0)
            gerry_condition_broadcast(&pool->work_done);
        gerry_mutex_unlock(&pool->mutex);
    }
    worker->thread_cpu_ms = gerry_thread_cpu_ms();
}

static int run_workers(WorkerPool *pool)
{
    int dispatched = 0;
    gerry_mutex_lock(&pool->mutex);
    for (int s = 0; s < SCHEDULER_COUNT; ++s)
        dispatched += pool->workers[s].members != 0;
    pool->pending = SCHEDULER_COUNT;
    ++pool->generation;
    gerry_condition_broadcast(&pool->work_ready);
    while (pool->pending && !pool->os_error)
        if (!gerry_condition_wait(&pool->work_done, &pool->mutex))
        {
            pool->os_error = 1;
            pool->stopping = 1;
            gerry_condition_broadcast(&pool->work_ready);
        }
    int failed = pool->os_error;
    for (int s = 0; !failed && s < 4; ++s)
        if (pool->workers[s].members && pool->workers[s].calendar_error) failed = 1;
    gerry_mutex_unlock(&pool->mutex);
    return failed ? -1 : dispatched;
}

static int repair_global_capacity_scan(WorkerPool *pool, SchedulerStats *stats)
{
    int moved = 0;
    /* No worker is modifying times here. The shared power ledger therefore
       describes one consistent schedule, rather than competing reservations. */
    for (int i = 0; i < pool->count; ++i)
    {
        int64_t started = pool->profiling ? scheduler_clock_tick() : 0;
        int64_t power = 0;
        for (int j = 0; j < pool->count; ++j)
            if (earlier_active(pool->task, i, j))
            {
                power += pool->global_power_watts[j];
                if (pool->profiling) ++pool->profile->power_active_hits;
            }
        if (pool->profiling)
        {
            pool->profile->power_demand_ms += scheduler_elapsed_ms(started, scheduler_clock_tick(), pool->frequency);
            ++pool->profile->power_queries;
            pool->profile->power_demand_comparisons += pool->count;
        }
        const TaskRequirements *req = &pool->data.requirements[i];
        ++stats->capacity_checks;
        int power_conflict = power + pool->global_power_watts[i] > POWER_CAPACITY;
        if (pool->profiling && power_conflict) ++pool->profile->power_conflicts;
        if (!power_conflict || req->power > POWER_CAPACITY)
            continue;
        int64_t next_end = INT64_MAX;
        started = pool->profiling ? scheduler_clock_tick() : 0;
        for (int j = 0; j < pool->count; ++j)
            if (earlier_active(pool->task, i, j) &&
                pool->global_power_watts[j] > 0 &&
                pool->task[j][TASK_END] < next_end)
                next_end = pool->task[j][TASK_END];
        if (pool->profiling)
        {
            pool->profile->power_search_ms += scheduler_elapsed_ms(started, scheduler_clock_tick(), pool->frequency);
            ++pool->profile->power_searches;
            pool->profile->power_search_comparisons += pool->count;
        }
        if (next_end != INT64_MAX)
        {
            started = pool->profiling ? scheduler_clock_tick() : 0;
            int64_t shift = next_end - pool->task[i][TASK_START];
            if (shift_task(pool->task[i], shift))
            {
                moved = 1;
                record_shift(stats, shift, 1);
                if (pool->profiling) ++pool->profile->power_shifts;
            }
            if (pool->profiling)
                pool->profile->power_commit_ms += scheduler_elapsed_ms(started, scheduler_clock_tick(), pool->frequency);
        }
    }
    return moved;
}

static int repair_global_capacity(WorkerPool *pool, SchedulerStats *stats)
{
    (void)repair_global_capacity_scan;
    ReservationCalendar *calendar = pool->power_calendar;
    calendar_reset(calendar);
    /* A power-induced move also validates the reservation in its own resource
       federation. This cannot read or consume an unrelated bin's capacity. */
    for (int s = 0; s < 4; ++s)
        if (pool->workers[s].members) calendar_reset(pool->workers[s].calendar);
    int moved = 0;
    for (int i = 0; i < pool->count; ++i)
    {
        int64_t started = pool->profiling ? scheduler_clock_tick() : 0;
        int64_t demand = pool->global_power_watts[i];
        FederationWorker *owner = &pool->workers[pool->owner[i]];
        ReservationCalendar *resources = owner->calendar;
        int64_t resource_limit = RESOURCE_CAPACITY * population(owner->members);
        int64_t resource_demand = pool->data.requirements[i].resources;
        int64_t peak = calendar_peak(calendar, pool->task[i][TASK_START], pool->task[i][TASK_END]);
        ++stats->capacity_checks;
        if (pool->profiling)
        {
            ++pool->profile->power_queries;
            pool->profile->power_demand_ms += scheduler_elapsed_ms(started, scheduler_clock_tick(), pool->frequency);
        }
        int resource_conflict = resource_demand > 0 &&
            calendar_peak(resources, pool->task[i][TASK_START], pool->task[i][TASK_END]) + resource_demand > resource_limit;
        int conflict = (demand > 0 && peak + demand > POWER_CAPACITY) || resource_conflict;
        if (conflict)
        {
            int placement = pool->task[i][TASK_START];
            started = pool->profiling ? scheduler_clock_tick() : 0;
            int fits = 0;
            for (;;)
            {
                int resource_start, power_start;
                if (!calendar_find_fit(resources, placement, pool->task[i][TASK_DURATION], resource_demand,
                                        resource_limit, &resource_start) ||
                    !calendar_find_fit(calendar, resource_start, pool->task[i][TASK_DURATION], demand,
                                        POWER_CAPACITY, &power_start)) break;
                if (resource_start == power_start) { placement = power_start; fits = 1; break; }
                placement = power_start;
            }
            if (pool->profiling)
            {
                ++pool->profile->power_conflicts;
                ++pool->profile->power_searches;
                pool->profile->power_search_ms += scheduler_elapsed_ms(started, scheduler_clock_tick(), pool->frequency);
            }
            if (fits)
            {
                int64_t shift = (int64_t)placement - pool->task[i][TASK_START];
                if (shift_task(pool->task[i], shift))
                { moved = 1; record_shift(stats, shift, 1); if (pool->profiling) ++pool->profile->power_shifts; }
            }
        }
        started = pool->profiling ? scheduler_clock_tick() : 0;
        if (!calendar_reserve(calendar, pool->task[i][TASK_START], pool->task[i][TASK_END], demand)) return -1;
        if (!calendar_reserve(resources, pool->task[i][TASK_START], pool->task[i][TASK_END], resource_demand)) return -1;
        if (pool->profiling)
            pool->profile->power_commit_ms += scheduler_elapsed_ms(started, scheduler_clock_tick(), pool->frequency);
    }
    int64_t previous_queries = stats->calendar_queries, previous_visits = stats->calendar_node_visits;
    calendar_collect_stats(calendar, stats);
    if (pool->profiling)
    {
        pool->profile->power_calendar_queries += stats->calendar_queries - previous_queries;
        pool->profile->power_calendar_node_visits += stats->calendar_node_visits - previous_visits;
    }
    for (int s = 0; s < 4; ++s)
        if (pool->workers[s].members) calendar_collect_stats(pool->workers[s].calendar, stats);
    return moved;
}

static void collect_round(WorkerPool *pool, SchedulerStats *stats, SchedulerThreadTrace *trace,
                           int round, int64_t frequency)
{
    /* Count actual half-open QPC intervals after all workers have finished.
       These are the same intervals written to CSV, with no artificial delays. */
    for (int s = 0; s < SCHEDULER_COUNT; ++s)
        if (pool->workers[s].members)
        {
            int overlap = 0;
            int64_t time = pool->workers[s].start_tick;
            for (int other = 0; other < SCHEDULER_COUNT; ++other)
                if (pool->workers[other].members && pool->workers[other].start_tick <= time &&
                    time < pool->workers[other].end_tick)
                    ++overlap;
            if (overlap > stats->peak_overlapping_worker_jobs)
                stats->peak_overlapping_worker_jobs = overlap;
        }
    for (int s = 0; s < SCHEDULER_COUNT; ++s)
    {
        FederationWorker *worker = &pool->workers[s];
        if (!worker->members)
            continue;
        const SchedulerStats *job = &worker->job_stats;
        SchedulerWorkerStats *total = &stats->workers[s];
        total->states_seen |= worker->members;
        ++total->jobs;
        total->tasks_visited += worker->tasks;
        total->temporal_checks += job->temporal_checks;
        total->temporal_shifts += job->temporal_shifts;
        total->capacity_proposals += worker->tasks;
        total->resource_comparisons += job->resource_comparisons;
        total->calendar_queries += job->calendar_queries;
        total->calendar_node_visits += job->calendar_node_visits;
        stats->resource_comparisons += job->resource_comparisons;
        stats->capacity_checks += job->capacity_checks;
        stats->capacity_shifts += job->capacity_shifts;
        stats->calendar_queries += job->calendar_queries;
        stats->calendar_node_visits += job->calendar_node_visits;
        stats->calendar_reservations += job->calendar_reservations;
        if (pool->phase == 1) ++stats->temporal_dispatches;
        else ++stats->resource_dispatches;
        stats->worker_capacity_proposals += worker->tasks;
        if (pool->profiling)
        {
            SchedulerPhaseProfile *profile = &stats->profile.phases[pool->phase - 1];
            ++profile->jobs;
            profile->all_four_state_jobs += worker->members == 15u;
            profile->resource_comparisons += job->resource_comparisons;
            profile->calendar_queries += job->calendar_queries;
            profile->calendar_node_visits += job->calendar_node_visits;
            profile->summed_temporal_ms += scheduler_elapsed_ms(0, worker->temporal_ticks, frequency);
            profile->summed_resource_ms += scheduler_elapsed_ms(0, worker->resource_ticks, frequency);
            profile->summed_other_ms += scheduler_elapsed_ms(0, worker->other_ticks, frequency);
            profile->cpu_cycles += worker->cpu_cycles;
        }
        total->job_wall_ms += (double)(worker->end_tick - worker->start_tick) * 1000.0 / (double)frequency;
        stats->temporal_checks += job->temporal_checks;
        stats->temporal_shifts += job->temporal_shifts;
        stats->total_absolute_shift += job->total_absolute_shift;
        if (job->largest_absolute_shift > stats->largest_absolute_shift)
            stats->largest_absolute_shift = job->largest_absolute_shift;
        if (trace)
        {
            if (trace->count < trace->capacity)
                trace->items[trace->count++] = (SchedulerDispatch){
                    round, pool->phase, worker->members, worker->thread_id, worker->tasks,
                    job->temporal_checks, job->temporal_shifts, worker->tasks, job->resource_comparisons,
                    worker->start_tick, worker->end_tick,
                    worker->temporal_ticks, worker->resource_ticks, worker->other_ticks,
                    worker->cpu_cycles, worker->cycles_available,
                    job->calendar_queries, job->calendar_node_visits, job->calendar_reservations};
            else
                ++trace->omitted;
        }
    }
}

static int dispatch_phase(WorkerPool *pool, SchedulerStats *stats, SchedulerThreadTrace *trace,
                           int round, int phase, int64_t frequency,
                           unsigned int previous[SCHEDULER_COUNT])
{
    unsigned int groups[SCHEDULER_COUNT];
    int64_t started = scheduler_clock_tick();
    assign_federations(pool, groups, phase);
    stats->timing.federation_grouping_ms += scheduler_elapsed_ms(started, scheduler_clock_tick(), frequency);
    int joined = 0, split = 0;
    for (int s = 0; s < SCHEDULER_COUNT; ++s)
    {
        joined |= (groups[s] & ~previous[s]) != 0;
        split |= (previous[s] & ~groups[s]) != 0;
    }
    stats->worker_federation_joins += joined;
    stats->worker_federation_splits += split;
    memcpy(previous, groups, sizeof(groups));
    started = scheduler_clock_tick();
    int dispatched = run_workers(pool);
    int64_t finished = scheduler_clock_tick();
    stats->timing.worker_rounds_ms += scheduler_elapsed_ms(started, finished, frequency);
    if (dispatched < 0) return -1;
    if (pool->profiling)
    {
        SchedulerPhaseProfile *profile = &stats->profile.phases[phase - 1];
        ++profile->batches;
        profile->single_worker_batches += dispatched == 1;
        profile->dispatch_ms += scheduler_elapsed_ms(started, finished, frequency);
        int64_t begin[4], end[4];
        int n = 0;
        for (int s = 0; s < 4; ++s)
            if (pool->workers[s].members)
            {
                begin[n] = pool->workers[s].start_tick;
                end[n++] = pool->workers[s].end_tick;
            }
        for (int i = 1; i < n; ++i)
            for (int j = i; j > 0 && begin[j] < begin[j - 1]; --j)
            {
                int64_t value = begin[j]; begin[j] = begin[j - 1]; begin[j - 1] = value;
                value = end[j]; end[j] = end[j - 1]; end[j - 1] = value;
            }
        int64_t union_ticks = 0, covered_end = begin[0], last = begin[0];
        for (int i = 0; i < n; ++i)
        {
            int64_t left = begin[i] > covered_end ? begin[i] : covered_end;
            if (end[i] > left) union_ticks += end[i] - left;
            if (end[i] > covered_end) covered_end = end[i];
            if (end[i] > last) last = end[i];
        }
        profile->before_first_job_ms += scheduler_elapsed_ms(started, begin[0], frequency);
        profile->job_coverage_ms += scheduler_elapsed_ms(0, union_ticks, frequency);
        profile->between_jobs_ms += scheduler_elapsed_ms(0, last - begin[0] - union_ticks, frequency);
        profile->after_last_job_ms += scheduler_elapsed_ms(last, finished, frequency);
    }
    if (dispatched > stats->peak_workers_dispatched) stats->peak_workers_dispatched = dispatched;
    collect_round(pool, stats, trace, round, frequency);
    int moved = 0;
    for (int s = 0; s < SCHEDULER_COUNT; ++s)
        if (pool->workers[s].members)
            moved |= pool->workers[s].moved;
    return moved;
}

static int initialize_worker_sync(WorkerPool *pool)
{
    if (!gerry_mutex_init(&pool->mutex))
        return 0;
    if (!gerry_condition_init(&pool->work_ready))
    {
        gerry_mutex_destroy(&pool->mutex);
        return 0;
    }
    if (!gerry_condition_init(&pool->work_done))
    {
        gerry_condition_destroy(&pool->work_ready);
        gerry_mutex_destroy(&pool->mutex);
        return 0;
    }
    return 1;
}

static void stop_workers(WorkerPool *pool, SchedulerStats *stats)
{
    gerry_mutex_lock(&pool->mutex);
    pool->stopping = 1;
    gerry_condition_broadcast(&pool->work_ready);
    gerry_mutex_unlock(&pool->mutex);
    for (int s = 0; s < SCHEDULER_COUNT; ++s)
        if (pool->workers[s].thread.started)
        {
            FederationWorker *worker = &pool->workers[s];
            gerry_thread_join(&worker->thread);
            stats->workers[s].thread_id = worker->thread_id;
            stats->workers[s].thread_cpu_ms = worker->thread_cpu_ms;
        }
    for (int s = 0; s < 4; ++s) calendar_destroy(pool->workers[s].calendar);
    calendar_destroy(pool->power_calendar);
    gerry_condition_destroy(&pool->work_done);
    gerry_condition_destroy(&pool->work_ready);
    gerry_mutex_destroy(&pool->mutex);
}

int64_t parallel_schedule(int task[][task_prototype], int count,
                          const int constraints[][CONSTRAINT_COLUMNS], int rows, SchedulerStats *stats,
                          SchedulerThreadTrace *trace)
{
    return parallel_schedule_profiled(task, count, constraints, rows, stats, trace, 0);
}

int64_t parallel_schedule_profiled(int task[][task_prototype], int count,
                                   const int constraints[][CONSTRAINT_COLUMNS], int rows, SchedulerStats *stats,
                                   SchedulerThreadTrace *trace, int detailed_profile)
{
    int64_t function_start = scheduler_clock_tick();
    int64_t clock_frequency = scheduler_clock_frequency();
    SchedulerStats local_stats;
    if (!stats)
        stats = &local_stats;
    memset(stats, 0, sizeof(*stats));
    stats->profile.enabled = detailed_profile != 0;
    if (trace)
    {
        trace->count = 0;
        trace->omitted = 0;
        trace->ticks_per_second = 0;
        trace->origin_tick = 0;
        if (trace->capacity && !trace->items)
            return -1;
    }
    WorkerPool *pool = calloc(1, sizeof(*pool));
    if (!pool)
        return -2;
    if (prepare_schedule(task, count, constraints, rows, &pool->data) < 0)
    {
        free(pool);
        return -1;
    }
    if (!count)
    {
        free(pool);
        stats->timing.validation_ms = scheduler_elapsed_ms(function_start, scheduler_clock_tick(), clock_frequency);
        stats->timing.total_ms = stats->timing.validation_ms;
        return 0;
    }
    pool->task = task;
    pool->count = count;
    pool->constraints = constraints;
    pool->rows = rows;
    pool->profiling = detailed_profile != 0;
    pool->frequency = clock_frequency;
    pool->profile = &stats->profile;
    pool->power_calendar = calendar_create();
    if (!pool->power_calendar) { free(pool); return -2; }
    for (int i = 0; i < count; ++i)
        pool->global_power_watts[i] = pool->data.requirements[i].power;
    if (trace)
    {
        trace->ticks_per_second = clock_frequency;
        trace->origin_tick = scheduler_clock_tick();
    }
    int64_t phase_start = scheduler_clock_tick();
    stats->timing.validation_ms = scheduler_elapsed_ms(function_start, phase_start, clock_frequency);
    if (!initialize_worker_sync(pool))
    {
        calendar_destroy(pool->power_calendar);
        free(pool);
        return -2;
    }
    for (int s = 0; s < SCHEDULER_COUNT; ++s)
    {
        FederationWorker *worker = &pool->workers[s];
        worker->pool = pool;
        worker->slot = s;
        worker->calendar = calendar_create();
        if (!worker->calendar) { stop_workers(pool, stats); free(pool); return -2; }
        if (!gerry_thread_start(&worker->thread, worker_main, worker))
        {
            stop_workers(pool, stats);
            free(pool);
            return -2;
        }
        ++stats->worker_threads_created;
    }
    stats->timing.worker_startup_ms = scheduler_elapsed_ms(phase_start, scheduler_clock_tick(), clock_frequency);

    unsigned int previous[SCHEDULER_COUNT];
    for (int s = 0; s < SCHEDULER_COUNT; ++s)
        previous[s] = 1u << s;
    int failed = 0;
    for (int pass = 0; pass < count; ++pass)
    {
        memcpy(pool->round_start, task, (size_t)count * sizeof(task[0]));
        ++stats->repair_passes;
        int moved = dispatch_phase(pool, stats, trace, pass + 1, 1, clock_frequency, previous);
        if (moved < 0)
        {
            failed = 1;
            break;
        }
        int needs_resources = 0;
        for (int s = 0; s < SCHEDULER_COUNT; ++s)
            if (pool->workers[s].members)
                needs_resources |= pool->workers[s].needs_resources;
        if (needs_resources)
        {
            int resource_moved = dispatch_phase(pool, stats, trace, pass + 1, 2, clock_frequency, previous);
            if (resource_moved < 0)
            {
                failed = 1;
                break;
            }
            moved |= resource_moved;
        }
        phase_start = scheduler_clock_tick();
        int power_moved = repair_global_capacity(pool, stats);
        if (power_moved < 0) { failed = 1; break; }
        moved |= power_moved;
        stats->timing.global_capacity_ms += scheduler_elapsed_ms(phase_start, scheduler_clock_tick(), clock_frequency);
        /* A full round that returns the identical schedule will repeat the
           same repairs forever. Stop even if intermediate shifts cancelled. */
        if (!moved || memcmp(pool->round_start, task, (size_t)count * sizeof(task[0])) == 0)
            break;
    }
    phase_start = scheduler_clock_tick();
    stop_workers(pool, stats);
    stats->timing.worker_shutdown_ms = scheduler_elapsed_ms(phase_start, scheduler_clock_tick(), clock_frequency);
    for (int s = 0; s < SCHEDULER_COUNT; ++s)
        stats->worker_threads_used += stats->workers[s].jobs > 0;
    int64_t score = -2;
    if (!failed)
    {
        phase_start = scheduler_clock_tick();
        score = score_federated_schedule(task, count, constraints, rows, &pool->data);
        stats->timing.scoring_ms = scheduler_elapsed_ms(phase_start, scheduler_clock_tick(), clock_frequency);
        phase_start = scheduler_clock_tick();
        plan_federations_profiled(task, count, &pool->data, stats,
                                  detailed_profile ? &stats->profile : NULL);
        stats->timing.federation_plan_ms = scheduler_elapsed_ms(phase_start, scheduler_clock_tick(), clock_frequency);
    }
    free(pool);
    SchedulerTimings *timing = &stats->timing;
    timing->total_ms = scheduler_elapsed_ms(function_start, scheduler_clock_tick(), clock_frequency);
    timing->bookkeeping_ms = timing->total_ms - timing->validation_ms - timing->worker_startup_ms -
        timing->federation_grouping_ms - timing->worker_rounds_ms - timing->global_capacity_ms -
        timing->scoring_ms - timing->federation_plan_ms - timing->worker_shutdown_ms;
    if (timing->bookkeeping_ms < 0) timing->bookkeeping_ms = 0;
    return score;
}

/* The reference engine uses the same persistent native worker loop/barriers.
   External jobs replace the old calendar-only job body, not the thread model. */
struct FederationExecutor { WorkerPool *pool; int parallel; };
FederationExecutor *federation_executor_create(int parallel)
{
    FederationExecutor *executor = calloc(1, sizeof(*executor));
    if (!executor) return NULL;
    executor->parallel = parallel;
    if (!parallel) return executor;
    WorkerPool *pool = calloc(1, sizeof(*pool));
    executor->pool = pool;
    if (!pool || !initialize_worker_sync(pool))
    { free(pool); free(executor); return NULL; }
    pool->phase = 3;
    pool->external_executor = 1;
    pool->frequency = scheduler_clock_frequency();
    for (int s = 0; s < 4; ++s)
    {
        pool->workers[s].pool = pool;
        pool->workers[s].slot = s;
        if (!gerry_thread_start(&pool->workers[s].thread, worker_main, &pool->workers[s]))
        { federation_executor_destroy(executor); return NULL; }
    }
    gerry_mutex_lock(&pool->mutex);
    while (pool->ready_workers < SCHEDULER_COUNT && !pool->os_error)
        if (!gerry_condition_wait(&pool->work_done, &pool->mutex))
            pool->os_error = 1;
    int failed = pool->os_error;
    gerry_mutex_unlock(&pool->mutex);
    if (failed)
    {
        federation_executor_destroy(executor);
        return NULL;
    }
    return executor;
}
int federation_executor_run(FederationExecutor *executor, FederationJob jobs[4])
{
    if (!executor->parallel)
    {
        for (int s = 0; s < 4; ++s) if (jobs[s].run) jobs[s].run(jobs[s].context);
        return 0;
    }
    if (!executor->pool)
        return -1;
    for (int s = 0; s < 4; ++s)
    {
        executor->pool->workers[s].members = jobs[s].run ? jobs[s].mask : 0;
        executor->pool->workers[s].external_run = jobs[s].run;
        executor->pool->workers[s].external_context = jobs[s].context;
    }
    if (run_workers(executor->pool) >= 0)
        return 0;

    /* Drain callbacks before the caller can free their schedule data. */
    SchedulerStats stats = {0};
    stop_workers(executor->pool, &stats);
    free(executor->pool);
    executor->pool = NULL;
    return -1;
}
void federation_executor_destroy(FederationExecutor *executor)
{
    if (!executor) return;
    if (executor->pool)
    {
        SchedulerStats stats = {0};
        stop_workers(executor->pool, &stats);
        free(executor->pool);
    }
    free(executor);
}
