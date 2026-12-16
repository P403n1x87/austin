from test.cunit.py_string import string_remote

import pytest

# (minor, free-threaded)
LAYOUTS = [(10, 0), (11, 0), (12, 0), (13, 0), (13, 1), (14, 0), (14, 1), (15, 1)]


def read(layout, text, kind=None, ascii=None, compact=1, data=None):
    minor, ft = layout
    if kind is None:
        m = max(map(ord, text), default=0)
        kind = 1 if m < 0x100 else 2 if m < 0x10000 else 4
    if ascii is None:
        ascii = int(all(ord(c) < 0x80 for c in text))
    if data is None:
        data = text.encode({1: "latin-1", 2: "utf-16-le", 4: "utf-32-le"}[kind])
    return string_remote(minor, ft, kind, compact, ascii, data, len(data) // kind)


@pytest.mark.parametrize("layout", LAYOUTS)
@pytest.mark.parametrize(
    "text",
    ["", "hello", "naïve_café", "Ωμέγα_函数", "emoji_🐍_name"],
)
@pytest.mark.parametrize("compact", [1, 0])
def test_string_remote_valid(layout, text, compact):
    assert read(layout, text, compact=compact).decode() == text


@pytest.mark.parametrize("layout", LAYOUTS)
def test_string_remote_garbage_ascii(layout):
    # Pointer bytes posing as an ASCII string.
    data = bytes.fromhex("304e33eddf7f0000")
    assert read(layout, "", kind=1, ascii=1, data=data) is None


@pytest.mark.parametrize("layout", LAYOUTS)
@pytest.mark.parametrize("kind", [2, 4])
def test_string_remote_ascii_wrong_kind(layout, kind):
    assert read(layout, "hello", kind=kind, ascii=1) is None


@pytest.mark.parametrize("layout", LAYOUTS)
@pytest.mark.parametrize(
    "text,kind",
    [
        ("hello", 1),  # non-ASCII latin-1 with only ASCII characters
        ("naïve", 2),  # all characters < 0x100
        ("Ωμέγα", 4),  # all characters < 0x10000
    ],
)
def test_string_remote_non_canonical_kind(layout, text, kind):
    assert read(layout, text, kind=kind, ascii=0) is None


@pytest.mark.parametrize("layout", LAYOUTS)
def test_string_remote_beyond_unicode(layout):
    data = (0x1F40D).to_bytes(4, "little") + (0x110000).to_bytes(4, "little")
    assert read(layout, "", kind=4, ascii=0, data=data) is None


@pytest.mark.parametrize("layout", LAYOUTS)
def test_string_remote_lone_surrogate(layout):
    # CPython allows lone surrogates; they come out as U+FFFD.
    assert (
        read(
            layout,
            "a\ud800",
            kind=2,
            ascii=0,
            data="a\ud800".encode("utf-16-le", "surrogatepass"),
        ).decode()
        == "a\ufffd"
    )
