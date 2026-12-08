# GERRY Late Timeline Sweep

Build and run the four-scheduler comparison on Jetson Linux using a C compiler and GNU Make. The scheduler uses CPU threads and requires no CUDA installation beyond what may already be on your device.

## Build and run on the Jetson

```sh
make -j2
./build/gerry --min-tasks 5 --max-tasks 75 --task-step 5 \
  --seed 71 --sim-seed 10 --runs 5 --output-dir build/results
```

If the compiler or Make is missing on JetPack, install the `build-essential` package. Use `make CC=clang` if you prefer Clang.

The default comparison includes Sequential, Parallel, OG Sequential, and Late Timeline. Add `--scheduler late-timeline` to run that mode alone. The sweep generates and simulates each size automatically. Increase `--max-tasks` to extend the sweep.

The command writes `build/results/timings.csv` and one final-schedule CSV per scheduler and task count. Timing values are in milliseconds. Each schedule reflects the final trial. To graph the timing CSV with Python and Matplotlib, run `python3 graph_timings.py` from the project root. The MATLAB function `graph_timings` can open the same CSV.

Linux profiling uses a monotonic clock for elapsed time and a per-thread CPU clock for CPU time. Raw hardware cycle counts are marked unavailable on Linux.

## Put the project in Git

Create an empty remote repository in your Git hosting service. From this folder, commit the source and attach that remote. Replace the placeholder with your repository URL.

```sh
git add .
git commit -m "Add Jetson Late Timeline Sweep"
git remote add origin YOUR_REPOSITORY_URL
git push -u origin main
```

On the Jetson, clone the repository and run the build commands above.

```sh
git clone YOUR_REPOSITORY_URL
cd YOUR_REPOSITORY_NAME
```
