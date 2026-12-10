"""Smoke tests for plot functions — verify they produce valid figures."""

from __future__ import annotations

import matplotlib
import matplotlib.pyplot as plt

from charmvz_vis import TraceDataset

# Use non-interactive backend for tests
matplotlib.use("Agg")


class TestTimePlotSmoke:
    """Smoke tests for time_profile."""

    def test_produces_figure(self, ds: TraceDataset) -> None:
        from charmvz_vis.plots.time_profile import time_profile

        fig = time_profile(ds, bin_width_us=500_000)
        assert isinstance(fig, plt.Figure)
        plt.close(fig)

    def test_percentage_mode(self, ds: TraceDataset) -> None:
        from charmvz_vis.plots.time_profile import time_profile

        fig = time_profile(ds, bin_width_us=500_000, as_percentage=True)
        assert isinstance(fig, plt.Figure)
        plt.close(fig)


class TestUsageProfileSmoke:
    """Smoke tests for usage_profile."""

    def test_produces_figure(self, ds: TraceDataset) -> None:
        from charmvz_vis.plots.usage_profile import usage_profile

        fig = usage_profile(ds)
        assert isinstance(fig, plt.Figure)
        plt.close(fig)


class TestEPProfileSmoke:
    """Smoke tests for ep_profile."""

    def test_produces_figure(self, ds: TraceDataset) -> None:
        from charmvz_vis.plots.ep_profile import ep_profile

        fig = ep_profile(ds)
        assert isinstance(fig, plt.Figure)
        plt.close(fig)


class TestHistogramSmoke:
    """Smoke tests for histogram functions."""

    def test_execution_time(self, ds: TraceDataset) -> None:
        from charmvz_vis.plots.histograms import execution_time_histogram

        fig = execution_time_histogram(ds, n_bins=10)
        assert isinstance(fig, plt.Figure)
        plt.close(fig)

    def test_message_size(self, ds: TraceDataset) -> None:
        from charmvz_vis.plots.histograms import message_size_histogram

        fig = message_size_histogram(ds, n_bins=10)
        assert isinstance(fig, plt.Figure)
        plt.close(fig)


class TestCommPerPESmoke:
    """Smoke tests for comm_per_pe."""

    def test_sent_msgs(self, ds: TraceDataset) -> None:
        from charmvz_vis.plots.comm_per_pe import comm_per_pe

        fig = comm_per_pe(ds, metric="sent_msgs")
        assert isinstance(fig, plt.Figure)
        plt.close(fig)

    def test_recv_bytes(self, ds: TraceDataset) -> None:
        from charmvz_vis.plots.comm_per_pe import comm_per_pe

        fig = comm_per_pe(ds, metric="recv_bytes")
        assert isinstance(fig, plt.Figure)
        plt.close(fig)

    def test_sent_bytes_past_int32(self, tiny_trace) -> None:
        import polars as pl

        from charmvz_vis.plots.comm_per_pe import comm_per_pe

        path = tiny_trace / "message.parquet"
        messages = pl.read_parquet(path)
        big = 2_000_000_000
        messages.with_columns(pl.lit(big, dtype=pl.Int32).alias("msg_len")).write_parquet(path)
        per_pe = messages.group_by("src_pe").len().sort("src_pe")
        assert per_pe["len"].max() > 1, "fixture no longer has two messages from one PE"

        fig = comm_per_pe(TraceDataset(tiny_trace), metric="sent_bytes")
        heights = [bar.get_height() for bar in fig.axes[0].patches]
        plt.close(fig)
        assert heights == [n * big for n in per_pe["len"].to_list()]


class TestExtremaSmoke:
    """Smoke tests for extrema_analysis."""

    def test_most_idle(self, ds: TraceDataset) -> None:
        from charmvz_vis.plots.extrema import extrema_analysis

        fig = extrema_analysis(ds, attribute="most_idle_time", k=2)
        assert isinstance(fig, plt.Figure)
        plt.close(fig)

    def test_avg_grain_size(self, ds: TraceDataset) -> None:
        from charmvz_vis.plots.extrema import extrema_analysis

        fig = extrema_analysis(ds, attribute="avg_grain_size", k=2)
        assert isinstance(fig, plt.Figure)
        plt.close(fig)


class TestPaperPlotSmoke:
    """Smoke tests for paper-equivalent plot APIs."""

    def test_chare_duration_comparison(self, ds: TraceDataset) -> None:
        from charmvz_vis.plots import chare_duration_comparison

        fig = chare_duration_comparison({"Run A": ds, "Run B": ds})
        assert isinstance(fig, plt.Figure)
        labels = [text.get_text() for text in fig.axes[0].get_xticklabels()]
        assert labels == ["Run A", "Run B"]
        plt.close(fig)

    def test_chare_frequency_comparison(self, ds: TraceDataset) -> None:
        from charmvz_vis.plots import chare_frequency_comparison

        fig = chare_frequency_comparison({"Run A": ds, "Run B": ds})
        assert isinstance(fig, plt.Figure)
        plt.close(fig)

    def test_chare_activity_heatmap(self, ds: TraceDataset) -> None:
        from charmvz_vis.plots import chare_activity_heatmap

        fig = chare_activity_heatmap(ds)
        assert isinstance(fig, plt.Figure)
        plt.close(fig)

    def test_timeline_overview(self, ds: TraceDataset) -> None:
        from charmvz_vis.plots import timeline_overview

        fig = timeline_overview(ds, bin_width_us=500_000, time_range=(0, 3_000_000))
        assert isinstance(fig, plt.Figure)
        plt.close(fig)

    def test_timeline_overview_top_n_chare_legend(self, ds: TraceDataset) -> None:
        from charmvz_vis.plots import timeline_overview

        fig = timeline_overview(
            ds,
            bin_width_us=500_000,
            time_range=(0, 3_000_000),
            top_n_chares=1,
        )
        legend = fig.axes[0].get_legend()
        assert legend is not None
        labels = [text.get_text() for text in legend.get_texts()]
        assert labels == ["Idle", "Worker"]
        plt.close(fig)

    def test_timeline_overview_explicit_chare_filter_legend(self, ds: TraceDataset) -> None:
        from charmvz_vis.plots import timeline_overview

        fig = timeline_overview(
            ds,
            bin_width_us=500_000,
            time_range=(0, 3_000_000),
            chares=["Main"],
        )
        legend = fig.axes[0].get_legend()
        assert legend is not None
        labels = [text.get_text() for text in legend.get_texts()]
        assert labels == ["Idle", "Main"]
        plt.close(fig)

    def test_percent_imbalance(self, ds: TraceDataset) -> None:
        from charmvz_vis.plots import percent_imbalance

        fig = percent_imbalance(ds, bin_width_us=500_000, time_range=(0, 3_000_000))
        assert isinstance(fig, plt.Figure)
        plt.close(fig)

    def test_paper_percent_imbalance(self, ds: TraceDataset) -> None:
        from charmvz_vis.plots import paper_percent_imbalance

        fig = paper_percent_imbalance(ds, time_points_us=[1_000_000, 2_000_000])
        assert isinstance(fig, plt.Figure)
        plt.close(fig)

    def test_timeline_with_imbalance(self, ds: TraceDataset) -> None:
        from charmvz_vis.plots import timeline_with_imbalance

        fig = timeline_with_imbalance(ds, bin_width_us=500_000, time_range=(0, 3_000_000))
        assert isinstance(fig, plt.Figure)
        assert len(fig.axes) == 2
        plt.close(fig)

    def test_timeline_with_paper_imbalance(self, ds: TraceDataset) -> None:
        from charmvz_vis.plots import timeline_with_paper_imbalance

        fig = timeline_with_paper_imbalance(
            ds,
            bin_width_us=500_000,
            time_range=(0, 3_000_000),
            time_points_us=[1_000_000, 2_000_000],
        )
        assert isinstance(fig, plt.Figure)
        assert len(fig.axes) == 2
        plt.close(fig)
