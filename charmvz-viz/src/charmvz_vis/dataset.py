"""TraceDataset — the central entry point for loading CharmVZ Parquet data.

Usage::

    import charmvz_vis as cv
    ds = cv.TraceDataset("./output/")
    print(ds.num_pes, ds.time_range_us)
"""

from __future__ import annotations

from pathlib import Path
from typing import Sequence

import duckdb
import polars as pl

from . import derived
from .colors import EPColorMap
from .engine import collect, connect, quote


class TraceDataset:
    """Load and cache a CharmVZ Parquet trace dataset.

    Parameters
    ----------
    trace_dir : str or Path
        Directory containing the Parquet files produced by the ``charmvz``
        C++ pipeline. The eight core entity tables are required; the three
        listed in ``_OPTIONAL_FILES`` are not, so output written by an older
        build of the pipeline still loads.

    Examples
    --------
    >>> ds = TraceDataset("./output/")
    >>> ds.execution.head().collect()
    """

    # Expected filenames — must match the C++ pipeline output.
    _FILES = {
        "processing_element": "processing_element.parquet",
        "chare_collection": "chare_collection.parquet",
        "entry_method": "entry_method.parquet",
        "chare_instance": "chare_instance.parquet",
        "execution": "execution.parquet",
        "message": "message.parquet",
        "idle_interval": "idle_interval.parquet",
        "migration_episode": "migration_episode.parquet",
    }

    # These tables are optional because `user_event` and `simulation_step` are
    # empty or absent unless the traced application instruments itself.
    # `user_stat` and `memory_sample` join them for the same reason: both come
    # from calls the application has to make itself (updateStat() and
    # traceMemoryUsage()), and neither is emitted by the runtime on its own.
    _OPTIONAL_FILES = {
        "user_event": "user_event.parquet",
        "simulation_step": "simulation_step.parquet",
        "message_type": "message_type.parquet",
        "user_stat": "user_stat.parquet",
        "memory_sample": "memory_sample.parquet",
    }

    def __init__(self, trace_dir: str | Path) -> None:
        self.trace_dir = Path(trace_dir)
        if not self.trace_dir.is_dir():
            raise FileNotFoundError(f"Trace directory not found: {self.trace_dir}")

        # Validate that required files exist
        missing = []
        for name, filename in self._FILES.items():
            path = self.trace_dir / filename
            if not path.exists():
                missing.append(filename)
        if missing:
            raise FileNotFoundError(
                f"Missing Parquet files in {self.trace_dir}: {', '.join(missing)}"
            )

        # Lazy caches (populated on first access)
        self._tables: dict[str, pl.LazyFrame] = {}
        self._con: duckdb.DuckDBPyConnection | None = None
        self._pe_info: dict[str, int | tuple[int, int]] | None = None
        self._ep_color_map: EPColorMap | None = None

    def _scan(self, name: str) -> pl.LazyFrame:
        """Lazy-scan a Parquet file, caching the LazyFrame."""
        if name not in self._tables:
            path = self.trace_dir / self._FILES[name]
            self._tables[name] = pl.scan_parquet(path)
        return self._tables[name]

    def _scan_optional(self, name: str) -> pl.LazyFrame | None:
        """Lazy-scan an optional table, returning None when it was not written."""
        if name not in self._tables:
            path = self.trace_dir / self._OPTIONAL_FILES[name]
            if not path.exists():
                return None
            self._tables[name] = pl.scan_parquet(path)
        return self._tables[name]

    @property
    def con(self) -> duckdb.DuckDBPyConnection:
        """DuckDB connection for :func:`charmvz_vis.engine.run`, opened on first use."""
        if self._con is None:
            self._con = connect()
        return self._con

    def sql_table(self, name: str) -> str:
        """SQL table expression reading one entity table, for a ``FROM`` clause."""
        filename = self._FILES.get(name) or self._OPTIONAL_FILES[name]
        return f"read_parquet({quote(self.trace_dir / filename)})"

    def has_table(self, name: str) -> bool:
        """Whether an optional table is present in this trace directory."""
        if name not in self._OPTIONAL_FILES:
            return name in self._FILES
        return (self.trace_dir / self._OPTIONAL_FILES[name]).exists()

    # ── Entity table accessors ───────────────────────────────────────────

    @property
    def processing_element(self) -> pl.LazyFrame:
        """ProcessingElement table (one row per PE)."""
        return self._scan("processing_element")

    @property
    def chare_collection(self) -> pl.LazyFrame:
        """ChareCollection table (one row per chare type)."""
        return self._scan("chare_collection")

    @property
    def entry_method(self) -> pl.LazyFrame:
        """EntryMethod table (one row per entry point)."""
        return self._scan("entry_method")

    @property
    def chare_instance(self) -> pl.LazyFrame:
        """ChareInstance table (one row per live chare object)."""
        return self._scan("chare_instance")

    @property
    def execution(self) -> pl.LazyFrame:
        """Execution table (one row per entry method invocation)."""
        return self._scan("execution")

    @property
    def message(self) -> pl.LazyFrame:
        """Message table (one row per CREATION → BEGIN_PROCESSING link)."""
        return self._scan("message")

    @property
    def idle_interval(self) -> pl.LazyFrame:
        """IdleInterval table (one row per idle episode)."""
        return self._scan("idle_interval")

    @property
    def migration_episode(self) -> pl.LazyFrame:
        """MigrationEpisode table (one row per PE transition of an instance)."""
        return self._scan("migration_episode")

    @property
    def user_event(self) -> pl.LazyFrame | None:
        """UserEvent table, or None when the pipeline did not write one.

        One row per application-emitted trace event. A matched bracket is a
        single row with both timestamps; the instantaneous forms have a null
        ``end_time_us``.
        """
        return self._scan_optional("user_event")

    @property
    def simulation_step(self) -> pl.LazyFrame | None:
        """SimulationStep table, or None when the pipeline did not write one.

        One row per ``(step_id, pe_id)``. Attribute an execution to the step
        whose interval **on its own PE** contains it — the per-step global
        extent is denormalized into ``global_start_time_us`` /
        ``global_end_time_us`` for display, and those overlap between adjacent
        steps, so they must not be used for attribution.

        Empty for a trace whose application does not emit step boundaries,
        which is the case for both current reference traces.
        """
        return self._scan_optional("simulation_step")

    @property
    def message_type(self) -> pl.LazyFrame | None:
        """MessageType lookup, or None when the pipeline did not write one.

        Carries the *declared* size of each message type. Use ``msg_len`` on
        ``execution`` / ``message`` for observed volume; the declared size is 0
        for most types in the ChaNGa reference trace.
        """
        return self._scan_optional("message_type")

    @property
    def user_stat(self) -> pl.LazyFrame | None:
        """UserStat table, or None when the pipeline did not write one.

        One row per ``updateStat()`` / ``updateStatPair()`` call: the statistic
        value, the registered name, and the PE and time it was recorded at.

        ``user_time_s`` is the application's own time value and is **not** in
        the aligned microseconds every other time column uses. The runtime
        writes it raw, so it carries whatever unit the caller passed, and it is
        null when the application used ``updateStat()`` and supplied none.

        Empty for a trace whose application registers no statistics, which is
        the case for all three current reference traces.
        """
        return self._scan_optional("user_stat")

    @property
    def memory_sample(self) -> pl.LazyFrame | None:
        """MemorySample table, or None when the pipeline did not write one.

        One row per ``traceMemoryUsage()`` call, giving heap bytes on one PE at
        one instant. The runtime never calls it on the application's behalf, so
        this is empty unless the application samples memory itself.
        """
        return self._scan_optional("memory_sample")

    # ── Convenience metadata ─────────────────────────────────────────────

    def _load_pe_info(self) -> None:
        """Eagerly load small PE metadata."""
        if self._pe_info is not None:
            return
        pe_df = collect(self.processing_element)
        num_pes = pe_df["total_pes"][0]
        global_start = pe_df["global_start_us"][0]
        # Time range: smallest begin marker to largest end marker. The stored
        # timestamps are already in the run's common frame (the runtime
        # subtracts RC_GLOBAL_START_TIME before writing the logs), so the
        # offset is metadata and must not be subtracted again.
        begin_vals = pe_df["begin_time_us"].drop_nulls()
        end_vals = pe_df["end_time_us"].drop_nulls()
        t_start = int(begin_vals.min()) if len(begin_vals) > 0 else 0
        t_end = int(end_vals.max()) if len(end_vals) > 0 else 0
        self._pe_info = {
            "num_pes": int(num_pes),
            "global_start_us": int(global_start) if global_start is not None else 0,
            "time_range": (t_start, t_end),
        }

    @property
    def num_pes(self) -> int:
        """Total number of processing elements."""
        self._load_pe_info()
        return self._pe_info["num_pes"]

    @property
    def global_start_us(self) -> int:
        """Global start time in microseconds (from .projrc)."""
        self._load_pe_info()
        return self._pe_info["global_start_us"]

    @property
    def time_range_us(self) -> tuple[int, int]:
        """(start, end) time range of the trace in aligned microseconds."""
        self._load_pe_info()
        return self._pe_info["time_range"]

    # ── Color map ────────────────────────────────────────────────────────

    @property
    def ep_color_map(self) -> EPColorMap:
        """Consistent EP → color mapping for this dataset."""
        if self._ep_color_map is None:
            ep_ids = (
                collect(self.entry_method.select("ep_id"))["ep_id"].to_list()
            )
            self._ep_color_map = EPColorMap(ep_ids)
        return self._ep_color_map

    # ── Derived tables ───────────────────────────────────────────────────

    def entry_spans(
        self,
        pes: Sequence[int] | None = None,
        time_range: tuple[int, int] | None = None,
    ) -> pl.LazyFrame:
        """Compute entry_spans derived table (execution + EP name join).

        Parameters
        ----------
        pes : list of PE IDs or None (all PEs)
        time_range : (start_us, end_us) or None (full trace)

        Returns
        -------
        LazyFrame with columns: pe_id, ep_id, ep_name, start_time_us,
        end_time_us, wall_duration_us, src_pe, msg_len, recv_time_us, event,
        instance_id, collection_id, chare_name, and PAPI delta columns.
        """
        return derived.compute_entry_spans(self, pes=pes, time_range=time_range)

    def idle_spans(
        self,
        pes: Sequence[int] | None = None,
        time_range: tuple[int, int] | None = None,
    ) -> pl.LazyFrame:
        """Filtered idle interval spans."""
        return derived.compute_idle_spans(self, pes=pes, time_range=time_range)

    def message_spans(
        self,
        pes: Sequence[int] | None = None,
        time_range: tuple[int, int] | None = None,
    ) -> pl.LazyFrame:
        """Filtered message spans with EP name join."""
        return derived.compute_message_spans(self, pes=pes, time_range=time_range)

    def __repr__(self) -> str:
        self._load_pe_info()
        t0, t1 = self.time_range_us
        duration_s = (t1 - t0) / 1e6
        return (
            f"TraceDataset({self.trace_dir.name!r}, "
            f"{self.num_pes} PEs, {duration_s:.3f}s)"
        )
