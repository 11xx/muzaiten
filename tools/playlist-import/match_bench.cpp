// Offline matcher benchmark: runs PlaylistMatcher over JSONL playlists against a
// real library.sqlite and tallies/inspects the outcomes, for tuning the matcher
// against real data. Dev tool: not part of the app, not a registered test.
// Point it at a COPY of a library DB (never the live store).
//
//   playlist_match_bench <library.sqlite> <playlist.jsonl> [more.jsonl ...] [--verbose]
//
// --verbose prints one line per entry: [status] Artist - Title | resolution.

#include "db/Database.h"
#include "playlist/PlaylistImport.h"
#include "playlist/PlaylistMatcher.h"
#include "search/Exclusion.h"
#include "search/RankConfig.h"
#include "search/SearchIndex.h"

#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <string>
#include <vector>

namespace {

const char *label(PlaylistMatcher::Decision d)
{
    using D = PlaylistMatcher::Decision;
    switch (d) {
    case D::Matched:     return "matched";
    case D::Approximate: return "approx ";
    case D::MultiMatch:  return "multi  ";
    case D::Pending:     return "pending";
    }
    return "?";
}

} // namespace

int main(int argc, char **argv)
{
    std::string libPath;
    std::vector<std::string> files;
    bool verbose = false;
    for (int i = 1; i < argc; ++i) {
        const std::string a(argv[i]);
        if (a == "--verbose" || a == "-v") {
            verbose = true;
        } else if (libPath.empty()) {
            libPath = a;
        } else {
            files.push_back(a);
        }
    }
    if (libPath.empty() || files.empty()) {
        std::fprintf(stderr, "usage: playlist_match_bench <library.sqlite> <playlist.jsonl ...> [--verbose]\n");
        return 2;
    }

    Database db("match-bench");
    if (!db.open(libPath)) {
        std::fprintf(stderr, "open failed: %s\n", db.lastError().c_str());
        return 1;
    }
    // Mirror the app: drop tracks excluded by the saved Search-ranking rules.
    std::vector<Search::SearchRecord> records = db.allTracksForSearch();
    const Search::RankConfig rank = Search::RankConfig::fromJsonString(db.setting("search.ranking"));
    std::vector<Search::ExcludeMatcher> excludes;
    for (const Search::ExcludeRule &rule : rank.excludes) {
        Search::ExcludeMatcher matcher(rule);
        if (matcher.isValid()) {
            excludes.push_back(std::move(matcher));
        }
    }
    const int beforeExcl = static_cast<int>(records.size());
    if (!excludes.empty()) {
        records.erase(std::remove_if(records.begin(), records.end(),
                          [&excludes](const Search::SearchRecord &rec) {
                              for (const Search::ExcludeMatcher &m : excludes) {
                                  if (m.matches(rec)) {
                                      return true;
                                  }
                              }
                              return false;
                          }),
                      records.end());
    }
    std::fprintf(stderr, "indexed %d tracks (%d excluded by %d rules)\n",
                 static_cast<int>(records.size()), beforeExcl - static_cast<int>(records.size()),
                 static_cast<int>(excludes.size()));
    Search::SearchIndex index;
    index.build(records);

    int gM = 0;
    int gA = 0;
    int gMu = 0;
    int gP = 0;
    int gTotal = 0;
    using D = PlaylistMatcher::Decision;
    for (const std::string &file : files) {
        std::string err;
        const auto entries = PlaylistImport::parseFile(file, &err);
        int m = 0;
        int a = 0;
        int mu = 0;
        int p = 0;
        for (const auto &e : entries) {
            const auto o = PlaylistMatcher::match(index, e);
            switch (o.decision) {
            case D::Matched:     ++m;  break;
            case D::Approximate: ++a;  break;
            case D::MultiMatch:  ++mu; break;
            case D::Pending:     ++p;  break;
            }
            if (verbose) {
                const std::string src = e.artist.empty()
                    ? e.title
                    : (e.artist + " - " + e.title);
                std::string resolved;
                if (o.decision == D::Matched || o.decision == D::Approximate) {
                    resolved = std::to_string(o.confidence0To100) + "% => " + o.best.path;
                } else if (o.decision == D::MultiMatch) {
                    resolved = std::to_string(o.candidatePaths.size()) + " candidates:";
                    for (const std::string &c : o.candidatePaths) {
                        resolved += "\n        - " + c;
                    }
                }
                std::printf("  [%s] %-55s | %s\n", label(o.decision),
                            src.substr(0, 55).c_str(), resolved.c_str());
            }
        }
        const std::string fileName = std::filesystem::path(file).filename().string();
        std::printf("%-52s n=%-5lld matched=%-4d approx=%-3d multi=%-4d pending=%-3d\n",
                    fileName.substr(0, 52).c_str(),
                    static_cast<long long>(entries.size()), m, a, mu, p);
        gM += m;
        gA += a;
        gMu += mu;
        gP += p;
        gTotal += static_cast<int>(entries.size());
    }
    std::printf("---\nTOTAL n=%d  matched=%d (%.0f%%)  approx=%d  multi=%d  pending=%d\n",
                gTotal, gM, gTotal ? 100.0 * gM / gTotal : 0.0, gA, gMu, gP);
    return 0;
}
