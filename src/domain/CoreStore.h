#pragma once

#include "domain/CoreTypes.h"

namespace muzaiten::domain {

// Thread-confined connection. A ReadSnapshot pins one committed SQLite read
// transaction for its lifetime. A ReusableRead handle stays outside any SQLite
// transaction between ReadSnapshotScope lifetimes. Cancellation callbacks must
// not re-enter it.
class CoreStore {
    struct Connection;
public:
    class ReadSnapshotScope {
    public:
        ReadSnapshotScope() = default;
        ~ReadSnapshotScope();
        ReadSnapshotScope(ReadSnapshotScope &&) noexcept;
        ReadSnapshotScope &operator=(ReadSnapshotScope &&) noexcept;
        ReadSnapshotScope(const ReadSnapshotScope &) = delete;
        ReadSnapshotScope &operator=(const ReadSnapshotScope &) = delete;

    private:
        friend class CoreStore;
        explicit ReadSnapshotScope(Connection *owner) : connection(owner) {}
        Connection *connection = nullptr;
    };

    class ExcludedDirectoriesScope {
    public:
        ExcludedDirectoriesScope() = default;
        ExcludedDirectoriesScope(const CoreStore &store, const std::vector<std::string> *patterns) noexcept
            : m_store(&store), m_previous(store.m_scopedExcludedDirectories)
        {
            store.m_scopedExcludedDirectories = patterns;
        }
        ~ExcludedDirectoriesScope()
        {
            if (m_store) m_store->m_scopedExcludedDirectories = m_previous;
        }
        ExcludedDirectoriesScope(const ExcludedDirectoriesScope &) = delete;
        ExcludedDirectoriesScope &operator=(const ExcludedDirectoriesScope &) = delete;

    private:
        const CoreStore *m_store = nullptr;
        const std::vector<std::string> *m_previous = nullptr;
    };

    static CoreResult<CoreStore> open(const CorePath &path);
    static CoreResult<CoreStore> openReusableReader(const CorePath &path);
    static CoreResult<CoreStore> openBoundedSnapshot(const CorePath &path,
        const std::function<bool()> &cancelled, unsigned maxVmSteps);
    CoreResult<ReadSnapshotScope> beginSnapshot(const CorePath &path);
    bool matchesPath(const CorePath &path) const;
    void shrinkMemory() const;
    ~CoreStore();
    CoreStore(CoreStore &&) noexcept;
    CoreStore &operator=(CoreStore &&) noexcept;

    CoreResult<CoreInstallation> installation() const;
    CoreResult<int> storeSchemaVersion() const;
    static bool isGenerationLocked(const CorePath &path);
    CoreResult<ExtensionConversionReport> planExtensionObservationConversion(
        const std::vector<ExtensionConversionManifest> &manifests,
        bool liveInstanceDetected = false,
        const std::function<bool()> &cancelled = {}) const;
    CoreResult<std::optional<FileScanToken>> fileRoot(std::string_view absoluteRoot) const;
    CoreResult<std::optional<FilePlacement>> filePlacement(std::int64_t root, std::string_view relativePath) const;
    CoreResult<std::vector<FilePlacement>> filePlacements(std::int64_t root, std::string_view after,
        unsigned limit, FilePlacementFilter filter = FilePlacementFilter::All) const;

    CoreResult<std::vector<PendingFileRead>> pendingFileReads(std::string_view directory, unsigned limit) const;
    CoreResult<std::optional<PendingFileRead>> pendingFileRead(std::string_view absolutePath) const;
    CoreResult<int> pendingFileCount() const;

    // Views passed to the visitor are valid only for the duration of the callback.
    // A missing scope means no source directories are configured.
    CoreResult<void> visitLocalDirectory(std::string_view directory,
        const std::optional<std::vector<std::string>> &enabledRoots,
        const LocalDirectoryVisitor &visit, const std::function<bool()> &cancelled = {},
        const std::vector<std::string> *excludedDirectories = nullptr) const;
    // Visits the native path of every recorded file beneath a directory, at any
    // depth, without touching storage. Paths under one source root arrive in
    // order; overlapping roots can repeat a path. Returns false when more than
    // maxFiles rows match, after visiting the first maxFiles.
    CoreResult<bool> visitLocalDirectoryTree(std::string_view directory,
        const std::optional<std::vector<std::string>> &enabledRoots, std::size_t maxFiles,
        const std::function<void(std::string_view path)> &visit, const std::function<bool()> &cancelled = {},
        const std::vector<std::string> *excludedDirectories = nullptr) const;
    CoreResult<void> visitLocalFile(std::string_view path, const FilePlacementHandle &file,
        const std::function<void(const LocalDirectoryFile &)> &visit, bool allowNewerVersion = false) const;
    CoreResult<void> visitLocalFileRatingArchives(std::span<const FilePlacementHandle> files,
        const std::function<void(std::size_t index, musicdata::ByteView archive, std::int64_t archiveSize)> &visit,
        const std::function<bool()> &cancelled = {}) const;
    CoreResult<void> visitLocalFileRatings(std::span<const FilePlacementHandle> files,
        const std::function<void(std::size_t index, int rating0To100)> &onSummaryRating,
        const std::function<void(std::size_t index, musicdata::ByteView archive, std::int64_t archiveSize)> &onFallbackArchive,
        const std::function<bool()> &cancelled = {}) const;

    using LocalFileSummaryRow = domain::LocalFileSummaryRow;
    CoreResult<void> visitLocalFileSummaries(const std::optional<std::vector<std::string>> &enabledRoots,
        const std::function<void(const LocalFileSummaryRow &)> &visit,
        const std::function<bool()> &cancelled = {},
        const std::vector<std::string> *excludedDirectories = nullptr) const;
    CoreResult<void> visitCapturedLocalFile(std::string_view path, const std::optional<ScanReadWitness> &expected,
        const std::function<void(const LocalDirectoryFile &)> &visit,
        const std::optional<ScanReadWitness> &observedLive = {}) const;

    CoreResult<void> visitLocalCatalogue(const std::optional<std::vector<std::string>> &enabledRoots,
        const std::function<void(LocalCatalogueFile)> &visit, const std::function<bool()> &cancelled,
        LocalCatalogueReadOptions options = {},
        const std::vector<std::string> *excludedDirectories = nullptr) const;
    CoreResult<LocalCatalogueFileLookup> visitLocalCatalogueFile(std::string_view path,
        const std::optional<std::vector<std::string>> &enabledRoots,
        const std::function<void(const LocalDirectoryFile &,
                                 const std::vector<LocalCatalogueFile::Membership> &)> &visit) const;
    CoreResult<void> visitBridgedLocalFiles(
        const std::function<void(std::string_view file, std::string_view locator, std::string_view recording,
            const musicdata::Value &columns)> &visit) const;
    CoreResult<void> visitBridgedLocalFileByPath(std::string_view nativePath,
        const std::function<void(std::string_view file, std::string_view recording,
            const musicdata::Value &columns)> &visit) const;
    CoreResult<void> visitBridgedLocalFile(std::string_view file, std::string_view nativePath,
        const std::function<void(std::string_view recording, const musicdata::Value &columns)> &visit) const;
    CoreResult<std::string> observedRecordingForPath(std::string_view path) const;
    // Returns the observed recording of a live captured placement, or an empty ID.
    CoreResult<std::string> currentObservedRecordingForPath(std::string_view path) const;
    CoreResult<LocalEdition> localEdition(std::string_view release, const CoreViewOptions &options) const;
    CoreResult<std::string> localArtistCanonical(std::string_view artist) const;
    CoreResult<LocalArtistAliases> localArtistAliases(std::size_t maxBytes,
        const std::function<bool()> &cancelled = {}) const;

    struct CurrentFileCapture {
        std::int64_t version;
        ScanFileSignature signature;
        std::string recording, evidence;
        std::optional<std::string> track;
        musicdata::Bytes archive;
        std::int64_t archiveSize;
        std::vector<std::pair<std::string, std::string>> subjectEvidence;
        std::optional<ScanReadWitness> witness = {};

        [[nodiscard]] std::expected<FileRatingObservation, MetadataBlob::DecodeError> ratingObservation() const;
    };
    static CoreResult<std::shared_ptr<const binding::LocalBindingRestore>> prepareLocalBindingRestore(
        const CorePath &destination, const GenerationId &former, std::string_view bundleDigest,
        const CatalogueBatch &bundle);

    CoreResult<std::optional<CurrentFileCapture>> currentFileCapture(std::string_view file) const;

    CoreResult<std::optional<RatingSelection>> ratingSelection(std::string_view absolutePath) const;
    CoreResult<std::vector<RatingReviewRow>> ratingReview(std::optional<std::int64_t> before) const;
    CoreResult<std::vector<RatingSplitChoice>> ratingSplits(std::string_view recording) const;
    CoreResult<std::vector<RatingReviewRow>> ratingDifferences(std::string_view recording,
        std::optional<std::string_view> split = {}) const;
    CoreResult<void> finishRatingRetirement(std::int64_t intent, std::string_view attempt);
    CoreResult<void> finishRatingCleanup(std::int64_t intent, std::string_view attempt);
    CoreResult<std::vector<RatingJournalEntry>> ratingJournals(std::int64_t after = 0) const;
    CoreResult<std::vector<RatingIntentStatus>> ratingIntents(std::string_view edit,
        std::int64_t after = 0, unsigned limit = maxRatingIntentPage) const;
    CoreResult<RatingMirrorClaim> ratingMirrorClaim(std::int64_t intent, std::string_view attempt) const;
    struct RatingIntentRootContext {
        std::string rootPath, relativePath;
        bool rootUnavailable = false;
        std::string rootDevice = {}, rootInode = {};
        std::vector<std::pair<std::string, std::string>> confirmedRoots = {};
    };
    CoreResult<std::optional<std::pair<std::string, std::string>>> ratingIntentPlacement(std::int64_t intent) const;
    CoreResult<std::optional<RatingIntentRootContext>> ratingIntentRoot(std::int64_t intent) const;

    struct PublicListingPairMatch {
        std::string listingId;
        std::string recordingId;
    };
    CoreResult<bool> hasOwnOriginTrust(std::string_view origin) const;
    CoreResult<std::optional<std::string>> observationIdentity(const ObservationIdentity &key) const;
    CoreResult<std::optional<PublicListingPairMatch>> publicListingPair(std::string_view service,
        std::string_view key, const CoreViewOptions &options = {}) const;
    CoreResult<std::optional<std::string>> recordingForHeldListing(std::string_view listing,
        const CoreViewOptions &options = {}) const;
    CoreResult<bool> hasPairedHistoryListen(std::string_view recordingId) const;
    static std::uint64_t observationCollisionRefusals();
    CoreResult<std::optional<Holding>> find(std::string_view id) const;
    CoreResult<bool> holdsOccurrence(std::string_view id) const;
    CoreResult<std::vector<Holding>> evidenceFor(std::string_view subject, std::string_view kind,
        unsigned limit) const;
    CoreResult<std::vector<Holding>> extensionsAbout(std::string_view subject, unsigned limit) const;

    CoreResult<LinkHeads> linkHeads(const LinkKey &key, AssertionTrust trust = {}) const;
    CoreResult<std::vector<std::pair<LinkKey, LinkHeads>>> fileBindingHeads(std::string_view file) const;
    // Includes committed private writer operations that leave the catalogue frontier unchanged.
    CoreResult<std::string> committedWriteStamp() const;
    CoreResult<LocalCatalogueRevision> localCatalogueRevision() const;
    CoreResult<GenreSettings> genreSettings() const;

    CoreResult<std::int64_t> mpdSourceId() const;
    CoreResult<std::string> mpdCatalogueRevision() const;
    CoreResult<std::vector<CoreMpdArtist>> mpdAlbumArtists() const;
    CoreResult<std::vector<CoreMpdAlbum>> mpdAlbumsForArtist(std::string_view artist) const;
    CoreResult<std::vector<CoreMpdTrack>> mpdTracksForArtist(std::string_view artist,
        const std::vector<std::string> &albums) const;
    CoreResult<void> visitMpdTracks(const std::function<bool(const CoreMpdTrack &)> &visit) const;

    CoreResult<std::optional<CoreQueueDocument>> currentQueue() const;
    CoreResult<std::optional<std::vector<CorePlaylistOccurrence>>> currentQueuePage(
        std::int64_t firstPlace, unsigned limit) const;
    CoreResult<std::vector<CoreQueueSummary>> savedQueueSummaries() const;
    CoreResult<std::vector<CoreQueueDocument>> savedQueues() const;
    CoreResult<std::optional<CoreQueueDocument>> queueDocument(std::string_view keyOrId) const;
    CoreResult<std::vector<CorePlaylist>> playlists() const;
    CoreResult<std::optional<CorePlaylist>> playlist(std::string_view id) const;
    CoreResult<std::vector<CorePlaylistOccurrence>> playlistOccurrences(std::string_view id) const;
    // All views are borrowed from the same snapshot for the duration of the callback.
    CoreResult<void> visitPlaylistEditorRows(std::string_view id,
        const std::function<void(const PlaylistEditorRow &)> &visit,
        const std::function<bool()> &cancelled) const;
    CoreResult<std::vector<std::pair<musicdata::RecordKind, musicdata::Value>>> playlistHistory(std::string_view id) const;
    CoreResult<std::string> resolvePlaylistRecording(std::string_view recording, std::string_view boundSource,
        const std::optional<std::vector<std::string>> &enabledRoots,
        const std::function<void(const LocalDirectoryFile &)> &visit, const std::function<bool()> &cancelled) const;
    // Row IDs of catalogue subjects, shared by the batch reads of one pinned
    // snapshot. Row IDs are not valid under any other snapshot.
    struct ResolvedSubject {
        std::int64_t row = 0;
        std::optional<std::int64_t> canonical; // Set when the subject belongs to a same-as group.
    };
    using ResolvedSubjects = std::map<std::string, ResolvedSubject, std::less<>>;
    // Canonical IDs under installation trust, in the order of the argument.
    CoreResult<std::vector<std::string>> canonicalRecordings(std::span<const std::string> recordings,
        const std::function<bool()> &cancelled = {}, ResolvedSubjects *known = nullptr) const;
    struct PlaylistRecordingQuery {
        std::string_view recording;
        std::string_view boundSource;
    };
    // Visits every query exactly once, in storage order rather than query order.
    CoreResult<void> resolvePlaylistRecordings(std::span<const PlaylistRecordingQuery> queries,
        const std::optional<std::vector<std::string>> &enabledRoots,
        const std::function<void(std::size_t index, std::string_view canonical,
            const LocalFileSummaryRow *summary, const LocalDirectoryFile *adHoc)> &visit,
        const std::function<bool()> &cancelled = {}, ResolvedSubjects *known = nullptr) const;
    CoreResult<bool> fileBindingWorkReady(const ApplyFileBindings &policy) const;
    CoreResult<bool> isRatingPublicationSuccessor(std::string_view fileId,
        const ScanReadWitness &heldWitness, const ScanReadWitness &liveWitness) const;
    CoreResult<AssertionHeads> annotationHeads(const AnnotationKey &key, AssertionTrust trust = {}) const;
    CoreResult<AliasGroup> canonical(AliasRelation relation, std::string_view member,
        AssertionTrust trust = {}) const;

    CoreResult<AnnotationView> groupedAnnotations(std::string_view listener, std::string_view subject,
        std::string_view kind, const CoreViewOptions &options = {}) const;
    CoreResult<PreferenceView> preferenceView(std::string_view listener, std::string_view subject,
        const CoreViewOptions &options = {}) const;
    CoreResult<std::vector<PersonalView>> personalViews(std::string_view listener,
        std::span<const std::string> subjects, const ActiveRatingPolicy &selection = {},
        const CoreViewOptions &options = {}) const;
    CoreResult<std::vector<ActiveRating>> activeRatings(std::string_view listener,
        std::span<const std::string> subjects, const ActiveRatingPolicy &selection = {},
        const CoreViewOptions &options = {}, ResolvedSubjects *known = nullptr) const;
    CoreResult<std::vector<ActivePreference>> activePreferences(std::string_view listener,
        std::span<const std::string> subjects, const CoreViewOptions &options = {},
        ResolvedSubjects *known = nullptr) const;
    CoreResult<std::map<std::string, ActiveRating, std::less<>>> allActiveRatings(std::string_view listener,
        const ActiveRatingPolicy &selection = {}, const CoreViewOptions &options = {}) const;
    struct ActiveRadioFlags {
        std::set<std::string, std::less<>> neverRadio;
        std::set<std::string, std::less<>> noLearn;
        std::set<std::string, std::less<>> contentPin;
    };
    CoreResult<ActiveRadioFlags> allActiveRadioFlags(std::string_view listener,
        const CoreViewOptions &options = {}) const;
    CoreResult<std::map<std::string, std::string, std::less<>>> allRecordingAliases(
        const std::function<bool()> &cancelled = {}) const;
    CoreResult<std::string> sameAsAliasStamp(const std::function<bool()> &cancelled = {}) const;
    CoreResult<CitationBasis> citationBasis(std::string_view revision, const CoreViewOptions &options = {}) const;
    CoreResult<IdentifierLookup> identifierLookup(std::string_view key, const CoreViewOptions &options = {}) const;
    CoreResult<SubjectIdentifiers> subjectIdentifiers(std::string_view subject, const CoreViewOptions &options = {}) const;
    CoreResult<PreferredIdentifier> preferredIdentifier(std::string_view subject,
        std::span<const std::string> namespaces, std::span<const std::string> keys = {},
        const CoreViewOptions &options = {}) const;
    CoreResult<MetadataView> metadataView(std::string_view subject, std::span<const MetadataSource> priorities = {},
        const CoreViewOptions &options = {}) const;
    CoreResult<PublicCatalogueDisplay> publicListingCatalogueDisplay(std::string_view listingId,
        std::string_view fallbackRecordingId = {}, const CoreViewOptions &options = {}) const;
    CoreResult<std::vector<RecordingSource>> recordingSources(std::string_view recording,
        const CoreViewOptions &options = {}) const;
    CoreResult<bool> ownsListing(std::string_view extension, std::string_view connection,
        std::string_view listing, std::span<const std::string> allowedServices = {}) const;
    CoreResult<bool> accountOwnsSubject(std::string_view extension, std::string_view account,
        std::string_view subject, const CoreViewOptions &options = {}) const;
    using ListingObservationOwner = domain::ListingObservationOwner;
    CoreResult<std::optional<ListingObservationOwner>> listingObservationOwner(std::string_view listing) const;
    CoreResult<std::vector<std::string>> listingCandidates(std::string_view after, unsigned limit) const;
    CoreResult<std::optional<std::string>> listingForResolvedSubject(std::string_view extension,
        std::string_view connection, std::string_view subject, const CoreViewOptions &options,
        std::span<const std::string> allowedServices = {}) const;
    CoreResult<std::vector<std::string>> listingResolvedSubjects(std::string_view extension,
        std::string_view connection, std::string_view listing, const CoreViewOptions &options = {},
        std::span<const std::string> allowedServices = {}) const;
    CoreResult<std::optional<std::string>> fileLocator(std::string_view fileId) const;
    struct LocalChromaprintCandidate {
        std::string fileId;
        std::string nativePath;
        std::string recording;
        std::int64_t durationMs = 0;
        bool hasChromaprint = false;
        bool adHoc = false;
    };
    CoreResult<std::vector<LocalChromaprintCandidate>> localFilesForFingerprinting(
        std::optional<std::string_view> fileFilter = std::nullopt,
        std::optional<std::string_view> pathFilter = std::nullopt) const;

    struct IndexedChromaprint {
        std::string fileId;
        std::string evidenceId;
        std::string recordingId;
        std::uint32_t algorithm = 2;
        std::uint64_t durationMs = 0;
        musicdata::Bytes fingerprint;
    };
    CoreResult<std::vector<IndexedChromaprint>> indexedChromaprints(
        std::optional<std::string_view> fileFilter = std::nullopt) const;
    CoreResult<bool> hasIndexedChromaprint(std::string_view fileOrListingId) const;
    CoreResult<std::vector<IndexedChromaprint>> chromaprintLshCandidates(
        std::string_view fileId, unsigned limit = 64) const;

    struct AudioMatchSummary {
        std::string recordingA;
        std::string recordingB;
        std::string fileA;
        std::string fileB;
        std::string linkId;
        std::string evidenceId;
        std::string state;
        std::string rule;
        std::uint32_t score = 0;
        std::uint64_t overlapMs = 0;
        std::int64_t offsetMs = 0;
    };
    CoreResult<std::vector<AudioMatchSummary>> audioMatchLinks(
        std::optional<std::string_view> stateFilter = std::nullopt) const;

    struct AuthorityStatus {
        std::size_t pendingRecordingMbids = 0;
        std::size_t resolvedSame = 0;
        std::size_t resolvedRedirect = 0;
        std::size_t resolvedNotFound = 0;
        std::size_t resolvedUnavailable = 0;
        std::size_t fingerprintedFiles = 0;
        std::size_t candidateAcoustIdLinks = 0;
        std::vector<std::string> enabledRoots = {};
    };
    CoreResult<AuthorityStatus> authorityStatus() const;
    CoreResult<std::vector<std::string>> pendingAuthorityRecordingKeys(unsigned limit = 100) const;
    CoreResult<std::vector<IndexedChromaprint>> filesPendingAcoustIdLookup(
        std::optional<std::string_view> fileFilter = std::nullopt, unsigned limit = 100) const;
    CoreResult<std::vector<std::string>> localPathsForContentProof(
        std::string_view wholeSha256,
        std::optional<std::tuple<std::string_view, std::int64_t, std::int64_t>> pcmKey = std::nullopt) const;
    CoreResult<std::vector<std::string>> similarCovers(std::string_view artwork, const CoreViewOptions &options = {}) const;

    struct ResolvedCoreArtwork {
        std::string sha256Hex;
        musicdata::Bytes placeholderBytes;
        musicdata::Bytes paletteBytes;
        std::string artworkId;
        int width = 0;
        int height = 0;

        bool operator==(const ResolvedCoreArtwork &) const = default;
    };

    struct SubjectArtworkResolution {
        std::vector<ResolvedCoreArtwork> direct;
        std::vector<std::string> localFilePaths;
        std::vector<ResolvedCoreArtwork> similarNeighbors;

        bool operator==(const SubjectArtworkResolution &) const = default;
    };

    CoreResult<SubjectArtworkResolution> resolveArtworkForSubject(
        std::string_view recordingId,
        std::string_view releaseId = {},
        bool preferRelease = true,
        const CoreViewOptions &options = {}) const;
    CoreResult<std::vector<CatalogueView>> catalogueViews(std::span<const std::string> subjects,
        std::span<const MetadataSource> priorities = {}, const CoreViewOptions &options = {}) const;

    CoreResult<binding::RecordingPreview> previewRecordingBinding(const binding::RecordingBucket &bucket,
        const std::function<bool()> &cancelled = {}) const;

private:
    friend class DomainCoordinator;
    friend struct DomainStoreFixture;
    friend struct detail::PairProtocol;
    // Accepts forwarded records. The caller of setUserTrust has already
    // obtained local authority to change the installation's user basis.
    CoreResult<CatalogueCommit> accept(const CatalogueBatch &batch,
        const std::function<bool()> &cancelled = {});
    CoreResult<CatalogueCommit> setUserTrust(std::string_view origin, UserTrust decision,
        const std::function<bool()> &cancelled = {});

    friend class HistoryStore;
    static CoreResult<CoreStore> open(const CorePath &path, CoreOpen mode,
        std::shared_ptr<detail::GenerationLease> lease, bool paired = false,
        const std::function<bool()> &cancelled = {}, unsigned maxReadVmSteps = 0);
    CoreResult<CoreCommandOutcome> execute(const CoreCommand &command, const std::function<bool()> &cancelled,
        bool &invalidated, CoreCommandOutcome *unpublishedEnqueue = nullptr);
    CoreResult<std::string> editGenreSettings(const GenreSettingsEdit &edit, const std::function<bool()> &cancelled);
    CoreResult<bool> applyMpdImport(const MpdCatalogue::Step &step, const std::function<bool()> &cancelled);
    CoreResult<void> recordRatingJournal(const RatingMirrorClaim &claim, std::string_view manifest);
    CoreResult<bool> hasUnbackfilledFileSummaries() const;
    CoreResult<std::size_t> backfillFileSummaries(unsigned limit, const std::function<bool()> &cancelled = {});
    CoreResult<void> fenceRatingPublication(const RatingMirrorClaim &claim, const std::function<void()> &publish);
    CoreResult<RatingPublicationSettlement> settleRatingPublication(std::int64_t intent, std::string_view attempt,
        RatingIntentState state, bool journal, const RatingPublicationRead *published, bool &invalidated,
        bool &captured, bool fileModified = true,
        const std::optional<RatingConflictWitness> &conflictWitness = {});
    void startSourceIndex(std::shared_ptr<std::atomic<std::shared_ptr<const SourceIndex>>> output,
        const GenerationId &generation, const std::function<bool()> &cancelled);
    void commitSources(detail::Transaction &tx, const CatalogueCommit &change,
        const std::function<bool()> &cancelled);
    template<class Call> auto queryView(const CoreViewOptions &options, Call call) const;
    explicit CoreStore(std::unique_ptr<Connection> connection);
    std::unique_ptr<Connection> db;
    mutable const std::vector<std::string> *m_scopedExcludedDirectories = nullptr;
};

}
