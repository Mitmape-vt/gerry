#include <assert.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include "../schedule_gen.h"

static void prototype_example(void)
{
    int task[20][task_prototype];
    int constraints[50][CONSTRAINT_COLUMNS];
    int rows = 0;
    for (int i = 0; i < 20; ++i)
    {
        int initial[task_prototype] = {i + 1, 0, 5, 5};
        int window[CONSTRAINT_COLUMNS] = {TIME_WINDOW, i + 1, i * 10, i * 10 + 10, 100, -1};
        memcpy(task[i], initial, sizeof(initial));
        memcpy(constraints[rows++], window, sizeof(window));
    }
    for (int i = 2; i <= 20; ++i)
    {
        int relation[CONSTRAINT_COLUMNS] = {TASK_RELATION, i, i - 1, AFTER, 2, 100};
        memcpy(constraints[rows++], relation, sizeof(relation));
    }
    for (int i = 3; i <= 13; ++i)
    {
        int relation[CONSTRAINT_COLUMNS] = {TASK_RELATION, i, i - 2, AFTER, 15, 80};
        memcpy(constraints[rows++], relation, sizeof(relation));
    }
    assert(rows == 50);
    assert(constraints_processor(task, 20, constraints, rows) == 0);
    for (int i = 0; i < 20; ++i)
    {
        assert(task[i][TASK_START] == i * 10);
        assert(task[i][TASK_END] == i * 10 + 5);
    }
}

static void temporal_cases(void)
{
    int tasks[][task_prototype] = {{42, 20, 25, 5}, {77, 30, 35, 5}};
    int before[][CONSTRAINT_COLUMNS] = {{TASK_RELATION, 77, 42, BEFORE, 2, 100}};
    assert(constraints_processor(tasks, 2, before, 1) == 0);
    assert(tasks[1][TASK_START] == 13 && tasks[1][TASK_END] == 18);

    int too_long[][task_prototype] = {{1, 0, 15, 15}};
    int window[][CONSTRAINT_COLUMNS] = {{TIME_WINDOW, 1, 0, 10, 100, -1}};
    assert(constraints_processor(too_long, 1, window, 1) == 500);
    assert(too_long[0][TASK_END] == 15);

    int cycle[][task_prototype] = {{1, 0, 5, 5}, {2, 0, 5, 5}};
    int relations[][CONSTRAINT_COLUMNS] = {{TASK_RELATION, 1, 2, AFTER, 2, 100},
                          {TASK_RELATION, 2, 1, AFTER, 2, 100}};
    assert(constraints_processor(cycle, 2, relations, 2) > 0);
    assert(violation_score == getConflicts(cycle, 2, relations, 2));
}

static void power_and_resources(void)
{
    int task[][task_prototype] = {{1, 0, 10, 10}, {2, 0, 10, 10}};
    int power[][CONSTRAINT_COLUMNS] = {{POWER_USAGE, 1, 50, 0, 100, -1},
                      {POWER_USAGE, 2, 50, 0, 100, -1}};
    assert(getConflicts(task, 2, power, 2) == 2000);
    assert(constraints_processor(task, 2, power, 2) == 0);
    assert(task[1][TASK_START] == 10 && task[1][TASK_END] == 20);

    int excessive[][task_prototype] = {{1, 0, 5, 5}};
    int watts[][CONSTRAINT_COLUMNS] = {{POWER_USAGE, 1, 81, 0, 100, -1}};
    assert(constraints_processor(excessive, 1, watts, 1) == 100);

    int resource_tasks[][task_prototype] = {{1, 0, 10, 10}, {2, 0, 10, 10}};
    int resources[][CONSTRAINT_COLUMNS] = {{RESOURCE_USAGE, 1, 1500000000, 0, 100, -1},
                          {RESOURCE_USAGE, 2, 1500000000, 0, 100, -1}};
    assert(getConflicts(resource_tasks, 2, resources, 2) == INT64_C(60000000000));
    assert(constraints_processor(resource_tasks, 2, resources, 2) == 0);
    assert(resource_tasks[1][TASK_START] == 10);

    int fixed[][task_prototype] = {{1, 0, 10, 10}, {2, 0, 10, 10}};
    int fixed_constraints[][CONSTRAINT_COLUMNS] = {{TIME_WINDOW, 1, 0, 10, 100, -1},
                                  {TIME_WINDOW, 2, 0, 10, 100, -1},
                                  {POWER_USAGE, 1, 50, 0, 100, -1},
                                  {POWER_USAGE, 2, 50, 0, 100, -1}};
    assert(constraints_processor(fixed, 2, fixed_constraints, 4) > 0);
    assert(violation_score == getConflicts(fixed, 2, fixed_constraints, 4));
}

static void federation_and_defederation(void)
{
    FederationState state;
    int task[][task_prototype] = {{1, 0, 10, 10}, {2, 5, 15, 10}};
    int constraints[][CONSTRAINT_COLUMNS] = {{STATE_VARIABLE, 1, (1 << CAMERA) | (1 << RADIO), 0, 100, -1},
                            {STATE_VARIABLE, 2, (1 << RADIO) | (1 << HEATER), 0, 100, -1},
                            {RESOURCE_USAGE, 1, 100, 0, 100, -1},
                            {RESOURCE_USAGE, 2, 100, 0, 100, -1}};
    assert(federation_at_time(task, 2, constraints, 4, 0, &state) == 0);
    assert(state.members[CAMERA] == 3u && state.members[HEATER] == 4u);
    assert(federation_at_time(task, 2, constraints, 4, 5, &state) == 0);
    assert(state.members[CAMERA] == 7u && state.resources[CAMERA] == 200);
    assert(federation_at_time(task, 2, constraints, 4, 10, &state) == 0);
    assert(state.members[CAMERA] == 1u && state.members[RADIO] == 6u);
    assert(federation_at_time(task, 2, constraints, 4, 15, &state) == 0);
    for (int i = 0; i < SCHEDULER_COUNT; ++i)
        assert(state.members[i] == (1u << i));

    assert(print_federation_timeline(task, 2, constraints, 4, stdout) == 4);

    int resource_tasks[][task_prototype] = {{1, 0, 10, 10}, {2, 5, 20, 15}};
    int resources[][CONSTRAINT_COLUMNS] = {{RESOURCE_USAGE, 1, 700000000, 0, 100, -1},
                          {RESOURCE_USAGE, 2, 700000000, 0, 100, -1}};
    assert(federation_at_time(resource_tasks, 2, resources, 2, 0, &state) == 0);
    assert(state.members[CAMERA] == 3u);
    assert(federation_at_time(resource_tasks, 2, resources, 2, 5, &state) == 0);
    assert(state.members[CAMERA] == 7u);
    assert(federation_at_time(resource_tasks, 2, resources, 2, 10, &state) == 0);
    assert(state.members[CAMERA] == 3u && state.members[HEATER] == 4u);
    assert(federation_at_time(resource_tasks, 2, resources, 2, 20, &state) == 0);
    assert(state.members[CAMERA] == 1u && !state.capacity_exceeded);

    int large[][task_prototype] = {{1, 0, 10, 10}};
    int maximum[][CONSTRAINT_COLUMNS] = {{RESOURCE_USAGE, 1, INT_MAX, 0, 100, -1}};
    assert(federation_at_time(large, 1, maximum, 1, 0, &state) == 0);
    assert(state.members[CAMERA] == 15u && !state.capacity_exceeded);
}

static void generated_schedule(void)
{
    int task[MAX_TASKS][task_prototype] = {0};
    int original[MAX_TASKS][task_prototype];
    int constraints[MAX_CONSTRAINTS][CONSTRAINT_COLUMNS] = {0};
    srand(1);
    task_id = 1;
    int rows = generate_tasks_with_cross_rate(task, MAX_TASKS, constraints, 0);
    assert(rows == 4996);
    assert(getConflicts(task, MAX_TASKS, constraints, rows) >= 0);
    int previous_end[SCHEDULER_COUNT] = {0};
    for (int i = 0; i < MAX_TASKS; ++i)
    {
        assert(task[i][TASK_ID] == i + 1);
        assert(task[i][TASK_DURATION] >= 1 && task[i][TASK_DURATION] <= 100);
        int row = -1, state_row = -1;
        for (int r = 0; r < rows; ++r)
            if (constraints[r][1] == task[i][TASK_ID])
            {
                if (constraints[r][0] == TIME_WINDOW) row = r;
                if (constraints[r][0] == STATE_VARIABLE) state_row = r;
            }
        assert(row >= 0 && state_row >= 0);
        unsigned int mask = (unsigned int)constraints[state_row][2];
        int bin = 0;
        while (!(mask & (1u << bin))) ++bin;
        int gap = task[i][TASK_START] - previous_end[bin];
        assert(gap >= 20 && gap <= 30);
        previous_end[bin] = task[i][TASK_END];
        assert(task[i][TASK_START] - constraints[row][2] >= 10);
        assert(task[i][TASK_START] - constraints[row][2] <= 30);
        assert(constraints[row][3] - task[i][TASK_END] >= 10);
        assert(constraints[row][3] - task[i][TASK_END] <= 30);
        assert(constraints[row + 1][2] >= 1 && constraints[row + 1][2] <= 2147483647);
        assert(constraints[row + 2][2] >= 0 && constraints[row + 2][2] <= 50);
        assert(mask && !(mask & (mask - 1)) && mask < 16);
    }
    assert(constraints_processor(task, MAX_TASKS, constraints, rows) >= 0);
    assert(violation_score == getConflicts(task, MAX_TASKS, constraints, rows));
    memcpy(original, task, sizeof(task));
    break_schedule(task, MAX_TASKS);
    for (int i = 0; i < MAX_TASKS; ++i)
    {
        int change = task[i][TASK_END] - original[i][TASK_END];
        assert(i % 2 ? change >= 30 && change <= 38 : change == 0);
        assert(task[i][TASK_START] == original[i][TASK_START]);
        assert(task[i][TASK_END] - task[i][TASK_START] == task[i][TASK_DURATION]);
    }
    assert(getConflicts(task, MAX_TASKS, constraints, rows) > 0);
    assert(generate_tasks(task, MAX_TASKS + 1, constraints) == -1);
    task_id = UINT16_MAX;
    assert(generate_tasks(task, 2, constraints) == -1);
    assert(generate_tasks(task, 1, constraints) == 4);
    assert(task[0][TASK_ID] == UINT16_MAX && New_task_id() == -1);
}

static void invalid_and_extreme_input(void)
{
    int task[][task_prototype] = {{1, 0, 5, 5}};
    int bad[][CONSTRAINT_COLUMNS] = {{TASK_RELATION, 1, 99, AFTER, 2, 100}};
    assert(constraints_processor(task, 1, bad, 1) == -1);
    assert(task[0][TASK_START] == 0);
    assert(getConflicts(NULL, 0, NULL, 0) == 0);
    assert(getConflicts(task, MAX_TASKS + 1, NULL, 0) == -1);
    int mask[][CONSTRAINT_COLUMNS] = {{STATE_VARIABLE, 1, 16, 0, 100, -1}};
    assert(getConflicts(task, 1, mask, 1) == -1);

    int extreme[][task_prototype] = {{1, INT_MIN, INT_MIN + 5, 5}};
    int windows[][CONSTRAINT_COLUMNS] = {{TIME_WINDOW, 1, INT_MAX - 5, INT_MAX, INT_MAX, -1},
                        {TIME_WINDOW, 1, INT_MAX - 5, INT_MAX, INT_MAX, -1}};
    assert(getConflicts(extreme, 1, windows, 2) == INT64_MAX);
    assert(constraints_processor(extreme, 1, windows, 2) == 0);
    assert(extreme[0][TASK_END] == INT_MAX);
}

static void sequential_baseline(void)
{
    int input[][task_prototype] = {{1, 0, 10, 10}, {2, 0, 10, 10}};
    int baseline[2][task_prototype];
    int federated[2][task_prototype];
    int resources[][CONSTRAINT_COLUMNS] = {{RESOURCE_USAGE, 1, 500000000, 0, 100, -1},
                          {RESOURCE_USAGE, 2, 500000000, 0, 100, -1}};
    SchedulerStats stats;
    memcpy(baseline, input, sizeof(input));
    memcpy(federated, input, sizeof(input));
    assert(sequential_score(input, 2, resources, 2, RESOURCE_CAPACITY) == INT64_C(40000000000));
    assert(sequential_schedule(baseline, 2, resources, 2, RESOURCE_CAPACITY, &stats) == 0);
    assert(baseline[1][TASK_START] == 10 && baseline[1][TASK_END] == 20);
    assert(stats.capacity_shifts == 1 && stats.federation_snapshots == 0);
    assert(stats.federation_join_events == 0 && stats.federation_split_events == 0);
    assert(constraints_processor(federated, 2, resources, 2) == 0);
    assert(federated[1][TASK_START] == 0);

    memcpy(baseline, input, sizeof(input));
    assert(sequential_schedule(baseline, 2, resources, 2,
                                RESOURCE_CAPACITY * SCHEDULER_COUNT, &stats) == 0);
    assert(memcmp(baseline, federated, sizeof(baseline)) == 0);

    int multi_state[][task_prototype] = {{9, 0, 10, 10}};
    int constraints[][CONSTRAINT_COLUMNS] = {{STATE_VARIABLE, 9, 15, 0, 100, -1},
                            {RESOURCE_USAGE, 9, 700000000, 0, 100, -1}};
    assert(sequential_schedule(multi_state, 1, constraints, 2,
                                RESOURCE_CAPACITY, &stats) == INT64_C(10000000000));
    assert(multi_state[0][TASK_END] == 10 && stats.federation_snapshots == 0);
    assert(sequential_schedule(multi_state, 1, constraints, 2, 0, &stats) == -1);
    assert(stats.repair_passes == 0);
    assert(sequential_score(NULL, 0, NULL, 0, RESOURCE_CAPACITY) == 0);
}

int main(void)
{
    prototype_example();
    temporal_cases();
    power_and_resources();
    federation_and_defederation();
    generated_schedule();
    invalid_and_extreme_input();
    sequential_baseline();
    puts("All sequential GERRY tests passed.");
    return 0;
}
