function fig = graph_timings(csvFile)
%GRAPH_TIMINGS Plot the three median timing columns in a GERRY sweep CSV.
%   graph_timings opens a file picker.
%   graph_timings("path/to/timings.csv") reads the specified file.

    fig = [];
    if nargin == 0
        [fileName, folder] = uigetfile("*.csv", "Select a GERRY timing CSV");
        if isequal(fileName, 0)
            return
        end
        csvFile = fullfile(folder, fileName);
    end

    metrics = ["median_initial_ms", "median_live_repair_ms", "median_total_ms"];
    titles = ["Initial scheduling", "Live repair", "Total scheduling"];
    opts = detectImportOptions(csvFile, "Delimiter", ",");
    required = ["tasks", "scheduler", metrics];
    if ~all(ismember(required, string(opts.VariableNames)))
        error("graph_timings:InvalidCSV", "Select the timings.csv file from a GERRY sweep.");
    end
    opts = setvartype(opts, ["tasks", metrics], "double");
    opts = setvartype(opts, "scheduler", "string");
    data = sortrows(readtable(csvFile, opts), "tasks");
    if isempty(data)
        error("graph_timings:EmptyCSV", "The CSV contains no timing rows.");
    end

    schedulers = unique(data.scheduler, "stable");
    markers = ["o", "s", "^", "d"];
    colors = lines(numel(schedulers));
    fig = figure("Name", "GERRY scheduling timings", "Color", "w", ...
                 "Position", [100 100 1250 420]);
    layout = tiledlayout(fig, 1, 3, "TileSpacing", "compact", "Padding", "compact");
    for metric = 1:numel(metrics)
        ax = nexttile(layout);
        hold(ax, "on");
        values = data.(metrics(metric));
        for i = 1:numel(schedulers)
            selected = data.scheduler == schedulers(i);
            marker = markers(mod(i - 1, numel(markers)) + 1);
            plot(ax, data.tasks(selected), values(selected), ...
                 "Color", colors(i,:), "Marker", marker, "LineWidth", 1.5, ...
                 "DisplayName", schedulers(i));
        end
        if ~any(isfinite(values))
            text(ax, 0.5, 0.5, "No timing samples", "Units", "normalized", ...
                 "HorizontalAlignment", "center");
        end
        if metric == 1
            key = legend(ax, "Orientation", "horizontal");
            key.Layout.Tile = "south";
        end
        title(ax, titles(metric));
        grid(ax, "on");
    end
    xlabel(layout, "Number of tasks");
    ylabel(layout, "Median time (ms)");
end
