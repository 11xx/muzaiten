#pragma once

// Lightweight per-track record held in the in-memory search index.  One record
// per library + MPD track; built once when the index is (re)loaded, kept for
// the session. Only the fields needed for matching and display are stored here.
// Selected Core rows retain the coordinates required to validate an action.

#include "core/Track.h"
#include "search/fold/Fold.h"

#include <QHash>
#include <QString>
#include <QVector>
#include <QtTypes>

namespace Search {

enum class TrackSource { Local, Mpd };

struct SearchRecord {
    // ---- display (original case) ----------------------------------------
    QString title;
    QString artistName;
    QString albumArtistName;
    QString albumTitle;
    QString date;        // year string, e.g. "2024" or "2024-03-15"
    QString filename;    // basename only, e.g. "01 So What.flac"
    QString path;        // full path or MPD URI

    // ---- sort/reading names (raw; folded into the norms below) -----------
    // Often romaji/kana for non-Latin titles (Picard *sort / *sorten tags).
    // Transient: folded into the norms then cleared to reclaim memory.
    QString titleSort;
    QString artistSort;
    QString albumArtistSort;
    QString albumSort;

    // ---- normalized for case-insensitive matching (folded) ---------------
    QString normTitle;
    QString normArtist;
    QString normAlbumArtist;
    QString normAlbum;
    QString normFilename;
    QString normPath;

    // ---- numeric / short-string tokens ------------------------------------
    qint64 durationMs = 0;
    int rating0To100 = -1;   // effective rating; -1 = unset
    int sampleRateHz = 0;
    int bitrateKbps = 0;
    int channels = 0;
    int bitDepth = 0;        // not scanned yet (placeholder for a future scan); 0 = unknown
    QString codec;           // lower-cased codec, e.g. "flac", "vorbis", "alac".
                             // `ext:` reads the filename instead; they differ.

    // ---- ordering helpers (used by the ranking layer / MusicSort) ---------
    int trackNumber = 0;
    int discNumber = 0;
    qint64 fileMtime = 0;
    qint64 fileSize = 0;

    TrackSource source = TrackSource::Local;
    std::optional<LocalFileIdentity> localFile;
    std::optional<LocalCatalogueIdentity> localCatalogue;
};

SearchRecord recordFromTrack(const Track &track);
Track trackFromRecord(const SearchRecord &record);

// Compute a record's folded norm fields from its display fields and sort/reading
// names: every folded form of each (Fold::foldSegments), the sort name's after
// the display text's. The raw sort names are folded in and then cleared to
// reclaim memory. Touches only `rec`, so distinct records fold concurrently.
inline void foldRecordFields(SearchRecord &rec)
{
    const auto foldField = [](const QString &text, const QString &reading) {
        QString f = Fold::foldSegments(text);
        if (!reading.isEmpty()) {
            const QString fr = Fold::foldSegments(reading);
            if (!fr.isEmpty() && fr != f) {
                f += Fold::kSegmentSeparator + fr;
            }
        }
        return f;
    };
    rec.normTitle       = foldField(rec.title, rec.titleSort);
    rec.normArtist      = foldField(rec.artistName, rec.artistSort);
    rec.normAlbumArtist = foldField(rec.albumArtistName, rec.albumArtistSort);
    rec.normAlbum       = foldField(rec.albumTitle, rec.albumSort);
    rec.normFilename    = Fold::foldSegments(rec.filename);
    rec.normPath        = Fold::foldSegments(rec.path);
    rec.titleSort.clear();
    rec.artistSort.clear();
    rec.albumArtistSort.clear();
    rec.albumSort.clear();
}

// Share one buffer per distinct value of the high-repetition norms (artist,
// album artist, album) through `pool`.
inline void internRecordNorms(SearchRecord &rec, QHash<QString, QString> &pool)
{
    const auto intern = [&pool](QString &v) {
        if (v.isEmpty()) {
            return;
        }
        const auto it = pool.constFind(v);
        if (it != pool.constEnd()) {
            v = it.value();
        } else {
            pool.insert(v, v);
        }
    };
    intern(rec.normArtist);
    intern(rec.normAlbumArtist);
    intern(rec.normAlbum);
}

// foldRecordFields, then internRecordNorms when `pool` is given.
inline void foldRecordNorms(SearchRecord &rec, QHash<QString, QString> *pool = nullptr)
{
    foldRecordFields(rec);
    if (pool) {
        internRecordNorms(rec, *pool);
    }
}

// foldRecordNorms over every record, with the folding fanned across cores in
// contiguous slices and the interning on the calling thread in record order.
// Each record's norms equal those of a serial foldRecordNorms.
void foldRecordBatch(QVector<SearchRecord> &records, QHash<QString, QString> *pool = nullptr);

} // namespace Search
