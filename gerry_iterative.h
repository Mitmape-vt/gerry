#ifndef GERRY_ITERATIVE_H
#define GERRY_ITERATIVE_H
#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#define GIR_MAX_INPUT 10000
#define GIR_STATES 4
#define GIR_RESOURCES 3

/* Domain adapter for GERRY-Iterative-Repair/iterativeRepair.c: conflict list,
   priority choice, move/add/delete, timeline update, and conflict rescan after
   EACH repair. This is iterative propagation, not permutation enumeration.
   The supplied reference directory is retained unchanged for comparison. */
typedef struct GirTask {
    int id, bin, after_id, required_mask, fail_first;
    double planned, wcet, duration, release, deadline, gap;
    int pre_state, post_state;
    double energy_required, energy_delta, cpu, memory;
    int watts;
    double duration_sd;
} GirTask;
typedef struct GirDependency {
    int task_index, predecessor_index;
    double gap;
} GirDependency;
typedef struct GirInput {
    int count;
    GirTask *tasks;
    int dependency_count;
    GirDependency *dependencies;
} GirInput;
typedef struct GirOptions {
    int horizon, max_repairs, simulate, failure_percent, original_order;
    uint32_t simulation_seed;
    int single_timeline, late_timeline;
} GirOptions;
struct FederationExecutor;
struct GirPlanRow;
typedef struct GirPlan {
    struct GirPlanRow *rows;
    int count;
} GirPlan;
typedef struct GirWorkerResult {
    unsigned int mask;
    uint64_t thread_id;
    int tasks, rounds;
    int power_moves, timeline_moves;
    int64_t scans, checks, state_history_visits, timeline_rebuilds, timeline_nodes;
    int64_t moves, waits, retries, resource_helpers, state_helpers, deletes;
    int64_t observations, simulated_failures;
    int64_t job_started, setup_finished, job_finished;
    double job_offset_ms, job_elapsed_ms, setup_ms;
    double repair_ms, timeline_ms, detect_ms, apply_ms, power_ms;
} GirWorkerResult;
typedef struct GirResult {
    int completed, deleted, remaining, errors, groups, rounds, parallel;
    int schedule_export_failed;
    int power_moves, original_count, final_nodes, max_active_workers;
    int federation_joins, federation_splits, max_federation_bins, dependency_deadlock;
    int federation_requests, federation_reuses;
    int federations_by_size[GIR_STATES + 1];
    int release_violations, deadline_violations, resource_violations, state_violations;
    int deadline_drops, dependency_drops;
    int timeline_moves;
    int64_t peak_power, peak_timeline_tasks;
    uint64_t fingerprint;
    double setup_ms, repair_ms, coordination_ms, schedule_ms;
    double dispatch_to_first_ms, worker_span_ms, worker_setup_span_ms, last_to_return_ms;
    double validation_ms, cleanup_ms;
    GirWorkerResult workers[GIR_STATES];
} GirResult;
int gir_load_csv(const char *path, int copies, GirInput *input, char *error, size_t error_size);
int gir_load_dependencies(const char *path, GirInput *input, char *error, size_t error_size);
int gir_generate_input(int count, uint32_t seed, int bins, int cross_percent,
                       int cross_predecessors, GirInput *input);
double gir_sample_observation(const GirTask *task, uint32_t seed, int retry, int failure_percent,
                              double *resource_scale);
void gir_free_input(GirInput *input);
void gir_free_plan(GirPlan *plan);
/* A non-null executor is a reusable pool owned by the caller. An optional
   starting plan is read-only, and an optional output receives a validated plan. */
int gir_run(const GirInput *input, const GirOptions *options, struct FederationExecutor *executor,
            GirResult *result, FILE *schedule, const GirPlan *starting_plan, GirPlan *output_plan);
int calendar_main(int argc, char **argv);
#endif
