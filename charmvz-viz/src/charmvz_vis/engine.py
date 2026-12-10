"""Execution policy for every query the package runs.

Two engines run the queries. DuckDB runs every query that scans ``execution``
or ``message`` (:func:`run`): on those it needs a fraction of the time and
memory of polars' streaming engine. Polars runs the small tables and the work
on aggregated results, and its frames are what the package hands to callers.

Every polars ``collect`` goes through :func:`collect`, so that side runs on
the streaming engine regardless of ``POLARS_ENGINE_AFFINITY`` or any
``pl.Config`` the caller has set. The in-memory engine materialises the full
filtered scan before aggregating, which on a multi-gigabyte trace is the
difference between a few hundred MiB and an OOM kill.

The streaming engine's working set is roughly ``threads x prefetched row
groups x projected row-group bytes`` plus the aggregate being built. The
thread pool is fixed when polars is imported, so ``POLARS_MAX_THREADS`` is the
caller's lever; :func:`bounded_scan` is the package's.

Rules for SQL passed to :func:`run`:

- A CTE referenced more than once must be ``AS NOT MATERIALIZED``. DuckDB
  otherwise materialises it, which for a CTE over ``execution`` is the whole
  filtered table: 3 to 54 s at the memory limit against 0.5 s inlined, on an
  88.5M-row trace.
- ``sum`` of a BIGINT is a HUGEINT and ``count`` a BIGINT; cast them to the
  type polars would have produced. A DOUBLE cast to an integer rounds, where
  polars truncates: use ``trunc`` first.
- ``sum`` over no non-null value is NULL, not polars' 0.
- DuckDB's ``memory_limit`` is a target, not a bound: whole-table sorts,
  window functions and ASOF joins have been OOM-killed under a cgroup limit
  DuckDB had detected. Keep those to one PE at a time.
"""

from __future__ import annotations

import os
import tempfile
import threading
from contextlib import contextmanager
from pathlib import Path
from typing import Iterator, Mapping, Sequence

import duckdb
import polars as pl

# Polars re-reads this variable for every query, so it can be set around a
# single collect. Two row groups in flight per scan measured 633 MiB against
# 941 MiB for the default on a 32-thread, 88.5M-row aggregation; one was no
# better than two.
_PREFETCH_VAR = "POLARS_ROW_GROUP_PREFETCH_SIZE"
_PREFETCH_ROW_GROUPS = "2"


_lock = threading.Lock()
# Open blocks that rely on the variable this module set. The last one to close
# removes it, so overlapping blocks on different threads cannot pull the
# limit from under each other.
_holders = 0


@contextmanager
def bounded_scan() -> Iterator[None]:
    """Limit Parquet row-group prefetch for the duration of the block.

    A value the caller already put in the environment wins and is left
    untouched. Otherwise the variable is set and removed again when the last
    open block exits. This mutates ``os.environ``, which is process-global: a
    query started on another thread while a block is open sees the same limit.
    """
    global _holders
    with _lock:
        held = _holders > 0 or _PREFETCH_VAR not in os.environ
        if held:
            _holders += 1
            os.environ[_PREFETCH_VAR] = _PREFETCH_ROW_GROUPS
    try:
        yield
    finally:
        if held:
            with _lock:
                _holders -= 1
                if _holders == 0:
                    os.environ.pop(_PREFETCH_VAR, None)


def collect(lf: pl.LazyFrame) -> pl.DataFrame:
    """Collect on the streaming engine with bounded prefetch."""
    with bounded_scan():
        return lf.collect(engine="streaming")


_THREADS_VAR = "CHARMVZ_DUCKDB_THREADS"
_MEMORY_VAR = "CHARMVZ_DUCKDB_MEMORY_LIMIT"


def connect() -> duckdb.DuckDBPyConnection:
    """An in-memory DuckDB connection configured for the package's queries.

    Spilled data goes where polars' does (``POLARS_TEMP_DIR``, else the
    system temporary directory) rather than to DuckDB's default, a ``.tmp``
    directory in the working directory. ``CHARMVZ_DUCKDB_THREADS`` and
    ``CHARMVZ_DUCKDB_MEMORY_LIMIT`` override the defaults of every core and
    40% of the memory available to the process (DuckDB reads the cgroup).
    """
    con = duckdb.connect()
    # No query here depends on the order rows come out of a scan, and
    # preserving it makes DuckDB buffer rows it could otherwise stream.
    con.execute("SET preserve_insertion_order = false")
    # Functions that run several queries would otherwise parse the footer of
    # execution.parquet (one entry per row group and column) once per query.
    con.execute("SET parquet_metadata_cache = true")
    temp_dir = os.environ.get("POLARS_TEMP_DIR") or tempfile.gettempdir()
    con.execute(f"SET temp_directory = {quote(temp_dir)}")
    if _THREADS_VAR in os.environ:
        con.execute(f"SET threads = {int(os.environ[_THREADS_VAR])}")
    if _MEMORY_VAR in os.environ:
        con.execute(f"SET memory_limit = {quote(os.environ[_MEMORY_VAR])}")
    else:
        # DuckDB's default assumes it owns the process: 80% of the memory
        # available, cgroup limit included. Here it shares the process with
        # polars, numpy and matplotlib (about 350 MiB before any query), and
        # under a 1 GiB limit that default had the Noise Miner OOM-killed.
        (detected,) = con.execute("SELECT current_setting('memory_limit')").fetchone()
        number, unit = detected.split()
        mib = float(number) * {"KiB": 1 / 1024, "MiB": 1, "GiB": 1024, "TiB": 1024**2}[unit]
        con.execute(f"SET memory_limit = '{max(1, int(mib / 2))}MiB'")
    return con


# One query at a time per process. A cursor per query would let threads share
# a connection without this, but a new cursor does not share the cached
# Parquet footers and parses them again: 160 ms a query against 25 ms on a
# 7 GB execution table. DuckDB runs each query on every core regardless.
_query_lock = threading.Lock()


def run(
    con: duckdb.DuckDBPyConnection,
    sql: str,
    params: Mapping[str, object] | None = None,
    frames: Mapping[str, pl.DataFrame] | None = None,
) -> pl.DataFrame:
    """Run ``sql`` and return the result as a polars frame.

    ``params`` are bound to ``$name`` placeholders; pass floats this way, a
    decimal literal is not guaranteed to round to the same double. ``frames``
    are visible to this query under their keys.
    """
    with _query_lock:
        try:
            for name, frame in (frames or {}).items():
                con.register(name, frame.to_arrow())
            return pl.from_arrow(con.sql(sql, params=dict(params or {})).to_arrow_table())
        finally:
            for name in frames or {}:
                con.unregister(name)


def quote(text: str | Path) -> str:
    """``text`` as a SQL string literal."""
    return "'" + str(text).replace("'", "''") + "'"


def literal(value: int | float) -> str:
    """A whole number as a SQL integer literal.

    Times and PE ids are integers throughout the schema. Rejecting anything
    else keeps a fractional bound from silently turning integer arithmetic
    into floating point in one engine and not the other.
    """
    whole = int(value)
    if whole != value:
        raise ValueError(f"expected a whole number, got {value!r}")
    return str(whole)


def where(
    pes: Sequence[int] | None = None,
    time_range: tuple[int, int] | None = None,
    pe_col: str = "pe_id",
    start_col: str = "start_time_us",
    end_col: str | None = "end_time_us",
    extra: Sequence[str] = (),
) -> str:
    """A ``WHERE`` clause equal to :func:`charmvz_vis.filters.apply_filters`.

    ``extra`` conditions are ANDed on. Returns an empty string when nothing
    filters.
    """
    conditions = []
    if pes is not None:
        ids = ", ".join(literal(pe) for pe in pes)
        conditions.append(f"{pe_col} IN ({ids})" if ids else "FALSE")
    if time_range is not None:
        t_start, t_end = literal(time_range[0]), literal(time_range[1])
        conditions.append(f"{start_col} < {t_end}")
        if end_col is not None:
            conditions.append(f"({end_col} IS NULL OR {end_col} > {t_start})")
        else:
            conditions.append(f"{start_col} >= {t_start}")
    conditions.extend(extra)
    return "WHERE " + " AND ".join(conditions) if conditions else ""
