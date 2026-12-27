/*
 * Copyright (C) 2026 Anton Filimonov and other contributors
 *
 * This file is part of klogg.
 *
 * klogg is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * klogg is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with klogg.  If not, see <http://www.gnu.org/licenses/>.
 */

#include "foldersearchresults.h"

#include <QFile>
#include <QTextCodec>
#include <QThread>

#include "reviewmarks.h"

#include <algorithm>

#include "containers.h"
#include "linetypes.h"
#include "log.h"

namespace {

constexpr size_t kExactWidthRecomputeLimit = 4096;

bool policyChangesVisibleText( const klogg::LineInterpretationPolicy& previous,
                               const klogg::LineInterpretationPolicy& next )
{
    const bool previousStripsAnsi = previous.ansiMode != AnsiProcessingMode::Plain;
    const bool nextStripsAnsi = next.ansiMode != AnsiProcessingMode::Plain;
    return previousStripsAnsi != nextStripsAnsi
           || previous.prefilterPattern != next.prefilterPattern
           || previous.trailingCrPolicy != next.trailingCrPolicy;
}

LineLength boundedRecordUpperLength( const klogg::folder::MatchRecord& record )
{
    const auto rawBytes
        = std::max<int64_t>( 0, record.lineEndByte.get() - record.lineStartByte.get() );
    const auto limit = static_cast<int64_t>( maxValue<LineLength>().get() );
    const auto base = static_cast<int64_t>( record.lineLength.get() );
    const auto clamped = rawBytes >= limit - base ? limit : base + rawBytes;
    return LineLength{ static_cast<LineLength::UnderlyingType>( clamped ) };
}

// Composite cache key: filePath + null separator + codec name. The codec for a
// marks-only file (nullptr / "UTF-8" default) differs from the scanned codec of
// a later match group (e.g. "Shift-JIS"). Without the codec suffix, a cached
// UTF-8 decode for a marks-only file is reused for a match group that has a
// different actual encoding — producing mojibake for the marked lines.
QString markCacheKey( const QString& filePath, QTextCodec* codec )
{
    return filePath + QChar::Null
           + QString::fromLatin1( codec != nullptr ? codec->name() : QByteArrayLiteral( "UTF-8" ) );
}

} // namespace

FolderSearchResults::FolderSearchResults()
    : AbstractLogData()
{
}

FolderSearchResults::~FolderSearchResults() = default;

class FolderSearchResults::ReadSnapshot final : public klogg::LogSnapshot {
  public:
    ReadSnapshot( std::shared_ptr<const SnapshotLayout> layout, klogg::SnapshotScope scope,
                  QHash<QString, QByteArray> encodings, klogg::LineInterpretationPolicy policy )
        : layout_( std::move( layout ) )
        , scope_( scope )
        , encodings_( std::move( encodings ) )
        , policy_( std::move( policy ) )
    {
    }

    LinesCount lineCount() const override
    {
        const LinesCount count{ scope_ == klogg::SnapshotScope::Matches
                                    ? layout_->matches.size() : layout_->presented.size() };
        return count;
    }

    OptionalLineNumber rowForIdentity( const klogg::LogRowId& identity ) const override
    {
        if ( scope_ == klogg::SnapshotScope::Matches ) {
            return layout_->matchRowForIdentity( identity );
        }
        const auto visible = layout_->visibleRowForIdentity( identity );
        if ( !visible ) {
            return {};
        }
        const auto found = std::lower_bound( layout_->presented.begin(), layout_->presented.end(),
                                              visible->get() );
        return found != layout_->presented.end() && *found == visible->get()
            ? OptionalLineNumber{ LineNumber( static_cast<uint64_t>(
                  std::distance( layout_->presented.begin(), found ) ) ) }
            : OptionalLineNumber{};
    }

    OptionalLineNumber presentedRowForIdentity( const klogg::LogRowId& identity ) const override
    {
        if ( scope_ == klogg::SnapshotScope::Matches && !layout_->matchRowForIdentity( identity ) ) {
            return {};
        }
        return layout_->visibleRowForIdentity( identity );
    }

    klogg::SnapshotRow row( LineNumber index ) const override
    {
        const auto& item = at( index );
        const auto local = localLine( item );
        const auto content = source( item );
        return { content->identity( local ), LineNumber( local.get() + 1 ), true,
                 !item.isMarkRow && record( item ).role == klogg::folder::RecordRole::Match };
    }

    std::optional<uint64_t> sourceBytesForLine( LineNumber index ) const override
    {
        const auto& item = at( index );
        const auto content = source( item );
        if ( item.isMarkRow ) return content->sourceBytesForLine( item.markLocalLine );
        const auto& match = record( item );
        const auto start = match.lineStartByte.get();
        const auto end = match.lineEndByte.get();
        if ( start < 0 || end < start || end > content->byteSize() )
            throw klogg::SnapshotError( "Folder snapshot record extent is invalid" );
        return static_cast<uint64_t>( end - start );
    }

    QString lineString( LineNumber index ) const override
    {
        const auto& item = at( index );
        const auto content = source( item );
        const auto path = item.isMarkRow ? item.markFilePath : group( item ).filePath;
        const auto override = encodings_.value( path );
        const auto codec = QTextCodec::codecForName( override ) ? override : content->codecName();
        if ( item.isMarkRow ) {
            return content->readLine( item.markLocalLine, codec, policy_ );
        }
        const auto& match = record( item );
        return content->readRecord( match.lineStartByte.get(),
                                    match.lineEndByte.get() - match.lineStartByte.get(), codec,
                                    policy_ );
    }

  private:
    VisibleRow at( LineNumber index ) const
    {
        if ( index.get() >= lineCount().get() ) {
            throw klogg::SnapshotError( "Folder row is outside the snapshot" );
        }
        if ( scope_ == klogg::SnapshotScope::Matches ) {
            const auto& reference = layout_->matches[ index.get() ];
            return { LineKind::Data, false, reference.fileId, reference.matchIndex, 0_lnum, {} };
        }
        return ( *layout_->visible )[ layout_->presented[ index.get() ] ];
    }
    const klogg::folder::FileGroup& group( const VisibleRow& item ) const
    {
        return *layout_->groups.at( static_cast<size_t>( item.fileId ) );
    }
    const klogg::folder::MatchRecord& record( const VisibleRow& item ) const
    {
        return group( item ).matches.at( item.matchIndex );
    }
    LineNumber localLine( const VisibleRow& item ) const
    {
        return item.isMarkRow ? item.markLocalLine : record( item ).localLine;
    }
    klogg::folder::ScannedFileContent::Ptr source( const VisibleRow& item ) const
    {
        auto content = item.isMarkRow ? layout_->sources.value( item.markFilePath )
                                      : group( item ).content;
        if ( !content ) {
            throw klogg::SnapshotError( "Folder member has no retained scanned source version" );
        }
        return content;
    }

    std::shared_ptr<const SnapshotLayout> layout_;
    klogg::SnapshotScope scope_;
    QHash<QString, QByteArray> encodings_;
    klogg::LineInterpretationPolicy policy_;
};

klogg::LogSnapshot::Ptr
FolderSearchResults::createReadSnapshot( klogg::SnapshotScope scope ) const
{
    SharedLock lock( dataMutex_ );
    if ( !retentionError_.isEmpty() ) {
        throw klogg::SnapshotError( retentionError_.toStdString() );
    }
    // QHash is implicitly shared; acquiring the immutable layout and frozen
    // format choices does not copy the potentially million-record result set.
    return std::make_shared<ReadSnapshot>( snapshotLayout_, scope, encodingOverrides_,
                                           interpretationPolicy_ );
}

std::optional<klogg::folder::FileId>
FolderSearchResults::SnapshotLayout::memberForIdentity( const klogg::LogRowId& identity ) const
{
    if ( identity.origin != klogg::LogRowId::Origin::IndexedFile ) {
        return {};
    }
    const auto found = members.find( { identity.incarnation, identity.member } );
    return found == members.end() ? std::optional<klogg::folder::FileId>{}
                                  : std::optional<klogg::folder::FileId>{ found->second };
}

uint64_t FolderSearchResults::SnapshotLayout::localLine( const VisibleRow& item ) const
{
    return item.isMarkRow ? item.markLocalLine.get()
        : groups[ static_cast<size_t>( item.fileId ) ]->matches[ item.matchIndex ].localLine.get();
}

OptionalLineNumber
FolderSearchResults::SnapshotLayout::visibleRowForIdentity( const klogg::LogRowId& identity ) const
{
    const auto member = memberForIdentity( identity );
    if ( !member || !visible ) {
        return {};
    }
    // Layout rows are ordered by group and local line. Headers sort before all
    // source rows, including source line zero. Missing/hidden rows must not map
    // to the next greater line returned by lower_bound.
    const auto found = std::lower_bound( visible->begin(), visible->end(), identity.row,
        [this, file = *member]( const VisibleRow& item, uint64_t target ) {
            if ( item.fileId != file ) {
                return item.fileId < file;
            }
            return item.kind == LineKind::Header || localLine( item ) < target;
        } );
    if ( found == visible->end() || found->fileId != *member
         || found->kind == LineKind::Header || localLine( *found ) != identity.row ) {
        return {};
    }
    return LineNumber( static_cast<uint64_t>( std::distance( visible->begin(), found ) ) );
}

OptionalLineNumber
FolderSearchResults::SnapshotLayout::matchRowForIdentity( const klogg::LogRowId& identity ) const
{
    const auto member = memberForIdentity( identity );
    if ( !member ) {
        return {};
    }
    const auto found = std::lower_bound( matches.begin(), matches.end(), identity.row,
        [this, file = *member]( const MatchRow& item, uint64_t target ) {
            return item.fileId < file || ( item.fileId == file
                && groups[ static_cast<size_t>( item.fileId ) ]->matches[ item.matchIndex ]
                       .localLine.get() < target );
        } );
    if ( found == matches.end() || found->fileId != *member
         || groups[ static_cast<size_t>( found->fileId ) ]->matches[ found->matchIndex ]
                .localLine.get() != identity.row ) {
        return {};
    }
    return LineNumber( static_cast<uint64_t>( std::distance( matches.begin(), found ) ) );
}

OptionalLineNumber FolderSearchResults::rowForIdentity( const klogg::LogRowId& identity ) const
{
    SharedLock lock( dataMutex_ );
    return snapshotLayout_->visibleRowForIdentity( identity );
}

bool FolderSearchResults::containsRowIdentity( const klogg::LogRowId& identity ) const
{
    if ( identity.origin != klogg::LogRowId::Origin::IndexedFile ) {
        return false;
    }
    SharedLock lock( dataMutex_ );
    const auto member = retainedMembers_.find( { identity.incarnation, identity.member } );
    return member != retainedMembers_.end() && identity.row < member->second.lineCount.get();
}

std::optional<klogg::folder::SourceRef>
FolderSearchResults::sourceForIdentity( const klogg::LogRowId& identity ) const
{
    if ( identity.origin != klogg::LogRowId::Origin::IndexedFile ) return {};
    SharedLock lock( dataMutex_ );
    const auto member = retainedMembers_.find( { identity.incarnation, identity.member } );
    if ( member == retainedMembers_.end() || identity.row >= member->second.lineCount.get() ) return {};
    return klogg::folder::SourceRef{ member->second.filePath, LineNumber( identity.row ) };
}

void FolderSearchResults::retainSourceMetadata( const klogg::folder::FileGroup& group,
    QHash<QString, klogg::folder::ScannedFileContent::Ptr>& sources, RetainedMembers& members )
{
    if ( !group.content ) return;
    const auto previous = sources.value( group.filePath );
    if ( previous ) {
        const auto identity = previous->identity( 0_lnum );
        members.erase( { identity.incarnation, identity.member } );
    }
    const auto identity = group.content->identity( 0_lnum );
    members.insert_or_assign( { identity.incarnation, identity.member },
        RetainedMember{ group.content->lineCount(), group.filePath } );
    sources.insert( group.filePath, group.content );
}

bool FolderSearchResults::retainSource( const klogg::folder::FileGroup& group )
{
    if ( !group.retentionError.isEmpty() && retentionError_.isEmpty() ) {
        retentionError_ = group.filePath + QLatin1String( ": " ) + group.retentionError;
    }
    retainSourceMetadata( group, retainedSources_, retainedMembers_ );
    if ( !group.retentionError.isEmpty() ) {
        return true;
    }
    if ( group.content && marksStore_ && visibility_ != Visibility::Matches ) {
        const auto marks = marksStore_->constFind( group.filePath );
        return marks != marksStore_->cend() && !marks.value().empty();
    }
    return false;
}

std::shared_ptr<const FolderSearchResults::SnapshotLayout>
FolderSearchResults::buildSnapshotLayout( const LayoutInput& input,
                                          const LayoutProjection& projection )
{
    const auto& groups = input.groups.get();
    const auto& sources = input.sources.get();
    auto layout = std::make_shared<SnapshotLayout>();
    layout->groups = groups;
    layout->visible = projection.visible;
    layout->presented.reserve( projection.visible->size() );
    for ( size_t index = 0; index < projection.visible->size(); ++index ) {
        const auto& row = ( *projection.visible )[ index ];
        if ( row.kind != LineKind::Header ) {
            layout->presented.push_back( index );
        }
        if ( row.isMarkRow && !layout->sources.contains( row.markFilePath ) ) {
            // Match records already own group.content. Only visible marked
            // nonmatches need this lookup: sharing the entire registry would
            // detach/copy every earlier member on each streaming insertion.
            layout->sources.insert( row.markFilePath, sources.value( row.markFilePath ) );
        }
    }
    const auto registerMember = [&]( const klogg::folder::ScannedFileContent::Ptr& source,
                                     klogg::folder::FileId file ) {
        if ( source ) {
            const auto identity = source->identity( 0_lnum );
            layout->members.emplace( std::make_pair( identity.incarnation, identity.member ), file );
        }
    };
    for ( size_t file = 0; file < groups.size(); ++file ) {
        registerMember( groups[ file ]->content, static_cast<klogg::folder::FileId>( file ) );
        const auto& records = groups[ file ]->matches;
        for ( size_t match = 0; match < records.size(); ++match ) {
            if ( records[ match ].role == klogg::folder::RecordRole::Match ) {
                layout->matches.push_back( { static_cast<klogg::folder::FileId>( file ), match } );
            }
        }
    }
    for ( size_t file = 0; file < projection.markGroups.size(); ++file ) {
        registerMember( sources.value( projection.markGroups[ file ].filePath ),
                        static_cast<klogg::folder::FileId>( groups.size() + file ) );
    }
    return layout;
}

void FolderSearchResults::setResults( std::vector<klogg::folder::FileGroup> groups )
{
    {
        UniqueLock lock( dataMutex_ );
        groups_.clear();
        retainedSources_.clear();
        retainedMembers_.clear();
        retentionError_.clear();
        groups_.reserve( groups.size() );
        for ( auto& group : groups ) {
            retainSource( group );
            if ( !group.matches.empty() ) {
                groups_.push_back( std::make_shared<const klogg::folder::FileGroup>(
                    std::move( group ) ) );
            }
        }

        // setResults has no full folder-membership input, so retain its legacy
        // unrestricted marks-only behavior. Folder streaming searches use
        // beginSearch(expectedFileOrder) for membership-aware filtering.
        expectedFilePaths_.clear();
        restrictMarksToExpectedFiles_ = false;
        matchLengthsInvalidated_ = false;
        resetFileCaches();

        // NOTE: setResults resets collapse (it is a full result-set replacement, not
        // the live re-search path -- startSearch uses beginSearch, which preserves
        // collapse via snapshotCollapsedPaths/reapplyCollapseForLastGroup). Callers
        // that need preservation here should snapshot filePaths the same way.
        collapsed_.clear();
        rebuildVisibleRows();
    }
    // Emitted after the lock is released: receivers re-enter the getters.
    Q_EMIT layoutChanged();
}

void FolderSearchResults::snapshotCollapsedPaths()
{
    // Only (re)snapshot while groups_ still holds the current result set. A
    // follow-up beginSearch can fire before the previous one's scan has streamed
    // any groups back (e.g. the context combobox and spinbox each trigger a
    // re-scan); at that point groups_ is empty and re-snapshotting would clobber
    // the snapshot just captured. Keep the existing pendingCollapsePaths_ so it
    // survives until the groups actually stream back in.
    if ( groups_.empty() ) {
        return;
    }
    pendingCollapsePaths_.clear();
    for ( const auto fid : collapsed_ ) {
        if ( fid >= 0 && fid < static_cast<int>( groups_.size() ) ) {
            pendingCollapsePaths_.insert( groups_[ static_cast<size_t>( fid ) ]->filePath );
        }
    }
}

void FolderSearchResults::reapplyCollapseForLastGroup()
{
    if ( groups_.empty() ) {
        return;
    }
    const auto& lastPath = groups_.back()->filePath;
    const auto fid = static_cast<int>( groups_.size() ) - 1;
    if ( pendingCollapsePaths_.contains( lastPath ) ) {
        collapsed_.insert( fid );
    }
    else {
        // The group just added was NOT in the collapse snapshot. Remove any
        // stale collapsed_ entry a marks-only group may have set at this FileId
        // before the real group arrived (marks-group FileIds shift when later
        // match groups stream in). Without the removal the stale entry leaks
        // to the real group now occupying this index.
        collapsed_.remove( fid );
    }
}

void FolderSearchResults::beginSearch( const QStringList& expectedFileOrder )
{
    {
        UniqueLock lock( dataMutex_ );
        // Preserve collapse across this re-scan: snapshot which filePaths are collapsed
        // BEFORE groups_ is rebuilt and FileIds are reassigned, then re-apply as groups
        // stream back in (addFileGroup/flushPending). Without this, a context-line
        // change (which re-scans via beginSearch) would expand every collapsed group.
        snapshotCollapsedPaths();
        groups_.clear();
        retainedSources_.clear();
        retainedMembers_.clear();
        retentionError_.clear();
        expectedFilePaths_.clear();
        for ( const auto& filePath : expectedFileOrder ) {
            expectedFilePaths_.insert( filePath );
        }
        restrictMarksToExpectedFiles_ = true;
        matchLengthsInvalidated_ = false;
        resetFileCaches();
        collapsed_.clear();
        pendingByIndex_.assign( static_cast<size_t>( expectedFileOrder.size() ),
                                std::nullopt );
        nextExpectedIndex_ = 0;
        rebuildVisibleRows();
    }
    Q_EMIT layoutChanged();
}

void FolderSearchResults::addFileGroup( int fileIndex, klogg::folder::FileGroup group )
{
    bool appended = false;
    {
        UniqueLock lock( dataMutex_ );
        if ( fileIndex < 0 || static_cast<size_t>( fileIndex ) >= pendingByIndex_.size() ) {
            return;
        }
        pendingByIndex_[ static_cast<size_t>( fileIndex ) ] = std::move( group );

        // Drain every consecutive completed predecessor from the cursor. This makes
        // the display order always match enumeration order, no matter which file
        // finished first: file[5] cannot appear until file[0..4] are all committed.
        while ( nextExpectedIndex_ < pendingByIndex_.size() ) {
            auto& pending = pendingByIndex_[ nextExpectedIndex_ ];
            if ( !pending.has_value() ) {
                break;
            }
            auto& completed = pending.value();
            const bool sourceChanged = retainSource( completed );
            appended = appended || sourceChanged;
            if ( !completed.matches.empty() ) {
                groups_.push_back( std::make_shared<const klogg::folder::FileGroup>(
                    std::move( completed ) ) );
                reapplyCollapseForLastGroup();
                appended = true;
            }
            pending.reset();
            ++nextExpectedIndex_;
        }
        if ( appended ) {
            rebuildVisibleRows();
        }
    }
    if ( appended ) {
        Q_EMIT layoutChanged();
    }
}

void FolderSearchResults::flushPending()
{
    bool appended = false;
    {
        UniqueLock lock( dataMutex_ );
        // Commit every remaining present group, skipping missing/empty slots (an
        // interrupted scan may leave a predecessor that will never arrive).
        while ( nextExpectedIndex_ < pendingByIndex_.size() ) {
            auto& pending = pendingByIndex_[ nextExpectedIndex_ ];
            if ( pending.has_value() ) {
                auto& completed = pending.value();
                const bool sourceChanged = retainSource( completed );
                appended = appended || sourceChanged;
                if ( !completed.matches.empty() ) {
                    groups_.push_back( std::make_shared<const klogg::folder::FileGroup>(
                        std::move( completed ) ) );
                    reapplyCollapseForLastGroup();
                    appended = true;
                }
            }
            pending.reset();
            ++nextExpectedIndex_;
        }

        pendingCollapsePaths_.clear(); // the snapshot lives exactly one search cycle

        if ( appended ) {
            rebuildVisibleRows();
        }
    }
    if ( appended ) {
        Q_EMIT layoutChanged();
    }
}

LineKind FolderSearchResults::lineKind( LineNumber visibleIndex ) const
{
    SharedLock lock( dataMutex_ );
    const auto* row = visibleRowAt( visibleIndex );
    return row ? row->kind : LineKind::Data;
}

bool FolderSearchResults::isMatchRow( LineNumber visibleIndex ) const
{
    SharedLock lock( dataMutex_ );
    const auto* row = visibleRowAt( visibleIndex );
    if ( row == nullptr || row->kind != LineKind::Data || row->isMarkRow ) {
        return false;
    }
    const auto& group = *groups_[ static_cast<size_t>( row->fileId ) ];
    return group.matches[ row->matchIndex ].role == klogg::folder::RecordRole::Match;
}

QString FolderSearchResults::unavailableMarkLineText()
{
    return QStringLiteral( "<marked line unavailable: file too large for this encoding>" );
}

FolderSearchResults::MarkLineTextStatus
FolderSearchResults::markLineTextStatus( LineNumber visibleIndex ) const
{
    QString filePath;
    QTextCodec* codec = nullptr;
    {
        SharedLock lock( dataMutex_ );
        const auto* row = visibleRowAt( visibleIndex );
        // Non-mark rows read text from MatchRecord byte offsets -- never capped.
        if ( row == nullptr || !row->isMarkRow ) {
            return MarkLineTextStatus::Available;
        }
        filePath = row->markFilePath;
        if ( retainedSources_.contains( filePath ) ) {
            return MarkLineTextStatus::Available;
        }
        codec = codecForFile( filePath );
    }
    return markLineTextStatusFor( filePath, codec );
}

FolderSearchResults::MarkLineTextStatus
FolderSearchResults::markLineTextStatusFor( const QString& filePath, QTextCodec* codec ) const
{
    // Byte-newline-safe files read by seek: text is always fetchable, any size.
    if ( codecIsByteNewlineSafe( codec ) ) {
        return MarkLineTextStatus::Available;
    }
    // Stateful codec: text comes from the whole-file cache. Populate it (a
    // transient open failure caches nothing and would otherwise flip the status
    // to Unavailable spuriously), then report Unavailable only when the cached
    // entry is present-but-empty -- the over-cap signature ensureMarkLines logs.
    ensureMarkLines( filePath, codec );
    std::lock_guard<std::mutex> ioLock( fileIoMutex_ );
    const auto cacheIt = markLineCache_.constFind( markCacheKey( filePath, codec ) );
    if ( cacheIt != markLineCache_.cend() && cacheIt->empty() ) {
        return MarkLineTextStatus::Unavailable;
    }
    return MarkLineTextStatus::Available;
}

klogg::folder::FileId FolderSearchResults::fileIdForLine( LineNumber visibleIndex ) const
{
    SharedLock lock( dataMutex_ );
    const auto* row = visibleRowAt( visibleIndex );
    return row ? row->fileId : klogg::folder::FileId{ -1 };
}

klogg::folder::SourceRef FolderSearchResults::sourceForLine( LineNumber visibleIndex ) const
{
    SharedLock lock( dataMutex_ );
    const auto* row = visibleRowAt( visibleIndex );
    if ( row == nullptr ) {
        return {};
    }
    // Mark rows carry their own (filePath, localLine) -- they may belong to a
    // marks-only file with no entry in groups_.
    if ( row->isMarkRow ) {
        return klogg::folder::SourceRef{ row->markFilePath, row->markLocalLine };
    }
    if ( row->fileId < 0 || row->fileId >= static_cast<int>( groups_.size() ) ) {
        return {};
    }

    klogg::folder::SourceRef ref;
    ref.filePath = groups_[ static_cast<size_t>( row->fileId ) ]->filePath;
    if ( row->kind == LineKind::Data ) {
        const auto& matches = groups_[ static_cast<size_t>( row->fileId ) ]->matches;
        if ( row->matchIndex < matches.size() ) {
            ref.localLine = matches[ row->matchIndex ].localLine;
        }
    }
    return ref;
}

std::vector<LineNumber> FolderSearchResults::matchLinesForFile( const QString& filePath ) const
{
    SharedLock lock( dataMutex_ );
    std::vector<LineNumber> out;
    // Linear scan of groups_ (small: number of files with matches). groups are
    // unique per file, so we stop at the first match. Reads groups_, not
    // visibleRows_, so collapse state has no effect.
    for ( const auto& g : groups_ ) {
        if ( g->filePath == filePath ) {
            out.reserve( g->matches.size() );
            for ( const auto& record : g->matches ) {
                // Context rows (grep -A/-B/-C) are not matches: keep them out of
                // the main-view overview marks.
                if ( record.role == klogg::folder::RecordRole::Match ) {
                    out.push_back( record.localLine );
                }
            }
            break;
        }
    }
    return out;
}

klogg::folder::FileId FolderSearchResults::groupCount() const
{
    SharedLock lock( dataMutex_ );
    return static_cast<klogg::folder::FileId>( groups_.size() );
}

LineNumber FolderSearchResults::maxLocalLine() const
{
    SharedLock lock( dataMutex_ );
    return maxLocalLine_;
}

void FolderSearchResults::toggleCollapse( klogg::folder::FileId fileId )
{
    {
        UniqueLock lock( dataMutex_ );
        // Marks-only groups use FileId = groups_.size() + idx, so the valid range
        // covers both real and marks-only groups.
        const int totalGroups = static_cast<int>( groups_.size() + marksGroups_.size() );
        if ( fileId < 0 || fileId >= totalGroups ) {
            return;
        }
        if ( collapsed_.contains( fileId ) ) {
            collapsed_.remove( fileId );
        }
        else {
            collapsed_.insert( fileId );
        }
        rebuildVisibleRows();
    }
    Q_EMIT layoutChanged();
}

void FolderSearchResults::setCollapsed( klogg::folder::FileId fileId, bool collapsed )
{
    {
        UniqueLock lock( dataMutex_ );
        const int totalGroups = static_cast<int>( groups_.size() + marksGroups_.size() );
        if ( fileId < 0 || fileId >= totalGroups ) {
            return;
        }
        if ( collapsed ) {
            collapsed_.insert( fileId );
        }
        else {
            collapsed_.remove( fileId );
        }
        rebuildVisibleRows();
    }
    Q_EMIT layoutChanged();
}

void FolderSearchResults::collapseAll()
{
    {
        UniqueLock lock( dataMutex_ );
        collapsed_.clear();
        const int totalGroups = static_cast<int>( groups_.size() + marksGroups_.size() );
        for ( klogg::folder::FileId i = 0; i < totalGroups; ++i ) {
            collapsed_.insert( i );
        }
        rebuildVisibleRows();
    }
    Q_EMIT layoutChanged();
}

void FolderSearchResults::expandAll()
{
    {
        UniqueLock lock( dataMutex_ );
        collapsed_.clear();
        rebuildVisibleRows();
    }
    Q_EMIT layoutChanged();
}

bool FolderSearchResults::isCollapsed( klogg::folder::FileId fileId ) const
{
    SharedLock lock( dataMutex_ );
    return collapsed_.contains( fileId );
}

// --- AbstractLogData ---

QString FolderSearchResults::doGetLineString( LineNumber line ) const
try {
    SharedLock lock( dataMutex_ );
    const auto* row = visibleRowAt( line );
    if ( row == nullptr ) {
        return {};
    }
    if ( row->isMarkRow ) {
        // Release dataMutex_ before the (capped) file read+decode so mutators
        // (streaming search commits) are not blocked; codec is resolved under
        // the lock. readMarkLine takes only fileIoMutex_.
        const QString filePath = row->markFilePath;
        const LineNumber localLine = row->markLocalLine;
        QTextCodec* const codec = codecForFile( filePath );
        const auto retained = retainedSources_.value( filePath );
        const auto policy = interpretationPolicy_;
        lock.unlock();
        if ( retained ) {
            return readRetainedMarkLine( filePath, localLine, codec, retained, policy );
        }
        // A mark row whose text is unavailable BY DESIGN (over-cap stateful
        // codec) renders an explicit placeholder, not a silent blank line -- so
        // the user can tell "text could not be loaded" apart from "the line is
        // empty" (the original 16 MiB defect showed an unexplained blank row).
        // The status is evaluated on the identity captured under the lock
        // above: re-resolving the visible row here could race a streaming
        // commit and attribute the placeholder to the wrong row.
        if ( markLineTextStatusFor( filePath, codec ) == MarkLineTextStatus::Unavailable ) {
            return unavailableMarkLineText();
        }
        return readMarkLine( filePath, localLine, codec, policy );
    }
    if ( row->kind == LineKind::Header ) {
        if ( row->fileId >= 0 && row->fileId < static_cast<int>( groups_.size() ) ) {
            return headerText( row->fileId );
        }
        // Marks-only group header (fileId = groups_.size() + marksGroupIndex).
        const auto mgi = static_cast<size_t>( row->fileId - static_cast<int>( groups_.size() ) );
        if ( mgi < marksGroups_.size() ) {
            return marksGroupHeader( mgi );
        }
        return {};
    }
    return readMatchLine( row->fileId, row->matchIndex, interpretationPolicy_ );
}
catch ( const klogg::SnapshotError& error ) {
    // Ordinary presentation preserves its historical unavailable/empty result;
    // immutable snapshot reads deliberately do not catch or mask this failure.
    LOG_WARNING << "Folder presentation cannot read source:" << error.what();
    return {};
}

klogg::vector<AnsiColorSpan> FolderSearchResults::doGetLineAnsiColors( LineNumber line ) const
try {
    SharedLock lock( dataMutex_ );
    const auto policy = interpretationPolicy_;
    if ( policy.ansiMode != AnsiProcessingMode::Render ) {
        return {};
    }
    const auto* row = visibleRowAt( line );
    if ( row == nullptr || row->kind == LineKind::Header ) {
        return {};
    }
    const klogg::LineInterpretationPolicy rawPolicy{
        AnsiProcessingMode::Plain, {}, policy.trailingCrPolicy };
    if ( row->isMarkRow ) {
        const QString filePath = row->markFilePath;
        const LineNumber localLine = row->markLocalLine;
        QTextCodec* const codec = codecForFile( filePath );
        const auto retained = retainedSources_.value( filePath );
        lock.unlock();
        if ( retained ) {
            return retained->readLineAnsiColors(
                localLine, codec ? codec->name() : QByteArrayLiteral( "UTF-8" ), policy );
        }
        if ( markLineTextStatusFor( filePath, codec ) == MarkLineTextStatus::Unavailable ) {
            return {};
        }
        return policy.processLine( readMarkLine( filePath, localLine, codec, rawPolicy ) )
            .colorSpans;
    }
    if ( row->fileId < 0 || row->fileId >= static_cast<int>( groups_.size() ) ) {
        return {};
    }
    const auto& group = *groups_[ static_cast<size_t>( row->fileId ) ];
    if ( row->matchIndex >= group.matches.size() ) {
        return {};
    }
    if ( group.content ) {
        const auto& record = group.matches[ row->matchIndex ];
        QTextCodec* const codec = codecForFile( group.filePath );
        return group.content->readRecordAnsiColors(
            record.lineStartByte.get(), record.lineEndByte.get() - record.lineStartByte.get(),
            codec ? codec->name() : QByteArrayLiteral( "UTF-8" ), policy );
    }
    return policy.processLine( readMatchLine( row->fileId, row->matchIndex, rawPolicy ) )
        .colorSpans;
}
catch ( const klogg::SnapshotError& error ) {
    LOG_WARNING << "Folder presentation cannot read ANSI colors:" << error.what();
    return {};
}

QString FolderSearchResults::doGetExpandedLineString( LineNumber line ) const
{
    // doGetLineString takes the shared lock itself.
    return untabify( doGetLineString( line ) );
}

klogg::vector<QString> FolderSearchResults::doGetLines( LineNumber first, LinesCount number ) const
{
    klogg::vector<QString> result;
    result.reserve( number.get() );
    for ( LinesCount::UnderlyingType i = 0; i < number.get(); ++i ) {
        result.push_back( doGetLineString( first + LinesCount( i ) ) );
    }
    return result;
}

klogg::vector<QString> FolderSearchResults::doGetExpandedLines( LineNumber first,
                                                                LinesCount number ) const
{
    klogg::vector<QString> result;
    result.reserve( number.get() );
    for ( LinesCount::UnderlyingType i = 0; i < number.get(); ++i ) {
        result.push_back( doGetExpandedLineString( first + LinesCount( i ) ) );
    }
    return result;
}

LineNumber FolderSearchResults::doGetLineNumber( LineNumber index ) const
{
    // sourceForLine takes the shared lock itself; do not double-lock here --
    // recursive shared_lock on std::shared_mutex is UB and deadlocks on Linux
    // when a mutation thread is waiting between the two acquisitions.
    // The results view is a cross-file listing: the "line number" of a row is
    // the 0-based local line in its SOURCE file (single-file filtered views
    // map to the underlying file's line, so copy-with-line-numbers and the
    // other getLineNumber consumers see real source lines). Header rows have
    // no source line; sourceForLine returns localLine 0 for them.
    return sourceForLine( index ).localLine;
}

bool FolderSearchResults::doIsLineCopyable( LineNumber index ) const
{
    // lineKind takes the shared lock itself; do not double-lock here.
    // Group headers are UI chrome (path + count), not source lines: exclude
    // them from the clipboard / search-composition text.
    return lineKind( index ) != LineKind::Header;
}

void FolderSearchResults::setEncodingOverrideForFile( const QString& filePath,
                                                      const QByteArray& encoding )
{
    if ( filePath.isEmpty() || encoding.isEmpty() ) {
        return;
    }
    {
        UniqueLock lock( dataMutex_ );
        const auto previous = encodingOverrides_.constFind( filePath );
        if ( previous != encodingOverrides_.cend() && previous.value() == encoding ) {
            return;
        }
        encodingOverrides_.insert( filePath, encoding );
        // Cached whole-file decoded mark lines (only multi-byte/stateful codecs
        // use that path) and cached seek-path mark text were decoded with the
        // old codec; drop every entry for this file (keys are filePath + NUL +
        // ...) so the next fetch re-decodes with the override. Lock order
        // dataMutex_ -> fileIoMutex_.
        std::lock_guard<std::mutex> io( fileIoMutex_ );
        const QString prefix = filePath + QChar::Null;
        for ( auto it = markLineCache_.begin(); it != markLineCache_.end(); ) {
            it = it.key().startsWith( prefix ) ? markLineCache_.erase( it ) : std::next( it );
        }
        clearMarkTextCacheForFile( filePath );
    }
    notifyInterpretationChanged();
    Q_EMIT layoutChanged();
}

void FolderSearchResults::clearEncodingOverrideForFile( const QString& filePath )
{
    // QHash::remove() returns a bool on Qt 6.9 / MSVC, and `bool > 0` trips
    // C4804 ("unsafe use of type 'bool'") which /WX turns into a hard error
    // on the Windows x64-qt6 build. `!= 0` is unambiguous for both bool and
    // integral return types.
    bool removed = false;
    {
        UniqueLock lock( dataMutex_ );
        removed = encodingOverrides_.remove( filePath ) != 0;
        if ( removed ) {
            // Same composite-key sweep as setEncodingOverrideForFile (both the
            // whole-file line cache and the seek-path text cache).
            std::lock_guard<std::mutex> io( fileIoMutex_ );
            const QString prefix = filePath + QChar::Null;
            for ( auto it = markLineCache_.begin(); it != markLineCache_.end(); ) {
                it = it.key().startsWith( prefix ) ? markLineCache_.erase( it )
                                                   : std::next( it );
            }
            clearMarkTextCacheForFile( filePath );
        }
    }
    if ( removed ) {
        notifyInterpretationChanged();
        Q_EMIT layoutChanged();
    }
}

LinesCount FolderSearchResults::doGetNbLine() const
{
    SharedLock lock( dataMutex_ );
    const LinesCount count{ visibleRows_->size() };
    return count;
}

LineLength FolderSearchResults::doGetMaxLength() const
{
    SharedLock lock( dataMutex_ );
    return maxLength_;
}

LineLength FolderSearchResults::doGetLineLength( LineNumber line ) const
try {
    SharedLock lock( dataMutex_ );
    const auto* row = visibleRowAt( line );
    if ( row == nullptr ) {
        return 0_length;
    }
    if ( row->isMarkRow ) {
        const QString filePath = row->markFilePath;
        const LineNumber localLine = row->markLocalLine;
        QTextCodec* const codec = codecForFile( filePath );
        const auto retained = retainedSources_.value( filePath );
        const auto policy = interpretationPolicy_;
        lock.unlock();
        auto text = retained
            ? readRetainedMarkLine( filePath, localLine, codec, retained, policy )
            : readMarkLine( filePath, localLine, codec, policy );
        const LineLength length{ untabify( std::move( text ) ).size() };
        return length;
    }
    if ( row->kind == LineKind::Header ) {
        if ( row->fileId >= 0 && row->fileId < static_cast<int>( groups_.size() ) ) {
            return LineLength( headerText( row->fileId ).size() );
        }
        const auto mgi = static_cast<size_t>( row->fileId - static_cast<int>( groups_.size() ) );
        if ( mgi < marksGroups_.size() ) {
            return LineLength( marksGroupHeader( mgi ).size() );
        }
        return 0_length;
    }
    if ( row->fileId >= 0 && row->fileId < static_cast<int>( groups_.size() ) ) {
        const auto& matches = groups_[ static_cast<size_t>( row->fileId ) ]->matches;
        if ( row->matchIndex < matches.size() ) {
            if ( matchLengthsInvalidated_ ) {
                return LineLength{
                    untabify( readMatchLine( row->fileId, row->matchIndex, interpretationPolicy_ ) )
                        .size() };
            }
            return matches[ row->matchIndex ].lineLength;
        }
    }
    return 0_length;
}
catch ( const klogg::SnapshotError& ) {
    return 0_length;
}

void FolderSearchResults::setInterpretationPolicy( const klogg::LineInterpretationPolicy& policy )
{
    bool changed = false;
    {
        UniqueLock lock( dataMutex_ );
        if ( interpretationPolicy_ != policy ) {
            const bool textChanged = policyChangesVisibleText( interpretationPolicy_, policy );
            interpretationPolicy_ = policy;
            changed = true;
            {
                std::lock_guard<std::mutex> ioLock( fileIoMutex_ );
                markLineCache_.clear();
                markTextCache_.clear();
                markTextCacheBytes_ = 0;
            }
            if ( textChanged ) {
                matchLengthsInvalidated_ = true;
                refreshInterpretedMaxLengthLocked();
            }
        }
    }
    if ( changed ) {
        notifyInterpretationChanged();
        Q_EMIT layoutChanged();
    }
}

klogg::LineInterpretationPolicy FolderSearchResults::interpretationPolicy() const
{
    SharedLock lock( dataMutex_ );
    return interpretationPolicy_;
}

void FolderSearchResults::setPrefilter( const QString& prefilterPattern )
{
    auto nextPolicy = interpretationPolicy();
    nextPolicy.prefilterPattern
        = QRegularExpression( prefilterPattern, QRegularExpression::CaseInsensitiveOption );
    setInterpretationPolicy( nextPolicy );
}

void FolderSearchResults::setAnsiProcessingMode( AnsiProcessingMode mode )
{
    auto nextPolicy = interpretationPolicy();
    nextPolicy.ansiMode = mode;
    setInterpretationPolicy( nextPolicy );
}

AnsiProcessingMode FolderSearchResults::ansiProcessingMode() const
{
    SharedLock lock( dataMutex_ );
    return interpretationPolicy_.ansiMode;
}

void FolderSearchResults::doSetDisplayEncoding( const char* encoding )
{
    if ( encoding != nullptr ) {
        UniqueLock lock( dataMutex_ );
        displayEncodingName_ = encoding;
    }
}

QTextCodec* FolderSearchResults::doGetDisplayEncoding() const
{
    SharedLock lock( dataMutex_ );
    return QTextCodec::codecForName( displayEncodingName_ );
}

void FolderSearchResults::doAttachReader() const
{
    // File handles are opened lazily by fileForGroup() on first text fetch.
}

void FolderSearchResults::doDetachReader() const
{
    // Release cached file handles; they are re-opened lazily if needed again.
    UniqueLock lock( dataMutex_ );
    std::lock_guard<std::mutex> io( fileIoMutex_ );
    for ( auto& slot : openFiles_ ) {
        if ( slot ) {
            slot->close();
        }
    }
}

// --- private ---

void FolderSearchResults::resetFileCaches()
{
    // Full replacement boundary. The caller holds dataMutex_ uniquely, so the
    // documented lock order remains dataMutex_ -> fileIoMutex_. Encoding choices
    // and the external marks store are pane state, not file-content caches, and
    // deliberately survive this reset. File-handle slots grow lazily on reads so
    // streaming commits never wait behind potentially slow marked-line I/O.
    std::lock_guard<std::mutex> ioLock( fileIoMutex_ );
    clearFileCaches();
}

void FolderSearchResults::clearFileCaches() noexcept
{
    openFiles_.clear();
    markLineCache_.clear();
    markTextCache_.clear();
    markTextCacheBytes_ = 0;
}

const FolderSearchResults::VisibleRow* FolderSearchResults::visibleRowAt( LineNumber line ) const
{
    if ( line.get() >= visibleRows_->size() ) {
        return nullptr;
    }
    return &( *visibleRows_ )[ line.get() ];
}

struct FolderSearchResults::MarksLayoutCapture {
    std::shared_ptr<const uint8_t> ownerIdentity;
    std::shared_ptr<const SnapshotLayout> base;
    QHash<QString, klogg::folder::ScannedFileContent::Ptr> sources;
    QSet<klogg::folder::FileId> collapsed;
    QSet<QString> expectedFiles;
    bool restrictMarks = false;
    Visibility visibility = Visibility::MarksAndMatches;
    Visibility candidateVisibility = Visibility::MarksAndMatches;
    const MarksStore* binding = nullptr; // Identity only; never dereferenced by workers.
    MarksStore original;
    MarksStore candidate;
    QString retentionError;
};
struct FolderSearchResults::PreparedMarksLayout {
    std::shared_ptr<const MarksLayoutCapture> captured;
    LayoutProjection projection;
    bool consumed = false;
};
struct FolderSearchResults::MarksLayoutPublication::State {
    UniqueLock lock;
    FolderSearchResults* owner;
    std::shared_ptr<PreparedMarksLayout> prepared;
};
FolderSearchResults::MarksLayoutPublication::MarksLayoutPublication( std::unique_ptr<State> state )
    : state_( std::move( state ) ) {}
FolderSearchResults::MarksLayoutPublication::~MarksLayoutPublication() = default;
bool FolderSearchResults::MarksLayoutPublication::install() noexcept
{
    Q_ASSERT( QThread::currentThread() == state_->owner->thread() );
    if ( state_->prepared->consumed ) return false;
    state_->owner->visibility_ = state_->prepared->captured->candidateVisibility;
    state_->owner->installLayout( std::move( state_->prepared->projection ) );
    state_->prepared->consumed = true;
    return true;
}

std::shared_ptr<const FolderSearchResults::MarksLayoutCapture>
FolderSearchResults::captureMarksLayout( const MarksStore& candidate, klogg::ReviewMarksBudget* budget,
                                        std::optional<Visibility> candidateVisibility ) const
{
    Q_ASSERT( QThread::currentThread() == thread() );
    SharedLock lock( dataMutex_ );
    const auto markCount = []( const MarksStore& store ) -> std::optional<size_t> {
        if ( static_cast<size_t>( store.size() ) > klogg::ReviewMarksOwner::MaxMembers ) return {};
        size_t count = 0;
        size_t text = 0;
        for ( auto it = store.cbegin(); it != store.cend(); ++it ) {
            if ( it->size() > klogg::ReviewMarksOwner::MaxMarks - count
                 || static_cast<size_t>( it.key().size() ) > klogg::ReviewMarksOwner::MaxTextUnits - text ) return {};
            count += it->size();
            text += static_cast<size_t>( it.key().size() );
        }
        return count;
    };
    const auto count = markCount( candidate );
    if ( !count || ( marksStore_ && !markCount( *marksStore_ ) ) ) return {};
    // An upper bound admits the complete projection before copying anything.
    // Groups/records remain shared; preparation never duplicates log payloads.
    size_t rows = *count + static_cast<size_t>( candidate.size() );
    for ( const auto& group : groups_ ) {
        if ( rows >= MaxPreparedLayoutRows || group->matches.size() > MaxPreparedLayoutRows - rows - 1 ) return {};
        rows += group->matches.size() + 1;
    }
    // Charge visible rows, snapshot references, group/member indexes and their
    // container overhead against the transaction's shared preparation allowance.
    constexpr size_t RowWorkBytes = 192;
    if ( budget && !budget->charge( rows * RowWorkBytes ) ) return {};
    auto captured = std::make_shared<MarksLayoutCapture>();
    captured->ownerIdentity = layoutIdentity_;
    captured->base = snapshotLayout_;
    captured->collapsed = collapsed_;
    captured->expectedFiles = expectedFilePaths_;
    captured->restrictMarks = restrictMarksToExpectedFiles_;
    captured->visibility = visibility_;
    captured->candidateVisibility = candidateVisibility.value_or( visibility_ );
    captured->binding = marksStore_;
    if ( marksStore_ ) captured->original = *marksStore_;
    captured->candidate = candidate;
    captured->retentionError = retentionError_;
    // Do not share the entire streaming source registry: a later insertion
    // would otherwise detach/copy every previously scanned source on the GUI.
    for ( auto it = candidate.cbegin(); it != candidate.cend(); ++it ) {
        const auto source = retainedSources_.constFind( it.key() );
        if ( source != retainedSources_.cend() ) captured->sources.insert( it.key(), source.value() );
    }
    return captured;
}
std::shared_ptr<FolderSearchResults::PreparedMarksLayout>
FolderSearchResults::prepareMarksLayout( const std::shared_ptr<const MarksLayoutCapture>& captured )
{
    if ( !captured ) return {};
    auto prepared = std::make_shared<PreparedMarksLayout>();
    prepared->captured = captured;
    prepared->projection = buildLayout( { captured->base->groups, captured->sources, captured->collapsed,
        captured->expectedFiles, captured->restrictMarks, captured->candidateVisibility, &captured->candidate } );
    return prepared;
}
std::unique_ptr<FolderSearchResults::MarksLayoutPublication>
FolderSearchResults::lockMarksLayout( const std::shared_ptr<PreparedMarksLayout>& prepared )
{
    Q_ASSERT( QThread::currentThread() == thread() );
    if ( !prepared || prepared->consumed ) return {};
    UniqueLock lock( dataMutex_, std::try_to_lock );
    if ( !lock.owns_lock() ) return {};
    const auto& captured = *prepared->captured;
    if ( captured.ownerIdentity != layoutIdentity_ || captured.binding != marksStore_
         || captured.base->groups != groups_ || captured.collapsed != collapsed_
         || captured.expectedFiles != expectedFilePaths_
         || captured.restrictMarks != restrictMarksToExpectedFiles_ || captured.visibility != visibility_
         || captured.retentionError != retentionError_
         || ( marksStore_ && captured.original != *marksStore_ ) ) return {};
    for ( auto it = captured.candidate.cbegin(); it != captured.candidate.cend(); ++it ) {
        if ( captured.sources.value( it.key() ) != retainedSources_.value( it.key() ) ) return {};
    }
    auto state = std::make_unique<MarksLayoutPublication::State>(
        MarksLayoutPublication::State{ std::move( lock ), this, prepared } );
    return std::unique_ptr<MarksLayoutPublication>( new MarksLayoutPublication( std::move( state ) ) );
}

struct FolderSearchResults::SearchReplacementCapture {
    std::shared_ptr<const MarksLayoutCapture> context;
    QSet<QString> collapsedPaths;
    klogg::LineInterpretationPolicy interpretationPolicy;
};
struct FolderSearchResults::PreparedSearchReplacement {
    std::shared_ptr<const SearchReplacementCapture> captured;
    std::vector<GroupPtr> groups;
    QHash<QString, klogg::folder::ScannedFileContent::Ptr> sources;
    RetainedMembers members;
    QSet<QString> expectedFiles;
    QSet<QString> pendingCollapsePaths;
    QSet<klogg::folder::FileId> collapsed;
    LayoutProjection projection;
    bool consumed = false;
};
struct FolderSearchResults::SearchReplacementPublication::State {
    UniqueLock lock;
    std::unique_lock<std::mutex> ioLock;
    FolderSearchResults* owner;
    std::shared_ptr<PreparedSearchReplacement> prepared;
};
FolderSearchResults::SearchReplacementPublication::SearchReplacementPublication( std::unique_ptr<State> state )
    : state_( std::move( state ) ) {}
FolderSearchResults::SearchReplacementPublication::~SearchReplacementPublication() = default;
bool FolderSearchResults::SearchReplacementPublication::install() noexcept
{
    auto& owner = *state_->owner;
    auto& prepared = *state_->prepared;
    Q_ASSERT( QThread::currentThread() == owner.thread() );
    if ( prepared.consumed ) return false;
    owner.groups_.swap( prepared.groups );
    owner.retainedSources_.swap( prepared.sources );
    owner.retainedMembers_.swap( prepared.members );
    owner.expectedFilePaths_.swap( prepared.expectedFiles );
    owner.collapsed_.swap( prepared.collapsed );
    owner.restrictMarksToExpectedFiles_ = true;
    owner.visibility_ = prepared.captured->context->candidateVisibility;
    owner.retentionError_.clear();
    owner.pendingByIndex_.clear();
    owner.nextExpectedIndex_ = 0;
    owner.pendingCollapsePaths_.swap( prepared.pendingCollapsePaths );
    owner.clearFileCaches();
    state_->ioLock.unlock();
    owner.matchLengthsInvalidated_ = policyChangesVisibleText(
        prepared.captured->interpretationPolicy, owner.interpretationPolicy_ );
    owner.installLayout( std::move( prepared.projection ) );
    prepared.consumed = true;
    return true;
}
std::shared_ptr<const FolderSearchResults::SearchReplacementCapture>
FolderSearchResults::captureSearchReplacement( std::optional<Visibility> candidateVisibility ) const
{
    Q_ASSERT( QThread::currentThread() == thread() );
    // Reuse the bounded, owner-thread marks/context capture. Workers receive
    // values and immutable group leases, never the borrowed marks-store object.
    const auto context = captureMarksLayout( marksStore_ ? *marksStore_ : MarksStore{}, nullptr, candidateVisibility );
    if ( !context ) return {};
    auto captured = std::make_shared<SearchReplacementCapture>();
    captured->context = context;
    SharedLock lock( dataMutex_ );
    captured->interpretationPolicy = interpretationPolicy_;
    if ( groups_.empty() ) {
        captured->collapsedPaths = pendingCollapsePaths_;
    } else {
        for ( const auto fileId : collapsed_ ) {
            if ( fileId >= 0 && static_cast<size_t>( fileId ) < groups_.size() ) {
                captured->collapsedPaths.insert( groups_[ static_cast<size_t>( fileId ) ]->filePath );
            }
        }
    }
    return captured;
}
std::shared_ptr<FolderSearchResults::PreparedSearchReplacement>
FolderSearchResults::prepareSearchReplacement(
    const std::shared_ptr<const SearchReplacementCapture>& captured, FolderSearchEngine::CompletedSearch completed )
{
    if ( !captured || completed.status != FolderSearchEngine::CompletionStatus::Ready
         || completed.groups.size() != static_cast<size_t>( completed.filePaths.size() )
         || completed.groups.size() > MaxPreparedLayoutRows ) return {};
    const auto& context = *captured->context;
    auto rows = static_cast<size_t>( context.original.size() );
    for ( auto it = context.original.cbegin(); it != context.original.cend(); ++it ) rows += it->size();
    for ( const auto& group : completed.groups ) {
        if ( rows >= MaxPreparedLayoutRows || group.matches.size() > MaxPreparedLayoutRows - rows - 1
             || !group.retentionError.isEmpty() || ( !group.matches.empty() && !group.content ) ) return {};
        rows += group.matches.size() + 1;
    }
    auto prepared = std::make_shared<PreparedSearchReplacement>();
    prepared->captured = captured;
    prepared->groups.reserve( completed.groups.size() );
    size_t index = 0;
    for ( const auto& path : completed.filePaths ) {
        auto& group = completed.groups[ index++ ];
        if ( path != group.filePath || prepared->expectedFiles.contains( path ) ) return {};
        prepared->expectedFiles.insert( path );
        retainSourceMetadata( group, prepared->sources, prepared->members );
        if ( !group.matches.empty() ) {
            if ( captured->collapsedPaths.contains( path ) ) {
                prepared->collapsed.insert( static_cast<klogg::folder::FileId>( prepared->groups.size() ) );
            }
            prepared->groups.push_back( std::make_shared<const klogg::folder::FileGroup>( std::move( group ) ) );
        }
    }
    prepared->projection = buildLayout( { prepared->groups, prepared->sources, prepared->collapsed,
        prepared->expectedFiles, true, context.candidateVisibility, &context.original } );
    return prepared;
}
std::shared_ptr<FolderSearchResults::PreparedSearchReplacement>
FolderSearchResults::prepareSearchReset( const std::shared_ptr<const SearchReplacementCapture>& captured,
                                        const QStringList& expectedFileOrder )
{
    if ( !captured || static_cast<size_t>( expectedFileOrder.size() ) > MaxPreparedLayoutRows ) return {};
    auto prepared = std::make_shared<PreparedSearchReplacement>();
    prepared->captured = captured;
    prepared->pendingCollapsePaths = captured->collapsedPaths;
    for ( const auto& path : expectedFileOrder ) prepared->expectedFiles.insert( path );
    const auto& context = *captured->context;
    prepared->projection = buildLayout( { prepared->groups, prepared->sources, prepared->collapsed,
        prepared->expectedFiles, true, context.candidateVisibility, &context.original } );
    return prepared;
}

std::unique_ptr<FolderSearchResults::SearchReplacementPublication>
FolderSearchResults::lockSearchReplacement( const std::shared_ptr<PreparedSearchReplacement>& prepared )
{
    Q_ASSERT( QThread::currentThread() == thread() );
    if ( !prepared || prepared->consumed ) return {};
    UniqueLock lock( dataMutex_, std::try_to_lock );
    if ( !lock.owns_lock() ) return {};
    const auto& context = *prepared->captured->context;
    // A complete query replacement deliberately requires the captured layout,
    // not merely equivalent visible groups. A new empty search also supersedes it.
    if ( context.ownerIdentity != layoutIdentity_ || context.base != snapshotLayout_
         || context.binding != marksStore_ || ( marksStore_ && context.original != *marksStore_ )
         // An empty native completion can discard pending collapse without
         // publishing a different layout. That captured input must stay current too.
         || ( groups_.empty() && prepared->captured->collapsedPaths != pendingCollapsePaths_ ) ) return {};
    std::unique_lock<std::mutex> ioLock( fileIoMutex_, std::try_to_lock );
    if ( !ioLock.owns_lock() ) return {};
    auto state = std::make_unique<SearchReplacementPublication::State>(
        SearchReplacementPublication::State{ std::move( lock ), std::move( ioLock ), this, prepared } );
    return std::unique_ptr<SearchReplacementPublication>( new SearchReplacementPublication( std::move( state ) ) );
}

void FolderSearchResults::installLayout( LayoutProjection projection ) noexcept
{
    const auto fallbackMaxLength = projection.maxLength;
    visibleRows_ = std::move( projection.visible );
    marksGroups_ = std::move( projection.markGroups );
    snapshotLayout_ = std::move( projection.snapshot );
    maxLength_ = fallbackMaxLength;
    maxLocalLine_ = projection.maxLocalLine;
    if ( matchLengthsInvalidated_ ) {
        try {
            refreshInterpretedMaxLengthLocked();
        }
        catch ( ... ) {
            maxLength_ = fallbackMaxLength;
        }
    }
}

void FolderSearchResults::rebuildVisibleRows()
{
    installLayout( buildLayout( { groups_, retainedSources_, collapsed_, expectedFilePaths_,
                                 restrictMarksToExpectedFiles_, visibility_, marksStore_ } ) );
}

void FolderSearchResults::refreshInterpretedMaxLengthLocked()
{
    LineLength updatedMax = 0_length;
    size_t recomputedMatchRows = 0;
    for ( const auto& row : *visibleRows_ ) {
        if ( row.isMarkRow ) {
            continue;
        }
        if ( row.kind == LineKind::Header ) {
            const auto text = row.fileId >= 0 && row.fileId < static_cast<int>( groups_.size() )
                ? headerText( row.fileId )
                : marksGroupHeader(
                      static_cast<size_t>( row.fileId - static_cast<int>( groups_.size() ) ) );
            updatedMax = std::max( updatedMax, LineLength( text.size() ) );
            continue;
        }
        const auto& matches = groups_[ static_cast<size_t>( row.fileId ) ]->matches;
        if ( recomputedMatchRows < kExactWidthRecomputeLimit ) {
            ++recomputedMatchRows;
            try {
                const LineLength rowLength{
                    untabify( readMatchLine( row.fileId, row.matchIndex, interpretationPolicy_ ) )
                        .size() };
                updatedMax = std::max( updatedMax, rowLength );
            }
            catch ( const klogg::SnapshotError& error ) {
                LOG_WARNING << "Folder presentation cannot refresh line width:" << error.what();
                updatedMax
                    = std::max( updatedMax, boundedRecordUpperLength( matches[ row.matchIndex ] ) );
            }
        }
        else {
            updatedMax
                = std::max( updatedMax, boundedRecordUpperLength( matches[ row.matchIndex ] ) );
        }
    }
    maxLength_ = updatedMax;
}

FolderSearchResults::LayoutProjection FolderSearchResults::buildLayout( const LayoutInput& input )
{
    const auto& groups = input.groups.get();
    const auto& collapsed = input.collapsed.get();
    LayoutProjection result;

    // result.maxLocalLine sizes the line-number gutter; it must cover ALL records
    // (independent of collapse/visibility) so the gutter is wide enough when a
    // collapsed group is later expanded.
    for ( const auto& group : groups ) {
        for ( const auto& rec : group->matches ) {
            result.maxLocalLine = std::max( result.maxLocalLine, rec.localLine );
        }
    }

    const bool marksOnly = ( input.visibility == Visibility::Marks );
    // Mark rows (marked non-match lines) are injected under Marks and
    // Marks-and-matches -- the single-file marks_ parity: a bookmark on a source
    // line stays visible across filter changes. Matches stays grep-pure (no marks).
    const bool injectMarks
        = ( input.visibility == Visibility::Marks || input.visibility == Visibility::MarksAndMatches )
        && input.marks != nullptr;

    // Build marks-only groups: files with marks that have no real match group.
    result.markGroups.clear();
    if ( injectMarks ) {
        QSet<QString> groupFiles;
        groupFiles.reserve( static_cast<int>( groups.size() ) );
        for ( const auto& group : groups ) {
            groupFiles.insert( group->filePath );
        }
        for ( auto it = input.marks->constBegin(); it != input.marks->constEnd(); ++it ) {
            if ( it.value().empty() || groupFiles.contains( it.key() )
                 || ( input.restrictMarks
                      && !input.expectedFiles.get().contains( it.key() ) ) ) {
                continue;
            }
            MarksGroup mg;
            mg.filePath = it.key();
            mg.localLines.reserve( it.value().size() );
            for ( const auto& ln : it.value() ) {
                mg.localLines.push_back( LineNumber( ln ) );
            }
            // std::set iterates ascending, so localLines is already sorted.
            result.markGroups.push_back( std::move( mg ) );
        }
        // input.marks is a QHash (unspecified, per-process-salted iteration
        // order); sort so marks-only groups -- and their derived FileIds / row
        // indices -- appear in a stable, natural order across rebuilds and runs.
        std::sort( result.markGroups.begin(), result.markGroups.end(),
                   []( const MarksGroup& l, const MarksGroup& r ) {
                       return l.filePath < r.filePath;
                   } );
    }

    // Real groups: header + match rows + injected Mark rows.
    for ( klogg::folder::FileId fid = 0; fid < static_cast<int>( groups.size() ); ++fid ) {
        const auto& group = *groups[ static_cast<size_t>( fid ) ];

        std::vector<LineNumber> markRows;
        if ( injectMarks ) {
            const auto mIt = input.marks->constFind( group.filePath );
            if ( mIt != input.marks->cend() ) {
                // Lines already shown as a visible record (don't inject as a mark
                // row -> avoids duplicates). Under Marks, context records and
                // unmarked matches are hidden, so only marked Match records are
                // visible -- a marked context line is therefore NOT excluded and
                // is injected as a mark row (its context record is hidden).
                QSet<uint64_t> visibleRecordLines;
                visibleRecordLines.reserve( static_cast<int>( group.matches.size() ) );
                for ( const auto& rec : group.matches ) {
                    if ( marksOnly ) {
                        if ( rec.role != klogg::folder::RecordRole::Match ) {
                            continue;
                        }
                        if ( !marksContain( input.marks, group.filePath, rec.localLine ) ) {
                            continue;
                        }
                    }
                    visibleRecordLines.insert( rec.localLine.get() );
                }
                for ( const auto& ln : mIt.value() ) {
                    if ( !visibleRecordLines.contains( ln ) ) {
                        markRows.push_back( LineNumber( ln ) );
                    }
                }
            }
        }

        // Does this group have any visible match row?
        bool hasVisibleMatch = false;
        for ( const auto& rec : group.matches ) {
            if ( rec.role != klogg::folder::RecordRole::Match ) {
                continue;
            }
            if ( marksOnly && !marksContain( input.marks, group.filePath, rec.localLine ) ) {
                continue;
            }
            hasVisibleMatch = true;
            break;
        }
        if ( !hasVisibleMatch && markRows.empty() ) {
            continue;
        }

        // Header (always shown for a visible group).
        result.visible->push_back( VisibleRow{ LineKind::Header, false, fid, 0, 0_lnum, {} } );
        result.maxLength = std::max( result.maxLength, LineLength( formatGroupHeader( group, collapsed.contains( fid ) ).size() ) );

        if ( collapsed.contains( fid ) ) {
            continue;
        }

        // Merge match rows (sorted, include context) with mark rows (sorted) by
        // localLine so the listing reads in source order. Under Marks, context
        // rows and unmarked matches are hidden (only marked rows remain).
        size_t mi = 0;
        size_t mri = 0;
        while ( mi < group.matches.size() || mri < markRows.size() ) {
            const bool canMatch = mi < group.matches.size();
            const bool canMark = mri < markRows.size();
            const bool takeMatch = !canMatch
                ? false
                : ( !canMark || group.matches[ mi ].localLine < markRows[ mri ] );

            if ( takeMatch ) {
                const auto& rec = group.matches[ mi ];
                const auto useIndex = mi;
                ++mi;
                if ( marksOnly ) {
                    if ( rec.role != klogg::folder::RecordRole::Match ) {
                        continue; // hide context under Marks
                    }
                    if ( !marksContain( input.marks, group.filePath, rec.localLine ) ) {
                        continue; // hide unmarked matches under Marks
                    }
                }
                result.visible->push_back(
                    VisibleRow{ LineKind::Data, false, fid, useIndex, 0_lnum, {} } );
                result.maxLength = std::max( result.maxLength, rec.lineLength );
                result.maxLocalLine = std::max( result.maxLocalLine, rec.localLine );
            }
            else {
                const auto ln = markRows[ mri ];
                ++mri;
                result.visible->push_back(
                    VisibleRow{ LineKind::Data, true, fid, 0, ln, group.filePath } );
                result.maxLocalLine = std::max( result.maxLocalLine, ln );
                // result.maxLength for a mark row needs the fetched text; deferred (the
                // horizontal scrollbar may be slightly narrow for long marked
                // lines -- acceptable; doGetLineLength fetches the exact value).
            }
        }
    }

    // Marks-only groups (files with marks but no match group).
    if ( injectMarks ) {
        for ( size_t mgi = 0; mgi < result.markGroups.size(); ++mgi ) {
            const auto fid = static_cast<klogg::folder::FileId>( groups.size() + mgi );
            const auto& group = result.markGroups[ mgi ];
            result.visible->push_back( VisibleRow{ LineKind::Header, false, fid, 0, 0_lnum, {} } );
            result.maxLength = std::max( result.maxLength, LineLength( formatMarksHeader( group, collapsed.contains( fid ) ).size() ) );
            if ( collapsed.contains( fid ) ) {
                continue;
            }
            for ( const auto& localLine : group.localLines ) {
                result.visible->push_back(
                    VisibleRow{ LineKind::Data, true, fid, 0, localLine, group.filePath } );
                result.maxLocalLine = std::max( result.maxLocalLine, localLine );
            }
        }
    }
    result.snapshot = buildSnapshotLayout( input, result );
    return result;
}

bool FolderSearchResults::isLineMarked( const QString& filePath, LineNumber localLine ) const
{
    return marksContain( marksStore_, filePath, localLine );
}

bool FolderSearchResults::marksContain( const MarksStore* marks, const QString& filePath, LineNumber localLine )
{
    if ( marks == nullptr ) {
        return false;
    }
    const auto fileMarks = marks->constFind( filePath );
    return fileMarks != marks->cend() && fileMarks->count( localLine.get() ) > 0;
}

void FolderSearchResults::setVisibility( Visibility visibility )
{
    {
        UniqueLock lock( dataMutex_ );
        visibility_ = visibility;
        rebuildVisibleRows();
    }
    Q_EMIT layoutChanged();
}

void FolderSearchResults::setMarksStore( const QHash<QString, std::set<uint64_t>>* store )
{
    bool rebuilt = false;
    {
        UniqueLock lock( dataMutex_ );
        marksStore_ = store;
        // The visible set depends on marks under Marks AND Marks-and-matches now
        // (marked non-match rows are injected under both); rebuild there. Under
        // Matches no marks are shown, so a rebuild is unnecessary.
        if ( visibility_ == Visibility::Marks || visibility_ == Visibility::MarksAndMatches ) {
            rebuildVisibleRows();
            rebuilt = true;
        }
    }
    if ( rebuilt ) {
        Q_EMIT layoutChanged();
    }
}

void FolderSearchResults::refreshForMarksChange()
{
    // The visible set depends on marks under Marks AND Marks-and-matches (both
    // inject marked non-match rows); Matches shows no marks.
    bool rebuilt = false;
    {
        UniqueLock lock( dataMutex_ );
        if ( visibility_ == Visibility::Marks || visibility_ == Visibility::MarksAndMatches ) {
            rebuildVisibleRows();
            rebuilt = true;
        }
    }
    if ( rebuilt ) {
        Q_EMIT layoutChanged();
    }
}

QString FolderSearchResults::headerText( klogg::folder::FileId fileId ) const
{
    if ( fileId < 0 || fileId >= static_cast<int>( groups_.size() ) ) return {};
    return formatGroupHeader( *groups_[ static_cast<size_t>( fileId ) ], collapsed_.contains( fileId ) );
}

QString FolderSearchResults::formatGroupHeader( const klogg::folder::FileGroup& group, bool collapsed )
{
    const QChar arrow = collapsed ? QChar( 0x25B8 ) : QChar( 0x25BE );
    QString text;
    text.reserve( group.filePath.size() + 24 );
    text += arrow;
    text += QLatin1Char( ' ' );
    text += group.filePath;
    text += QLatin1Char( ' ' );
    text += QChar( 0x2014 ); // em dash —
    text += QLatin1Char( ' ' );
    // Count only real Match rows: with -A/-B/-C the group also holds Context
    // records that must not inflate the per-file result count.
    int matchCount = 0;
    for ( const auto& r : group.matches ) {
        if ( r.role == klogg::folder::RecordRole::Match ) {
            ++matchCount;
        }
    }
    text += QString::number( matchCount );
    text += QLatin1String( " results" );
    return text;
}

QString FolderSearchResults::readMatchLine( klogg::folder::FileId fileId, size_t matchIndex,
                                            const klogg::LineInterpretationPolicy& policy ) const
{
    // Caller (a public getter) already holds dataMutex_ shared; the container
    // references below are stable for the whole call. Only the shared per-group
    // QFile cursors need extra serialization (a second reader, e.g. QuickFind
    // on its worker, would otherwise interleave seek/read with the painter).
    if ( fileId < 0 || fileId >= static_cast<int>( groups_.size() ) ) {
        return {};
    }
    const auto& matches = groups_[ static_cast<size_t>( fileId ) ]->matches;
    if ( matchIndex >= matches.size() ) {
        return {};
    }
    const auto& record = matches[ matchIndex ];
    const auto& retainedGroup = *groups_[ static_cast<size_t>( fileId ) ];
    if ( retainedGroup.content ) {
        auto* codec = codecForFile( retainedGroup.filePath );
        return retainedGroup.content->readRecord( record.lineStartByte.get(),
            record.lineEndByte.get() - record.lineStartByte.get(),
            codec ? codec->name() : QByteArrayLiteral( "UTF-8" ), policy );
    }

    const auto start = record.lineStartByte.get();
    const auto end = record.lineEndByte.get();
    if ( end <= start ) {
        return {};
    }

    QByteArray bytes;
    {
        std::lock_guard<std::mutex> io( fileIoMutex_ );
        QFile* file = fileForGroup( fileId );
        if ( file == nullptr ) {
            return {};
        }
        if ( !file->seek( start ) ) {
            LOG_WARNING << "FolderSearchResults: seek failed on" << groups_[ static_cast<size_t>( fileId ) ]->filePath;
            return {};
        }
        bytes = file->read( end - start );
    }
    // Decode with the SOURCE file's codec: a per-file user override (the
    // Encoding-menu pick for the file open in the main view) wins over the
    // codec detected during the scan and stored on the FileGroup -- otherwise
    // a misdetection would keep the results view in mojibake even after the
    // user corrected the encoding (single-file setEncoding parity).
    // displayEncodingName_ stays for the view layer and must not override
    // source interpretation.
    const auto& group = *groups_[ static_cast<size_t>( fileId ) ];
    QTextCodec* src = nullptr;
    const auto overrideIt = encodingOverrides_.constFind( group.filePath );
    if ( overrideIt != encodingOverrides_.cend() ) {
        src = QTextCodec::codecForName( overrideIt.value() );
    }
    if ( src == nullptr ) {
        src = group.sourceCodec;
    }
    QString text = src != nullptr ? src->toUnicode( bytes ) : QString::fromUtf8( bytes );

    // Strip the trailing newline (and a preceding CR for CRLF files). For
    // multi-byte encodings codec->toUnicode of the multi-byte LF yields '\n',
    // so this strip works uniformly.
    while ( text.endsWith( QLatin1Char( '\n' ) ) || text.endsWith( QLatin1Char( '\r' ) ) ) {
        text.chop( 1 );
    }
    return policy.processLine( std::move( text ) ).text;
}

QFile* FolderSearchResults::fileForGroup( klogg::folder::FileId fileId ) const
{
    if ( fileId < 0 || fileId >= static_cast<int>( groups_.size() ) ) {
        return nullptr;
    }
    if ( openFiles_.size() < groups_.size() ) {
        openFiles_.resize( groups_.size() );
    }

    auto& slot = openFiles_[ static_cast<size_t>( fileId ) ];
    if ( slot != nullptr && slot->isOpen() ) {
        return slot.get();
    }

    auto file = std::make_unique<QFile>( groups_[ static_cast<size_t>( fileId ) ]->filePath );
    if ( !file->open( QIODevice::ReadOnly ) ) {
        LOG_WARNING << "FolderSearchResults: cannot open" << groups_[ static_cast<size_t>( fileId ) ]->filePath;
        return nullptr;
    }

    auto* raw = file.get();
    slot = std::move( file );
    return raw;
}

QString FolderSearchResults::marksGroupHeader( size_t marksGroupIndex ) const
{
    if ( marksGroupIndex >= marksGroups_.size() ) return {};
    const auto fid = static_cast<klogg::folder::FileId>( groups_.size() + marksGroupIndex );
    return formatMarksHeader( marksGroups_[ marksGroupIndex ], collapsed_.contains( fid ) );
}

QString FolderSearchResults::formatMarksHeader( const MarksGroup& group, bool collapsed )
{
    const QChar arrow = collapsed ? QChar( 0x25B8 ) : QChar( 0x25BE );
    QString text;
    text.reserve( group.filePath.size() + 24 );
    text += arrow;
    text += QLatin1Char( ' ' );
    text += group.filePath;
    text += QLatin1Char( ' ' );
    text += QChar( 0x2014 ); // em dash
    text += QLatin1Char( ' ' );
    text += QString::number( static_cast<int>( group.localLines.size() ) );
    text += QLatin1String( " marks" );
    return text;
}

void FolderSearchResults::clearMarkTextCacheForFile( const QString& filePath ) const
{
    // Caller holds fileIoMutex_. Subtract each removed entry's decoded bytes so
    // the aggregate budget stays accurate.
    const QString prefix = filePath + QChar::Null;
    for ( auto it = markTextCache_.begin(); it != markTextCache_.end(); ) {
        if ( it.key().startsWith( prefix ) ) {
            markTextCacheBytes_
                -= static_cast<qint64>( it.value().size() ) * qint64{ sizeof( QChar ) };
            it = markTextCache_.erase( it );
        }
        else {
            ++it;
        }
    }
}

QTextCodec* FolderSearchResults::codecForFile( const QString& filePath ) const
{
    // Caller holds dataMutex_ shared; reads encodingOverrides_ + groups_.
    const auto overrideIt = encodingOverrides_.constFind( filePath );
    if ( overrideIt != encodingOverrides_.cend() ) {
        QTextCodec* const c = QTextCodec::codecForName( overrideIt.value() );
        if ( c != nullptr ) {
            return c;
        }
    }
    for ( const auto& g : groups_ ) {
        if ( g->filePath == filePath ) {
            return g->sourceCodec;
        }
    }
    const auto retained = retainedSources_.value( filePath );
    return retained ? QTextCodec::codecForName( retained->codecName() ) : nullptr;
}

void FolderSearchResults::ensureMarkLines( const QString& filePath, QTextCodec* codec ) const
{
    // Whole-file decoded line cache. This is the CORRECTNESS fallback for
    // multi-byte / stateful encodings (UTF-16, UTF-32, Shift-JIS, ...) where a
    // byte-level '\n' scan cannot locate line boundaries, and for small files
    // where one decode is cheapest. Files over kMarkLineCacheCap with such a
    // codec insert an EMPTY cache (marked-line text unavailable -- a deliberate
    // trade-off to avoid a main-thread O(file) decode). Single-byte / UTF-8
    // files NEVER reach this path for text fetch: readMarkLine seeks to the
    // line directly instead (see readMarkLineSeek), which scales to any file
    // size. Caller does NOT hold fileIoMutex_.
    std::lock_guard<std::mutex> io( fileIoMutex_ );
    const QString cacheKey = markCacheKey( filePath, codec );
    if ( markLineCache_.contains( cacheKey ) ) {
        return;
    }

    std::vector<QString> lines;
    QFile file( filePath );
    if ( !file.open( QIODevice::ReadOnly ) ) {
        // Transient open failure: don't cache an empty entry so a later fetch
        // (e.g. after the file becomes readable again) can retry instead of
        // being permanently recorded as "no mark text".
        return;
    }
    // Over-cap with a stateful codec: cache an EMPTY list and LOG it. The empty
    // entry is what markLineTextStatus keys on to report Unavailable -- callers
    // must never treat "cached but empty" as "the line is empty" (that silent
    // conflation was the original blank-marked-row defect).
    if ( file.size() > kMarkLineCacheCap ) {
        LOG_WARNING << "FolderSearchResults: mark-line text unavailable for" << filePath
                    << "-- file size" << file.size() << "exceeds kMarkLineCacheCap ("
                    << kMarkLineCacheCap << ") with a stateful codec";
    }
    if ( file.size() <= kMarkLineCacheCap ) {
        const QByteArray bytes = file.readAll();
        const QString text
            = codec != nullptr ? codec->toUnicode( bytes ) : QString::fromUtf8( bytes );
        // File size is capped at kMarkLineCacheCap (16 MiB) above, so all line
        // indices fit in int. Use int + explicit casts for Qt 5 / Qt 6
        // portability: Qt 5's QString::indexOf/mid take int, Qt 6's take
        // qsizetype, and a raw qsizetype here triggers -Werror=conversion on
        // the Qt 5 Linux CI builds.
        const int n = static_cast<int>( text.size() );
        int start = 0;
        while ( start <= n ) {
            int idx = static_cast<int>( text.indexOf( QLatin1Char( '\n' ), start ) );
            if ( idx < 0 ) {
                idx = n;
            }
            QString line = text.mid( start, idx - start );
            if ( line.endsWith( QLatin1Char( '\r' ) ) ) {
                line.chop( 1 );
            }
            lines.push_back( std::move( line ) );
            if ( idx >= n ) {
                break;
            }
            start = idx + 1;
        }
    }
    markLineCache_.insert( cacheKey, std::move( lines ) );
}

bool FolderSearchResults::codecIsByteNewlineSafe( QTextCodec* codec )
{
    // ALLOWLIST: true only for encodings where the raw byte 0x0A unambiguously
    // marks a line boundary, so a seek-based byte scan finds the same lines the
    // codec would. Anything not enumerated returns false and stays on the
    // whole-file decode path -- a denylist would let an unlisted codec with a
    // non-ASCII newline encoding (or a stateful one we forgot) silently
    // mis-seek, so the safe default is "not byte-newline-safe".
    //
    // Qualifies: nullptr (UTF-8 default), UTF-8 (0x0A never appears inside a
    // multi-byte sequence), and the stateless single-byte / ASCII-superset
    // codecs (each byte is one code unit and 0x0A is LF).
    if ( codec == nullptr ) {
        return true;
    }
    if ( codec->mibEnum() == 106 ) { // UTF-8
        return true;
    }
    const QByteArray name = codec->name().toUpper();
    static const QByteArrayList kAllowed = {
        // ISO-8859 single-byte family.
        QByteArrayLiteral( "ISO-8859-1" ),  QByteArrayLiteral( "ISO-8859-2" ),
        QByteArrayLiteral( "ISO-8859-3" ),  QByteArrayLiteral( "ISO-8859-4" ),
        QByteArrayLiteral( "ISO-8859-5" ),  QByteArrayLiteral( "ISO-8859-6" ),
        QByteArrayLiteral( "ISO-8859-7" ),  QByteArrayLiteral( "ISO-8859-8" ),
        QByteArrayLiteral( "ISO-8859-9" ),  QByteArrayLiteral( "ISO-8859-10" ),
        QByteArrayLiteral( "ISO-8859-13" ), QByteArrayLiteral( "ISO-8859-14" ),
        QByteArrayLiteral( "ISO-8859-15" ), QByteArrayLiteral( "ISO-8859-16" ),
        QByteArrayLiteral( "ISO 8859-1" ), // Qt's spaced alias for Latin-1.
        // Windows single-byte code pages.
        QByteArrayLiteral( "WINDOWS-1250" ), QByteArrayLiteral( "WINDOWS-1251" ),
        QByteArrayLiteral( "WINDOWS-1252" ), QByteArrayLiteral( "WINDOWS-1253" ),
        QByteArrayLiteral( "WINDOWS-1254" ), QByteArrayLiteral( "WINDOWS-1255" ),
        QByteArrayLiteral( "WINDOWS-1256" ), QByteArrayLiteral( "WINDOWS-1257" ),
        QByteArrayLiteral( "WINDOWS-1258" ),
        // Other common single-byte encodings.
        QByteArrayLiteral( "KOI8-R" ),  QByteArrayLiteral( "KOI8-U" ),
        QByteArrayLiteral( "CP866" ),   QByteArrayLiteral( "IBM866" ),
        QByteArrayLiteral( "APPLE ROMAN" ), QByteArrayLiteral( "MACINTOSH" ),
        QByteArrayLiteral( "US-ASCII" ), QByteArrayLiteral( "ASCII" ),
        QByteArrayLiteral( "LATIN1" ), QByteArrayLiteral( "LATIN-1" ),
    };
    return kAllowed.contains( name );
}

QString FolderSearchResults::cacheMarkText( const QString& key, QString text ) const
{
    const qint64 bytes = static_cast<qint64>( text.size() ) * qint64{ sizeof( QChar ) };
    if ( markTextCache_.size() < kMarkTextCacheMaxEntries
         && markTextCacheBytes_ + bytes <= kMarkTextCacheBudget ) {
        markTextCache_.insert( key, text );
        markTextCacheBytes_ += bytes;
    }
    return text;
}

QString FolderSearchResults::readRetainedMarkLine(
    const QString& filePath, LineNumber localLine, QTextCodec* codec,
    const klogg::folder::ScannedFileContent::Ptr& source,
    const klogg::LineInterpretationPolicy& policy ) const
{
    const std::lock_guard<std::mutex> lock( fileIoMutex_ );
    const auto identity = source->identity( localLine );
    // Version-qualified keys also protect an old reader finishing after a
    // replacement cleared the cache. It cannot seed text for the new source.
    const auto key = markCacheKey( filePath, codec ) + QChar::Null
        + QString::number( identity.incarnation ) + QLatin1Char( '/' )
        + QString::number( identity.member ) + QLatin1Char( '/' ) + QString::number( identity.row );
    const auto found = markTextCache_.constFind( key );
    if ( found != markTextCache_.cend() ) {
        return policy.processLine( found.value() ).text;
    }
    const auto rawText = cacheMarkText( key, source->readLine( localLine,
        codec ? codec->name() : QByteArrayLiteral( "UTF-8" ) ) );
    return policy.processLine( rawText ).text;
}

QString FolderSearchResults::readMarkLineSeek( const QString& filePath, LineNumber localLine,
                                               QTextCodec* codec,
                                               const klogg::LineInterpretationPolicy& policy ) const
{
    // Seek-based per-line read for byte-newline-safe encodings: scan forward to
    // the start of localLine, then read to the next '\n'. Only the target line's
    // bytes are touched, so this scales to any file size (the whole-file cache
    // silently returned empty text over its 16 MiB cap -- the blank-marked-row
    // bug this replaces). Decoded with the resolved codec (or UTF-8 default),
    // trailing CR/LF stripped. Caller has released dataMutex_; takes only
    // fileIoMutex_.
    std::lock_guard<std::mutex> ioLock( fileIoMutex_ );

    // Resolved-text cache: the view re-fetches every visible mark row on each
    // repaint, so without caching a mark near the end of a large file would
    // rescan from byte 0 every frame. Keyed by file+codec+line.
    const QString textKey
        = markCacheKey( filePath, codec ) + QChar::Null + QString::number( localLine.get() );
    const auto cached = markTextCache_.constFind( textKey );
    if ( cached != markTextCache_.cend() ) {
        return policy.processLine( cached.value() ).text;
    }

    QFile file( filePath );
    if ( !file.open( QIODevice::ReadOnly ) ) {
        return {};
    }

    const quint64 target = localLine.get();
    if ( target > 0 ) {
        // Stream past `target` newlines. Chunked reads bound memory; after the
        // target newline is seen INSIDE a chunk, seek back to just past it --
        // the buffered read already consumed the whole chunk, so without the
        // reposition readLine() would start at the chunk end (mid-file).
        constexpr qint64 kScanChunk = 1LL << 16; // 64 KiB
        quint64 seen = 0;
        bool found = false;
        while ( !found ) {
            const qint64 chunkStart = file.pos();
            const QByteArray chunk = file.read( kScanChunk );
            if ( chunk.isEmpty() ) {
                return {}; // EOF before the target line: no such line.
            }
            // int (not qsizetype) index: Qt 5's QByteArray::at takes int and the
            // build is -Werror=conversion, so a qsizetype index fails the Qt 5
            // Linux CI legs. kScanChunk (64 KiB) always fits in int.
            const int chunkLen = klogg::isize( chunk );
            for ( int i = 0; i < chunkLen; ++i ) {
                if ( chunk.at( i ) == '\n' ) {
                    ++seen;
                    if ( seen == target ) {
                        if ( !file.seek( chunkStart + i + 1 ) ) {
                            return {};
                        }
                        found = true;
                        break;
                    }
                }
            }
        }
    }

    QByteArray lineBytes = file.readLine();
    if ( lineBytes.isEmpty() && file.atEnd() ) {
        return {}; // target line index is past the last line.
    }
    while ( lineBytes.endsWith( '\n' ) || lineBytes.endsWith( '\r' ) ) {
        lineBytes.chop( 1 );
    }
    const QString text = codec != nullptr ? codec->toUnicode( lineBytes )
                                          : QString::fromUtf8( lineBytes );
    // Cache only a successfully-read line; a read past EOF returns above without
    // caching so a file that later grows can be retried. Honor the aggregate
    // byte budget AND the entry-count cap: empty/short lines cost ~0 payload
    // bytes, so the byte budget alone would let the QString keys and QHash
    // nodes grow with the mark count. Over the limit the line is returned
    // without caching it (the row still renders; it simply rescans on the next
    // repaint) rather than growing without bound.
    return policy.processLine( cacheMarkText( textKey, text ) ).text;
}

QString FolderSearchResults::readMarkLine( const QString& filePath, LineNumber localLine,
                                           QTextCodec* codec,
                                           const klogg::LineInterpretationPolicy& policy ) const
{
    // Fetch the marked source line by line number (marked non-match lines have
    // no MatchRecord offset). Byte-newline-safe encodings (UTF-8 / single-byte,
    // the common case) use a bounded seek read that scales to any file size;
    // multi-byte/stateful codecs fall back to the (capped) whole-file decoded
    // cache. Caller has released dataMutex_; only fileIoMutex_ is taken here.
    if ( codecIsByteNewlineSafe( codec ) ) {
        return readMarkLineSeek( filePath, localLine, codec, policy );
    }
    ensureMarkLines( filePath, codec );
    std::lock_guard<std::mutex> ioLock( fileIoMutex_ );
    const auto found = markLineCache_.constFind( markCacheKey( filePath, codec ) );
    const auto lineIdx = static_cast<size_t>( localLine.get() );
    if ( found != markLineCache_.cend() && lineIdx < found->size() ) {
        return policy.processLine( found->at( lineIdx ) ).text;
    }
    return {};
}
