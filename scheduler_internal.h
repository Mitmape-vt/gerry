#ifndef GERRY_SCHEDULER_INTERNAL_H
#define GERRY_SCHEDULER_INTERNAL_H

#include "schedule_gen.h"

/* Shared validation and constraint arithmetic keep the comparison consistent.
   The sequential baseline and federated scheduler have separate repair loops. */
typedef struct TaskRequirements {
    int64_t resources;
    int64_t power;
    int resource_score;
    int power_score;
    unsigned int states;
    unsigned int temporal_states;
    unsigned int resource_states;
    int has_resources;
    int has_power;
} TaskRequirements;

typedef struct ScheduleData {
    TaskRequirements requirements[MAX_TASKS];
    int targets[MAX_CONSTRAINTS];
    int references[MAX_CONSTRAINTS];
    unsigned int required_masks[MAX_CONSTRAINTS];
    unsigned int temporal_groups[SCHEDULER_COUNT];
    unsigned int resource_groups[SCHEDULER_COUNT];
} ScheduleData;

typedef struct ReservationCalendar ReservationCalendar;
typedef struct FederationExecutor FederationExecutor;
typedef struct FederationJob { void (*run)(void *); void *context; unsigned int mask; } FederationJob;
FederationExecutor *federation_executor_create(int parallel);
int federation_executor_run(FederationExecutor *executor, FederationJob jobs[4]);
void federation_executor_destroy(FederationExecutor *executor);
ReservationCalendar *calendar_create(void);
void calendar_destroy(ReservationCalendar *calendar);
void calendar_reset(ReservationCalendar *calendar);
int calendar_reserve(ReservationCalendar *calendar, int start, int end, int64_t demand);
int64_t calendar_peak(ReservationCalendar *calendar, int start, int end);
int calendar_find_fit(ReservationCalendar *calendar, int start, int duration,
                       int64_t demand, int64_t limit, int *placement);
void calendar_collect_stats(const ReservationCalendar *calendar, SchedulerStats *stats);
int calendar_failed(const ReservationCalendar *calendar);

typedef struct FederationEvent { int time, index, starting; } FederationEvent;
typedef struct FederationSweep {
    int active;
    int64_t power;
    int64_t resources[16];
    int requirements[16];
} FederationSweep;
void federation_sort_events(const int task[][task_prototype], int count, FederationEvent events[]);
void federation_apply_event(FederationSweep *sweep, const ScheduleData *data, FederationEvent event);
void federation_sweep_state(const FederationSweep *sweep, FederationState *state);

int prepare_schedule(const int task[][task_prototype], int count,
                     const int constraints[][CONSTRAINT_COLUMNS], int rows, ScheduleData *data);
int64_t temporal_conflict(const int task[][task_prototype], const int row[CONSTRAINT_COLUMNS],
                          int index, int reference, int64_t *shift);
int shift_task(int task[task_prototype], int64_t shift);
int earlier_active(const int task[][task_prototype], int candidate, int other);
void prior_usage(const int task[][task_prototype], int count, int index,
                 const ScheduleData *data, int64_t *resources, int64_t *power);
int64_t score_schedule(const int task[][task_prototype], int count,
                       const int constraints[][CONSTRAINT_COLUMNS], int rows,
                       const ScheduleData *data, int64_t resource_capacity);
void record_shift(SchedulerStats *stats, int64_t shift, int capacity);
void build_state_groups(const int task[][task_prototype], int count,
                         const int constraints[][CONSTRAINT_COLUMNS], int rows, const ScheduleData *data,
                         int include_resources, unsigned int groups[SCHEDULER_COUNT]);
int64_t score_federated_schedule(const int task[][task_prototype], int count,
                                const int constraints[][CONSTRAINT_COLUMNS], int rows, const ScheduleData *data);
int64_t scheduler_clock_tick(void);
int64_t scheduler_clock_frequency(void);
static inline double scheduler_elapsed_ms(int64_t start, int64_t end, int64_t frequency)
{
    return (double)(end - start) * 1000.0 / (double)frequency;
}
void compute_federation(const int task[][task_prototype], int count,
                        const ScheduleData *data, int time, FederationState *state);
void plan_federations(const int task[][task_prototype], int count,
                      const ScheduleData *data, SchedulerStats *stats);
void plan_federations_profiled(const int task[][task_prototype], int count,
                               const ScheduleData *data, SchedulerStats *stats,
                               SchedulerDetailedProfile *profile);
/* Retained sequential simulation for regression checks of the parallel engine. */
int64_t serial_federated_schedule_with_stats(int task[][task_prototype], int count,
                                             const int constraints[][CONSTRAINT_COLUMNS], int rows,
                                             SchedulerStats *stats);
/* Scan references retained with their comments for differential verification. */
int64_t score_schedule_scan(const int task[][task_prototype], int count,
                            const int constraints[][CONSTRAINT_COLUMNS], int rows,
                            const ScheduleData *data, int64_t resource_capacity);
int64_t score_federated_schedule_scan(const int task[][task_prototype], int count,
                                     const int constraints[][CONSTRAINT_COLUMNS], int rows, const ScheduleData *data);
void compute_federation_scan(const int task[][task_prototype], int count,
                             const ScheduleData *data, int time, FederationState *state);
void plan_federations_profiled_scan(const int task[][task_prototype], int count,
                                    const ScheduleData *data, SchedulerStats *stats,
                                    SchedulerDetailedProfile *profile);

#endif
