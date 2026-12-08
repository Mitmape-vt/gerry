#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include "scheduler_internal.h"

/* A sparse change-event calendar. Tree aggregates answer interval peaks and
   skip entire subtrees when searching for the next available interval. Storage
   depends on reservation boundaries, never the absolute time horizon. */
typedef struct CalendarNode {
    int key, minimum_key, maximum_key;
    unsigned int left, right, priority;
    int64_t delta, sum, peak, minimum;
} CalendarNode;

struct ReservationCalendar {
    CalendarNode *nodes;
    unsigned int root, used, capacity;
    int failed;
    int64_t queries, visits, reservations;
};

static unsigned int priority_for(int key)
{
    unsigned int value = (unsigned int)key + 0x9e3779b9u;
    value = (value ^ (value >> 16)) * 0x85ebca6bu;
    value = (value ^ (value >> 13)) * 0xc2b2ae35u;
    return value ^ (value >> 16);
}

static int64_t maximum(int64_t a, int64_t b) { return a > b ? a : b; }
static int64_t minimum(int64_t a, int64_t b) { return a < b ? a : b; }

static void refresh(ReservationCalendar *calendar, unsigned int index)
{
    CalendarNode *node = &calendar->nodes[index];
    const CalendarNode *left = &calendar->nodes[node->left], *right = &calendar->nodes[node->right];
    node->sum = left->sum + node->delta + right->sum;
    node->peak = maximum(left->peak, left->sum + node->delta + right->peak);
    node->minimum = minimum(left->minimum, left->sum + node->delta + right->minimum);
    node->minimum_key = node->left ? left->minimum_key : node->key;
    node->maximum_key = node->right ? right->maximum_key : node->key;
}

static unsigned int new_node(ReservationCalendar *calendar, int key, int64_t delta)
{
    if (calendar->used + 1 >= calendar->capacity)
    {
        unsigned int capacity = calendar->capacity ? calendar->capacity * 2 : 256;
        CalendarNode *nodes = realloc(calendar->nodes, (size_t)capacity * sizeof(*nodes));
        if (!nodes) { calendar->failed = 1; return 0; }
        calendar->nodes = nodes;
        calendar->capacity = capacity;
        memset(&nodes[0], 0, sizeof(nodes[0]));
    }
    unsigned int index = ++calendar->used;
    CalendarNode node = {0};
    node.key = node.minimum_key = node.maximum_key = key;
    node.priority = priority_for(key);
    node.delta = node.sum = delta;
    node.peak = maximum(0, delta);
    node.minimum = minimum(0, delta);
    calendar->nodes[index] = node;
    return index;
}

static unsigned int add_event(ReservationCalendar *calendar, unsigned int root, int key, int64_t delta)
{
    if (!root) return new_node(calendar, key, delta);
    ++calendar->visits;
    if (key == calendar->nodes[root].key)
        calendar->nodes[root].delta += delta;
    else
    {
        int left = key < calendar->nodes[root].key;
        unsigned int child = left ? calendar->nodes[root].left : calendar->nodes[root].right;
        child = add_event(calendar, child, key, delta);
        if (calendar->failed) return root;
        if (left) calendar->nodes[root].left = child;
        else calendar->nodes[root].right = child;
        if (calendar->nodes[child].priority < calendar->nodes[root].priority)
        {
            if (left)
            {
                calendar->nodes[root].left = calendar->nodes[child].right;
                calendar->nodes[child].right = root;
            }
            else
            {
                calendar->nodes[root].right = calendar->nodes[child].left;
                calendar->nodes[child].left = root;
            }
            refresh(calendar, root);
            refresh(calendar, child);
            return child;
        }
    }
    refresh(calendar, root);
    return root;
}

ReservationCalendar *calendar_create(void) { return calloc(1, sizeof(ReservationCalendar)); }
void calendar_destroy(ReservationCalendar *calendar)
{
    if (calendar) { free(calendar->nodes); free(calendar); }
}
void calendar_reset(ReservationCalendar *calendar)
{
    calendar->root = calendar->used = 0;
    calendar->failed = 0;
    calendar->queries = calendar->visits = calendar->reservations = 0;
    if (calendar->nodes) memset(&calendar->nodes[0], 0, sizeof(calendar->nodes[0]));
}
int calendar_failed(const ReservationCalendar *calendar) { return calendar->failed; }

int calendar_reserve(ReservationCalendar *calendar, int start, int end, int64_t demand)
{
    if (start >= end) return 0;
    if (!demand) return 1;
    calendar->root = add_event(calendar, calendar->root, start, demand);
    calendar->root = add_event(calendar, calendar->root, end, -demand);
    ++calendar->reservations;
    return !calendar->failed;
}

static int64_t prefix(ReservationCalendar *calendar, int time)
{
    unsigned int index = calendar->root;
    int64_t sum = 0;
    while (index)
    {
        ++calendar->visits;
        const CalendarNode *node = &calendar->nodes[index];
        if (node->key <= time)
        {
            sum += calendar->nodes[node->left].sum + node->delta;
            index = node->right;
        }
        else index = node->left;
    }
    return sum;
}

typedef struct Aggregate { int64_t sum, peak; } Aggregate;
static Aggregate combine(Aggregate a, Aggregate b)
{
    Aggregate value = {a.sum + b.sum, maximum(a.peak, a.sum + b.peak)};
    return value;
}
static Aggregate range(ReservationCalendar *calendar, unsigned int root, int start, int end)
{
    Aggregate empty = {0, 0};
    if (!root) return empty;
    ++calendar->visits;
    const CalendarNode *node = &calendar->nodes[root];
    if (node->maximum_key <= start || node->minimum_key >= end) return empty;
    if (node->minimum_key > start && node->maximum_key < end)
    {
        Aggregate value = {node->sum, node->peak};
        return value;
    }
    Aggregate value = range(calendar, node->left, start, end);
    if (node->key > start && node->key < end)
    {
        Aggregate own = {node->delta, maximum(0, node->delta)};
        value = combine(value, own);
    }
    return combine(value, range(calendar, node->right, start, end));
}

int64_t calendar_peak(ReservationCalendar *calendar, int start, int end)
{
    ++calendar->queries;
    if (!calendar->root || start >= end) return 0;
    return prefix(calendar, start) + range(calendar, calendar->root, start, end).peak;
}

static int find_change(ReservationCalendar *calendar, unsigned int root, int64_t low, int64_t high,
                       int64_t limit, int above, int64_t *running, int *found)
{
    if (!root) return 0;
    ++calendar->visits;
    const CalendarNode *node = &calendar->nodes[root];
    if (node->maximum_key <= low || node->minimum_key >= high) return 0;
    if (node->minimum_key > low && node->maximum_key < high)
    {
        int no_match = above ? *running + node->peak <= limit : *running + node->minimum > limit;
        if (no_match) { *running += node->sum; return 0; }
    }
    if (find_change(calendar, node->left, low, high, limit, above, running, found)) return 1;
    if (node->key > low && node->key < high)
    {
        *running += node->delta;
        if (above ? *running > limit : *running <= limit) { *found = node->key; return 1; }
    }
    return find_change(calendar, node->right, low, high, limit, above, running, found);
}

int calendar_find_fit(ReservationCalendar *calendar, int start, int duration,
                       int64_t demand, int64_t limit, int *placement)
{
    if (duration <= 0 || demand > limit || demand < 0) return 0;
    int candidate = start;
    int64_t threshold = limit - demand;
    while ((int64_t)candidate + duration <= INT_MAX)
    {
        int end = (int)((int64_t)candidate + duration);
        if (!demand || calendar_peak(calendar, candidate, end) <= threshold)
        { *placement = candidate; return 1; }
        int blocked = candidate;
        int64_t running = prefix(calendar, candidate);
        if (running <= threshold &&
            !find_change(calendar, calendar->root, candidate, end, threshold, 1, &running, &blocked)) return 0;
        running = prefix(calendar, blocked);
        int available;
        if (!find_change(calendar, calendar->root, blocked, INT64_MAX, threshold, 0, &running, &available)) return 0;
        candidate = available;
    }
    return 0;
}

void calendar_collect_stats(const ReservationCalendar *calendar, SchedulerStats *stats)
{
    stats->calendar_queries += calendar->queries;
    stats->calendar_node_visits += calendar->visits;
    stats->calendar_reservations += calendar->reservations;
}
