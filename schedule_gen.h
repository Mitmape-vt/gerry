#ifndef TASKS_H
#define TASKS_H

#include <stdint.h>
#include <stdio.h>
#define task_prototype 4
#define CONSTRAINT_COLUMNS 7
#define REQUIRED_STATE_MASK 6

#define MAX_TASKS 1000
#define MAX_CONSTRAINTS 6000
#define DEFAULT_CROSS_STATE_PERMILLE 1
#define SCHEDULER_COUNT 4
#define RESOURCE_CAPACITY INT64_C(600000000)
#define POWER_CAPACITY 80

enum ConstraintType {
    TIME_WINDOW = 0, TASK_RELATION = 1, RESOURCE_USAGE = 2,
    POWER_USAGE = 3, STATE_VARIABLE = 4
};
enum Relation { BEFORE = 0, AFTER = 1 };
enum StateVariable { CAMERA = 0, RADIO = 1, HEATER = 2, THRUSTER = 3 };
enum TaskColumn { TASK_ID = 0, TASK_START = 1, TASK_END = 2, TASK_DURATION = 3 };

/* Task rows: {id, start, end, duration}; IDs are positive and unique.
   Constraint rows:
   {TIME_WINDOW, id, release, deadline, score, -1}
   {TASK_RELATION, id, reference_id, BEFORE/AFTER, offset, score}
   {RESOURCE_USAGE, id, resources, 0, score, -1}
   {POWER_USAGE, id, watts, 0, score, -1}
   {STATE_VARIABLE, id, state_bitmask, 0, score, -1}
   A mask can contain several states, e.g. (1u << CAMERA) | (1u << RADIO).
   Use at most one resource and one power row per task. Missing rows mean zero
   usage; tasks without a state row use Camera for prototype compatibility. */
/* Column 7 is required_state_mask: mandatory state owners for this constraint.
   Generated rows always declare it. Zero infers it for old six-value fixtures.
   Resource donors beyond this mask are selected dynamically for the interval. */
typedef struct FederationState {
    /* Each scheduler's mask identifies all members of its current federation. */
    unsigned int members[SCHEDULER_COUNT];
    int64_t resources[SCHEDULER_COUNT];
    int64_t power_watts;
    int active_tasks;
    int capacity_exceeded;
} FederationState;

extern int64_t violation_score;

/* Counters describe actual solver work, independently of report generation. */
typedef struct SchedulerWorkerStats {
    uint64_t thread_id;
    unsigned int states_seen;
    int64_t jobs;
    int64_t tasks_visited;
    int64_t temporal_checks;
    int64_t temporal_shifts;
    int64_t capacity_proposals;
    int64_t resource_comparisons;
    int64_t calendar_queries;
    int64_t calendar_node_visits;
    double job_wall_ms;
    double thread_cpu_ms;
} SchedulerWorkerStats;

typedef struct SchedulerTimings {
    double validation_ms;
    double worker_startup_ms;
    double federation_grouping_ms;
    double temporal_repair_ms;
    double worker_rounds_ms;
    double global_capacity_ms;
    double scoring_ms;
    double federation_plan_ms;
    double worker_shutdown_ms;
    double bookkeeping_ms;
    double total_ms;
} SchedulerTimings;

/* Nested measurements: only top-level SchedulerTimings sum to solver elapsed
   time. Worker sums can overlap; batch job coverage uses the union of intervals. */
typedef struct SchedulerPhaseProfile {
    int64_t batches;
    int64_t jobs;
    int64_t single_worker_batches;
    int64_t all_four_state_jobs;
    int64_t resource_comparisons;
    int64_t calendar_queries;
    int64_t calendar_node_visits;
    double group_build_ms;
    double index_lists_ms;
    double dispatch_ms;
    double before_first_job_ms;
    double job_coverage_ms;
    double between_jobs_ms;
    double after_last_job_ms;
    double summed_temporal_ms;
    double summed_resource_ms;
    double summed_other_ms;
    uint64_t cpu_cycles;
} SchedulerPhaseProfile;

typedef struct SchedulerDetailedProfile {
    int enabled;
    SchedulerPhaseProfile phases[2];
    double power_demand_ms;
    double power_search_ms;
    double power_commit_ms;
    int64_t power_queries;
    int64_t power_demand_comparisons;
    int64_t power_active_hits;
    int64_t power_conflicts;
    int64_t power_searches;
    int64_t power_search_comparisons;
    int64_t power_shifts;
    int64_t power_calendar_queries;
    int64_t power_calendar_node_visits;
    double timeline_sort_ms;
    double timeline_compute_ms;
    int64_t timeline_active_checks;
    int64_t timeline_resource_scan_calls;
    int64_t timeline_resource_task_checks;
} SchedulerDetailedProfile;

typedef struct SchedulerStats {
    int repair_passes;
    int64_t temporal_checks;
    int64_t capacity_checks;
    int64_t temporal_shifts;
    int64_t capacity_shifts;
    int64_t total_absolute_shift;
    int64_t largest_absolute_shift;
    int64_t federation_snapshots;
    int64_t federation_join_events;
    int64_t federation_split_events;
    int worker_threads_created;
    int worker_threads_used;
    int peak_workers_dispatched;
    int peak_overlapping_worker_jobs;
    int64_t worker_capacity_proposals;
    int64_t resource_comparisons;
    int64_t temporal_dispatches;
    int64_t resource_dispatches;
    int64_t calendar_queries;
    int64_t calendar_node_visits;
    int64_t calendar_reservations;
    int64_t worker_federation_joins;
    int64_t worker_federation_splits;
    SchedulerWorkerStats workers[SCHEDULER_COUNT];
    SchedulerTimings timing;
    SchedulerDetailedProfile profile;
} SchedulerStats;

/* Worker ownership is fixed within each temporal/resource phase and changes
   only after every worker has finished. This trace records OS dispatches,
   independently of the final schedule's simulated federation timeline. */
typedef struct SchedulerDispatch {
    int round;
    int phase; /* 1: temporal/local-bin checks; 2: requested resource federation. */
    unsigned int states;
    uint64_t thread_id;
    int tasks;
    int64_t temporal_checks;
    int64_t temporal_shifts;
    int64_t capacity_proposals;
    int64_t resource_comparisons;
    int64_t start_tick;
    int64_t end_tick;
    int64_t temporal_ticks;
    int64_t resource_ticks;
    int64_t other_ticks;
    uint64_t cpu_cycles;
    int cpu_cycles_available;
    int64_t calendar_queries;
    int64_t calendar_node_visits;
    int64_t calendar_reservations;
} SchedulerDispatch;

typedef struct SchedulerThreadTrace {
    SchedulerDispatch *items;
    size_t capacity;
    size_t count;
    size_t omitted;
    int64_t ticks_per_second;
    int64_t origin_tick;
} SchedulerThreadTrace;

// #define MAX_TASKS 1000

extern uint16_t task_id;
extern int task_deadline;
extern int task_release_time;
extern int task_duration;
// extern int task_prototype; Already dfined
extern int task_start_time;
extern int task_end_time;

int New_task_id(void);
/* Returns the initialized constraint count, or -1 on invalid input/exhausted IDs. */
int generate_tasks(int task[1000][task_prototype], int number_of_tasks, int constraints[][CONSTRAINT_COLUMNS]);
/* Four independent timing streams; same-bin relations plus optional rare
   cross-state relations. 1 permille = a 0.1% cross-check probability per task.
   Output rows are partitioned by bin, with cross-state relations at the end.
   Caller supplies MAX_CONSTRAINTS rows (up to six constraints per task). */
int generate_tasks_with_cross_rate(int task[1000][task_prototype], int number_of_tasks,
                                   int constraints[][CONSTRAINT_COLUMNS], unsigned int cross_state_permille);
int duration(void);
int start_time(void);
int end_time(void);
int release_time(void);
int deadline(void);
int resource_allocation(void);
int power_allocation(void);
unsigned int state_variable(void);
void break_schedule(int task[][task_prototype], int number_of_tasks);

/* Bounded sequential repair, followed by a read-only final score. A positive
   result means conflicts remain; -1 means invalid input. All shifts preserve
   the task's actual duration, including an overrun introduced by break_schedule. */
/* The public constraints_processor entry points now use native parallel workers;
   sequential_schedule is the explicitly separate single-threaded baseline. */
int64_t constraints_processor(int task[][task_prototype], int number_of_tasks,
                            const int constraints[][CONSTRAINT_COLUMNS], int number_of_constraints);
int64_t constraints_processor_with_stats(int task[][task_prototype], int number_of_tasks,
                                        const int constraints[][CONSTRAINT_COLUMNS], int number_of_constraints,
                                        SchedulerStats *stats);
/* Native worker threads, one active worker per federation per repair round.
   -1 means invalid input; -2 means worker/OS setup failure. No serial fallback.
   Global power repair and final scoring run on the calling thread. Resources
   are checked only on a worker's bin/federation list; temporal cross-state
   checks and capacity-request federation jobs are separate barrier phases. */
int64_t parallel_schedule(int task[][task_prototype], int count,
                          const int constraints[][CONSTRAINT_COLUMNS], int rows, SchedulerStats *stats,
                          SchedulerThreadTrace *trace);
/* Opt-in timers/counters perturb execution slightly; scheduling is unchanged. */
int64_t parallel_schedule_profiled(int task[][task_prototype], int count,
                                   const int constraints[][CONSTRAINT_COLUMNS], int rows, SchedulerStats *stats,
                                   SchedulerThreadTrace *trace, int detailed_profile);
/* Independent monolithic baseline. Default CLI capacity matches the four
   federated schedulers; a smaller fixed pool is an explicitly different budget. */
int64_t sequential_schedule(int task[][task_prototype], int count,
                            const int constraints[][CONSTRAINT_COLUMNS], int rows,
                            int64_t resource_capacity, SchedulerStats *stats);
int64_t sequential_score(const int task[][task_prototype], int count,
                         const int constraints[][CONSTRAINT_COLUMNS], int rows, int64_t resource_capacity);
/* Read-only temporal and capacity conflict score, with the same input checks. */
int64_t getConflicts(const int task[][task_prototype], int number_of_tasks,
                    const int constraints[][CONSTRAINT_COLUMNS], int number_of_constraints);
int federation_at_time(const int task[][task_prototype], int number_of_tasks,
                       const int constraints[][CONSTRAINT_COLUMNS], int number_of_constraints,
                       int time, FederationState *state);
int print_federation_timeline(const int task[][task_prototype], int number_of_tasks,
                              const int constraints[][CONSTRAINT_COLUMNS], int number_of_constraints,
                              FILE *output);
#endif
