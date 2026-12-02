"""Tests for EVENT command."""

import pytest

from lib.assertions import assert_error, parse_results, result_ids
from lib.ids import unique_id

_ARITY = "EVENT requires at least 3 arguments: <ctx> <type> <id> [<score>]"


@pytest.mark.commands
class TestEvent:
    def test_event_add_basic(self, nvecd):
        assert nvecd.event("ctx_test", "item1", 100) == "OK EVENT"

    def test_event_add_multiple(self, nvecd):
        for i in range(5):
            assert nvecd.event("ctx_multi", f"item_{i}", 100 - i * 10) == "OK EVENT"

    def test_event_del_helper_sends_no_score(self, nvecd):
        """DEL takes no score on the wire, so the helper drops the one it is given."""
        assert nvecd.event("ctx_del", "item_del", 100) == "OK EVENT"
        assert nvecd.event("ctx_del", "item_del", 0, action="DEL") == "OK EVENT"

    def test_event_invalid_score(self, nvecd):
        resp = nvecd.tcp_command("EVENT ctx1 ADD item1 notanumber")
        assert_error(resp, "ARG", "Failed to parse integer: notanumber")

    def test_event_missing_args(self, nvecd):
        assert_error(nvecd.tcp_command("EVENT ctx1 ADD"), "SYNTAX", _ARITY)

    def test_event_empty_context(self, nvecd):
        assert_error(nvecd.tcp_command("EVENT"), "SYNTAX", _ARITY)


@pytest.fixture
def tag(nvecd):
    """A metadata tag unique to one test; items labelled with it are the only ones TOP lists."""
    return unique_id("event_state")


@pytest.fixture
def labelled(nvecd, new_item, tag):
    """Mint an item carrying the test's tag."""

    def mint(prefix: str) -> str:
        item = new_item(prefix)
        assert nvecd.metaset(item, {"suite": tag}) == "OK METASET"
        return item

    return mint


def popularity(nvecd, tag: str) -> dict[str, float]:
    return dict(parse_results(nvecd.top(100, filter_expr=f"suite:{tag}")))


@pytest.mark.commands
class TestEventStateTransitions:
    """A context keeps one state per item; the verbs are transitions of that state."""

    def test_add_saturates_at_100(self, nvecd, labelled, tag):
        capped, reference = labelled("ev_capped"), labelled("ev_ref")
        ctx = unique_id("ev_ctx")
        assert nvecd.event(ctx, capped, 70) == "OK EVENT"
        assert nvecd.event(ctx, capped, 60) == "OK EVENT"  # 70 + 60 saturates at 100
        assert nvecd.event(unique_id("ev_ctx"), reference, 100, action="SET") == "OK EVENT"
        scores = popularity(nvecd, tag)
        assert scores[capped] == scores[reference]

    def test_set_overwrites_instead_of_adding(self, nvecd, labelled, tag):
        item, reference = labelled("ev_set"), labelled("ev_ref")
        ctx = unique_id("ev_ctx")
        assert nvecd.event(ctx, item, 80, action="SET") == "OK EVENT"
        assert nvecd.event(ctx, item, 20, action="SET") == "OK EVENT"
        assert nvecd.event(unique_id("ev_ctx"), reference, 20, action="SET") == "OK EVENT"
        scores = popularity(nvecd, tag)
        assert scores[item] == scores[reference]

    def test_resending_a_state_changes_nothing(self, nvecd, labelled, tag):
        item, peer = labelled("ev_resend"), labelled("ev_peer")
        ctx = unique_id("ev_ctx")
        assert nvecd.event(ctx, item, 80, action="SET") == "OK EVENT"
        assert nvecd.event(ctx, peer, 50, action="SET") == "OK EVENT"
        popularity_before = popularity(nvecd, tag)
        sim_before = nvecd.sim(item, 100, mode="events")
        for _ in range(3):
            assert nvecd.event(ctx, item, 80, action="SET") == "OK EVENT"
        assert popularity(nvecd, tag) == popularity_before
        assert nvecd.sim(item, 100, mode="events") == sim_before

    def test_a_changed_score_changes_only_the_difference(self, nvecd, labelled, tag):
        item, reference = labelled("ev_diff"), labelled("ev_ref")
        ctx = unique_id("ev_ctx")
        assert nvecd.event(ctx, item, 40, action="SET") == "OK EVENT"
        assert nvecd.event(ctx, item, 90, action="SET") == "OK EVENT"
        assert nvecd.event(unique_id("ev_ctx"), reference, 90, action="SET") == "OK EVENT"
        scores = popularity(nvecd, tag)
        assert scores[item] == scores[reference]

    def test_del_retracts_popularity_and_co_occurrence(self, nvecd, labelled, tag):
        gone, kept = labelled("ev_gone"), labelled("ev_kept")
        ctx = unique_id("ev_ctx")
        assert nvecd.event(ctx, gone, 80, action="SET") == "OK EVENT"
        assert nvecd.event(ctx, kept, 50, action="SET") == "OK EVENT"
        assert result_ids(nvecd.sim(kept, 100, mode="events")) == [gone]

        assert nvecd.event(ctx, gone, 0, action="DEL") == "OK EVENT"
        assert set(popularity(nvecd, tag)) == {kept}
        assert nvecd.sim(kept, 100, mode="events") == "OK RESULTS 0\r\nEND"

    def test_set_after_del_counts_again(self, nvecd, labelled, tag):
        item, reference = labelled("ev_back"), labelled("ev_ref")
        ctx = unique_id("ev_ctx")
        assert nvecd.event(ctx, item, 60, action="SET") == "OK EVENT"
        assert nvecd.event(ctx, item, 0, action="DEL") == "OK EVENT"
        assert nvecd.event(ctx, item, 30, action="SET") == "OK EVENT"
        assert nvecd.event(unique_id("ev_ctx"), reference, 30, action="SET") == "OK EVENT"
        scores = popularity(nvecd, tag)
        assert scores[item] == scores[reference]
