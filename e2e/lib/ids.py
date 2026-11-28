"""Ids unique to one test, so the shared server's earlier state never leaks in."""

from __future__ import annotations

from uuid import uuid4


def unique_id(prefix: str) -> str:
    """``<prefix>_<random hex>``, an id no other test uses."""
    return f"{prefix}_{uuid4().hex}"
