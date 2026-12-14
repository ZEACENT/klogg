import re
import sys
import unittest
from pathlib import Path


REPO_ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(REPO_ROOT / "scripts"))

import lint_platform_fragile as lint


def check(text, name="foldersearchengine_test.cpp"):
    return lint._check_vectorscan_capability_assertion(text, Path(name))


class QtryVerifyMacroPatternTest(unittest.TestCase):
    def test_all_qtry_verify_variants_are_flagged(self):
        pattern = next(
            item for item in lint.PATTERNS if item["name"] == "qtry-verify-macro"
        )["regex"]
        self.assertIsNotNone(pattern.search("QTRY_VERIFY( ready );"))
        self.assertIsNotNone(
            pattern.search("QTRY_VERIFY_WITH_TIMEOUT( ready, AsyncWaitTimeoutMs );")
        )
        self.assertIsNotNone(pattern.search("QTRY_VERIFY_FUTURE_VARIANT( ready );"))

    def test_similarly_named_helpers_are_allowed(self):
        pattern = next(
            item for item in lint.PATTERNS if item["name"] == "qtry-verify-macro"
        )["regex"]
        self.assertIsNone(pattern.search("waitForQtCondition( ready );"))
        self.assertIsNone(pattern.search("QTRY_COMPARE( actual, expected );"))


class KnownCompletionEventPollingTest(unittest.TestCase):
    def check(self, text, name="tests/ui/foldercrawler_test.cpp"):
        return lint._check_known_completion_event_polling(text, Path(name))

    def test_folder_file_open_predicate_polling_is_flagged(self):
        text = """\
TEST_CASE( "large async open", "[folder]" )
{
    widget.selectResultRow( 1_lnum );
    REQUIRE( waitFor( [ & ] { return widget.currentMainFilePath() == a; } ) );
}
"""
        findings = self.check(text)
        self.assertEqual(len(findings), 1)
        self.assertEqual(findings[0][0], 4)

    def test_folder_file_open_fixed_wait_is_flagged(self):
        text = """\
TEST_CASE( "large async open", "[folder]" )
{
    widget.selectResultRow( 1_lnum );
    QTest::qWait( 200 );
    REQUIRE( widget.currentMainFilePath() == a );
}
"""
        findings = self.check(text)
        self.assertEqual(len(findings), 1)
        self.assertEqual(findings[0][0], 4)

    def test_pointer_wait_ui_state_and_statement_predicates_are_flagged(self):
        pointer = """\
TEST_CASE( "pointer async open", "[folder]" )
{
    widget->selectResultRow( 1_lnum );
    REQUIRE( waitUiState( [ & ] { return widget->currentMainFilePath() == a; } ) );
}
"""
        self.assertEqual(len(self.check(pointer)), 1)
        filtered_view = """\
TEST_CASE( "filtered result async open", "[folder]" )
{
    folderWidget->filteredView()->selectAndDisplayLine( 2_lnum );
    REQUIRE( waitUiState( [ & ] { return folderWidget->currentMainFilePath() == a; } ) );
}
"""
        self.assertEqual(len(self.check(filtered_view)), 1)
        statement = """\
TEST_CASE( "prepared async open", "[folder]" )
{
    widget.selectResultRow( 1_lnum );
    REQUIRE( waitFor( [ & ] { prepare(); return widget.currentMainFilePath() == a; } ) );
}
"""
        self.assertEqual(len(self.check(statement)), 1)

    def test_direct_path_assertion_without_completion_is_flagged(self):
        text = """\
TEST_CASE( "uncached async open", "[folder]" )
{
    widget.selectResultRow( 1_lnum );
    REQUIRE( widget.currentMainFilePath() == a );
}
"""
        self.assertEqual(len(self.check(text)), 1)

    def test_path_assertion_operand_shapes_are_all_flagged(self):
        literal = """\
TEST_CASE( "literal path", "[folder]" )
{
    widget.selectResultRow( 1_lnum );
    REQUIRE( widget.currentMainFilePath() == "some/path" );
}
"""
        reversed_order = """\
TEST_CASE( "reversed path", "[folder]" )
{
    widget.selectResultRow( 1_lnum );
    REQUIRE( expectedPath == widget.currentMainFilePath() );
}
"""
        call_operand = """\
TEST_CASE( "call operand", "[folder]" )
{
    widget.selectResultRow( 1_lnum );
    REQUIRE( widget.currentMainFilePath() == dir.filePath( "a.log" ) );
}
"""
        self.assertEqual(len(self.check(literal)), 1)
        self.assertEqual(len(self.check(reversed_order)), 1)
        self.assertEqual(len(self.check(call_operand)), 1)

    def test_cross_receiver_selection_does_not_hide_the_wait(self):
        text = """\
TEST_CASE( "two widgets", "[folder]" )
{
    a.selectResultRow( 1_lnum );
    b.selectResultRow( 1_lnum );
    REQUIRE( waitFor( [ & ] { return a.currentMainFilePath() == pathA; } ) );
}
"""
        findings = self.check(text)
        self.assertEqual(len(findings), 1)
        self.assertEqual(findings[0][0], 5)

    def test_poll_after_observed_completion_is_allowed(self):
        text = """\
TEST_CASE( "grace poll", "[folder]" )
{
    SafeQSignalSpy completed( &widget, &FolderCrawlerWidget::mainViewFileChanged );
    widget.selectResultRow( 1_lnum );
    REQUIRE( completed.safeWait( 30000 ) );
    REQUIRE( waitFor( [ & ] { return widget.currentMainFilePath() == a; } ) );
}
"""
        self.assertEqual(self.check(text), [])

    def test_unrelated_wait_does_not_become_path_polling(self):
        text = """\
TEST_CASE( "separate wait", "[folder]" )
{
    SafeQSignalSpy completed{ &widget, &FolderCrawlerWidget::mainViewFileChanged };
    widget.selectResultRow( 1_lnum );
    REQUIRE( waitFor( [ & ] { return layoutReady; } ) );
    REQUIRE( completed.safeWait( 30000 ) );
    QTest::qWait( 200 );
    REQUIRE( widget.currentMainFilePath() == a );
}
"""
        self.assertEqual(self.check(text), [])

    def test_semantic_signal_wait_and_post_completion_grace_are_allowed(self):
        text = """\
TEST_CASE( "large async open", "[folder]" )
{
    SafeQSignalSpy completed( &widget, &FolderCrawlerWidget::mainViewFileChanged );
    widget.selectResultRow( 1_lnum );
    REQUIRE( completed.safeWait( 30000 ) );
    QTest::qWait( 200 );
    REQUIRE( widget.currentMainFilePath() == a );
}
"""
        self.assertEqual(self.check(text), [])

        brace_initialized = text.replace(
            "completed( &widget, &FolderCrawlerWidget::mainViewFileChanged )",
            "completed{ &widget, &FolderCrawlerWidget::mainViewFileChanged }",
        )
        self.assertEqual(self.check(brace_initialized), [])

    def test_wrong_or_unasserted_completion_spy_does_not_allow_grace_wait(self):
        wrong_sender = """\
TEST_CASE( "wrong sender", "[folder]" )
{
    SafeQSignalSpy completed( &otherWidget, &FolderCrawlerWidget::mainViewFileChanged );
    widget.selectResultRow( 1_lnum );
    REQUIRE( completed.safeWait( 30000 ) );
    QTest::qWait( 200 );
    REQUIRE( widget.currentMainFilePath() == a );
}
"""
        self.assertEqual(len(self.check(wrong_sender)), 1)
        unasserted = """\
TEST_CASE( "unasserted completion", "[folder]" )
{
    SafeQSignalSpy completed( &widget, &FolderCrawlerWidget::mainViewFileChanged );
    widget.selectResultRow( 1_lnum );
    completed.safeWait( 30000 );
    QTest::qWait( 200 );
    REQUIRE( widget.currentMainFilePath() == a );
}
"""
        self.assertEqual(len(self.check(unasserted)), 1)

    def test_synchronous_same_file_assertion_is_allowed(self):
        text = """\
TEST_CASE( "same file jump", "[folder]" )
{
    REQUIRE( widget.currentMainFilePath() == a );
    widget.selectResultRow( 2_lnum );
    REQUIRE( widget.currentMainFilePath() == a );
}
"""
        self.assertEqual(self.check(text), [])

    def test_catch_case_boundaries_and_long_sequences_are_handled(self):
        separate_cases = """\
SCENARIO( "first", "[folder]" )
{
    widget.selectResultRow( 1_lnum );
}
SCENARIO( "second", "[folder]" )
{
    REQUIRE( waitFor( [ & ] { return widget.currentMainFilePath() == a; } ) );
}
"""
        self.assertEqual(self.check(separate_cases), [])
        long_gap = (
            'TEST_CASE( "long", "[folder]" )\n{\n'
            "    widget.selectResultRow( 1_lnum );\n"
            + "    doUnrelatedWork();\n" * 150
            + "    REQUIRE( waitFor( [ & ] { return widget.currentMainFilePath() == a; } ) );\n}\n"
        )
        self.assertEqual(len(self.check(long_gap)), 1)

    def test_deadlock_timer_and_unrelated_waits_are_allowed(self):
        text = """\
TEST_CASE( "bounded event loop", "[async]" )
{
    QEventLoop loop;
    QTimer timeout;
    QObject::connect( &timeout, &QTimer::timeout, &loop, &QEventLoop::quit );
    QObject::connect( data, &LogData::loadingFinished, &loop, &QEventLoop::quit );
    timeout.start( 30000 );
    loop.exec();
    REQUIRE( waitFor( [ & ] { return unrelatedState; } ) );
}
"""
        self.assertEqual(self.check(text), [])

    def test_comments_strings_non_tests_and_incomplete_sequences_are_allowed(self):
        comments_and_strings = """\
// widget.selectResultRow( 1_lnum );
// REQUIRE( waitFor( [ & ] { return widget.currentMainFilePath() == a; } ) );
const auto example = R"cpp(widget.selectResultRow( 1_lnum );
QTest::qWait( 200 );
REQUIRE( widget.currentMainFilePath() == a );)cpp";
"""
        self.assertEqual(self.check(comments_and_strings), [])
        self.assertEqual(
            self.check(
                "widget.selectResultRow( 1_lnum );\n"
                "REQUIRE( waitFor( [ & ] { return widget.currentMainFilePath() == a; } ) );\n",
                name="src/ui/example.cpp",
            ),
            [],
        )
        self.assertEqual(
            self.check("widget.selectResultRow( 1_lnum );\nQTest::qWait( 200 );\n"),
            [],
        )

    def test_malformed_polling_sequence_fails_closed(self):
        text = """\
TEST_CASE( "malformed async open", "[folder]" )
{
    widget.selectResultRow( 1_lnum );
    REQUIRE( waitFor( [ & ] { return widget.currentMainFilePath() == a; } );
}
"""
        self.assertEqual(len(self.check(text)), 1)

    def test_allow_marker_suppresses_intentional_sequence(self):
        text = """\
TEST_CASE( "intentional timing", "[folder]" )
{
    widget.selectResultRow( 1_lnum );
    QTest::qWait( 200 ); // lint-allow: platform-fragile
    REQUIRE( widget.currentMainFilePath() == a );
}
"""
        self.assertEqual(self.check(text), [])

    def test_allow_marker_does_not_hide_a_later_completion_wait(self):
        text = """\
TEST_CASE( "mixed timing", "[folder]" )
{
    widget.selectResultRow( 1_lnum );
    QTest::qWait( 20 ); // lint-allow: platform-fragile -- input pacing
    QTest::qWait( 200 );
    REQUIRE( widget.currentMainFilePath() == a );
}
"""
        findings = self.check(text)
        self.assertEqual(len(findings), 1)
        self.assertEqual(findings[0][0], 5)

    def test_allow_marker_inside_a_literal_does_not_suppress(self):
        polling = """\
TEST_CASE( "string spoof", "[folder]" )
{
    widget.selectResultRow( 1_lnum );
    REQUIRE( waitFor( [ & ] { return widget.currentMainFilePath() == a; } ) ); const auto marker = "lint-allow: platform-fragile";
}
"""
        self.assertEqual(len(self.check(polling)), 1)
        fixed_wait = """\
TEST_CASE( "raw string spoof", "[folder]" )
{
    widget.selectResultRow( 1_lnum );
    QTest::qWait( 200 ); const auto marker = R"(lint-allow: platform-fragile)";
    REQUIRE( widget.currentMainFilePath() == a );
}
"""
        self.assertEqual(len(self.check(fixed_wait)), 1)

    def test_current_tree_is_clean_and_real_incident_mutation_is_rejected(self):
        path = REPO_ROOT / "tests" / "ui" / "foldercrawler_test.cpp"
        text = path.read_text(encoding="utf-8")
        self.assertEqual(self.check(text, name=str(path)), [])
        corrected_call = re.compile(
            r"(?m)^(?P<indent>\s*)selectResultRowAndWaitForFile\(\s*"
            r"widget\s*,\s*1_lnum\s*,\s*a\s*\);(?:\s*//[^\n]*)?$"
        )

        def restore_escaped_poll(match):
            indent = match.group("indent")
            return (
                f"{indent}widget.selectResultRow( 1_lnum );\n"
                f"{indent}REQUIRE( waitFor( [ & ]() {{ return "
                "widget.currentMainFilePath() == a; } ) );\n"
                f"{indent}QTest::qWait( 200 );"
            )

        mutated, replacements = corrected_call.subn(restore_escaped_poll, text, count=1)
        self.assertEqual(replacements, 1)
        self.assertGreaterEqual(len(self.check(mutated, name=str(path))), 1)


class QtSplitBehaviorCompatibilityPatternTest(unittest.TestCase):
    def test_qt_namespace_skip_empty_parts_is_flagged(self):
        pattern = next(
            item for item in lint.PATTERNS if item["name"] == "qt-5.12-split-behavior"
        )["regex"]
        self.assertIsNotNone(
            pattern.search(
                "const auto parts = value.split( QLatin1Char( ' ' ), Qt::SkipEmptyParts );"
            )
        )

    def test_qtcompat_split_behavior_is_allowed(self):
        pattern = next(
            item for item in lint.PATTERNS if item["name"] == "qt-5.12-split-behavior"
        )["regex"]
        self.assertIsNone(pattern.search("klogg::qtcompat::skipEmptyParts()"))


class WritableLiveQLockFileTest(unittest.TestCase):
    def check(self, text, name="tests/unit/example_test.cpp"):
        return lint._check_writable_reopen_of_live_qlockfile(text, Path(name))

    def test_write_reopen_before_unlock_is_flagged(self):
        text = (
            "QLockFile heldLock( lockPath );\n"
            "REQUIRE( heldLock.tryLock( 0 ) );\n"
            "QFile file( lockPath );\n"
            "REQUIRE( file.open( QIODevice::ReadWrite ) );\n"
            "heldLock.unlock();\n"
        )
        findings = self.check(text)
        self.assertEqual(len(findings), 1)
        self.assertEqual(findings[0][0], 3)

    def test_read_only_or_post_unlock_access_is_allowed(self):
        read_only = (
            "QLockFile heldLock( lockPath );\n"
            "heldLock.tryLock( 0 );\n"
            "QFile file( lockPath );\n"
            "file.open( QIODevice::ReadOnly );\n"
            "heldLock.unlock();\n"
        )
        self.assertEqual(self.check(read_only), [])
        post_unlock = (
            "QLockFile heldLock( lockPath );\n"
            "heldLock.tryLock( 0 );\n"
            "heldLock.unlock();\n"
            "QFile file( lockPath );\n"
            "file.open( QIODevice::WriteOnly );\n"
        )
        self.assertEqual(self.check(post_unlock), [])

    def test_current_supervisor_fixture_is_clean(self):
        path = REPO_ROOT / "tests" / "unit" / "adb_server_supervisor_test.cpp"
        self.assertEqual(
            self.check(path.read_text(encoding="utf-8"), name=str(path)), []
        )


class FolderEngineQSignalSpyTest(unittest.TestCase):
    def check(self, text, name="tests/unit/foldersearchengine_test.cpp"):
        return lint._check_folder_engine_qsignalspy(text, Path(name))

    def test_direct_spy_on_worker_signal_is_flagged(self):
        text = (
            "QSignalSpy snapshotSpy(\n"
            "    &engine, &FolderSearchEngine::folderSnapshotReady );\n"
        )
        findings = self.check(text)
        self.assertEqual(len(findings), 1)
        self.assertEqual(findings[0][0], 1)

    def test_queued_lambda_recorder_is_allowed(self):
        text = (
            "QObject::connect( &engine, &FolderSearchEngine::folderSnapshotReady, "
            "&engine, callback, Qt::QueuedConnection );\n"
        )
        self.assertEqual(self.check(text), [])

    def test_comments_and_non_test_code_are_ignored(self):
        comment = "// QSignalSpy spy( &engine, &FolderSearchEngine::searchFinished );\n"
        self.assertEqual(self.check(comment), [])
        self.assertEqual(
            self.check(
                "QSignalSpy spy( &engine, &FolderSearchEngine::searchFinished );\n",
                name="src/logdata/src/example.cpp",
            ),
            [],
        )

    def test_current_folder_engine_tests_are_clean(self):
        path = REPO_ROOT / "tests" / "unit" / "foldersearchengine_test.cpp"
        self.assertEqual(
            self.check(path.read_text(encoding="utf-8"), name=str(path)), []
        )


class IosCompletionNotifyLifetimeTest(unittest.TestCase):
    def check(self, text, name="tests/unit/ios_native_stream_worker_test.cpp"):
        return lint._check_ios_completion_notify_lifetime(text, Path(name))

    def test_completion_notify_after_unlock_is_flagged(self):
        text = (
            "{\n"
            "    std::lock_guard<std::mutex> lock( mutex );\n"
            "    destroyed = true;\n"
            "}\n"
            "changed.notify_all();\n"
        )
        findings = self.check(text)
        self.assertEqual(len(findings), 1)
        self.assertEqual(findings[0][0], 1)

    def test_completion_notify_under_lock_is_allowed(self):
        text = (
            "{\n"
            "    std::lock_guard<std::mutex> lock( mutex );\n"
            "    destroyed = true;\n"
            "    changed.notify_all();\n"
            "}\n"
        )
        self.assertEqual(self.check(text), [])

    def test_other_files_are_ignored(self):
        text = (
            "{ std::lock_guard<std::mutex> lock( mutex ); stopped = true; }\n"
            "changed.notify_all();\n"
        )
        self.assertEqual(self.check(text, name="tests/unit/other_test.cpp"), [])

    def test_current_native_ios_worker_tests_are_clean(self):
        path = REPO_ROOT / "tests" / "unit" / "ios_native_stream_worker_test.cpp"
        self.assertEqual(
            self.check(path.read_text(encoding="utf-8"), name=str(path)), []
        )


class QFileInfoDirectIncludeTest(unittest.TestCase):
    def check(self, text, name="src/utils/src/platform_files.cpp"):
        return lint._check_qfileinfo_direct_include(text, Path(name))

    def test_platform_guarded_use_without_include_is_flagged(self):
        text = (
            "#include <QFile>\n"
            "#if defined( Q_OS_WIN )\n"
            "const QFileInfo info( path );\n"
            "#endif\n"
        )
        findings = self.check(text)
        self.assertEqual(len(findings), 1)
        self.assertEqual(findings[0][0], 3)

    def test_direct_include_forms_are_accepted(self):
        for include in ("#include <QFileInfo>\n", "#include <QtCore/QFileInfo>\n"):
            with self.subTest(include=include):
                self.assertEqual(
                    self.check(include + "const QFileInfo info( path );\n"), []
                )

    def test_comments_literals_and_forward_declarations_are_ignored(self):
        text = (
            "// QFileInfo in documentation\n"
            'const char* name = "QFileInfo";\n'
            "class QFileInfo;\n"
        )
        self.assertEqual(self.check(text), [])

    def test_headers_are_left_to_self_containment_lint(self):
        self.assertEqual(
            self.check("class Owner { QFileInfo* info; };\n", name="owner.h"), []
        )

    def test_current_platform_file_is_clean(self):
        path = REPO_ROOT / "src" / "utils" / "src" / "platform_files.cpp"
        self.assertEqual(
            self.check(path.read_text(encoding="utf-8"), name=str(path)), []
        )


class QWidgetDataLambdaParameterShadowingTest(unittest.TestCase):
    def check(self, text, name="src/ui/src/examplewidget.cpp"):
        return lint._check_data_variable_shadowing(text, Path(name))

    def test_one_line_lambda_data_parameter_is_flagged(self):
        text = (
            "#include <QWidget>\n"
            "class ExampleWidget : public QWidget {\n"
            "    void bind() {\n"
            "        QObject::connect( source, &Source::ready, this, "
            "[ this ]( const QByteArray& data ) { consume( data ); } );\n"
            "    }\n"
            "};\n"
        )
        findings = self.check(text)
        self.assertEqual(len(findings), 1)
        self.assertEqual(findings[0][0], 4)

    def test_multiline_lambda_data_parameter_is_flagged(self):
        text = (
            "#include <QWidget>\n"
            "class ExampleWidget : public QWidget {\n"
            "    void bind() {\n"
            "        QObject::connect( source, &Source::ready, this, [ this ](\n"
            "            const QByteArray&\n"
            "                data ) { consume( data ); } );\n"
            "    }\n"
            "};\n"
        )
        findings = self.check(text)
        self.assertEqual(len(findings), 1)
        self.assertEqual(findings[0][0], 6)

    def test_common_local_declarator_forms_are_flagged_in_widget_members(self):
        text = (
            "#include <QWidget>\n"
            "class ExampleWidget : public QWidget {\n"
            "    void bind() {\n"
            "        app::Payload data;\n"
            "        Payload* data = payload;\n"
            "        const Payload& data = payload;\n"
            "        std::vector<Payload> data{};\n"
            "        const auto data = makePayload();\n"
            "    }\n"
            "};\n"
        )
        findings = self.check(text)
        self.assertEqual([line for line, _ in findings], [4, 5, 6, 7, 8])

    def test_ui_widget_names_without_widget_suffix_are_flagged(self):
        cases = [
            ("MainWindow", "src/ui/src/mainwindow.cpp"),
            ("AbstractLogView", "src/ui/src/abstractlogview.cpp"),
            ("SearchToolbar", "src/ui/src/searchtoolbar.cpp"),
            ("KeySequencePresenter", "src/ui/src/optionsdialog.cpp"),
            ("CrawlerTabBar", "src/ui/src/tabbedcrawlerwidget.cpp"),
            ("CrawlerWidget", "src/ui/src/crawlerwidget.cpp"),
            ("TabbedCrawlerWidget", "src/ui/src/tabbedcrawlerwidget.cpp"),
        ]
        for class_name, path in cases:
            with self.subTest(class_name=class_name):
                text = (
                    f"void {class_name}::bind() {{\n"
                    "    auto callback = []( const QByteArray& data ) {};\n"
                    "}\n"
                )
                findings = self.check(text, name=path)
                self.assertEqual([line for line, _ in findings], [2])

    def test_widget_member_parameters_and_range_declarators_are_flagged(self):
        text = (
            "#include <QWidget>\n"
            "class ExampleWidget : public QWidget {\n"
            "public:\n"
            "    void bind( const QByteArray& data ) {\n"
            "        for ( const auto& data : payloads ) { consume( data ); }\n"
            "    }\n"
            "};\n"
        )
        findings = self.check(text)
        self.assertEqual([line for line, _ in findings], [4, 5])

    def test_qmainwindow_inline_member_parameter_is_flagged(self):
        text = (
            "#include <QMainWindow>\n"
            "class MainWindow : public QMainWindow {\n"
            "    void bind( const QByteArray& data ) {}\n"
            "};\n"
        )
        findings = self.check(text, name="src/ui/src/mainwindow.cpp")
        self.assertEqual([line for line, _ in findings], [3])

    def test_constructor_initializer_braces_do_not_hide_body_lambda_parameter(self):
        text = (
            "#include <QWidget>\n"
            "class ExampleWidget : public QWidget {\n"
            "public:\n"
            "    ExampleWidget();\n"
            "};\n"
            "ExampleWidget::ExampleWidget() : state_{ makeState() } {\n"
            "    auto callback = []( const QByteArray& data ) { consume( data ); };\n"
            "}\n"
        )
        findings = self.check(text)
        self.assertEqual([line for line, _ in findings], [7])

    def test_free_function_local_in_widget_implementation_is_allowed(self):
        text = (
            "#include <QWidget>\n"
            "class ExampleWidget : public QWidget {\n"
            "public:\n"
            "    void bind();\n"
            "};\n"
            "void ExampleWidget::bind() { consume(); }\n"
            "void loadPayload() {\n"
            "    Payload data;\n"
            "    consume( data );\n"
            "}\n"
        )
        self.assertEqual(self.check(text), [])

    def test_non_widget_ui_helper_is_not_inferred_from_its_name(self):
        text = (
            "void EncodingMenu::rebuild() {\n"
            "    Payload data;\n"
            "}\n"
        )
        self.assertEqual(
            self.check(text, name="src/ui/src/encodings.cpp"), []
        )

    def test_non_ui_suffix_heuristic_does_not_create_widget_false_positive(self):
        text = (
            "void CommandLine::parse() {\n"
            "    Payload data;\n"
            "}\n"
        )
        self.assertEqual(
            self.check(text, name="src/core/commandline.cpp"), []
        )

    def test_safe_names_and_lambda_near_misses_are_allowed(self):
        text = (
            "#include <QWidget>\n"
            "class ExampleWidget : public QWidget {\n"
            "    void bind() {\n"
            "        auto payloadHandler = [ this ]( const QByteArray& payload ) "
            "{ consume( payload ); };\n"
            "        auto databaseHandler = [ this ]( QVariant database ) "
            "{ consume( database ); };\n"
            "        auto captureOnly = [ this ] { return this->data; };\n"
            "        auto typeNearMiss = [ this ]( DataPacket packet ) "
            "{ consume( packet ); };\n"
            "    }\n"
            "};\n"
        )
        self.assertEqual(self.check(text), [])
        self.assertEqual(
            self.check(
                "#include <QWidget>\n"
                "auto makeHandler() { return []( QByteArray data ) {}; }\n",
                name="src/core/widget_catalog.cpp",
            ),
            [],
        )

    def test_qualified_data_defaults_are_allowed(self):
        text = (
            "#include <QWidget>\n"
            "class ExampleWidget : public QWidget {\n"
            "    void bind( int role = Roles::data ) {\n"
            "        auto callback = []( int role = Roles::data ) {};\n"
            "    }\n"
            "};\n"
        )
        self.assertEqual(self.check(text), [])

    def test_comments_and_string_spoofs_are_allowed(self):
        bad = "[ this ]( const QByteArray& data ) { consume( data ); }"
        text = (
            "#include <QWidget>\n"
            "class ExampleWidget : public QWidget {};\n"
            "// " + bad + "\n"
            "/* " + bad + " */\n"
            'const auto quoted = "[ this ]( const QByteArray& data )";\n'
            'const auto raw = R"cpp([ this ]( const QByteArray& data ))cpp";\n'
        )
        self.assertEqual(self.check(text), [])

    def test_allow_marker_suppresses_only_the_lambda_parameter(self):
        allowed = (
            "#include <QWidget>\n"
            "class ExampleWidget : public QWidget {\n"
            "    void bind() {\n"
            "        auto callback = [ this ]( const QByteArray& data ) {}; "
            "// lint-allow: platform-fragile\n"
            "    }\n"
            "};\n"
        )
        self.assertEqual(self.check(allowed), [])

        text = (
            "#include <QWidget>\n"
            "class ExampleWidget : public QWidget {\n"
            "    void bind() {\n"
            "        auto allowed = [ this ]( const QByteArray& data ) {}; "
            "// lint-allow: platform-fragile\n"
            "        auto rejected = [ this ]( const QByteArray& data ) {};\n"
            "    }\n"
            "};\n"
        )
        findings = self.check(text)
        self.assertEqual(len(findings), 1)
        self.assertEqual(findings[0][0], 5)


class FolderMarkOverviewFixedWaitTest(unittest.TestCase):
    def check(self, text, name="tests/ui/foldercrawler_test.cpp"):
        return [
            finding
            for rule in lint.MULTI_LINE_CHECKS
            if rule["name"] == "folder-mark-overview-fixed-wait"
            for finding in rule["check"](text, Path(name))
        ]

    def test_direct_mark_and_unmark_fixed_waits_before_overview_observation_are_flagged(self):
        cases = [
            (
                "widget.markMainViewLine( 2_lnum );",
                "overview->updateView( 100 );\n"
                "    REQUIRE( !overview->getMarkLines()->empty() );",
            ),
            (
                "widget.unmarkMainViewLine( 2_lnum );",
                "REQUIRE( overview->getMarkLines()->empty() );",
            ),
        ]
        for mutation, observation in cases:
            with self.subTest(mutation=mutation):
                text = (
                    'TEST_CASE( "overview marks", "[folder][overview]" )\n'
                    "{\n"
                    f"    {mutation}\n"
                    "    QTest::qWait( 50 );\n"
                    f"    {observation}\n"
                    "}\n"
                )
                findings = self.check(text)
                self.assertEqual(len(findings), 1)
                self.assertEqual(findings[0][0], 4)

    def test_direct_overview_observation_without_flush_is_flagged(self):
        text = """\
TEST_CASE( "overview marks", "[folder][overview]" )
{
    widget.markMainViewLine( 2_lnum );
    overview->updateView( 100 );
}
"""
        findings = self.check(text)
        self.assertEqual(len(findings), 1)
        self.assertEqual(findings[0][0], 4)

    def test_direct_widget_overview_observation_without_flush_is_flagged(self):
        text = """\
TEST_CASE( "overview marks", "[folder][overview]" )
{
    widget.markMainViewLine( 2_lnum );
    REQUIRE( !widget.overviewModel()->getMarkLines()->empty() );
}
"""
        findings = self.check(text)
        self.assertEqual(len(findings), 1)
        self.assertEqual(findings[0][0], 4)

    def test_multiline_direct_mark_sequence_is_flagged(self):
        text = """\
TEST_CASE( "overview marks", "[folder][overview]" )
{
    widget
        .markMainViewLine(
            2_lnum );
    QTest::qWait( 50 );
    overview->updateView( 100 );
}
"""
        findings = self.check(text)
        self.assertEqual(len(findings), 1)
        self.assertEqual(findings[0][0], 6)

    def test_explicit_presentation_flush_is_accepted(self):
        text = """\
TEST_CASE( "overview marks", "[folder][overview]" )
{
    widget.markMainViewLine( 2_lnum );
    flushFolderPresentation( widget );
    overview->updateView( 100 );
    REQUIRE( !overview->getMarkLines()->empty() );

    widget.unmarkMainViewLine( 2_lnum );
    flushFolderPresentation( widget );
    REQUIRE( overview->getMarkLines()->empty() );
}
"""
        self.assertEqual(self.check(text), [])

    def test_legitimate_key_and_mouse_input_pacing_is_accepted(self):
        cases = [
            "QTest::keyClick( widget.mainView(), Qt::Key_M );",
            "QTest::mouseClick( widget.mainView(), Qt::LeftButton );",
        ]
        for input_action in cases:
            with self.subTest(input_action=input_action):
                text = (
                    'TEST_CASE( "overview input", "[folder][overview]" )\n'
                    "{\n"
                    f"    {input_action}\n"
                    "    QTest::qWait( 50 );\n"
                    "    overview->updateView( 100 );\n"
                    "    REQUIRE( !overview->getMarkLines()->empty() );\n"
                    "}\n"
                )
                self.assertEqual(self.check(text), [])

    def test_near_miss_sequences_are_accepted(self):
        cases = [
            """\
TEST_CASE( "state only", "[folder]" )
{
    widget.markMainViewLine( 2_lnum );
    QTest::qWait( 50 );
    REQUIRE( widget.isMainViewLineMarked( 2_lnum ) );
}
""",
            """\
TEST_CASE( "wait before mutation", "[folder][overview]" )
{
    QTest::qWait( 50 );
    widget.markMainViewLine( 2_lnum );
    flushFolderPresentation( widget );
    overview->updateView( 100 );
}
""",
            """\
TEST_CASE( "different mutation", "[folder][overview]" )
{
    widget.selectResultRow( 2_lnum );
    QTest::qWait( 50 );
    overview->updateView( 100 );
}
""",
        ]
        for text in cases:
            with self.subTest(text=text):
                self.assertEqual(self.check(text), [])

        folder_sequence = """\
TEST_CASE( "overview marks", "[overview]" )
{
    widget.markMainViewLine( 2_lnum );
    QTest::qWait( 50 );
    overview->updateView( 100 );
}
"""
        self.assertEqual(
            self.check(folder_sequence, name="tests/ui/crawlerwidget_test.cpp"), []
        )

    def test_sibling_catch_sections_do_not_form_one_sequence(self):
        text = """\
TEST_CASE( "sectioned overview", "[folder][overview]" )
{
    SECTION( "mutation only" )
    {
        widget.markMainViewLine( 2_lnum );
    }
    SECTION( "unrelated observation" )
    {
        QTest::qWait( 50 );
        overview->updateView( 100 );
    }
}
"""
        self.assertEqual(self.check(text), [])

    def test_sibling_section_flush_does_not_cover_observation_path(self):
        text = """\
TEST_CASE( "sectioned overview", "[folder][overview]" )
{
    widget.markMainViewLine( 2_lnum );
    SECTION( "flush only" )
    {
        flushFolderPresentation( widget );
    }
    SECTION( "observe without flush" )
    {
        overview->updateView( 100 );
    }
}
"""
        findings = self.check(text)
        self.assertEqual(len(findings), 1)
        self.assertEqual(findings[0][0], 10)

    def test_later_unflushed_sibling_observation_is_flagged(self):
        text = """\
TEST_CASE( "sectioned overview", "[folder][overview]" )
{
    widget.markMainViewLine( 2_lnum );
    SECTION( "flushed observation" )
    {
        flushFolderPresentation( widget );
        overview->updateView( 100 );
    }
    SECTION( "unflushed observation" )
    {
        overview->updateView( 100 );
    }
}
"""
        findings = self.check(text)
        self.assertEqual(len(findings), 1)
        self.assertEqual(findings[0][0], 11)

    def test_mutation_in_section_reaches_observation_after_section(self):
        text = """\
TEST_CASE( "sectioned overview", "[folder][overview]" )
{
    SECTION( "mutation" )
    {
        widget.markMainViewLine( 2_lnum );
    }
    overview->updateView( 100 );
}
"""
        findings = self.check(text)
        self.assertEqual(len(findings), 1)
        self.assertEqual(findings[0][0], 7)

    def test_comments_and_string_spoofs_are_accepted(self):
        bad = (
            "widget.markMainViewLine( 2_lnum );\n"
            "QTest::qWait( 50 );\n"
            "overview->updateView( 100 );"
        )
        text = (
            "// widget.markMainViewLine( 2_lnum );\n"
            "// QTest::qWait( 50 );\n"
            "// overview->updateView( 100 );\n"
            'const auto quoted = "widget.markMainViewLine; QTest::qWait; overview";\n'
            'const auto raw = R"cpp(' + bad + ')cpp";\n'
        )
        self.assertEqual(self.check(text), [])

    def test_allow_marker_suppresses_only_the_intentional_wait(self):
        allowed = """\
TEST_CASE( "intentional timing", "[folder][overview]" )
{
    widget.markMainViewLine( 2_lnum );
    QTest::qWait( 50 ); // lint-allow: platform-fragile -- timing is under test
    overview->updateView( 100 );
}
"""
        self.assertEqual(self.check(allowed), [])

        text = allowed + """\
TEST_CASE( "unallowed timing", "[folder][overview]" )
{
    widget.unmarkMainViewLine( 2_lnum );
    QTest::qWait( 50 );
    REQUIRE( overview->getMarkLines()->empty() );
}
"""
        findings = self.check(text)
        self.assertEqual(len(findings), 1)
        self.assertEqual(findings[0][0], 10)

    def test_malformed_fixed_wait_sequence_fails_closed(self):
        text = """\
TEST_CASE( "truncated wait", "[folder][overview]" )
{
    widget.markMainViewLine( 2_lnum );
    QTest::qWait( 50;
    overview->updateView( 100 );
}
"""
        findings = self.check(text)
        self.assertEqual(len(findings), 1)
        self.assertIn("malformed", findings[0][1].lower())

    def test_current_tree_is_clean_and_real_wait_mutation_is_rejected(self):
        path = REPO_ROOT / "tests" / "ui" / "foldercrawler_test.cpp"
        text = path.read_text(encoding="utf-8")
        self.assertEqual(self.check(text, name=str(path)), [])

        corrected = (
            "    widget.markMainViewLine( 2_lnum );\n"
            "    flushFolderPresentation( widget );\n"
            "    overview->updateView( 100 );"
        )
        escaped = (
            "    widget.markMainViewLine( 2_lnum );\n"
            "    QTest::qWait( 50 );\n"
            "    overview->updateView( 100 );"
        )
        mutated = text.replace(corrected, escaped, 1)
        self.assertNotEqual(mutated, text)
        self.assertGreaterEqual(len(self.check(mutated, name=str(path))), 1)


class VectorscanCapabilityAssertionTest(unittest.TestCase):
    def test_unguarded_require_is_flagged(self):
        # The exact shape that broke the Windows x86-qt5 [QTRegex] job in PR #42.
        text = (
            'TEST_CASE( "scanFile fast path honors shouldStop", "[folder]" )\n'
            "{\n"
            '    auto matcher = matcherFor( "MATCH" );\n'
            "    REQUIRE( matcher->hasBufferScan() );\n"
            "}\n"
        )
        findings = check(text)
        self.assertEqual(len(findings), 1)
        self.assertEqual(findings[0][0], 4)

    def test_capability_early_return_guard_is_accepted(self):
        text = (
            'TEST_CASE( "t", "[folder]" )\n'
            "{\n"
            '    auto matcher = matcherFor( "MATCH" );\n'
            "    if ( !matcher->hasBufferScan() ) {\n"
            "        return;\n"
            "    }\n"
            "    REQUIRE( matcher->hasBufferScan() );\n"
            "}\n"
        )
        self.assertEqual(check(text), [])

    def test_regexp_engine_guard_is_accepted(self):
        # patternmatcher_test.cpp's block-scan parity test pattern.
        text = (
            'TEST_CASE( "t", "[patternmatcher]" )\n'
            "{\n"
            "    if ( config.regexpEngine() != RegexpEngine::Vectorscan ) {\n"
            "        return;\n"
            "    }\n"
            "    const auto matcher = expression.createMatcher();\n"
            "    REQUIRE( matcher->hasBufferScan() );\n"
            "}\n"
        )
        self.assertEqual(check(text), [])

    def test_require_false_is_not_an_availability_assertion(self):
        text = (
            'TEST_CASE( "t", "[patternmatcher]" )\n'
            "{\n"
            "    REQUIRE_FALSE( matcher->hasBufferScan() );\n"
            "}\n"
        )
        self.assertEqual(check(text), [])

    def test_non_test_file_is_ignored(self):
        text = "REQUIRE( matcher->hasBufferScan() );\n"
        self.assertEqual(check(text, name="foldersearchengine.cpp"), [])

    def test_guard_in_another_test_case_does_not_cover(self):
        text = (
            'TEST_CASE( "first", "[folder]" )\n'
            "{\n"
            "    if ( !matcher->hasBufferScan() ) {\n"
            "        return;\n"
            "    }\n"
            "}\n"
            'TEST_CASE( "second", "[folder]" )\n'
            "{\n"
            "    REQUIRE( matcher->hasBufferScan() );\n"
            "}\n"
        )
        findings = check(text)
        self.assertEqual(len(findings), 1)
        self.assertEqual(findings[0][0], 9)

    def test_allow_marker_suppresses(self):
        text = (
            "// lint-allow: platform-fragile\n"
            'TEST_CASE( "t", "[folder]" )\n'
            "{\n"
            "    REQUIRE( matcher->hasBufferScan() );\n"
            "}\n"
        )
        self.assertEqual(check(text), [])

    def test_current_tree_has_no_findings(self):
        # Regression lock: the fixed folder tests and the engine-guarded
        # patternmatcher block-scan tests must stay clean. Decode with the
        # same lenient policy the lint uses (errors="replace") so a stray
        # non-UTF-8 byte in a test fixture cannot make this lock crash on a
        # file the lint itself would handle cleanly.
        for name in ("foldersearchengine_test.cpp", "patternmatcher_test.cpp"):
            path = REPO_ROOT / "tests" / "unit" / name
            self.assertEqual(
                lint._check_vectorscan_capability_assertion(
                    path.read_text(encoding="utf-8", errors="replace"), path
                ),
                [],
                name,
            )

    def test_assertion_in_line_comment_is_not_flagged(self):
        # A doc comment that literally mentions the banned macro must not be
        # flagged (the substring match must strip // comments first).
        text = (
            'TEST_CASE( "t", "[folder]" )\n'
            "{\n"
            "    // do not write REQUIRE( matcher->hasBufferScan() ) unconditionally.\n"
            "    auto m = matcherFor( \"X\" );\n"
            "}\n"
        )
        self.assertEqual(check(text), [])

    def test_file_scope_assertion_does_not_read_last_line(self):
        # Regression for the case_start=0 bug: an assertion with no enclosing
        # TEST_CASE must scan from line 1, not wrap to lines[-1]. A guard
        # substring that appears ONLY on the file's last line must not
        # falsely cover an earlier file-scope assertion.
        text = (
            "// preamble\n"
            "    REQUIRE( matcher->hasBufferScan() );\n"
            "TEST_CASE( \"t\", \"[x]\" ) { if ( !matcher->hasBufferScan() ) { return; } }\n"
        )
        findings = check(text)
        self.assertEqual(len(findings), 1)
        self.assertEqual(findings[0][0], 2)


class TestPrivateCurrentCrawlerTest(unittest.TestCase):
    def check(self, text, name="foldercrawler_test.cpp"):
        return lint._check_test_private_current_crawler(text, Path(name))

    def test_real_call_is_flagged(self):
        text = "    auto* cw = mainWindow->currentCrawlerWidget();\n"
        findings = self.check(text)
        self.assertEqual(len(findings), 1)
        self.assertEqual(findings[0][0], 1)

    def test_full_line_comment_is_not_flagged(self):
        # The exact shape that broke the platform-fragile CI gate on this PR:
        # a doc comment referencing the private accessor by name.
        text = "    // MainWindow routed them via currentCrawlerWidget() / the SignalMux.\n"
        self.assertEqual(self.check(text), [])

    def test_trailing_comment_after_code_is_stripped(self):
        # Code on the line is fine; a trailing // mention must not double-flag.
        text = "    doThing(); // see currentCrawlerWidget() history\n"
        self.assertEqual(self.check(text), [])

    def test_comment_with_string_containing_slash_slash_is_not_mistreated(self):
        # The // inside the string literal is not a comment start.
        text = '    QString s = "//"; currentCrawlerWidget();\n'
        self.assertEqual(len(self.check(text)), 1)

    def test_non_test_file_is_ignored(self):
        text = "    cw->currentCrawlerWidget();\n"
        self.assertEqual(self.check(text, name="mainwindow.cpp"), [])

    def test_current_tree_test_files_are_clean(self):
        # Regression lock: the UI test files must not call the private API,
        # and doc comments mentioning it (foldercrawler_test.cpp:2418) must
        # not false-positive. Decode leniently, matching the lint.
        for name in ("foldercrawler_test.cpp", "crawlerwidget_test.cpp", "mainwindow_test.cpp"):
            path = REPO_ROOT / "tests" / "ui" / name
            self.assertEqual(
                lint._check_test_private_current_crawler(
                    path.read_text(encoding="utf-8", errors="replace"), path
                ),
                [],
                name,
            )


class TestQMessageBoxInTests(unittest.TestCase):
    def check(self, text, name="tests/ui/example_test.cpp"):
        return lint._check_qmessagebox_in_tests(text, Path(name))

    def test_executable_references_are_flagged(self):
        cases = [
            'QMessageBox::critical( parent, "failure", error );\n',
            "QMessageBox messageBox;\n",
        ]
        for text in cases:
            with self.subTest(text=text):
                findings = self.check(text)
                self.assertEqual(len(findings), 1)
                self.assertEqual(findings[0][0], 1)

    def test_line_and_block_comments_are_ignored(self):
        text = (
            "// QMessageBox::critical( parent, title, error );\n"
            "/* QMessageBox box;\n"
            "   QMessageBox::warning( parent, title, error ); */\n"
            "doThing(); // QMessageBox::information( parent, title, text );\n"
        )
        self.assertEqual(self.check(text), [])

    def test_production_code_is_allowed(self):
        text = 'QMessageBox::warning( parent, "warning", text );\n'
        self.assertEqual(
            self.check(text, name="src/ui/src/optionsdialog.cpp"), []
        )

    def test_allow_marker_suppresses_only_its_line(self):
        allowed = (
            'QMessageBox::warning( parent, "warning", text ); '
            '// lint-allow: platform-fragile\n'
        )
        self.assertEqual(self.check(allowed), [])

        text = allowed + 'QMessageBox::critical( parent, "failure", text );\n'
        findings = self.check(text)
        self.assertEqual([line for line, _ in findings], [2])

    def test_includes_strings_and_other_qt_code_are_clean(self):
        text = (
            "#include <QMessageBox>\n"
            'const auto documentation = "QMessageBox::warning";\n'
            'const auto raw = R"tag(QMessageBox::critical // not code)tag";\n'
            'const auto multiline = R"tag(first line\n'
            'QMessageBox::warning is still literal\n'
            ')tag";\n'
            "const auto mask = 0xFFFF'FFFF; // QMessageBox::warning\n"
            "QTimer::singleShot( 0, receiver, callback );\n"
        )
        self.assertEqual(self.check(text), [])


class TestWatchdogTimerInCatchTests(unittest.TestCase):
    def check(self, text, name="tests/ui/example_test.cpp"):
        return lint._check_nonzero_watchdog_timer(text, Path(name))

    def test_nonzero_timer_with_watchdog_literal_is_flagged(self):
        text = (
            'TEST_CASE( "loads", "[ui]" )\n'
            "{\n"
            "    QTimer::singleShot( 30'000, [] {\n"
            '        FAIL( "watchdog expired" );\n'
            "    } );\n"
            "}\n"
        )
        findings = self.check(text)
        self.assertEqual(len(findings), 1)
        self.assertEqual(findings[0][0], 3)

    def test_comments_do_not_create_a_watchdog_pair(self):
        marker_in_comment = (
            'TEST_CASE( "timer", "[ui]" ) {\n'
            "    QTimer::singleShot( 25, receiver, callback );\n"
            '    // FAIL( "watchdog expired" );\n'
            "}\n"
        )
        timer_in_comment = (
            'TEST_CASE( "marker", "[ui]" ) {\n'
            "    // QTimer::singleShot( 25, receiver, callback );\n"
            '    FAIL( "watchdog expired" );\n'
            "}\n"
        )
        self.assertEqual(self.check(marker_in_comment), [])
        self.assertEqual(self.check(timer_in_comment), [])

    def test_zero_delay_or_unrelated_nonzero_timers_are_clean(self):
        zero_delay = (
            'TEST_CASE( "dispatch", "[ui]" ) {\n'
            "    QTimer::singleShot( 0, receiver, callback );\n"
            '    INFO( "watchdog expired" );\n'
            "}\n"
        )
        unrelated = (
            'TEST_CASE( "timer", "[ui]" ) {\n'
            "    QTimer::singleShot( 25, receiver, callback );\n"
            '    INFO( "ordinary timeout" );\n'
            "}\n"
        )
        templated_zero = (
            'TEST_CASE( "dispatch", "[ui]" ) {\n'
            "    QTimer::singleShot( std::chrono::duration<int, std::milli>{ 0 }, [] {\n"
            '        FAIL( "watchdog expired" );\n'
            "    } );\n"
            "}\n"
        )
        character_literal = (
            'TEST_CASE( "watchdog", "[ui]" ) {\n'
            "    QTimer::singleShot( 25, [] {\n"
            "        const auto close = ')';\n"
            '        FAIL( "watchdog expired" );\n'
            "    } );\n"
            "}\n"
        )
        self.assertEqual(self.check(zero_delay), [])
        self.assertEqual(self.check(unrelated), [])
        self.assertEqual(self.check(templated_zero), [])
        self.assertEqual(len(self.check(character_literal)), 1)

    def test_timer_and_marker_in_different_test_cases_are_clean(self):
        text = (
            'TEST_CASE( "timer", "[ui]" ) {\n'
            "    QTimer::singleShot( 25, receiver, callback );\n"
            "}\n"
            'TEST_CASE( "marker", "[ui]" ) {\n'
            '    FAIL( "watchdog expired" );\n'
            "}\n"
        )
        self.assertEqual(self.check(text), [])

    def test_allow_marker_suppresses_only_its_timer(self):
        text = (
            'TEST_CASE( "watchdog", "[ui]" ) {\n'
            '    QTimer::singleShot( 25, receiver, [] { FAIL( "watchdog expired" ); } ); '
            "// lint-allow: platform-fragile\n"
            "}\n"
        )
        self.assertEqual(self.check(text), [])

        text += (
            'SCENARIO( "second watchdog", "[ui]" ) {\n'
            '    QTimer::singleShot( 50, receiver, [] { FAIL( "watchdog expired" ); } );\n'
            "}\n"
        )
        findings = self.check(text)
        self.assertEqual([line for line, _ in findings], [5])

    def test_marker_outside_timer_call_is_clean(self):
        text = (
            'TEST_CASE( "timer", "[ui]" ) {\n'
            "    QTimer::singleShot( 25, receiver, callback );\n"
            "}\n"
            'void helper() { FAIL( "watchdog expired" ); }\n'
        )
        self.assertEqual(self.check(text), [])

    def test_catch_case_macro_variants_are_checked(self):
        for macro in ("SCENARIO", "TEST_CASE_METHOD", "TEMPLATE_TEST_CASE"):
            with self.subTest(macro=macro):
                text = (
                    f'{macro}( "watchdog", "[ui]" ) {{\n'
                    '    QTimer::singleShot( 25, receiver, [] { FAIL( "watchdog expired" ); } );\n'
                    "}\n"
                )
                self.assertEqual(len(self.check(text)), 1)


class TestInstrumentedPerformanceBudget(unittest.TestCase):
    def check(self, text, name="tests/unit/capturestore_test.cpp"):
        return lint._check_uninstrumented_performance_budget(text, Path(name))

    def test_unguarded_budget_assertion_is_flagged(self):
        text = (
            'TEST_CASE( "large append stays within budget" )\n'
            "{\n"
            "    QElapsedTimer timer;\n"
            "    timer.start();\n"
            "    appendLargeBatch();\n"
            "    const auto elapsedMs = timer.elapsed();\n"
            "    CHECK( elapsedMs < 2000 );\n"
            "}\n"
        )
        findings = self.check(text)
        self.assertEqual(len(findings), 1)
        self.assertEqual(findings[0][0], 7)

    def test_optimized_non_sanitized_guard_is_accepted(self):
        text = (
            'TEST_CASE( "large append stays within budget" )\n'
            "{\n"
            "    const auto bestElapsedMs = measureLargeAppendBestOfThree();\n"
            "#if !defined( KLOGG_SANITIZER_BUILD ) && defined( NDEBUG )\n"
            "    CHECK( bestElapsedMs < 2000 );\n"
            "#endif\n"
            "}\n"
        )
        self.assertEqual(self.check(text), [])

    def test_unoptimized_guard_does_not_count_as_release_only(self):
        text = (
            'TEST_CASE( "large append stays within budget" )\n'
            "{\n"
            "    const auto elapsedMs = measureLargeAppend();\n"
            "#if !defined( KLOGG_SANITIZER_BUILD ) && !defined( NDEBUG )\n"
            "    CHECK( elapsedMs < 2000 );\n"
            "#endif\n"
            "}\n"
        )
        self.assertEqual(len(self.check(text)), 1)

    def test_non_budget_latency_contract_is_not_flagged(self):
        text = (
            'TEST_CASE( "async scheduling returns promptly" )\n'
            "{\n"
            "    const auto elapsedMs = measureScheduling();\n"
            "    CHECK( elapsedMs < 200 );\n"
            "}\n"
        )
        self.assertEqual(self.check(text), [])

    def test_guard_text_in_comment_does_not_cover_assertion(self):
        text = (
            'TEST_CASE( "large append stays within budget" )\n'
            "{\n"
            "    // KLOGG_SANITIZER_BUILD should be handled someday.\n"
            "    const auto elapsedMs = measureLargeAppend();\n"
            "    CHECK( elapsedMs < LargeAppendBudgetMs );\n"
            "}\n"
        )
        self.assertEqual(len(self.check(text)), 1)

    def test_single_sample_budget_is_flagged(self):
        text = (
            'TEST_CASE( "large append stays within budget" )\n'
            "{\n"
            "    const auto elapsedMs = measureLargeAppend();\n"
            "#if !defined( KLOGG_SANITIZER_BUILD ) && defined( NDEBUG )\n"
            "    CHECK( elapsedMs < LargeAppendBudgetMs );\n"
            "#endif\n"
            "}\n"
        )
        findings = self.check(text)
        self.assertEqual(len(findings), 1)
        self.assertEqual(findings[0][0], 5)

    def test_multi_sample_budget_is_accepted(self):
        for timer_name in ("bestElapsedMs", "minElapsedMs", "medianElapsedMs"):
            with self.subTest(timer_name=timer_name):
                text = (
                    'TEST_CASE( "large append stays within budget" )\n'
                    "{\n"
                    f"    const auto {timer_name} = measureLargeAppendBestOfThree();\n"
                    "#if !defined( KLOGG_SANITIZER_BUILD ) && defined( NDEBUG )\n"
                    f"    CHECK( {timer_name} < LargeAppendBudgetMs );\n"
                    "#endif\n"
                    "}\n"
                )
                self.assertEqual(self.check(text), [])

    def test_sampling_claim_in_comment_does_not_cover_single_sample(self):
        text = (
            'TEST_CASE( "large append stays within budget" )\n'
            "{\n"
            "    // Take the best of three runs to filter runner noise.\n"
            "    const auto elapsedMs = measureLargeAppend();\n"
            "#if !defined( KLOGG_SANITIZER_BUILD ) && defined( NDEBUG )\n"
            "    CHECK( elapsedMs < LargeAppendBudgetMs );\n"
            "#endif\n"
            "}\n"
        )
        self.assertEqual(len(self.check(text)), 1)

    def test_non_test_file_is_ignored(self):
        text = "CHECK( elapsedMs < 2000 );\n"
        self.assertEqual(self.check(text, name="src/logdata/src/capturestore.cpp"), [])

    def test_macro_wrapped_single_sample_budget_is_flagged(self):
        # The KLOGG_CHECK_PERF_BUDGET macro must not be a bypass: a
        # single-sample budget inside a budget-named case wrapped in the macro
        # is still a single-sample budget.
        text = (
            'TEST_CASE( "large append stays within budget" )\n'
            "{\n"
            "    const auto elapsedMs = measureLargeAppend();\n"
            "#if !defined( KLOGG_SANITIZER_BUILD ) && defined( NDEBUG )\n"
            "    KLOGG_CHECK_PERF_BUDGET( elapsedMs < LargeAppendBudgetMs );\n"
            "#endif\n"
            "}\n"
        )
        findings = self.check(text)
        self.assertEqual(len(findings), 1)
        self.assertEqual(findings[0][0], 5)

    def test_multiline_single_sample_budget_is_flagged(self):
        # A line-wrapped assertion must not escape the rule: the macro and the
        # elapsed expression often land on different lines in formatted code.
        for opener, closer in (
            ("CHECK", ""),
            ("REQUIRE", ""),
            ("KLOGG_CHECK_PERF_BUDGET", ""),
        ):
            with self.subTest(opener=opener):
                text = (
                    'TEST_CASE( "large append stays within budget" )\n'
                    "{\n"
                    "    const auto elapsedMs = measureLargeAppend();\n"
                    "#if !defined( KLOGG_SANITIZER_BUILD ) && defined( NDEBUG )\n"
                    f"    {opener}(\n"
                    "        elapsedMs\n"
                    "        < LargeAppendBudgetMs );\n"
                    "#endif\n"
                    "}\n"
                )
                findings = self.check(text)
                self.assertEqual(len(findings), 1, opener)
                self.assertEqual(findings[0][0], 5, opener)

    def test_macro_wrapped_multi_sample_budget_is_accepted(self):
        text = (
            'TEST_CASE( "large append stays within budget" )\n'
            "{\n"
            "    const auto bestElapsedMs = measureLargeAppendBestOfThree();\n"
            "#if !defined( KLOGG_SANITIZER_BUILD ) && defined( NDEBUG )\n"
            "    KLOGG_CHECK_PERF_BUDGET( bestElapsedMs < LargeAppendBudgetMs );\n"
            "#endif\n"
            "}\n"
        )
        self.assertEqual(self.check(text), [])

    def test_current_livestream_sink_tests_are_clean(self):
        path = REPO_ROOT / "tests" / "unit" / "livestreamfilesink_test.cpp"
        self.assertEqual(
            lint._check_uninstrumented_performance_budget(
                path.read_text(encoding="utf-8", errors="replace"), path
            ),
            [],
        )


class Qt6IfReTest(unittest.TestCase):
    """_QT6_IF_RE must match Qt-6-only guards (>= 6, > 5) but NOT Qt-5
    guards (e.g. < QT_VERSION_CHECK(6, 0, 0))."""

    def test_qt6_ge_6_matches(self):
        cases = [
            "#if QT_VERSION >= QT_VERSION_CHECK(6, 0, 0)",
            "#if QT_VERSION >= 6",
            "#if QT_VERSION >= 0x060000",
            "#if QT_VERSION > QT_VERSION_CHECK(5, 15, 0)",
            "#if QT_VERSION > 5",
            "#if QT_VERSION > 0x050f00",
            "#if QT_VERSION >= QT_VERSION_CHECK(6, 10, 0)",
        ]
        for case in cases:
            with self.subTest(case=case):
                self.assertIsNotNone(lint._QT6_IF_RE.search(case),
                                     f"Should match: {case}")

    def test_qt5_lt_6_does_not_match(self):
        cases = [
            "#if QT_VERSION < QT_VERSION_CHECK(6, 0, 0)",
            "#if QT_VERSION <= QT_VERSION_CHECK(5, 15, 0)",
            "#if QT_VERSION_CHECK(6, 0, 0)",  # no comparison
        ]
        for case in cases:
            with self.subTest(case=case):
                self.assertIsNone(lint._QT6_IF_RE.search(case),
                                  f"Should NOT match: {case}")

    def test_qt_version_major_variant(self):
        # QT_VERSION_MAJOR guards also need to be recognized.
        self.assertIsNotNone(
            lint._QT6_IF_RE.search("#if QT_VERSION_MAJOR >= 6"))

    def test_qt6_ge_6_with_comment(self):
        self.assertIsNotNone(
            lint._QT6_IF_RE.search(
                "#if QT_VERSION >= QT_VERSION_CHECK(6, 0, 0)  // Qt 6 only"))


class QsizetypeConversionQStringViewDeclTest(unittest.TestCase):
    """var_decl_re in the qsizetype check must recognise QStringView
    reference and pointer parameters."""

    def _do_check(self, text: str) -> list:
        return lint._check_qsizetype_to_int_conversion(
            text, Path("test.cpp"))

    def test_qstringview_ref_var_is_recognised(self):
        # const QStringView& sv should be added to qstrview_vars.
        text = (
            "void f(const QStringView& sv) {\n"
            "    qsizetype n = sv.indexOf('x');\n"
            "}\n"
        )
        self.assertEqual(self._do_check(text), [])

    def test_qstringview_ptr_var_is_recognised(self):
        text = (
            "void f(QStringView* sv) {\n"
            "    qsizetype n = sv->indexOf('x');\n"
            "}\n"
        )
        self.assertEqual(self._do_check(text), [])

    def test_qstringview_value_var_still_recognised(self):
        text = (
            "void f() {\n"
            "    QStringView sv = getView();\n"
            "    qsizetype n = sv.indexOf('x');\n"
            "}\n"
        )
        self.assertEqual(self._do_check(text), [])


class QsizetypeConversionReceiverGatingTest(unittest.TestCase):
    """PR #57 review: .remove() moved to the receiver-gated matcher
    (QSet/QMap/QHash/QCache::remove take const Key& -- a qsizetype key does not
    narrow), and the receiver declaration pattern must recognise
    template-declared containers (QVector<int>, QList<T>, ...) and prefer
    QStringList over the QString prefix."""

    def _do_check(self, text: str) -> list:
        return lint._check_qsizetype_to_int_conversion(
            text, Path("test.cpp"))

    def test_remove_on_qset_qsizetype_is_not_flagged(self):
        text = (
            "QSet<qsizetype> s;\n"
            "qsizetype q = 0;\n"
            "void f() { s.remove(q); }\n"
        )
        self.assertEqual(self._do_check(text), [])

    def test_remove_on_qmap_qsizetype_key_is_not_flagged(self):
        text = (
            "QMap<qsizetype, QString> m;\n"
            "qsizetype q = 0;\n"
            "void f() { m.remove(q); }\n"
        )
        self.assertEqual(self._do_check(text), [])

    def test_remove_on_declared_qstring_is_flagged(self):
        text = (
            "void f() {\n"
            "    QString s;\n"
            "    qsizetype q = 0;\n"
            "    s.remove(q, 1);\n"
            "}\n"
        )
        self.assertEqual(len(self._do_check(text)), 1)

    def test_remove_on_undeclared_receiver_is_not_flagged(self):
        # Member declared in a header: the gated check stays silent rather
        # than guessing (recall trade-off documented at the matcher).
        text = (
            "qsizetype q = 0;\n"
            "void f() { line.remove(q, 1); }\n"
        )
        self.assertEqual(self._do_check(text), [])

    def test_qvector_template_decl_at_is_flagged(self):
        text = (
            "void f() {\n"
            "    QVector<int> values;\n"
            "    qsizetype q = 0;\n"
            "    values.at(q);\n"
            "}\n"
        )
        self.assertEqual(len(self._do_check(text)), 1)

    def test_qlist_template_decl_value_is_flagged(self):
        text = (
            "void f() {\n"
            "    QList<QString> rows;\n"
            "    qsizetype q = 0;\n"
            "    rows.value(q);\n"
            "}\n"
        )
        self.assertEqual(len(self._do_check(text)), 1)

    def test_qvarlengtharray_two_param_decl_at_is_flagged(self):
        text = (
            "void f() {\n"
            "    QVarLengthArray<char, 256> buf;\n"
            "    qsizetype q = 0;\n"
            "    buf.at(q);\n"
            "}\n"
        )
        self.assertEqual(len(self._do_check(text)), 1)

    def test_nested_template_decl_at_is_flagged(self):
        text = (
            "void f() {\n"
            "    QVector<QPair<int, int>> pairs;\n"
            "    qsizetype q = 0;\n"
            "    pairs.at(q);\n"
            "}\n"
        )
        self.assertEqual(len(self._do_check(text)), 1)

    def test_qstringlist_decl_beats_qstring_prefix(self):
        text = (
            "void f() {\n"
            "    QStringList values;\n"
            "    qsizetype q = 0;\n"
            "    values.at(q);\n"
            "}\n"
        )
        self.assertEqual(len(self._do_check(text)), 1)

    def test_iterator_decl_is_not_registered_as_receiver(self):
        text = (
            "void f() {\n"
            "    QVector<int>::iterator it;\n"
            "    qsizetype q = 0;\n"
            "    it.value(q);\n"
            "}\n"
        )
        self.assertEqual(self._do_check(text), [])


class QStringListBraceAssignmentTest(unittest.TestCase):
    def check(self, text: str) -> list:
        return lint._check_qstringlist_brace_assignment(
            text, Path("versionchecker_test.cpp")
        )

    def test_assignment_from_braced_list_is_flagged(self):
        # This compiles with Qt 6 but is ambiguous between QStringList and
        # QList<QString> assignment overloads on Qt 5.
        text = (
            "QStringList archAliases;\n"
            "if ( useArm ) {\n"
            '    archAliases = { QStringLiteral( "arm64" ),\n'
            '                    QStringLiteral( "aarch64" ) };\n'
            "}\n"
        )
        findings = self.check(text)
        self.assertEqual(len(findings), 1)
        self.assertEqual(findings[0][0], 3)

    def test_explicit_qstringlist_temporary_is_accepted(self):
        text = (
            "QStringList archAliases;\n"
            "if ( useArm ) {\n"
            '    archAliases = QStringList{ QStringLiteral( "arm64" ),\n'
            '                               QStringLiteral( "aarch64" ) };\n'
            "}\n"
        )
        self.assertEqual(self.check(text), [])

    def test_initializer_at_declaration_is_accepted(self):
        text = (
            'QStringList archAliases{ QStringLiteral( "x86_64" ),\n'
            '                         QStringLiteral( "amd64" ) };\n'
        )
        self.assertEqual(self.check(text), [])

    def test_allow_marker_suppresses_assignment(self):
        text = (
            "QStringList archAliases;\n"
            'archAliases = { QStringLiteral( "x64" ) }; '
            "// lint-allow: platform-fragile\n"
        )
        self.assertEqual(self.check(text), [])


class QtVersionMacroInTestsTest(unittest.TestCase):
    """Qt-version preprocessor guards are banned under tests/ (PR #57: the
    open-coded QWheelEvent constructor guard failed every Qt 5.15 CI leg with
    -Werror=deprecated-declarations). The split belongs in
    src/utils/include/platform/."""

    def check(self, text, name="tests/ui/crawlerwidget_test.cpp"):
        return lint._check_qt_version_macro_in_tests(text, Path(name))

    def test_qt_version_guard_in_test_is_flagged(self):
        cases = [
            "#if QT_VERSION >= QT_VERSION_CHECK(6, 0, 0)",
            "#if QT_VERSION >= QT_VERSION_CHECK(5, 14, 0)",
            "#elif QT_VERSION < QT_VERSION_CHECK(5, 15, 0)",
            "#if QT_VERSION_MAJOR == 6",
        ]
        for case in cases:
            with self.subTest(case=case):
                findings = self.check(case + "\n")
                self.assertEqual(len(findings), 1, f"Should flag: {case}")
                self.assertEqual(findings[0][0], 1)

    def test_guard_outside_tests_is_accepted(self):
        # src/ legitimately guards 5.15+ APIs per CLAUDE.md.
        text = "#if QT_VERSION >= QT_VERSION_CHECK(5, 15, 0)\n"
        self.assertEqual(self.check(text, name="src/ui/src/abstractlogview.cpp"), [])

    def test_plain_code_and_comments_are_accepted(self):
        text = (
            "// #if QT_VERSION >= QT_VERSION_CHECK(6, 0, 0) used to be here\n"
            "const auto version = QT_VERSION_STR;\n"
        )
        self.assertEqual(self.check(text), [])

    def test_allow_marker_suppresses(self):
        text = (
            "#if QT_VERSION >= QT_VERSION_CHECK(6, 0, 0) "
            "// lint-allow: platform-fragile\n"
        )
        self.assertEqual(self.check(text), [])


class NativePresentationAssertionTest(unittest.TestCase):
    """PR #69: native paths and copied CRLF text are not internal Qt values."""

    def check(self, text, name="tests/ui/example_test.cpp"):
        # Exercise the registered lint entry point even before the rule exists:
        # RED must mean a bad assertion escaped, not a missing function error.
        return [
            finding
            for rule in lint.MULTI_LINE_CHECKS
            if rule["name"] == "native-presentation-test-assertion"
            for finding in rule["check"](text, Path(name))
        ]

    def test_exact_windows_failures_are_flagged(self):
        cases = [
            "CHECK( tabs->tabToolTip( 0 ) == savedPath );",
            r'CHECK( Access::mainText( crawler ) == QStringLiteral( "old-001\nnew-002" ) );',
            r'REQUIRE( view->getSelectedText() == QStringLiteral( "first\nsecond" ) );',
        ]
        for text in cases:
            with self.subTest(text=text):
                findings = self.check(text)
                self.assertEqual(len(findings), 1)
                self.assertEqual(findings[0][0], 1)

    def test_plain_path_identifier_is_not_a_loophole(self):
        for name in ("path", "Path", "saved_path"):
            with self.subTest(name=name):
                self.assertEqual(
                    len(self.check(f"CHECK( tabs->tabToolTip( 0 ) == {name} );")), 1
                )

    def test_truncated_native_assertion_without_semicolon_fails_closed(self):
        cases = [
            "CHECK( tabs->tabToolTip( 0 ) == savedPath",
            r'CHECK( Access::mainText( crawler ) == QStringLiteral( "first\nsecond" )',
        ]
        for text in cases:
            with self.subTest(text=text):
                findings = self.check(text)
                self.assertEqual(len(findings), 1)
                self.assertIn("malformed", findings[0][1].lower())

    def test_multiline_reversed_and_parenthesized_comparisons(self):
        cases = [
            "\nCHECK(\n    (savedPath) == tabs.tabToolTip( currentIndex() )\n);",
            'CHECK( QStringLiteral( "C:/logs/device.log" ) == tabs->tabToolTip( 0 ) );',
            'CHECK( tabs->tabToolTip( 0 ) == QStringLiteral( "/tmp/device.log" ) );',
            r'REQUIRE( QStringLiteral( "first\nsecond" ) == view->getSelectedText() );',
            r'CHECK( (Access::mainText( crawler ) == QStringLiteral( "first\nsecond" )) );',
        ]
        for text in cases:
            with self.subTest(text=text):
                self.assertEqual(len(self.check(text)), 1)

    def test_native_or_normalized_operands_are_accepted(self):
        cases = [
            "CHECK( tabs->tabToolTip( 0 ) == QDir::toNativeSeparators( savedPath ) );",
            "CHECK( QDir::toNativeSeparators( savedPath ) == tabs->tabToolTip( 0 ) );",
            "CHECK( QDir::fromNativeSeparators( tabs->tabToolTip( 0 ) ) == savedPath );",
            r'CHECK( view->getSelectedText().replace( "\r\n", "\n" ) == QStringLiteral( "first\nsecond" ) );',
            r'CHECK( QStringLiteral( "first\nsecond" ) == Access::mainText( crawler ).replace( "\r\n", "\n" ) );',
        ]
        for text in cases:
            with self.subTest(text=text):
                self.assertEqual(self.check(text), [])

    def test_near_misses_and_other_output_contracts_are_accepted(self):
        cases = [
            "CHECK( tabs->tabToolTip( 0 ) == sentinel );",
            'CHECK( tabs->tabToolTip( 0 ) == QStringLiteral( "Updated tooltip" ) );',
            'REQUIRE( view->getSelectedText() == QStringLiteral( "ERROR alpha" ) );',
            r'CHECK( file.readAll() == QByteArrayLiteral( "first\nsecond" ) );',
            r'CHECK( view->getSelectedText() == QStringLiteral( "literal\\ntext" ) );',
            r'CHECK( snapshot.text() == QStringLiteral( "first\nsecond" ) );',
        ]
        for text in cases:
            with self.subTest(text=text):
                self.assertEqual(self.check(text), [])

    def test_comments_and_string_spoofs_are_not_code(self):
        bad = "CHECK( tabs->tabToolTip( 0 ) == savedPath );"
        text = (
            "// " + bad + "\n/* " + bad + " */\n"
            'const auto quoted = "' + bad + '";\n'
            'const auto raw = R"example(' + bad + ')example";\n'
        )
        self.assertEqual(self.check(text), [])
        # Mentioning a normalization function in a comment/string cannot waive
        # an actually unnormalized comparison.
        text += 'const auto hint = "QDir::toNativeSeparators(savedPath)";\n'
        text += bad + " // QDir::toNativeSeparators(savedPath)\n"
        self.assertEqual(len(self.check(text)), 1)

    def test_malformed_native_assertions_fail_closed(self):
        cases = [
            "CHECK( tabs->tabToolTip( 0 ) == savedPath;",
            r'CHECK( Access::mainText( crawler ) == QStringLiteral( "first\nsecond" );',
        ]
        for text in cases:
            with self.subTest(text=text):
                findings = self.check(text)
                self.assertEqual(len(findings), 1)
                self.assertIn("malformed", findings[0][1].lower())
        self.assertEqual(self.check("CHECK( unrelated("), [])

    def test_rule_is_test_only_and_allow_marker_is_local(self):
        bad = "CHECK( tabs->tabToolTip( 0 ) == savedPath );"
        self.assertEqual(self.check(bad, name="src/ui/src/example.cpp"), [])
        self.assertEqual(self.check(bad + " // lint-allow: platform-fragile"), [])
        text = bad + " // lint-allow: platform-fragile\n" + bad
        findings = self.check(text)
        self.assertEqual(len(findings), 1)
        self.assertEqual(findings[0][0], 2)
        self.assertEqual(
            len(self.check('const auto hint = "lint-allow: platform-fragile"; ' + bad)),
            1,
        )

    def test_real_tree_mutations_restore_the_escaped_assertions(self):
        path = REPO_ROOT / "tests" / "ui" / "mainwindow_test.cpp"
        text = path.read_text(encoding="utf-8")
        self.assertEqual(self.check(text, name=str(path)), [])
        mutations = [
            ("QDir::toNativeSeparators( savedPath )", "savedPath"),
            (r'.replace( QStringLiteral( "\r\n" ), QStringLiteral( "\n" ) )', ""),
        ]
        for before, after in mutations:
            with self.subTest(before=before):
                mutated = text.replace(before, after)
                self.assertNotEqual(mutated, text)
                self.assertGreaterEqual(len(self.check(mutated, name=str(path))), 1)


class SharedPtrUseCountMutationGateTest(unittest.TestCase):
    def check(self, text, name="src/logdata/src/streaminglogdata.cpp"):
        rule = next(
            item
            for item in lint.MULTI_LINE_CHECKS
            if item["name"] == "shared-ptr-use-count-mutation-gate"
        )
        return rule["check"](text, Path(name))

    def test_production_ownership_count_queries_are_flagged(self):
        cases = [
            "if ( tail.use_count() == 1 ) { tail->bytes.append( data ); }",
            "if ( cache.owner().use_count() < 2 ) { mutate(); }",
            "if ( 1 >= entries[index].use_count() ) { mutate(); }",
            "if ( tail.use_count() != 1 ) { return; } mutate();",
            "const auto owners = tail.use_count();",
        ]
        for text in cases:
            with self.subTest(text=text):
                findings = self.check(text)
                self.assertEqual(len(findings), 1)
                self.assertIn("synchronization", findings[0][1])
        self.assertEqual(
            len(
                self.check(
                    "if ( batch.use_count() == 1 ) { mutate(); }",
                    name="src/logdata/include/rawcache.h",
                )
            ),
            1,
        )

    def test_non_ownership_count_helpers_and_test_assertions_are_allowed(self):
        self.assertEqual(self.check("if ( tail.uniqueOwner() ) { observe(); }"), [])
        self.assertEqual(self.check("const auto owners = tail.ownerCount();"), [])
        self.assertEqual(
            self.check(
                "CHECK( tail.use_count() == 1 );",
                name="tests/unit/lifetime_test.cpp",
            ),
            [],
        )
        self.assertEqual(
            self.check(
                "LOG_DEBUG << diagnostics.use_count();",
                name="src/diagnostics.cpp",
            ),
            [],
        )

    def test_comments_and_string_spoofs_are_allowed(self):
        bad = "if ( tail.use_count() == 1 ) { mutate(); }"
        text = (
            "// " + bad + "\n"
            "/* " + bad + " */\n"
            'const auto quoted = "' + bad + '";\n'
            'const auto raw = R"cpp(' + bad + ')cpp";\n'
        )
        self.assertEqual(self.check(text), [])

    def test_allow_marker_is_local(self):
        bad = "if ( tail.use_count() == 1 ) { mutate(); }"
        text = bad + " // lint-allow: platform-fragile\n" + bad
        findings = self.check(text)
        self.assertEqual(len(findings), 1)
        self.assertEqual(findings[0][0], 2)

    def test_malformed_query_fails_closed(self):
        findings = self.check("if ( tail.use_count( == 1 ) { mutate(); }")
        self.assertEqual(len(findings), 1)
        self.assertIn("synchronization", findings[0][1])

    def test_real_tree_mutation_restores_the_escaped_gate(self):
        path = REPO_ROOT / "src" / "logdata" / "src" / "livestreamfilesink.cpp"
        text = path.read_text(encoding="utf-8")
        self.assertEqual(self.check(text, name=str(path)), [])
        probe = (
            "\nvoid lintMutationProbe( const std::shared_ptr<int>& handle ) "
            "{ if ( handle.use_count() == 1 ) {} }\n"
        )
        mutated = text + probe
        findings = self.check(mutated, name=str(path))
        self.assertEqual(len(findings), 1)
        self.assertEqual(findings[0][0], text.count("\n") + 2)


class TestPixelClickArithmetic(unittest.TestCase):
    def check(self, text, name="tests/ui/crawlerwidget_test.cpp"):
        return lint._check_pixel_click_arithmetic(text, Path(name))

    def test_char_height_click_idiom_is_flagged(self):
        text = "const int lineY = charHeight * 5 + charHeight / 2;\n"
        findings = self.check(text)
        self.assertEqual(len(findings), 1)
        self.assertEqual(findings[0][0], 1)

    def test_allow_marker_suppresses(self):
        text = (
            "const int lineY = charHeight * 5 + charHeight / 2;"
            " // lint-allow: platform-fragile\n"
        )
        self.assertEqual(self.check(text), [])

    def test_string_literal_containing_the_idiom_is_allowed(self):
        # The idiom inside a string literal (a log message, a lint test
        # fixture, ...) is not executable arithmetic.
        text = 'const auto* doc = "const int lineY = charHeight * 5 + charHeight / 2;";\n'
        self.assertEqual(self.check(text), [])

    def test_viewport_sizing_arithmetic_is_allowed(self):
        # Growing the viewport to fit rows is not a click position.
        text = (
            "for ( int height = 400;\n"
            "      mainTextViewportHeight() < charHeight * 14 && height <= 2000;\n"
            "      height += 200 ) {\n"
        )
        self.assertEqual(self.check(text), [])

    def test_non_test_file_is_ignored(self):
        text = "const int lineY = charHeight * 5 + charHeight / 2;\n"
        self.assertEqual(self.check(text, name="src/ui/src/abstractlogview.cpp"), [])

    def test_no_test_source_still_uses_the_click_idiom(self):
        # Regression guard for PR #76: every remaining raw charHeight-derived
        # click position was converted to the lineAtYForTest mapping after the
        # Linux legs resolved the shift-click presses to the wrong rows.
        for name in (
            "tests/ui/crawlerwidget_test.cpp",
            "tests/ui/foldercrawler_test.cpp",
            "tests/ui/mainwindow_test.cpp",
        ):
            path = REPO_ROOT / name
            with self.subTest(path=name):
                self.assertEqual(
                    lint._check_pixel_click_arithmetic(
                        path.read_text(encoding="utf-8", errors="replace"), path
                    ),
                    [],
                )


if __name__ == "__main__":
    unittest.main()
