"""Tests for TOP, the popularity ranking command.

TOP ranks every item the server has seen, so each test confines its query to
items it labelled with a metadata tag of its own.
"""

from dataclasses import dataclass

import pytest

from lib.assertions import assert_error, parse_results, result_ids
from lib.ids import unique_id
from lib.nvecd_client import NvecdClient


@dataclass
class Tag:
    """A metadata tag unique to one test, and the items labelled with it."""

    value: str
    nvecd: NvecdClient
    created_items: list[str]

    def label(self, item: str) -> None:
        """Label an item with this tag and register it for removal at teardown."""
        self.created_items.append(item)
        assert self.nvecd.metaset(item, {"suite": self.value}) == "OK METASET"


@pytest.fixture
def tag(nvecd, created_items) -> Tag:
    return Tag(unique_id("top"), nvecd, created_items)


def top_rows(nvecd, tag: Tag, **options) -> list[tuple[str, float]]:
    return parse_results(nvecd.top(100, filter_expr=f"suite:{tag.value}", **options))


def top_ids(nvecd, tag: Tag, **options) -> list[str]:
    return result_ids(nvecd.top(100, filter_expr=f"suite:{tag.value}", **options))


@pytest.mark.commands
class TestTop:
    def test_orders_by_accumulated_score(self, nvecd, tag):
        names = [f"top_{n}_{tag.value}" for n in ("low", "mid", "high")]
        for item in names:
            tag.label(item)
        assert nvecd.event(f"ctx1_{tag.value}", names[0], 10) == "OK EVENT"
        assert nvecd.event(f"ctx1_{tag.value}", names[1], 30) == "OK EVENT"
        assert nvecd.event(f"ctx1_{tag.value}", names[2], 40) == "OK EVENT"
        # A second context adds to the same item's score.
        assert nvecd.event(f"ctx2_{tag.value}", names[1], 20) == "OK EVENT"
        assert top_ids(nvecd, tag) == [names[1], names[2], names[0]]

    def test_equal_scores_order_by_id(self, nvecd, tag):
        names = [f"top_{n}_{tag.value}" for n in ("b", "a", "c")]
        for item in names:
            tag.label(item)
            assert nvecd.event(f"ctx_{tag.value}", item, 50) == "OK EVENT"
        assert top_ids(nvecd, tag) == sorted(names)

    def test_set_and_del_leave_only_the_current_state(self, nvecd, tag):
        """SET 80, SET 20, DEL ends at 0: the item's contribution is retracted, not accumulated."""
        churned, steady = f"top_churned_{tag.value}", f"top_steady_{tag.value}"
        tag.label(churned)
        tag.label(steady)
        ctx = f"ctx_{tag.value}"
        assert nvecd.event(ctx, churned, 80, action="SET") == "OK EVENT"
        assert nvecd.event(ctx, churned, 20, action="SET") == "OK EVENT"
        assert top_ids(nvecd, tag) == [churned]
        assert nvecd.event(ctx, churned, 0, action="DEL") == "OK EVENT"
        assert nvecd.event(f"ctx_other_{tag.value}", steady, 100) == "OK EVENT"

        assert top_ids(nvecd, tag) == [steady]

    def test_item_without_events_never_appears(self, nvecd, tag):
        silent = f"top_silent_{tag.value}"
        tag.label(silent)
        assert nvecd.vecset(silent, [1.0, 0.0, 0.0]) == "OK VECSET"
        assert top_ids(nvecd, tag) == []

    def test_exclude_drops_named_ids(self, nvecd, tag):
        names = [f"top_{n}_{tag.value}" for n in ("a", "b")]
        for item in names:
            tag.label(item)
            assert nvecd.event(f"ctx_{tag.value}", item, 50) == "OK EVENT"
        assert top_ids(nvecd, tag, exclude=[names[0]]) == [names[1]]

    def test_diversify_caps_each_value(self, nvecd, tag, created_items):
        names = [f"top_{n}_{tag.value}" for n in ("a", "b", "c")]
        for item, score, group in zip(names, (90, 80, 70), ("x", "x", "y"), strict=True):
            created_items.append(item)
            assert nvecd.metaset(item, {"suite": tag.value, "group": group}) == "OK METASET"
            assert nvecd.event(f"ctx_{tag.value}", item, score) == "OK EVENT"
        assert top_ids(nvecd, tag, diversify="group:1") == [names[0], names[2]]

    @pytest.mark.parametrize(
        ("option", "message"),
        [
            ("explain=on", "explain option is not supported"),
            ("min_score=0.5", "Invalid TOP option: min_score=0.5"),
            ("using=events", "Invalid TOP option: using=events"),
            ("adaptive=on", "Invalid TOP option: adaptive=on"),
        ],
    )
    def test_refuses_options_that_have_no_meaning_for_popularity(self, nvecd, option, message):
        assert_error(nvecd.tcp_command(f"TOP 5 {option}"), "SYNTAX", message)

    def test_requires_top_k(self, nvecd):
        assert_error(
            nvecd.tcp_command("TOP"),
            "SYNTAX",
            "TOP requires at least 1 argument: <top_k>",
        )
