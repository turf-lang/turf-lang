#!/usr/bin/env python3
"""doc_anchors.py -- every `#anchor` in a Markdown link under docs/ must resolve.

Why this exists: headings in docs/reference/ were renamed and four links kept
pointing at the old anchors (`#for-each-form`, `#4-raw-pointers-ptr-and-t`, ...),
issue #277. check_doc_links.sh only checks that a cited file exists, so a link
whose file is right but whose heading is gone reached readers as a jump to the
top of the page. This check closes that class.

A link is checked when its target is a same-page anchor (`(#x)`) or a relative
path to a `.md` file with an anchor (`(other.md#x)`, `(../a/b.md#x)`). External
URLs are not checked. Anchors are computed the way GitHub renders them:
lowercase, punctuation other than `-` and `_` dropped, each space a `-`, and a
repeated heading gets `-1`, `-2`, ... . Headings inside fenced code blocks do
not count; explicit `<a id="...">`/`<a name="...">` anchors do.

Usage: scripts/check/doc_anchors.py [--quiet]
Exit:  0 = every anchor resolves; 1 = at least one does not.
"""
from __future__ import annotations

import re
import sys
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]
DOCS = REPO / "docs"

FENCE = re.compile(r"^\s*(```|~~~)")
HEADING = re.compile(r"^ {0,3}(#{1,6})\s+(.*?)\s*#*\s*$")
HTML_ANCHOR = re.compile(r"""<a\s+[^>]*?(?:id|name)\s*=\s*["']([^"']+)["']""", re.I)
# [text](target) -- the target has no spaces; an optional "title" may follow.
LINK = re.compile(r"\]\(\s*<?([^)\s>]+)>?(?:\s+\"[^\"]*\")?\s*\)")
INLINE_CODE = re.compile(r"(`+)(.+?)\1")


def slug(heading: str) -> str:
    # Outside code spans, links become their text and inline HTML is dropped.
    # Inside one, `List<T>` and `[](l: List<T>)` are plain text.
    def prose(p: str) -> str:
        p = re.sub(r"!?\[([^\]]*)\]\([^)]*\)", r"\1", p)
        return re.sub(r"<[^>]+>", "", p)
    parts = re.split(r"(`+[^`]*`+)", heading)
    text = "".join(p if p.startswith("`") else prose(p) for p in parts)
    text = text.lower()
    text = re.sub(r"[^\w\- ]", "", text)                         # \w keeps letters, digits, _
    return text.replace(" ", "-")


def strip_code(lines: list[str]) -> list[tuple[int, str]]:
    """Lines outside fenced code blocks, with 1-based line numbers."""
    out, fence = [], None
    for n, line in enumerate(lines, 1):
        m = FENCE.match(line)
        if m:
            if fence is None:
                fence = m[1]
            elif m[1] == fence:
                fence = None
            continue
        if fence is None:
            out.append((n, line))
    return out


_anchor_cache: dict[Path, set[str]] = {}


def anchors(md: Path) -> set[str]:
    if md not in _anchor_cache:
        found: set[str] = set()
        seen: dict[str, int] = {}
        for _, line in strip_code(md.read_text(errors="replace").splitlines()):
            found.update(HTML_ANCHOR.findall(line))
            m = HEADING.match(line)
            if not m:
                continue
            base = slug(m[2])
            k = seen.get(base, 0)
            seen[base] = k + 1
            found.add(base if k == 0 else f"{base}-{k}")
        _anchor_cache[md] = found
    return _anchor_cache[md]


def main() -> int:
    quiet = "--quiet" in sys.argv[1:]
    failed = checked = 0
    pages = sorted(DOCS.rglob("*.md"))
    for md in pages:
        for n, line in strip_code(md.read_text(errors="replace").splitlines()):
            # A link written inside inline code is an example, not a link.
            for target in LINK.findall(INLINE_CODE.sub("", line)):
                if "#" not in target or re.match(r"^[a-z][a-z0-9+.-]*:", target, re.I):
                    continue
                path, _, frag = target.partition("#")
                if not frag:
                    continue
                if path and not path.endswith(".md"):
                    continue
                dest = (md.parent / path).resolve() if path else md
                if not dest.is_file():
                    continue  # a missing file is check_doc_links.sh's to report
                checked += 1
                if frag not in anchors(dest):
                    rel = md.relative_to(REPO).as_posix()
                    print(f"BROKEN ANCHOR {rel}:{n} -> {target}")
                    failed += 1
    if failed:
        print(f"\n{failed} broken anchor(s). Point each link at the heading's current anchor.")
        return 1
    if not quiet:
        print(f"OK {checked} anchored links across {len(pages)} pages under docs/, all resolve.")
    return 0


if __name__ == "__main__":
    sys.exit(main())
