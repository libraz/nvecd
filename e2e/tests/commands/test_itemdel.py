"""Tests for ITEMDEL, the permanent item deletion command.

Deletion is permanent and the suite shares one server, so every id this module
deletes is minted inside the test that deletes it and used nowhere else.
"""

import pytest

from lib.assertions import assert_error, result_ids
from lib.ids import unique_id


@pytest.mark.commands
class TestItemdel:
    @pytest.fixture
    def scene(self, nvecd, new_item):
        """A doomed item with events, a vector and metadata, next to a live neighbour."""
        tag = unique_id("itemdel_suite")
        doomed, neighbour = new_item("itemdel"), new_item("itemdel_peer")
        ctx = unique_id("itemdel_ctx")
        assert nvecd.event(ctx, doomed, 100) == "OK EVENT"
        assert nvecd.event(ctx, neighbour, 90) == "OK EVENT"
        assert nvecd.vecset(doomed, [1.0, 0.0, 0.0]) == "OK VECSET"
        assert nvecd.vecset(neighbour, [0.9, 0.1, 0.0]) == "OK VECSET"
        assert nvecd.metaset(doomed, {"suite": tag}) == "OK METASET"
        assert nvecd.metaset(neighbour, {"suite": tag}) == "OK METASET"
        return {"doomed": doomed, "neighbour": neighbour, "ctx": ctx, "tag": tag}

    def test_acknowledges_and_is_idempotent(self, nvecd, scene):
        assert nvecd.itemdel(scene["doomed"]) == "OK ITEMDEL"
        assert nvecd.itemdel(scene["doomed"]) == "OK ITEMDEL"

    def test_unknown_id_is_accepted(self, nvecd):
        assert nvecd.itemdel(unique_id("itemdel")) == "OK ITEMDEL"

    def test_item_disappears_from_every_query(self, nvecd, scene):
        doomed, neighbour = scene["doomed"], scene["neighbour"]
        assert doomed in result_ids(nvecd.sim(neighbour, 100, mode="events"))
        assert nvecd.itemdel(doomed) == "OK ITEMDEL"

        for mode in ("events", "vectors", "fusion"):
            assert doomed not in result_ids(nvecd.sim(neighbour, 100, mode=mode)), mode
        assert doomed not in result_ids(nvecd.simv([1.0, 0.0, 0.0], 100))
        assert doomed not in result_ids(nvecd.top(100, filter_expr=f"suite:{scene['tag']}"))
        assert nvecd.sim(doomed, 10, mode="events") == "OK RESULTS 0"
        assert_error(
            nvecd.sim(doomed, 10, mode="vectors"),
            "NOTFOUND",
            f"Query vector not found: {doomed}",
        )

    def test_registration_writes_are_refused(self, nvecd, scene):
        doomed = scene["doomed"]
        assert nvecd.itemdel(doomed) == "OK ITEMDEL"
        assert_error(nvecd.vecset(doomed, [1.0, 0.0, 0.0]), "GONE", f"Item is deleted: {doomed}")
        assert_error(nvecd.metaset(doomed, {"suite": "back"}), "GONE", f"Item is deleted: {doomed}")
        assert_error(
            nvecd.tcp_command(f"VECDEL {doomed}"),
            "NOTFOUND",
            f"Vector not found: {doomed}",
        )

    def test_late_events_are_dropped_and_counted(self, nvecd, scene):
        doomed = scene["doomed"]
        before = nvecd.info()
        assert nvecd.itemdel(doomed) == "OK ITEMDEL"
        assert nvecd.event(f"itemdel_late_{scene['tag']}", doomed, 100) == "OK EVENT"
        after = nvecd.info()
        assert after["deleted_items"] == before["deleted_items"] + 1
        assert after["deleted_item_events_dropped"] == before["deleted_item_events_dropped"] + 1
        assert doomed not in result_ids(nvecd.sim(scene["neighbour"], 100, mode="events"))

    def test_requires_exactly_one_id(self, nvecd):
        assert_error(nvecd.tcp_command("ITEMDEL"), "SYNTAX", "ITEMDEL requires 1 argument: <id>")
        assert_error(
            nvecd.tcp_command(f"ITEMDEL {unique_id('itemdel')} {unique_id('itemdel')}"),
            "SYNTAX",
            "ITEMDEL requires 1 argument: <id>",
        )
