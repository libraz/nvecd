import pytest

from lib.nvecd_client import MULTI_LINE_REPLY_WORDS, _complete_response_length


@pytest.mark.parametrize(
    ("reply", "expected"),
    [
        # Partial: the header alone, or rows without the closing END.
        (b"OK RESULTS 2\r\n", None),
        (b"OK RESULTS 2\r\nfirst 0.9\r\nsecond 0.8\r\n", None),
        (b"OK RESULTS 0\r\nEND", None),
        # A row whose id is END is data; only the line that is exactly END closes the reply.
        (b"OK RESULTS 1\r\nEND 0.5\r\n", None),
        (b"OK RESULTS 1\r\nEND 0.5\r\nEND\r\n", len(b"OK RESULTS 1\r\nEND 0.5\r\nEND\r\n")),
        (b"OK RESULTS 0\r\nEND\r\n", len(b"OK RESULTS 0\r\nEND\r\n")),
        # END follows EXPLAIN/EXPLORE/DEBUG blocks.
        (b"OK RESULTS 1\r\na 0.5\r\n# EXPLAIN 1\r\na x=1\r\n", None),
        (
            b"OK RESULTS 1\r\na 0.5\r\n# EXPLAIN 1\r\na x=1\r\nEND\r\n",
            len(b"OK RESULTS 1\r\na 0.5\r\n# EXPLAIN 1\r\na x=1\r\nEND\r\n"),
        ),
        # Bytes past the reply are left for the next one.
        (b"OK RESULTS 0\r\nEND\r\nOK EVENT\r\n", len(b"OK RESULTS 0\r\nEND\r\n")),
        (b"# Server\r\nversion:0.1\r\n", len(b"# Server\r\n")),
        (b"OK INFO\r\n# Server\r\nversion:0.1\r\n", None),
        (
            b"OK INFO\r\n# Server\r\nversion:0.1\r\nEND\r\n",
            len(b"OK INFO\r\n# Server\r\nversion:0.1\r\nEND\r\n"),
        ),
        (b"+OK\r\nbody\r\n", None),
        (b"+OK\r\nbody\r\nEND\r\n", len(b"+OK\r\nbody\r\nEND\r\n")),
        # Single-line replies, errors included, and RESP-looking lines end at their first line.
        (b"OK SET\r\nOK EVENT\r\n", len(b"OK SET\r\n")),
        (b"OK AUTH\r\n", len(b"OK AUTH\r\n")),
        (b"ERROR ARG bad\r\nEND\r\n", len(b"ERROR ARG bad\r\n")),
        (b"$2\r\n60\r\n", len(b"$2\r\n")),
        (b"OK RESULTSX\r\n", len(b"OK RESULTSX\r\n")),
        (b"OK", None),
    ],
)
def test_reply_framing_follows_the_first_line(reply: bytes, expected: int | None) -> None:
    assert _complete_response_length(reply) == expected


@pytest.mark.parametrize("word", MULTI_LINE_REPLY_WORDS)
def test_every_multi_line_word_waits_for_end(word: str) -> None:
    header = f"OK {word} 1\r\n".encode()
    assert _complete_response_length(header + b"row\r\n") is None
    complete = header + b"row\r\nEND\r\n"
    assert _complete_response_length(complete) == len(complete)
