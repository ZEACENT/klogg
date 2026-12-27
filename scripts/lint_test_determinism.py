#!/usr/bin/env python3
"""Reject timing-flaky patterns in test code before they reach CI.

Flaky tests erode CI trust and burn runner time on retries. The patterns
rejected here are the historical root causes of flaky failures in this
repository:

* ``QTest::qSleep`` never processes events; it is a pure stall and has no
  legitimate use in tests. Use ``QTest::qWait`` or, better, a
  predicate/deadline helper such as SafeQSignalSpy::safeWait.
* Long ``QTest::qWait`` calls (> 250 ms) almost always compensate for
  non-deterministic dispatch. Fix the dispatch mechanism instead. Non-literal
  ``QTest::qWait( var )`` calls and ``QTest::qWait(...)`` inside ``while``
  polling loops also require a reasoned
  ``// lint-allow: test-timing -- <reason>`` comment.
* ``QTimer::singleShot( 0, ... )`` followed by ``QTest::qWait(...)`` races
  deferred construction/actions against a fixed wait; synchronize through a
  deterministic event loop (e.g. ``runQueuedOnUiThread``) instead.
* Shell/batch delay commands (``sleep N``, ``ping -n/-c/-w N``,
  ``Start-Sleep``, ``timeout /t N``) inside C++ test string literals create
  process-startup timing races; use stdin/EOF barriers or in-process fakes.
* Raw ``QSignalSpy::wait(...)`` hangs if the signal arrived before ``wait()``;
  use ``SafeQSignalSpy::safeWait(...)`` instead.
* Discarded waits (statement-level ``waitUiState(...)``, ``waitFor(...)``,
  ``pumpEventsUntil(...)``, ``*.safeWait(...)``, or ``(void)*.wait(...)``)
  silently continue after a timeout; assert their boolean result.
* Short outer async timeouts (<= 1000 ms on 3-arg ``wait_for``,
  ``tryAcquire``, ``safeWait``, or ``while (... elapsed() < N)``) flake under
  sanitizer CI load; use generous deadlock bounds (>= 5 s /
  ``kAsyncCompletionTimeoutMs``).
* Busy-spinning Qt event loops combining ``processEvents()`` with
  ``std::this_thread::yield()`` / ``QThread::yieldCurrentThread()`` burn CPU
  under TSan/ASan; use ``QEventLoop::WaitForMoreEvents`` or signal-driven
  ``QEventLoop``.
* Timing-floor assertions in Python script tests (``cmake -E sleep`` or
  ``assertGreaterEqual(elapsed, ...)``) flake on slow runners; synchronize
  via explicit barrier files or pipes.
* Raw thread sleeps (``QThread::*sleep``, ``std::this_thread::sleep_for``)
  in test code are hope-waits; production fixtures that deliberately
  simulate slow writers must carry an explicit allowance.
* Iteration-bounded event-drain loops (``for ( i = 0; i < 10000 && !pred()``)
  spin out faster than asynchronous socket/IO delivery on loaded runners,
  which flaked the Windows ASan CI leg (PR #76). Bound drains by wall-clock
  with QElapsedTimer instead, like ``pumpEventsUntil`` in
  adb_smart_socket_*_test.cpp.
* Double-checked wait predicates (``while ( !pred() && ... )`` followed by
  ``return pred();``) re-read volatile state after the loop observed it
  true; a torn re-read (e.g. a heartbeat file mid-rewrite) flips the result
  and flakes the test (macOS arm64 CI leg, PR #76). Evaluate once per
  iteration and return the observed value.
* Unbounded Unicode word classes in literal ``searchFor`` / ``replaceSearch``
  fixtures turn unrelated UI tests into Vectorscan compilation benchmarks.
  PR #86 exceeded its search-completion deadline on Linux/Windows ASan with
  an ASCII-only ``ERROR\\\\w+`` fixture. Use explicit ASCII classes instead;
  tests of Unicode Filter semantics must carry a reasoned
  ``// lint-allow: unicode-filter-regex -- <reason>`` comment on the call.
  Quick Find and direct Qt regex tests do not use this compilation path.
* Wall-clock budget assertions (``CHECK( elapsed < N )``, including the
  ``timer.elapsed() < N`` call form, ``now() - start`` chrono diffs, and
  line-wrapped assertions) are performance
  gates. They must have a ``// lint-allow: perf-budget -- <nonempty reason>``
  comment AND live inside a Catch2 case tagged ``[.perf]`` so CI (which runs
  the default tag set) never executes them; developers run them locally via
  ``ctest -L perf``.
  Assertion polarity matters: ``CHECK_FALSE( elapsed < N )`` and
  ``CHECK( elapsed >= N )`` demand a *minimum* duration, so they are
  correctness assertions and stay in the default CI run.
* Fixed ``QProcess`` wait timeouts (``waitForStarted( N )``,
  ``waitForFinished( N )`` with any argument other than ``-1`` or ``0``, and
  zero-argument ``waitForStarted()``, which silently defaults to 30000 ms)
  flake under heavy sanitizer CI load. Use OS-event waits
  (``waitForStarted( -1 )`` / ``waitForFinished( -1 )`` or ``QEventLoop`` on
  ``QProcess::finished``) and let CTest bound genuine hangs. When a finite
  timeout is genuinely intentional (for example a failure-cleanup fallback
  before ``kill()`` or a bounded crash-diagnostic launcher), add a reasoned
  ``// lint-allow: test-timing -- <nonempty reason>`` comment on the call.
* ``KLOGG_CHECK_PERF_BUDGET( expr )`` never evaluates ``expr`` in CI --
  the macro only fires when ``KLOGG_PERF_GATES=1`` is set, and CI never
  sets it. Every call site therefore needs a
  ``// lint-allow: perf-budget -- <nonempty reason>`` comment stating why
  skipping it is safe. Routing a *correctness* or
  *liveness* property through the macro silently drops CI coverage (PR
  #76 did this to the "returns immediately" and "gate timeout" checks);
  those must be asserted deterministically instead -- observe the
  mechanism (dispatch thread, effective timeout) rather than the elapsed
  time.

When a wait/sleep is genuinely intentional, add a trailing comment on the
same line: ``// lint-allow: test-timing``. The legacy
``// lint-allow: platform-fragile`` marker is also accepted for waits/sleeps.
Budget assertions and ``KLOGG_CHECK_PERF_BUDGET`` call sites require a genuine
``// lint-allow: perf-budget -- <nonempty reason>`` comment within the
assertion's line span (including its closing line). The reason must be on
the same comment line as the marker; literals and unrelated comments do not
satisfy the allowance.

Usage:
    python3 scripts/lint_test_determinism.py
    python3 scripts/lint_test_determinism.py --paths tests/unit tests/ui

Exit codes:
    0   No findings.
    1   At least one finding (printed to stdout).
"""

from __future__ import annotations

import argparse
import io
import re
import sys
import tokenize
from collections import namedtuple
from pathlib import Path
from typing import Iterable

sys.path.insert(0, str(Path(__file__).resolve().parent))
from lint_platform_fragile import _strip_cpp_comments, _strip_cpp_literals

TIMING_MARKERS = ("lint-allow: test-timing", "lint-allow: platform-fragile")
TIMING_REASONED_MARKER_RE = re.compile(
    r"//[ \t]*lint-allow: test-timing[ \t]+--[ \t]+\S"
)
PY_TIMING_REASONED_MARKER_RE = re.compile(
    r"#[ \t]*lint-allow: test-timing[ \t]+--[ \t]+\S"
)
PERF_MARKER_RE = re.compile(r"//[ \t]*lint-allow: perf-budget[ \t]+--[ \t]+\S")

MAX_QWAIT_MS = 250
SHORT_ASYNC_TIMEOUT_MS = 1000

Finding = namedtuple("Finding", ["rule", "path", "line", "message"])

QSLEEP_RE = re.compile(r"\bQTest::qSleep\s*\(")
QWAIT_RE = re.compile(r"\bQTest::qWait\s*\(\s*(\d+)")
QWAIT_CALL_RE = re.compile(r"\bQTest::qWait\s*\(([^()]*)\)")
ZERO_SINGLESHOT_RE = re.compile(r"\bQTimer::singleShot\s*\(\s*0\b")
SHELL_DELAY_RE = re.compile(
    r"(?:\bsleep\s+\d+(?:\.\d+)?\b|\bping\s+-[ncw]\s+\d+\b"
    r"|\bStart-Sleep\b|\btimeout\s+/t\s+\d+\b)",
    re.IGNORECASE,
)
RAW_QSIGNALSPY_DECL_RE = re.compile(r"\bQSignalSpy\s+(\w+)\s*[({]")
UNCHECKED_WAIT_RE = re.compile(
    r"^\s*(?:"
    r"(?:\(\s*void\s*\)\s*)?(?:waitUiState|pumpEventsUntil)\s*\("
    r"|(?:\(\s*void\s*\)\s*)?waitFor\s*\((?!\s*\d+\s*\))"
    r"|(?:\(\s*void\s*\)\s*)?[\w:>-]+(?:\.|->)safeWait\s*\("
    r"|\(\s*void\s*\)\s*[\w:>-]+(?:\.|->)wait\s*\("
    r")"
)
WAIT_FOR_PRED_SHORT_RE = re.compile(
    r"(?:\.|->)\s*wait_for\s*\([^;]*,\s*"
    r"(?:std::chrono::(?P<chrono_unit>milliseconds|seconds)\s*[({]\s*(?P<chrono_val>\d+)\s*[)}]"
    r"|(?P<lit_val>\d+)\s*(?P<lit_unit>ms|s)\b)\s*,"
)
TRY_ACQUIRE_SHORT_RE = re.compile(
    r"(?:\.|->)\s*tryAcquire\s*\(\s*[^,()]+,\s*(\d+)\s*\)"
)
SAFE_WAIT_SHORT_RE = re.compile(
    r"(?:\.|->)\s*safeWait\s*\(\s*(\d+)\s*\)"
)
WHILE_ELAPSED_SHORT_RE = re.compile(
    r"\belapsed\s*\(\s*\)\s*<\s*(\d+)\b"
)
PROCESS_EVENTS_RE = re.compile(r"\bprocessEvents\s*\(")
THREAD_YIELD_RE = re.compile(
    r"\b(?:std::this_thread::yield|QThread::yieldCurrentThread)\s*\("
)
PY_CMAKE_SLEEP_RE = re.compile(r"(?:-E\s+sleep\s+\d|\bcmake\s+-E\s+sleep\b)")
PY_ELAPSED_FLOOR_RE = re.compile(r"\bassertGreaterEqual\s*\([^)]*\belapsed\b")
THREAD_SLEEP_RE = re.compile(
    r"\bQThread::(?:m|u)?sleep\s*\(|\bstd::this_thread::sleep_for\s*\("
)
PROCESS_WAIT_RE = re.compile(
    r"(?:\.|->)\s*(waitForStarted|waitForFinished)\s*\(([^()]*)\)", re.DOTALL
)
SYNC_WAIT_CALL_RE = re.compile(
    r"(?:\.|->)\s*(waitForIdle\w*|waitForDone)\s*\("
)
TEST_MACRO_GUARD_RE = re.compile(
    r"^\s*#\s*(?:ifdef|ifndef|if|elif)\b.*\bKLOGG_TEST(?:S|ING)\b"
)
ASSERT_RE = re.compile(r"\b(?:CHECK|REQUIRE|CHECK_FALSE|REQUIRE_FALSE)\s*\(")
# An assertion opcode that inverts its expression. The `<` matchers below only
# describe a runner-speed gate when the assertion demands a small duration;
# negated, the same comparison forbids one, i.e. it is a minimum-duration
# correctness assertion that must keep running in CI.
NEGATED_ASSERT_RE = re.compile(r"\b(?:CHECK|REQUIRE)_FALSE\s*\(")
# The sanctioned opt-in macro for wall-clock budgets. Its expression is skipped
# unless KLOGG_PERF_GATES=1, so a call site is an explicit statement that CI
# does not check the property (see the module docstring).
KLOGG_PERF_BUDGET_RE = re.compile(r"\bKLOGG_CHECK_PERF_BUDGET\s*\(")
ELAPSED_BUDGET_RE = re.compile(r"\b\w*[eE]lapsed\w*(?:\s*\(\s*\))?\s*<")
CHRONO_DIFF_RE = re.compile(r"\bnow\s*\(\s*\)\s*-")
# duration_cast<...> / static_cast<...> angle brackets are not comparisons;
# strip them before looking for the budget's upper-bound '<'.
CAST_RE = re.compile(r"\b\w*cast\s*<[^;<>]*>")
SPIN_DRAIN_CAP = r"\w+\s*<\s*\d{4,}"
SPIN_DRAIN_RE = re.compile(
    rf"\bfor\s*\([^;]*;\s*(?:{SPIN_DRAIN_CAP}\s*&&\s*!|!\w+\s*\(\s*\)\s*&&\s*{SPIN_DRAIN_CAP})"
)
DOUBLE_CHECK_WHILE_RE = re.compile(r"\bwhile\s*\(\s*!(\w+)\s*\(\s*\)\s*&&")
TEST_CASE_RE = re.compile(r"\b(?:TEST_CASE|SCENARIO)\s*\(")
PERF_TAG = "[.perf]"

TEST_SOURCE_SUFFIXES = {".cpp", ".h", ".hpp", ".mm"}

FILTER_CALL_RE = re.compile(r"(?:\.|->)\s*(?:searchFor|replaceSearch)\s*\(")
FILTER_ARGUMENT_PREFIX_RE = re.compile(r"\s*(?:QStringLiteral\s*\(\s*)?")
CPP_STRING_RE = re.compile(
    r'(?:u8|u|U|L)?(?:R"(?P<delimiter>[^\s()\\]{0,16})\((?P<raw>.*?)\)(?P=delimiter)"'
    r'|"(?P<quoted>(?:\\.|[^"\\])*)")', re.DOTALL
)
# Distinguish a quantifier after a character class from a literal inside it:
# [\w]+ repeats a Unicode class, whereas [\w+] does not.
REGEX_QUOTED = r"\\Q.*?(?:\\E|$)"
REGEX_UNBOUNDED_REPEAT = r"(?:[+*]|\{\d+,\})"
REGEX_WORD_ESCAPE_RE = re.compile(
    REGEX_QUOTED + r"|(?P<word>\\[wW])|\\.", re.DOTALL
)
REGEX_WORD_TOKEN_RE = re.compile(
    REGEX_QUOTED
    + r"|\[(?P<characters>\^?\]?(?:" + REGEX_QUOTED + r"|\\.|[^\\\]])*)\]"
    + r"(?P<class_repeat>" + REGEX_UNBOUNDED_REPEAT + r")?"
    + r"|(?P<repeat>\\[wW]" + REGEX_UNBOUNDED_REPEAT + r")|\\.", re.DOTALL
)
UNICODE_FILTER_MARKER_RE = re.compile(
    r"//[ \t]*lint-allow: unicode-filter-regex[ \t]+--[ \t]+\S"
)


def _is_test_source(path: Path) -> bool:
    parts = path.as_posix()
    return (
        "/tests/" in f"/{parts}" or parts.startswith("tests/")
    ) and path.suffix in TEST_SOURCE_SUFFIXES


def _is_python_test_source(path: Path) -> bool:
    parts = path.as_posix()
    return (
        "/tests/scripts/" in f"/{parts}" or parts.startswith("tests/scripts/")
    ) and path.suffix == ".py" and path.name.startswith("test_")


def _has_reasoned_timing_marker(
    comment_lines: list[str], start: int, end: int
) -> bool:
    return any(
        TIMING_REASONED_MARKER_RE.search(comment_lines[j]) is not None
        for j in range(max(0, start), min(end + 1, len(comment_lines)))
    )


def _while_blocks(stripped: list[str]) -> list[tuple[int, int, str]]:
    """Locate ``while (...) { ... }`` block spans in comment/literal-masked code."""
    blocks: list[tuple[int, int, str]] = []
    n = len(stripped)
    for i, line in enumerate(stripped):
        m = re.search(r"\bwhile\s*\(", line)
        if m is None:
            continue
        # Collect the while (...) header (possibly multiline) until closing ')'.
        header_parts: list[str] = []
        paren_depth = 0
        seen_open_paren = False
        j = i
        brace_depth = 0
        seen_open_brace = False
        while j < n:
            seg = stripped[j][m.start() :] if j == i else stripped[j]
            for ch in seg:
                if not seen_open_brace:
                    header_parts.append(ch)
                    if ch == "(":
                        paren_depth += 1
                        seen_open_paren = True
                    elif ch == ")":
                        paren_depth -= 1
                    elif seen_open_paren and paren_depth <= 0 and ch == "{":
                        seen_open_brace = True
                        brace_depth = 1
                else:
                    if ch == "{":
                        brace_depth += 1
                    elif ch == "}":
                        brace_depth -= 1
                        if brace_depth == 0:
                            blocks.append((i, j, "".join(header_parts)))
                            break
            if seen_open_brace and brace_depth == 0:
                break
            # Single-line while without braces (e.g. `while (!done) yield();`)
            if seen_open_paren and paren_depth <= 0 and not seen_open_brace and ";" in seg:
                blocks.append((i, j, "".join(header_parts)))
                break
            j += 1
    return blocks


_CPP_SIMPLE_ESCAPES = {"n": "\n", "r": "\r", "t": "\t", "\\": "\\", '"': '"', "'": "'"}


def _unescape_cpp_string(quoted: str) -> str:
    return re.sub(
        r"\\(.)",
        lambda m: _CPP_SIMPLE_ESCAPES.get(m.group(1), m.group(1)),
        quoted,
        flags=re.DOTALL,
    )


def _shell_sleep_findings(
    comment_masked: str, comment_lines: list[str], path: Path
) -> list[Finding]:
    findings: list[Finding] = []
    for literal in CPP_STRING_RE.finditer(comment_masked):
        raw = literal.group("raw")
        content = raw if raw is not None else _unescape_cpp_string(literal.group("quoted"))
        if not SHELL_DELAY_RE.search(content):
            continue
        start_line = comment_masked.count("\n", 0, literal.start())
        end_line = comment_masked.count("\n", 0, literal.end())
        if _has_reasoned_timing_marker(comment_lines, start_line, end_line):
            continue
        findings.append(
            Finding(
                "shell-sleep-in-test-fixture",
                path,
                start_line + 1,
                "Shell/batch delay commands (sleep/ping/Start-Sleep/timeout) inside "
                "test fixtures race process startup and teardown on loaded CI runners. "
                "Use stdin/EOF barriers or deterministic in-process fakes, or add "
                "'// lint-allow: test-timing -- <reason>'.",
            )
        )
    return findings


def _zero_singleshot_qwait_findings(
    code_masked: str, stripped: list[str], comment_lines: list[str], path: Path
) -> list[Finding]:
    findings: list[Finding] = []
    for match in ZERO_SINGLESHOT_RE.finditer(code_masked):
        depth = 1
        end = None
        for idx in range(match.end(), len(code_masked)):
            ch = code_masked[idx]
            if ch == "(":
                depth += 1
            elif ch == ")":
                depth -= 1
                if depth == 0:
                    end = idx
                    break
        if end is None:
            continue
        call_end_line = code_masked.count("\n", 0, end)
        seen_nonempty = 0
        for follow in range(call_end_line + 1, len(stripped)):
            s = stripped[follow].strip()
            if not s:
                continue
            if s.startswith("}"):
                break
            seen_nonempty += 1
            if QWAIT_CALL_RE.search(s):
                if not _has_reasoned_timing_marker(comment_lines, follow, follow):
                    findings.append(
                        Finding(
                            "qwait-after-zero-singleshot",
                            path,
                            follow + 1,
                            "Do not pair QTimer::singleShot( 0, ... ) with QTest::qWait(...); "
                            "if the deferred task takes longer than the fixed wait it races "
                            "subsequent assertions. Use runQueuedOnUiThread() or a QEventLoop "
                            "completion barrier, or add '// lint-allow: test-timing -- <reason>'.",
                        )
                    )
                break
            if seen_nonempty >= 2:
                break
    return findings


def _raw_qsignalspy_wait_findings(
    stripped: list[str], comment_lines: list[str], path: Path
) -> list[Finding]:
    findings: list[Finding] = []
    spy_vars: set[str] = set()
    for index, line in enumerate(stripped):
        if TEST_CASE_RE.search(line):
            spy_vars.clear()
        for decl in RAW_QSIGNALSPY_DECL_RE.finditer(line):
            spy_vars.add(decl.group(1))
        if not spy_vars:
            continue
        wait_re = re.compile(
            r"(?<![.\w])(?:"
            + "|".join(re.escape(v) for v in sorted(spy_vars))
            + r")\s*(?:\.|->)\s*wait\s*\(\s*[^,()]*\)"
        )
        if wait_re.search(line) and not _has_reasoned_timing_marker(comment_lines, index, index):
            findings.append(
                Finding(
                    "raw-qsignalspy-wait",
                    path,
                    index + 1,
                    "Raw QSignalSpy::wait() hangs if the signal arrived before wait() "
                    "was entered. Use SafeQSignalSpy::safeWait(kAsyncCompletionTimeoutMs) "
                    "or add '// lint-allow: test-timing -- <reason>'.",
                )
            )
    return findings


def _check_python_test_text(text: str, path: Path) -> list[Finding]:
    findings: list[Finding] = []
    lines = text.splitlines()
    reasoned_lines: set[int] = set()
    flagged_lines: set[int] = set()
    tokens: list[tokenize.TokenInfo] = []
    try:
        tokens = list(tokenize.generate_tokens(io.StringIO(text).readline))
    except tokenize.TokenError:
        # Fail closed on malformed Python test source.
        return [
            Finding(
                "python-test-timing-floor",
                path,
                1,
                "Unable to tokenize Python test file for timing-floor inspection.",
            )
        ]

    code_lines_without_comments: dict[int, list[str]] = {}
    for tok in tokens:
        if tok.type == tokenize.COMMENT:
            if PY_TIMING_REASONED_MARKER_RE.search(tok.string):
                reasoned_lines.add(tok.start[0])
        elif tok.type == tokenize.STRING:
            if PY_CMAKE_SLEEP_RE.search(tok.string):
                line_no = tok.start[0]
                end_no = tok.end[0]
                if not any(ln in reasoned_lines for ln in range(line_no, end_no + 1)):
                    flagged_lines.add(line_no)
        elif tok.type not in (
            tokenize.NL,
            tokenize.NEWLINE,
            tokenize.INDENT,
            tokenize.DEDENT,
            tokenize.ENDMARKER,
        ):
            code_lines_without_comments.setdefault(tok.start[0], []).append(tok.string)

    for line_no in sorted(flagged_lines):
        if line_no in reasoned_lines:
            continue
        findings.append(
            Finding(
                "python-test-timing-floor",
                path,
                line_no,
                "Avoid `cmake -E sleep` timing waits in Python tests; coordinate "
                "processes with explicit barrier files or pipes, or add "
                "'# lint-allow: test-timing -- <reason>'.",
            )
        )

    for line_no, parts in sorted(code_lines_without_comments.items()):
        if line_no in reasoned_lines:
            continue
        joined = " ".join(parts)
        raw_code = lines[line_no - 1].split("#", 1)[0] if line_no <= len(lines) else joined
        if PY_ELAPSED_FLOOR_RE.search(raw_code):
            findings.append(
                Finding(
                    "python-test-timing-floor",
                    path,
                    line_no,
                    "Avoid wall-clock `assertGreaterEqual(elapsed, ...)` floors in "
                    "Python tests; assert lock/barrier contention deterministically, or "
                    "add '# lint-allow: test-timing -- <reason>'.",
                )
            )
    return findings


def _has_timing_marker(line: str) -> bool:
    return any(marker in line for marker in TIMING_MARKERS)


def _enclosing_case_has_perf_tag(stripped_lines: list[str], line_index: int) -> bool:
    for start in range(line_index, -1, -1):
        if TEST_CASE_RE.search(stripped_lines[start]):
            return any(
                PERF_TAG in stripped_lines[i] for i in range(start, line_index + 1)
            )
    return False


def _assertion_span(stripped_lines: list[str], start: int) -> tuple[str, int]:
    """Join a (possibly multiline) assertion into one logical text.

    A line-wrapped ``REQUIRE(`` would otherwise evade the per-line budget
    scan. Parentheses are counted on literal-masked lines, so parens inside
    string literals cannot skew the balance.
    """
    parts: list[str] = []
    balance = 0
    seen_open = False
    end = start
    for i in range(start, min(start + 20, len(stripped_lines))):
        line = stripped_lines[i]
        parts.append(line)
        balance += line.count("(") - line.count(")")
        seen_open = seen_open or "(" in line
        end = i
        if seen_open and balance <= 0:
            break
    return " ".join(parts), end


def _is_chrono_budget(logical: str) -> bool:
    """A chrono diff is only a budget when it feeds an upper-bound '<'.

    `CHECK( now() - started >= minimum )` is a correctness assertion, not a
    runner-speed gate. Strip cast<> angle brackets first so the '<' inside
    `duration_cast<milliseconds>( ... )` is not mistaken for the comparison.
    """
    diff = CHRONO_DIFF_RE.search(logical)
    if diff is None:
        return False
    tail = CAST_RE.sub("cast", logical[diff.end() :])
    return "<" in tail


def _is_negated_assertion(logical: str) -> bool:
    """True for `CHECK_FALSE` / `REQUIRE_FALSE` assertion bodies.

    `CHECK_FALSE( timer.elapsed() < minimum )` asserts a minimum duration, the
    opposite of a runner-speed budget, so the `<` matchers must not classify it
    as one: the mandatory gate would otherwise demand a `[.perf]` tag and push
    a correctness assertion out of the default CI run.
    """
    return NEGATED_ASSERT_RE.search(logical) is not None


def _span_has_perf_marker(
    comment_lines: list[str], start: int, end: int
) -> bool:
    return any(
        PERF_MARKER_RE.search(comment_lines[j]) is not None
        for j in range(start, min(end + 1, len(comment_lines)))
    )


def _has_unbounded_word_class(pattern: str) -> bool:
    for token in REGEX_WORD_TOKEN_RE.finditer(pattern):
        if token.group("repeat"):
            return True
        if token.group("class_repeat") and any(
            escape.group("word")
            for escape in REGEX_WORD_ESCAPE_RE.finditer(token.group("characters"))
        ):
            return True
    return False


def _unicode_filter_findings(
    text: str, code: str, comment_lines: list[str], path: Path
) -> list[Finding]:
    findings: list[Finding] = []
    # Find calls in literal-masked code, then inspect only their literal first
    # argument in comment-masked text. Example strings cannot impersonate calls.
    for call in FILTER_CALL_RE.finditer(code):
        position = FILTER_ARGUMENT_PREFIX_RE.match(text, call.end()).end()
        parts: list[str] = []
        while literal := CPP_STRING_RE.match(text, position):
            raw = literal.group("raw")
            parts.append(raw if raw is not None else re.sub(
                r"\\(.)", r"\1", literal.group("quoted"), flags=re.DOTALL
            ))
            position = literal.end()
            while position < len(text) and text[position].isspace():
                position += 1
        if not _has_unbounded_word_class("".join(parts)):
            continue

        start_line = text.count("\n", 0, call.start())
        depth = 1
        end = None
        for index in range(call.end(), len(code)):
            depth += (code[index] == "(") - (code[index] == ")")
            if depth == 0:
                end = index
                break
        # An unclosed call cannot borrow an allowance from a later statement.
        if end is not None:
            end_line = text.count("\n", 0, end)
            if any(UNICODE_FILTER_MARKER_RE.search(line)
                   for line in comment_lines[start_line:end_line + 1]):
                continue
        findings.append(Finding(
            "unicode-filter-fixture", path, start_line + 1,
            "Unbounded Unicode word classes make UI Filter fixtures depend on "
            "Vectorscan compilation speed under sanitizers (PR #86). Use explicit "
            "ASCII classes for ASCII data. Intentional Unicode coverage needs "
            "'// lint-allow: unicode-filter-regex -- <reason>' on the call."
        ))
    return findings


def _process_wait_findings(
    code: str, comment_lines: list[str], path: Path
) -> list[Finding]:
    findings: list[Finding] = []
    for match in PROCESS_WAIT_RE.finditer(code):
        method = match.group(1)
        arg = match.group(2).strip()
        # Zero-arg waitForFinished() is used by QFuture/QFutureWatcher and is
        # not a wall-clock timeout. -1 waits on OS process events without a
        # short wall-clock cutoff; 0 is a non-blocking state probe.
        if method == "waitForFinished" and not arg:
            continue
        if arg in ("-1", "0"):
            continue
        start_line = code.count("\n", 0, match.start())
        end_line = code.count("\n", 0, match.end())
        if any(
            TIMING_REASONED_MARKER_RE.search(line)
            for line in comment_lines[start_line : end_line + 1]
        ):
            continue
        findings.append(
            Finding(
                "fixed-process-wait-timeout",
                path,
                start_line + 1,
                "Fixed QProcess wait timeouts (and zero-argument waitForStarted(), "
                "which defaults to 30000 ms) flake under loaded sanitizer CI runners. "
                "Use waitForStarted( -1 ) / waitForFinished( -1 ) (or QEventLoop "
                "on QProcess::finished) and let CTest bound genuine hangs, or add "
                "'// lint-allow: test-timing -- <reason>' on the call.",
            )
        )
    return findings


def _sync_wait_findings(
    code: str, comment_lines: list[str], path: Path
) -> list[Finding]:
    findings: list[Finding] = []
    for match in SYNC_WAIT_CALL_RE.finditer(code):
        depth = 1
        end = None
        for index in range(match.end(), len(code)):
            depth += (code[index] == "(") - (code[index] == ")")
            if depth == 0:
                end = index
                break
        if end is None:
            continue
        arg = code[match.end() : end].strip()
        # Zero-arg waitForDone()/waitUntilIdle() and -1 wait without a wall-clock
        # cutoff; 0 is a non-blocking state probe.
        if not arg or arg in ("-1", "0"):
            continue
        start_line = code.count("\n", 0, match.start())
        end_line = code.count("\n", 0, end)
        if any(
            TIMING_REASONED_MARKER_RE.search(line)
            for line in comment_lines[start_line : end_line + 1]
        ):
            continue
        findings.append(
            Finding(
                "fixed-sync-wait-timeout",
                path,
                start_line + 1,
                f"Fixed wall-clock timeout on `{match.group(1)}(...)` flakes under "
                "loaded sanitizer CI runners. Use an event-driven wait without a "
                "timeout (for example `waitForDone()`, `waitUntilIdleForTest()`, or "
                "`shutdownBackgroundWorkers()`) and let CTest bound genuine hangs, "
                "or add '// lint-allow: test-timing -- <reason>' on the call.",
            )
        )
    return findings


def check_text(text: str, path: Path) -> list[Finding]:
    if _is_python_test_source(path):
        return _check_python_test_text(text, path)
    if not _is_test_source(path):
        return []
    original_lines = text.splitlines()
    comment_masked = _strip_cpp_comments(text)
    # The existing lexer preserves positions and literals. Invert its comment
    # mask so strings cannot spoof allowances and quotes in reasons stay intact.
    comment_lines = "".join(
        original if original != masked or original == "\n" else " "
        for original, masked in zip(text, comment_masked)
    ).splitlines()
    uncommented = comment_masked.splitlines()
    code_masked = _strip_cpp_literals(comment_masked)
    stripped = code_masked.splitlines()
    findings = _unicode_filter_findings(comment_masked, code_masked, comment_lines, path)
    findings.extend(_process_wait_findings(code_masked, comment_lines, path))
    findings.extend(_sync_wait_findings(code_masked, comment_lines, path))
    findings.extend(_shell_sleep_findings(comment_masked, comment_lines, path))
    findings.extend(_zero_singleshot_qwait_findings(code_masked, stripped, comment_lines, path))
    findings.extend(_raw_qsignalspy_wait_findings(stripped, comment_lines, path))

    while_blocks = _while_blocks(stripped)
    lines_in_while: set[int] = set()
    for start_idx, end_idx, header in while_blocks:
        for k in range(start_idx, end_idx + 1):
            lines_in_while.add(k)
        # Check short elapsed() < N bounds in while headers.
        elapsed_m = WHILE_ELAPSED_SHORT_RE.search(header)
        if elapsed_m is not None:
            ms = int(elapsed_m.group(1))
            if 0 < ms <= SHORT_ASYNC_TIMEOUT_MS and not _has_reasoned_timing_marker(
                comment_lines, start_idx, start_idx
            ):
                findings.append(
                    Finding(
                        "short-async-timeout",
                        path,
                        start_idx + 1,
                        f"Short async polling timeout ({ms} ms <= {SHORT_ASYNC_TIMEOUT_MS} ms) "
                        "flakes under sanitizer CI load; use >= 5000 ms / "
                        "kAsyncCompletionTimeoutMs or add '// lint-allow: test-timing -- <reason>'.",
                    )
                )
        # Check busy-spin Qt event loop combining processEvents() + yield().
        body = "\n".join(stripped[start_idx : end_idx + 1])
        if PROCESS_EVENTS_RE.search(body):
            for k in range(start_idx, end_idx + 1):
                if THREAD_YIELD_RE.search(stripped[k]) and not _has_reasoned_timing_marker(
                    comment_lines, k, k
                ):
                    findings.append(
                        Finding(
                            "busy-spin-yield-loop",
                            path,
                            k + 1,
                            "Do not busy-spin processEvents() with thread yield(); use "
                            "QEventLoop::WaitForMoreEvents or a signal-driven QEventLoop, "
                            "or add '// lint-allow: test-timing -- <reason>'.",
                        )
                    )

    prev_nonempty = ""
    for index, code in enumerate(stripped):
        original = original_lines[index] if index < len(original_lines) else ""
        line_no = index + 1
        if TEST_MACRO_GUARD_RE.search(code):
            findings.append(
                Finding(
                    "test-macro-guard-in-tests",
                    path,
                    line_no,
                    "Do not guard test code with `#ifdef KLOGG_TESTS` / `KLOGG_TESTING`. "
                    "`KLOGG_TESTS` belongs only in production headers; checking it inside "
                    "`tests/` silently compiles out test logic or teardown when a target "
                    "omits the define.",
                )
            )
        if QSLEEP_RE.search(code):
            findings.append(
                Finding(
                    "qsleep-in-tests",
                    path,
                    line_no,
                    "QTest::qSleep never processes events; use a predicate/deadline "
                    "helper (e.g. SafeQSignalSpy::safeWait) instead.",
                )
            )
        qwait_call = QWAIT_CALL_RE.search(code)
        if qwait_call:
            raw_arg = qwait_call.group(1).strip()
            if not re.fullmatch(r"\d+", raw_arg):
                if not _has_reasoned_timing_marker(comment_lines, index, index):
                    findings.append(
                        Finding(
                            "qwait-nonliteral-arg",
                            path,
                            line_no,
                            "Non-literal QTest::qWait(...) hides sleep durations from lint "
                            "enforcement. Use event-driven synchronization or add "
                            "'// lint-allow: test-timing -- <reason>'.",
                        )
                    )
            else:
                if int(raw_arg) > MAX_QWAIT_MS and not _has_timing_marker(original):
                    findings.append(
                        Finding(
                            "long-qwait",
                            path,
                            line_no,
                            f"QTest::qWait above {MAX_QWAIT_MS} ms compensates for "
                            "non-deterministic dispatch; observe the completion signal "
                            "instead, or add '// lint-allow: test-timing' with a reason.",
                        )
                    )
            if index in lines_in_while and not _has_reasoned_timing_marker(
                comment_lines, index, index
            ):
                findings.append(
                    Finding(
                        "qwait-in-polling-loop",
                        path,
                        line_no,
                        "Avoid QTest::qWait(...) inside while polling loops; use "
                        "signal-driven QEventLoop, SafeQSignalSpy::safeWait, or shared "
                        "waitUiState(), or add '// lint-allow: test-timing -- <reason>'.",
                    )
                )
        if UNCHECKED_WAIT_RE.search(code):
            cont = prev_nonempty.rstrip()
            is_continuation = cont.endswith(("(", "&&", "||", "=", ",", "?", ":", "return"))
            if not is_continuation and not _has_reasoned_timing_marker(
                comment_lines, index, index
            ):
                findings.append(
                    Finding(
                        "unchecked-wait-call",
                        path,
                        line_no,
                        "Do not discard the boolean result of waitUiState/waitFor/"
                        "pumpEventsUntil/safeWait; assert it with REQUIRE(...) so "
                        "timeouts fail immediately.",
                    )
                )
        # Short outer async timeouts (3-arg wait_for, tryAcquire, safeWait).
        short_ms: int | None = None
        wf_m = WAIT_FOR_PRED_SHORT_RE.search(code)
        if wf_m is not None:
            if wf_m.group("chrono_val") is not None:
                val = int(wf_m.group("chrono_val"))
                short_ms = val * 1000 if wf_m.group("chrono_unit") == "seconds" else val
            else:
                val = int(wf_m.group("lit_val"))
                short_ms = val * 1000 if wf_m.group("lit_unit") == "s" else val
        else:
            ta_m = TRY_ACQUIRE_SHORT_RE.search(code)
            if ta_m is not None:
                short_ms = int(ta_m.group(1))
            else:
                sw_m = SAFE_WAIT_SHORT_RE.search(code)
                if sw_m is not None:
                    short_ms = int(sw_m.group(1))
        if (
            short_ms is not None
            and 0 < short_ms <= SHORT_ASYNC_TIMEOUT_MS
            and not _has_reasoned_timing_marker(comment_lines, index, index)
        ):
            findings.append(
                Finding(
                    "short-async-timeout",
                    path,
                    line_no,
                    f"Short outer async timeout ({short_ms} ms <= {SHORT_ASYNC_TIMEOUT_MS} ms) "
                    "flakes under loaded sanitizer CI runners; use a generous deadlock "
                    "bound (>= 5 s / kAsyncCompletionTimeoutMs) or add "
                    "'// lint-allow: test-timing -- <reason>'.",
                )
            )
        if code.strip():
            prev_nonempty = code
        if THREAD_SLEEP_RE.search(code) and not _has_timing_marker(original):
            findings.append(
                Finding(
                    "thread-sleep-in-tests",
                    path,
                    line_no,
                    "Raw thread sleeps in tests are hope-waits; gate on a semantic "
                    "condition, or add '// lint-allow: test-timing' with a reason.",
                )
            )
        if SPIN_DRAIN_RE.search(code) and not _has_timing_marker(original):
            findings.append(
                Finding(
                    "spin-drain-loop",
                    path,
                    line_no,
                    "Iteration-bounded event drains outrun asynchronous delivery on "
                    "loaded runners; bound by wall-clock with QElapsedTimer (see "
                    "pumpEventsUntil in adb_smart_socket_*_test.cpp), or add "
                    "'// lint-allow: test-timing' with a reason.",
                )
            )
        double_check = DOUBLE_CHECK_WHILE_RE.search(code)
        if double_check:
            predicate_name = double_check.group(1)
            trailing_return = re.compile(
                rf"\breturn\s+{re.escape(predicate_name)}\s*\(\s*\)\s*;"
            )
            lookahead_end = min(index + 9, len(stripped))
            for follow in range(index + 1, lookahead_end):
                if trailing_return.search(stripped[follow]) and not _has_timing_marker(
                    original_lines[follow] if follow < len(original_lines) else ""
                ):
                    findings.append(
                        Finding(
                            "double-checked-predicate",
                            path,
                            follow + 1,
                            f"Trailing `return {predicate_name}();` re-reads volatile "
                            "state after the while loop already observed it true; "
                            "evaluate once per iteration and return the observed "
                            "value, or add '// lint-allow: test-timing' with a reason.",
                        )
                    )
                    break
        if KLOGG_PERF_BUDGET_RE.search(code) and not code.lstrip().startswith("#"):
            # Preprocessor lines are the macro's own #define/#undef, not a
            # call site.
            _, budget_span_end = _assertion_span(stripped, index)
            if not _span_has_perf_marker(comment_lines, index, budget_span_end):
                findings.append(
                    Finding(
                        "perf-budget-unmarked",
                        path,
                        line_no,
                        "KLOGG_CHECK_PERF_BUDGET never runs in CI: its expression is "
                        "skipped unless KLOGG_PERF_GATES=1 is set, and CI never sets "
                        "it. Add '// lint-allow: perf-budget -- <nonempty reason>' "
                        "within the assertion span, and keep "
                        "the property covered in CI -- a genuine speed budget belongs "
                        "to scripts/run_perf_gates.py, while a correctness or liveness "
                        "property (which thread ran the work, which timeout reached "
                        "the lock) must be asserted deterministically instead.",
                    )
                )
        if ASSERT_RE.search(code):
            logical, span_end = _assertion_span(stripped, index)
            is_budget = (
                ELAPSED_BUDGET_RE.search(logical) is not None
                or _is_chrono_budget(logical)
            )
            if is_budget and not _is_negated_assertion(logical):
                if not _span_has_perf_marker(comment_lines, index, span_end):
                    findings.append(
                        Finding(
                            "perf-budget-assertion",
                            path,
                            line_no,
                            "Wall-clock budget assertions are performance gates; add "
                            "'// lint-allow: perf-budget -- <nonempty reason>' within "
                            "the assertion span and tag the case '[.perf]' "
                            "so CI never gates on runner speed.",
                        )
                    )
                elif not _enclosing_case_has_perf_tag(uncommented, index):
                    findings.append(
                        Finding(
                            "perf-budget-needs-perf-tag",
                            path,
                            line_no,
                            "Perf-budget assertion must live in a Catch2 case tagged "
                            "'[.perf]' so the default CI test run excludes it.",
                        )
                    )
    return findings


def iter_test_sources(paths: Iterable[Path]) -> Iterable[Path]:
    for root in paths:
        if root.is_file() and (_is_test_source(root) or _is_python_test_source(root)):
            yield root
            continue
        if not root.is_dir():
            continue
        for candidate in sorted(root.rglob("*")):
            if candidate.is_file() and (
                _is_test_source(candidate) or _is_python_test_source(candidate)
            ):
                yield candidate


def scan_repository(root: Path, paths: Iterable[str] = ("tests",)) -> list[Finding]:
    roots = [root / relative for relative in paths]
    findings: list[Finding] = []
    for source in iter_test_sources(roots):
        findings.extend(check_text(source.read_text(encoding="utf-8"), source))
    return findings


def parse_args() -> argparse.Namespace:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--paths",
        nargs="+",
        default=["tests"],
        help="Directories or files to scan (default: tests).",
    )
    return parser.parse_args()


def main() -> int:
    args = parse_args()
    repo_root = Path(__file__).resolve().parents[1]
    findings = scan_repository(repo_root, args.paths)
    for finding in findings:
        print(f"[{finding.rule}] {finding.path}:{finding.line}: {finding.message}")
    if findings:
        print(f"Found {len(findings)} test-determinism issue(s).")
        return 1
    print("OK: no test-determinism issues found.")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
