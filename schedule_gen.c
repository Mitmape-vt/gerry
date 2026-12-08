

// Schedule generator creates a schedule automatically () 



/* Creating tasks automatically */
#include <stdlib.h> // I am using this for rand() function prototype: 
#include "schedule_gen.h"
#include <limits.h>
#include <string.h>
/*
int x = rand() % 10;       // 0 to 9
int y = rand() % 10 + 1;   // 1 to 10
int x = min + rand() % (max - min + 1);
*/

uint16_t task_id = 1; // Up to ~65,500 tasks total over its lifetime ( total number of tasks for a mission)
int task_deadline = -1;
int task_release_time = -1;
int task_duration = -1;
int task_start_time = 0;
int task_end_time = 0;
int random_offset = 0;// int task_prototype = 4;   Already defined in the header

/*
A task is made with a random release time and deadline?, let's have it work properly at first.
So let's actually make the duration of the task first and then add padding to both sides.

Prototype: 
Random duration of a task from 1 to 100. 
Random Starting time kindof: 
Previous end_time + random_offset 
End_time = start_time + duration



*/


static int random_between(int minimum, int maximum)
{
    /* Multiple draws cover the full resource range even when RAND_MAX is 32767. */
    uint64_t value = (uint64_t)rand();
    value = value * ((uint64_t)RAND_MAX + 1) + (uint64_t)rand();
    value = value * ((uint64_t)RAND_MAX + 1) + (uint64_t)rand();
    return minimum + (int)(value % ((uint64_t)maximum - minimum + 1));
}

static void add_constraint(int constraints[][CONSTRAINT_COLUMNS], int *count, int type, int id,
                           int first, int second, int third, int fourth, unsigned int required_mask)
{
    int row[CONSTRAINT_COLUMNS] = {type, id, first, second, third, fourth, (int)required_mask};
    memcpy(constraints[(*count)++], row, sizeof(row));
}

int generate_tasks(int task[1000][task_prototype], int number_of_tasks, int constraints[][CONSTRAINT_COLUMNS])
{
    return generate_tasks_with_cross_rate(task, number_of_tasks, constraints, DEFAULT_CROSS_STATE_PERMILLE);
}

int generate_tasks_with_cross_rate(int task[1000][task_prototype], int number_of_tasks,
                                   int constraints[][CONSTRAINT_COLUMNS], unsigned int cross_state_permille)
{
    int count = 0;
    int previous[SCHEDULER_COUNT] = {-1, -1, -1, -1};
    int bin_end[SCHEDULER_COUNT] = {0};
    unsigned int states[MAX_TASKS];
    if (!task || !constraints || number_of_tasks < 0 || number_of_tasks > MAX_TASKS || cross_state_permille > 1000)
        return -1;
    if (number_of_tasks > 0 &&
        (task_id == 0 || (unsigned int)number_of_tasks > UINT16_MAX - (unsigned int)task_id + 1))
        return -1;

    task_start_time = 0;
    task_end_time = 0;
    for (int i = 0; i < number_of_tasks; ++i)
    {
        unsigned int mask = state_variable();
        int bin = 0;
        while (!(mask & (1u << bin))) ++bin;
        states[i] = mask;
        int cross_reference = -1;
        if (cross_state_permille && random_between(0, 999) < (int)cross_state_permille)
        {
            int candidates[SCHEDULER_COUNT], candidates_count = 0;
            for (int s = 0; s < SCHEDULER_COUNT; ++s)
                if (s != bin && previous[s] >= 0)
                    candidates[candidates_count++] = previous[s];
            if (candidates_count)
                cross_reference = candidates[random_between(0, candidates_count - 1)];
        }
        /* The previous end belongs to this bin, never the previous array row.
           Cross-state timing is an explicit additional relation, not a chain
           accidentally connecting the four streams. */
        task_end_time = bin_end[bin];
        task[i][TASK_ID] = New_task_id();
        task[i][TASK_DURATION] = duration();
        task[i][TASK_START] = start_time();
        if (cross_reference >= 0 && task_start_time < task[cross_reference][TASK_END] + 2)
            task[i][TASK_START] = task_start_time = task[cross_reference][TASK_END] + 2;
        task[i][TASK_END] = end_time();

        // Generates constraints for each task
        add_constraint(constraints, &count, TIME_WINDOW, task[i][TASK_ID],
                       release_time(), deadline(), 100, -1, mask);
        add_constraint(constraints, &count, RESOURCE_USAGE, task[i][TASK_ID],
                       resource_allocation(), 0, 100, -1, mask);
        add_constraint(constraints, &count, POWER_USAGE, task[i][TASK_ID],
                       power_allocation(), 0, 100, -1, mask);
        add_constraint(constraints, &count, STATE_VARIABLE, task[i][TASK_ID],
                       (int)mask, 0, 100, -1, mask);
        if (previous[bin] >= 0)
            add_constraint(constraints, &count, TASK_RELATION, task[i][TASK_ID],
                           task[previous[bin]][TASK_ID], AFTER, 2, 100, mask);
        if (cross_reference >= 0)
            add_constraint(constraints, &count, TASK_RELATION, task[i][TASK_ID],
                           task[cross_reference][TASK_ID], AFTER, 2, 100, mask | states[cross_reference]);
        previous[bin] = i;
        bin_end[bin] = task_end_time;
    }
    /* Stable bin partitions preserve constraint order inside each scheduler.
       Explicit cross-state references occupy a separate final partition. */
    int (*sorted)[CONSTRAINT_COLUMNS] = count ? malloc((size_t)count * sizeof(*sorted)) : NULL;
    if (count && !sorted) return -1;
    int output = 0;
    for (int partition = 0; partition <= SCHEDULER_COUNT; ++partition)
        for (int r = 0; r < count; ++r)
        {
            int index = constraints[r][1] - task[0][TASK_ID];
            int bin = 0;
            while (!(states[index] & (1u << bin))) ++bin;
            if (constraints[r][0] == TASK_RELATION &&
                states[index] != states[constraints[r][2] - task[0][TASK_ID]])
                bin = SCHEDULER_COUNT;
            if (bin == partition)
                memcpy(sorted[output++], constraints[r], sizeof(sorted[0]));
        }
    if (count) memcpy(constraints, sorted, (size_t)count * sizeof(*sorted));
    free(sorted);
    return count;
}

        
int New_task_id(void)
{
    if (task_id == 0)
        return -1;
    return task_id++;  /* The ++ after the task_id basically returns the value before the update and then 
    adds 1 to task_id before the next iteration*/
}

int duration(void)
{
    task_duration = rand() % 100 + 1;
    return task_duration;
}

int start_time(void)
{
    random_offset = 20 + rand() % (30 - 20 + 1); // 20 is minimum and 30 is maximum
    task_start_time = random_offset + task_end_time;
    return task_start_time;
}

int end_time(void)
{
    task_end_time = task_start_time + task_duration;
    return task_end_time;
}

/*
An automated constraint generator: 
Each task uses 1 state variable at a minimum. Let's first try allocation with a single state variable for now. (count this a 
state variable )
Each task has a start_time which is within 40 before the active 
*/


/*
A function to make the schedule break:

randomly add between 30 and 38 to the end of every other task.
*/

/* A function that creates a random release time that is between 
10 and 30 units prior to the start_time
of the associated task*/

/* A function that creates a random end time that is between 
10 and 30 units after the end_time*/ 

/* A function that randomly allocates resources between 1 and 2147483647 (2^32 without the sign)
to a task as a new constraint, however, resource allocation of below 600,000,000 occurs 
95% of the time.*/ 

/* A function that randomly allocates power to a task between 0 watts and 50 watts */


/* A function that randomly generates a state variable that will be used by each task from 
one of the four state variables: either Camera, Radio, Heater, Thruster*/

int release_time(void)
{
    task_release_time = task_start_time - random_between(10, 30);
    return task_release_time;
}

int deadline(void)
{
    task_deadline = task_end_time + random_between(10, 30);
    return task_deadline;
}

int resource_allocation(void)
{
    /* 2147483647 is 2^31 - 1; keep this range independent of native int width. */
    if (rand() % 100 < 95)
        return random_between(1, 599999999);
    return random_between(600000000, 2147483647);
}

int power_allocation(void)
{
    return random_between(0, 50);
}

unsigned int state_variable(void)
{
    return 1u << (rand() % SCHEDULER_COUNT);
}

void break_schedule(int task[][task_prototype], int number_of_tasks)
{
    if (!task || number_of_tasks < 0 || number_of_tasks > MAX_TASKS)
        return;
    for (int i = 1; i < number_of_tasks; i += 2)
    {
        int overrun = random_between(30, 38);
        if (task[i][TASK_END] <= INT_MAX - overrun &&
            task[i][TASK_DURATION] <= INT_MAX - overrun)
        {
            task[i][TASK_END] += overrun;
            task[i][TASK_DURATION] += overrun;
        }
    }
}

