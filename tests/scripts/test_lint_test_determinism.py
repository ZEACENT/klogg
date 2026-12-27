from __future__ import annotations

import sys
import unittest
from pathlib import Path


REPO_ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(REPO_ROOT / "scripts"))

import lint_test_determinism as lint


def scan(text, name="tests/unit/example_test.cpp"):
    return lint.check_text(text, Path(name))


class QTestSleepRuleTest(unittest.TestCase):
    def test_qsleep_is_flagged(self):
        findings = scan('QTest::qSleep( 100 );')
        self.assertEqual([f.rule for f in findings], ["qsleep-in-tests"])

    def test_qsleep_marker_does_not_help(self):
        findings = scan('QTest::qSleep( 100 ); // lint-allow: test-timing')
        self.assertEqual([f.rule for f in findings], ["qsleep-in-tests"])

    def test_qwait_is_not_qsleep(self):
        findings = scan('QTest::qWait( 100 );')
        self.assertEqual(findings, [])


class LongQwaitRuleTest(unittest.TestCase):
    def test_qwait_above_threshold_is_flagged(self):
        for snippet in ('QTest::qWait( 2000 );', 'QTest::qWait( 500 );'):
            findings = scan(snippet)
            self.assertEqual([f.rule for f in findings], ["long-qwait"], snippet)

    def test_qwait_at_threshold_is_allowed(self):
        self.assertEqual(scan('QTest::qWait( 250 );'), [])
        self.assertEqual(scan('QTest::qWait( 20 );'), [])

    def test_marked_long_qwait_is_allowed(self):
        self.assertEqual(
            scan('QTest::qWait( 1200 ); // lint-allow: test-timing'), []
        )

    def test_legacy_platform_fragile_marker_is_accepted(self):
        self.assertEqual(
            scan('QTest::qWait( 1200 ); // lint-allow: platform-fragile'), []
        )

    def test_non_literal_qwait_is_flagged_without_reasoned_allowance(self):
        findings = scan('QTest::qWait( pollMs );')
        self.assertEqual([f.rule for f in findings], ["qwait-nonliteral-arg"])
        self.assertEqual(
            scan('QTest::qWait( pollMs ); // lint-allow: test-timing -- dynamic pacing under test'),
            [],
        )
        for bad_allowance in (
            'QTest::qWait( pollMs ); // lint-allow: test-timing',
            'QTest::qWait( pollMs ); // lint-allow: test-timing --',
            'const char* s = "// lint-allow: test-timing -- spoof";\nQTest::qWait( pollMs );',
        ):
            self.assertEqual(
                [f.rule for f in scan(bad_allowance)],
                ["qwait-nonliteral-arg"],
                bad_allowance,
            )

    def test_qwait_inside_comment_is_not_flagged(self):
        self.assertEqual(scan('// QTest::qWait( 2000 );'), [])
        self.assertEqual(scan('/* QTest::qWait( 2000 ); */'), [])

    def test_qwait_inside_string_literal_is_not_flagged(self):
        self.assertEqual(scan('const char* s = "QTest::qWait( 2000 )";'), [])


class ThreadSleepRuleTest(unittest.TestCase):
    def test_thread_sleeps_are_flagged(self):
        for snippet in (
            'QThread::sleep( 2 );',
            'QThread::msleep( 200 );',
            'QThread::usleep( 50 );',
            'std::this_thread::sleep_for( std::chrono::milliseconds( 10 ) );',
        ):
            findings = scan(snippet)
            self.assertEqual(
                [f.rule for f in findings], ["thread-sleep-in-tests"], snippet
            )

    def test_marked_thread_sleep_is_allowed(self):
        self.assertEqual(
            scan('QThread::msleep( 250 ); // lint-allow: test-timing'), []
        )

    def test_sleep_lookalikes_are_allowed(self):
        self.assertEqual(scan('worker.msleep( 5 );'), [])
        self.assertEqual(scan('harness.sleep_for( 1 );'), [])


class SpinDrainRuleTest(unittest.TestCase):
    def test_iteration_bounded_drain_is_flagged(self):
        for snippet in (
            'for ( int iteration = 0; iteration < 10000 && !predicate(); ++iteration ) {',
            'for ( int attempt = 0; attempt < 10000 && !ready(); ++attempt ) {',
            'for ( int iteration = 0; !predicate() && iteration < 10000; ++iteration ) {',
        ):
            findings = scan(snippet)
            self.assertEqual([f.rule for f in findings], ["spin-drain-loop"], snippet)

    def test_marked_spin_drain_is_allowed(self):
        self.assertEqual(
            scan(
                'for ( int i = 0; i < 10000 && !pred(); ++i ) { // lint-allow: test-timing'
            ),
            [],
        )

    def test_time_bounded_drain_is_allowed(self):
        text = (
            'QElapsedTimer guard;\n'
            'guard.start();\n'
            'while ( !predicate() && guard.elapsed() < DrainTimeoutMs ) {\n'
            '    QCoreApplication::processEvents( QEventLoop::AllEvents, 1 );\n'
            '}\n'
        )
        self.assertEqual(scan(text), [])

    def test_small_iteration_caps_are_allowed(self):
        self.assertEqual(
            scan('for ( int i = 0; i < 100 && !pred(); ++i ) {'), []
        )


class DoubleCheckedPredicateRuleTest(unittest.TestCase):
    def test_trailing_predicate_recheck_is_flagged(self):
        text = (
            'while ( !predicate() && timer.elapsed() < timeoutMs ) {\n'
            '    QCoreApplication::processEvents( QEventLoop::AllEvents, 10 );\n'
            '}\n'
            'return predicate();\n'
        )
        findings = scan(text)
        self.assertEqual(
            [(f.rule, f.line) for f in findings], [("double-checked-predicate", 4)]
        )

    def test_single_evaluation_is_allowed(self):
        text = (
            'while ( timer.elapsed() < timeoutMs ) {\n'
            '    if ( predicate() ) {\n'
            '        return true;\n'
            '    }\n'
            '    QCoreApplication::processEvents( QEventLoop::AllEvents, 10 );\n'
            '}\n'
            'return predicate();\n'
        )
        self.assertEqual(scan(text), [])

    def test_marked_trailing_recheck_is_allowed(self):
        text = (
            'while ( !predicate() && timer.elapsed() < timeoutMs ) {\n'
            '    QCoreApplication::processEvents( QEventLoop::AllEvents, 10 );\n'
            '}\n'
            'return predicate(); // lint-allow: test-timing\n'
        )
        self.assertEqual(scan(text), [])

    def test_different_predicate_name_is_not_flagged(self):
        text = (
            'while ( !ready() && timer.elapsed() < timeoutMs ) {\n'
            '    pump();\n'
            '}\n'
            'return done();\n'
        )
        self.assertEqual(scan(text), [])


class UnicodeFilterFixtureRuleTest(unittest.TestCase):
    BAD = r'widget.searchFor( QStringLiteral( "ERROR\\w+" ) );'
    GOOD = r'widget.searchFor( QStringLiteral( "ERROR[a-z]+" ) );'
    RULE = "unicode-filter-fixture"

    def assert_flagged(self, text, line=1):
        self.assertEqual([(f.rule, f.line) for f in scan(text)], [(self.RULE, line)])

    def test_incident_and_single_file_equivalent_are_flagged(self):
        for text in (
            self.BAD,
            r'visitor.replaceSearch( QStringLiteral( "ERROR (\\w+)" ) );',
            r'widget->searchFor( "ERROR\\W*" );',
            r'widget.searchFor( QStringLiteral( R"query(ERROR\w{1,})query" ) );',
        ):
            with self.subTest(text=text):
                self.assert_flagged(text)

    def test_ascii_and_bounded_or_escaped_word_classes_are_allowed(self):
        for text in (
            self.GOOD,
            r'widget.searchFor( QStringLiteral( "ERROR\\w{1,8}" ) );',
            r'widget.searchFor( QStringLiteral( "ERROR\\\\w+" ) );',
            r'widget.searchFor( QStringLiteral( R"(ERROR\\w+)" ) );',
            r'widget.searchFor( QStringLiteral( R"(ERROR[\w+])" ) );',
            r'widget.searchFor( QStringLiteral( R"(ERROR\Q\w+\E)" ) );',
        ):
            with self.subTest(text=text):
                self.assertEqual(scan(text), [])

    def test_repeated_character_classes_containing_word_escapes_are_flagged(self):
        for text in (
            r'widget.searchFor( QStringLiteral( R"(ERROR[\w]+)" ) );',
            r'widget.searchFor( QStringLiteral( "ERROR[\\w]+" ) );',
            r'visitor.replaceSearch( QStringLiteral( R"(ERROR[A-Z\W]*)" ) );',
            r'widget.searchFor( QStringLiteral( R"(ERROR[^\w]{2,})" ) );',
            r'widget.searchFor( QStringLiteral( R"(ERROR[]\w]+)" ) );',
        ):
            with self.subTest(text=text):
                self.assert_flagged(text)

    def test_character_class_literals_bounded_repeats_and_unicode_allowance(self):
        for text in (
            r'widget.searchFor( QStringLiteral( R"(ERROR[\w+])" ) );',
            r'widget.searchFor( QStringLiteral( R"(ERROR[\w+]{1,3})" ) );',
            r'widget.searchFor( QStringLiteral( R"(ERROR[\\w]+)" ) );',
            r'widget.searchFor( QStringLiteral( R"(ERROR[\Q\w\E]+)" ) );',
            r'widget.searchFor( QStringLiteral( R"(ERROR[\Q]\w+\E]+)" ) );',
            r'widget.searchFor( QStringLiteral( R"(ERROR[\w]+)" ) );'
            ' // lint-allow: unicode-filter-regex -- Unicode classes are the contract.',
        ):
            with self.subTest(text=text):
                self.assertEqual(scan(text), [])

    def test_quick_find_and_direct_qt_matching_are_not_filter_compilation(self):
        for text in (
            r'pattern->changeSearchPattern( QStringLiteral( "ERROR \\w+" ), false, true, false );',
            r'QRegularExpression expression{ QStringLiteral( "ERROR\\w+" ) };',
            r'widget.searchForward( QStringLiteral( "ERROR\\w+" ) );',
        ):
            with self.subTest(text=text):
                self.assertEqual(scan(text), [])

    def test_comments_and_literal_call_lookalikes_are_ignored(self):
        for text in (
            "// " + self.BAD,
            "/* " + self.BAD + " */",
            'const auto example = R"example(' + self.BAD + ')example";',
        ):
            with self.subTest(text=text):
                self.assertEqual(scan(text), [])

    def test_multiline_concatenated_literals_are_one_query(self):
        text = '\nwidget.searchFor(\n    QStringLiteral( "ERROR"\n                    "\\\\w" "+" ) );\n'
        self.assert_flagged(text, line=2)

    def test_intentional_unicode_needs_a_real_comment_and_reason(self):
        marker = "// lint-allow: unicode-filter-regex -- Unicode word semantics are under test."
        self.assertEqual(scan(self.BAD + " " + marker), [])
        multiline = 'widget.searchFor(\n    QStringLiteral( "ERROR\\\\w+" )\n); ' + marker
        self.assertEqual(scan(multiline), [])
        for suffix in (
            "// lint-allow: unicode-filter-regex",
            "// lint-allow: unicode-filter-regex --",
            "// lint-allow: unicode-filter-regex --   ",
            "// lint-allow: test-timing",
            'const auto fake = "' + marker + '";',
        ):
            with self.subTest(suffix=suffix):
                self.assert_flagged(self.BAD + " " + suffix)
        self.assert_flagged(marker + "\n" + self.BAD, line=2)
        self.assert_flagged(
            r'widget.searchFor( QStringLiteral( "ERROR\\w+ // lint-allow: unicode-filter-regex -- fake" ) );'
        )

    def test_unclosed_call_does_not_turn_a_later_marker_into_an_allowance(self):
        self.assert_flagged(
            'widget.searchFor( QStringLiteral( "ERROR\\\\w+" );\n'
            '// lint-allow: unicode-filter-regex -- belongs to some other call\n'
        )

    def test_real_filter_fixtures_reject_reintroducing_the_incident(self):
        for relative, old, replacement in (
            ("tests/ui/foldercrawler_test.cpp", r'"ERROR\\w+"', '"ERROR[a-z]+"'),
            ("tests/ui/crawlerwidget_test.cpp", r'"ERROR (\\w+)"', '"ERROR ([a-z]+)"'),
        ):
            with self.subTest(path=relative):
                text = (REPO_ROOT / relative).read_text()
                good = text.replace(old, replacement)
                self.assertIn(replacement, good)
                self.assertFalse(any(f.rule == self.RULE for f in scan(good, relative)))
                for unsafe in (old, old.replace(r"\\w+", r"[\\w]+")):
                    mutant = good.replace(replacement, unsafe, 1)
                    self.assertTrue(any(f.rule == self.RULE for f in scan(mutant, relative)))


class PerfBudgetRuleTest(unittest.TestCase):
    CASE = 'TEST_CASE( "fast path", "[.perf]" )\n{\n%s\n}\n'

    def test_elapsed_budget_assertion_is_flagged(self):
        findings = scan(self.CASE % 'CHECK( elapsedMs < 200 );')
        self.assertIn("perf-budget-assertion", [f.rule for f in findings])

    def test_marked_budget_in_tagged_case_is_allowed(self):
        findings = scan(
            self.CASE % 'CHECK( elapsedMs < 200 ); // lint-allow: perf-budget -- Local speed budget.'
        )
        self.assertEqual(findings, [])

    def test_budget_outside_perf_tagged_case_is_flagged(self):
        text = (
            'TEST_CASE( "fast path", "[capture]" )\n{\n'
            'CHECK( elapsedMs < 200 ); // lint-allow: perf-budget -- Local speed budget.\n}\n'
        )
        findings = scan(text)
        self.assertEqual([f.rule for f in findings], ["perf-budget-needs-perf-tag"])

    def test_deadline_loop_condition_is_not_a_budget(self):
        text = (
            'while ( !predicate() && deadline.elapsed() < MaxWaitMs ) {\n'
            '    pump();\n'
            '}\n'
        )
        self.assertEqual(scan(text), [])

    def test_chrono_budget_assertion_is_flagged(self):
        findings = scan(self.CASE % 'CHECK( shutdownElapsed < std::chrono::milliseconds( 500 ) );')
        self.assertIn("perf-budget-assertion", [f.rule for f in findings])

    def test_timer_call_budget_assertion_is_flagged(self):
        findings = scan(self.CASE % 'CHECK( timer.elapsed() < 100 );')
        self.assertIn("perf-budget-assertion", [f.rule for f in findings])

    def test_chrono_now_diff_budget_assertion_is_flagged(self):
        findings = scan(
            self.CASE
            % 'CHECK( std::chrono::steady_clock::now() - started < limit );'
        )
        self.assertIn("perf-budget-assertion", [f.rule for f in findings])

    def test_chrono_now_diff_lower_bound_is_not_a_budget(self):
        findings = scan(
            self.CASE
            % 'CHECK( std::chrono::steady_clock::now() - started >= minimum );'
        )
        self.assertEqual(findings, [])

    def test_chrono_cast_diff_budget_assertion_is_flagged(self):
        findings = scan(
            self.CASE
            % 'CHECK( std::chrono::duration_cast<std::chrono::milliseconds>('
              ' timer.now() - started ).count() < 200 );'
        )
        self.assertIn("perf-budget-assertion", [f.rule for f in findings])

    def test_chrono_cast_diff_lower_bound_is_not_a_budget(self):
        findings = scan(
            self.CASE
            % 'CHECK( std::chrono::duration_cast<std::chrono::milliseconds>('
              ' timer.now() - started ).count() >= 1 );'
        )
        self.assertEqual(findings, [])

    def test_line_wrapped_budget_assertion_is_flagged(self):
        text = (
            'TEST_CASE( "fast path", "[.perf]" )\n{\n'
            'REQUIRE(\n'
            '    bestElapsedMs\n'
            '    < 200 );\n'
            '}\n'
        )
        findings = scan(text)
        self.assertIn("perf-budget-assertion", [f.rule for f in findings])

    def test_line_wrapped_budget_with_marker_on_closing_line_is_allowed(self):
        text = (
            'TEST_CASE( "fast path", "[.perf]" )\n{\n'
            'REQUIRE(\n'
            '    bestElapsedMs\n'
            '    < 200 ); // lint-allow: perf-budget -- Local speed budget.\n'
            '}\n'
        )
        self.assertEqual(scan(text), [])

    def test_elapsed_lower_bound_is_not_a_budget(self):
        findings = scan(self.CASE % 'CHECK( timer.elapsed() >= 1 );')
        self.assertEqual(findings, [])

    def test_negated_elapsed_comparison_is_not_a_budget(self):
        # CHECK_FALSE( elapsed < minimum ) demands a *minimum* duration, so it
        # is a correctness assertion that must keep running in the default CI
        # run rather than being pushed behind a [.perf] tag.
        for snippet in (
            'CHECK_FALSE( timer.elapsed() < 50 );',
            'REQUIRE_FALSE( timer.elapsed() < 50 );',
            'CHECK_FALSE( std::chrono::steady_clock::now() - started < 50ms );',
        ):
            self.assertEqual(scan(self.CASE % snippet), [], snippet)


class PerfBudgetMacroRuleTest(unittest.TestCase):
    def test_unmarked_macro_call_site_is_flagged(self):
        findings = scan('KLOGG_CHECK_PERF_BUDGET( elapsedMs < 200 );')
        self.assertEqual([f.rule for f in findings], ["perf-budget-unmarked"])

    def test_marked_macro_call_site_is_allowed(self):
        self.assertEqual(
            scan(
                'KLOGG_CHECK_PERF_BUDGET( elapsedMs < 200 ); '
                '// lint-allow: perf-budget -- Local speed budget.'
            ),
            [],
        )

    def test_line_wrapped_macro_with_marker_is_allowed(self):
        text = (
            'KLOGG_CHECK_PERF_BUDGET(\n'
            '    elapsedMs\n'
            '    < 200 );  // lint-allow: perf-budget -- Local speed budget.\n'
        )
        self.assertEqual(scan(text), [])

    def test_macro_definition_is_not_a_call_site(self):
        text = (
            '#define KLOGG_CHECK_PERF_BUDGET( expr )\\\n'
            '    do {                                \\\n'
            '        CHECK( expr );                  \\\n'
            '    } while ( 0 )\n'
        )
        self.assertEqual(scan(text), [])

    def test_marker_does_not_silence_plain_budget_rule(self):
        # A marked plain assertion inside an untagged case still reports the
        # missing [.perf] tag.
        text = (
            'TEST_CASE( "fast path", "[capture]" )\n{\n'
            'CHECK( elapsedMs < 200 ); // lint-allow: perf-budget -- Local speed budget.\n}\n'
        )
        self.assertEqual([f.rule for f in scan(text)], ["perf-budget-needs-perf-tag"])


class PerfBudgetMarkerContractTest(unittest.TestCase):
    CASE = 'TEST_CASE( "fast path", "[.perf]" )\n{\n%s\n}\n'
    ASSERTIONS = (
        ("CHECK", "perf-budget-assertion"),
        ("KLOGG_CHECK_PERF_BUDGET", "perf-budget-unmarked"),
    )

    def assert_marker_findings(self, template, allowed=False):
        for assertion, rule in self.ASSERTIONS:
            with self.subTest(assertion=assertion, template=template):
                findings = scan(self.CASE % template.replace("ASSERT", assertion))
                self.assertEqual(
                    [finding.rule for finding in findings], [] if allowed else [rule]
                )

    def test_bare_marker_is_rejected(self):
        self.assert_marker_findings(
            'ASSERT( elapsedMs < 200 ); // lint-allow: perf-budget'
        )

    def test_empty_or_whitespace_reason_is_rejected(self):
        for reason in ("", " ", "\t  "):
            self.assert_marker_findings(
                'ASSERT( elapsedMs < 200 ); // lint-allow: perf-budget --' + reason
            )

    def test_reason_without_delimiter_is_rejected(self):
        self.assert_marker_findings(
            'ASSERT( elapsedMs < 200 ); // lint-allow: perf-budget local speed only'
        )

    def test_reason_cannot_be_borrowed_from_next_line(self):
        self.assert_marker_findings(
            'ASSERT( // lint-allow: perf-budget -- \t\n'
            '    elapsedMs < 200 ); // Local speed budget.'
        )

    def test_reasoned_marker_on_assertion_line_is_allowed(self):
        self.assert_marker_findings(
            'ASSERT( elapsedMs < 200 ); '
            '// lint-allow: perf-budget -- Local speed budget.',
            allowed=True,
        )

    def test_reasoned_marker_inside_multiline_assertion_is_allowed(self):
        self.assert_marker_findings(
            'ASSERT(\n'
            '    // lint-allow: perf-budget -- Local speed budget.\n'
            '    elapsedMs < 200 );',
            allowed=True,
        )

    def test_quoted_reason_is_allowed(self):
        self.assert_marker_findings(
            'ASSERT( elapsedMs < 200 ); '
            '// lint-allow: perf-budget -- "Fast" is local; CI checks completion.',
            allowed=True,
        )

    def test_unmatched_quote_in_comment_does_not_hide_marker(self):
        self.assert_marker_findings(
            '// This test\'s speed is local.\n'
            'ASSERT( elapsedMs < 200 ); '
            '// lint-allow: perf-budget -- It\'s a local speed budget.',
            allowed=True,
        )

    def test_string_literal_marker_is_rejected(self):
        self.assert_marker_findings(
            'ASSERT( elapsedMs < 200 ); '
            'const char* spoof = "// lint-allow: perf-budget -- Not a comment.";'
        )

    def test_raw_string_literal_marker_is_rejected(self):
        for literal in (
            'R"tag(// lint-allow: perf-budget -- Not a comment.)tag"',
            'R"tag(\n// lint-allow: perf-budget -- Not a comment.\n)tag"',
        ):
            self.assert_marker_findings(
                'ASSERT( elapsedMs < 200 && accepts( ' + literal + ' ) );'
            )

    def test_marker_outside_assertion_span_is_rejected(self):
        marker = '// lint-allow: perf-budget -- A different assertion.\n'
        assertion = 'ASSERT( elapsedMs < 200 );\n'
        self.assert_marker_findings(marker + assertion)
        self.assert_marker_findings(assertion + marker)

    def test_diagnostics_show_required_reason_format(self):
        for assertion, rule in self.ASSERTIONS:
            with self.subTest(assertion=assertion):
                findings = scan(self.CASE % f'{assertion}( elapsedMs < 200 );')
                self.assertEqual([finding.rule for finding in findings], [rule])
                self.assertIn(
                    '// lint-allow: perf-budget -- <nonempty reason>',
                    findings[0].message,
                )


class FixedProcessWaitTimeoutRuleTest(unittest.TestCase):
    def test_fixed_process_waits_and_default_wait_for_started_are_flagged(self):
        for snippet in (
            'child.waitForStarted( 5000 );',
            'child.waitForFinished( 30000 );',
            'child->waitForFinished( ChildTimeoutMs );',
            'child.waitForStarted();',
            'child.waitForFinished(\n    5000\n);',
        ):
            findings = scan(snippet)
            self.assertEqual(
                [f.rule for f in findings],
                ["fixed-process-wait-timeout"],
                snippet,
            )

    def test_os_event_probe_and_future_waits_are_allowed(self):
        for snippet in (
            'child.waitForStarted( -1 );',
            'child.waitForFinished( -1 );',
            'child.waitForFinished( 0 );',
            'future.waitForFinished();',
            'job->waitForFinished();',
        ):
            self.assertEqual(scan(snippet), [], snippet)

    def test_reasoned_timing_marker_allows_intentional_finite_timeout(self):
        self.assertEqual(
            scan(
                'child.waitForFinished( 5000 ); '
                '// lint-allow: test-timing -- fallback before kill()'
            ),
            [],
        )

    def test_unreasoned_or_spoofed_marker_is_rejected(self):
        for snippet in (
            'child.waitForFinished( 5000 ); // lint-allow: test-timing',
            'child.waitForFinished( 5000 ); // lint-allow: test-timing --',
            'const char* s = "// lint-allow: test-timing -- spoof";\nchild.waitForFinished( 5000 );',
        ):
            findings = scan(snippet)
            self.assertEqual(
                [f.rule for f in findings],
                ["fixed-process-wait-timeout"],
                snippet,
            )


class FixedSyncWaitTimeoutRuleTest(unittest.TestCase):
    def test_fixed_sync_waits_including_nested_expressions_are_flagged(self):
        for snippet in (
            'watcher.waitForIdleForTest( 5000 );',
            'watcher->waitForIdle( TimeoutMs );',
            'pool->waitForDone( 10000 );',
            'threadPool->waitForDone( remainingTimeMs( "pool", pass ) );',
            'pool->waitForDone(\n    5000\n);',
        ):
            findings = scan(snippet)
            self.assertEqual(
                [f.rule for f in findings],
                ["fixed-sync-wait-timeout"],
                snippet,
            )

    def test_event_driven_and_nonblocking_probe_waits_are_allowed(self):
        for snippet in (
            'watcher.waitUntilIdleForTest();',
            'watcher.waitForIdle();',
            'pool->waitForDone();',
            'pool->waitForDone( -1 );',
            'pool->waitForDone( 0 );',
        ):
            self.assertEqual(scan(snippet), [], snippet)

    def test_reasoned_timing_marker_allows_intentional_sync_timeout(self):
        self.assertEqual(
            scan(
                'threadPool->waitForDone( remainingTimeMs( "pool", pass ) ); '
                '// lint-allow: test-timing -- teardown timeout contract'
            ),
            [],
        )


class TestMacroGuardRuleTest(unittest.TestCase):
    def test_test_build_macro_guards_inside_tests_are_flagged(self):
        for snippet in (
            '#ifdef KLOGG_TESTS\nwatcher->waitUntilIdleForTest();\n#endif',
            '#ifdef KLOGG_TESTING\nwatcher->waitUntilIdleForTest();\n#endif',
            '#if defined( KLOGG_TESTS )\nfoo();\n#endif',
            '#ifndef KLOGG_TESTING\nfoo();\n#endif',
        ):
            findings = scan(snippet)
            self.assertEqual(
                [f.rule for f in findings],
                ["test-macro-guard-in-tests"],
                snippet,
            )

    def test_unrelated_test_macros_and_production_headers_are_allowed(self):
        self.assertEqual(scan('#ifdef KLOGG_TEST_ASAN\nfoo();\n#endif'), [])
        self.assertEqual(
            scan('#ifdef KLOGG_TESTS\nvoid helper();\n#endif', name="src/filewatch/include/filewatcher.h"),
            [],
        )


class QwaitInPollingLoopRuleTest(unittest.TestCase):
    def test_qwait_inside_while_loop_is_flagged(self):
        text = (
            'while ( timer.elapsed() < 5000 ) {\n'
            '    if ( ready() ) break;\n'
            '    QTest::qWait( 50 );\n'
            '}\n'
        )
        self.assertEqual([(f.rule, f.line) for f in scan(text)], [("qwait-in-polling-loop", 3)])

    def test_qwait_outside_while_loop_and_reasoned_allowance_are_allowed(self):
        self.assertEqual(scan('QTest::qWait( 50 );\n'), [])
        allowed = (
            'while ( timer.elapsed() < 5000 ) {\n'
            '    QTest::qWait( 5 ); // lint-allow: test-timing -- sustained throttle burst\n'
            '}\n'
        )
        self.assertEqual(scan(allowed), [])
        # Near miss: processEvents inside while loop is allowed.
        good = (
            'while ( timer.elapsed() < 5000 ) {\n'
            '    QCoreApplication::processEvents( QEventLoop::AllEvents | QEventLoop::WaitForMoreEvents, 10 );\n'
            '}\n'
        )
        self.assertEqual(scan(good), [])

    def test_spoofed_or_unreasoned_allowance_is_rejected(self):
        for suffix in (
            '// lint-allow: test-timing',
            '// lint-allow: test-timing --',
            'const char* s = "// lint-allow: test-timing -- spoof";',
        ):
            text = f'while ( running ) {{\n    QTest::qWait( 10 ); {suffix}\n}}\n'
            self.assertEqual([f.rule for f in scan(text)], ["qwait-in-polling-loop"], suffix)


class QwaitAfterZeroSingleshotRuleTest(unittest.TestCase):
    def test_zero_singleshot_followed_by_qwait_is_flagged(self):
        for snippet in (
            'QTimer::singleShot( 0, [ & ] { init(); } );\nQTest::qWait( 100 );\n',
            'QTimer::singleShot( 0, Qt::PreciseTimer, ui, func );\n\nQTest::qWait( 100 );\n',
        ):
            self.assertEqual(
                [f.rule for f in scan(snippet)],
                ["qwait-after-zero-singleshot"],
                snippet,
            )

    def test_good_event_loop_sync_and_nonzero_singleshot_are_allowed(self):
        good = (
            'QTimer::singleShot( 0, Qt::PreciseTimer, app, [ & ] { done = true; loop.quit(); } );\n'
            'if ( !done ) loop.exec();\n'
        )
        self.assertEqual(scan(good), [])
        # Near miss: non-zero timer or commented qWait.
        self.assertEqual(
            scan('QTimer::singleShot( 50, obj, fn );\nQTest::qWait( 100 );\n'),
            [],
        )
        self.assertEqual(
            scan('QTimer::singleShot( 0, obj, fn );\n// QTest::qWait( 100 );\n'),
            [],
        )

    def test_reasoned_allowance_permits_explicit_case_but_spoof_fails(self):
        self.assertEqual(
            scan(
                'QTimer::singleShot( 0, obj, fn );\n'
                'QTest::qWait( 100 ); // lint-allow: test-timing -- explicit timer test\n'
            ),
            [],
        )
        self.assertEqual(
            [f.rule for f in scan('QTimer::singleShot( 0, obj, fn );\nQTest::qWait( 100 ); // lint-allow: test-timing\n')],
            ["qwait-after-zero-singleshot"],
        )


class ShellSleepInFixtureRuleTest(unittest.TestCase):
    def test_shell_delay_commands_in_string_literals_are_flagged(self):
        for snippet in (
            'script.write( "echo ok\\nsleep 5\\n" );',
            'const auto cmd = QStringLiteral( "sleep 0.5; exit 0" );',
            'const auto win = QStringLiteral( "ping -n 4 127.0.0.1 > nul & exit /b 0" );',
            'const auto ps = QStringLiteral( "Start-Sleep -Seconds 2" );',
            'const auto bat = QStringLiteral( "timeout /t 3 /nobreak" );',
        ):
            self.assertEqual(
                [f.rule for f in scan(snippet)],
                ["shell-sleep-in-test-fixture"],
                snippet,
            )

    def test_good_replacements_and_near_misses_are_allowed(self):
        for snippet in (
            'script.write( "echo ok\\nread _eof\\n" );',
            'return { QStringLiteral( "sleep" ), { QStringLiteral( "60" ) } };',
            'const auto msg = QStringLiteral( "sleeping thread woke up" );',
            '// sleep 5 in a comment is not a fixture literal',
            'const auto ok = QStringLiteral( "sleep 0.5; exit 0" ); // lint-allow: test-timing -- explicit CLI fixture',
        ):
            self.assertEqual(scan(snippet), [], snippet)

    def test_unreasoned_marker_does_not_bypass(self):
        self.assertEqual(
            [f.rule for f in scan('const auto s = "sleep 5"; // lint-allow: test-timing')],
            ["shell-sleep-in-test-fixture"],
        )


class RawQSignalSpyWaitRuleTest(unittest.TestCase):
    def test_raw_qsignalspy_wait_is_flagged(self):
        text = (
            'QSignalSpy loadedSpy( &log, &LogData::loadingFinished );\n'
            'REQUIRE( loadedSpy.wait( 5000 ) );\n'
        )
        self.assertEqual([(f.rule, f.line) for f in scan(text)], [("raw-qsignalspy-wait", 2)])

    def test_safe_qsignalspy_and_count_only_raw_spy_are_allowed(self):
        self.assertEqual(
            scan('SafeQSignalSpy loadedSpy( &log, &LogData::loadingFinished );\n'
                 'REQUIRE( loadedSpy.safeWait( 5000 ) );\n'),
            [],
        )
        # Near miss: raw QSignalSpy that only inspects count() (never calls .wait()).
        self.assertEqual(
            scan('QSignalSpy changedSpy( &obj, &Obj::changed );\nCHECK( changedSpy.count() == 1 );\n'),
            [],
        )
        # Near miss: std::condition_variable::wait() is not QSignalSpy.
        self.assertEqual(
            scan('std::condition_variable cv;\ncv.wait( lock, pred );\n'),
            [],
        )


class UncheckedWaitCallRuleTest(unittest.TestCase):
    def test_discarded_wait_calls_are_flagged(self):
        for snippet in (
            'waitUiState( [ & ] { return ready(); } );',
            '(void)waitUiState( [ & ] { return ready(); } );',
            'waitFor( [ & ] { return done; } );',
            'pumpEventsUntil( [ & ] { return connected; } );',
            'spy.safeWait( 5000 );',
            '(void)stateSpy.wait( 3000 );',
        ):
            self.assertEqual(
                [f.rule for f in scan(snippet)],
                ["unchecked-wait-call"],
                snippet,
            )

    def test_checked_waits_and_void_waits_are_allowed(self):
        for snippet in (
            'REQUIRE(\n    waitUiState( [ & ] { return ready(); } )\n);',
            'REQUIRE( waitUiState( [ & ] { return ready(); } ) );',
            'const bool ok = waitUiState( [ & ] { return ready(); } );',
            'if ( !spy.safeWait( 5000 ) ) { return; }',
            'future.waitForFinished();',
            'changed.wait( lock, [ & ] { return done; } );',
            'waitFor( 1 );',
            'waitUiState( [ & ] { return ready(); } ); // lint-allow: test-timing -- best-effort cleanup',
        ):
            self.assertEqual(scan(snippet), [], snippet)


class ShortAsyncTimeoutRuleTest(unittest.TestCase):
    def test_short_outer_async_timeouts_are_flagged(self):
        for snippet in (
            'REQUIRE( changed.wait_for( lock, 250ms, [ & ] { return destroyed; } ) );',
            'REQUIRE( changed.wait_for( lock, 1s, [ & ] { return ready; } ) );',
            'REQUIRE( sem.tryAcquire( 1, 1000 ) );',
            'REQUIRE( spy.safeWait( 500 ) );',
            'while ( !done && deadline.elapsed() < 500 ) {\n    QCoreApplication::processEvents();\n}',
        ):
            self.assertEqual(
                [f.rule for f in scan(snippet)],
                ["short-async-timeout"],
                snippet,
            )

    def test_generous_bounds_and_non_predicate_slices_are_allowed(self):
        for snippet in (
            'REQUIRE( changed.wait_for( lock, 10s, [ & ] { return destroyed; } ) );',
            'REQUIRE( sem.tryAcquire( 1, 30000 ) );',
            'REQUIRE( spy.safeWait( 5000 ) );',
            'condition_.wait_for( lock, std::chrono::milliseconds{ 5 } );',
            'while ( !done && deadline.elapsed() < 10000 ) {\n    QCoreApplication::processEvents();\n}',
            'REQUIRE( spy.safeWait( 500 ) ); // lint-allow: test-timing -- testing short timeout contract',
            'KLOGG_CHECK_PERF_BUDGET( timer.elapsed() < 100 ); // lint-allow: perf-budget -- local perf check',
        ):
            self.assertEqual(scan(snippet), [], snippet)


class BusySpinYieldLoopRuleTest(unittest.TestCase):
    def test_process_events_plus_yield_loop_is_flagged(self):
        for yield_call in ('std::this_thread::yield();', 'QThread::yieldCurrentThread();'):
            text = (
                'while ( !done && deadline.elapsed() < 5000 ) {\n'
                '    QCoreApplication::processEvents();\n'
                f'    {yield_call}\n'
                '}\n'
            )
            self.assertEqual(
                [(f.rule, f.line) for f in scan(text)],
                [("busy-spin-yield-loop", 3)],
                yield_call,
            )

    def test_wait_for_more_events_and_non_qt_yield_are_allowed(self):
        good = (
            'while ( !done && deadline.elapsed() < 5000 ) {\n'
            '    QCoreApplication::processEvents( QEventLoop::AllEvents | QEventLoop::WaitForMoreEvents, 10 );\n'
            '}\n'
        )
        self.assertEqual(scan(good), [])
        # Near miss: pure thread spin without Qt processEvents is not a Qt UI spin loop.
        non_qt = (
            'while ( !ready.load() ) {\n'
            '    std::this_thread::yield();\n'
            '}\n'
        )
        self.assertEqual(scan(non_qt), [])


class PythonTestTimingFloorRuleTest(unittest.TestCase):
    def test_cmake_sleep_and_elapsed_floor_in_python_tests_are_flagged(self):
        bad_sleep = (
            'holder.write_text(\'execute_process(COMMAND "${CMAKE_COMMAND}" '
            + "-E " + "sleep 0.5)')\n"
        )
        self.assertEqual(
            [f.rule for f in scan(bad_sleep, name="tests/scripts/test_example.py")],
            ["python-test-timing-floor"],
        )
        bad_floor = "self.assertGreater" + "Equal(elapsed, 0.3)\n"
        self.assertEqual(
            [f.rule for f in scan(bad_floor, name="tests/scripts/test_example.py")],
            ["python-test-timing-floor"],
        )

    def test_good_barrier_python_test_and_reasoned_allowance_are_allowed(self):
        good = 'self.assertTrue(ready.exists())\nprocess.stdin.close()\n'
        self.assertEqual(scan(good, name="tests/scripts/test_example.py"), [])
        floor_call = "self.assertGreater" + "Equal(elapsed, 0.3)"
        allowed = floor_call + '  # lint-allow: test-timing -- explicit timer contract\n'
        self.assertEqual(scan(allowed, name="tests/scripts/test_example.py"), [])
        # Spoofed comment in string or unreasoned allowance is rejected.
        self.assertEqual(
            [f.rule for f in scan(floor_call + '  # lint-allow: test-timing\n',
                                  name="tests/scripts/test_example.py")],
            ["python-test-timing-floor"],
        )
        # Non-test python files are not flagged.
        self.assertEqual(
            scan(floor_call + '\n', name="scripts/helper.py"),
            [],
        )


class ScopeTest(unittest.TestCase):
    def test_non_test_files_are_not_scanned(self):
        self.assertEqual(
            scan('QTest::qSleep( 1 );', name="src/app/main.cpp"), []
        )

    def test_benchmark_files_are_not_scanned(self):
        self.assertEqual(
            scan('QThread::msleep( 5 );', name="benchmarks/foo.cpp"), []
        )


class RepoScanTest(unittest.TestCase):
    def test_real_call_site_with_reason_removed_is_flagged(self):
        path = REPO_ROOT / "tests/unit/adb_ui_transport_test.cpp"
        lines = path.read_text(encoding="utf-8").splitlines()
        call = 'KLOGG_CHECK_PERF_BUDGET( elapsed < 100 );'
        line_index = next(
            index for index, line in enumerate(lines) if call in line
        )
        lines[line_index] = lines[line_index].split("// lint-allow: perf-budget")[0]
        lines[line_index] += '// lint-allow: perf-budget'
        findings = lint.check_text("\n".join(lines), path)
        self.assertIn(
            ("perf-budget-unmarked", line_index + 1),
            [(finding.rule, finding.line) for finding in findings],
        )

    def test_real_tree_mutation_triggers_new_guardrails(self):
        path = REPO_ROOT / "tests/ui/logdata_test.cpp"
        text = path.read_text(encoding="utf-8")
        mutated = text.replace(
            "REQUIRE( waitUiState( [ &logData ] { return logData.getNbLine() == 200_lcount; } ) );",
            "waitUiState( [ &logData ] { return logData.getNbLine() == 200_lcount; } );",
            1,
        )
        self.assertNotEqual(mutated, text)
        self.assertIn(
            "unchecked-wait-call",
            [f.rule for f in lint.check_text(mutated, path)],
        )

        py_path = REPO_ROOT / "tests/scripts/test_apply_git_patch.py"
        py_text = py_path.read_text(encoding="utf-8")
        py_mutated = py_text + "\n        self.assertGreater" + "Equal(elapsed, 0.3)\n"
        self.assertIn(
            "python-test-timing-floor",
            [f.rule for f in lint.check_text(py_mutated, py_path)],
        )

    def test_repository_tree_has_no_findings(self):
        findings = lint.scan_repository(REPO_ROOT)
        self.assertEqual(
            findings,
            [],
            msg="\n".join(str(f) for f in findings),
        )


if __name__ == "__main__":
    unittest.main()
