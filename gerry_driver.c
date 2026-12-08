#define _CRT_SECURE_NO_WARNINGS
#include <stdlib.h>
#include <string.h>
#include <inttypes.h>
#include <errno.h>
#include "gerry_iterative.h"
#include "gerry_platform.h"
#include "scheduler_internal.h"

#ifndef GERRY_NO_MAIN
enum BenchmarkMode { SEQUENTIAL, PARALLEL, ORIGINAL, LATE_TIMELINE, COMPARE };
enum PlanLayout { BINNED_PLAN, ORIGINAL_PLAN, LATE_TIMELINE_PLAN, PLAN_COUNT };
static const char *const scheduler_names[]={"Sequential","Parallel","OG Sequential","Late Timeline"};
static const char *const scheduler_slugs[]={"sequential","parallel","og-sequential","late-timeline"};

static int uses_workers(int kind)
{
    return kind == PARALLEL || kind == LATE_TIMELINE;
}

typedef struct BenchmarkTimes {
    double *initial, *live, *total;
    double final_initial;
    int valid;
} BenchmarkTimes;

typedef struct BenchmarkConfig {
    GirOptions options;
    const char *path, *dependency_path, *output_dir;
    FILE *timings_csv;
    uint32_t seed;
    int generate, bins, cross_percent, cross_predecessors;
    int copies, runs, mode, profile;
} BenchmarkConfig;

static int run_workload(const BenchmarkConfig *config, int desired);
static int run_benchmark(const BenchmarkConfig *config, GirInput input, int generated_extra);

static int make_output_path(char *path, size_t capacity, const char *directory, const char *name)
{
    int length = snprintf(path, capacity, "%s/%s", directory, name);
    return length >= 0 && (size_t)length < capacity;
}

static int is_input_path(const char *output, const char *schedule, const char *dependencies)
{
    return gerry_same_file(output, schedule) || gerry_same_file(output, dependencies);
}

static void write_timing_row(FILE *stream, int task_count, int kind, int simulate, int runs,
                             const BenchmarkTimes *timing, const GirResult *final,
                             double initial, double live, double total, const char *schedule_name)
{
    fprintf(stream, "%d,%s,", task_count, scheduler_names[kind]);
    if (!timing->valid)
        fprintf(stream, ",,,");
    else if (simulate)
        fprintf(stream, "%.6f,%.6f,%.6f,", initial, live, total);
    else
        fprintf(stream, "%.6f,,%.6f,", initial, total);
    fprintf(stream, "%d,%d,%d,%d,%s\n", timing->valid, runs, final->completed,
            final->deleted, schedule_name);
}

static int default_schedule_path(char *path, size_t capacity)
{
    const char relative_path[] = "../fixtures/fixable_schedule.csv";
    if (!gerry_executable_path(path, capacity))
        return 0;

#ifdef _WIN32
    char *separator = strrchr(path, '\\');
#else
    char *separator = strrchr(path, '/');
#endif
    if (!separator)
        return 0;

    size_t directory_length = (size_t)(separator + 1 - path);
    if (directory_length + sizeof(relative_path) > capacity)
        return 0;

    memcpy(path + directory_length, relative_path, sizeof(relative_path));
    return 1;
}

static int compare_times(const void *a,const void *b)
{ double left=*(const double *)a,right=*(const double *)b;return(left>right)-(left<right); }
static double median(double *values,int count)
{ qsort(values,(size_t)count,sizeof(*values),compare_times);return count%2?values[count/2]:(values[count/2-1]+values[count/2])/2; }

static void print_violations(FILE *stream, const GirResult *result)
{
    fprintf(stream,"  Constraint violations: release=%d finish deadline=%d resources=%d state=%d\n",
            result->release_violations,result->deadline_violations,
            result->resource_violations,result->state_violations);
}
int main(int argc,char **argv)
{
    for(int i=1;i+1<argc;++i)if(strcmp(argv[i],"--engine")==0&&strcmp(argv[i+1],"calendar")==0)
    {
        for(int j=i;j+2<argc;++j)argv[j]=argv[j+2];
        return calendar_main(argc-2,argv);
    }
    const char *path=NULL,*dependency_path=NULL,*output_dir="results";
    int copies=1,runs=5,desired=0,mode=COMPARE,profile=0;
    int min_tasks=0,max_tasks=0,task_step=0;
    int generate=0,bins=GIR_STATES,cross_percent=1,cross_predecessors=1;
    uint32_t seed=1;
#ifdef GERRY_DEFAULT_SEQUENTIAL
    mode=SEQUENTIAL;
#endif
    GirOptions options={.horizon=5,.max_repairs=1000,.failure_percent=1,.simulation_seed=2};
    for(int i=1;i<argc;++i)
    {
        if(strcmp(argv[i],"--profile")==0){profile=1;continue;}
        if(strcmp(argv[i],"--profilee")==0)
        {
            fprintf(stderr,"Unknown option --profilee. Use --profile.\n");
            return 2;
        }
        if(strcmp(argv[i],"--generate")==0){generate=1;continue;}
        if(strcmp(argv[i],"--simulate")==0){options.simulate=1;continue;}
        if(strcmp(argv[i],"--help")==0)
        {
            puts("Usage: gerry.exe [--generate --tasks N] [--simulate] [--runs N] [--output-dir DIR]");
            puts("Sweep: gerry.exe --min-tasks N --max-tasks N --task-step N [--runs N] [--output-dir DIR]");
            puts("A sweep generates and simulates each task count. CSVs go to results by default.");
            puts("Use --scheduler compare, sequential, parallel, original, or late-timeline.");
            return 0;
        }
        if(i+1==argc){fprintf(stderr,"Missing argument for %s\n",argv[i]);return 2;}
        const char *flag=argv[i++],*value=argv[i];
        if(strcmp(flag,"--schedule")==0)path=value;
        else if(strcmp(flag,"--dependencies")==0)dependency_path=value;
        else if(strcmp(flag,"--output-dir")==0)output_dir=value;
        else if(strcmp(flag,"--seed")==0||strcmp(flag,"--sim-seed")==0)
        {
            char *end;
            errno=0;
            unsigned long long parsed=strtoull(value,&end,10);
            if(end==value||*end||value[0]=='-'||errno==ERANGE||parsed>UINT32_MAX)return 2;
            if(strcmp(flag,"--seed")==0)seed=(uint32_t)parsed;
            else options.simulation_seed=(uint32_t)parsed;
        }
        else if(strcmp(flag,"--scheduler")==0)
        {
            if(strcmp(value,"compare")==0)mode=COMPARE;
            else if(strcmp(value,"sequential")==0)mode=SEQUENTIAL;
            else if(strcmp(value,"parallel")==0||strcmp(value,"federated")==0)mode=PARALLEL;
            else if(strcmp(value,"original")==0)mode=ORIGINAL;
            else if(strcmp(value,"late-timeline")==0||strcmp(value,"sequential-timeline")==0)mode=LATE_TIMELINE;
            else
            {
                fprintf(stderr,"Choose --scheduler compare, sequential, parallel, original, or late-timeline.\n");
                return 2;
            }
        }
        else
        {
            char *end;long parsed=strtol(value,&end,10);
            if(end==value||*end||parsed<0||parsed>GIR_MAX_INPUT)
            {
                fprintf(stderr,"Invalid value '%s' for %s. Maximum task count is %d.\n",value,flag,GIR_MAX_INPUT);
                return 2;
            }
            if(strcmp(flag,"--cross-percent")==0||strcmp(flag,"--failure-percent")==0)
            {
                if(parsed>100)return 2;
                if(strcmp(flag,"--cross-percent")==0)cross_percent=(int)parsed;
                else options.failure_percent=(int)parsed;
                continue;
            }
            if(parsed==0)return 2;
            if(strcmp(flag,"--copies")==0)copies=(int)parsed;
            else if(strcmp(flag,"--runs")==0)runs=(int)parsed;
            else if(strcmp(flag,"--tasks")==0)desired=(int)parsed;
            else if(strcmp(flag,"--min-tasks")==0)min_tasks=(int)parsed;
            else if(strcmp(flag,"--max-tasks")==0)max_tasks=(int)parsed;
            else if(strcmp(flag,"--task-step")==0)task_step=(int)parsed;
            else if(strcmp(flag,"--bins")==0)bins=(int)parsed;
            else if(strcmp(flag,"--cross-predecessors")==0)cross_predecessors=(int)parsed;
            else if(strcmp(flag,"--horizon")==0)options.horizon=(int)parsed;
            else if(strcmp(flag,"--max-repairs")==0)options.max_repairs=(int)parsed;
            else{fprintf(stderr,"Unknown argument: %s\n",flag);return 2;}
        }
    }
    int sweep=min_tasks||max_tasks||task_step;
    if(sweep)
    {
        if(!min_tasks||!max_tasks||!task_step||min_tasks>max_tasks||path||desired||copies!=1)
        {
            fprintf(stderr,"A sweep requires --min-tasks, --max-tasks, and --task-step with min <= max. Use them separately from --tasks, --schedule, and --copies.\n");
            return 2;
        }
        generate=1;
        options.simulate=1;
    }
    if(options.simulate&&!generate)
    {
        fprintf(stderr,"--simulate requires --generate so every task has a runtime distribution.\n");
        return 2;
    }
    char fixture_path[32768];
    if (!generate && !path)
    {
        if (!default_schedule_path(fixture_path, sizeof(fixture_path)))
        {
            fprintf(stderr, "Cannot locate the default schedule. Specify a CSV with --schedule.\n");
            return 2;
        }
        path = fixture_path;
    }

    if(generate && (path||copies!=1))
    {
        fprintf(stderr,"--generate cannot be combined with --schedule or --copies greater than 1.\n");
        return 2;
    }
    if(generate && bins>=1&&bins<=GIR_STATES&&cross_predecessors>(bins>1?bins-1:1))
    {
        fprintf(stderr,"--cross-predecessors must be smaller than --bins when requesting multiple predecessors.\n");
        return 2;
    }

    if (!gerry_make_directory(output_dir))
    {
        fprintf(stderr, "Cannot create output directory %s\n", output_dir);
        return 2;
    }
    char timings_path[32768];
    if (!make_output_path(timings_path, sizeof(timings_path), output_dir, "timings.csv"))
    {
        fprintf(stderr, "Output path is too long\n");
        return 2;
    }
    if (is_input_path(timings_path, path, dependency_path))
    {
        fprintf(stderr, "Choose an output directory separate from the input CSVs\n");
        return 2;
    }
    FILE *timings_csv = fopen(timings_path, "w");
    if (!timings_csv)
    {
        fprintf(stderr, "Cannot write %s\n", timings_path);
        return 2;
    }
    fprintf(timings_csv, "tasks,scheduler,median_initial_ms,median_live_repair_ms,median_total_ms,valid_runs,requested_runs,final_completed,final_deleted,schedule_csv\n");
    BenchmarkConfig config = {
        .options=options, .path=path, .dependency_path=dependency_path, .output_dir=output_dir,
        .timings_csv=timings_csv, .seed=seed, .generate=generate, .bins=bins,
        .cross_percent=cross_percent, .cross_predecessors=cross_predecessors,
        .copies=copies, .runs=runs, .mode=mode, .profile=profile
    };
    int status=0;
    if (sweep)
    {
        for (int count=min_tasks; count<=max_tasks; count+=task_step)
        {
            int result=run_workload(&config, count);
            if (result>status)
                status=result;
            if (result==2)
                break;
        }
    }
    else
        status=run_workload(&config, desired);
    if (fclose(timings_csv)!=0)
    {
        fprintf(stderr, "Cannot finish writing %s\n", timings_path);
        return 2;
    }
    printf("Timings CSV: %s\nSchedule CSV directory: %s\n",timings_path,output_dir);
    return status;
}

static int run_workload(const BenchmarkConfig *config, int desired)
{
    GirInput input={0};char error[256]={0};
    if(config->generate)
    {
        if(!gir_generate_input(desired?desired:300,config->seed,config->bins,config->cross_percent,
                               config->cross_predecessors,&input))
        {
            fprintf(stderr,"Cannot generate tasks. Choose 1 to %d bins and up to %d tasks.\n",GIR_STATES,GIR_MAX_INPUT);
            return 2;
        }
    }
    else
    {
        int copies=config->copies;
        if(desired)
        {
            GirInput base={0};if(gir_load_csv(config->path,1,&base,error,sizeof(error))<0){fprintf(stderr,"%s\n",error);return 2;}
            copies=(desired+base.count-1)/base.count;gir_free_input(&base);
        }
        if(gir_load_csv(config->path,copies,&input,error,sizeof(error))<0){fprintf(stderr,"%s\n",error);return 2;}
        if(desired)input.count=desired;
    }
    int generated_extra=input.dependency_count;
    if(config->dependency_path&&gir_load_dependencies(config->dependency_path,&input,error,sizeof(error))<0)
    {
        fprintf(stderr,"%s\n",error);
        gir_free_input(&input);
        return 2;
    }
    int result=run_benchmark(config,input,generated_extra);
    gir_free_input(&input);
    return result;
}

static int run_benchmark(const BenchmarkConfig *config, GirInput input, int generated_extra)
{
    GirOptions options=config->options;
    int runs=config->runs, mode=config->mode, profile=config->profile;
    double *samples=calloc((size_t)runs*3*COMPARE,sizeof(*samples));
    GirResult final[COMPARE]={{0}};
    BenchmarkTimes times[COMPARE]={0};
    char schedule_names[COMPARE][64]={{0}};
    int export_failed=0;
    int first=mode==COMPARE?SEQUENTIAL:mode,last=mode==COMPARE?LATE_TIMELINE:mode,status=0;
    FederationExecutor *executor=NULL;
    double pool_startup_ms=0,pool_shutdown_ms=0;
    if(!samples)
    {
        fprintf(stderr,"Cannot allocate benchmark samples\n");
        return 2;
    }
    for(int kind=0;kind<COMPARE;++kind)
    {
        times[kind].initial=samples+(size_t)(3*kind)*runs;
        times[kind].live=times[kind].initial+runs;
        times[kind].total=times[kind].live+runs;
    }
    if(mode==COMPARE||uses_workers(mode))
    {
        int64_t started=scheduler_clock_tick();
        executor=federation_executor_create(1);
        pool_startup_ms=scheduler_elapsed_ms(started,scheduler_clock_tick(),scheduler_clock_frequency());
        if(!executor)
        {
            fprintf(stderr,"Cannot start the federation worker pool\n");
            free(samples);return 2;
        }
    }
    if(profile)
        fprintf(stderr,"Benchmarking %d tasks over %d runs.\n",input.count,runs);
    for(int run=0;run<runs;++run)
    {
        GirPlan plans[PLAN_COUNT]={{0}};
        GirResult initial[PLAN_COUNT]={{0}};
        if(options.simulate)
        {
            const char *const layout_names[] = {"Binned", "OG Sequential", "Late Timeline"};
            int first_layout = mode==ORIGINAL ? ORIGINAL_PLAN :
                               mode==LATE_TIMELINE ? LATE_TIMELINE_PLAN : BINNED_PLAN;
            int last_layout = mode==COMPARE ? LATE_TIMELINE_PLAN : first_layout;
            for(int layout=first_layout;layout<=last_layout;++layout)
            {
                GirOptions initial_options=options;
                initial_options.simulate=0;
                initial_options.original_order=layout==ORIGINAL_PLAN;
                initial_options.single_timeline=initial_options.late_timeline=layout==LATE_TIMELINE_PLAN;
                GirResult *plan_result=&initial[layout];
                FederationExecutor *initial_executor=initial_options.single_timeline?executor:NULL;
                int result=gir_run(&input,&initial_options,initial_executor,plan_result,NULL,NULL,&plans[layout]);
                if(result||!plans[layout].rows)
                {
                    fprintf(stderr,"%s initial schedule failed validation on run %d: completed=%d/%d deleted=%d remaining=%d errors=%d\n",
                            layout_names[layout],run+1,plan_result->completed,input.count,
                            plan_result->deleted,plan_result->remaining,plan_result->errors);
                    print_violations(stderr,plan_result);
                    gir_free_plan(&plans[layout]);
                    status=1;
                }
            }
        }
        for(int order=first;order<=last;++order)
        {
            int kind=mode==COMPARE&&run%2?last-order:order;
            int layout=kind==ORIGINAL ? ORIGINAL_PLAN :
                       kind==LATE_TIMELINE ? LATE_TIMELINE_PLAN : BINNED_PLAN;
            if(options.simulate&&!plans[layout].rows)
                continue;
            GirOptions run_options=options;
            run_options.original_order=layout==ORIGINAL_PLAN;
            run_options.single_timeline=run_options.late_timeline=layout==LATE_TIMELINE_PLAN;
            FILE *schedule=NULL;
            char schedule_path[32768];
            if (run == runs - 1)
            {
                snprintf(schedule_names[kind], sizeof(schedule_names[kind]), "%d-%s-schedule.csv",
                         input.count, scheduler_slugs[kind]);
                if (make_output_path(schedule_path, sizeof(schedule_path), config->output_dir,
                                     schedule_names[kind]) &&
                    !is_input_path(schedule_path, config->path, config->dependency_path))
                    schedule=fopen(schedule_path,"w");
                if (!schedule)
                {
                    fprintf(stderr,"Cannot write schedule %s in %s\n",schedule_names[kind],config->output_dir);
                    schedule_names[kind][0]='\0';
                    export_failed=1;
                }
            }
            int result=gir_run(&input,&run_options,uses_workers(kind)?executor:NULL,&final[kind],schedule,
                               options.simulate?&plans[layout]:NULL,NULL);
            if (schedule)
            {
                int close_failed=fclose(schedule)!=0;
                if (close_failed || final[kind].schedule_export_failed)
                {
                    fprintf(stderr,"Cannot finish writing %s\n",schedule_path);
                    export_failed=1;
                }
                if (result || close_failed || final[kind].schedule_export_failed)
                {
                    remove(schedule_path);
                    schedule_names[kind][0]='\0';
                }
            }
            BenchmarkTimes *timing=&times[kind];
            timing->final_initial=initial[layout].schedule_ms;
            if(result)
            {
                fprintf(stderr,"%s failed validation: completed=%d/%d deleted=%d remaining=%d errors=%d%s\n",
                        scheduler_names[kind],final[kind].completed,input.count,final[kind].deleted,
                        final[kind].remaining,final[kind].errors,
                        final[kind].dependency_deadlock?" (cross-bin dependency deadlock)":"");
                print_violations(stderr,&final[kind]);
                status=1;
            }
            else
            {
                int sample=timing->valid++;
                timing->initial[sample]=options.simulate?timing->final_initial:final[kind].schedule_ms;
                timing->live[sample]=final[kind].schedule_ms;
                timing->total[sample]=timing->final_initial+final[kind].schedule_ms;
            }
        }
        for(int layout=0;layout<PLAN_COUNT;++layout)
            gir_free_plan(&plans[layout]);
        if(profile)
            fprintf(stderr,"Completed run %d/%d.\n",run+1,runs);
    }
    if(executor)
    {
        int64_t started=scheduler_clock_tick();
        federation_executor_destroy(executor);
        pool_shutdown_ms=scheduler_elapsed_ms(started,scheduler_clock_tick(),scheduler_clock_frequency());
    }
    if(config->generate)
    {
        int cross_tasks=0;
        for(int i=0;i<input.count;++i)
            cross_tasks+=input.tasks[i].required_mask!=(1<<input.tasks[i].bin);
        printf("Seeded GERRY workload | seed=%" PRIu32 " | tasks=%d | bins=%d | cross-bin links=%d across %d tasks | horizon=%d | runs=%d\n",
               config->seed,input.count,config->bins,cross_tasks+generated_extra,cross_tasks,options.horizon,runs);
    }
    else
        printf("Reference GERRY iterative repair | CSV=%s | tasks=%d | horizon=%d | runs=%d\n",config->path,input.count,options.horizon,runs);
    if(config->dependency_path)
        printf("Extra dependencies | CSV=%s | constraints=%d\n",config->dependency_path,input.dependency_count-generated_extra);
    if(options.simulate)
        printf("Runtime simulation | seed=%" PRIu32 " | first-attempt failure chance=%d%%\n",options.simulation_seed,options.failure_percent);
    if(mode==COMPARE||uses_workers(mode))
        printf("One worker pool reused across %d benchmark trials: startup=%.6f ms shutdown=%.6f ms\n",runs,pool_startup_ms,pool_shutdown_ms);
    if(options.simulate)
    {
        printf("Sequential and Parallel share a binned initial plan. OG Sequential builds one ordered plan.\n");
        if(mode==COMPARE||mode==LATE_TIMELINE)
            printf("Late Timeline uses parallel workers and aims to reserve each slot two time units before its latest legal start.\n");
        printf("Total is the per-run sum of initial scheduling and live repair. Federation counts are from the last live run.\n");
        printf("Scheduler            median initial ms  median live ms  median total ms  valid runs  completed  deleted  remaining  errors  federations  defederations");
    }
    else
        printf("Scheduler            median initial ms  valid runs  completed  deleted  remaining  errors  federations  defederations");
    for(int size=2;size<=GIR_STATES;++size)
        printf("  %d-bin",size);
    printf("  requests  reused\n");
    for(int kind=first;kind<=last;++kind)
    {
        BenchmarkTimes *timing=&times[kind];
        double initial_ms=0,live_ms=0,total_ms=0;
        printf("%-20s",scheduler_names[kind]);
        if(timing->valid)
        {
            initial_ms=median(timing->initial,timing->valid);
            total_ms=median(timing->total,timing->valid);
            printf(" %17.6f",initial_ms);
            if(options.simulate)
            {
                live_ms=median(timing->live,timing->valid);
                printf(" %15.6f %16.6f",live_ms,total_ms);
            }
        }
        else
        {
            printf(" %17s","n/a");
            if(options.simulate)
                printf(" %15s %16s","n/a","n/a");
        }
        printf(" %6d/%-4d %9d %8d %10d %7d %12d %14d",timing->valid,runs,
               final[kind].completed,final[kind].deleted,final[kind].remaining,final[kind].errors,
               final[kind].federation_joins,final[kind].federation_splits);
        for(int size=2;size<=GIR_STATES;++size)
            printf(" %6d",final[kind].federations_by_size[size]);
        printf(" %9d %7d\n",final[kind].federation_requests,final[kind].federation_reuses);
        write_timing_row(config->timings_csv,input.count,kind,options.simulate,runs,timing,&final[kind],
                         initial_ms,live_ms,total_ms,schedule_names[kind]);
    }
    printf("All runs valid=%s\n",status?"no":"yes");
    for(int kind=first;kind<=last;++kind)
    {
        if(options.simulate&&times[kind].valid)
            printf("%s final sample: initial=%.6f ms live=%.6f ms total=%.6f ms\n",
                   scheduler_names[kind],times[kind].final_initial,final[kind].schedule_ms,
                   times[kind].final_initial+final[kind].schedule_ms);
        int64_t scans=0,moves=0,waits=0,resources=0,states=0,retries=0,nodes=0;
        int64_t observations=0,failures=0;
        for(int s=0;s<4;++s)
        {
            GirWorkerResult *w=&final[kind].workers[s];
            scans+=w->scans;moves+=w->moves;waits+=w->waits;resources+=w->resource_helpers;
            states+=w->state_helpers;retries+=w->retries;nodes+=w->timeline_nodes;
            observations+=w->observations;failures+=w->simulated_failures;
        }
        printf("%s: conflict scans=%" PRId64 " moves=%" PRId64 " waits=%" PRId64 " resource helpers=%" PRId64 " state helpers=%" PRId64 " retries=%" PRId64 " timeline-node visits=%" PRId64 " power moves=%d\n",scheduler_names[kind],scans,moves,waits,resources,states,retries,nodes,final[kind].power_moves);
        printf("  Final run: %s=%.6f ms %s=%.6f ms validation=%.6f ms schedule ready=%.6f ms cleanup=%.6f ms peak power=%" PRId64 " W\n",
               uses_workers(kind)?"coordinator setup":"setup",final[kind].setup_ms,
               kind==LATE_TIMELINE?"worker setup/repair/reservations":
               uses_workers(kind)?"worker setup/repair/power":"repair/power",
               final[kind].repair_ms,final[kind].validation_ms,final[kind].schedule_ms,final[kind].cleanup_ms,final[kind].peak_power);
        if(kind==LATE_TIMELINE)
            printf("  Shared timeline: moves=%d peak concurrent input tasks=%" PRId64 "\n",
                   final[kind].timeline_moves,final[kind].peak_timeline_tasks);
        printf("  Dynamic federation: joins=%d splits=%d largest group=%d bins\n",
               final[kind].federation_joins,final[kind].federation_splits,final[kind].max_federation_bins);
        printf("  Task drops in this phase: deadline=%d missing predecessor=%d\n",
               final[kind].deadline_drops,final[kind].dependency_drops);
        if(options.simulate)
            printf("  Simulated observations=%" PRId64 " first-attempt failures=%" PRId64 "\n",observations,failures);
        if(uses_workers(kind))
            printf("  Worker dispatches=%d\n",final[kind].rounds);
        if(profile&&uses_workers(kind))
        {
            const GirResult *r=&final[kind];
            printf("  Dispatch to first worker=%.6f ms worker setup span=%.6f ms worker span=%.6f ms last worker to return=%.6f ms\n",
                   r->dispatch_to_first_ms,r->worker_setup_span_ms,r->worker_span_ms,r->last_to_return_ms);
        }
        for(int s=0;s<4;++s)if(final[kind].workers[s].mask)
        {
            printf("  scope=%u thread=%" PRIu64 " input_tasks=%d repair_steps=%d %s=%.6f ms\n",final[kind].workers[s].mask,final[kind].workers[s].thread_id,final[kind].workers[s].tasks,final[kind].workers[s].rounds,kind==LATE_TIMELINE?"reservation_check_and_wait":"power_check_and_wait",final[kind].workers[s].power_ms);
            if(profile)
            {
                const GirWorkerResult *w=&final[kind].workers[s];
                if(uses_workers(kind))
                    printf("    Worker start after dispatch=%.6f ms worker setup=%.6f ms worker elapsed=%.6f ms\n",
                           w->job_offset_ms,w->setup_ms,w->job_elapsed_ms);
                printf("    Local repair=%.6f ms (timeline rebuilds=%.6f ms conflict scans=%.6f ms other=%.6f ms)\n",
                       w->repair_ms,w->timeline_ms,w->detect_ms,w->repair_ms-w->timeline_ms-w->detect_ms);
            }
        }
    }
    free(samples);
    return export_failed ? 2 : status;
}
#endif
