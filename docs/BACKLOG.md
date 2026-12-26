# Klogg Task Backlog

This is a planning and prioritization record, not a list of shipped features.
Completed work is recorded separately from active backlog items; planned entries
describe proposals and may require fresh validation before implementation. In
particular, the Chart Panel and persistent Filters Panel are **not shipped**.
Existing search, filter favorites, and highlighting must not be confused with
those proposed dock panels. See the [documentation hub](README.md) for current
user and architecture guides.

## Prioritized Iteration Index (Ranked by Benefit / Complexity ROI)

Tiers order remaining unimplemented work from highest expected return per unit
of engineering risk/effort (`T1`) to long-term or deferred experiments (`T4`).

| Rank | Tier | ID | Item | Area | Benefit | Complexity | Status | Reference |
| ---: | :---: | --- | --- | --- | :---: | :---: | --- | --- |
| 1 | T1 | `CI-01` | [Configure `pr-cache-cleanup` environment and remove `&& false` interlock](#ci-01-closed-pr-cache-cleanup-activation) | CI Ops | High | Very Low (<1d) | Partial (interlocked) | [CI_CACHE_CLEANUP.md](CI_CACHE_CLEANUP.md) |
| 2 | T1 | `CODE-01` | [Reject non-seekable inputs in `IndexOperation::doIndex`](#code-01-non-seekable-file-guard-in-indexoperation) | Core Stability | Med-High | Very Low (<0.5d) | Open | `src/logdata/src/logdataworker.cpp` |
| 3 | T1 | `CLI-01` | [Add offline `kloggctl schema`, `doctor`, and client-side `--wait`](#cli-01-kloggctl-offline-schema-doctor-and-wait) | Agent CLI | High | Low (1-2d) | Open | [AGENT_CONTROL_PROPOSAL.md](AGENT_CONTROL_PROPOSAL.md) |
| 4 | T1 | `VS-01` | [TASK-006 P0: Vectorscan 5.4.12 upgrade, ISA profiles, ARM detection, `hs_scan()` checks, differential tests](#task-006-vectorscan-5412-upgrade-and-search-backend-hardening) | Search / Safety | Very High | Low-Med (3-5d) | Partial (P0.5 done) | [Vectorscan 5.4.12](https://github.com/VectorCamp/vectorscan/releases/tag/vectorscan%2F5.4.12) |
| 5 | T1 | `REL-01` | [TASK-004 Prep: document macOS signing secrets/runbook and remove dead `.pkg` config](#task-004-macos-code-signing-and-notarization-hardening) | Release Eng | Med-High | Very Low (0.5d) | Partial | `.github/actions/agent-package-mac/action.yml` |
| 6 | T2 | `PERF-01` | [Fast UTF-8 byte-level ANSI stripping in filter scan path](#perf-01-ansi-streaming-and-filter-scan-optimization) | Performance | High | Low-Med (3-5d) | Open | [regex-benchmark-results.md](benchmarks/regex-benchmark-results.md) |
| 7 | T2 | `UI-01` | [TASK-003: Filters Panel -- persistent dock with groups & pinning](#task-003-filters-panel) | Product UI | High | Low-Med (1-2w) | Planned | [SPEC_CHART_AND_FILTERS_PANEL.md](SPEC_CHART_AND_FILTERS_PANEL.md) |
| 8 | T2 | `CLI-02` | [Agent Control P5 completion: `tab.select`, `view.set`, Copy button, DEB/native IPC smoke](#cli-02-agent-control-p5-and-navigation-gaps) | Agent CLI / Pkg | Medium | Low-Med (2-3d) | Partial | [AGENT_CONTROL_IMPLEMENTATION.md](AGENT_CONTROL_IMPLEMENTATION.md) |
| 9 | T2 | `VS-02` | [TASK-006 P1: split search benchmark phases, fix stats bugs, fixed-rate live bench, ON/OFF CI matrix](#task-006-vectorscan-5412-upgrade-and-search-backend-hardening) | Perf Governance | Med-High | Medium (4-6d) | Planned | [REGEX_BENCHMARKS.md](REGEX_BENCHMARKS.md) |
| 10 | T2 | `REL-02` | [TASK-004 Signed release wiring: enable signed macOS promotion in `ci-release.yml` with real credentials](#task-004-macos-code-signing-and-notarization-hardening) | Release / UX | High | Med-High (1w + creds) | Partial | `.github/workflows/ci-release.yml` |
| 11 | T2 | `DOC-CI` | [Consolidate duplicated CI cache prose across `docs/ci/*` and `CI_ENVIRONMENTS.md`](#doc-ci-ci-cache-documentation-consolidation) | Docs Hygiene | Medium | Low (1d) | Open | [CI_ENVIRONMENTS.md](CI_ENVIRONMENTS.md) |
| 12 | T3 | `STOR-01` | [Large-File Storage Phase 2: migrate `FolderSearchEngine` / `ScanArena` to `FolderHandlePool` + `BoundedLinePositionStorage`](#stor-01-large-file-storage-phase-2-foldersearchengine) | Core Storage | High (large dirs) | Med-High (1.5-2.5w) | Planned | [LARGE_FILE_STORAGE_ARCHITECTURE.md](LARGE_FILE_STORAGE_ARCHITECTURE.md#phase-2-follow-up-migrating-foldersearchengine-scanarena) |
| 13 | T3 | `CI-02` | [Execute hosted cold + 3-warm CI cache acceptance cohorts across platforms](#ci-02-hosted-ci-cache-acceptance-cohorts) | CI Acceptance | Med-High | Medium | Open | [MASTER_CACHE_MIGRATION.md](ci/MASTER_CACHE_MIGRATION.md#remaining-acceptance-work) |
| 14 | T3 | `CODE-02` | [QuickFind polish: persist `matchWholeWordCheck_` and relax `QuickFindWidget` min-width constraints](#code-02-quickfind-persistence-and-layout-polish) | UI Polish | Low-Med | Low (1d) | Open | `src/ui/src/quickfindwidget.cpp` |
| 15 | T3 | `REL-03` | [TASK-005 Polish: PR dry-run release notes preview, Continuous range refinement, highlights synthesis](#task-005-continuous-and-release-tag-changes-automation) | Release Eng | Low-Med | Low (1-2d) | Partial (core live) | `scripts/gen_changelog.py` |
| 16 | T3 | `CLI-03` | [Agent Control `transaction.apply --file --wait` and recipe replay](#cli-03-agent-control-transaction-apply-and-recipe-replay) | Agent CLI | Medium | Medium (3-5d) | Open | [AGENT_CONTROL_PROPOSAL.md](AGENT_CONTROL_PROPOSAL.md) |
| 17 | T3 | `VS-03` | [TASK-006 P2: measurement-gated search optimizations (lazy block DB, compiled-DB LRU, `seenLines` reuse)](#task-006-vectorscan-5412-upgrade-and-search-backend-hardening) | Search Perf | Medium | Medium (1-2w) | Planned (gated by `VS-02`) | [BACKLOG.md](#task-006-vectorscan-5412-upgrade-and-search-backend-hardening) |
| 18 | T3 | `UI-02` | [TASK-002: Chart Panel -- regex match to time series (Phases 1-3)](#task-002-chart-panel) | Product UI | Med-High | High (5-10w) | Planned (after `UI-01`) | [SPEC_CHART_AND_FILTERS_PANEL.md](SPEC_CHART_AND_FILTERS_PANEL.md) |
| 19 | T3 | `CI-03` | [7-target native core (ADB/iOS) production publication and `ci/dependencies/lock.json` activation](#ci-03-native-core-production-publication-and-lock) | CI Latency | High | High | Blocked / Disabled | [PERFORMANCE_BASELINE.md](ci/PERFORMANCE_BASELINE.md#remaining-acceptance) |
| 20 | T4 | `CI-04` | [Requalify Linux TSan image with `ccache` and build automated cold/warm benchmark scheduler](#ci-04-linux-tsan-ccache-and-benchmark-scheduler) | CI Tooling | Low-Med | Med-High | Deferred | [MASTER_CACHE_MIGRATION.md](ci/MASTER_CACHE_MIGRATION.md#remaining-acceptance-work) |
| 21 | T4 | `CLI-04` | [Agent Control long-term extensions: multi-visible transactions, appending `filter.apply`, `events.watch`, granular `highlight.upsert`, capture lifecycle, substring edits](#cli-04-agent-control-deferred-extensions) | Agent CLI | Low-Med | Very High | Deferred | [AGENT_CONTROL_PROPOSAL.md](AGENT_CONTROL_PROPOSAL.md) |
| 22 | T4 | `VS-04` | [TASK-006 P3: long-term search experiments (`FAT_RUNTIME`, AVX512/SVE, fuzzing, `HS_MODE_STREAM`, GPU regex)](#task-006-vectorscan-5412-upgrade-and-search-backend-hardening) | Research | Low | Very High | Deferred | [BACKLOG.md](#task-006-vectorscan-5412-upgrade-and-search-backend-hardening) |
| 23 | T4 | `IO-01` | [Optional OS sequential read-ahead hints (`POSIX_FADV_SEQUENTIAL` / `FILE_FLAG_SEQUENTIAL_SCAN`)](#io-01-sequential-read-ahead-hints) | I/O Tuning | Very Low | Very Low | Deferred (`mmap` rejected) | [TECHNICAL_DOCUMENTATION.md](TECHNICAL_DOCUMENTATION.md#performance-considerations) |

### Recommended Iteration Waves

1. **Wave 1 (Quick wins & safety hardening):** `CI-01`, `CODE-01`, `REL-01`, `CLI-01`, and `VS-01` (Vectorscan 5.4.12 P0 hardening).
2. **Wave 2 (Core UX & performance breakthroughs):** `PERF-01` (ANSI byte-level scan path), `UI-01` (Filters Panel), `CLI-02`, `VS-02` (benchmark governance), `DOC-CI`, and `REL-02` (once Apple Developer credentials are configured).
3. **Wave 3 (Deep architecture & major features):** `STOR-01` (FolderSearchEngine Phase 2), `CI-02` (hosted cache cohorts), `VS-03` (measurement-gated P2 optimizations), `UI-02` (Chart Panel), and `CI-03` (native-core prebuilt lock).

---

## Completed Milestones (Historical Reference)

| ID | Milestone | Status | Notes |
| --- | --- | --- | --- |
| `TASK-001` | [Search generation ID refactoring](#task-001-search-generation-id-refactoring) | Done | [PR #11](https://github.com/ZEACENT/klogg/pull/11) |
| `MATCH-PIPELINE` | Unified match-selection pipeline (`P0`-`P7`, `D01`-`D13`) | Done | Merged in PR #85; living contract in [MATCH_SELECTION.md](MATCH_SELECTION.md). |
| `STORAGE-P1` | Single-file zero-spill snapshots, 16 MiB adaptive line index, 64 MiB paged search bitmaps, unified `LiveStreamFileSink` | Done | Merged in PR #88 & PR #89; see [LARGE_FILE_STORAGE_ARCHITECTURE.md](LARGE_FILE_STORAGE_ARCHITECTURE.md). |
| `CONTROL-CORE` | Local review control core (`P0`, `P1`, `P4`, 30 RPCs, `kloggctl`, reversible shell installer) | Done | Merged in PR #86; remaining bounded gaps tracked as `CLI-01`-`CLI-04`. |

---

## Detailed Task Records

### TASK-001: Search generation ID refactoring

**Status:** Done ([PR #11](https://github.com/ZEACENT/klogg/pull/11)).

**Scenario:**
`CrawlerWidget::replaceCurrentSearch()` needs to discard stale `searchProgressed`
signals from an interrupted search before starting a new one. With
`Qt::QueuedConnection`, `disconnect()` does not remove already-posted
`QMetaCallEvent`s from the receiver's event queue.

**Implemented design:**
- `LogFilteredData::searchResultsChanged(LinesCount, LineNumber, bool, quint64)`
  publishes result presentation independently from
  `searchProgressed(LinesCount, int, LineNumber, quint64)` status updates.
- A complete logical search advances the worker generation; incremental
  `updateSearch()` operations retain that generation.
- `CrawlerWidget::updateFilteredResults()` and `updateSearchStatus()` reject
  publications from any non-current `LogFilteredData` and require an exact
  generation match via `klogg::isStaleSearchGeneration`
  (`src/logdata/include/searchgeneration.h`).
- Wire types use plain `quint64` in `Q_SIGNAL` signatures so `QSignalSpy`
  decodes them reliably.

---

### TASK-002: Chart Panel

**Status:** Planned (`UI-02`, Tier T3 -- recommended after `TASK-003`).

**Scenario:**
Render a time-series chart of regex-matched events inside klogg so that
post-mortem analysis goes beyond "search & scroll" into "see when things
happen and how often".

**Spec:** [`SPEC_CHART_AND_FILTERS_PANEL.md`](SPEC_CHART_AND_FILTERS_PANEL.md)
covers goals/non-goals, UX, data model, three phased iterations (Phase 1:
filter-frequency on a line-number axis; Phase 2: capture-group numeric
aggregation; Phase 3: optional timestamp axis), files affected, testing
strategy, and effort estimate (~5 weeks for Phase 1 + 2; +3-5 weeks for
Phase 3).

---

### TASK-003: Filters Panel

**Status:** Planned (`UI-01`, Tier T2 -- recommended before `TASK-002`).

**Scenario:**
Surface the existing Predefined Filters feature as a persistent left-side dock
with grouping and pinning, so users can toggle filter sets in one click instead
of opening a multi-step dialog.

**Spec:** [`SPEC_CHART_AND_FILTERS_PANEL.md`](SPEC_CHART_AND_FILTERS_PANEL.md)
covers goals/non-goals, UX (tree view + drag-drop + per-group pin), data-model
migration (legacy flat list -> grouped collection), ordering policy relative to
`PredefinedFiltersCollection` alphabetical sorting, three phased iterations,
testing strategy, and effort estimate (~1-2 weeks).

---

### TASK-004: macOS Code Signing And Notarization Hardening

**Status:** Partially Implemented (`REL-01` Tier T1 prep, `REL-02` Tier T2 signed release wiring).

**Already implemented:**
- `ci-build.yml` (`ReleaseQualificationPreflight`) enforces `refs/heads/master`
  and validates all 6 signing/notarization secrets before packaging in `release`
  mode.
- Both Intel (`MacPackages`) and Apple Silicon (`MacArmPackages`) share
  `.github/actions/agent-package-mac/action.yml`, which imports signing certs,
  signs `.app` before DMG creation, rebinds/reseals iOS native closure, signs
  DMG, runs `notarytool submit --wait`, staples, verifies with `codesign`,
  `spctl`, and `stapler`, and remounts to run Cocoa/ADB/iOS smoke checks.
- Unsigned local/PR/CI builds remain cleanly separated in `validation` mode
  with explicit `release_qualified: false` metadata.

**Remaining work:**
1. **`REL-01` (Prep):** Document required Apple Developer certificates,
   Developer ID Application identity, notarization credentials, GitHub secret
   names, and release runbook in `docs/`; remove dead `installer-sign-identity`
   / `KLOGG_PKG` inputs and unused `packaging/osx/distribution.xml.in`.
2. **`REL-02` (Signed publication):** Wire `ci-release.yml` (and optionally
   signed release dispatch) to promote `evidence_level == "signed"` macOS
   packages once real Apple Developer secrets are configured, evaluate App Store
   Connect API key auth (`--key`/`--key-id`/`--issuer`) and explicit
   entitlements if required by hardened runtime, and update
   `test_external_source_asset_package_contract.py` + `README.md`.

---

### TASK-005: Continuous And Release Tag Changes Automation

**Status:** Partially Implemented -- core automation live (`REL-03`, Tier T3 optional polish).

**Already implemented:**
- `scripts/gen_changelog.py` groups commits by month and conventional-commit
  category with commit links (`--mode prerelease | release`).
- `scripts/render_release_downloads.py` combines generated changelog text with
  channel intros, platform download matrices, legal/source links, and
  verification notes into `release-body.md`.
- Both `.github/workflows/ci-continuous.yml` and `.github/workflows/ci-release.yml`
  automatically generate and publish the rendered GitHub Release body.

**Remaining optional polish (`REL-03`):**
1. Add a PR CI dry-run mode that renders and prints planned release notes in
   workflow logs without modifying any GitHub Release.
2. Decide whether Continuous notes should show delta since the previous
   `continuous` tag (in addition to or instead of since `latest_version_tag()`).
3. Optionally synthesize top-level highlights and linked fixed issues.

---

### TASK-006: Vectorscan 5.4.12 Upgrade And Search-Backend Hardening

**Status:** Partially Implemented (`VS-01` Tier T1, `VS-02` Tier T2, `VS-03` Tier T3, `VS-04` Tier T4).

**Context and current state:**
- Klogg pins Vectorscan 5.4.11 (`d29730e1cb9daaa66bda63426cdce83505d2c809`) in
  both `3rdparty/CMakeLists.txt` and `cmake/prefetch_cpm/CMakeLists.txt`, with
  4 patches (`fix_vectorscan_msvc_warning_flags.patch`,
  `fix_vectorscan_msvc_aligned_free.patch`,
  `fix_vectorscan_null_history_ubsan.patch`,
  `fix_vectorscan_xcode_ragel_targets.patch`).
- Vectorscan 5.4.12 (`b585ad466658624bb31fb1d194cdb168df34833c`) fixes an
  AVX512VBMI Teddy page-end out-of-bounds read
  ([upstream #333](https://github.com/VectorCamp/vectorscan/issues/333)).
  Treat it as a stability and memory-safety maintenance update.
- Live logs now flow through `LiveStreamFileSink` into unified single-file
  `LogData` (complete lines are assembled before filtering; streaming mode is
  not a substitute for line assembly).
- **P0.5 is already shipped:** `src/logdata/src/searchablelogdata.cpp`
  (`inspectUtf8`, `RawLines::canBorrowNormalizedUtf8`, `buildUtf8Block`) and
  `src/regex/src/hsregularexpression.cpp` (`supportsRecordLocalBlockScan`)
  enforce UTF-8 validity and record-local block-scan eligibility, falling back
  to `decodeLinesStrict()` otherwise.

**Phase P0 (`VS-01`) -- Remaining release-blocking correctness and portability:**
1. Define explicit generic, AVX2, and experimental AVX512/VBMI build profiles.
   Keep AVX512/VBMI disabled for normal artifacts until target-hardware tests
   demonstrate compatibility and benefit. Align artifact labels, linked ISA,
   runtime checks (`cpu_info`), and the documented minimum CPU.
2. Use target-architecture detection covering both `arm64` and `aarch64`, guard
   Linux x86 `__builtin_cpu_supports` in `src/utils/src/cpu_info.cpp`, and align
   the Vectorscan enable gate with the linked library ISA.
3. Update both CPM pins to 5.4.12 (`b585ad466658624bb31fb1d194cdb168df34833c`),
   rebase and validate all 4 Vectorscan patches, and run the upstream Vectorscan
   unit suite once in the upgrade PR. Verify recursive submodules, CPM prefetch,
   cache size, and offline builds.
4. Check every `hs_scan()` return value (`HsSingleMatcher`, `HsMultiMatcher`,
   `HsBufferScanner`). A scan failure must not silently return an empty match
   set; recover via documented fallback or surface the failure to diagnostics
   and tests.
5. *(Done)* Explicit raw block-scan UTF-8 validity contract (`searchablelogdata.cpp`).
6. Complete 3-way differential tests comparing Qt per-line, Vectorscan per-line,
   and Vectorscan block matched-line sets across Unicode UCP/case folding and
   chunk boundaries, documenting any accepted block-scan exception whitelist.

**Phase P1 (`VS-02`) -- Measurement and regression visibility:**
1. Split benchmark timing into compile, single/block DB creation, scratch
   allocation, matcher cloning, steady-state scan, and end-to-end search.
2. Fix incremental `hitRate` denominator (`searchedLineCount` instead of
   `totalLines`), fix `scripts/run_regex_benchmarks.sh` `case_index` to include
   `search_mode`, and emit CPU/compiler/Vectorscan-commit/ISA/mode metadata.
3. Add fixed-rate live-input benchmarks reporting append-to-visible-match and
   model-update p50/p95/p99 latency, backlog age, event-loop stalls, and
   catch-up time.
4. Run a same-environment `KLOGG_USE_VECTORSCAN=ON/OFF` CI matrix and extend
   the encoding x ANSI x backend x search-path integration corpus.

**Phase P2 (`VS-03`) -- Measurement-gated performance work:**
1. Lazily create the block DB/scratch only when whole-buffer paths need them.
2. Add an observable, evictable compiled-expression cache sharing immutable DBs
   with per-matcher private scratch if repeated compile latency is a measured
   hotspot.
3. Profile block callback, line-offset mapping, and `seenLines` allocations
   before reusing/epoching buffers or switching block vs per-line adaptively.
4. Tune live batching, worker start frequency, merge thresholds, and matcher
   pool limits only against P1 fixed-rate p95/p99 and backlog measurements.
5. Add stage breakdown to `folder_search_benchmark` to separate I/O,
   enumeration, decoding, regex, and context assembly before optimizing.

**Phase P3 (`VS-04`) -- Deliberate long-term experiments:**
1. Review post-5.4.12 upstream fixes individually; backport only small, sourced
   fixes with dedicated regression tests until a new stable release lands.
2. Add deterministic property/fuzz testing with fixed seed and sanitizer runs.
3. Evaluate `FAT_RUNTIME`, AVX512/VBMI, and ARM SVE/SVE2 only as separately
   labelled distribution experiments with target-hardware smoke tests.
4. Design `HS_MODE_STREAM` only for an explicit future multi-line span product
   feature.
5. Treat GPU regex as a separate offline batch-processing research path, not a
   replacement for interactive live filtering.

---

### CI-01: Closed-PR Cache Cleanup Activation

**Status:** Partially Implemented (Tier T1).
`scripts/pr_cache_cleanup.py`, read-only audit workflow, and 21 unit/mutation
tests are complete. A repository administrator must configure the
`pr-cache-cleanup` GitHub environment (required reviewers, prevent self-review,
`master`-only deployment branch), verify it via API, and remove the literal
`&& false` interlock in `.github/workflows/ci-cache-cleanup.yml` (and matching
guard assertions in `tests/scripts/test_pr_cache_cleanup.py`). See
[CI_CACHE_CLEANUP.md](CI_CACHE_CLEANUP.md).

---

### CODE-01: Non-Seekable File Guard In `IndexOperation`

**Status:** Open (Tier T1).
`IndexOperation::doIndex` (`src/logdata/src/logdataworker.cpp`) opens files via
`openFileSharedForReplacement` without checking seekability or regular-file
type, unlike `FullIndexOperation::prepare()` (`source.isSequential()`) and
`openReadOnlyFileForAcquisition()`. Rejecting sequential/non-regular inputs
(FIFOs, pipes, character devices) prevents blocking opens and spurious
`IndexedContentError` crash-report dialogs.

---

### CLI-01: `kloggctl` Offline `schema`, `doctor`, And `--wait`

**Status:** Open (Tier T1).
`src/control/src/controlschema.cpp` is already compiled into `klogg_control`.
Expose offline `kloggctl schema <method>` directly in `controlcli.cpp`, add a
`kloggctl doctor` diagnostic check (binary path, discovery root, shell install
status), and add client-side `--wait` (`operation wait`) polling to simplify
external agent harnesses without changing the GUI/IPC protocol.

---

### PERF-01: ANSI Streaming And Filter Scan Optimization

**Status:** Open (Tier T2).
Under `Strip` or `Render` ANSI modes, `RawLines::buildUtf8Block()` falls back
to UTF-16 `QString` decoding (`decodeLinesStrict()` -> `processAnsiSequences()`
-> `toUtf8()`), accounting for ~67-72% of 500 MB ANSI streaming catch-up time
in [regex-benchmark-results.md](benchmarks/regex-benchmark-results.md). Add a
fast UTF-8 byte-level ANSI stripper in `buildUtf8Block()` (when UTF-8 + no
prefilter) to eliminate UTF-16 round-tripping with zero extra storage; evaluate
cached ANSI-stripped blocks only if profiling shows residual hotspots.

---

### CLI-02: Agent Control P5 And Navigation Gaps

**Status:** Partial (Tier T2).
Close remaining P5/usability gaps in [AGENT_CONTROL_IMPLEMENTATION.md](AGENT_CONTROL_IMPLEMENTATION.md):
1. Add `tab.select` (in-app active tab selection without OS focus steal) and
   `view.set` (`follow` / `wrap` toggles).
2. Add the proposed `Copy command` helper button in `OptionsDialog`.
3. Add `kloggctl` smoke checks to `scripts/verify_ubuntu_deb.sh` and record
   native Windows/Linux packaged IPC acceptance.

---

### DOC-CI: CI Cache Documentation Consolidation

**Status:** Open (Tier T2).
Consolidate duplicated cache/TSan/overlap prose currently repeated across
`docs/CI_ENVIRONMENTS.md`, `docs/ci/MASTER_CACHE_MIGRATION.md`,
`docs/ci/PERFORMANCE_BASELINE.md`, `docs/CI_WINDOWS_OBJECT_CACHE.md`, and
`docs/ci/CI_CACHE_RERUN_RECOVERY.md` into one canonical CI cache architecture
guide, preserving all test-pinned evidence under
`docs/ci/evidence/pr79-39027449860/` and `docs/ci/evidence/master-39091756819/`.

---

### STOR-01: Large-File Storage Phase 2 (`FolderSearchEngine`)

**Status:** Planned (Tier T3).
Migrate `FolderSearchEngine` and `klogg::folder::ScanArena` off spill-backed
full-file byte copying onto a bounded LRU `FolderHandlePool` and
`BoundedLinePositionStorage`, defining explicit retention policy and updating
post-unlink folder tests. Full design in
[LARGE_FILE_STORAGE_ARCHITECTURE.md](LARGE_FILE_STORAGE_ARCHITECTURE.md#phase-2-follow-up-migrating-foldersearchengine-scanarena).

---

### CI-02: Hosted CI Cache Acceptance Cohorts

**Status:** Open (Tier T3).
Execute and record comparable hosted cold + 3-warm workflow cohorts covering
20-30 min end-to-end target, Windows x64/ASan >=90% hit rate & <=15 min target,
Intel macOS TSan pure-`-O1`, and hosted/ARM ADB & iOS native object caches.
See [MASTER_CACHE_MIGRATION.md](ci/MASTER_CACHE_MIGRATION.md#remaining-acceptance-work)
and [CI_WINDOWS_OBJECT_CACHE.md](CI_WINDOWS_OBJECT_CACHE.md).

---

### CODE-02: QuickFind Persistence And Layout Polish

**Status:** Open (Tier T3).
In `src/ui/src/quickfindwidget.cpp`: decide and implement persistence for
`matchWholeWordCheck_` (`quickfind.whole_word` in `Configuration`, wired in
`MainWindow::displayQuickFindBar()`), and review/relax hard `MinimumSize`
constraints on `editQuickFind_` and `notificationText_` that widen `MainWindow`
on narrow screens.

---

### CLI-03: Agent Control `transaction.apply` And Recipe Replay

**Status:** Open (Tier T3).
Add single-document `kloggctl transaction apply --file changes.json --wait`
(orchestrating `transaction.begin` -> staged operations -> `commit`) and
versioned recipe export/import over existing transaction RPCs.

---

### CI-03: Native Core Production Publication And Lock

**Status:** Blocked / Disabled (Tier T3).
Complete real iOS host-tool dependency closure, 7-target ADB/iOS native-core
qualification, signed companion assets, protected publisher workflow
(`.github/workflows/ci-dependencies.yml`), and reviewed `ci/dependencies/lock.json`
activation so ordinary CI runs reuse prebuilt native cores without source
rebuilds.

---

### CI-04: Linux TSan `ccache` And Benchmark Scheduler

**Status:** Deferred (Tier T4).
Requalify the Linux TSan container image with `ccache` if unchanged-build TSan
speedup is needed, and optionally build an automated cold/three-warm cohort
scheduler.

---

### CLI-04: Agent Control Deferred Extensions

**Status:** Deferred (Tier T4).
Multi-visible-participant transactions, continuous-append `filter.apply` on
live/appending files, streaming `events.watch`, granular `highlight.upsert` /
`remove`, capture/device lifecycle control, and substring coordinate mutation.
Current polling and optimistic `highlighter.replace` cover primary workflows
safely.

---

### IO-01: Sequential Read-Ahead Hints

**Status:** Deferred (Tier T4).
Single-file indexing already uses 5 MiB `IndexingBlockSize`, 16-block (80 MiB)
prefetch, and `POSIX_FADV_DONTNEED` on Linux. Optional OS sequential hints
(`POSIX_FADV_SEQUENTIAL` / `FILE_FLAG_SEQUENTIAL_SCAN`) remain low priority.
Memory-mapped files (`mmap`) are explicitly rejected due to `SIGBUS` hazards on
truncating/network files and Windows shared-delete/log-rotation conflicts.
