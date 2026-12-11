#!/usr/bin/env python3
"""Metal 4 release scrubber.

This tool turns the development tree (metal4-dev) into the public tree by
deleting the diagnostic facility **as syntactic units**, then proving that no
diagnostic token survived.

It is a release tool.  It is tracked on metal4-dev and lists itself in
DELETE_FILES, so a release checkout carries no copy of it.

Usage
-----
    python3 .metal4-release-scrub.py check   [--root DIR] [--json OUT] [--allow-orphans]
    python3 .metal4-release-scrub.py apply   [--root DIR] [--force] [--json OUT] [--allow-orphans]
    python3 .metal4-release-scrub.py verify  [--root DIR] [--build-cmd CMD] [--compile-commands JSON]
    python3 .metal4-release-scrub.py parity  [--root DIR]
    python3 .metal4-release-scrub.py release [--previous REF] [--push] [--compile-commands JSON]
    python3 .metal4-release-scrub.py selftest

Run `apply` from the dev tree; it deletes this file along with the rest of the
diagnostic facility, so the release checkout cannot be scrubbed twice.

`check` is read-only and prints exactly what `apply` would do.  `apply` refuses
a dirty tracked tree unless --force.  `verify` runs the forbidden-token gate on
the tree as it stands, checks that the deletion list is honoured, runs
`git diff --check`, and optionally the build/test command.

Excision contract
-----------------
The source tree is written so every diagnostic can be removed without touching
production behaviour.  A diagnostic is one of:

1. A whole tracked file in DELETE_FILES / DELETE_PREFIXES.
2. A standalone diagnostic macro statement
       MTL_NOTE(...); MTL_PERF_SCOPE(...); MTL_PROBE_LATCH(...); ...
3. A preprocessor region gated on MTL_DEBUG_LOGS / MTL_PERF_ENABLED /
   MTL_DIAGNOSTICS.  An `#else` branch is production and is kept.
4. A marker-annotated unit.  The marker
       // TODO(excise): <level>; <reason>
   applies to the next syntactic unit (or, when inline, the statement on that
   line): a declaration, statement, if/else chain, function, struct or block.
5. A trusted explicit range
       // EXCISE-BEGIN <tag>
       ...
       // EXCISE-END <tag>
   for a diagnostic that is interleaved with production statements.  These
   ranges are for the cases where deleting "the next unit" would be wrong; the
   author is expected to have kept production writes outside the range.

Rules 2, 4 and 5 may not delete a unit containing `return`, `break`, `continue`
or `goto`.  Rule 4's control/statement units are checked against one rule: a
marked standalone unit may *read* anything, but it may only *assign* to
diagnostic state (`diagnostic_*`, `m_diag_*`, ...) or to a variable it declares
itself.  A write to production state is reported as NEEDS-REVIEW, because the
author must widen the annotation to an explicit range that keeps the production
write outside.  The compiler is the second gate; `verify --build-cmd` runs it.

The final gate is a forbidden-token scan over the whole tree.  A single
`MTL_NOTE`, `probe::`, `TODO(excise)` or `diagnostic_` in a surviving file fails
the release.  That is deliberate: it is better to stop and add a marker than to
ship a half-removed probe.

The token gate cannot see the other half of an excision: a declaration whose
only user was removed.  `check` and `apply` therefore also report *orphans* —
an identifier read by an excised line that now occurs exactly once in the whole
release tree and whose surviving occurrence looks like a declaration.  These are
reported, never deleted (the initialiser may call production code, and a
parameter name is part of a signature the call sites already match): mark the
declaration for excision, or `[[maybe_unused]]` the parameter.  `apply` refuses
while any remain; `--allow-orphans` is only for a list that has been read and
found to be false positives.
"""
from __future__ import annotations

import argparse
import collections
import difflib
import hashlib
import json
import os
import re
import shlex
import shutil
import subprocess
import sys
import tempfile
from dataclasses import dataclass, field
from pathlib import Path

# ------------------------------------------------------------------ inventory

# Whole files that exist only for the diagnostic facility.
DELETE_FILES = {
    # The tool itself: a release checkout is the input, not another dev tree.
    ".metal4-release-scrub.py",
    "rpcs3/Emu/RSX/MTL/MTLInstrumentation.h",
    "rpcs3/Emu/RSX/MTL/MTLCapture.cpp",
    "rpcs3/Emu/RSX/MTL/MTLCapture.h",
    "rpcs3/Emu/RSX/MTL/MTLDiagnosticState.h",
    "rpcs3/Emu/RSX/MTL/MTLFrameCapture.cpp",
    "rpcs3/Emu/RSX/MTL/MTLFrameCapture.h",
    "rpcs3/Emu/RSX/MTL/MTLWindowDiagnostics.h",
    "rpcs3/Emu/RSX/Core/RSXProgramWriteWatch.h",
    "rpcs3/Emu/RSX/Common/rsx_surface_diag.h",
}

# Subtrees that exist only for the investigation.
DELETE_PREFIXES = (
    "docs/research/",
)

# Test sources removed above, also removed from CMakeLists.  The state,
# mapping and interpreter suites test shipped code and ship with it.
DELETED_TEST_LINES: tuple[str, ...] = ()

# A release tree may not contain any of these.
FORBIDDEN = (
    ("diagnostic macro", re.compile(r"\bMTL_(?:NOTE_WITNESS|NOTE_DUMP|NOTE|WARN|ERROR|PERF_[A-Z_]+|PROBE_[A-Z_]+)\b")),
    ("diagnostic guard", re.compile(r"\bMTL_(?:DEBUG_LOGS|PERF_ENABLED|DIAGNOSTICS)\b")),
    ("instrumentation include", re.compile(r"(?:MTLInstrumentation|RSXProgramWriteWatch)\.h")),
    ("probe facility", re.compile(r"\b(?:mtl::)?probe::")),
    ("excise marker", re.compile(r"TODO\(excise\)")),
    ("diagnostic symbol", re.compile(r"\b(?:diagnostic_[a-z0-9_]+|m_diag_[a-z0-9_]+|diag_[a-z0-9_]+)")),
    ("FIFO diagnostic", re.compile(r"\b(?:diag_(?:put|read|phase|jump|park|resume|nop|desync)[a-z0-9_]*|on_fifo_desync|fifo_desync[a-z0-9_]*|dispatch_history|dispatch_entry|note_dispatch|note_label_release)\b")),
    ("debug timestamp", re.compile(r"\bdebug_commit_time\b")),
)

SOURCE_SUFFIXES = (".cpp", ".h", ".hpp", ".mm", ".m", ".c", ".cc", ".inc", ".glsl", ".txt")

# Translation units and headers.  A declaration in one of these is read by
# code; a prose file that happens to use the same word is not a use (RE-2).
CODE_SUFFIXES = (".cpp", ".h", ".hpp", ".mm", ".m", ".c", ".cc")



# Writes an explicit range may make: diagnostic state whose name does not
# follow the conventional prefixes (a census counter, a witness label, a
# probe-only sentinel).  RE-3: the exemption is keyed by the range tag, so a
# name that is safe in one range is never silently exempt in another.  A range
# can also name its own writes on the marker line:
#
#     // EXCISE-BEGIN <tag> writes: a,b
#
# Both forms are for state the range itself writes.  A production variable is
# never exempt: widen the range so the production write stays outside it.
EXCISE_WRITES: dict[str, frozenset[str]] = {
    # The witness argument passed to the loss call.  The variable is set only by
    # this range; the call is production and receives zero when the range is
    # excised.
    "fault-witness-wait-target-report": frozenset({"loss_wait_value", "reason"}),
    # The watch's per-thread caller name, fixed for the life of the thread.
    "fp-stage-store-watch-settings": frozenset({"settings"}),
    # The archive name a diagnostic switch has to keep separate.
    "archive-diagnostic-suffix": frozenset({"m_archive_prefix"}),
    # The encoder state machine's witness state.
    "encoder-provenance-frame-capture": frozenset({"encoder_stamp"}),
    "encoder-watch-impl": frozenset({"m_watch_depth", "m_watched_draw", "m_watched_encoder"}),
    "encoder-watch-trap": frozenset({"m_watch_depth"}),
    # The recorder's witness name and the reason text every fault line builds.
    "fault-witness": frozenset({"m_debug_name"}),
    "fault-witness-reason-name": frozenset({"reason"}),
    "fault-witness-drawable-wait": frozenset({"reason"}),
    "fault-witness-present-source": frozenset({"reason"}),
    "fault-witness-error-time": frozenset({"reason"}),
    # The commit's workload summary, read only by the witness.
    "fault-witness-summary-commit": frozenset({
        "buffer_draws", "buffer_interpreter_draws", "buffer_heaviest_draw",
        "buffer_heaviest_vertices", "buffer_heaviest_instances", "buffer_heaviest_span",
        "buffer_heaviest_vp", "buffer_heaviest_fp"}),
    "fault-witness-summary-reset": frozenset({
        "buffer_draws", "buffer_interpreter_draws", "buffer_heaviest_draw",
        "buffer_heaviest_vertices", "buffer_heaviest_instances", "buffer_heaviest_span",
        "buffer_heaviest_vp", "buffer_heaviest_fp"}),
    # The producer ledger's per-thread census flags.
    "fp-producer-ledger": frozenset({
        "flag_stage", "flag_gpu", "flag_surface", "flag_defect", "flag_seed", "flag_heartbeat"}),
    # A frozen fragment-constant offset, and the interpreter refusal clock.
    "freeze-fs-offset-variant": frozenset({"fs_constants_offset"}),
    "interpreter-refusal-breakdown": frozenset({"m_refusal_log_deadline"}),
    # The shader snippet's forced output, used only by the ROP experiment.
    "rop-force-output-discard": frozenset({"_fragment_discard"}),
    "rop-force-output-magenta": frozenset({"ocol0"}),
    # The layer's opaque flag, set from the A/B switch.
    "layer-opaque-switch": frozenset({"opaque"}),
    # The sentinel colour and the reuse poison word.
    "sentinel-clear": frozenset({"clear_color"}),
    "texture-reuse-poison": frozenset({"clear_word"}),
    "texture-upload-poison": frozenset({"clear_word"}),
    # The dispatch ring's write cursor.
    "thread-dispatch-accessors": frozenset({"m_dispatch_history_next"}),
}

# RE-3: a reason that only repeats the tag authorises nothing.  The reason has
# to say what the range does to control flow.
BOILERPLATE_REASON_RE = re.compile(r"^diagnostic-only range\s*:")

# Identifier prefixes that mean "this is part of the diagnostic facility".
DIAG_PREFIXES = (
    "diagnostic_", "m_diag_", "diag_", "probe", "census_", "tape_",
    "deferred_dump", "dump_tex_", "dump_draw_", "fifo_desync", "dispatch_entry",
    "dispatch_history", "note_dispatch", "note_label_release", "on_fifo_desync",
    "debug_commit_time",
)

# ------------------------------------------------------------------ utilities


def git(root: Path, *args: str) -> bytes:
    return subprocess.check_output(["git", "-C", str(root), *args])


def tracked_files(root: Path) -> list[str]:
    raw = git(root, "ls-files", "-z")
    return [p for p in raw.decode("utf-8", "surrogateescape").split("\0") if p]


def read_text(path: Path) -> tuple[str, bool]:
    raw = path.read_bytes()
    crlf = b"\r\n" in raw
    text = raw.decode("utf-8", "surrogateescape").replace("\r\n", "\n").replace("\r", "\n")
    return text, crlf


def write_text(path: Path, text: str, crlf: bool) -> None:
    if crlf:
        text = text.replace("\n", "\r\n")
    path.write_bytes(text.encode("utf-8", "surrogateescape"))


def line_of(text: str, pos: int) -> int:
    return text.count("\n", 0, pos) + 1


def line_start(text: str, pos: int) -> int:
    return text.rfind("\n", 0, pos) + 1


def line_end(text: str, pos: int) -> int:
    end = text.find("\n", pos)
    return len(text) if end < 0 else end


def skip_trivia(text: str, i: int) -> int:
    n = len(text)
    while i < n:
        if text[i] in " \t\r\n":
            i += 1
        elif text.startswith("//", i):
            j = text.find("\n", i)
            i = n if j < 0 else j + 1
        elif text.startswith("/*", i):
            j = text.find("*/", i + 2)
            i = n if j < 0 else j + 2
        else:
            break
    return i


def skip_raw_string(text: str, i: int) -> int:
    """i points at R in R"delim( ... )delim"."""
    paren = text.find("(", i + 2)
    if paren < 0:
        return len(text)
    delim = text[i + 2:paren]
    close = ")" + delim + '"'
    end = text.find(close, paren + 1)
    return len(text) if end < 0 else end + len(close)


def skip_quoted(text: str, i: int) -> int:
    quote = text[i]
    j = i + 1
    n = len(text)
    while j < n:
        if text[j] == "\\":
            j += 2
            continue
        if text[j] == quote:
            return j + 1
        j += 1
    return n


def match_pair(text: str, i: int) -> int:
    """Return the index of the delimiter matching text[i], or -1."""
    opener = text[i]
    closer = {"(": ")", "[": "]", "{": "}"}.get(opener)
    if closer is None:
        return -1
    depth = 0
    j = i
    n = len(text)
    while j < n:
        if text.startswith("//", j):
            k = text.find("\n", j)
            j = n if k < 0 else k + 1
            continue
        if text.startswith("/*", j):
            k = text.find("*/", j + 2)
            j = n if k < 0 else k + 2
            continue
        c = text[j]
        if c == "R" and j + 1 < n and text[j + 1] == '"':
            j = skip_raw_string(text, j)
            continue
        if c == '"':
            j = skip_quoted(text, j)
            continue
        if c == "'":
            j = skip_quoted(text, j)
            continue
        if c == opener:
            depth += 1
        elif c == closer:
            depth -= 1
            if depth == 0:
                return j
        j += 1
    return -1


def statement_end(text: str, i: int) -> int:
    """End (exclusive) of the statement starting at i.  Handles (), [], {}."""
    head = skip_trivia(text, i)
    if head < len(text) and text[head] == "{":
        close = match_pair(text, head)
        if close >= 0:
            return close + 1
    paren = bracket = brace = 0
    j = i
    n = len(text)
    while j < n:
        if text.startswith("//", j):
            k = text.find("\n", j)
            j = n if k < 0 else k + 1
            continue
        if text.startswith("/*", j):
            k = text.find("*/", j + 2)
            j = n if k < 0 else k + 2
            continue
        c = text[j]
        if c == "R" and j + 1 < n and text[j + 1] == '"':
            j = skip_raw_string(text, j)
            continue
        if c in "\"'":
            j = skip_quoted(text, j)
            continue
        if c == "(":
            paren += 1
        elif c == ")":
            paren = max(0, paren - 1)
        elif c == "[":
            bracket += 1
        elif c == "]":
            bracket = max(0, bracket - 1)
        elif c == "{":
            brace += 1
        elif c == "}":
            if brace == 0:
                return j
            brace -= 1
        elif c == ";" and paren == 0 and bracket == 0 and brace == 0:
            return j + 1
        j += 1
    return n


def next_ctrl_body(text: str, i: int) -> int:
    i = skip_trivia(text, i)
    if i >= len(text):
        return i
    if text[i] == "{":
        close = match_pair(text, i)
        return len(text) if close < 0 else close + 1
    return statement_end(text, i)


@dataclass
class Unit:
    start: int
    end: int
    kind: str
    name: str = ""
    code: str = ""


def parse_unit(text: str, start: int) -> Unit | None:
    """Parse one syntactic unit starting at/after `start`."""
    i = skip_trivia(text, start)
    n = len(text)
    if i >= n:
        return None

    # Preprocessor directive.
    if text[i] == "#":
        j = i
        while True:
            k = text.find("\n", j)
            if k < 0:
                return Unit(i, n, "directive", code=text[i:n])
            if text[k - 1] != "\\":
                return Unit(i, k + 1, "directive", code=text[i:k])
            j = k + 1

    m = re.match(r"[A-Za-z_]\w*", text[i:])
    word = m.group(0) if m else ""

    if word in ("if", "for", "while", "switch"):
        paren = text.find("(", i)
        if paren < 0:
            return Unit(i, statement_end(text, i), "statement", code=text[i:statement_end(text, i)])
        close = match_pair(text, paren)
        if close < 0:
            return None
        end = next_ctrl_body(text, close + 1)
        if word == "if":
            while True:
                j = skip_trivia(text, end)
                if not text.startswith("else", j):
                    break
                k = skip_trivia(text, j + 4)
                if text.startswith("if", k):
                    # An else-if chain is parsed as a nested if, so its own
                    # chain terminator is respected.
                    nested = parse_unit(text, k)
                    if nested is None:
                        break
                    end = nested.end
                else:
                    end = next_ctrl_body(text, k)
        return Unit(i, end, "control", code=text[i:end])

    if word == "else":
        return Unit(i, next_ctrl_body(text, i + 4), "control", code=text[i:next_ctrl_body(text, i + 4)])

    if word == "do":
        end = next_ctrl_body(text, i + 2)
        j = skip_trivia(text, end)
        if text.startswith("while", j):
            end = statement_end(text, j)
        return Unit(i, end, "control", code=text[i:end])

    if word in ("struct", "class", "union", "enum", "namespace"):
        brace = text.find("{", i)
        semi = text.find(";", i)
        if brace < 0 or (0 <= semi < brace):
            end = statement_end(text, i)
            return Unit(i, end, "statement", code=text[i:end])
        close = match_pair(text, brace)
        if close < 0:
            return None
        end = close + 1
        j = skip_trivia(text, end)
        if j < n and text[j] == ";":
            end = j + 1
        nm = re.search(r"\b(?:struct|class|union|enum(?:\s+class)?|namespace)\s+([A-Za-z_]\w*)", text[i:brace])
        return Unit(i, end, "type", name=nm.group(1) if nm else "", code=text[i:end])

    if text[i] == "{":
        close = match_pair(text, i)
        if close < 0:
            return None
        end = close + 1
        j = skip_trivia(text, end)
        if j < n and text[j] == ";":
            end = j + 1
        return Unit(i, end, "block", code=text[i:end])

    # Function body or statement.  Find the first '{' or ';' at base depth.
    paren = bracket = 0
    j = i
    brace_at = -1
    semi_at = -1
    eq_at = -1
    while j < n:
        if text.startswith("//", j):
            k = text.find("\n", j)
            j = n if k < 0 else k + 1
            continue
        if text.startswith("/*", j):
            k = text.find("*/", j + 2)
            j = n if k < 0 else k + 2
            continue
        c = text[j]
        if c == "R" and j + 1 < n and text[j + 1] == '"':
            j = skip_raw_string(text, j)
            continue
        if c in "\"'":
            j = skip_quoted(text, j)
            continue
        if c == "(":
            paren += 1
        elif c == ")":
            paren = max(0, paren - 1)
        elif c == "[":
            bracket += 1
        elif c == "]":
            bracket = max(0, bracket - 1)
        elif c == "=" and paren == 0 and bracket == 0:
            eq_at = j
        elif c == "{" and paren == 0 and bracket == 0:
            brace_at = j
            break
        elif c == ";" and paren == 0 and bracket == 0:
            semi_at = j
            break
        j += 1

    if brace_at >= 0 and (eq_at < 0 or eq_at > brace_at):
        close = match_pair(text, brace_at)
        if close < 0:
            return None
        sig = text[i:brace_at]
        calls = re.findall(r"([A-Za-z_]\w*(?:::[A-Za-z_]\w*)*)\s*\(", sig)
        if brace_at == i or not calls:
            # Braced initialisation (`T x{0};`) or a bare block.
            end = close + 1
            j = skip_trivia(text, end)
            if j < n and text[j] == ";":
                end = j + 1
            return Unit(i, end, "statement", code=text[i:end])
        name = calls[-1]
        return Unit(i, close + 1, "function", name=name, code=text[i:close + 1])

    end = semi_at + 1 if semi_at >= 0 else statement_end(text, i)
    return Unit(i, end, "statement", code=text[i:end])


def mask_noncode(text: str) -> str:
    """Replace comments/strings with spaces, preserving newlines and length."""
    out = list(text)
    i = 0
    n = len(text)
    while i < n:
        if text.startswith("//", i):
            j = text.find("\n", i)
            j = n if j < 0 else j
            for k in range(i, j):
                out[k] = " "
            i = j
            continue
        if text.startswith("/*", i):
            j = text.find("*/", i + 2)
            j = n if j < 0 else j + 2
            for k in range(i, j):
                if out[k] != "\n":
                    out[k] = " "
            i = j
            continue
        c = text[i]
        if c == "R" and i + 1 < n and text[i + 1] == '"':
            j = skip_raw_string(text, i)
            for k in range(i, j):
                if out[k] != "\n":
                    out[k] = " "
            i = j
            continue
        if c in "\"'":
            # A digit separator is not a character literal: `5'000'000` must
            # not start a quote that eats the rest of the line (it hid a
            # surviving use and reported a live variable as an orphan).
            if c == "'" and i > 0 and i + 1 < n and text[i - 1].isalnum() and text[i + 1].isalnum():
                i += 1
                continue
            j = skip_quoted(text, i)
            for k in range(i, j):
                if out[k] != "\n":
                    out[k] = " "
            i = j
            continue
        i += 1
    return "".join(out)


def masked_code_deletions(before: str, after: str) -> list[str]:
    """Code lines present in `before` but gone in `after`, comments masked out.

    A commit whose subject scopes it to comments carries no code deletion:
    comparing the masked texts (comments and strings replaced by spaces) says
    whether any code line vanished, whatever the comments around it did.
    """
    def code_lines(text: str) -> collections.Counter:
        lines = collections.Counter()
        for line in mask_noncode(text).splitlines():
            stripped = line.strip()
            if stripped:
                lines[stripped] += 1
        return lines

    return sorted((code_lines(before) - code_lines(after)).elements())


def comment_scope_violations(root: Path) -> list[tuple[str, str]]:
    """Code comment-scoped commits deleted, as (file, line) pairs.

    Every commit being pushed is checked, not only HEAD: a subject that names
    comments (or prose) promises a comment-only change, so any masked code
    line the commit removed is a violation, reported here instead of passing
    silently.  Run before the release squash, whose message never matches.
    """
    base = subprocess.run(["git", "-C", str(root), "rev-parse", "--verify", "-q", "@{u}"],
                          capture_output=True, text=True)
    upstream = base.stdout.strip() if base.returncode == 0 else "origin/metal4"
    revs = subprocess.run(["git", "-C", str(root), "rev-list", f"{upstream}..HEAD"],
                          capture_output=True, text=True)
    commits = revs.stdout.split() if revs.returncode == 0 else ["HEAD"]

    # A fallback base that is not this branch's upstream (a detached release
    # worktree has none) spans unrelated history, whose comment-scoped
    # subjects legitimately changed code.  Only a bounded pushed range is
    # meaningful; anything larger degrades to checking HEAD alone.
    if len(commits) > 200:
        commits = ["HEAD"]

    violations: list[tuple[str, str]] = []

    for commit in commits:
        subject = subprocess.run(["git", "-C", str(root), "log", "-1", "--format=%s", commit],
                                 capture_output=True, text=True)
        if subject.returncode or not re.search(r"(?i)\b(comments?|prose|hygiene)\b", subject.stdout):
            continue

        names = subprocess.run(
            ["git", "-C", str(root), "diff-tree", "--no-commit-id", "--name-only", "-r", commit],
            capture_output=True, text=True)
        if names.returncode:
            continue

        for rel in names.stdout.splitlines():
            if not rel.endswith(CODE_SUFFIXES):
                continue
            before_raw = subprocess.run(
                ["git", "-C", str(root), "show", f"{commit}^:{rel}"], capture_output=True)
            after_raw = subprocess.run(
                ["git", "-C", str(root), "show", f"{commit}:{rel}"], capture_output=True)
            if before_raw.returncode or after_raw.returncode:
                continue
            before = before_raw.stdout.decode("utf-8", "surrogateescape")
            after = after_raw.stdout.decode("utf-8", "surrogateescape")
            for line in masked_code_deletions(before, after):
                violations.append((rel, line))
    return violations


def iter_code_regex(text: str, pattern: re.Pattern[str]):
    i = 0
    n = len(text)
    while i < n:
        if text.startswith("//", i):
            k = text.find("\n", i)
            i = n if k < 0 else k + 1
            continue
        if text.startswith("/*", i):
            k = text.find("*/", i + 2)
            i = n if k < 0 else k + 2
            continue
        c = text[i]
        if c == "R" and i + 1 < n and text[i + 1] == '"':
            i = skip_raw_string(text, i)
            continue
        if c in "\"'":
            i = skip_quoted(text, i)
            continue
        m = pattern.match(text, i)
        if m:
            yield m
            i = m.end()
        else:
            i += 1


DIAG_WORD_RE = re.compile(r"\b(?:diagnostic_|m_diag_|diag_|probe|census_|tape_|deferred_dump|dump_tex_|dump_draw_|m_label_probe)")

DIAG_MACRO_NAME_RE = re.compile(r"\b(?:MTL_(?:NOTE_WITNESS|NOTE_DUMP|NOTE|WARN|ERROR|PERF_[A-Z_]+|PROBE_[A-Z_]+))\b")


def identifiers(code: str) -> list[str]:
    return re.findall(r"\b[A-Za-z_]\w*\b", code)


def declared_locals(code: str) -> set[str]:
    names: set[str] = set()
    for m in re.finditer(
        r"(?:const\s+|static\s+|constexpr\s+)?(?:auto|bool|u8|u16|u32|u64|s32|s64|f32|f64|usz|std::\w+|[A-Z]\w*)\s+([A-Za-z_]\w*)\s*(?:[=({;])",
        code,
    ):
        names.add(m.group(1))
    for m in re.finditer(r"for\s*\(\s*(?:const\s+)?(?:auto|u32|u64|s32|s64|usz)\s+([A-Za-z_]\w*)", code):
        names.add(m.group(1))
    return names


def is_diagnostic_expr(code: str) -> bool:
    """True when the unit is exactly one diagnostic macro call (with or without
    the trailing semicolon).  Such a unit needs no further checking: the whole
    statement is the facility."""
    stripped = mask_noncode(code).strip().rstrip(";").strip()
    m = DIAG_MACRO_NAME_RE.match(stripped)
    if not m:
        return False
    rest = stripped[m.end():].lstrip()
    return rest.startswith("(")


def validate_code_unit(unit: Unit) -> str | None:
    """Return a reason string when a statement/control unit is not provably
    diagnostic-only, else None.

    The contract for a marked standalone unit: it may read production state but
    may not write it.  Writes are the only way a diagnostic deletes behaviour
    when removed."""
    if is_diagnostic_expr(unit.code):
        return None
    code = mask_noncode(unit.code)
    if re.search(r"\b(return|break|continue|goto)\b", code):
        return "control transfer inside diagnostic unit"
    locals_ = declared_locals(code)
    for m in re.finditer(r"\b([A-Za-z_]\w*)\s*(?:=(?!=)|(?:<<|>>|[+\-*/%&|^])=|\+\+|--)", code):
        target = m.group(1)
        if target in locals_ or DIAG_WORD_RE.match(target):
            continue
        return f"writes non-diagnostic variable '{target}'"
    return None


# ------------------------------------------------------------------ edit engine


@dataclass
class Edit:
    path: str
    start: int
    end: int
    rule: str
    preview: str
    line: int


@dataclass
class Review:
    path: str
    line: int
    reason: str
    preview: str


@dataclass
class Result:
    text: str
    edits: list[Edit] = field(default_factory=list)
    reviews: list[Review] = field(default_factory=list)
    # The accepted spans, so the parity gate (RE-4) can inspect what a range
    # removed without re-parsing the file.
    spans: list[tuple[int, int, str]] = field(default_factory=list)


Span = tuple[int, int, str]


def apply_spans(text: str, spans: list[Span], path: str,
                edits: list[Edit]) -> str:
    spans = sorted(spans, key=lambda s: (s[0], s[1]))
    last = -1
    for start, end, rule in spans:
        if start < last:
            raise RuntimeError(f"overlapping excise spans in {path} at {line_of(text, start)}")
        last = end
        edits.append(Edit(path, start, end, rule, text[start:min(end, start + 120)].replace("\n", " "), line_of(text, start)))
    for start, end, _ in reversed(spans):
        head, tail = text[:start], text[end:]
        # A deletion can leave several blank lines at the splice; keep at most two
        # (three newlines).  The collapse is local to the splice: a blank run
        # elsewhere in the file is not part of the excision and is left alone, so
        # an untouched file is never rewritten and an edited file keeps its
        # pre-existing blank runs.
        lead = len(head) - len(head.rstrip("\n"))
        trail = len(tail) - len(tail.lstrip("\n"))
        if lead + trail >= 4:
            text = head[:len(head) - lead] + "\n" * 3 + tail[trail:]
        else:
            text = head + tail
    return text


def line_offsets(text: str) -> list[int]:
    lines = text.splitlines(True)
    offsets: list[int] = []
    pos = 0
    for line in lines:
        offsets.append(pos)
        pos += len(line)
    offsets.append(pos)
    return offsets


def merge_spans(text: str, path: str, spans: list[Span],
                reviews: list[Review]) -> list[Span]:
    """Sort spans and drop the ones that are contained in an earlier span.

    A partial overlap means two annotations disagree about a region, which is a
    tree bug: report it and keep the earlier span.  Dropping the later span is
    fail-closed, because the surviving tokens then trip the residual gate."""
    out: list[Span] = []
    for span in sorted(spans, key=lambda s: (s[0], -s[1])):
        if span[0] >= span[1]:
            continue
        if out and span[0] < out[-1][1]:
            if span[1] <= out[-1][1]:
                continue
            reviews.append(Review(
                path, line_of(text, span[0]), "overlapping annotations drop this deletion",
                text[span[0]:min(span[1], span[0] + 120)].replace("\n", " ")))
            continue
        out.append(span)
    return out


MARKER_RE = re.compile(r"TODO\(excise\)\s*:")
BARE_MARKER_RE = re.compile(r"TODO\(excise\)")
GUARD_RE = re.compile(r"\bMTL_(?:DEBUG_LOGS|PERF_ENABLED|DIAGNOSTICS)\b|\bMTL_PROBE\b")


def _comment_block_start(lines: list[str], idx: int) -> int:
    """If the comment block immediately above line `idx` carries a marker, its
    start, else `idx`."""
    start = idx
    while start > 0 and lines[start - 1].strip().startswith("//"):
        start -= 1
    if start < idx and any(BARE_MARKER_RE.search(lines[k]) for k in range(start, idx)):
        return start
    return idx


def collect_guard_spans(text: str, path: str,
                        reviews: list[Review]) -> list[Span]:
    lines = text.splitlines(True)
    offsets = line_offsets(text)
    spans: list[Span] = []
    idx = 0
    while idx < len(lines):
        line = lines[idx]
        if not re.match(r"\s*#\s*(?:if|ifdef|ifndef)\b", line) or not GUARD_RE.search(line):
            idx += 1
            continue
        depth = 1
        else_idx = None
        elif_seen = False
        j = idx + 1
        while j < len(lines):
            if re.match(r"\s*#\s*if(?:def|ndef)?\b", lines[j]):
                depth += 1
            elif re.match(r"\s*#\s*endif\b", lines[j]):
                depth -= 1
                if depth == 0:
                    break
            elif depth == 1 and re.match(r"\s*#\s*else\b", lines[j]):
                else_idx = j
            elif depth == 1 and re.match(r"\s*#\s*elif\b", lines[j]):
                elif_seen = True
            j += 1
        if j >= len(lines):
            reviews.append(Review(path, idx + 1, "unbalanced diagnostic guard", line.strip()[:120]))
            break
        if elif_seen:
            reviews.append(Review(path, idx + 1, "diagnostic guard has an #elif branch", line.strip()[:120]))
            idx = j + 1
            continue
        begin = _comment_block_start(lines, idx)
        if else_idx is None:
            spans.append((offsets[begin], offsets[j + 1], f"guard-region:#{idx + 1}"))
        else:
            # The #else body is production: keep it, drop the header and #endif.
            spans.append((offsets[begin], offsets[else_idx + 1], f"guard-if-else:#{idx + 1}"))
            spans.append((offsets[j], offsets[j + 1], f"guard-endif:#{j + 1}"))
        idx = j + 1
    return spans


def collect_marker_spans(text: str, path: str, guarded: list[Span],
                         reviews: list[Review]) -> list[Span]:
    lines = text.splitlines(True)
    offsets = line_offsets(text)
    spans: list[Span] = []
    for idx, line in enumerate(lines):
        if not MARKER_RE.search(line):
            continue
        start_of_line = offsets[idx]
        if any(s[0] <= start_of_line < s[1] for s in guarded + spans):
            continue

        code_before = line.split("//", 1)[0]
        inline = bool(code_before.strip())
        if inline:
            parse_from = start_of_line + (len(line) - len(line.lstrip()))
        else:
            parse_from = offsets[idx + 1] if idx + 1 < len(lines) else len(text)

        unit = parse_unit(text, parse_from)
        if unit is None:
            reviews.append(Review(path, idx + 1, "marker has no parseable unit", line.strip()[:120]))
            continue

        if unit.kind == "directive":
            # A guard or include owns this; the prose pass removes the marker if
            # the directive is not itself being deleted.
            continue

        if unit.kind in ("function", "type"):
            short = unit.name.split("::")[-1] if unit.name else ""
            whole = "whole-unit" in line.lower()
            if not short:
                reviews.append(Review(path, idx + 1, "marker on an unnamed definition", line.strip()[:120]))
                continue
            if not DIAG_WORD_RE.match(short) and not whole:
                reviews.append(Review(path, idx + 1,
                    f"definition '{short}' is not diagnostic-named; mark it whole-unit if it must go",
                    line.strip()[:120]))
                continue
        else:
            reason = validate_code_unit(unit)
            if reason:
                reviews.append(Review(path, idx + 1, reason, unit.code.strip().replace("\n", " ")[:160]))
                continue

        end = unit.end
        if inline:
            end = max(end, line_end(text, start_of_line))
        if end < len(text) and text[end] == "\n":
            end += 1
        else:
            eol = line_end(text, end)
            if eol < len(text):
                end = max(end, eol + 1)
        spans.append((start_of_line if not inline else start_of_line, end, f"marker:{unit.kind}"))
    return spans


MACRO_RE = re.compile(r"\b(MTL_(?:NOTE_WITNESS|NOTE_DUMP|NOTE|WARN|ERROR|PERF_[A-Z_]+|PROBE_[A-Z_]+))\s*\(")


def collect_macro_spans(text: str, path: str, covered: list[Span],
                        reviews: list[Review]) -> list[Span]:
    spans: list[Span] = []
    for m in list(iter_code_regex(text, MACRO_RE)):
        start = line_start(text, m.start())
        if any(s[0] <= m.start() < s[1] for s in covered):
            continue
        if text[start:m.start()].strip():
            reviews.append(Review(path, line_of(text, m.start()), "macro embedded in an expression", text[start:line_end(text, m.start())].strip()[:160]))
            continue
        end = statement_end(text, m.start())
        after = text[end:line_end(text, end)]
        if after.strip() and not after.strip().startswith("//"):
            reviews.append(Review(path, line_of(text, m.start()), "macro statement has trailing code", after.strip()[:120]))
            continue
        end = line_end(text, end)
        if end < len(text):
            end += 1
        spans.append((start, end, "macro"))
    return spans


def collect_include_spans(text: str, path: str) -> list[Span]:
    spans: list[Span] = []
    lines = text.splitlines(True)
    offsets = line_offsets(text)
    for m in re.finditer(r'(?m)^[ \t]*#\s*include\s*"(?:MTLInstrumentation|RSXProgramWriteWatch|MTLCapture|MTLDiagnosticState|MTLFrameCapture|MTLWindowDiagnostics)\.h"[ \t]*\n?', text):
        begin = _comment_block_start(lines, line_of(text, m.start()) - 1)
        spans.append((offsets[begin], m.end(), "include"))
    for m in re.finditer(r'(?m)^[ \t]*using\s+namespace\s+mtl::capture\s*;[ \t]*\n?', text):
        begin = _comment_block_start(lines, line_of(text, m.start()) - 1)
        spans.append((offsets[begin], m.end(), "include"))
    return spans


def collect_prose_marker_spans(text: str, path: str, covered: list[Span],
                               reviews: list[Review]) -> list[Span]:
    spans: list[Span] = []
    for m in re.finditer(r"(?m)^.*$", text):
        line = m.group(0)
        if not BARE_MARKER_RE.search(line):
            continue
        if any(s[0] <= m.start() < s[1] for s in covered):
            continue
        stripped = line.strip()
        if stripped.startswith("//"):
            spans.append((m.start(), m.end() + (1 if m.end() < len(text) else 0), "prose-marker"))
            continue
        comment_at = line.find("//")
        if comment_at >= 0:
            spans.append((m.start() + comment_at, m.end(), "prose-marker"))
            continue
        reviews.append(Review(path, line_of(text, m.start()), "marker inside a block comment", stripped[:120]))
    return spans


DECL_RE = re.compile(
    r"(?:const\s+|static\s+|constexpr\s+|volatile\s+)*"
    r"(?:auto|bool|u8|u16|u32|u64|s32|s64|f32|f64|usz|void|[A-Za-z_]\w*(?:::\w+)*(?:\s*<[^;{}()]*>)?)"
    r"\s*(?:[*&]+\s*|const\s+|volatile\s+)*([A-Za-z_]\w*)\s*(?:[=({;:,\[])"
)
# A unit that is exactly a data declaration, anchored at its start.  A call, an
# assignment to an existing object and a function declaration do not match: the
# declarator must be followed by `=`, `;`, `[`, `{` or `,`, never by `(`.
DECL_UNIT_RE = re.compile(
    r"^\s*(?:(?:const|static|constexpr|volatile|inline|mutable|extern|thread_local)\s+)*"
    r"(?:auto|bool|u8|u16|u32|u64|s32|s64|f32|f64|usz|std::\w+|[A-Za-z_]\w*(?:::\w+)*)"
    r"(?:\s*<[^;{}()]*>)?"
    r"(?:[*&]+\s*|\s+|const\s+|volatile\s+)"
    r"([A-Za-z_]\w*)\s*(?==|;|\[|\{|,)",
)

ASSIGN_RE = re.compile(
    r"(?:(?P<obj>[A-Za-z_]\w*)\s*(?:\.|->)\s*)?"
    r"(?P<name>[A-Za-z_]\w*)\s*(?:=(?!=)|<<=|>>=|[+\-*/%&|^]=|\+\+|--)")


def declared_locals(code: str) -> set[str]:
    names = set(DECL_RE.findall(code))
    for m in re.finditer(r"for\s*\(\s*(?:const\s+)?(?:auto|u32|u64|s32|s64|usz)\s+([A-Za-z_]\w*)", code):
        names.add(m.group(1))
    return names


def production_writes(code: str, allowed: frozenset[str] = frozenset()) -> list[str]:
    masked = mask_noncode(code)
    locals_ = declared_locals(masked)
    out: list[str] = []
    for m in ASSIGN_RE.finditer(masked):
        target = m.group("name")
        obj = m.group("obj")
        if obj is not None:
            if obj in locals_ or DIAG_WORD_RE.match(obj):
                continue
            if obj in ("this", "state", "info", "properties", "descriptor"):
                pass
        if target in locals_ or DIAG_WORD_RE.match(target) or target in allowed:
            continue
        if target not in out:
            out.append(target)
    return out


def is_diag_call(callee: str) -> bool:
    if DIAG_MACRO_NAME_RE.fullmatch(callee):
        return True
    parts = callee.split("::")
    if len(parts) > 1 and parts[0] in ("probe", "mtl"):
        return True
    # An environment read is a diagnostic switch (RE-5 puts every one of them
    # inside an excised range), so it is a diagnostic condition for RE-4.
    if parts[-1] in ("getenv", "getenv_s", "secure_getenv"):
        return True
    return bool(DIAG_WORD_RE.match(parts[-1]))


def control_condition(code: str) -> str | None:
    paren = code.find("(")
    if paren < 0:
        return None
    close = match_pair(code, paren)
    if close < 0:
        return None
    return code[paren + 1:close]


def condition_is_diagnostic(cond: str) -> bool:
    masked = mask_noncode(cond)
    if production_writes(cond):
        return False
    called = re.findall(r"([A-Za-z_]\w*(?:::[A-Za-z_]\w*)*)\s*\(", masked)
    if called:
        return all(is_diag_call(c) for c in called)
    idents = [i for i in identifiers(masked) if i not in KEYWORD_WORDS]
    return bool(idents) and all(DIAG_WORD_RE.match(i) for i in idents)


KEYWORD_WORDS = {
    "if", "else", "for", "while", "switch", "return", "const", "constexpr",
    "auto", "static", "true", "false", "nullptr", "and", "or", "not",
}


def is_diagnostic_expr(code: str) -> bool:
    stripped = mask_noncode(code).strip().rstrip(";").strip()
    m = DIAG_MACRO_NAME_RE.match(stripped)
    if not m:
        return False
    return stripped[m.end():].lstrip().startswith("(")


def validate_code_unit(unit: Unit) -> str | None:
    """Return a reason string when a statement/control unit is not provably
    diagnostic-only, else None.

    A marked standalone unit may read production state but may not write it.
    A control unit whose condition is diagnostic-only is an experiment: removing
    it restores production behaviour, so its body is removed with it."""
    if is_diagnostic_expr(unit.code):
        return None
    if unit.kind == "control":
        cond = control_condition(unit.code)
        if cond is not None and condition_is_diagnostic(cond):
            return None
    if unit.kind == "block":
        return None
    masked = mask_noncode(unit.code)
    if re.search(r"\b(return|break|continue|goto)\b", masked):
        return "control transfer inside diagnostic unit"

    # L232: a declaration is not an assignment, so `production_writes` cannot
    # see it.  A marked declaration of production state would leave every use
    # in place and break the release build, so it needs an explicit range (or
    # it is not diagnostic state and must be unmarked).  Declarations of
    # diagnostic state are allowed, and so are declarations inside a function
    # body, because their uses are excised with them.
    if unit.kind == "statement":
        declared = DECL_UNIT_RE.match(masked.strip())
        if declared:
            name = declared.group(1)
            if not DIAG_WORD_RE.match(name):
                return (f"declares non-diagnostic '{name}' outside a diagnostic "
                        "body; a declaration is not diagnostic state")

    writes = production_writes(unit.code)
    if writes:
        return f"writes non-diagnostic variable '{writes[0]}'"
    return None


def transform_source(path: str, text: str) -> Result:
    result = Result(text)
    reviews = result.reviews

    explicit = collect_explicit_ranges(text, path, reviews)
    guards = collect_guard_spans(text, path, reviews)
    markers = collect_marker_spans(text, path, explicit + guards, reviews)
    so_far = explicit + guards + markers
    macros = collect_macro_spans(text, path, so_far, reviews)
    so_far += macros
    includes = collect_include_spans(text, path)
    so_far += includes
    prose = collect_prose_marker_spans(text, path, so_far, reviews)

    spans = merge_spans(text, path, explicit + guards + markers + macros + includes + prose, reviews)
    result.spans = spans
    result.text = apply_spans(text, spans, path, result.edits)
    return result


CONTROL_FLOW_RE = re.compile(r"\b(?:return|break|continue|goto)\b")


def parse_range_options(tail: str) -> tuple[str | None, frozenset[str]]:
    """Parse the options after the tag on an EXCISE-BEGIN line."""
    control: str | None = None
    writes: frozenset[str] = frozenset()

    m = re.search(r"\bwrites\s*:\s*(\S+)", tail)
    if m:
        writes = frozenset(part.strip() for part in m.group(1).split(",") if part.strip())

    m = re.search(r"\ballow-control-flow\s*:\s*(.*?)(?:\s+writes\s*:|$)", tail)
    if m and m.group(1).strip():
        control = m.group(1).strip()

    return control, writes


def validate_explicit_range(code: str, control: str | None, tag: str,
                            writes: frozenset[str]) -> str | None:
    """X-1: an explicit range is raw text, not a parsed unit, so the unit
    contract has to be re-applied to it.  Control flow is allowed only with a
    reason that says what the range does; a production write is never allowed
    (the caller widens the range so the write stays outside)."""
    masked = mask_noncode(code)
    if control is None and CONTROL_FLOW_RE.search(masked):
        return "explicit range contains control flow; add 'allow-control-flow: <why>'"
    if control is not None and BOILERPLATE_REASON_RE.match(control):
        return "control-flow reason repeats the tag; say what the range does"
    allowed = EXCISE_WRITES.get(tag, frozenset()) | writes
    found = production_writes(code, allowed)
    if found:
        return f"explicit range writes non-diagnostic variable '{found[0]}'"
    return None


def collect_explicit_ranges(text: str, path: str,
                            reviews: list[Review]) -> list[Span]:
    lines = text.splitlines(True)
    offsets = line_offsets(text)
    stack: list[tuple[str, int, str | None, frozenset[str]]] = []
    spans: list[Span] = []
    for idx, line in enumerate(lines):
        m = re.match(r"\s*//\s*EXCISE-BEGIN\s+(\S+)(.*)$", line)
        if m:
            control, writes = parse_range_options(m.group(2))
            stack.append((m.group(1), idx, control, writes))
            continue
        m = re.match(r"\s*//\s*EXCISE-END\s+(\S+)", line)
        if m:
            if not stack or stack[-1][0] != m.group(1):
                raise RuntimeError(f"unbalanced EXCISE marker {m.group(1)} at {path}:{idx + 1}")
            tag, begin, control, writes = stack.pop()
            reason = validate_explicit_range(text[offsets[begin]:offsets[idx + 1]], control, tag, writes)
            if reason:
                reviews.append(Review(path, begin + 1, reason, line.strip()[:120]))
            spans.append((offsets[begin], offsets[idx + 1], f"explicit:{tag}"))
    if stack:
        raise RuntimeError(f"unclosed EXCISE range {stack[-1][0]} in {path}:{stack[-1][1] + 1}")
    return spans



# ------------------------------------------------------------------ CMake and docs


def transform_cmake(text: str, path: str) -> Result:
    result = Result(text)
    spans: list[tuple[int, int, str]] = []
    offsets = []
    pos = 0
    for line in text.splitlines(True):
        offsets.append(pos)
        pos += len(line)
    offsets.append(pos)
    deleted_names = tuple({Path(entry).name for entry in DELETE_FILES})
    for idx, line in enumerate(text.splitlines(True)):
        if any(name in line for name in DELETED_TEST_LINES) or any(name in line for name in deleted_names) or "RPCS3_SOURCE_DIR=${CMAKE_SOURCE_DIR}" in line:
            spans.append((offsets[idx], offsets[idx + 1], "cmake"))
    result.text = apply_spans(text, spans, path, result.edits)
    return result


# ------------------------------------------------------------------ lint


# RE-5/RE-9: a splice can leave the marker glued to the brace that preceded it.
JOINED_ARTIFACT_RE = re.compile(r"\{\s*//\s*TODO\(excise\)")
# RE-5: a release path reads its configuration, not the environment.
GETENV_RE = re.compile(r"\b(?:std::)?getenv\s*\(")
# RE-5: identifiers and file:line citations belong to the design docs.  The id
# pattern matches the shapes internal tags actually take (a dashed tag such as
# ST-3, or a known no-dash prefix such as SY14), not every letter-plus-digit
# token: public API and hardware names such as MTL4, F12, FS0, FP16, D24 and
# Apple10 are legitimate comment vocabulary and must not trip the gate.
INTERNAL_ID_RE = re.compile(
    r"\b(?:(?!(?:IEEE|UTF)-)[A-Z]{1,4}\d*-\d{1,4}(?!\d)|(?:SY|MR|TX|SF|WA)\d{1,3}|L\d{2}|N\d{1,2}|C\d{1,2}|F\d(?!\d))\b")
FILE_LINE_RE = re.compile(r"\b[A-Za-z_]\w*\.(?:cpp|h|hpp|mm|m|c):\d+")
DOCS_CITATION_RE = re.compile(r"docs/research|\b[A-Za-z_][\w-]*\.md\b")
# The Metal tree is authored here, so its comments may not name a source file
# at all, nor cite a design document by section.  Shared backend files keep
# the wider upstream vocabulary and are held only to the patterns above.
MTL_FILE_RE = re.compile(r"\b[A-Za-z_][\w-]*\.(?:cpp|h|hpp|mm)\b")
MTL_SECTION_RE = re.compile(r"§\d")


def lint_files(root: Path, files: list[str], texts: dict[str, str], deleted: set[str]) -> list[tuple[str, int, str, str]]:
    problems: list[tuple[str, int, str, str]] = []
    for rel in files:
        if rel in deleted:
            continue
        if rel.startswith("3rdparty/"):
            continue
        if not (rel.startswith("rpcs3/") or rel.startswith("docs/") or rel.startswith(".github/") or "/" not in rel):
            continue
        text = texts.get(rel)
        if text is None:
            p = root / rel
            if not p.exists():
                continue
            try:
                raw = p.read_bytes()
            except OSError:
                continue
            if b"\0" in raw:
                continue
            text = raw.decode("utf-8", "surrogateescape").replace("\r\n", "\n")
        for idx, line in enumerate(text.splitlines(), 1):
            for label, pattern in FORBIDDEN:
                if pattern.search(line):
                    problems.append((rel, idx, label, line.strip()[:160]))

            if JOINED_ARTIFACT_RE.search(line):
                problems.append((rel, idx, "joined excise artifact", line.strip()[:160]))

            if rel.startswith("rpcs3/Emu/RSX/MTL/") and GETENV_RE.search(line):
                problems.append((rel, idx, "getenv outside an excised range", line.strip()[:160]))
    return problems


def comment_spans(text: str) -> list[tuple[int, int]]:
    spans: list[tuple[int, int]] = []
    i = 0
    n = len(text)
    while i < n:
        if text.startswith("//", i):
            j = text.find("\n", i)
            j = n if j < 0 else j
            spans.append((i, j))
            i = j
        elif text.startswith("/*", i):
            j = text.find("*/", i + 2)
            j = n if j < 0 else j + 2
            spans.append((i, j))
            i = j
        elif text[i] in "\"'":
            i = skip_quoted(text, i)
        else:
            i += 1
    return spans


def prose_problems(transformed: dict[str, str], deleted: set[str]) -> list[tuple[str, int, str, str]]:
    """A comment must be self-contained: the release tree may not name internal
    design ids, cite a source line, or point at a design document; a reader of
    the public tree has none of them."""
    problems: list[tuple[str, int, str, str]] = []

    for rel, text in transformed.items():
        if rel in deleted or not rel.endswith(CODE_SUFFIXES) or not rel.startswith("rpcs3/Emu/RSX/"):
            continue

        patterns = [("internal id in comment", INTERNAL_ID_RE),
                    ("file:line citation in comment", FILE_LINE_RE),
                    ("docs/research citation", DOCS_CITATION_RE)]
        if rel.startswith("rpcs3/Emu/RSX/MTL/"):
            patterns += [("source file named in comment", MTL_FILE_RE),
                         ("design section citation in comment", MTL_SECTION_RE)]

        for start, end in comment_spans(text):
            comment = text[start:end]
            for label, pattern in patterns:
                if pattern.search(comment):
                    problems.append((rel, line_of(text, start), label, comment.strip()[:160]))
                    break

    return problems


# ------------------------------------------------------------------ orphans

# A declaration whose only remaining mention is the declaration itself was
# excised *around* rather than *with*: the unit that used it went, and the
# variable, function or parameter stayed.  That is the one leftover the token
# gate cannot see, because no forbidden word survived.  It is reported, never
# deleted: the initialiser may call production code, and a parameter's name is
# part of a signature that call sites already match.

KEYWORDS = frozenset("""
    alignas alignof asm auto bool break case catch char class const consteval
    constexpr continue decltype default delete do double else enum explicit export
    extern false float for friend goto if inline int long mutable namespace new
    noexcept nullptr operator or private protected public register return short
    signed sizeof static static_assert static_cast struct switch template this throw
    true try typedef typeid typename union unsigned using virtual void volatile while
    xor RSX_ENABLE_METAL4 MTL4 MTL NULL
""".split())


# A surviving occurrence only counts when it can be a declaration of the name.
# System headers are not in the tree, so a call into AppKit/Foundation (whose
# declaration lives in a framework header) would otherwise look like a
# declaration whose user went away.
# Names that are too generic to attribute across files.  Each is a local or a
# struct field inside an inline unit of the listed header, and the surviving
# occurrence is a different declaration in another file.  The key includes the
# file so a real broken use of the same name elsewhere is still reported.
IDENTIFIER_GATE_EXEMPT = {
    ("rpcs3/Emu/RSX/Core/RSXProducerLedger.h", "arm"),
    ("rpcs3/Emu/RSX/MTL/MTLCommandRecorder.h", "pipeline_key"),
    ("rpcs3/Emu/RSX/MTL/MTLConstants.h", "pipeline_key"),
}

NON_DECLARATION_PREV = frozenset("""
    return if else while for do switch case throw new delete sizeof alignof
    typeid co_await co_return co_yield goto
""".split())


def looks_like_declaration(code: str, name: str) -> bool:
    for match in re.finditer(rf"\b{re.escape(name)}\b", code):
        after = code[match.end():].lstrip()
        if not after or after[0] not in "=;{[(,":
            continue
        before = code[:match.start()].rstrip()
        if before.endswith((".", "->", "::")):
            continue
        prev = re.search(r"([A-Za-z_]\w*)\s*[*&\s]*$", before)
        if prev and prev.group(1) in NON_DECLARATION_PREV:
            continue
        return True
    return False


def orphan_candidates(original: str, transformed: str) -> dict[str, int]:
    """Identifiers used by a removed line that survive exactly once."""
    # Compare with trailing whitespace ignored: the scrubber strips it from
    # whitespace-only lines, and a vendor header that ends its lines with spaces
    # must not look like an excised unit (C-32/R-1 detection).
    removed = collections.Counter(line.rstrip() for line in original.splitlines())
    for line in transformed.splitlines():
        removed[line.rstrip()] -= 1
    excised = "".join(f"{line}\n" for line, count in removed.items() if count > 0)
    if not excised.strip():
        return {}

    live = collections.Counter(identifiers(mask_noncode(transformed)))
    names = {name for name in identifiers(mask_noncode(excised))
             if name and name not in KEYWORDS and not name.isupper() and live.get(name) == 1}
    if not names:
        return {}

    located: dict[str, int] = {}
    for number, line in enumerate(transformed.splitlines(), 1):
        if not names - located.keys():
            break
        code = mask_noncode(line)
        for name in names - located.keys():
            if looks_like_declaration(code, name):
                located[name] = number
    return located


def find_orphans(original: dict[str, str], transformed: dict[str, str],
                 deleted: set[str]) -> list[tuple[str, int, str, str]]:
    """Orphans that are dead in the whole tree, not just in their own file.

    ``original`` is the tree before excision, ``transformed`` the tree after.  A
    name is only reported when exactly one occurrence is left anywhere, so a
    declaration in a header plus a surviving use elsewhere is never a hit.
    """
    global_counts: collections.Counter[str] = collections.Counter()
    for rel, text in transformed.items():
        if rel not in deleted:
            global_counts.update(identifiers(mask_noncode(text)))

    orphans: list[tuple[str, int, str, str]] = []
    for rel, before in original.items():
        if rel in deleted or rel not in transformed:
            continue
        lines = transformed[rel].splitlines()
        for name, number in orphan_candidates(before, transformed[rel]).items():
            if global_counts.get(name, 0) != 1:
                continue
            preview = lines[number - 1].strip()[:160] if 0 < number <= len(lines) else ""
            orphans.append((rel, number, f"orphaned after excision ({name})", preview))
    return orphans


# ------------------------------------------------- declaration gate (RE-2)

# The mirror image of an orphan: a name **declared** inside an excised unit and
# **used** by surviving code.  The token gate cannot see it because the use is
# production code, and the orphan gate cannot see it because the surviving
# occurrence is a read, not a declaration.  R-1 was exactly this: three members
# declared inside `fault-witness-wait-target` were read by `commit_slot`.


def excised_units(original: str, transformed: str) -> list[str]:
    """The contiguous runs of lines an excision removed.

    A line-multiset diff loses adjacency, and a type on the last line of one
    removed run then appears to declare the first word of another.  Running the
    declaration regex per contiguous run keeps the context that made the line a
    declaration in the first place.
    """
    before = original.splitlines()
    after = transformed.splitlines()
    matcher = difflib.SequenceMatcher(None, before, after, autojunk=False)
    units: list[str] = []

    for tag, i1, i2, _j1, _j2 in matcher.get_opcodes():
        if tag in ("delete", "replace") and i2 > i1:
            units.append("\n".join(before[i1:i2]))

    return units


def declared_names(code: str) -> set[str]:
    """Names an excised unit declares.

    A call at the start of a line is not a declaration: ``EXPECT_EQ(...)`` after
    an ``#if`` line used to read as a declaration of ``EXPECT_EQ``, because the
    type pattern matched across the newline.  Matching per line and rejecting a
    statement that begins with the name and an open parenthesis removes that
    false positive without weakening the declaration shape.
    """
    masked = mask_noncode(code)
    names: set[str] = set()

    for line in masked.splitlines():
        for match in DECL_RE.finditer(line):
            name = match.group(1)
            head = line.lstrip()

            if re.match(rf"{re.escape(name)}\s*\(", head):
                continue

            names.add(name)

    names.update(re.findall(r"#\s*define\s+([A-Za-z_]\w*)", masked))
    return names


def find_declaration_orphans(original: dict[str, str], transformed: dict[str, str],
                             deleted: set[str]) -> list[tuple[str, int, str, str]]:
    """Names declared by an excised unit that surviving code still reads.

    A name is exempt when a surviving declaration of it exists anywhere in the
    tree: that is the normal shared-header case, not a broken excision.

    A use is attributed to the file that held the declaration, because a local
    variable name is not shared with another translation unit.  Only a header's
    declaration can be read from a different file, so the global use count is
    consulted for headers alone.  Without that scope, any common local name
    (`was`, `hit`, `draw`) that also appears elsewhere in the tree reads as a
    broken use.
    """
    live_by_file: dict[str, collections.Counter[str]] = {}
    live_all: collections.Counter[str] = collections.Counter()

    for rel, text in transformed.items():
        if rel in deleted or not rel.endswith(CODE_SUFFIXES):
            continue
        counted = collections.Counter(identifiers(mask_noncode(text)))
        live_by_file[rel] = counted
        live_all.update(counted)

    declared: dict[str, set[str]] = {}
    for rel, before in original.items():
        if rel in deleted or rel not in transformed:
            continue
        for unit in excised_units(before, transformed[rel]):
            for name in declared_names(unit):
                if name in KEYWORDS:
                    continue
                # A local in an inline function of a header, or a field of a
                # header struct, shares a name with unrelated code elsewhere; it
                # is not a shared declaration (RE-2).
                if (rel, name) in IDENTIFIER_GATE_EXEMPT:
                    continue
                declared.setdefault(name, set()).add(rel)

    if not declared:
        return []

    still_declared: set[str] = set()
    for rel, text in transformed.items():
        if rel in deleted:
            continue
        still_declared |= declared_names(text)

    found: list[tuple[str, int, str, str]] = []
    for name, files in sorted(declared.items()):
        if name in still_declared:
            continue

        if any(live_by_file.get(rel, collections.Counter()).get(name) for rel in files):
            pass
        elif any(rel.endswith((".h", ".hpp")) for rel in files) and live_all.get(name):
            pass
        else:
            continue

        # Report the use where it can be seen first: the same file, then any
        # surviving file for a header declaration.
        report_rel = ""
        number = 0
        candidates = sorted(files) + sorted(rel for rel in transformed
                                             if rel not in deleted and rel not in files
                                             and rel.endswith(CODE_SUFFIXES))
        for rel in candidates:
            if rel in deleted or rel not in transformed:
                continue
            for idx, line in enumerate(transformed[rel].splitlines(), 1):
                if re.search(rf"\b{re.escape(name)}\b", line):
                    report_rel = rel
                    number = idx
                    break
            if report_rel:
                break

        found.append((report_rel or next(iter(files)), number,
                      f"excised declaration still used ({name})", name))
    return found


# --------------------------------------------------------- empty bodies

# An excision that removed every statement of an `if` body leaves the branch
# behind with nothing to do.  That is not a compile error (`if (cond) { }` is
# legal, and the condition may hold a call that must still run), so it is
# reported: the author removes the branch or restructures it so the surviving
# call is not hidden inside an empty test.
EMPTY_BODY_RE = re.compile(r"\b(?:if|for|while|else)\b[^{};]*\{\s*\}")


def empty_control_bodies(text: str) -> list[tuple[int, str]]:
    masked = mask_noncode(text)
    lines = text.splitlines()
    found: list[tuple[int, str]] = []

    for match in EMPTY_BODY_RE.finditer(masked):
        number = masked.count("\n", 0, match.start()) + 1
        preview = lines[number - 1].strip()[:160] if number <= len(lines) else ""
        found.append((number, preview))

    return found


def find_empty_bodies(original: dict[str, str], transformed: dict[str, str],
                      deleted: set[str]) -> list[tuple[str, int, str, str]]:
    """An empty control body the excision created, per file."""
    leftovers: list[tuple[str, int, str, str]] = []

    for rel, text in transformed.items():
        if rel in deleted or rel not in original:
            continue

        # The branch line is the key; a file that keeps an empty `if` it always
        # had must not report it, and counting by key keeps the order stable.
        before = collections.Counter(" ".join(preview.split())
                                     for _, preview in empty_control_bodies(original[rel]))
        seen: collections.Counter[str] = collections.Counter()

        for number, preview in empty_control_bodies(text):
            key = " ".join(preview.split())
            seen[key] += 1

            if seen[key] > before.get(key, 0):
                leftovers.append((rel, number, "empty control body after excision", preview))

    return leftovers


# ------------------------------------------------------------------ driver


def should_delete(rel: str) -> bool:
    if rel in DELETE_FILES:
        return True
    return any(rel.startswith(prefix) for prefix in DELETE_PREFIXES)


def normalise_scrubbed_text(text: str) -> str:
    """Strip the whitespace an excised span leaves behind.

    Removing a statement or a comment can leave the indentation of the line it
    occupied, here a whitespace-only line, there a trailing space on a brace,
    and a blank line at the end of the file.  That residue is the scrubber's
    artefact, not the source's, and `git diff --check` (the release gate)
    rejects it.  Trailing whitespace is never significant in the C++ and CMake
    files the scrubber rewrites.
    """
    body = "\n".join(line.rstrip() for line in text.splitlines())
    return body.rstrip("\n") + "\n" if body else ""


def build_plan(root: Path) -> tuple[dict[str, str], dict[str, str], set[str], list[Edit], list[Review]]:
    files = tracked_files(root)
    original: dict[str, str] = {}
    for rel in files:
        p = root / rel
        if not p.exists():
            continue
        try:
            raw = p.read_bytes()
        except OSError:
            continue
        if b"\0" in raw:
            continue
        original[rel] = raw.decode("utf-8", "surrogateescape").replace("\r\n", "\n").replace("\r", "\n")

    transformed: dict[str, str] = dict(original)
    deleted: set[str] = set()
    edits: list[Edit] = []
    reviews: list[Review] = []

    for rel in files:
        if should_delete(rel):
            deleted.add(rel)
            continue
        if rel not in original:
            continue
        if rel == "rpcs3/CMakeLists.txt" or rel.endswith("CMakeLists.txt"):
            r = transform_cmake(original[rel], rel)
        elif rel.endswith(SOURCE_SUFFIXES) or rel.endswith(".inc"):
            r = transform_source(rel, original[rel])
        else:
            continue
        transformed[rel] = normalise_scrubbed_text(r.text)
        edits.extend(r.edits)
        reviews.extend(r.reviews)

    return original, transformed, deleted, edits, reviews


def print_summary(edit_count: int, deleted: set[str], reviews: list[Review], problems,
                  orphans: list[tuple[str, int, str, str]] | None = None,
                  dead: list[tuple[str, int, str, str]] | None = None,
                  broken: list[tuple[str, int, str, str]] | None = None,
                  max_lines: int = 40) -> None:
    print(f"files deleted:  {len(deleted)}")
    print(f"units excised:  {edit_count}")
    print(f"needs review:   {len(reviews)}")
    print(f"residuals:      {len(problems)}")
    print(f"orphans:        {len(orphans or [])}")
    print(f"empty bodies:   {len(dead or [])}")
    print(f"broken uses:    {len(broken or [])}")
    if reviews:
        print("\nNEEDS REVIEW (not removed; add a marker/range or fix the code):")
        for r in reviews[:max_lines]:
            print(f"  {r.path}:{r.line}: {r.reason}: {r.preview}")
        if len(reviews) > max_lines:
            print(f"  ... {len(reviews) - max_lines} more")
    if problems:
        print("\nRESIDUALS (release gate would fail):")
        for path, line, label, preview in problems[:max_lines]:
            print(f"  {path}:{line}: {label}: {preview}")
        if len(problems) > max_lines:
            print(f"  ... {len(problems) - max_lines} more")
    if orphans:
        print("\nORPHANS (a declaration whose only use was excised; mark it, or give a")
        print("parameter [[maybe_unused]], so the release build does not warn):")
        for path, line, label, preview in orphans[:max_lines]:
            print(f"  {path}:{line}: {label}: {preview}")
        if len(orphans) > max_lines:
            print(f"  ... {len(orphans) - max_lines} more")
    if dead:
        print("\nEMPTY BODIES (a branch the excision emptied; remove it, or keep the")
        print("surviving call outside an empty test):")
        for path, line, label, preview in dead[:max_lines]:
            print(f"  {path}:{line}: {label}: {preview}")
        if len(dead) > max_lines:
            print(f"  ... {len(dead) - max_lines} more")
    if broken:
        print("\nBROKEN USES (a name declared by an excised unit is still read by")
        print("surviving code; move the use into the range or default the state):")
        for path, line, label, preview in broken[:max_lines]:
            print(f"  {path}:{line}: {label}: {preview}")
        if len(broken) > max_lines:
            print(f"  ... {len(broken) - max_lines} more")


def size_report(transformed: dict[str, str], deleted: set[str]):
    """RE-8: files and functions past the size budget, as a warning.

    The Metal backend is the subject; a generated protobuf or a third-party
    header is not this branch's code to split.
    """
    large_files: list[tuple[int, str]] = []
    large_functions: list[tuple[int, str, str]] = []
    signature = re.compile(
        r"(?m)^[\t ]*(?:[A-Za-z_~][\w:<>,*&\[\]\s]*[\s*&])?([A-Za-z_~]\w*)\s*\([^;{}]*\)\s*(?:const\s*)?\n?\s*\{")

    for rel, body in transformed.items():
        if rel in deleted or not rel.startswith("rpcs3/Emu/RSX/MTL/"):
            continue

        lines = body.count("\n") + 1
        if lines > 2000:
            large_files.append((lines, rel))

        masked = mask_noncode(body)
        for match in signature.finditer(masked):
            name = match.group(1)
            if name in KEYWORDS:
                continue
            brace = masked.find("{", match.start(), match.end())
            if brace < 0:
                continue
            close = match_pair(masked, brace)
            if close < 0:
                continue
            length = masked.count("\n", brace, close) + 1
            if length > 200:
                large_functions.append((length, rel, name))

    return sorted(large_files, reverse=True)[:20], sorted(set(large_functions), reverse=True)[:20]


def shared_code_report(original: dict[str, str], transformed: dict[str, str], deleted: set[str]):
    """RE-8: the non-Metal files the release commit modifies or removes (H-5)."""
    def shared(rel: str) -> bool:
        return not rel.startswith(("rpcs3/Emu/RSX/MTL/", "docs/")) and (
            rel.endswith(CODE_SUFFIXES) or rel.endswith("CMakeLists.txt")
        )

    touched: set[str] = set()
    for rel in deleted:
        if shared(rel):
            touched.add(rel)
    for rel, body in transformed.items():
        if rel in deleted or not shared(rel):
            continue
        if original.get(rel) != body:
            touched.add(rel)

    report = []
    for rel in sorted(touched):
        body = original.get(rel, "")
        report.append((rel, body.count("\n") + (1 if body else 0), "deleted" if rel in deleted else "modified"))
    return report


def cmd_check(root: Path, json_out: str | None, allow_orphans: bool = False, prose: bool = True) -> int:
    original, transformed, deleted, edits, reviews = build_plan(root)
    problems = lint_files(root, tracked_files(root), transformed, deleted)
    orphans = find_orphans(original, transformed, deleted)
    dead = find_empty_bodies(original, transformed, deleted)
    broken = find_declaration_orphans(original, transformed, deleted)
    setts = dead_settings(transformed, deleted)
    prose_hits = prose_problems(transformed, deleted) if prose else []
    print_summary(len(edits), deleted, reviews, problems, orphans, dead, broken)
    print(f"dead settings:  {len(setts)}")
    if prose:
        print(f"prose:          {len(prose_hits)}")
        for path, line, label, preview in prose_hits[:40]:
            print(f"  {path}:{line}: {label}: {preview}")
    for path, line, label, preview in setts[:20]:
        print(f"  {path}:{line}: {label}")

    units_by_file = collections.Counter(edit.path for edit in edits)
    large_files, large_functions = size_report(transformed, deleted)
    if large_files or large_functions:
        print("\nsize report (warning):")
        for lines, rel in large_files:
            print(f"  {rel}: {lines} lines")
        for lines, rel, name in large_functions:
            print(f"  {rel}: {name} is {lines} lines")

    shared = shared_code_report(original, transformed, deleted)
    if shared:
        print("\nshared code report (warning):")
        for rel, lines, kind in shared:
            print(f"  {rel}: {lines} lines ({kind})")

    if json_out:
        payload = {
            "root": str(root),
            "deleted": sorted(deleted),
            "edits": [e.__dict__ for e in edits],
            "units_by_file": dict(sorted(units_by_file.items())),
            "shared_code": [{"path": p, "lines": n, "kind": k} for p, n, k in shared],
            "dead_settings": [p for p in setts],
            "reviews": [r.__dict__ for r in reviews],
            "residuals": [
                {"path": p, "line": l, "label": lab, "preview": s} for p, l, lab, s in problems
            ],
            "orphans": [
                {"path": p, "line": l, "label": lab, "preview": s} for p, l, lab, s in orphans
            ],
            "empty_bodies": [
                {"path": p, "line": l, "label": lab, "preview": s} for p, l, lab, s in dead
            ],
            "broken_uses": [
                {"path": p, "line": l, "label": lab, "preview": s} for p, l, lab, s in broken
            ],
        }
        Path(json_out).write_text(json.dumps(payload, indent=2))
        print(f"\nmanifest: {json_out}")
    leftovers = orphans or dead
    return 1 if (reviews or problems or broken or setts or prose_hits or
                 (leftovers and not allow_orphans)) else 0


def cmd_apply(root: Path, force: bool, json_out: str | None, allow_orphans: bool = False) -> int:
    if not force:
        dirty = git(root, "status", "--porcelain", "--untracked-files=no").decode().strip()
        if dirty:
            print("error: tracked tree is dirty; commit/stash first or pass --force", file=sys.stderr)
            return 2

    original, transformed, deleted, edits, reviews = build_plan(root)
    problems = lint_files(root, tracked_files(root), transformed, deleted)
    orphans = find_orphans(original, transformed, deleted)
    dead = find_empty_bodies(original, transformed, deleted)
    broken = find_declaration_orphans(original, transformed, deleted)
    setts = dead_settings(transformed, deleted)
    leftovers = orphans or dead
    if reviews or problems or broken or setts or (leftovers and not allow_orphans):
        print_summary(len(edits), deleted, reviews, problems, orphans, dead, broken)
        if setts:
            for path, line, label, _preview in setts[:40]:
                print(f"  {path}:{line}: {label}", file=sys.stderr)
        if reviews or problems:
            print("\nrefusing to apply: resolve NEEDS REVIEW and RESIDUALS first", file=sys.stderr)
        elif broken:
            print("\nrefusing to apply: an excised declaration is still used by surviving\n"
                  "code, so the scrubbed tree would not compile", file=sys.stderr)
        elif setts:
            print("\nrefusing to apply: a setting would ship with no reader", file=sys.stderr)
        else:
            print("\nrefusing to apply: fix the orphaned declarations and the emptied\n"
                  "branches (or pass --allow-orphans if every listed line is reviewed)",
                  file=sys.stderr)
        return 1

    # Preserve line endings per file.
    for rel, text in transformed.items():
        p = root / rel
        if not p.exists():
            continue
        _, crlf = read_text(p)
        old, _ = read_text(p)
        if old == text:
            continue
        write_text(p, text, crlf)

    for rel in sorted(deleted):
        p = root / rel
        if p.exists():
            p.unlink()

    # Remove empty dev-doc directories, but never touch untracked files.
    for prefix in DELETE_PREFIXES:
        d = root / prefix.rstrip("/")
        if d.exists():
            for sub in sorted(d.rglob("*"), reverse=True):
                if sub.is_dir():
                    try:
                        sub.rmdir()
                    except OSError:
                        pass
            try:
                d.rmdir()
            except OSError:
                pass

    print_summary(len(edits), deleted, reviews, problems, orphans, dead, broken)
    if json_out:
        payload = {
            "root": str(root),
            "deleted": sorted(deleted),
            "edits": [e.__dict__ for e in edits],
            "units_by_file": dict(sorted(collections.Counter(e.path for e in edits).items())),
            "reviews": [],
            "residuals": [],
            "orphans": [
                {"path": p, "line": l, "label": lab, "preview": s} for p, l, lab, s in orphans
            ],
            "empty_bodies": [
                {"path": p, "line": l, "label": lab, "preview": s} for p, l, lab, s in dead
            ],
            "broken_uses": [],
        }
        Path(json_out).write_text(json.dumps(payload, indent=2))
        print(f"manifest: {json_out}")
    print("\napplied.  review `git diff`, then build and run the tests.")
    return 0


def cmd_verify(root: Path, build_cmd: str | None, compile_commands: str | None = None) -> int:
    files = tracked_files(root)
    deleted = {rel for rel in files if should_delete(rel)}
    problems = lint_files(root, files, {}, set())
    missing = [rel for rel in DELETE_FILES if (root / rel).exists() and rel not in deleted]
    bad = 0
    if problems:
        print(f"residuals: {len(problems)}")
        for path, line, label, preview in problems[:80]:
            print(f"  {path}:{line}: {label}: {preview}")
        bad = 1
    else:
        print("residuals: 0")
    if missing:
        print(f"deletion list not honoured: {missing}")
        bad = 1
    leftover_docs = [rel for rel in files
                     if rel.startswith("docs/research/") and (root / rel).exists()]
    if leftover_docs:
        print(f"docs/research/ still contains tracked files: {leftover_docs[:5]}")
        bad = 1
    for rel in DELETED_TEST_LINES:
        if list((root / "rpcs3/tests").glob(rel)):
            print(f"deleted test still present: {rel}")
            bad = 1
    # A commit scoped to comments carries no code deletion.  When HEAD claims
    # that scope, any masked code line it removed fails the gate.
    for rel, line in comment_scope_violations(root):
        print(f"comment-scoped commit deleted code: {rel}: {line[:120]}")
        bad = 1
    # The tree carries CRLF files (unself.h, the GLSL snippets); for those, a CR
    # before the LF is the line ending, not trailing whitespace.  Real trailing
    # spaces are still reported.
    check = subprocess.run(["git", "-C", str(root), "-c", "core.whitespace=cr-at-eol",
                            "diff", "--check"], capture_output=True, text=True)
    if check.returncode:
        print(check.stdout or check.stderr)
        bad = 1
    # RE-6: a release cache entry may not carry the development flavour.  The
    # dev define is excised, so any surviving "-dev" in a name is a key that
    # would let a dev build and a release build share an archive.
    for rel in files:
        if rel in deleted or not rel.endswith(CODE_SUFFIXES):
            continue
        p = root / rel
        if not p.is_file():
            continue
        for idx, line in enumerate(read_text(p)[0].splitlines(), 1):
            if '"-dev"' in line:
                print(f"development cache flavour survives: {rel}:{idx}: {line.strip()[:120]}")
                bad = 1

    # Line endings: a file that is CRLF at HEAD must stay CRLF in the scrubbed
    # tree.  The write path preserves endings per file; this gate proves it on
    # the real tree, so a whole-file LF rewrite cannot slip into a release cut
    # (which would make every later upstream merge conflict on every line).
    changed = subprocess.run(
        ["git", "-C", str(root), "diff", "--name-only", "-z", "HEAD"],
        capture_output=True)
    changed_rels: list[str] = []
    if changed.returncode == 0:
        changed_rels = [rel for rel in changed.stdout.decode("utf-8", "surrogateescape").split("\0") if rel]
        for rel in changed_rels:
            p = root / rel
            if not p.is_file():
                continue
            head_blob = subprocess.run(
                ["git", "-C", str(root), "show", f"HEAD:{rel}"], capture_output=True)
            if head_blob.returncode == 0 and b"\r\n" in head_blob.stdout and \
                    b"\r\n" not in p.read_bytes():
                print(f"line endings rewritten (CRLF at HEAD, LF now): {rel}")
                bad = 1

    # RE-6: the preset has to resolve the diagnostic macros to zero.  The
    # umbrella header is deleted, so what remains is the option itself.
    cmake = (root / "CMakeLists.txt")
    if cmake.is_file():
        text = read_text(cmake)[0]
        if "option(RPCS3_METAL_DEV" not in text:
            print("release preset: CMakeLists.txt has no RPCS3_METAL_DEV option")
            bad = 1
        elif not re.search(r"option\(RPCS3_METAL_DIAGNOSTICS[^\n]*RPCS3_METAL_DEV", text):
            print("release preset: RPCS3_METAL_DIAGNOSTICS does not default from RPCS3_METAL_DEV")
            bad = 1

    if build_cmd:
        print(f"build: {build_cmd}")
        rc = subprocess.run(build_cmd, shell=True, cwd=root).returncode
        if rc:
            print(f"build failed: {rc}")
            bad = 1

    # The syntax gate: every Metal unit of this tree must still compile with
    # the diagnostic macros off, using the dev build's commands.  CI passes
    # the dev tree's compile_commands.json here so a scrubbed tree that does
    # not compile fails before any release cut can use it.  The shared files
    # this tree changed are gated too: units directly, and a superset of the
    # units that can include a changed header.
    if compile_commands:
        extra_units = {rel for rel in changed_rels if rel.endswith((".cpp", ".mm"))}
        if any(rel.endswith((".h", ".hpp", ".hxx")) for rel in changed_rels):
            extra_units |= {
                rel for rel in files
                if rel.startswith(("rpcs3/Emu/RSX/", "rpcs3/Emu/Cell/", "Utilities/", "rpcs3/util/"))
                and rel.endswith((".cpp", ".mm"))
            }
        if compile_gate(root, compile_commands, extra_units):
            print("compile gate failed (see above)")
            bad = 1

    return bad


# ------------------------------------------------------------------ self-test


def selftest() -> int:
    failures = 0

    def check(name: str, got: str, want: str) -> None:
        nonlocal failures
        if got != want:
            failures += 1
            print(f"FAIL {name}\n--- got ---\n{got!r}\n--- want ---\n{want!r}")

    src = """int a;
// TODO(excise): level 1; a statement
MTL_NOTE(1, "x %s", q);
int b;
"""
    r = transform_source("t.cpp", src)
    check("marker macro", r.text, "int a;\nint b;\n")

    # A comment-scoped change deletes no code; a deleted function body is
    # caught even when the comments around it are rewritten too.
    check("comment rewrite keeps code",
          str(masked_code_deletions("int a; // old\nint b;\n", "int a; // new\nint b;\n")), "[]")
    check("deleted body is a code deletion",
          str(masked_code_deletions("int a;\nvoid f() { g(); }\nint b;\n", "int a;\nint b;\n")),
          "['void f() { g(); }']")

    src = """// TODO(excise): level 1; multi-line call
MTL_PERF_SCOPE(1,
    "name(" /* ) */,
    value);
int b;
"""
    r = transform_source("t.cpp", src)
    check("nested macro", r.text, "int b;\n")

    src = """// TODO(excise): level 1; if chain
if (probe::variant("poison"))
{
    diagnostic_fill = 1;
}
else if (probe::at_least(2))
{
    log();
}
int b;
"""
    r = transform_source("t.cpp", src)
    check("if chain", r.text, "int b;\n")

    src = """// TODO(excise): level 1; a diagnostic experiment may change production state
if (diagnostic_force_lod0())
{
    state.min_lod = 0.0f;
}
int b;
"""
    r = transform_source("t.cpp", src)
    check("experiment", r.text, "int b;\n")

    src = """// TODO(excise): level 1; must not eat production state
if (ready)
{
    fill = 1;
}
int b;
"""
    r = transform_source("t.cpp", src)
    check("production write kept", r.text, src.split("\n", 1)[1])
    check("production write reviewed", str(len(r.reviews)), "1")

    src = """// TODO(excise): level 1; a definition with a production name
void attach_layer(int x)
{
    diagnostic_note(x);
}
int b;
"""
    r = transform_source("t.cpp", src)
    check("production definition kept", r.text, src.split("\n", 1)[1])
    check("production definition reviewed", str(len(r.reviews)), "1")

    src = """// TODO(excise): level 1; function
void diagnostic_dump(int x)
{
    if (x) { MTL_NOTE(1, "x"); }
}
int b;
"""
    r = transform_source("t.cpp", src)
    check("function", r.text, "int b;\n")

    src = """#if MTL_DEBUG_LOGS
MTL_NOTE(1, "x");
#else
rsx_log.notice("prod");
#endif
int b;
"""
    r = transform_source("t.cpp", src)
    check("guard else", r.text, "rsx_log.notice(\"prod\");\nint b;\n")

    src = """const char* s = "MTL_NOTE(1, \\"not a call\\")";
// MTL_NOTE(1, "comment");
int b;
"""
    r = transform_source("t.cpp", src)
    check("strings/comments", r.text, src)

    src = """// EXCISE-BEGIN probe
a();
b();
// EXCISE-END probe
int b;
"""
    r = transform_source("t.cpp", src)
    check("explicit range", r.text, "int b;\n")

    # X-1: control flow in an explicit range needs the documented escape.
    src = """// EXCISE-BEGIN probe
if (diagnostic_force())
    return false;
// EXCISE-END probe
int b;
"""
    r = transform_source("t.cpp", src)
    check("explicit control flow reviewed", str(len(r.reviews)), "1")

    src = """// EXCISE-BEGIN probe allow-control-flow: restores production
if (diagnostic_force())
    return false;
// EXCISE-END probe
int b;
"""
    r = transform_source("t.cpp", src)
    check("explicit control flow allowed", str(len(r.reviews)), "0")

    # A production write is not made safe by the control-flow escape.
    src = """// EXCISE-BEGIN probe allow-control-flow: diagnostic branch
if (diagnostic_force())
    state.min_lod = 0.0f;
// EXCISE-END probe
int b;
"""
    r = transform_source("t.cpp", src)
    check("explicit production write reviewed", str(len(r.reviews)), "1")

    # Orphans: a declaration that survives with its last use excised.
    check(
        "orphan found",
        repr(orphan_candidates(
            'static int diag_count = 0;\nMTL_NOTE(1, "%d", diag_count);\nint b;\n',
            'static int diag_count = 0;\nint b;\n',
        )),
        "{'diag_count': 1}",
    )
    # A name that the excision removed entirely is not an orphan.
    check(
        "orphan gone",
        repr(orphan_candidates(
            'int b;\nMTL_NOTE(1, "x", gone_value);\n',
            'int b;\n',
        )),
        "{}",
    )
    # A name used more than once is not orphaned either.
    check(
        "orphan still used",
        repr(orphan_candidates(
            'int n = 0;\nMTL_NOTE(1, "%d", n);\nreturn n;\n',
            'int n = 0;\nreturn n;\n',
        )),
        "{}",
    )
    # An excision that removes a branch's whole body leaves an empty test.
    check("empty body found",
          repr(empty_control_bodies("if (x)\n{\n}\nint b = {};\n")),
          "[(1, 'if (x)')]")
    check("empty body not created",
          repr(empty_control_bodies("if (x)\n{\n    a();\n}\nint b = {};\n")),
          "[]")

    # L232: a marked declaration of production state is a production change,
    # even though it assigns nothing at the point it is removed.
    src = """// TODO(excise): level 1; the A/B switch
bool m_upstream_semantics = false;
int b;
"""
    r = transform_source("t.cpp", src)
    check("production declaration kept", r.text, "bool m_upstream_semantics = false;\nint b;\n")
    check("production declaration reviewed", str(len(r.reviews)), "1")

    # A declaration inside a marked diagnostic unit goes with the unit.
    src = """// TODO(excise): level 1; only this statement
const u32 diagnostic_count = probe::count();
int b;
"""
    r = transform_source("t.cpp", src)
    check("diagnostic declaration", r.text, "int b;\n")

    # A surviving use of an externally declared symbol is not an orphan.
    check(
        "orphan external",
        repr(orphan_candidates(
            'bool visible(NSView* v) { return !v.hiddenOrHasHiddenAncestor; }\n'
            'MTL_NOTE(1, "%d", v.hiddenOrHasHiddenAncestor);\n',
            'bool visible(NSView* v) { return !v.hiddenOrHasHiddenAncestor; }\n',
        )),
        "{}",
    )

    # CRLF files keep CRLF through a read/modify/write round trip: upstream
    # stores several shared files with CRLF endings, and rewriting them as LF
    # turns every later merge and PR into whole-file churn.
    with tempfile.TemporaryDirectory() as td:
        fixture = Path(td) / "crlf.cpp"
        fixture.write_bytes(b"int a;\r\nint b;\r\n")
        text, crlf = read_text(fixture)
        check("crlf detected", str(crlf), "True")
        write_text(fixture, text.replace("int b;", "int c;"), crlf)
        check("crlf preserved", repr(fixture.read_bytes()), repr(b"int a;\r\nint c;\r\n"))

        fixture.write_bytes(b"int a;\nint b;\n")
        text, crlf = read_text(fixture)
        write_text(fixture, text.replace("int b;", "int c;"), crlf)
        check("lf preserved", repr(fixture.read_bytes()), repr(b"int a;\nint c;\n"))

    if failures:
        print(f"{failures} self-test failure(s)")
        return 1
    print("selftest: ok")
    return 0


# ------------------------------------------------------------------ main


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("command", nargs="?", default="check",
                    choices=("check", "apply", "verify", "parity", "release", "selftest"))
    ap.add_argument("--root", default=".")
    ap.add_argument("--json", default=None)
    ap.add_argument("--force", action="store_true")
    ap.add_argument("--allow-orphans", action="store_true",
                    help="do not fail on reported orphans (review the list first)")
    ap.add_argument("--build-cmd", default=None)
    ap.add_argument("--compile-commands", default=None,
                    help="compile_commands.json from the dev build, for the syntax gate")
    ap.add_argument("--previous", default="origin/release/metal4",
                    help="the release ref the new commit descends from (default: origin/release/metal4)")
    ap.add_argument("--push", action="store_true", help="push the release commit (fast-forward only)")
    ap.add_argument("--prose", action="store_true", default=True,
                    help="reject internal ids and source citations in comments (default; kept for compatibility)")
    ap.add_argument("--no-prose", dest="prose", action="store_false",
                    help="skip the comment-prose gate")
    args = ap.parse_args()

    if args.command == "selftest":
        return selftest()

    root = Path(args.root).resolve()
    if not (root / "rpcs3").exists():
        print(f"error: {root} does not look like an rpcs3 checkout", file=sys.stderr)
        return 2

    if args.command == "check":
        return cmd_check(root, args.json, args.allow_orphans, args.prose)
    if args.command == "apply":
        return cmd_apply(root, args.force, args.json, args.allow_orphans)
    if args.command == "parity":
        return cmd_parity(root)
    if args.command == "release":
        return cmd_release(root, args.previous, args.push, args.compile_commands)
    return cmd_verify(root, args.build_cmd, args.compile_commands)


# ---------------------------------------------------------- parity (RE-4)


def parity_problems(root: Path) -> list[tuple[str, int, str, str]]:
    """RE-4: dev and release must take the same production path.

    Two failures are caught.  A range that sits in an ``if``/``else`` chain, or
    that replaces a statement, changes ordering when it is excised (H-2).  A
    range that reads the environment or arms a variant must be gated by a
    diagnostic condition, so the shipped path is the one a measurement of a
    dev build compares against.
    """
    problems: list[tuple[str, int, str, str]] = []

    for rel in tracked_files(root):
        if should_delete(rel) or not rel.endswith(SOURCE_SUFFIXES):
            continue
        p = root / rel
        if not p.is_file():
            continue
        raw = p.read_bytes()
        if b"\0" in raw:
            continue
        text = raw.decode("utf-8", "surrogateescape").replace("\r\n", "\n").replace("\r", "\n")

        try:
            result = transform_source(rel, text)
        except RuntimeError as error:
            problems.append((rel, 0, "unparseable excise range", str(error)[:160]))
            continue

        for start, end, rule in result.spans:
            span = text[start:end]
            masked = mask_noncode(span)
            number = line_of(text, start)
            head = text[:start].rstrip()
            previous = head.splitlines()[-1].strip() if head else ""

            if re.search(r"\belse\s*$", previous):
                problems.append((rel, number, "range sits in an if/else chain", previous[:120]))
                continue

            if masked.lstrip().startswith("else"):
                # A diagnostic-only else branch leaves the production if intact
                # (§9.3); a branch that changes production control flow does not.
                if not span_is_diagnostic_only(masked):
                    problems.append((rel, number, "range replaces a production else branch", previous[:120]))
                continue

            if "probe::variant(" not in span and "getenv(" not in span:
                continue

            if rule.startswith(("guard", "marker:", "macro", "prose-marker", "include")):
                continue

            # A span with no control statement cannot change which production
            # statements run; it is a diagnostic initialiser or helper.
            if not re.search(r"\b(?:if|while|for|switch|do|else)\b", masked):
                continue

            definition = re.search(
                r"\b(?:bool|void|u32|u64|s32|f32|f64|auto|const\s+char\s*\*)\s+([A-Za-z_]\w*)\s*\(", masked)
            if definition and re.search(r"probe|diagnostic|diag", definition.group(1)):
                continue

            control = re.search(r"\b(?:if|while)\s*\(", masked)
            condition = control_condition(masked[control.start():] if control else masked)
            if condition and condition_is_diagnostic(condition):
                continue

            # A local read from the environment or the variant switch is itself
            # the diagnostic condition (`if (path)` after `path = getenv(...)`).
            derived = set(re.findall(r"\b([A-Za-z_]\w*)\s*=\s*(?:std::)?(?:getenv|probe::\w+)\s*\(", masked))
            if condition and derived:
                words = [name for name in identifiers(mask_noncode(condition)) if name not in KEYWORD_WORDS]
                if words and all(name in derived or DIAG_WORD_RE.match(name) for name in words):
                    continue

            problems.append((rel, number, "dev switch without a diagnostic condition", previous[:120]))

    return problems


def span_is_diagnostic_only(masked: str) -> bool:
    """True when a removed branch only runs diagnostic code."""
    if production_writes(masked):
        return False

    text = masked
    stripped = text.lstrip()
    if stripped.startswith("else"):
        text = stripped[4:]

    called = re.findall(r"([A-Za-z_]\w*(?:::[A-Za-z_]\w*)*)\s*\(", text)
    if not all(is_diag_call(callee) for callee in called):
        return False

    return True


def cmd_parity(root: Path) -> int:
    problems = parity_problems(root)
    print(f"parity: {len(problems)}")
    for path, line, label, preview in problems[:80]:
        print(f"  {path}:{line}: {label}: {preview}")
    return 1 if problems else 0


# ------------------------------------------------------- settings audit (RE-7)

CFG_ENTRY_RE = re.compile(r"\bcfg::\w+(?:\s*<[^>;]*>)?\s+([A-Za-z_]\w*)\s*\{")


def dead_settings(transformed: dict[str, str], deleted: set[str]) -> list[tuple[str, int, str, str]]:
    """RE-7: a setting whose only readers were excised is dead in release.

    The config declaration and the Qt binding are not readers: they keep the
    name alive without giving it a meaning.  A setting with no other mention in
    surviving code would ship as a control that does nothing (S-5).
    """
    header = "rpcs3/Emu/system_config.h"
    text = transformed.get(header)
    if not text or header in deleted:
        return []

    # A Qt binding mentions the name without reading it; a window or a dialog
    # that acts on the value is a reader.
    bindings = {
        "rpcs3/rpcs3qt/emu_settings_type.h",
        "rpcs3/rpcs3qt/emu_settings_type.cpp",
        "rpcs3/rpcs3qt/settings_dialog.cpp",
        "rpcs3/rpcs3qt/tooltips.h",
    }

    uses: dict[str, int] = collections.Counter()
    for rel, body in transformed.items():
        if rel in deleted or rel == header or not rel.endswith(CODE_SUFFIXES):
            continue
        if rel in bindings:
            continue
        uses.update(identifiers(mask_noncode(body)))

    problems: list[tuple[str, int, str, str]] = []
    for number, line in enumerate(text.splitlines(), 1):
        match = CFG_ENTRY_RE.search(line)
        if not match:
            continue
        name = match.group(1)
        # RE-7 is the Metal branch's audit (S-5): an upstream setting that no
        # backend reads is not this branch's to remove.
        if not name.startswith("metal_"):
            continue
        if not uses.get(name):
            problems.append((header, number, f"setting has no release reader ({name})", line.strip()[:120]))

    return problems


# ------------------------------------------------------- compile gate (RE-2)


def compile_gate(root: Path, compile_commands: str, extra_units=()) -> int:
    """Syntax-check every Metal translation unit of the scrubbed tree, plus
    the shared units the scrubber touched.

    The commands come from the dev build, so the generated headers resolve; the
    scrubbed tree is put first on the include path, and the diagnostic macros
    are forced off, which is what the release build sets.  `extra_units` are
    root-relative shared sources (and, for a touched header, a superset of the
    units that can include it): the scrubber edits shared files too, and a
    scrubbed shared file that no longer compiles must fail here, not only
    files under the Metal directory.
    """
    try:
        entries = json.loads(Path(compile_commands).read_text())
    except OSError as error:
        print(f"compile gate: cannot read {compile_commands}: {error}", file=sys.stderr)
        return 1

    failures = 0
    checked = 0
    seen: set[Path] = set()
    extra = {str(u) for u in extra_units}

    for entry in entries:
        source = entry.get("file", "")
        if not source.endswith((".cpp", ".mm")):
            continue

        marker = "rpcs3/Emu/RSX/MTL/"
        rel = None
        if marker in source:
            rel = marker + source.split(marker, 1)[1]
        else:
            for candidate in extra:
                if source.endswith("/" + candidate):
                    rel = candidate
                    break
            if rel is None:
                continue

        target = root / rel
        if not target.is_file():
            # The scrubber deleted this unit; there is nothing to compile.
            continue

        resolved = target.resolve()
        if resolved in seen:
            continue
        seen.add(resolved)

        command = entry.get("command")
        if not command:
            continue

        args = shlex.split(command)
        rewritten = [args[0], "-fsyntax-only", "-DMTL_DEBUG_LOGS=0", "-DMTL_PERF_ENABLED=0",
                     "-DRPCS3_METAL_DIAGNOSTICS=0", f"-I{root}/rpcs3", f"-I{root}"]
        skip = False
        for arg in args[1:]:
            if skip:
                skip = False
                continue
            if arg in ("-o", "-MF", "-MT", "-MQ"):
                skip = True
                continue
            if arg in ("-c", "-fsyntax-only") or arg.endswith((".cpp", ".mm", ".o")):
                continue
            rewritten.append(arg)
        rewritten.append(str(target))

        checked += 1
        result = subprocess.run(rewritten, cwd=entry.get("directory") or str(root),
                                capture_output=True, text=True)
        if result.returncode:
            failures += 1
            print(f"compile gate: {rel} failed", file=sys.stderr)
            print((result.stderr or result.stdout)[-4000:], file=sys.stderr)

    print(f"compile gate: {checked} translation unit(s), {failures} failure(s)")
    return 1 if failures else 0


# ------------------------------------------------------ release cut (RE-1)


def cmd_release(root: Path, previous: str, push: bool, compile_commands: str | None) -> int:
    if git(root, "status", "--porcelain", "--untracked-files=no").decode().strip():
        print("error: commit the development tree first; a release cut starts at HEAD", file=sys.stderr)
        return 2

    head = git(root, "rev-parse", "HEAD").decode().strip()

    # Fetch the previous release tip so the parent and the push are checked
    # against what the remote actually holds (R-3: never force).  `previous`
    # names a remote-tracking ref, so the fetch takes the remote branch name,
    # not the tracking name (a fetch rejects `origin/release/metal4`).
    remote, _, branch = previous.partition("/")
    if branch:
        subprocess.run(["git", "-C", str(root), "fetch", "--quiet", remote, branch], check=False)
    parent_result = subprocess.run(["git", "-C", str(root), "rev-parse", "--verify", "--quiet", previous],
                                   capture_output=True, text=True)
    if parent_result.returncode:
        print(f"error: previous release ref {previous!r} does not exist", file=sys.stderr)
        return 2
    parent = parent_result.stdout.strip()

    scratch = Path(tempfile.mkdtemp(prefix="metal4-release-"))
    tree_dir = scratch / "tree"
    manifest_path = scratch / "manifest.json"

    added = subprocess.run(["git", "-C", str(root), "worktree", "add", "--detach", str(tree_dir), head],
                           capture_output=True, text=True)
    if added.returncode:
        print(added.stderr, file=sys.stderr)
        return 1

    try:
        if cmd_apply(tree_dir, force=True, json_out=str(manifest_path)):
            return 1

        if cmd_verify(tree_dir, None):
            print("error: the scrubbed tree failed verification", file=sys.stderr)
            return 1

        _, scrubbed, scrubbed_deleted, _, _ = build_plan(tree_dir)
        settings = dead_settings(scrubbed, scrubbed_deleted)
        if settings:
            for path, line, label, preview in settings[:40]:
                print(f"  {path}:{line}: {label}: {preview}", file=sys.stderr)
            print("error: a setting has no reader in the release tree", file=sys.stderr)
            return 1

        manifest = json.loads(manifest_path.read_text())

        if compile_commands:
            edited = {edit["path"] for edit in manifest.get("edits", [])}
            extra_units = {rel for rel in edited if rel.endswith((".cpp", ".mm"))}
            if any(rel.endswith((".h", ".hpp", ".hxx")) for rel in edited):
                extra_units |= {
                    rel for rel in tracked_files(tree_dir)
                    if rel.startswith(("rpcs3/Emu/RSX/", "rpcs3/Emu/Cell/", "Utilities/", "rpcs3/util/"))
                    and rel.endswith((".cpp", ".mm"))
                }
            if compile_gate(tree_dir, compile_commands, extra_units):
                print("error: the scrubbed tree does not compile", file=sys.stderr)
                return 1

        units = len(manifest.get("edits", []))
        files = len({edit["path"] for edit in manifest.get("edits", [])})
        digest = hashlib.sha256(manifest_path.read_bytes()).hexdigest()

        index = scratch / "index"
        environment = dict(os.environ, GIT_INDEX_FILE=str(index))
        # Seed the scratch index from HEAD first.  `git add -A` against an empty
        # index treats every file as untracked, and then skips the ones an ignore
        # rule covers, which silently dropped `/bin/*` (icons, fonts, the test
        # ELFs): tracked files that .gitignore also matches.  Reading the head
        # tree marks them tracked, so they stay in the release tree.
        subprocess.run(["git", "-C", str(tree_dir), "read-tree", head], check=True, env=environment)
        subprocess.run(["git", "-C", str(tree_dir), "add", "-A"], check=True, env=environment)
        tree = subprocess.check_output(["git", "-C", str(tree_dir), "write-tree"], env=environment).decode().strip()

        # Nothing that exists in the tree may go missing from the commit.  The
        # scrubber deletes files on purpose, so the only allowed absences are
        # the plan's deletions; anything else is a staging mistake like the
        # empty-index one that dropped /bin/*, and it must fail here rather than
        # reach a release.
        head_paths = set(git(root, "ls-tree", "-r", "--name-only", head).decode("utf-8", "surrogateescape").splitlines())
        tree_paths = set(subprocess.check_output(
            ["git", "-C", str(tree_dir), "ls-tree", "-r", "--name-only", tree]).decode("utf-8", "surrogateescape").splitlines())
        dropped = sorted(path for path in head_paths - tree_paths - set(scrubbed_deleted)
                         if (tree_dir / path).exists())
        if dropped:
            for path in dropped[:20]:
                print(f"  dropped: {path}", file=sys.stderr)
            print(f"error: {len(dropped)} tracked file(s) would be missing from the release tree", file=sys.stderr)
            return 1

        message = (f"metal4: release of {head[:9]}\n\n"
                   f"Dev-Commit: {head}\n"
                   f"Scrub-Manifest: {digest}\n"
                   f"Units: {units}/{files}")
        commit = subprocess.check_output(["git", "-C", str(root), "commit-tree", tree, "-p", parent,
                                         "-m", message]).decode().strip()

        if subprocess.run(["git", "-C", str(root), "merge-base", "--is-ancestor", parent, commit]).returncode:
            print("error: the release commit does not descend from the previous release tip", file=sys.stderr)
            return 1

        print(f"release commit: {commit}")
        print(f"dev commit:     {head}")
        print(f"manifest:       {manifest_path} ({digest[:16]})")
        print(f"units:          {units} in {files} files")

        if push:
            pushed = subprocess.run(["git", "-C", str(root), "push", "origin",
                                     f"{commit}:refs/heads/{previous.split('/', 1)[1] if '/' in previous else 'release/metal4'}"])
            if pushed.returncode:
                print("error: the push failed; the commit object is local and can be pushed by hand",
                      file=sys.stderr)
                return 1
            print(f"pushed:         refs/heads/{previous.split('/', 1)[1] if '/' in previous else 'release/metal4'}")

        return 0
    finally:
        subprocess.run(["git", "-C", str(root), "worktree", "remove", "--force", str(tree_dir)],
                       capture_output=True, text=True)
        shutil.rmtree(scratch, ignore_errors=True)


if __name__ == "__main__":
    raise SystemExit(main())
