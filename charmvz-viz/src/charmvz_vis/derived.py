"""Derived table computations that bridge entity tables to visualization needs.

The C++ pipeline writes normalized entity tables (Execution, Message, etc.).
Many visualizations expect a denormalized ``entry_spans`` table with EP names
joined in, durations pre-computed, etc.  This module produces those derived
tables as Polars LazyFrames so that predicate pushdown still applies.
"""

from __future__ import annotations

from typing import TYPE_CHECKING, Literal, Sequence, TypeVar

import numpy as np
import polars as pl

from . import engine
from .engine import collect
from .filters import apply_filters

if TYPE_CHECKING:
    import duckdb

    from .dataset import TraceDataset


def compute_entry_spans(
    ds: TraceDataset,
    pes: Sequence[int] | None = None,
    time_range: tuple[int, int] | None = None,
) -> pl.LazyFrame:
    """Build the ``entry_spans`` derived table.

    This is the most-used derived table.  It joins Execution with EntryMethod
    (for EP and chare names) and applies PE / time-range filters.

    Returns
    -------
    LazyFrame with columns:
        pe_id, event, ep_id, ep_name, collection_id, chare_name,
        start_time_us, end_time_us, wall_duration_us,
        cpu_duration_us, queue_wait_us,
        src_pe, msg_len, recv_time_us, instance_id,
        papi_delta_0..5
    """
    exec_lf = apply_filters(
        ds.execution,
        pes=pes,
        time_range=time_range,
        pe_col="pe_id",
        start_col="start_time_us",
        end_col="end_time_us",
    )

    # Join with entry_method for EP name and chare info
    em_lf = ds.entry_method.select(
        "ep_id",
        pl.col("name").alias("ep_name"),
        "collection_id",
    )

    # Join with chare_collection for chare name
    cc_lf = ds.chare_collection.select(
        "collection_id",
        pl.col("name").alias("chare_name"),
    )

    spans = (
        exec_lf
        .join(em_lf, on="ep_id", how="left")
        .join(cc_lf, on="collection_id", how="left")
    )

    return spans


def execution_rows(
    ds: TraceDataset,
    pes: Sequence[int] | None = None,
    time_range: tuple[int, int] | None = None,
    columns: Sequence[str] | None = None,
) -> pl.LazyFrame:
    """The filtered ``execution`` scan, without the name joins of entry_spans.

    Aggregate these rows on integer keys and call :func:`attach_names` on the
    result. Joined onto every execution, the name strings are carried through
    the whole scan and are what pushes a streaming aggregation over a large
    trace past a few GiB; joined onto the aggregate they cost nothing.
    ``ep_id`` is the entry_method key, so leaving the join out keeps the same
    rows.
    """
    lf = apply_filters(ds.execution, pes=pes, time_range=time_range)
    return lf if columns is None else lf.select(columns)


def execution_sql(
    ds: TraceDataset,
    pes: Sequence[int] | None = None,
    time_range: tuple[int, int] | None = None,
    columns: str = "*",
    extra: Sequence[str] = (),
) -> str:
    """:func:`execution_rows` as a SQL query, for :func:`charmvz_vis.engine.run`."""
    clause = engine.where(pes=pes, time_range=time_range, extra=extra)
    return f"SELECT {columns} FROM {ds.sql_table('execution')} {clause}"


def idle_sql(
    ds: TraceDataset,
    pes: Sequence[int] | None = None,
    time_range: tuple[int, int] | None = None,
    columns: str = "*",
) -> str:
    """:func:`compute_idle_spans` as a SQL query."""
    clause = engine.where(pes=pes, time_range=time_range)
    return f"SELECT {columns} FROM {ds.sql_table('idle_interval')} {clause}"


def clipped_duration_sql(time_range: tuple[int, int]) -> str:
    """SQL for the span time inside ``time_range``; an open span runs to its end."""
    t_start, t_end = engine.literal(time_range[0]), engine.literal(time_range[1])
    return (
        f"greatest(least(coalesce(end_time_us, {t_end}), {t_end})"
        f" - greatest(start_time_us, {t_start}), 0)"
    )


def distinct_pes(*frames: pl.LazyFrame) -> list[int]:
    """Sorted ``pe_id`` values occurring in any of ``frames``.

    Loops that hold one PE's rows at a time take their PEs from the rows
    themselves: a PE missing from ``processing_element`` still has its rows
    counted, as it would by a single query over the whole table.
    """
    found: set[int] = set()
    for frame in frames:
        found.update(collect(frame.select("pe_id").unique())["pe_id"].to_list())
    return sorted(found)


FrameT = TypeVar("FrameT", pl.DataFrame, pl.LazyFrame)


def attach_names(
    frame: FrameT,
    ds: TraceDataset,
    *,
    ep: bool = False,
    chare: bool = False,
) -> FrameT:
    """Join ``ep_name`` and/or ``chare_name`` onto a frame keyed by ``ep_id``.

    Row order is not preserved; sort afterwards where it matters.
    """
    em_cols = ["ep_id"]
    if ep:
        em_cols.append("ep_name")
    if chare:
        em_cols.append("collection_id")
    em_lf = ds.entry_method.select(
        "ep_id", pl.col("name").alias("ep_name"), "collection_id"
    ).select(em_cols)
    lf = frame.lazy().join(em_lf, on="ep_id", how="left")
    if chare:
        cc_lf = ds.chare_collection.select(
            "collection_id", pl.col("name").alias("chare_name")
        )
        lf = lf.join(cc_lf, on="collection_id", how="left").drop("collection_id")
    return collect(lf) if isinstance(frame, pl.DataFrame) else lf


def compute_idle_spans(
    ds: TraceDataset,
    pes: Sequence[int] | None = None,
    time_range: tuple[int, int] | None = None,
) -> pl.LazyFrame:
    """Filtered idle interval spans."""
    return apply_filters(
        ds.idle_interval,
        pes=pes,
        time_range=time_range,
        pe_col="pe_id",
        start_col="start_time_us",
        end_col="end_time_us",
    )


def compute_message_spans(
    ds: TraceDataset,
    pes: Sequence[int] | None = None,
    time_range: tuple[int, int] | None = None,
) -> pl.LazyFrame:
    """Filtered message spans with target EP name joined.

    Parameters
    ----------
    pes : filter on **source** PE (``src_pe`` column).
    time_range : filter on ``send_time_us``.
    """
    msg_lf = apply_filters(
        ds.message,
        pes=pes,
        time_range=time_range,
        pe_col="src_pe",
        start_col="send_time_us",
        end_col=None,  # point event — no end column
    )

    em_lf = ds.entry_method.select(
        "ep_id",
        pl.col("name").alias("target_ep_name"),
    )

    return msg_lf.join(em_lf, on="ep_id", how="left")


def _bin_bounds(
    spans: pl.LazyFrame,
    bin_width_us: int,
    time_range: tuple[int, int],
    start_col: str,
    end_col: str,
) -> pl.LazyFrame:
    """Add each span's window-clipped bounds and its first and last bin index.

    A span with ``_first_bin_idx > _last_bin_idx`` (zero length, on a bin
    boundary) falls in no bin.
    """
    t_start, t_end = time_range
    return spans.with_columns(
        pl.max_horizontal(pl.col(start_col), pl.lit(t_start)).alias("_clipped_start"),
        pl.min_horizontal(
            pl.col(end_col).fill_null(pl.lit(t_end)),
            pl.lit(t_end),
        ).alias("_clipped_end"),
    ).with_columns(
        (
            (pl.col("_clipped_start") - t_start) // bin_width_us
        ).alias("_first_bin_idx"),
        (
            (pl.col("_clipped_end") - t_start - 1).clip(lower_bound=0) // bin_width_us
        ).alias("_last_bin_idx"),
    )


def _bin_overlap(bin_width_us: int, t_start: int) -> pl.Expr:
    """Part of a multi-bin span inside the bin ``_bin_idx``."""
    bin_start = pl.col("_bin_idx") * bin_width_us + t_start
    return (
        pl.min_horizontal(pl.col("_clipped_end"), bin_start + bin_width_us)
        - pl.max_horizontal(pl.col("_clipped_start"), bin_start)
    ).clip(lower_bound=0)


def bin_spans(
    spans: pl.LazyFrame,
    bin_width_us: int,
    time_range: tuple[int, int],
    start_col: str = "start_time_us",
    end_col: str = "end_time_us",
    duration_col: str = "wall_duration_us",
) -> pl.LazyFrame:
    """Assign spans to time bins, clipping at bin boundaries.

    For each span, computes the contribution (in µs) to every bin it overlaps.
    Use :func:`bin_loads` for sums per bin: this union scans the input twice
    at once, which a large trace cannot afford.

    Returns
    -------
    LazyFrame with all original columns plus:
        ``bin_start`` (int64): start of the bin
        ``bin_contribution_us`` (int64): µs of the span falling in this bin
    """
    t_start = time_range[0]
    result = _bin_bounds(spans, bin_width_us, time_range, start_col, end_col)

    single_bin = result.filter(
        pl.col("_first_bin_idx") == pl.col("_last_bin_idx")
    ).with_columns(
        (pl.col("_first_bin_idx") * bin_width_us + t_start).alias("bin_start"),
        (pl.col("_clipped_end") - pl.col("_clipped_start")).alias("bin_contribution_us"),
    )

    multi_bin = (
        result.filter(pl.col("_first_bin_idx") < pl.col("_last_bin_idx"))
        .with_columns(
            pl.int_ranges(pl.col("_first_bin_idx"), pl.col("_last_bin_idx") + 1).alias(
                "_bin_idx"
            ),
        )
        .explode("_bin_idx")
        .with_columns(
            (pl.col("_bin_idx") * bin_width_us + t_start).alias("bin_start"),
            _bin_overlap(bin_width_us, t_start).alias("bin_contribution_us"),
        )
    )

    combined = pl.concat([single_bin, multi_bin], how="diagonal_relaxed")
    drop_cols = [c for c in combined.collect_schema().names() if c.startswith("_")]
    return combined.drop(drop_cols)


def bin_loads(
    con: duckdb.DuckDBPyConnection,
    spans_sql: str,
    bin_width_us: int,
    time_range: tuple[int, int],
    keys: Sequence[str],
    start_col: str = "start_time_us",
    end_col: str = "end_time_us",
) -> pl.DataFrame:
    """Busy time per ``keys`` and time bin, with :func:`bin_spans`' clipping.

    Equal to grouping ``bin_spans`` on ``keys`` and ``bin_start`` and summing
    ``bin_contribution_us``. ``spans_sql`` is a query yielding ``keys`` and
    the two time columns, for instance :func:`execution_sql`. Spans inside a
    single bin are summed as they are; those crossing a bin boundary are
    split first, and there are at most ``total busy time / bin_width_us`` of
    them (2,941 of 88.5M in a 200-bin ChaNGa run). Very small bin widths make
    that part large.

    Returns
    -------
    DataFrame with columns ``*keys``, ``bin_start``, ``load_us``.
    """
    t_start, t_end = engine.literal(time_range[0]), engine.literal(time_range[1])
    width = engine.literal(bin_width_us)
    k = "".join(f"{key}, " for key in keys)
    bin_start = f"_bin * {width} + {t_start}"
    return engine.run(
        con,
        f"""
        WITH clipped AS NOT MATERIALIZED (
            SELECT {k}
                   greatest({start_col}, {t_start}) AS _cs,
                   least(coalesce({end_col}, {t_end}), {t_end}) AS _ce
            FROM ({spans_sql})
        ),
        -- A span with _first > _last (zero length, on a bin boundary) falls
        -- in no bin.
        bounded AS NOT MATERIALIZED (
            SELECT {k} _cs, _ce,
                   (_cs - {t_start}) // {width} AS _first,
                   greatest(_ce - {t_start} - 1, 0) // {width} AS _last
            FROM clipped
        ),
        parts AS (
            SELECT {k} _first AS _bin, _ce - _cs AS _load
            FROM bounded WHERE _first = _last
            UNION ALL
            SELECT {k} _bin,
                   greatest(least(_ce, {bin_start} + {width}) - greatest(_cs, {bin_start}), 0)
            FROM (
                SELECT {k} _cs, _ce, unnest(range(_first, _last + 1)) AS _bin
                FROM bounded WHERE _first < _last
            )
        )
        SELECT {k} ({bin_start})::BIGINT AS bin_start, sum(_load)::BIGINT AS load_us
        FROM parts GROUP BY ALL
        """,
    )


def _by_chare(ep_totals: pl.LazyFrame, ds: TraceDataset, keys: Sequence[str]) -> pl.LazyFrame:
    """Re-aggregate per-EP sums of every non-key column by chare name.

    Grouping on the name rather than ``collection_id`` keeps two collections
    that share a name merged, as they always were.
    """
    values = [c for c in ep_totals.collect_schema().names() if c not in (*keys, "ep_id")]
    return (
        attach_names(ep_totals, ds, chare=True)
        .group_by(*keys, "chare_name")
        .agg(pl.col(values).sum())
    )


def chare_duration_totals(
    ds: TraceDataset,
    pes: Sequence[int] | None = None,
    time_range: tuple[int, int] | None = None,
) -> pl.LazyFrame:
    """Total clipped execution time grouped by chare collection name."""
    tr = time_range or ds.time_range_us
    per_ep = engine.run(
        ds.con,
        f"""
        SELECT ep_id, sum({clipped_duration_sql(tr)})::BIGINT AS total_duration_us
        FROM ({execution_sql(ds, pes, tr, "ep_id, start_time_us, end_time_us")})
        GROUP BY ep_id
        """,
    )
    return _by_chare(per_ep.lazy(), ds, []).sort("total_duration_us", descending=True)


def chare_frequency_counts(
    ds: TraceDataset,
    pes: Sequence[int] | None = None,
    time_range: tuple[int, int] | None = None,
) -> pl.LazyFrame:
    """Execution count grouped by chare collection name."""
    per_ep = engine.run(
        ds.con,
        f"""
        SELECT ep_id, count(*)::UINTEGER AS execution_count
        FROM ({execution_sql(ds, pes, time_range, "ep_id")})
        GROUP BY ep_id
        """,
    )
    return _by_chare(per_ep.lazy(), ds, []).sort("execution_count", descending=True)


def chare_activity_matrix(
    ds: TraceDataset,
    pes: Sequence[int] | None = None,
    time_range: tuple[int, int] | None = None,
    *,
    metric: Literal["duration", "frequency"] = "duration",
) -> pl.LazyFrame:
    """Per-(PE, chare) activity using total duration or execution count."""
    tr = time_range or ds.time_range_us
    if metric == "duration":
        value = f"sum({clipped_duration_sql(tr)})::BIGINT"
    elif metric == "frequency":
        value = "count(*)::UINTEGER"
    else:
        raise ValueError("metric must be 'duration' or 'frequency'")

    per_ep = engine.run(
        ds.con,
        f"""
        SELECT pe_id, ep_id, {value} AS activity
        FROM ({execution_sql(ds, pes, tr, "pe_id, ep_id, start_time_us, end_time_us")})
        GROUP BY pe_id, ep_id
        """,
    )
    return _by_chare(per_ep.lazy(), ds, ["pe_id"]).sort("pe_id", "chare_name")


def pe_load_by_bin(
    ds: TraceDataset,
    bin_width_us: int,
    pes: Sequence[int] | None = None,
    time_range: tuple[int, int] | None = None,
) -> pl.LazyFrame:
    """Busy time per selected PE and time bin, including zero-load rows."""
    if bin_width_us <= 0:
        raise ValueError("bin_width_us must be positive")

    tr = time_range or ds.time_range_us
    t_start, t_end = tr
    pe_values = (
        ds.processing_element.select("pe_id")
        if pes is None
        else pl.LazyFrame({"pe_id": list(pes)})
    )
    n_bins = max(1, (t_end - t_start + bin_width_us - 1) // bin_width_us)
    bins = pl.LazyFrame(
        {"bin_start": [t_start + i * bin_width_us for i in range(n_bins)]},
    )

    loads = bin_loads(
        ds.con,
        execution_sql(ds, pes, tr, "pe_id, start_time_us, end_time_us"),
        bin_width_us,
        tr,
        ["pe_id"],
    ).lazy()

    return (
        pe_values.join(bins, how="cross")
        .join(loads, on=["pe_id", "bin_start"], how="left")
        .with_columns(pl.col("load_us").fill_null(0))
        .sort("pe_id", "bin_start")
    )


def percent_imbalance_by_bin(
    ds: TraceDataset,
    bin_width_us: int,
    pes: Sequence[int] | None = None,
    time_range: tuple[int, int] | None = None,
) -> pl.LazyFrame:
    """Percent load imbalance per time bin.

    Imbalance is ``((max(load) / mean(load)) - 1) * 100``.  Bins where mean
    load is zero report 0% imbalance.
    """
    return (
        pe_load_by_bin(ds, bin_width_us, pes=pes, time_range=time_range)
        .group_by("bin_start")
        .agg(
            pl.col("load_us").max().alias("max_load_us"),
            pl.col("load_us").mean().alias("mean_load_us"),
        )
        .with_columns(
            pl.when(pl.col("mean_load_us") > 0)
            .then(((pl.col("max_load_us") / pl.col("mean_load_us")) - 1) * 100)
            .otherwise(0.0)
            .alias("percent_imbalance")
        )
        .sort("bin_start")
    )


def _buckets_equally_spaced(
    spans: pl.LazyFrame, points: list[float], first: float, step: float, total_nodes: int
) -> pl.DataFrame | None:
    """Load and row count per ``(node, k)``, ``k`` = number of points <= start.

    ``points`` are ``first + i * step`` for ``i = 1..len(points)``, so ``k`` is
    estimated arithmetically and corrected by one step against the points
    themselves. A join against a table of ``len(points) + 1`` rows is all the
    streaming engine has to hold.

    Returns ``None`` when some start is still outside its bucket after the
    correction. That happens when rounding makes sampled points coincide (start
    times so large that the step is a few ULPs), which shifts the indices of
    the deduplicated points away from the arithmetic estimate.
    """
    n_points = len(points)
    # Row k holds points k - 1 .. k + 2 (1-based, infinite past either end):
    # the bounds of bucket k, and those of its neighbours to check a
    # one-step correction without joining again.
    inf = float("inf")
    padded = [-inf, -inf, *points, inf, inf]
    lookup = pl.LazyFrame(
        {
            "_k": list(range(n_points + 1)),
            "_below2": padded[0 : n_points + 1],
            "_below": padded[1 : n_points + 2],
            "_at": padded[2 : n_points + 3],
            "_at2": padded[3 : n_points + 4],
        },
        schema={
            "_k": pl.Int64,
            "_below2": pl.Float64,
            "_below": pl.Float64,
            "_at": pl.Float64,
            "_at2": pl.Float64,
        },
    )
    s = pl.col("start_time_us").cast(pl.Float64)
    if step > 0:
        estimate = ((s - first) / step).floor().cast(pl.Int64).clip(0, n_points)
    else:
        estimate = pl.lit(0, dtype=pl.Int64)
    early, late = s < pl.col("_below"), s >= pl.col("_at")
    outside = (early & (s < pl.col("_below2"))) | (late & (s >= pl.col("_at2")))
    buckets = collect(
        spans.select("pe_id", "start_time_us", "wall_duration_us", estimate.alias("_k"))
        .join(lookup, on="_k", how="left")
        .group_by(
            (pl.col("pe_id") % total_nodes).alias("node"),
            pl.col("_k") - early.cast(pl.Int64) + late.cast(pl.Int64),
        )
        .agg(
            pl.col("wall_duration_us").sum().alias("load_us"),
            pl.len().alias("rows"),
            outside.sum().alias("_outside"),
        )
    )
    if buckets["_outside"].sum() > 0:
        return None
    return buckets.drop("_outside")


def _buckets_per_pe(
    spans: pl.LazyFrame, points: list[float], total_nodes: int
) -> pl.DataFrame:
    """:func:`_buckets_equally_spaced` for arbitrary sorted ``points``.

    Bucketing by search is not streaming-safe, so the starts are searched one
    PE at a time; the peak is the busiest PE's executions.
    """
    sorted_points = np.asarray(points, dtype=np.float64)
    parts = []
    for pe in distinct_pes(spans):
        rows = collect(spans.filter(pl.col("pe_id") == pe))
        k = np.searchsorted(
            sorted_points, rows["start_time_us"].to_numpy().astype(np.float64), side="right"
        )
        parts.append(
            rows.with_columns(pl.Series("_k", k, dtype=pl.Int64))
            .group_by((pl.col("pe_id") % total_nodes).alias("node"), "_k")
            .agg(pl.col("wall_duration_us").sum().alias("load_us"), pl.len().alias("rows"))
        )
    if not parts:
        return pl.DataFrame(
            schema={"node": pl.Int32, "_k": pl.Int64, "load_us": pl.Int64, "rows": pl.UInt32}
        )
    return (
        pl.concat(parts)
        .group_by("node", "_k")
        .agg(pl.col("load_us").sum(), pl.col("rows").sum())
    )


def cumulative_percent_imbalance_by_time(
    ds: TraceDataset,
    *,
    total_time_points: int = 100,
    time_points_us: Sequence[int | float] | None = None,
    total_nodes: int = 4,
    pes: Sequence[int] | None = None,
    time_range: tuple[int, int] | None = None,
) -> pl.LazyFrame:
    """Paper-compatible cumulative percent imbalance over sampled time points.

    This mirrors the original notebook calculation used for the paper plots:
    for each sampled time point, include every execution whose start time is
    earlier than that point, group load by ``pe_id % total_nodes``, and compute
    ``((max(load) / mean(load)) - 1) * 100``.  Durations are not clipped at the
    sampled time point. A node with no execution before a point is left out of
    that point's max and mean rather than counted as zero load.

    Each execution is counted once, in the bucket between the two points that
    enclose its start, and the per-point loads are cumulative sums over the
    buckets. For the default equally spaced points the buckets are computed in
    one streaming pass; explicit ``time_points_us`` (and default points that
    rounding made coincide) are bucketed one PE at a time, which holds the
    busiest PE's executions in memory.
    """
    if total_nodes <= 0:
        raise ValueError("total_nodes must be positive")
    if total_time_points < 2 and time_points_us is None:
        raise ValueError("total_time_points must be at least 2")

    spans = execution_rows(
        ds, pes=pes, time_range=time_range,
        columns=["pe_id", "start_time_us", "wall_duration_us"],
    ).filter(pl.col("start_time_us").is_not_null())

    if time_points_us is None:
        bounds = collect(
            spans.select(
                pl.col("start_time_us").min().alias("min_start_us"),
                pl.col("start_time_us").max().alias("max_start_us"),
            )
        )
        min_start = bounds.item(0, "min_start_us")
        max_start = bounds.item(0, "max_start_us")
        if min_start is None or max_start is None:
            points: list[float] = []
        elif min_start == max_start:
            points = [float(max_start)]
            step = 0.0
        else:
            step = (max_start - min_start) / (total_time_points - 1)
            points = [min_start + i * step for i in range(1, total_time_points)]
    else:
        points = [float(point) for point in time_points_us]

    schema = {
        "time_point_us": pl.Float64,
        "max_load_us": pl.Int64,
        "mean_load_us": pl.Float64,
        "percent_imbalance": pl.Float64,
    }
    if not points:
        return pl.LazyFrame(schema=schema)

    unique_points = sorted(set(points))
    n_points = len(unique_points)
    buckets = None
    if time_points_us is None:
        buckets = _buckets_equally_spaced(
            spans, unique_points, float(min_start), step, total_nodes
        )
    if buckets is None:
        buckets = _buckets_per_pe(spans, unique_points, total_nodes)

    # Point j (0-based) covers the starts in buckets 0..j; bucket n_points
    # holds starts at or after the last point and never counts.
    grid = buckets.select("node").unique().join(
        pl.DataFrame({"_k": list(range(n_points))}, schema={"_k": pl.Int64}), how="cross"
    )
    cumulative = (
        grid.join(buckets, on=["node", "_k"], how="left", nulls_equal=True)
        .with_columns(pl.col("load_us").fill_null(0), pl.col("rows").fill_null(0))
        .sort("node", "_k", nulls_last=True)
        .with_columns(
            pl.col("load_us").cum_sum().over("node").alias("load_us"),
            pl.col("rows").cum_sum().over("node").alias("rows"),
        )
    )
    per_point = (
        cumulative.filter(pl.col("rows") > 0)
        .group_by("_k")
        .agg(
            pl.col("load_us").max().alias("max_load_us"),
            pl.col("load_us").mean().alias("mean_load_us"),
        )
    )
    table = (
        pl.DataFrame({"time_point_us": unique_points, "_k": list(range(n_points))},
                     schema={"time_point_us": pl.Float64, "_k": pl.Int64})
        .join(per_point, on="_k", how="left")
        .drop("_k")
    )

    return (
        pl.LazyFrame({"time_point_us": points}, schema={"time_point_us": pl.Float64})
        .join(table.lazy(), on="time_point_us", how="left")
        .with_columns(
            pl.when(pl.col("mean_load_us") > 0)
            .then(((pl.col("max_load_us") / pl.col("mean_load_us")) - 1) * 100)
            .otherwise(0.0)
            .alias("percent_imbalance")
        )
        .with_columns(
            pl.col("max_load_us").fill_null(0),
            pl.col("mean_load_us").fill_null(0.0),
        )
        .select(list(schema))
        .sort("time_point_us")
    )


def chare_load_by_bin(
    ds: TraceDataset,
    bin_width_us: int,
    pes: Sequence[int] | None = None,
    time_range: tuple[int, int] | None = None,
) -> pl.LazyFrame:
    """Busy time per ``(PE, bin, chare)`` for timeline overview plots."""
    if bin_width_us <= 0:
        raise ValueError("bin_width_us must be positive")
    tr = time_range or ds.time_range_us
    per_ep = bin_loads(
        ds.con,
        execution_sql(ds, pes, tr, "pe_id, ep_id, start_time_us, end_time_us"),
        bin_width_us,
        tr,
        ["pe_id", "ep_id"],
    ).lazy()
    return _by_chare(per_ep, ds, ["pe_id", "bin_start"]).sort(
        "pe_id", "bin_start", "load_us", descending=[False, False, True]
    )


def _histogram(
    con: duckdb.DuckDBPyConnection, values_sql: str, n_bins: int, log_scale: bool
) -> tuple[np.ndarray, np.ndarray]:
    """``np.histogram`` of the column ``x`` without materialising the column.

    ``values_sql`` is a query yielding a non-null DOUBLE column ``x``.

    Uniform bins follow numpy's own algorithm step for step: edges from
    ``np.linspace`` over ``[min, max]``, an arithmetic bin index, and one
    correction against the edges for rounding within an ULP of an edge, so the
    counts are numpy's exactly. Log bins take their edges from ``np.logspace``
    as the plots always have; numpy then bins by search, which is reproduced
    by estimating the index in log space, correcting it by one step, and
    checking every value landed inside its bin, else counting by search.

    Returns ``(edges, counts)``, both empty when no value qualifies. A log
    histogram with ``n_bins`` below 2 has no bins.
    """
    if log_scale:
        values_sql = f"SELECT x FROM ({values_sql}) WHERE x > 0"
    lo, hi = engine.run(con, f"SELECT min(x) AS lo, max(x) AS hi FROM ({values_sql})").row(0)
    if lo is None:
        return np.empty(0), np.empty(0, dtype=np.int64)

    # Floats reach the query as bound parameters and a registered frame, never
    # as literals, so the doubles compared against are numpy's own.
    if log_scale:
        edges = np.logspace(np.log10(lo), np.log10(hi), n_bins)
        n = len(edges) - 1
        if n < 1:
            return edges, np.empty(0, dtype=np.int64)
        # Rounding in logspace can put the outer edges inside [min, max], and
        # numpy drops values outside the edges.
        values_sql = f"SELECT x FROM ({values_sql}) WHERE x >= $first AND x <= $last"
        params = {"first": float(edges[0]), "last": float(edges[-1])}
        span = float(np.log10(edges[-1]) - np.log10(edges[0]))
        if span > 0:
            estimate = f"greatest(least(floor((log10(x) - $lo) / $span * {n}), {n - 1}), 0)"
            estimate_params = {"lo": float(np.log10(edges[0])), "span": span}
        else:
            estimate, estimate_params = str(n - 1), {}
    else:
        if lo == hi:
            lo, hi = lo - 0.5, hi + 0.5
        edges = np.linspace(lo, hi, n_bins + 1)
        n = n_bins
        params = {}
        estimate_params = {"lo": float(lo), "span": float(hi - lo)}
        estimate = f"least(trunc((x - $lo) / $span * {n}), {n - 1})"

    bounds = pl.DataFrame(
        {"_k": np.arange(n, dtype=np.int64), "_lo": edges[:-1], "_hi": edges[1:]}
    )
    corrected = f"""
        SELECT x,
               e._k - (x < b._lo)::BIGINT
                    + (x >= b._lo AND x >= b._hi AND e._k <> {n - 1})::BIGINT AS _k
        FROM (SELECT x, ({estimate})::BIGINT AS _k FROM ({values_sql})) e
        LEFT JOIN _bounds b ON e._k = b._k
    """
    if log_scale:
        # A bin is closed on the right only when it is the last one.
        query = f"""
            SELECT c._k, count(*) AS count,
                   count(*) FILTER (
                       b._k IS NULL OR x < b._lo
                       OR NOT (x < b._hi OR (c._k = {n - 1} AND x <= b._hi))
                   ) AS _outside
            FROM ({corrected}) c LEFT JOIN _bounds b ON c._k = b._k
            GROUP BY c._k
        """
    else:
        query = f"SELECT _k, count(*) AS count, 0 AS _outside FROM ({corrected}) GROUP BY _k"

    per_bin = engine.run(
        con, query, params={**params, **estimate_params}, frames={"_bounds": bounds}
    )
    if per_bin["_outside"].sum() > 0:
        return edges, _counts_by_search(con, values_sql, params, edges)
    counts = np.zeros(n, dtype=np.int64)
    counts[per_bin["_k"].to_numpy()] = per_bin["count"].to_numpy()
    return edges, counts


def _counts_by_search(
    con: duckdb.DuckDBPyConnection,
    values_sql: str,
    params: dict[str, float],
    edges: np.ndarray,
) -> np.ndarray:
    """np.histogram's counts for explicit ``edges``, by its own definition.

    numpy counts the values below each edge (at or below the last one) and
    takes differences. Here that is one pass with a count per edge, exact for
    any edges but ``len(edges)`` comparisons per value, so it is only the
    fallback for edges the log-space estimate cannot resolve: a range narrow
    enough that ``logspace`` repeats edges.
    """
    last = len(edges) - 1
    below = [f"count(*) FILTER (x < $e{i}) AS _{i}" for i in range(last)]
    below.append(f"count(*) FILTER (x <= $e{last}) AS _{last}")
    bound = {**params, **{f"e{i}": float(edge) for i, edge in enumerate(edges)}}
    row = engine.run(con, f"SELECT {', '.join(below)} FROM ({values_sql})", params=bound).row(0)
    return np.diff(np.asarray(row, dtype=np.int64))


def duration_histogram(
    ds: TraceDataset,
    n_bins: int = 50,
    log_scale: bool = False,
    pes: Sequence[int] | None = None,
    time_range: tuple[int, int] | None = None,
    ep_ids: Sequence[int] | None = None,
) -> tuple[np.ndarray, np.ndarray]:
    """Histogram ``(edges, counts)`` of execution wall durations in ms.

    ``n_bins`` is the number of bins, or with ``log_scale`` the number of
    log-spaced edges (one bin fewer). With ``log_scale`` only positive
    durations count.
    """
    extra = ["wall_duration_us IS NOT NULL"]
    if ep_ids is not None:
        ids = ", ".join(engine.literal(ep) for ep in ep_ids)
        extra.append(f"ep_id IN ({ids})" if ids else "FALSE")
    values = execution_sql(
        ds,
        pes,
        time_range or ds.time_range_us,
        "wall_duration_us::DOUBLE / 1000::DOUBLE AS x",
        extra,
    )
    return _histogram(ds.con, values, n_bins, log_scale)


def message_size_histogram_counts(
    ds: TraceDataset,
    n_bins: int = 50,
    log_scale: bool = True,
    pes: Sequence[int] | None = None,
    time_range: tuple[int, int] | None = None,
) -> tuple[np.ndarray, np.ndarray]:
    """Histogram ``(edges, counts)`` of message sizes in bytes.

    Filters on the source PE and the send time, and bins like
    :func:`duration_histogram`.
    """
    clause = engine.where(
        pes=pes,
        time_range=time_range or ds.time_range_us,
        pe_col="src_pe",
        start_col="send_time_us",
        end_col=None,
        extra=["msg_len IS NOT NULL"],
    )
    values = f"SELECT msg_len::DOUBLE AS x FROM {ds.sql_table('message')} {clause}"
    return _histogram(ds.con, values, n_bins, log_scale)
