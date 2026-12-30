#include "search/fold/Fold.h"

#include "native/Utf8.h"

#include <fold.h>

#include <algorithm>
#include <iterator>
#include <new>
#include <optional>
#include <stdexcept>

namespace Search::Fold {

static_assert(kSegmentSeparator == FOLD_SEGMENT_SEPARATOR);

namespace {

// Raise this when foldSegments() or foldAll() changes what it adds to libfold.
constexpr std::uint64_t kRevision = 1;

struct Result : fold_result {
    Result() : fold_result{} {}
    ~Result() { fold_result_free(nullptr, this); }
    Result(const Result &) = delete;
    Result &operator=(const Result &) = delete;
};

struct AllResult : fold_all_result {
    AllResult() : fold_all_result{} {}
    ~AllResult() { fold_all_free(nullptr, this); }
    AllResult(const AllResult &) = delete;
    AllResult &operator=(const AllResult &) = delete;
};

void check(fold_status status)
{
    if (status == FOLD_OK) return;
    if (status == FOLD_NO_MEMORY) throw std::bad_alloc();
    throw std::length_error("text cannot be folded");
}

std::string_view textOf(const fold_result &result)
{
    return {result.text, result.text_len};
}

FoldResult toFoldResult(const fold_result &result)
{
    return {std::string(textOf(result)),
            std::vector<int>(result.src_index, result.src_index + result.src_index_len)};
}

bool isRepeatMark(char32_t cp)
{
    return cp == U'々' || cp == U'〻';
}

bool isHan(char32_t cp)
{
    return (cp >= 0x3400 && cp <= 0x9FFF) || (cp >= 0xF900 && cp <= 0xFAFF) || (cp >= 0x20000 && cp <= 0x3FFFF);
}

// 佐々木 is also written 佐佐木, the usual form in Chinese. libfold reads the
// repeat mark but does not spell it out, so this gives the text with each mark
// replaced by the character it repeats. One code point stands for another, so
// both texts share their positions.
std::optional<std::string> withRepeatsWritten(std::string_view src)
{
    if (src.find("々") == std::string_view::npos && src.find("〻") == std::string_view::npos) return std::nullopt;
    std::string out;
    out.reserve(src.size());
    std::string_view repeated;
    bool changed = false;
    for (std::size_t offset = 0; offset < src.size();) {
        char32_t cp = 0;
        const std::size_t length = muzaiten::native::decodeUtf8(src, offset, cp);
        const std::string_view character = src.substr(offset, length);
        offset += length;
        if (isRepeatMark(cp) && !repeated.empty()) {
            out += repeated;
            changed = true;
            continue;
        }
        repeated = isHan(cp) ? character : std::string_view{};
        out += character;
    }
    return changed ? std::optional(std::move(out)) : std::nullopt;
}

} // namespace

FoldResult fold(std::string_view src)
{
    Result result;
    check(fold_primary(nullptr, nullptr, src.data(), src.size(), &result));
    return toFoldResult(result);
}

std::string foldText(std::string_view src)
{
    Result result;
    check(fold_text(nullptr, nullptr, src.data(), src.size(), &result));
    return std::string(textOf(result));
}

std::string foldSegments(std::string_view src)
{
    Result result;
    check(fold_segments(nullptr, nullptr, src.data(), src.size(), nullptr, nullptr, &result));
    std::string segments(textOf(result));
    if (const auto written = withRepeatsWritten(src)) {
        segments.push_back(kSegmentSeparator);
        segments += foldText(*written);
    }
    return segments;
}

std::vector<FoldResult> foldAll(std::string_view src)
{
    AllResult result;
    check(fold_all(nullptr, nullptr, src.data(), src.size(), nullptr, &result));
    std::vector<FoldResult> folds;
    folds.reserve(result.count + 1);
    std::transform(result.items, result.items + result.count, std::back_inserter(folds), toFoldResult);
    if (const auto written = withRepeatsWritten(src)) folds.push_back(fold(*written));
    return folds;
}

std::uint64_t cacheSignature()
{
    static const std::uint64_t signature =
        (fold_cache_signature(nullptr, nullptr) ^ kRevision) * 0x9E3779B97F4A7C15ULL;
    return signature;
}

} // namespace Search::Fold
