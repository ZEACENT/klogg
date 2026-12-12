# Large-File Storage Architecture and Follow-up Plan

This document describes the bounded-memory, zero-spill storage architecture for
single-file viewing and searching (Phase 1, shipped) and records the follow-up
design for migrating `FolderSearchEngine` onto the same low-overhead components
(Phase 2, planned).

## Scope and Assumptions

klogg targets three log workflows:

1. **Static files** (including multi-tens-of-gigabytes, multi-billion-line files
   such as large logs or wordlists).
2. **Append-only growing logs** (including log rotation via rename/unlink).
3. **Live log streams** (ADB logcat, iOS log stream).

Sequential scanning during initial open is accepted so klogg preserves exact
line counts, go-to-line navigation, horizontal scroll bounds, and full-file
filtering. In-place overwrites of already-indexed byte ranges are not targeted
by the single-file storage layer.

---

## Phase 1: Single-File Zero-Spill & Bounded-Memory Pipeline (Shipped)

### 1. File-Backed `IndexedContentSnapshot` (Zero Temporary Disk)

- **Implementation:** `klogg::platform::SharedReadOnlyHandle`
  (`src/utils/include/platform/platform_files.h`) + `FileBackedIndexedStorage`
  (`src/logdata/src/indexedcontent.cpp`).
- During `FullIndexOperation` and `FullIndexOperation::prepare`, klogg duplicates
  the already-acquired read-only OS file handle (`F_DUPFD_CLOEXEC` + positional
  `pread` on POSIX; `ReOpenFile` with shared read/write/delete access on Windows).
- Payload bytes are **never** copied into RAM or spilled to `/tmp`.
- On POSIX and Windows, the acquired handle stays bound to the original file
  object even if the pathname is renamed or unlinked (`logrotate`), while
  appends (`PartialIndexOperation`) extend the same incarnation without
  duplicating earlier bytes.
- Change-detection header and tail digests are computed inline during the single
  sequential indexing pass without rewinding or re-reading the source file.
- For large sequential scans (> 64 MiB), `klogg::platform::adviseDontNeed`
  issues `POSIX_FADV_DONTNEED` on Linux to avoid polluting the OS page cache.

### 2. Adaptive-Stride Bounded Line Index (`O(1)` Memory, 16 MiB Cap)

- **Implementation:** `klogg::BoundedLinePositionStorage`
  (`src/logdata/include/boundedlinestorage.h`, default `16 MiB` cap via
  `IndexingSettings::lineIndexMemoryBudget`).
- **Exact mode (small/medium files):** Uses SIMD-compressed
  `CompressedLinePositionStorage` (StreamVByte delta blocks) while resident
  index size stays within half the budget, giving zero-I/O exact lookups.
- **Adaptive sparse mode (very large / multi-billion-line files):** Once the
  exact index would exceed budget, the storage converts in-place into a capped
  checkpoint table (`maxCheckpoints <= budget / sizeof(OffsetInFile)`, even).
  Each time the table fills, even checkpoints are retained in-place and `stride`
  doubles (`2 -> 4 -> 8 -> ...`).
- **Result:** Resident line-index memory is strictly bounded at `<= 16 MiB`
  regardless of file size or line count (e.g., 80 GB / 8.44 billion lines uses
  `<= 16 MiB` with `stride = 4096..8192`, requiring only ~40 KiB per random
  seek and backed by a 4-slot bounded LRU window cache).
- `IndexingData` delegates `getNbLines()` and `allocatedSize()` directly to
  `IndexedContentSnapshot`, eliminating the previously duplicated second line
  table.

### 3. 64-Bit Vertical Scrollbar Clamping

- **Implementation:** `AbstractLogView::updateScrollBars()` and
  `AbstractLogView::verticalScrollToLineNumber()`
  (`src/ui/src/abstractlogview.cpp`).
- Scrollbar range is clamped to `std::numeric_limits<int>::max()` instead of
  `maxValue<LinesCount>()` (`UINT64_MAX`), preventing signed 32-bit `int`
  overflow on files exceeding 2.14 billion lines and activating the existing
  `verticalScrollMultiplicator()` scaling path.

### 4. Paged Compressed Search Results (64 MiB Cap + Lazy Spill)

- **Implementation:** `klogg::PagedSearchResultSet`
  (`src/logdata/include/pagedsearchresults.h`), backing `SearchResultArray` in
  `LogFilteredData` and `LogFilteredDataWorker`.
- Partitions 64-bit line numbers into fixed `2^26`-line chunks (`67,108,864`
  lines/chunk, `<= 8 MiB` worst-case incompressible chunk) using CRoaring
  bitmaps with `runOptimize()` RLE compression and copy-on-write snapshot
  sharing.
- Context-line expansion (`LogFilteredData::buildContextLines()`) operates
  directly on compressed `PagedSearchResultSet` ranges (`addRange` +
  `runOptimize`) rather than materializing `std::set` and
  `klogg::vector<LineNumber>`.
- Normal queries (sparse matches or contiguous runs such as `.*` across 8.44
  billion lines) stay between a few KiB and ~2 MiB with **zero temporary disk**.
  Only pathological incompressible queries exceeding **64 MiB** lazily spill cold
  chunks to a private temporary file and reload them on demand through an LRU
  cache without truncating results.

---

## Phase 2 Follow-up: Migrating `FolderSearchEngine` (`ScanArena`)

`FolderSearchEngine` (`src/logdata/src/foldersearchengine.cpp`) and
`klogg::folder::ScanArena` (`src/logdata/src/folderscanarena.cpp`) currently
still retain scanned bytes and uncompressed 8-byte line boundaries for every
scanned folder member (including zero-match files) using the spill-backed
`IndexedContentBuilder`.

Migrating `FolderSearchEngine` onto the Phase 1 low-overhead components was
intentionally deferred to Phase 2 because it carries distinct multi-file
constraints and test-contract updates:

### Why Phase 2 Is Separate

1. **Independent scanner & arena:** `FolderSearchEngine::scanFile` does not go
   through `LogDataWorker`; it writes interleaved spans from parallel worker
   threads into a single scan-wide `ScanArena`.
2. **Open file-descriptor budget (`EMFILE`):** Unlike single-file `LogData` (1
   open handle), a folder search can span 10,000+ files and cannot keep an open
   handle per scanned member.
3. **Existing post-delete test contracts:** 15+ existing tests across
   `tests/unit/foldersearchengine_test.cpp`,
   `tests/unit/foldersearchresults_test.cpp`, and
   `tests/ui/foldercrawler_test.cpp` delete scanned files immediately after
   scanning and assert that zero-match and marked rows remain readable from
   `ScanArena`.

### Recommended Phase 2 Architecture

1. **Bounded LRU Read-Handle Pool (`FolderHandlePool`):**
   - Replace full-file raw byte copying in `ScanArena` with a scan-wide bounded
     LRU pool of `klogg::platform::SharedReadOnlyHandle` entries (e.g., 32–64
     open handles), keyed by `(filePath, FileIdentity)` and bounded to each
     member's accepted `byteSize` cutoff.
   - `MatchRecord` already stores exact `[lineStartByte, lineEndByte)` ranges
     for matched and context rows, enabling direct bounded positional reads
     without rescanning or duplicating source files to `/tmp`.
2. **Shared Bounded Line Index for Marks & Random Access:**
   - Replace `ScanArena::rowBuilder_` (uncompressed 8-byte/line spill) with
     `klogg::BoundedLinePositionStorage` (either per large member or sharing a
     scan-wide memory budget such as 16–32 MiB) so marked/non-matched line
     lookups remain `O(1)` memory with zero temporary disk spill.
3. **Explicit Retention Policy & Contract Migration:**
   - Decide and document whether small folder members (e.g., `<= 64 KiB` or
     explicitly marked lines only) keep in-memory snapshots while large members
     use the file-backed LRU pool, or whether folder snapshots adopt the same
     static/append-only contract as single-file `LogData`.
   - Update the post-unlink assertions in `foldersearchengine_test.cpp`,
     `foldersearchresults_test.cpp`, `foldercrawler_test.cpp`, and
     `docs/MATCH_SELECTION.md` to match the chosen contract.
   - Add regression tests verifying a folder containing multi-gigabyte files
     scans with zero `/tmp` spill and bounded RSS.
