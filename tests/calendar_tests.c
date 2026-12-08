#include <assert.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include "../scheduler_internal.h"

static void reservation_math(void)
{
    ReservationCalendar *calendar = calendar_create();
    assert(calendar);
    assert(calendar_reserve(calendar, 10, 20, 50));
    assert(calendar_peak(calendar, 0, 30) == 50);
    assert(calendar_peak(calendar, 0, 10) == 0 && calendar_peak(calendar, 20, 30) == 0);
    int start;
    assert(calendar_find_fit(calendar, 0, 30, 40, 80, &start) && start == 20);
    assert(calendar_find_fit(calendar, 0, 10, 40, 80, &start) && start == 0);
    assert(calendar_find_fit(calendar, 10, 10, 30, 80, &start) && start == 10);
    assert(calendar_reserve(calendar, 10, 20, -50));
    assert(calendar_peak(calendar, INT_MIN, INT_MAX) == 0);
    assert(calendar_reserve(calendar, INT_MIN, INT_MIN + 5, 50));
    assert(calendar_find_fit(calendar, INT_MIN, 5, 40, 80, &start) && start == INT_MIN + 5);
    calendar_reset(calendar);
    assert(calendar_reserve(calendar, INT_MAX - 10, INT_MAX, 80));
    assert(!calendar_find_fit(calendar, INT_MAX - 10, 10, 1, 80, &start));
    assert(!calendar_find_fit(calendar, 0, 10, 81, 80, &start));
    calendar_destroy(calendar);

    for (int repeat = 0; repeat < 80; ++repeat)
    {
        calendar = calendar_create();
        int64_t reference[240] = {0};
        for (int i = 0; i < 70; ++i)
        {
            int s = rand() % 80 - 40, duration = rand() % 10 + 1, demand = rand() % 31;
            assert(calendar_reserve(calendar, s, s + duration, demand));
            for (int t = s; t < s + duration; ++t) reference[t + 80] += demand;
        }
        for (int query = 0; query < 200; ++query)
        {
            int s = rand() % 110 - 55, duration = rand() % 20 + 1, demand = rand() % 81;
            int64_t peak = 0;
            for (int t = s; t < s + duration; ++t)
                if (reference[t + 80] > peak) peak = reference[t + 80];
            assert(calendar_peak(calendar, s, s + duration) == peak);
            int expected = s;
            for (;; ++expected)
            {
                int fits = 1;
                for (int t = expected; t < expected + duration; ++t)
                    if (reference[t + 80] + demand > 80 && demand > 0) fits = 0;
                if (fits) break;
            }
            assert(calendar_find_fit(calendar, s, duration, demand, 80, &start) && start == expected);
        }
        assert(!calendar_failed(calendar));
        calendar_destroy(calendar);
    }
}

static void event_and_score_oracles(void)
{
    for (int repeat = 0; repeat < 50; ++repeat)
    {
        int tasks[24][task_prototype], constraints[96][CONSTRAINT_COLUMNS];
        int rows = 0;
        for (int i = 0; i < 24; ++i)
        {
            int s = rand() % 41 - 20, duration = rand() % 10 + 1;
            int task[task_prototype] = {i * 3 + 10, s, s + duration, duration};
            memcpy(tasks[i], task, sizeof(task));
            int mask = 1 << (i % 4);
            int state[CONSTRAINT_COLUMNS] = {STATE_VARIABLE, task[0], mask, 0, 100, -1, mask};
            int resource[CONSTRAINT_COLUMNS] = {RESOURCE_USAGE, task[0], (rand() % 21) * 100000000, 0, rand() % 100, -1, mask};
            int power[CONSTRAINT_COLUMNS] = {POWER_USAGE, task[0], rand() % 51, 0, rand() % 100, -1, mask};
            int window[CONSTRAINT_COLUMNS] = {TIME_WINDOW, task[0], -10, 10, 100, -1, mask};
            memcpy(constraints[rows++], state, sizeof(state));
            memcpy(constraints[rows++], resource, sizeof(resource));
            memcpy(constraints[rows++], power, sizeof(power));
            memcpy(constraints[rows++], window, sizeof(window));
        }
        ScheduleData data;
        assert(prepare_schedule(tasks, 24, constraints, rows, &data) == 0);
        assert(score_schedule(tasks, 24, constraints, rows, &data, RESOURCE_CAPACITY) ==
               score_schedule_scan(tasks, 24, constraints, rows, &data, RESOURCE_CAPACITY));
        assert(score_federated_schedule(tasks, 24, constraints, rows, &data) ==
               score_federated_schedule_scan(tasks, 24, constraints, rows, &data));
        FederationEvent events[48];
        FederationSweep sweep = {0};
        federation_sort_events(tasks, 24, events);
        int e = 0;
        for (int time = -25; time < 40; ++time)
        {
            while (e < 48 && events[e].time <= time) federation_apply_event(&sweep, &data, events[e++]);
            FederationState actual, expected;
            federation_sweep_state(&sweep, &actual);
            compute_federation_scan(tasks, 24, &data, time, &expected);
            assert(memcmp(&actual, &expected, sizeof(actual)) == 0);
        }
        SchedulerStats actual = {0}, expected = {0};
        plan_federations(tasks, 24, &data, &actual);
        plan_federations_profiled_scan(tasks, 24, &data, &expected, NULL);
        assert(actual.federation_snapshots == expected.federation_snapshots);
        assert(actual.federation_join_events == expected.federation_join_events);
        assert(actual.federation_split_events == expected.federation_split_events);
    }
}

static void declared_masks(void)
{
    int tasks[][task_prototype] = {{1, 0, 5, 5}, {2, 0, 5, 5}};
    int constraints[][CONSTRAINT_COLUMNS] = {{STATE_VARIABLE, 1, 1, 0, 100, -1, 1},
        {STATE_VARIABLE, 2, 2, 0, 100, -1, 2}, {TASK_RELATION, 2, 1, AFTER, 2, 100, 3}};
    ScheduleData data;
    assert(prepare_schedule(tasks, 2, constraints, 3, &data) == 0 && data.temporal_groups[0] == 3);
    constraints[2][REQUIRED_STATE_MASK] = 2;
    assert(prepare_schedule(tasks, 2, constraints, 3, &data) == -1);
    constraints[2][REQUIRED_STATE_MASK] = 16;
    assert(prepare_schedule(tasks, 2, constraints, 3, &data) == -1);
    constraints[2][REQUIRED_STATE_MASK] = 0;
    assert(prepare_schedule(tasks, 2, constraints, 3, &data) == 0 && data.required_masks[2] == 3);
    int resource[][CONSTRAINT_COLUMNS] = {{STATE_VARIABLE, 1, 1, 0, 100, -1, 1},
        {RESOURCE_USAGE, 1, 100, 0, 100, -1, 3}};
    assert(prepare_schedule(tasks, 1, resource, 2, &data) == 0);
    assert(data.temporal_groups[0] == 1 && data.resource_groups[0] == 3);
    SchedulerStats stats;
    assert(parallel_schedule(tasks, 1, resource, 2, &stats, NULL) == 0 && stats.resource_dispatches == 1);
}

int main(void)
{
    srand(123);
    reservation_math();
    event_and_score_oracles();
    declared_masks();
    puts("Calendar, full-interval fit, event sweep, weighted score, and mask checks passed.");
    return 0;
}
