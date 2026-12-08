#define _CRT_SECURE_NO_WARNINGS
#include <math.h>
#include <limits.h>
#include "scheduler_internal.h"
#include "gerry_iterative.h"
#include "gerry_platform.h"
#include "reference_runtime/gerry.h"

enum { POWER_LIMIT = 80, TIMELINE_CAPACITY = 1, LATE_MARGIN = 2 };

typedef struct GirPlanRow {
    int bin, input_index, template_index;
    double start, duration, release, deadline;
} GirPlanRow;

typedef struct CrossTask {
    int first_dependency;
    unsigned int required_mask;
    int has_dependents, committed, dropped;
    double end;
    int final_committed;
    double final_start, final_end;
} CrossTask;

typedef struct DependencyEdge {
    int predecessor, next;
    double gap;
} DependencyEdge;

typedef struct SharedSchedule {
    ReservationCalendar *calendar;
    ReservationCalendar *timeline;
    ReservationCalendar *reverse_timeline;
    GerryMutex lock;
    GerryCondition dependency_ready;
    CrossTask *tasks;
    DependencyEdge *dependencies;
    unsigned int live_bins, waiting_bins;
    int waiting_for[GIR_STATES];
    unsigned int requests[GIR_STATES], groups[GIR_STATES];
    int joins, splits, max_bins, deadlock;
    int federation_requests, federation_reuses;
    int federations_by_size[GIR_STATES + 1];
} SharedSchedule;

typedef struct LateHold {
    const struct schedule *node;
    int start, end;
} LateHold;

typedef struct GirContext {
    const GirInput *input;
    GirOptions options;
    struct domain domain;
    struct schedule *head;
    struct schedule **allocated;
    int allocations, allocation_capacity;
    struct simData simulation;
    SharedSchedule *shared;
    LateHold late_hold;
    GirWorkerResult stats;
    int error;
    int release_violations, deadline_drops, dependency_drops;
    int64_t scan_started, timeline_started;
} GirContext;

typedef struct BinJob {
    const GirInput *input;
    const GirOptions *options;
    const GirPlan *plan;
    const int *order;
    SharedSchedule *shared;
    GirContext **context;
    unsigned int mask;
    int slot;
} BinJob;

static _Thread_local GirContext *active;

static double elapsed(int64_t start) { return scheduler_elapsed_ms(start, scheduler_clock_tick(), scheduler_clock_frequency()); }

/* Mirror the same occupied interval so the forward calendar search can find
   the closest available start at or before a requested start. */
static int reserve_late_interval(SharedSchedule *shared, int start, int end, int amount)
{
    if (!calendar_reserve(shared->timeline, start, end, amount))
        return 0;
    if (calendar_reserve(shared->reverse_timeline, INT_MAX - end, INT_MAX - start, amount))
        return 1;
    calendar_reserve(shared->timeline, start, end, -amount);
    return 0;
}

static void release_late_hold(GirContext *context)
{
    if (!context->late_hold.node)
        return;
    SharedSchedule *shared = context->shared;
    gerry_mutex_lock(&shared->lock);
    LateHold hold = context->late_hold;
    if (!reserve_late_interval(shared, hold.start, hold.end, -1))
        context->error = 1;
    context->late_hold = (LateHold){0};
    gerry_mutex_unlock(&shared->lock);
}

static int bits(unsigned int mask) { int n=0; for (;mask;mask>>=1) n+=(int)(mask&1); return n; }
static void join(unsigned int groups[4], unsigned int mask)
{
    unsigned int combined=mask;
    for(int s=0;s<4;++s) if(mask&(1u<<s)) combined|=groups[s];
    for(int s=0;s<4;++s) if(combined&(1u<<s)) groups[s]=combined;
}

/* Only tasks at a worker's commitment frontier can hold a federation open. */
static void set_request(SharedSchedule *shared, int bin, unsigned int mask)
{
    if (shared->requests[bin] == mask)
        return;
    shared->requests[bin] = mask;
    int previous_joins = shared->joins;
    unsigned int groups[GIR_STATES] = {1, 2, 4, 8};
    for (int s = 0; s < GIR_STATES; ++s)
        if (shared->requests[s])
            join(groups, shared->requests[s]);

    int split = 0;
    for (int s = 0; s < GIR_STATES; ++s)
    {
        split |= (shared->groups[s] & ~groups[s]) != 0;
        int count = bits(groups[s]);
        /* Count each resulting group once, at its lowest numbered bin. */
        if (!(groups[s] & ((1u << s) - 1u)) && (groups[s] & ~shared->groups[s]))
        {
            ++shared->joins;
            ++shared->federations_by_size[count];
        }
        if (count > shared->max_bins)
            shared->max_bins = count;
        shared->groups[s] = groups[s];
    }
    shared->splits += split;
    if (mask)
    {
        ++shared->federation_requests;
        if (shared->joins == previous_joins)
            ++shared->federation_reuses;
    }
}

static int find_task_index(const GirInput *input, int id)
{
    if (id > 0 && id <= input->count && input->tasks[id - 1].id == id)
        return id - 1;
    for (int i = 0; i < input->count; ++i)
        if (input->tasks[i].id == id)
            return i;
    return -1;
}

static int add_dependency(const GirInput *input, SharedSchedule *shared, int edge_index,
                          int target, int predecessor, double gap)
{
    if (target < 0 || target >= input->count || predecessor < 0 ||
        predecessor >= input->count || target == predecessor || !isfinite(gap) || gap < 0)
        return 0;
    CrossTask *task = &shared->tasks[target];
    shared->dependencies[edge_index] = (DependencyEdge){predecessor, task->first_dependency, gap};
    task->first_dependency = edge_index;
    task->required_mask |= 1u << input->tasks[predecessor].bin;
    shared->tasks[predecessor].has_dependents = 1;
    return 1;
}

static int prepare_dependencies(const GirInput *input, SharedSchedule *shared)
{
    for (int i = 0; i < input->count; ++i)
    {
        shared->tasks[i].first_dependency = -1;
        shared->tasks[i].required_mask = (unsigned int)input->tasks[i].required_mask;
    }
    int edges = 0;
    for (int i = 0; i < input->count; ++i)
    {
        const GirTask *task = &input->tasks[i];
        if (task->after_id &&
            !add_dependency(input, shared, edges++, i, find_task_index(input, task->after_id), task->gap))
            return 0;
    }
    for (int i = 0; i < input->dependency_count; ++i)
    {
        const GirDependency *edge = &input->dependencies[i];
        if (!add_dependency(input, shared, edges++, edge->task_index, edge->predecessor_index, edge->gap))
            return 0;
    }
    return 1;
}

static int predecessors_selected(const SharedSchedule *shared, int task, const unsigned char *selected)
{
    for (int edge = shared->tasks[task].first_dependency; edge >= 0; edge = shared->dependencies[edge].next)
        if (!selected[shared->dependencies[edge].predecessor])
            return 0;
    return 1;
}

/* The reference engine expects a preordered task array. Translate forward
   CSV references to that form, retaining bin order and preferring earlier rows. */
static int build_original_order(const GirInput *input, const SharedSchedule *shared, int *order)
{
    int *previous = malloc((size_t)input->count * sizeof(*previous));
    unsigned char *selected = calloc((size_t)input->count, sizeof(*selected));
    if (!previous || !selected)
    {
        free(previous);
        free(selected);
        return 0;
    }
    int last[GIR_STATES] = {-1, -1, -1, -1};
    for (int i = 0; i < input->count; ++i)
    {
        int bin = input->tasks[i].bin;
        previous[i] = last[bin];
        last[bin] = i;
    }
    int first_unscheduled = 0, result = 1;
    for (int i = 0; i < input->count; ++i)
    {
        int next = first_unscheduled;
        while (next < input->count &&
               (selected[next] || (previous[next] >= 0 && !selected[previous[next]]) ||
                !predecessors_selected(shared, next, selected)))
            ++next;
        if (next == input->count)
        {
            result = -1;
            break;
        }
        order[i] = next;
        selected[next] = 1;
        while (first_unscheduled < input->count && selected[first_unscheduled])
            ++first_unscheduled;
    }
    free(previous);
    free(selected);
    return result;
}
static void *copy_array(const void *source,size_t count,size_t width)
{
    if(!count)return NULL;
    void *result=malloc(count*width);
    if(!result)abort();
    memcpy(result,source,count*width);return result;
}
struct task gir_reference_clone_task(struct task task)
{
    task.WC=copy_array(task.WC,1,sizeof(*task.WC));
    task.TC=copy_array(task.TC,(size_t)task.numTC,sizeof(*task.TC));
    task.RR=copy_array(task.RR,(size_t)task.numRR,sizeof(*task.RR));
    task.SR=copy_array(task.SR,(size_t)task.numSR,sizeof(*task.SR));
    return task;
}
void gir_reference_free_task(struct task *task) { free(task->WC);free(task->TC);free(task->RR);free(task->SR); }
void gir_reference_register_node(struct schedule *node)
{
    if(active->allocations==active->allocation_capacity)
    {
        active->allocation_capacity=active->allocation_capacity?active->allocation_capacity*2:128;
        active->allocated=realloc(active->allocated,(size_t)active->allocation_capacity*sizeof(*active->allocated));
        if(!active->allocated)abort();
    }
    active->allocated[active->allocations++]=node;
}
void gir_reference_note_insert(struct schedule *node)
{
    if(strcmp(node->T.name,"Wait")==0)++active->stats.waits;
    else if(node->gir_input_index>=0)
    {
        ++active->stats.retries;
        for(int i=0;i<active->domain.numTasks;++i)
            if(strcmp(active->domain.T[i].name,node->T.name)==0)
            {
                if (active->domain.T[i].S)
                    active->domain.T[i].S->gir_has_retry = 1;
                active->domain.T[i].S=node;
                break;
            }
    }
    else if(strncmp(node->T.name,"Set State",9)==0)++active->stats.state_helpers;
    else ++active->stats.resource_helpers;
}
int gir_reference_limit(void) { return active->options.max_repairs; }
void gir_reference_error(void) { active->error=1;active->simulation.errorCode=1; }
void gir_reference_begin_scan(void) { active->scan_started=scheduler_clock_tick();++active->stats.scans; }
void gir_reference_end_scan(void) { active->stats.detect_ms+=elapsed(active->scan_started); }
void gir_reference_scan(struct schedule *node)
{
    active->stats.checks+=6+node->T.numTC+3*node->T.numRR+node->T.numSR;
}
void gir_reference_history_visit(void) { ++active->stats.state_history_visits; }
void gir_reference_timeline_begin(void) { active->timeline_started=scheduler_clock_tick();++active->stats.timeline_rebuilds; }
void gir_reference_timeline_node(void) { ++active->stats.timeline_nodes; }
void gir_reference_timeline_end(void) { active->stats.timeline_ms+=elapsed(active->timeline_started); }
double gir_reference_prevalue(struct schedule *node,int resource)
{
    struct resource *r=node->T.RR[resource].R;
    double value=r->initialValue;
    for(struct schedule *p=active->head;p&&p!=node;p=p->next)
        for(int i=0;i<p->T.numRR;++i)if(p->T.RR[i].R==r)
            value+=p->T.RR[i].preImpact+p->T.RR[i].postImpact+
                (r->initialRate+p->T.RR[i].maintainImpact)*p->executionTime/60;
    return value;
}
int gir_reference_state_template(struct conflict conflict,struct domain *domain)
{
    struct StateConstraint *state=&conflict.T->T.SR[conflict.stateVariableAffected];
    int index=(int)(state->SV-domain->stateVariables);
    int value=conflict.conflictType==13?state->maintainConstraint:state->preConstraint;
    return index>=0&&index<4&&value>=0&&value<5?8+index*5+value:-2;
}

/* Benchmark logging is in-memory. The original logging implementation writes
   shared filenames and is deliberately not linked into concurrent workers. */
void logSchedule(struct schedule *head) { (void)head; }
void logUpdates(int update) { (void)update; }
void logConflictList(struct conflict *conflicts) { (void)conflicts; }
void logConflict(struct conflict conflict) { (void)conflict; }
void logRepair(struct schedule *node,int method) { (void)node;if(method==1)++active->stats.moves; }
void aide(void) { gir_reference_error(); }
void nextTrueAnomaly(double *release,double *deadline) { *release+=6000;*deadline+=6000; }
struct schedule *mcs(struct schedule *node,double chance,struct domain *domain)
{
    (void)chance;(void)domain;
    if (!active->options.simulate || node->gir_input_index < 0 ||
        node->gir_committed || node->gir_observed)
        return node;

    const GirTask *task = &active->input->tasks[node->gir_input_index];
    double scale;
    node->executionTime = gir_sample_observation(task, active->options.simulation_seed,
                                                node->gir_retry, active->options.failure_percent, &scale);
    /* The observation changes resource use. The copied requirements stay fixed. */
    node->T.RR[0].preImpact = task->energy_delta * scale;
    double demand[] = {task->cpu, task->memory};
    for (int r = 1; r < GIR_RESOURCES; ++r)
    {
        double actual_demand = demand[r - 1] * scale;
        node->T.RR[r].preImpact = -actual_demand;
        node->T.RR[r].postImpact = actual_demand;
    }
    node->gir_observed = GIR_OBSERVATION_SIMULATED;
    ++active->stats.observations;
    if (node->executionTime < 0)
        ++active->stats.simulated_failures;
    return node;
}
void delete(struct schedule *node,struct schedule *next)
{
    if(!node||node==active->head||node->gir_committed){gir_reference_error();return;}
    if (active->late_hold.node == node)
        release_late_hold(active);
    node->prev->next=next;if(next)next->prev=node->prev;
    if(node->gir_input_index>=0)
        for(int i=0;i<active->domain.numTasks;++i)if(active->domain.T[i].S==node)active->domain.T[i].S=NULL;
    ++active->stats.deletes;
    node->next=NULL;node->prev=NULL; /* allocation registry owns reclamation */
}
void freeSchedule(struct schedule *head) { (void)head; }

static void initialize_task(struct task *task,const char *name)
{
    memset(task,0,sizeof(*task));snprintf(task->name,sizeof(task->name),"%s",name);
    task->WC=calloc(1,sizeof(*task->WC));task->WD=1e9;task->sdExecutionTime=100;
}
static void initialize_rr(struct task *task,struct domain *domain)
{
    task->numRR=3;task->RR=calloc(3,sizeof(*task->RR));
    for(int r=0;r<3;++r)task->RR[r].R=&domain->resources[r];
}
static GirContext *create_context(const GirInput *input,GirOptions options,unsigned int mask,const int *order)
{
    GirContext *c=calloc(1,sizeof(*c));if(!c)return NULL;
    c->input=input;c->options=options;c->stats.mask=mask;active=c;
    struct domain *d=&c->domain;
    d->numResources=3;d->numStateVariables=4;
    d->resources=calloc(3,sizeof(*d->resources));d->stateVariables=calloc(4,sizeof(*d->stateVariables));
    for(int i=0;i<input->count;++i)if(mask&(1u<<input->tasks[i].bin))++d->numTasks;
    d->T=calloc((size_t)d->numTasks,sizeof(*d->T));d->templateTasks=calloc(28,sizeof(*d->templateTasks));
    c->stats.tasks=d->numTasks;
    int timeline_length=(d->numTasks*12+options.max_repairs*6+128);
    for(int r=0;r<3;++r)
    {
        snprintf(d->resources[r].name,80,"%s",r==0?"Energy":r==1?"CPU":"Memory");
        double capacity=r?600000000.0*bits(mask):100.0*bits(mask);
        d->resources[r].globalMax=capacity;d->resources[r].initialValue=r?capacity:60.0*bits(mask);
        d->resources[r].timeline=initializeCircularBuffer(timeline_length,d->resources[r].initialValue,0);
    }
    for(int s=0;s<4;++s)
    {
        static const char *const state_names[]={"Camera","Radio","Heater","Thruster"};
        snprintf(d->stateVariables[s].name,80,"%s",state_names[s]);d->stateVariables[s].numStates=5;
        snprintf(d->stateVariables[s].states[0],80,"OFF");
        snprintf(d->stateVariables[s].states[1],80,"ON");
        d->stateVariables[s].timeline=initializeCircularBuffer(timeline_length,0,0);
    }
    for(int i=0;i<28;++i)
    {
        char name[80];if(i==0)snprintf(name,sizeof(name),"Wait");else if(i==1)snprintf(name,sizeof(name),"Request Scheduling Aide");else snprintf(name,sizeof(name),i<8?"Resource Helper %d":"Set State %d",i);
        initialize_task(&d->templateTasks[i],name);d->templateTasks[i].avExecutionTime=i<8?5:0.5;
        if(i>=2&&i<8)
        {
            initialize_rr(&d->templateTasks[i],d);int r=(i-2)/2;
            d->templateTasks[i].RR[r].preImpact=(i%2?-1:1)*(r?60000000.0:10.0)*bits(mask);
        }
        if(i>=8)
        {
            struct task *t=&d->templateTasks[i];t->numSR=1;t->SR=calloc(1,sizeof(*t->SR));
            t->SR[0]=(struct StateConstraint){&d->stateVariables[(i-8)/5],-1,-1,-1,-1,(i-8)%5,0};
        }
    }
    c->head=createNode();initialize_task(&c->head->T,"HEAD");c->head->gir_committed=1;
    struct schedule *last=c->head;int local=0;
    double serial_end=0;
    for(int position=0;position<input->count;++position)
    {
        int i=order?order[position]:position;
        if(!(mask&(1u<<input->tasks[i].bin)))
            continue;
        const GirTask *source=&input->tasks[i];struct task *t=&d->T[local++];char name[80];
        snprintf(name,sizeof(name),"Task%d",source->id);initialize_task(t,name);
        t->avExecutionTime=source->duration;t->WD=source->wcet;t->WC->releasetime=source->release;t->WC->deadline=source->deadline;
        initialize_rr(t,d);t->RR[0].preConstraint=source->energy_required;t->RR[0].preImpact=source->energy_delta;
        t->RR[1].preConstraint=source->cpu;t->RR[1].preImpact=-source->cpu;t->RR[1].postImpact=source->cpu;
        t->RR[2].preConstraint=source->memory;t->RR[2].preImpact=-source->memory;t->RR[2].postImpact=source->memory;
        t->numSR=1;t->SR=calloc(1,sizeof(*t->SR));t->SR[0]=(struct StateConstraint){&d->stateVariables[source->bin],source->pre_state,-1,-1,-1,source->post_state,0};
        struct schedule *node=createNode();node->T=gir_reference_clone_task(*t);t->S=node;
        node->startTime=source->planned;
        node->executionTime=options.simulate?source->wcet:source->fail_first?-1:source->duration;
        if(options.original_order)
        {
            /* Match initializeSchedule's ordered list and WCET-based slots. */
            double planned_duration=local==1?source->duration:source->wcet;
            node->startTime=fmax(serial_end,source->release);
            node->executionTime=planned_duration;
            serial_end=node->startTime+planned_duration;
        }
        node->gir_input_index=i;
        node->gir_observed=(options.simulate||options.original_order)?GIR_OBSERVATION_PENDING:GIR_OBSERVATION_FIXED;
        node->prev=last;last->next=node;last=node;
    }
    /* The shared dependency graph checks all predecessors together just
       before commitment, including predecessors in this same bin. */
    return c;
}

void gir_free_plan(GirPlan *plan)
{
    free(plan->rows);
    *plan = (GirPlan){0};
}

static int capture_plan(GirContext *contexts[GIR_STATES], int count, GirPlan *plan)
{
    GirPlanRow *rows = calloc((size_t)(count ? count : 1), sizeof(*rows));
    if (!rows)
        return 0;
    int index = 0;
    for (int bin = 0; bin < GIR_STATES; ++bin)
    {
        GirContext *context = contexts[bin];
        if (!context)
            continue;
        for (struct schedule *node = context->head->next; node; node = node->next)
        {
            if (context->options.late_timeline && (node->gir_input_index < 0 || node->gir_has_retry))
                continue;
            int template_index = -1;
            if (node->gir_input_index < 0)
            {
                for (int i = 0; i < 28; ++i)
                    if (strcmp(node->T.name, context->domain.templateTasks[i].name) == 0)
                    {
                        template_index = i;
                        break;
                    }
                if (template_index < 0)
                {
                    free(rows);
                    return 0;
                }
            }
            rows[index++] = (GirPlanRow){bin, node->gir_input_index, template_index,
                                       node->startTime, node->executionTime,
                                       node->T.WC->releasetime, node->T.WC->deadline};
        }
    }
    *plan = (GirPlan){rows, index};
    return 1;
}

static void omit_initial_mission(GirContext *context, struct schedule *node)
{
    for (int i = 0; i < context->domain.numTasks; ++i)
        if (context->domain.T[i].S == node)
        {
            context->domain.T[i].S = NULL;
            break;
        }
}

static int restore_bin_plan(GirContext *context, int bin, const GirPlan *plan)
{
    active = context;
    struct schedule *mission = context->head->next;
    struct schedule *tail = context->head;
    for (int i = 0; i < plan->count; ++i)
    {
        const GirPlanRow *row = &plan->rows[i];
        if (row->bin != bin)
            continue;
        struct schedule *node;
        if (row->input_index >= 0)
        {
            while (mission && mission->gir_input_index != row->input_index)
            {
                omit_initial_mission(context, mission);
                mission = mission->next;
            }
            if (!mission || mission->gir_input_index != row->input_index)
                return 0;
            node = mission;
            mission = mission->next;
        }
        else
        {
            node = createNode();
            node->T = gir_reference_clone_task(context->domain.templateTasks[row->template_index]);
        }
        node->prev = tail;
        tail->next = node;
        tail = node;
        /* Rebuild local times and helpers so old reservations do not turn
           into new release constraints in the live schedule. */
        if (context->options.late_timeline)
            continue;
        node->startTime = row->start;
        node->executionTime = row->duration;
        node->T.WC->releasetime = row->release;
        node->T.WC->deadline = row->deadline;
    }
    tail->next = NULL;
    while (mission)
    {
        omit_initial_mission(context, mission);
        mission = mission->next;
    }
    return 1;
}

static struct schedule *pending(GirContext *c)
{
    struct schedule *node=c->head->next;while(node&&node->gir_committed)node=node->next;return node;
}
static void reference_step(void *argument)
{
    GirContext *c=argument;active=c;c->stats.thread_id=gerry_thread_id();
    struct schedule *node=pending(c);if(!node||c->error)return;
    ++c->stats.rounds;int64_t started=scheduler_clock_tick();
    /* Observe the pending mission once before repairing from its predecessor. */
    if(c->options.original_order&&!c->options.simulate&&node->gir_input_index>=0&&!node->gir_observed)
    {
        const GirTask *task=&c->input->tasks[node->gir_input_index];
        node->executionTime=task->fail_first&&node->gir_retry==0?-1:task->duration;
        node->gir_observed=GIR_OBSERVATION_FIXED;
    }
    mcs(node,0,&c->domain);
    iterativeRepair(node->prev,c->head,&c->domain,&c->simulation,0,c->options.horizon+1);
    c->stats.repair_ms+=elapsed(started);
    if(c->simulation.errorCode)c->error=1;
}

/* Round outward so the calendar covers the entire task interval. */
static int power_interval(const struct schedule *node, int *start, int *end)
{
    double first = floor(node->startTime * 1000.0 + 1e-7);
    double last = ceil((node->startTime + node->executionTime) * 1000.0 - 1e-7);
    if (!isfinite(first) || !isfinite(last) || first < 0 || last > INT_MAX || last <= first)
        return 0;
    *start = (int)first;
    *end = (int)last;
    return 1;
}

static int task_watts(const GirContext *context, const struct schedule *node)
{
    return node->gir_input_index < 0 ? 0 : context->input->tasks[node->gir_input_index].watts;
}

enum DependencyStatus {
    DEPENDENCY_READY, DEPENDENCY_BLOCKED, DEPENDENCY_REPAIR, DEPENDENCY_DROP, DEPENDENCY_ERROR
};

static enum DependencyStatus dependency_state(const GirContext *context, int task_index,
                                               double *earliest)
{
    const SharedSchedule *shared = context->shared;
    enum DependencyStatus status = DEPENDENCY_READY;
    *earliest = 0;
    for (int i = shared->tasks[task_index].first_dependency; i >= 0; i = shared->dependencies[i].next)
    {
        const DependencyEdge *edge = &shared->dependencies[i];
        const CrossTask *predecessor = &shared->tasks[edge->predecessor];
        if (predecessor->dropped)
            return DEPENDENCY_DROP;
        if (predecessor->committed)
        {
            *earliest = fmax(*earliest, predecessor->end + edge->gap);
            continue;
        }
        unsigned int owner = 1u << context->input->tasks[edge->predecessor].bin;
        if (context->options.original_order || !(shared->live_bins & owner))
            status = DEPENDENCY_ERROR;
        else if (status == DEPENDENCY_READY)
            status = DEPENDENCY_BLOCKED;
    }
    return status;
}

static int all_bins_blocked(const GirContext *context)
{
    const SharedSchedule *shared = context->shared;
    if (shared->waiting_bins != shared->live_bins)
        return 0;
    for (int bin = 0; bin < GIR_STATES; ++bin)
        if (shared->waiting_bins & (1u << bin))
        {
            double earliest;
            if (dependency_state(context, shared->waiting_for[bin], &earliest) != DEPENDENCY_BLOCKED)
                return 0;
        }
    return 1;
}

static enum DependencyStatus check_dependency(GirContext *context, struct schedule *node, int parallel)
{
    if (node->gir_input_index < 0)
        return DEPENDENCY_READY;
    SharedSchedule *shared = context->shared;
    const GirTask *task = &context->input->tasks[node->gir_input_index];
    const CrossTask *entry = &shared->tasks[node->gir_input_index];
    unsigned int own_bin = 1u << task->bin;
    int federated = !context->options.original_order && entry->required_mask != own_bin;
    if (!federated && entry->first_dependency < 0)
        return DEPENDENCY_READY;

    if (parallel)
        gerry_mutex_lock(&shared->lock);
    if (federated)
        set_request(shared, task->bin, entry->required_mask);
    double earliest;
    enum DependencyStatus status = dependency_state(context, node->gir_input_index, &earliest);
    while (parallel && status == DEPENDENCY_BLOCKED)
    {
        shared->waiting_bins |= own_bin;
        shared->waiting_for[task->bin] = node->gir_input_index;
        if (shared->deadlock || all_bins_blocked(context))
        {
            shared->deadlock = 1;
            gerry_condition_broadcast(&shared->dependency_ready);
            status = DEPENDENCY_ERROR;
            break;
        }
        if (!gerry_condition_wait(&shared->dependency_ready, &shared->lock))
        {
            status = DEPENDENCY_ERROR;
            break;
        }
        status = dependency_state(context, node->gir_input_index, &earliest);
    }
    if (parallel)
    {
        shared->waiting_bins &= ~own_bin;
        gerry_mutex_unlock(&shared->lock);
    }

    if (status == DEPENDENCY_READY && node->startTime < earliest)
    {
        node->T.WC->releasetime = fmax(node->T.WC->releasetime, earliest);
        node->startTime = node->T.WC->releasetime;
        return DEPENDENCY_REPAIR;
    }
    return status;
}

static void drop_mission(GirContext *context, struct schedule *node, int parallel)
{
    int index = node->gir_input_index;
    if (index < 0)
    {
        context->error = 1;
        return;
    }
    active = context;
    /* A failed first attempt can already have a retry in the bin's queue. */
    while (node)
    {
        struct schedule *next = node->next;
        if (node->gir_input_index == index)
            delete(node, next);
        else if (node->gir_input_index >= 0)
            break;
        node = next;
    }
    SharedSchedule *shared = context->shared;
    if (parallel)
        gerry_mutex_lock(&shared->lock);
    shared->tasks[index].dropped = 1;
    set_request(shared, context->input->tasks[index].bin, 0);
    if (parallel)
    {
        gerry_condition_broadcast(&shared->dependency_ready);
        gerry_mutex_unlock(&shared->lock);
    }
}

static int is_canonical(const GirContext *context, const struct schedule *node)
{
    for (int i = 0; i < context->domain.numTasks; ++i)
        if (context->domain.T[i].S == node)
            return 1;
    return 0;
}

static void publish_commit(GirContext *context, struct schedule *node, int parallel)
{
    node->gir_committed = 1;
    if (node->gir_input_index < 0)
        return;

    const GirTask *task = &context->input->tasks[node->gir_input_index];
    SharedSchedule *shared = context->shared;
    CrossTask *entry = &shared->tasks[node->gir_input_index];
    int federated = !context->options.original_order &&
                    entry->required_mask != (1u << task->bin);
    if ((!federated && !entry->has_dependents) || !is_canonical(context, node))
        return;

    if (parallel)
        gerry_mutex_lock(&shared->lock);
    entry->end = node->startTime + node->executionTime;
    entry->committed = 1;
    if (federated)
        set_request(shared, task->bin, 0);
    if (parallel && entry->has_dependents)
        gerry_condition_broadcast(&shared->dependency_ready);
    if (parallel)
        gerry_mutex_unlock(&shared->lock);
}

static void finish_bin(SharedSchedule *shared, int slot, int parallel)
{
    if (parallel)
        gerry_mutex_lock(&shared->lock);
    set_request(shared, slot, 0);
    shared->live_bins &= ~(1u << slot);
    if (parallel)
    {
        gerry_condition_broadcast(&shared->dependency_ready);
        gerry_mutex_unlock(&shared->lock);
    }
}

enum LateFit { LATE_ERROR, LATE_NO_SLOT, LATE_FIT };

/* The caller owns the calendar lock. A moved task keeps a tentative
   reservation while its bin rechecks the new start against local constraints. */
static enum LateFit reserve_late_slot(GirContext *context, const struct schedule *node,
                                      int start, int end, int watts, int *placement)
{
    SharedSchedule *shared = context->shared;
    LateHold *hold = &context->late_hold;
    if (watts < 0 || watts > POWER_LIMIT)
        return LATE_ERROR;
    if (hold->node)
    {
        if (hold->node == node && hold->start == start && hold->end == end)
        {
            *hold = (LateHold){0};
            *placement = start;
            return LATE_FIT;
        }
        if (!reserve_late_interval(shared, hold->start, hold->end, -1))
            return LATE_ERROR;
        *hold = (LateHold){0};
    }

    int duration = end - start;
    int latest = INT_MAX - duration;
    double deadline = node->T.WC->deadline;
    if (deadline > 0)
    {
        double deadline_start = floor((deadline - node->executionTime) * 1000.0 + 1e-7);
        if (deadline_start < start)
            return LATE_NO_SLOT;
        latest = (int)fmin(latest, deadline_start);
    }
    int found = 0;
    if (deadline > 0 && !node->gir_has_retry)
    {
        double target = floor((deadline - node->executionTime - LATE_MARGIN) * 1000.0 + 1e-7);
        int preferred = (int)fmax(start, fmin(latest, target));
        int reverse_start = INT_MAX - duration - preferred;
        int reverse_placement;
        if (calendar_find_fit(shared->reverse_timeline, reverse_start, duration,
                              1, TIMELINE_CAPACITY, &reverse_placement))
        {
            *placement = INT_MAX - duration - reverse_placement;
            found = *placement >= start;
        }
    }
    /* Without a deadline, on a failed attempt, or when no slot fits at or
       before the target, use the earliest legal interval. */
    if (!found && (!calendar_find_fit(shared->timeline, start, duration, 1, TIMELINE_CAPACITY, placement) ||
                   *placement > latest))
        return LATE_NO_SLOT;
    if (!reserve_late_interval(shared, *placement, *placement + duration, 1))
        return LATE_ERROR;
    if (*placement != start)
        *hold = (LateHold){node, *placement, *placement + duration};
    return LATE_FIT;
}

/* Return zero when a sequential bin must wait for another bin to make progress. */
static int commit_next(GirContext *context, int parallel)
{
    struct schedule *node = pending(context);
    if (!node || context->error)
        return 1;
    if ((context->options.simulate || context->options.original_order) &&
        node->gir_input_index >= 0 && !node->gir_observed)
        return 1;

    enum DependencyStatus dependency = check_dependency(context, node, parallel);
    if (dependency == DEPENDENCY_BLOCKED)
        return 0;
    if (dependency == DEPENDENCY_DROP)
    {
        ++context->dependency_drops;
        drop_mission(context, node, parallel);
        return 1;
    }
    if (dependency == DEPENDENCY_ERROR)
        context->error = 1;
    if (dependency != DEPENDENCY_READY)
        return 1;

    /* Run after local repair and dependency checks, before reserving power. */
    if (node->startTime + 1e-8 < node->T.WC->releasetime)
    {
        ++context->release_violations;
        context->error = 1;
        return 1;
    }
    if (node->T.WC->deadline > 0 &&
        node->startTime + node->executionTime > node->T.WC->deadline + 1e-8)
    {
        ++context->deadline_drops;
        drop_mission(context, node, parallel);
        return 1;
    }

    SharedSchedule *shared = context->shared;
    int reserve_slot = shared->timeline && node->gir_input_index >= 0;
    int watts = task_watts(context, node);
    if (!watts && !reserve_slot)
    {
        publish_commit(context, node, parallel);
        return 1;
    }

    int start, end, placement;
    if (!power_interval(node, &start, &end))
    {
        context->error = 1;
        return 1;
    }

    int64_t started = scheduler_clock_tick();
    if (parallel)
        gerry_mutex_lock(&shared->lock);
    placement = start;
    /* A slot holds one input task, even if it draws no power. The slot and
       power reservations become visible together under the shared lock. */
    int late_slot = reserve_slot && context->options.late_timeline;
    enum LateFit late_fit = LATE_ERROR;
    int fits;
    if (late_slot)
    {
        late_fit = reserve_late_slot(context, node, start, end, watts, &placement);
        fits = late_fit == LATE_FIT;
    }
    else
        fits = !reserve_slot || calendar_find_fit(shared->timeline, start, end - start,
                                                  1, TIMELINE_CAPACITY, &placement);
    int timeline_moved = placement != start;
    if (!late_slot && fits && !timeline_moved && watts)
        fits = calendar_find_fit(shared->calendar, start, end - start, watts, POWER_LIMIT, &placement);
    if (!late_slot && fits && placement == start)
    {
        fits = (!watts || calendar_reserve(shared->calendar, start, end, watts)) &&
               (!reserve_slot || calendar_reserve(shared->timeline, start, end, 1));
    }
    if (parallel)
        gerry_mutex_unlock(&shared->lock);
    context->stats.power_ms += elapsed(started);

    if (late_slot && late_fit == LATE_NO_SLOT && node->T.WC->deadline > 0)
    {
        ++context->deadline_drops;
        drop_mission(context, node, parallel);
    }
    else if (!fits)
        context->error = 1;
    else if (placement != start)
    {
        /* The later slot is a suggestion. Repair and check again before reserving it. */
        node->startTime = placement / 1000.0;
        node->T.WC->releasetime = fmax(node->T.WC->releasetime, node->startTime);
        if (timeline_moved)
            ++context->stats.timeline_moves;
        else
            ++context->stats.power_moves;
    }
    else
        publish_commit(context, node, parallel);
    return 1;
}

static void destroy_context(GirContext *c)
{
    if(!c)return;
    for(int i=0;i<c->allocations;++i){gir_reference_free_task(&c->allocated[i]->T);free(c->allocated[i]);}
    for(int i=0;i<c->domain.numTasks;++i)gir_reference_free_task(&c->domain.T[i]);
    for(int i=0;i<28;++i)gir_reference_free_task(&c->domain.templateTasks[i]);
    for(int r=0;r<3;++r)freeCircularBuffer(c->domain.resources[r].timeline);
    for(int s=0;s<4;++s)freeCircularBuffer(c->domain.stateVariables[s].timeline);
    free(c->domain.T);free(c->domain.templateTasks);free(c->domain.resources);free(c->domain.stateVariables);free(c->allocated);free(c);
}

static GirContext *initialize_bin(const BinJob *job)
{
    GirContext *context = create_context(job->input,*job->options,job->mask,job->order);
    if(!context)
        return NULL;
    context->shared = job->shared;
    if(job->plan && !restore_bin_plan(context,job->slot,job->plan))
    {
        destroy_context(context);
        active = NULL;
        return NULL;
    }
    return context;
}

static void run_federation(void *argument)
{
    BinJob *job = argument;
    int64_t started = scheduler_clock_tick();
    GirContext *context = initialize_bin(job);
    *job->context = context;
    if (!context)
    {
        finish_bin(job->shared,job->slot,1);
        return;
    }
    context->stats.job_started = started;
    context->stats.setup_finished = scheduler_clock_tick();
    context->stats.thread_id = gerry_thread_id();
    int limit = context->input->count * 20 + 100;
    while (!context->error && pending(context) && context->stats.rounds < limit)
    {
        reference_step(context);
        commit_next(context, 1);
    }
    release_late_hold(context);
    finish_bin(job->shared,job->slot,1);
    context->stats.job_finished = scheduler_clock_tick();
    active = NULL;
}

static int parse_state(const char *value, int *state)
{
    if (gerry_compare_nocase(value, "OFF") == 0)
        *state = 0;
    else if (gerry_compare_nocase(value, "ON") == 0)
        *state = 1;
    else
    {
        char *end;
        long number = strtol(value, &end, 10);
        if (end == value || (*end && *end != '\r' && *end != '\n') || number < -1 || number > 4)
            return 0;
        *state = (int)number;
    }
    return 1;
}

int gir_load_csv(const char *path,int copies,GirInput *input,char *error,size_t error_size)
{
    memset(input,0,sizeof(*input));FILE *file=fopen(path,"r");if(!file){snprintf(error,error_size,"Cannot open %s",path);return -1;}
    GirTask *base=calloc(GIR_MAX_INPUT,sizeof(*base));int count=0,max_id=0;char line[2048];
    while(fgets(line,sizeof(line),file))
    {
        if(line[0]=='#'||line[0]=='\n'||strncmp(line,"id,",3)==0)continue;
        if(count==GIR_MAX_INPUT)
        {
            snprintf(error,error_size,"CSV exceeds the %d-task limit",GIR_MAX_INPUT);
            free(base);fclose(file);return -1;
        }
        GirTask *t=&base[count];
        char pre_state[24], post_state[24];
        int fields=sscanf(line,"%d,%d,%lf,%lf,%lf,%lf,%lf,%d,%lf,%23[^,],%23[^,],%lf,%lf,%lf,%lf,%d,%d,%d",
            &t->id,&t->bin,&t->planned,&t->wcet,&t->duration,&t->release,&t->deadline,&t->after_id,&t->gap,
            pre_state,post_state,&t->energy_required,&t->energy_delta,&t->cpu,&t->memory,&t->watts,&t->fail_first,&t->required_mask);
        if(fields!=18||t->id<=0||t->bin<0||t->bin>3||t->duration<=0||t->wcet<=0||t->watts<0||t->watts>80||
           t->required_mask<=0||t->required_mask>15||!(t->required_mask&(1<<t->bin))||!isfinite(t->planned)||
           !isfinite(t->duration)||!isfinite(t->wcet)||t->planned<0||!isfinite(t->deadline)||t->deadline<0||
           !isfinite(t->release)||t->release<0||!isfinite(t->gap)||t->gap<0||
           !isfinite(t->energy_required)||t->energy_required<0||!isfinite(t->energy_delta)||
           !isfinite(t->cpu)||t->cpu<0||!isfinite(t->memory)||t->memory<0||
           !parse_state(pre_state,&t->pre_state)||!parse_state(post_state,&t->post_state))
        {snprintf(error,error_size,"Invalid CSV row %d",count+2);free(base);fclose(file);return -1;}
        for(int j=0;j<count;++j)if(base[j].id==t->id){free(base);fclose(file);return -1;}
        if(t->id>max_id)max_id=t->id;++count;
    }
    fclose(file);
    if(!count||copies<=0||copies>GIR_MAX_INPUT/count){snprintf(error,error_size,"Invalid copies/task count");free(base);return -1;}
    input->count=count*copies;input->tasks=calloc((size_t)input->count,sizeof(*input->tasks));
    for(int copy=0;copy<copies;++copy)for(int i=0;i<count;++i)
    {
        GirTask t=base[i];t.id+=copy*max_id;if(t.after_id)t.after_id+=copy*max_id;
        double offset=copy*600.0;t.planned+=offset;t.release+=offset;if(t.deadline)t.deadline+=offset;
        input->tasks[copy*count+i]=t;
    }
    free(base);
    for(int i=0;i<input->count;++i)if(input->tasks[i].after_id)
    {
        int found=0;for(int j=0;j<input->count;++j)if(input->tasks[j].id==input->tasks[i].after_id)
        {found=1;if(!(input->tasks[i].required_mask&(1<<input->tasks[j].bin)))found=0;break;}
        if(!found){snprintf(error,error_size,"Missing/undeclared temporal reference");gir_free_input(input);return -1;}
    }
    return 0;
}
int gir_load_dependencies(const char *path, GirInput *input, char *error, size_t error_size)
{
    FILE *file = fopen(path, "r");
    if (!file)
    {
        snprintf(error, error_size, "Cannot open dependency file %s", path);
        return -1;
    }
    GirDependency *rows = NULL;
    int count = 0, capacity = 0, line_number = 0;
    char line[1024];
    while (fgets(line, sizeof(line), file))
    {
        ++line_number;
        const char *content = line + strspn(line, " \t\r\n");
        if (!*content || *content == '#' || strncmp(content, "task_id,after_id,min_gap", 24) == 0)
            continue;
        int target_id, predecessor_id, parsed = 0;
        double gap;
        if (sscanf(content, " %d , %d , %lf %n", &target_id, &predecessor_id, &gap, &parsed) != 3 ||
            !parsed || content[parsed] || !isfinite(gap) || gap < 0)
        {
            snprintf(error, error_size, "%s:%d: expected task_id,after_id,min_gap", path, line_number);
            goto fail;
        }
        int target = find_task_index(input, target_id);
        int predecessor = find_task_index(input, predecessor_id);
        if (target < 0 || predecessor < 0 || target == predecessor)
        {
            snprintf(error, error_size, "%s:%d: dependency must reference two distinct loaded tasks", path, line_number);
            goto fail;
        }
        if (count == capacity)
        {
            if (capacity > INT_MAX / 2)
            {
                snprintf(error, error_size, "Too many dependency rows in %s", path);
                goto fail;
            }
            int next_capacity = capacity ? capacity * 2 : 32;
            GirDependency *next = realloc(rows, (size_t)next_capacity * sizeof(*rows));
            if (!next)
            {
                snprintf(error, error_size, "Cannot allocate dependencies from %s", path);
                goto fail;
            }
            rows = next;
            capacity = next_capacity;
        }
        rows[count++] = (GirDependency){target, predecessor, gap};
    }
    if (ferror(file))
    {
        snprintf(error, error_size, "Cannot read dependency file %s", path);
        goto fail;
    }
    if (count)
    {
        if (count > INT_MAX - input->dependency_count)
        {
            snprintf(error, error_size, "Too many dependency rows in %s", path);
            goto fail;
        }
        int combined_count = input->dependency_count + count;
        GirDependency *combined = realloc(input->dependencies, (size_t)combined_count * sizeof(*combined));
        if (!combined)
        {
            snprintf(error, error_size, "Cannot append dependencies from %s", path);
            goto fail;
        }
        memcpy(combined + input->dependency_count, rows, (size_t)count * sizeof(*rows));
        input->dependencies = combined;
        input->dependency_count = combined_count;
    }
    free(rows);
    fclose(file);
    return 0;

fail:
    free(rows);
    fclose(file);
    return -1;
}

void gir_free_input(GirInput *input)
{
    free(input->dependencies);
    free(input->tasks);
    *input = (GirInput){0};
}

static void verify_bin_constraints(const GirContext *context, GirResult *result)
{
    const struct domain *domain = &context->domain;
    double balance[GIR_RESOURCES];
    int states[GIR_STATES];
    for (int r = 0; r < GIR_RESOURCES; ++r)
        balance[r] = domain->resources[r].initialValue;
    for (int s = 0; s < GIR_STATES; ++s)
        states[s] = domain->stateVariables[s].initialState;

    for (const struct schedule *node = context->head->next; node && node->gir_committed; node = node->next)
    {
        double finish = node->startTime + node->executionTime;
        if (node->startTime + 1e-8 < node->T.WC->releasetime)
            ++result->release_violations;
        if (node->T.WC->deadline > 0 && finish > node->T.WC->deadline + 1e-8)
            ++result->deadline_violations;

        for (int i = 0; i < node->T.numRR; ++i)
        {
            const struct RRconstraint *rr = &node->T.RR[i];
            size_t resource = (size_t)(rr->R - domain->resources);
            double required = fmax(rr->preConstraint, -rr->preImpact);
            double rate = rr->R->initialRate + rr->maintainImpact;
            double start = balance[resource] + rr->preImpact;
            double end = start + rate * node->executionTime / 60;
            double after = end + rr->postImpact;
            double minimum = fmin(start, fmin(end, after));
            double maximum = fmax(start, fmax(end, after));
            if (required > balance[resource] + 1e-7 ||
                (rr->maintainConstraint != 0 && rr->maintainConstraint > rate) ||
                minimum < rr->R->globalMin - 1e-7 || maximum > rr->R->globalMax + 1e-7)
                ++result->resource_violations;
            balance[resource] = after;
        }
        for (int i = 0; i < node->T.numSR; ++i)
        {
            const struct StateConstraint *sr = &node->T.SR[i];
            size_t state = (size_t)(sr->SV - domain->stateVariables);
            if (sr->preConstraint >= 0 && states[state] != sr->preConstraint)
                ++result->state_violations;
            if (sr->preImpact >= 0)
                states[state] = sr->preImpact;
            if (sr->maintainImpact >= 0)
                states[state] = sr->maintainImpact;
            if (sr->maintainConstraint >= 0 && states[state] != sr->maintainConstraint)
                ++result->state_violations;
            if (sr->postImpact >= 0)
                states[state] = sr->postImpact;
        }
    }
}

typedef struct ScheduleCsvRow {
    const struct schedule *node;
    unsigned int scope;
} ScheduleCsvRow;

static int compare_schedule_rows(const void *left, const void *right)
{
    const ScheduleCsvRow *a = left, *b = right;
    double start_a = a->node->startTime, start_b = b->node->startTime;
    if (start_a != start_b)
        return (start_a > start_b) - (start_a < start_b);
    if (a->scope != b->scope)
        return (a->scope > b->scope) - (a->scope < b->scope);
    return strcmp(a->node->T.name, b->node->T.name);
}

static int write_schedule_csv(FILE *stream, const GirInput *input,
                              GirContext *const contexts[GIR_STATES],
                              const CrossTask *tasks, int node_count)
{
    ScheduleCsvRow *rows = malloc((size_t)(node_count ? node_count : 1) * sizeof(*rows));
    if (!rows)
        return 0;
    int count = 0;
    for (int bin = 0; bin < GIR_STATES; ++bin)
    {
        const GirContext *context = contexts[bin];
        if (context)
            for (const struct schedule *node = context->head->next; node; node = node->next)
                rows[count++] = (ScheduleCsvRow){node, context->stats.mask};
    }
    qsort(rows, (size_t)count, sizeof(*rows), compare_schedule_rows);
    fprintf(stream, "status,task_id,name,input_bin,scope_mask,start,end,power_watts\n");
    for (int i = 0; i < count; ++i)
    {
        const struct schedule *node = rows[i].node;
        const GirTask *task = node->gir_input_index < 0 ? NULL : &input->tasks[node->gir_input_index];
        if (task)
            fprintf(stream, "%s,%d,%s,%d,", node->gir_has_retry ? "failed_attempt" : "scheduled",
                    task->id, node->T.name, task->bin);
        else
            fprintf(stream, "repair,,%s,,", node->T.name);
        fprintf(stream, "%u,%.17g,%.17g,%d\n", rows[i].scope, node->startTime,
                node->startTime + node->executionTime, task ? task->watts : 0);
    }
    free(rows);
    for (int i = 0; i < input->count; ++i)
        if (!tasks[i].final_committed)
            fprintf(stream, "deleted,%d,Task%d,%d,,,,%d\n", input->tasks[i].id,
                    input->tasks[i].id, input->tasks[i].bin, input->tasks[i].watts);
    return !ferror(stream);
}

int gir_run(const GirInput *input,const GirOptions *options,FederationExecutor *executor,
            GirResult *result,FILE *schedule,const GirPlan *starting_plan,GirPlan *output_plan)
{
    int parallel = executor != NULL;
    memset(result,0,sizeof(*result));result->parallel=parallel;result->original_count=input->count;
    if (options->late_timeline && (!parallel || !options->single_timeline || options->original_order))
    {
        result->errors = 1;
        return 1;
    }
    int64_t begun=scheduler_clock_tick();
    GirContext *contexts[4]={0};
    SharedSchedule power = {.groups = {1, 2, 4, 8}, .max_bins = 1};
    int *order=NULL;
    int lock_initialized = 0;
    int dependency_initialized = 0;
    power.tasks = calloc((size_t)input->count, sizeof(*power.tasks));
    power.dependencies = calloc((size_t)input->count + (size_t)input->dependency_count,
                                sizeof(*power.dependencies));
    if (!power.tasks || !power.dependencies || !prepare_dependencies(input,&power))
    {
        result->errors = 1;
        goto cleanup;
    }
    if(starting_plan)
    {
        /* Workers may start checking cross-bin dependencies while other bins
           are still being restored. Publish the initial drops before dispatch. */
        for(int i=0;i<input->count;++i)
            power.tasks[i].dropped=1;
        for(int i=0;i<starting_plan->count;++i)
        {
            int index=starting_plan->rows[i].input_index;
            if(index>=0)
                power.tasks[index].dropped=0;
        }
    }
    if(options->original_order)
    {
        order=malloc((size_t)input->count*sizeof(*order));
        int ordered=order?build_original_order(input,&power,order):0;
        if(ordered<=0)
        {
            result->errors=1;
            result->dependency_deadlock=ordered<0;
            goto cleanup;
        }
    }
    unsigned int input_bins=0;
    for(int i=0;i<input->count;++i)
        input_bins|=1u<<input->tasks[i].bin;
    int slots=options->original_order?1:GIR_STATES;
    BinJob bin_jobs[GIR_STATES]={0};
    FederationJob jobs[GIR_STATES]={0};
    for(int s=0;s<slots;++s)
    {
        unsigned int mask=options->original_order?input_bins:input_bins&(1u<<s);
        if(mask)
        {
            power.live_bins |= 1u << s;
            ++result->groups;
            bin_jobs[s]=(BinJob){input,options,starting_plan,order,&power,&contexts[s],mask,s};
            if(parallel)
                jobs[s]=(FederationJob){run_federation,&bin_jobs[s],mask};
            else
            {
                contexts[s]=initialize_bin(&bin_jobs[s]);
                if(!contexts[s]){result->errors=1;goto cleanup;}
            }
        }
    }
    power.calendar=calendar_create();
    if(!power.calendar){result->errors=1;goto cleanup;}
    if (options->single_timeline)
    {
        power.timeline = calendar_create();
        if (!power.timeline) { result->errors=1; goto cleanup; }
    }
    if (options->late_timeline)
    {
        power.reverse_timeline = calendar_create();
        if (!power.reverse_timeline) { result->errors=1; goto cleanup; }
    }
    if (parallel)
    {
        lock_initialized = gerry_mutex_init(&power.lock);
        if (!lock_initialized) { result->errors=1;goto cleanup; }
        dependency_initialized = gerry_condition_init(&power.dependency_ready);
        if (!dependency_initialized) { result->errors=1; goto cleanup; }
    }
    result->setup_ms=elapsed(begun);
    int64_t started=scheduler_clock_tick();
    if (parallel)
    {
        /* Dispatch once. Each worker sets up its bin and immediately starts repair. */
        result->rounds=1;
        int64_t dispatched=scheduler_clock_tick();
        if(federation_executor_run(executor,jobs)<0)
        {
            result->errors=1;
            goto cleanup;
        }
        if (result->groups)
        {
            int64_t returned=scheduler_clock_tick();
            int64_t first=returned,setup_finished=dispatched,last=dispatched;
            int64_t frequency=scheduler_clock_frequency();
            for(int s=0;s<GIR_STATES;++s)
                if(jobs[s].run)
                {
                    if(!contexts[s])
                    {
                        result->errors=1;
                        goto cleanup;
                    }
                    GirWorkerResult *worker=&contexts[s]->stats;
                    if(worker->job_started<first)
                        first=worker->job_started;
                    if(worker->setup_finished>setup_finished)
                        setup_finished=worker->setup_finished;
                    if(worker->job_finished>last)
                        last=worker->job_finished;
                    worker->job_offset_ms=scheduler_elapsed_ms(dispatched,worker->job_started,frequency);
                    worker->job_elapsed_ms=scheduler_elapsed_ms(worker->job_started,worker->job_finished,frequency);
                    worker->setup_ms=scheduler_elapsed_ms(worker->job_started,worker->setup_finished,frequency);
                }
            result->dispatch_to_first_ms=scheduler_elapsed_ms(dispatched,first,frequency);
            result->worker_setup_span_ms=scheduler_elapsed_ms(first,setup_finished,frequency);
            result->worker_span_ms=scheduler_elapsed_ms(first,last,frequency);
            result->last_to_return_ms=scheduler_elapsed_ms(last,returned,frequency);
        }
    }
    else
    {
        /* Keep the original round order for the sequential baseline. */
        for(int round=0;round<input->count*20+100;++round)
        {
            int running=0;
            for(int s=0;s<GIR_STATES;++s)
            {
                GirContext *context=contexts[s];
                if(!context||context->error||!pending(context))
                    continue;
                reference_step(context);
                ++running;
            }
            if(!running)
                break;

            ++result->rounds;
            int64_t coordinated=scheduler_clock_tick();
            int progress=0;
            for(int s=0;s<GIR_STATES;++s)
                if(power.live_bins & (1u<<s))
                {
                    GirContext *context=contexts[s];
                    if(!context->error&&pending(context))
                        progress|=commit_next(context,0);
                    if(context->error||!pending(context))
                    {
                        finish_bin(&power,s,0);
                        progress=1;
                    }
                }
            result->coordination_ms+=elapsed(coordinated);
            if(!progress)
            {
                power.deadlock=1;
                break;
            }
        }
        for(int s=0;s<GIR_STATES;++s)
            if(power.live_bins & (1u<<s))
                finish_bin(&power,s,0);
    }
    result->repair_ms=elapsed(started);
    started=scheduler_clock_tick();
    /* Rebuild from the final task times to verify capacity independently of reservation order. */
    calendar_reset(power.calendar);
    if (power.timeline)
        calendar_reset(power.timeline);
    result->fingerprint=UINT64_C(1469598103934665603);
    for(int s=0;s<4;++s)if(contexts[s])
    {
        GirContext *c=contexts[s];active=c;result->errors+=c->error;
        result->workers[s]=c->stats;
        /* Validate the complete repaired schedule, beyond the repair horizon. */
        updateCircularBuffer(c->head,&c->domain);
        struct conflict *unresolved=getConflicts(c->head,c->allocations+1);
        result->remaining+=countConflicts(unresolved);
        free(unresolved);
        result->release_violations+=c->release_violations;
        result->deadline_drops+=c->deadline_drops;
        result->dependency_drops+=c->dependency_drops;
        verify_bin_constraints(c,result);
        result->power_moves+=c->stats.power_moves;
        result->timeline_moves+=c->stats.timeline_moves;
        for(struct schedule *n=c->head->next;n;n=n->next)
        {
            ++result->final_nodes;result->remaining+=!n->gir_committed;
            int watts=task_watts(c,n);
            int reserve_slot = power.timeline && n->gir_input_index >= 0;
            if(n->gir_committed&&(watts||reserve_slot))
            {
                int start,end;
                if(!power_interval(n,&start,&end) ||
                   (watts && !calendar_reserve(power.calendar,start,end,watts)) ||
                   (reserve_slot && !calendar_reserve(power.timeline,start,end,1)))
                    ++result->errors;
            }
            uint64_t values[3]={(uint64_t)(n->gir_input_index+1),(uint64_t)llround(n->startTime*1000000),(uint64_t)llround(n->executionTime*1000000)};
            for(int k=0;k<3;++k)result->fingerprint=(result->fingerprint^values[k])*UINT64_C(1099511628211);
        }
        for(int i=0;i<c->domain.numTasks;++i)
        {
            if(!c->domain.T[i].S)++result->deleted;
            else if(c->domain.T[i].S->gir_committed)
            {
                const struct schedule *node=c->domain.T[i].S;
                CrossTask *entry=&power.tasks[node->gir_input_index];
                entry->final_committed=1;
                entry->final_start=node->startTime;
                entry->final_end=node->startTime+node->executionTime;
                ++result->completed;
            }
        }
    }
    for(int i=0;i<input->count;++i)
    {
        const CrossTask *entry=&power.tasks[i];
        if(entry->dropped)
            continue;
        for(int j=entry->first_dependency;j>=0;j=power.dependencies[j].next)
        {
            const DependencyEdge *edge=&power.dependencies[j];
            const CrossTask *predecessor=&power.tasks[edge->predecessor];
            if(!entry->final_committed||!predecessor->final_committed||
               entry->final_start+1e-8<predecessor->final_end+edge->gap)
                ++result->remaining;
        }
    }
    result->remaining+=result->release_violations+result->deadline_violations+
                       result->resource_violations+result->state_violations;
    result->federation_joins=power.joins;
    result->federation_splits=power.splits;
    result->federation_requests=power.federation_requests;
    result->federation_reuses=power.federation_reuses;
    memcpy(result->federations_by_size,power.federations_by_size,sizeof(result->federations_by_size));
    result->max_federation_bins=power.max_bins;
    result->dependency_deadlock=power.deadlock;
    result->peak_power=calendar_peak(power.calendar,0,INT_MAX);
    if(result->peak_power>POWER_LIMIT)
        ++result->errors;
    if (power.timeline)
    {
        result->peak_timeline_tasks = calendar_peak(power.timeline, 0, INT_MAX);
        if (result->peak_timeline_tasks > TIMELINE_CAPACITY)
            ++result->errors;
    }
    result->validation_ms=elapsed(started);
    if (output_plan && !result->errors && !result->remaining && result->completed+result->deleted == input->count &&
        !capture_plan(contexts,result->final_nodes,output_plan))
        ++result->errors;
    result->schedule_ms=elapsed(begun);
    if (schedule && !result->errors && !result->remaining && result->completed + result->deleted == input->count)
        result->schedule_export_failed = !write_schedule_csv(schedule, input, contexts,
                                                             power.tasks, result->final_nodes);
cleanup:
    started=scheduler_clock_tick();
    if (power.reverse_timeline)
        calendar_destroy(power.reverse_timeline);
    if (power.timeline)
        calendar_destroy(power.timeline);
    calendar_destroy(power.calendar);
    free(power.dependencies);
    free(power.tasks);
    free(order);
    if(dependency_initialized)
        gerry_condition_destroy(&power.dependency_ready);
    if(lock_initialized)
        gerry_mutex_destroy(&power.lock);
    for(int s=0;s<4;++s)destroy_context(contexts[s]);
    active=NULL;
    result->cleanup_ms=elapsed(started);
    return result->errors||result->remaining||result->completed+result->deleted!=input->count?1:0;
}
