"""Minimal JSON client for the nvecd HTTP API."""

from __future__ import annotations

import json
import urllib.error
import urllib.parse
import urllib.request
from typing import Any


def explored_rows(payload: dict[str, Any]) -> list[tuple[str, float]] | None:
    """The ``explored`` rows of a /rec response as ``(id, score)``; None when the key is absent."""
    if "explored" not in payload:
        return None
    return [(row["id"], row["score"]) for row in payload["explored"]]


class NvecdHttp:
    """One request per call; returns ``(status, parsed JSON body)`` for success and error alike."""

    def __init__(self, host: str, port: int, password: str | None = None) -> None:
        self.base = f"http://{host}:{port}"
        self.password = password

    def request_with_headers(
        self,
        method: str,
        path: str,
        body: dict[str, Any] | None = None,
        authenticated: bool = True,
        timeout: float = 30.0,
    ) -> tuple[int, dict[str, str], Any]:
        """Like ``request`` but also returns the response headers, keyed in lowercase."""
        data = None if body is None else json.dumps(body).encode("utf-8")
        request = urllib.request.Request(self.base + path, data=data, method=method)
        if data is not None:
            request.add_header("Content-Type", "application/json")
        if self.password is not None and authenticated:
            request.add_header("Authorization", f"Bearer {self.password}")
        try:
            with urllib.request.urlopen(request, timeout=timeout) as response:
                headers = {key.lower(): value for key, value in response.headers.items()}
                return response.status, headers, json.loads(response.read().decode("utf-8"))
        except urllib.error.HTTPError as error:
            headers = {key.lower(): value for key, value in error.headers.items()}
            return error.code, headers, json.loads(error.read().decode("utf-8"))

    def request(self, method: str, path: str, *args: Any, **kwargs: Any) -> tuple[int, Any]:
        status, _, payload = self.request_with_headers(method, path, *args, **kwargs)
        return status, payload

    def get(self, path: str, **kwargs: Any) -> tuple[int, Any]:
        return self.request("GET", path, None, **kwargs)

    def post(self, path: str, body: dict[str, Any], **kwargs: Any) -> tuple[int, Any]:
        return self.request("POST", path, body, **kwargs)

    def delete(self, path: str, body: dict[str, Any], **kwargs: Any) -> tuple[int, Any]:
        return self.request("DELETE", path, body, **kwargs)

    def sim(self, item: str, top_k: int, **fields: Any) -> tuple[int, Any]:
        """POST /sim; keyword fields (``mode``, ``events_norm``, ``fusion_method``, ...) go in the body."""
        return self.post("/sim", {"id": item, "top_k": top_k, **fields})

    def rec(
        self, ctx: str, top_k: int, explore: tuple[float, float] | None = None, **fields: Any
    ) -> tuple[int, Any]:
        """POST /rec; ``explore`` is ``(ratio, max_popularity)``, sent as the ``explore`` object."""
        body = {"ctx": ctx, "top_k": top_k, **fields}
        if explore is not None:
            body["explore"] = {"ratio": explore[0], "max_popularity": explore[1]}
        return self.post("/rec", body)

    def ctxdel(self, ctx: str) -> tuple[int, Any]:
        return self.delete("/context", {"ctx": ctx})

    def ctxget(self, ctx: str, **kwargs: Any) -> tuple[int, Any]:
        return self.get("/context?ctx=" + urllib.parse.quote(ctx, safe=""), **kwargs)

    def delete_by_query(self, path: str, query: str, **kwargs: Any) -> tuple[int, Any]:
        """DELETE with the identifier in the query string and no body."""
        return self.request("DELETE", f"{path}?{query}", None, **kwargs)
