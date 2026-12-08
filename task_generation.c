#include "gerry_iterative.h"

#include <math.h>
#include <stdlib.h>

/* Independent seeded streams allow both schedulers to observe the same
   task durations and resource changes regardless of worker order. */
static uint64_t next_random(uint64_t *state)
{
    uint64_t value = (*state += UINT64_C(0x9e3779b97f4a7c15));
    value = (value ^ (value >> 30)) * UINT64_C(0xbf58476d1ce4e5b9);
    value = (value ^ (value >> 27)) * UINT64_C(0x94d049bb133111eb);
    return value ^ (value >> 31);
}

static double uniform(uint64_t *state)
{
    return (double)(next_random(state) >> 12) / 4503599627370496.0;
}

/* Eighths are exactly representable both in the repair timeline and in
   the integer power calendar, so adjacent intervals stay adjacent. */
static double duration_tick(double value)
{
    return round(value * 8.0) / 8.0;
}

int gir_generate_input(int count, uint32_t seed, int bins, int cross_percent,
                       int cross_predecessors, GirInput *input)
{
    int max_predecessors = bins > 1 ? bins - 1 : 1;
    if (count < 1 || count > GIR_MAX_INPUT || bins < 1 || bins > GIR_STATES ||
        cross_percent < 0 || cross_percent > 100 ||
        cross_predecessors < 1 || cross_predecessors > max_predecessors)
        return 0;

    GirTask *tasks = calloc((size_t)count, sizeof(*tasks));
    if (!tasks)
        return 0;
    GirDependency *dependencies = NULL;
    int dependency_count = 0;
    if (cross_percent > 0 && cross_predecessors > 1 && count > bins)
    {
        dependencies = malloc((size_t)(count - bins) * (cross_predecessors - 1) *
                              sizeof(*dependencies));
        if (!dependencies)
        {
            free(tasks);
            return 0;
        }
    }
    uint64_t random = seed;
    int previous[GIR_STATES] = {-1, -1, -1, -1};
    double average_clock[GIR_STATES] = {0};
    double worst_clock[GIR_STATES] = {0};
    double energy[GIR_STATES] = {60, 60, 60, 60};
    double serial_worst = 0;
    int first_bin = (int)(next_random(&random) % (unsigned)bins);

    /* Adapt the reference case 3 distributions to each independent bin.
       Cross-bin links point backward in generation order to avoid cycles. */
    for (int i = 0; i < count; ++i)
    {
        GirTask *task = &tasks[i];
        int bin = (first_bin + i) % bins;
        task->id = i + 1;
        task->bin = bin;
        task->required_mask = 1 << bin;
        double mean = 0.1 + 14.9 * uniform(&random);
        task->duration = fmax(0.125, duration_tick(mean));
        task->duration_sd = mean * (0.05 + 0.45 * uniform(&random));
        task->wcet = ceil((task->duration + task->duration_sd) * 8.0) / 8.0;

        if (uniform(&random) < 0.20)
            task->release = average_clock[bin];
        task->planned = fmax(worst_clock[bin], task->release);
        average_clock[bin] += task->duration;
        worst_clock[bin] = task->planned + task->wcet;
        serial_worst += 1.5 * task->wcet;
        if (uniform(&random) < 1.0)
            task->deadline = serial_worst - 5.0;

        if (uniform(&random) < 0.10)
        {
            double use = 2.0 * uniform(&random);
            if (energy[bin] - use < 12.5)
                task->energy_delta = 60.0 - energy[bin];
            else
            {
                task->energy_required = use;
                task->energy_delta = -use;
            }
            energy[bin] += task->energy_delta;
        }
        if (uniform(&random) < 0.10)
            task->cpu = 12000000.0 * uniform(&random);
        if (uniform(&random) < 0.10)
            task->memory = 12000000.0 * uniform(&random);

        task->pre_state = -1;
        task->post_state = -1;
        if (previous[bin] >= 0 && uniform(&random) < 0.20)
        {
            task->pre_state = (int)(next_random(&random) % 5);
            tasks[previous[bin]].post_state = task->pre_state;
        }
        if (previous[bin] >= 0 && uniform(&random) < 0.10)
            task->after_id = tasks[previous[bin]].id;
        if (bins > 1 && i >= bins && uniform(&random) < cross_percent / 100.0)
        {
            int other = (bin + 1 + (int)(next_random(&random) % (unsigned)(bins - 1))) % bins;
            task->after_id = tasks[previous[other]].id;
            task->gap = (double)(next_random(&random) % 17) / 8.0;
            task->required_mask |= 1 << other;
            if (cross_predecessors > 1)
            {
                /* Draw extra edges separately so changing their count keeps
                   the original task values and selected first predecessor. */
                uint64_t edge_random = ((uint64_t)seed << 32) ^ (uint32_t)task->id ^ UINT64_C(0x6d2b79f5);
                int candidates[GIR_STATES], remaining = 0;
                for (int s = 0; s < bins; ++s)
                    if (!(task->required_mask & (1 << s)))
                        candidates[remaining++] = s;

                for (int j = 1; j < cross_predecessors; ++j)
                {
                    int pick = (int)(next_random(&edge_random) % (unsigned int)remaining);
                    int predecessor_bin = candidates[pick];
                    candidates[pick] = candidates[--remaining];
                    double gap = (double)(next_random(&edge_random) % 17) / 8.0;
                    dependencies[dependency_count++] = (GirDependency){i, previous[predecessor_bin], gap};
                    task->required_mask |= 1 << predecessor_bin;
                }
            }
        }
        task->watts = 12 + (int)(next_random(&random) % 23);
        previous[bin] = i;
    }

    *input = (GirInput){.count=count,.tasks=tasks,.dependency_count=dependency_count,
                        .dependencies=dependencies};
    return 1;
}

double gir_sample_observation(const GirTask *task, uint32_t seed, int retry, int failure_percent,
                              double *resource_scale)
{
    uint64_t random = ((uint64_t)seed << 32) ^ (uint32_t)task->id;
    random ^= UINT64_C(0xd1b54a32d192ed03) * (uint64_t)retry;
    double failure = uniform(&random);
    *resource_scale = 0.9 + 0.2 * uniform(&random);
    if (retry == 0 && (task->fail_first || failure < failure_percent / 100.0))
        return -1.0;

    double u = 1.0 - uniform(&random);
    double angle = 6.283185307179586 * uniform(&random);
    double gaussian = sqrt(-2.0 * log(u)) * cos(angle);
    double minimum = fmin(task->duration, 0.125);
    double maximum = fmax(minimum, floor(1.5 * task->wcet * 8.0) / 8.0);
    return fmax(minimum, fmin(maximum, duration_tick(task->duration + gaussian * task->duration_sd)));
}
