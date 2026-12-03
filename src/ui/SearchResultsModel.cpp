#include "ui/SearchResultsModel.h"

#include "core/MediaRef.h"
#include "search/SearchIndex.h"
#include "search/SearchRecord.h"

SearchResultsModel::SearchResultsModel(QObject *parent)
    : QAbstractListModel(parent)
{
}

void SearchResultsModel::setResults(QVector<Search::ScoredResult> results)
{
    beginResetModel();
    m_results = std::move(results);
    endResetModel();
}

void SearchResultsModel::clear()
{
    beginResetModel();
    m_results.clear();
    endResetModel();
}

bool SearchResultsModel::updateTrackRating(const QString &path, int rating0To100, const QString &recordingSubject)
{
    if (path.isEmpty() && recordingSubject.isEmpty()) return false;
    bool changed = false;
    for (int row = 0; row < m_results.size(); ++row) {
        Search::SearchRecord &rec = m_results[row].rec;
        const bool pathMatch = !path.isEmpty() && rec.path == path
            && (!isExtensionMedia(rec.path) || recordingSubject.isEmpty());
        const bool subjectMatch = !recordingSubject.isEmpty() && rec.localCatalogue
            && (rec.localCatalogue->recording == recordingSubject
                || rec.localCatalogue->canonicalRecording == recordingSubject
                || rec.localCatalogue->observedRecording == recordingSubject);
        if (!pathMatch && !subjectMatch) continue;
        if (rec.rating0To100 == rating0To100) continue;
        rec.rating0To100 = rating0To100;
        const QModelIndex idx = index(row);
        emit dataChanged(idx, idx, {SearchRecordRole, Qt::DisplayRole});
        changed = true;
    }
    return changed;
}

int SearchResultsModel::rowCount(const QModelIndex &parent) const
{
    if (parent.isValid()) return 0;
    return static_cast<int>(m_results.size());
}

QVariant SearchResultsModel::data(const QModelIndex &index, int role) const
{
    if (!index.isValid() || index.row() >= static_cast<int>(m_results.size())) {
        return {};
    }

    const Search::ScoredResult &sr = m_results[index.row()];

    switch (role) {
    case Qt::DisplayRole:
        return sr.rec.title;

    case SearchRecordRole:
        return QVariant::fromValue(sr.rec);

    default:
        return {};
    }
}
