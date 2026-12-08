import argparse
import csv
from pathlib import Path

import matplotlib

matplotlib.use("Agg")
import matplotlib.pyplot as plt
from matplotlib.ticker import MaxNLocator


METRICS = {
    "median_initial_ms": "Initial scheduling",
    "median_live_repair_ms": "Live repair",
    "median_total_ms": "Total scheduling",
}


def main():
    parser = argparse.ArgumentParser(description="Plot scheduling timings from a sweep CSV.")
    default_csv = Path(__file__).resolve().parent / "build" / "results" / "timings.csv"
    parser.add_argument("csv", nargs="?", type=Path, default=default_csv)
    parser.add_argument("--output", type=Path, help="PNG destination (default: next to the CSV)")
    args = parser.parse_args()
    output = args.output or args.csv.with_name("timings-chart.png")
    if output.resolve() == args.csv.resolve() or output.suffix.lower() != ".png":
        parser.error("--output must be a PNG path separate from the input CSV")

    try:
        with args.csv.open(newline="", encoding="utf-8-sig") as source:
            reader = csv.DictReader(source)
            required = {"tasks", "scheduler", *METRICS}
            if not required.issubset(reader.fieldnames or ()):
                parser.error("expected a timing CSV from GERRY-Schedule-Sweep")
            rows = sorted(reader, key=lambda row: int(row["tasks"]))
    except (OSError, ValueError) as error:
        parser.error(str(error))

    schedulers = list(dict.fromkeys(row["scheduler"] for row in rows))
    figure, axes = plt.subplots(1, len(METRICS), figsize=(12, 4.2), sharex=True,
                                layout="constrained")
    legend = {}
    markers = ("o", "s", "^", "D")
    for axis, (column, title) in zip(axes, METRICS.items()):
        for index, scheduler in enumerate(schedulers):
            points = [(int(row["tasks"]), float(row[column])) for row in rows
                      if row["scheduler"] == scheduler and row[column]]
            if points:
                counts, times = zip(*points)
                line, = axis.plot(counts, times, marker=markers[index % len(markers)],
                                  markersize=4, color=f"C{index}", label=scheduler)
                legend[scheduler] = line
        axis.set(title=title, xlabel="Number of tasks", ylabel="Median time (ms)")
        axis.xaxis.set_major_locator(MaxNLocator(nbins=6, integer=True))
        axis.grid(axis="y", alpha=0.25)
        if not axis.lines:
            axis.text(0.5, 0.5, "No timing samples", ha="center", va="center",
                      transform=axis.transAxes)

    if legend:
        figure.legend(legend.values(), legend.keys(), loc="outside lower center",
                      ncols=len(legend), frameon=False)
    figure.savefig(output, dpi=160)
    print(output.resolve())


if __name__ == "__main__":
    main()
