#include "search/SearchRecord.h"

#include <QThread>

#include <algorithm>
#include <atomic>
#include <thread>
#include <vector>

namespace Search {

void foldRecordBatch(QVector<SearchRecord> &records, QHash<QString, QString> *pool)
{
    // Workers claim short runs of records in turn, so a stretch of costly
    // scripts (Han readings, say) cannot leave one worker behind while the
    // others idle. Leave a core for the GUI and audio threads, as the index
    // scan does, and stay serial where spawning would not pay off.
    constexpr qsizetype kClaim = 32;
    constexpr qsizetype kMinPerThread = 128;
    const qsizetype count = records.size();
    const qsizetype cores = std::clamp(QThread::idealThreadCount() - 1, 1, 12);
    const qsizetype workers = std::clamp<qsizetype>(count / kMinPerThread, 1, cores);

    SearchRecord *const data = records.data(); // detaches before any worker reads
    std::atomic<qsizetype> next{0};
    const auto foldClaims = [data, count, &next] {
        for (qsizetype lo = next.fetch_add(kClaim, std::memory_order_relaxed); lo < count;
             lo = next.fetch_add(kClaim, std::memory_order_relaxed)) {
            const qsizetype hi = std::min(count, lo + kClaim);
            for (qsizetype i = lo; i < hi; ++i) foldRecordFields(data[i]);
        }
    };
    {
        std::vector<std::thread> threads;
        threads.reserve(static_cast<std::size_t>(workers - 1));
        for (qsizetype w = 1; w < workers; ++w) threads.emplace_back(foldClaims);
        foldClaims();
        for (std::thread &t : threads) t.join();
    }

    if (pool) {
        for (qsizetype i = 0; i < count; ++i) internRecordNorms(data[i], *pool);
    }
}

} // namespace Search
