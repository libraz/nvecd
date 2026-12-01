"""Minimal JSON client for the nvecd HTTP API."""

from __future__ import annotations

import json
import urllib.error
import urllib.request
from typing import Any


class NvecdHttp:
    """One request per call; returns ``(status, parsed JSON body)`` for success and error alike."""

    def __init__(self, host: str, port: int, password: str | None = None) -> None:
        self.base = f"http://{host}:{port}"
        self.password = password

    def request(
        self,
        method: str,
        path: str,
        body: dict[str, Any] | None = None,
        authenticated: bool = True,
        timeout: float = 30.0,
    ) -> tuple[int, Any]:
        data = None if body is None else json.dumps(body).encode("utf-8")
        request = urllib.request.Request(self.base + path, data=data, method=method)
        if data is not None:
            request.add_header("Content-Type", "application/json")
        if self.password is not None and authenticated:
            request.add_header("Authorization", f"Bearer {self.password}")
        try:
            with urllib.request.urlopen(request, timeout=timeout) as response:
                return response.status, json.loads(response.read().decode("utf-8"))
        except urllib.error.HTTPError as error:
            return error.code, json.loads(error.read().decode("utf-8"))

    def post(self, path: str, body: dict[str, Any], **kwargs: Any) -> tuple[int, Any]:
        return self.request("POST", path, body, **kwargs)

    def delete(self, path: str, body: dict[str, Any], **kwargs: Any) -> tuple[int, Any]:
        return self.request("DELETE", path, body, **kwargs)

    def ctxdel(self, ctx: str) -> tuple[int, Any]:
        return self.delete("/context", {"ctx": ctx})
