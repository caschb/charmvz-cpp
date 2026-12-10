# CharmVZ-vis

Visualization and analysis library for [CharmVZ](https://github.com/caschb/charmvz-cpp) Parquet trace data. Edit this README directly in Markdown.

## Quick Start

``` python
import charmvz_vis as cv

# Load a trace dataset produced by the charmvz C++ pipeline
ds = cv.TraceDataset("./output/")
print(ds)  # TraceDataset('output', 64 PEs, 12.345s)

# Time Profile — stacked area of EP time usage over the run
fig = cv.time_profile(ds, bin_width_us=500_000)
fig.savefig("time_profile.png", dpi=150)

# Usage Profile — work distribution per PE
fig = cv.usage_profile(ds)

# Entry Method Profile — ranked horizontal bars
fig = cv.ep_profile(ds)

# Execution time histogram
fig = cv.execution_time_histogram(ds, n_bins=50)

# Communication per PE
fig = cv.comm_per_pe(ds, metric="sent_msgs")

# Find bottleneck PEs
fig = cv.extrema_analysis(ds, attribute="most_idle_time", k=5)
```

## Installation

``` bash
# From the charmvz-viz directory:
python3 -m venv .venv
source .venv/bin/activate
python -m pip install -e . pytest ruff
```

## Available Visualizations

| Function | Description |
|----|----|
| `time_profile()` | Stacked area chart of EP time vs. time bins |
| `usage_profile()` | Stacked bar chart of EP time per PE |
| `ep_profile()` | Ranked horizontal bars of selected recorded execution shares |
| `execution_time_histogram()` | Histogram of execution durations |
| `message_size_histogram()` | Histogram of message sizes |
| `comm_per_pe()` | Bar chart of communication metrics per PE |
| `extrema_analysis()` | Outlier identification and ranking |
| `memory_usage()` | Application-triggered runtime memory samples |
| `user_stats_over_time()`, `user_stats_per_pe()` | Application-statistic views |
| `chare_duration_comparison()`, `chare_frequency_comparison()`, `chare_activity_heatmap()` | Chare-level comparisons |
| `timeline_overview()` | Per-PE activity overview |
| `percent_imbalance()`, `paper_percent_imbalance()` | Load-imbalance curves |
| `timeline_with_imbalance()`, `timeline_with_paper_imbalance()` | Combined timeline and imbalance views |
| `noise_timeline()` | Stacked bar chart of detected noise over time |

## Analysis Utilities

``` python
# Per-PE utilization metrics
util_df = cv.per_pe_utilization(ds)

# Load imbalance score (coefficient of variation)
score = cv.load_imbalance_score(ds)

# Noise Miner: clusters of recurring interruptions to execution
clusters = cv.noise_miner(ds, quantum_us=4000)
```

The Noise Miner reports one row per cluster of recurring noise, with its median
duration, the PEs affected, the occurrence count, the median interval between
occurrences on one PE, and a heuristic label for the likely source. Two signals
feed it: executions running longer than the median for their own entry method,
and wall-clock time covered by neither an execution nor an idle interval.
`noise_occurrences()` returns the individual events behind a cluster.

## Memory and speed

Every function in `charmvz_vis.__all__` runs within a 2 GiB cgroup limit on two
ChaNGa traces, with the default 32 threads: 20 PEs with 88.5M executions and
55.9M messages (3.7 GB of Parquet), and 80 PEs with 235.7M executions and
141.8M messages (9.9 GB). Apart from the cases listed under "Not bounded",
memory grows with the thread count rather than with the trace.

### How

Two engines run the queries (`charmvz_vis.engine`).

- DuckDB runs every query that scans `execution` or `message`: binned loads,
  the sums and counts per PE, entry method and chare, the histograms, the
  paper imbalance and the Noise Miner. These functions take between a ninth
  and four fifths of the time they did on polars' streaming engine, and the
  largest peak on the larger trace fell from an OOM kill to 1336 MiB.
- Polars runs the rest on its streaming engine (`charmvz_vis.engine.collect`),
  whatever `POLARS_ENGINE_AFFINITY` or `pl.Config` say: the small tables, the
  work on aggregated results, and the lazy frames `TraceDataset` hands out.
  Its frames are what the package returns. The in-memory engine materialises
  the whole filtered scan before aggregating.
- Queries run one at a time on the dataset's own DuckDB connection. A cursor
  per query would allow concurrent callers, but each new cursor parses the
  Parquet footers again: 160 ms a query against 25 ms on a 7 GB table.
- Aggregations group executions by integer keys (`ep_id`, `pe_id`, bin
  index) and join entry-method and chare names onto the small result. A name
  string carried through a scan of every execution is enough to push a
  streaming aggregation past 2 GiB.
- Binned loads sum the spans inside a single bin as they are and split only
  the few that cross a bin boundary.
- Histograms count bins in SQL, reproducing `np.histogram`'s bin edges and
  index arithmetic; the durations never reach numpy.
- The Noise Miner takes each entry method's median from per-duration counts
  and merges executions with idle intervals one PE at a time.
- The paper imbalance counts each execution once, in the bucket between the
  two sampled time points around its start, instead of cross-joining every
  execution with every time point.

Loading both engines costs memory on some of the light functions: the chare
comparisons and `extrema_analysis` peak 20 to 140 MiB higher than on polars
alone, because polars is still imported and a 32-thread DuckDB scan has its
own working set.

DuckDB's own default memory limit assumes it owns the process (80% of the
memory available). The package halves it, since polars, numpy and matplotlib
hold about 350 MiB before any query: with the default, the Noise Miner was
OOM-killed under a 1 GiB limit that it fits in with the halved one (967 MiB on
the smaller trace).

The `tools/compare_dumps.py` comparison found every table and every plotted
value equal between the polars-only implementation and this one (whole numbers
exactly, other floats within a relative 1e-9) on both traces above and on an
20-PE, 21.1M-execution LeanMD trace. The one difference is deliberate:
`extrema_analysis(attribute="active_entry_methods")` now orders PEs that tie
by PE id, where the order used to change from run to run.

### Knobs

Both engines' working sets are roughly `threads x row groups in flight x
projected row-group bytes`, plus the aggregate being built, plus what the
allocator keeps after a query ends.

| Variable | Effect |
|----|----|
| `CHARMVZ_DUCKDB_THREADS` | DuckDB's thread count, every core by default. Fewer threads trade time for memory: with DuckDB's own memory default, 8 threads instead of 32 took `per_pe_utilization` on the 235.7M-execution trace from 853 to 656 MiB and from 0.6 to 1.1 s |
| `CHARMVZ_DUCKDB_MEMORY_LIMIT` | DuckDB's `memory_limit` (for example `1GB`), by default half of DuckDB's own default, so 40% of the memory available to the process, cgroup limit included. A target for its buffers, not a bound on the process |
| `POLARS_MAX_THREADS` | Polars' thread pool size, fixed when polars is imported. It matters for a caller's own queries on the frames `TraceDataset` hands out: a two-column aggregation over 88.5M rows peaked at 941 MiB with 32 threads, 475 with 8, 267 with 2 |
| `POLARS_ROW_GROUP_PREFETCH_SIZE` | Row groups read ahead per polars scan. `charmvz_vis` sets it to 2 for the duration of each of its own polars queries unless it is already set (941 to 633 MiB in the same aggregation); 1 is no better. This changes `os.environ` for the whole process while a query runs |
| `POLARS_TEMP_DIR` | Where both engines spill; the system temporary directory when unset. Point it at a disk: data spilled to a tmpfs is charged to memory |
| `_RJEM_MALLOC_CONF` | jemalloc settings for polars; only read when polars is imported. `dirty_decay_ms:0,muzzy_decay_ms:0` returns freed pages at once instead of keeping them for the next query, at some cost in time. Not set by the package |

### Not bounded

- The Noise Miner's idle-gap sweep and the paper imbalance with explicit
  `time_points_us` hold one PE's executions at a time (4.8M rows on the
  smaller trace). So does the paper imbalance with the default points when
  start times are so large that rounding makes neighbouring points coincide.
- The Noise Miner's exact medians hold one row per distinct (entry method,
  duration) pair: 19,799 on the smaller trace, but a trace whose durations
  are nearly all distinct holds one per execution.
- `bin_loads` splits boundary-crossing spans, of which there are about total
  busy time divided by the bin width. Keep `bin_width_us` at 1000 or above on
  long runs.
- `noise_occurrences()` returns every occurrence of every reported cluster.
- `memory_usage()` and `user_stats_*()` load their whole (application-sampled)
  table.
- Per-PE plots and `per_interval_utilization()` grow with the number of PEs
  (and bins) by design.
- DuckDB's memory limit does not bound whole-table sorts, window functions or
  ASOF joins: written that way, the idle-gap sweep and the explicit-point
  imbalance were OOM-killed under a limit DuckDB had detected, which is why
  both run one PE at a time. New queries of that shape should do the same.

### Checking it

`tools/constrained_viz.sh LIMIT TRACE_DIR [FUNCTION...]` runs each entry
point alone under a cgroup memory limit with swap off, one after another, and
prints its anon and page-cache peaks (from `tools/memprobe.py`) or the OOM
kill. Set `POLARS_TEMP_DIR` to a directory on disk first; the script refuses
a tmpfs. `tools/dump_tables.py` and `tools/compare_dumps.py` dump the data
behind every table and plot and compare two dumps, for checking that a change
leaves results alone; the comparison exits non-zero if an item differs or
exists on one side only.

``` bash
export POLARS_TEMP_DIR=/scratch/$USER/charmvz
tools/constrained_viz.sh 2G /path/to/trace
```

Wall time and anon peak (MiB) at 2G with 32 threads, one run each, polars
1.39.3 alone ("before") against polars 1.39.3 with DuckDB 2.0.1 ("now").
The explicit-points case has no earlier measurement. These measurements
describe the tested traces and implementation; the resident-state limits above
still apply.

| Case | 88.5M: before | 88.5M: now | 235.7M: before | 235.7M: now |
|---|---|---|---|---|
| `per_pe_utilization` | 0.7 s / 694 | 0.2 s / 681 | 1.7 s / 801 | 0.5 s / 827 |
| `per_interval_utilization` | 1.3 s / 947 | 0.4 s / 872 | 3.5 s / 1182 | 1.1 s / 1013 |
| `load_imbalance_score` | 0.7 s / 680 | 0.2 s / 712 | 1.7 s / 816 | 0.5 s / 830 |
| `noise_miner` | 5.0 s / 1771 | 3.2 s / 962 | 13.0 s / 2038 | 10.7 s / 1305 |
| `noise_occurrences` | 4.5 s / 1841 | 3.4 s / 969 | 12.7 s / 2037 | 10.8 s / 1327 |
| `time_profile` | 1.6 s / 1416 | 0.5 s / 874 | 4.1 s / 2032 | 1.2 s / 1019 |
| `usage_profile` | 0.9 s / 802 | 0.4 s / 759 | 2.3 s / 1640 | 0.9 s / 899 |
| `ep_profile` | 1.1 s / 688 | 0.2 s / 669 | 2.4 s / 837 | 0.4 s / 715 |
| `execution_time_histogram` | 1.8 s / 924 | 0.4 s / 682 | 4.5 s / 1088 | 0.8 s / 724 |
| `message_size_histogram` | 1.8 s / 665 | 0.4 s / 627 | 4.5 s / 704 | 0.5 s / 649 |
| `comm_per_pe` | 0.8 s / 527 | 0.1 s / 506 | 2.1 s / 563 | 0.1 s / 530 |
| `extrema_analysis` | 0.8 s / 668 | 0.3 s / 801 | 1.8 s / 827 | 0.6 s / 836 |
| `noise_timeline` | 4.9 s / 1832 | 3.3 s / 1149 | 13.1 s / 2038 | 10.5 s / 1336 |
| `memory_usage` | 0.0 s / 339 | 0.0 s / 353 | 0.1 s / 338 | 0.0 s / 353 |
| `user_stats_over_time` | 0.1 s / 345 | 0.1 s / 350 | 0.1 s / 352 | 0.1 s / 354 |
| `user_stats_per_pe` | 0.1 s / 341 | 0.1 s / 357 | 0.1 s / 347 | 0.1 s / 358 |
| `chare_duration_comparison` | 1.5 s / 722 | 0.5 s / 810 | 3.9 s / 879 | 1.0 s / 848 |
| `chare_frequency_comparison` | 1.2 s / 663 | 0.3 s / 803 | 2.9 s / 820 | 0.7 s / 855 |
| `chare_activity_heatmap` | 0.8 s / 814 | 0.3 s / 854 | 2.1 s / 1653 | 0.7 s / 914 |
| `timeline_overview` | 1.7 s / 1584 | 0.5 s / 969 | OOM-killed | 1.3 s / 1060 |
| `percent_imbalance` | 1.4 s / 948 | 0.5 s / 986 | 3.5 s / 1185 | 1.1 s / 999 |
| `paper_percent_imbalance` | 1.8 s / 1481 | 0.3 s / 761 | 4.7 s / 1835 | 0.6 s / 800 |
| `timeline_with_imbalance` | 3.0 s / 1570 | 0.9 s / 1000 | OOM-killed | 2.3 s / 1062 |
| `timeline_with_paper_imbalance` | 3.5 s / 1656 | 0.7 s / 979 | OOM-killed | 1.8 s / 1069 |
| `time_profile`, PE 0, first 10% | 0.2 s / 555 | 0.2 s / 621 | 0.5 s / 666 | 0.2 s / 634 |
| `paper_percent_imbalance`, explicit points | - | 1.6 s / 1209 | - | 4.6 s / 1006 |

The baseline of about 350 MiB is the interpreter with polars, DuckDB, numpy
and matplotlib loaded.

## Running Tests

``` bash
pytest
```

### Entry Method Profile API change

`ep_profile` now draws horizontal bars and no longer accepts `donut`. Remove
that keyword from callers. The nineteen plotting exports are unchanged. Methods
rank by summed stored `wall_duration_us`, with ascending EP ID breaking ties.
PE and overlapping-window filters select rows without clipping their durations;
idle is excluded. Percentages divide by all selected execution duration, including
`Other`, which is placed last. The default figure is 12 by 7 inches; names wrap
beside the bars and the total recorded duration appears below the chart. Empty
selections and zero totals display an explicit message. Positive shares below
0.1% display `<0.1%`.
