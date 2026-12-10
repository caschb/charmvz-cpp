"""Tests for the package's query execution policy."""

from __future__ import annotations

import os

import polars as pl
import pytest

from charmvz_vis.engine import _PREFETCH_VAR, bounded_scan, connect, quote, run, where
from charmvz_vis.filters import apply_filters


def test_overlapping_blocks_keep_the_limit_until_the_last_exits(monkeypatch) -> None:
    # Two threads' collects overlap like this: the first to finish must not
    # remove the limit while the other's query may still be starting.
    monkeypatch.delenv(_PREFETCH_VAR, raising=False)
    first, second = bounded_scan(), bounded_scan()
    first.__enter__()
    second.__enter__()
    first.__exit__(None, None, None)
    assert os.environ.get(_PREFETCH_VAR) == "2"
    second.__exit__(None, None, None)
    assert _PREFETCH_VAR not in os.environ


@pytest.mark.parametrize("pes", [None, [], [0], [1, 3]])
@pytest.mark.parametrize("time_range", [None, (10, 20), (15, 15)])
@pytest.mark.parametrize("end_col", ["end_time_us", None])
def test_where_selects_the_rows_apply_filters_does(tmp_path, pes, time_range, end_col) -> None:
    # Starts and ends on, and one either side of, both window edges, plus
    # unterminated spans: the cases the two engines could disagree on.
    edges = [9, 10, 11, 14, 15, 16, 19, 20, 21]
    rows = [(pe, start, end) for pe in (0, 1, 3) for start in edges for end in [*edges, None]]
    path = tmp_path / "spans.parquet"
    pl.DataFrame(
        rows,
        schema={"pe_id": pl.Int32, "start_time_us": pl.Int64, "end_time_us": pl.Int64},
        orient="row",
    ).with_row_index("row").write_parquet(path)

    expected = apply_filters(
        pl.scan_parquet(path), pes=pes, time_range=time_range, end_col=end_col
    ).collect()
    clause = where(pes=pes, time_range=time_range, end_col=end_col)
    got = run(connect(), f"SELECT * FROM read_parquet({quote(path)}) {clause}")
    assert got["row"].sort().to_list() == expected["row"].sort().to_list()
