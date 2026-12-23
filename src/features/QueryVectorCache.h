#pragma once

#include "native/SqliteDb.h"

#include <string>
#include <vector>

// Persistent text -> query-vector memo for semantic search. A query vector
// depends only on the provider model identity (checkpoint sha + feature
// revision), never on library contents, so a hit skips the provider process
// and its ~1 s cold ONNX session load entirely. Lives under the cache dir:
// disposable, recomputable, safe to delete at any time.
class QueryVectorCache
{
public:
    struct Identity {
        std::string capability;
        std::string model;
        std::string checkpointSha256;
        std::string featureRevision;
        int vectorDimension = 0;

        bool operator==(const Identity &) const = default;

        bool valid() const
        {
            return !capability.empty() && !model.empty() && !checkpointSha256.empty()
                && !featureRevision.empty() && vectorDimension > 0;
        }
    };

    explicit QueryVectorCache(const std::string &databasePath);
    ~QueryVectorCache();

    QueryVectorCache(const QueryVectorCache &) = delete;
    QueryVectorCache &operator=(const QueryVectorCache &) = delete;

    bool isOpen() const;
    std::vector<float> lookup(const Identity &identity, const std::string &queryText);
    bool store(const Identity &identity, const std::string &queryText, const std::vector<float> &vector);

    // XDG cache location shared by muzaiten and the GUI.
    static std::string defaultPath();
    // Whitespace-insensitive key form so "piano  jazz" and "piano jazz" hit
    // the same row; semantic content is unchanged by whitespace runs.
    static std::string normalizedQueryText(const std::string &text);

private:
    bool ensureSchema();
    void pruneIfOversized();

    muzaiten::native::SqliteDb m_db;
    bool m_open = false;
};
