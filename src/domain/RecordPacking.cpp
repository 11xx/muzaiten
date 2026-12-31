#define ZSTD_STATIC_LINKING_ONLY
#include "domain/RecordPacking.h"

#include <zstd.h>

#include <memory>
#include <string_view>
#include <vector>

namespace muzaiten::domain::detail {
namespace {

constexpr unsigned char dictionaryBytes[] = {
#embed "RecordPacking.dict"
};
constexpr unsigned char packedMark = 0x01;
constexpr std::size_t smallestPacked = 48;
constexpr std::size_t largestBody = 64 * 1024 * 1024;

struct Codec {
    std::unique_ptr<ZSTD_CCtx, decltype(&ZSTD_freeCCtx)> compress{ZSTD_createCCtx(), ZSTD_freeCCtx};
    std::unique_ptr<ZSTD_DCtx, decltype(&ZSTD_freeDCtx)> expand{ZSTD_createDCtx(), ZSTD_freeDCtx};
    std::vector<unsigned char> buffer;

    Codec()
    {
        static const std::unique_ptr<ZSTD_CDict, decltype(&ZSTD_freeCDict)> writing{
            ZSTD_createCDict(dictionaryBytes, sizeof(dictionaryBytes), 3), ZSTD_freeCDict};
        static const std::unique_ptr<ZSTD_DDict, decltype(&ZSTD_freeDDict)> reading{
            ZSTD_createDDict(dictionaryBytes, sizeof(dictionaryBytes)), ZSTD_freeDDict};
        // Small bodies cannot pay for a magic number and a dictionary number.
        ZSTD_CCtx_refCDict(compress.get(), writing.get());
        ZSTD_CCtx_setParameter(compress.get(), ZSTD_c_format, ZSTD_f_zstd1_magicless);
        ZSTD_CCtx_setParameter(compress.get(), ZSTD_c_dictIDFlag, 0);
        ZSTD_DCtx_refDDict(expand.get(), reading.get());
        ZSTD_DCtx_setParameter(expand.get(), ZSTD_d_format, ZSTD_f_zstd1_magicless);
    }
};

Codec &codec()
{
    thread_local Codec instance;
    return instance;
}

void pack(sqlite3_context *context, int, sqlite3_value **values)
{
    const auto size = static_cast<std::size_t>(sqlite3_value_bytes(values[0]));
    const auto *plain = static_cast<const unsigned char *>(sqlite3_value_blob(values[0]));
    if (sqlite3_value_type(values[0]) != SQLITE_BLOB || size < smallestPacked) {
        sqlite3_result_value(context, values[0]);
        return;
    }
    auto &tool = codec();
    tool.buffer.resize(ZSTD_compressBound(size) + 1);
    tool.buffer[0] = packedMark;
    const auto packed = ZSTD_compress2(tool.compress.get(), tool.buffer.data() + 1, tool.buffer.size() - 1, plain, size);
    if (ZSTD_isError(packed) || packed + 1 >= size) sqlite3_result_value(context, values[0]);
    else sqlite3_result_blob64(context, tool.buffer.data(), packed + 1, SQLITE_TRANSIENT);
}

void unpack(sqlite3_context *context, int, sqlite3_value **values)
{
    const auto size = static_cast<std::size_t>(sqlite3_value_bytes(values[0]));
    const auto *stored = static_cast<const unsigned char *>(sqlite3_value_blob(values[0]));
    if (sqlite3_value_type(values[0]) != SQLITE_BLOB || size == 0 || stored[0] != packedMark) {
        sqlite3_result_value(context, values[0]);
        return;
    }
    auto &tool = codec();
    ZSTD_FrameHeader header;
    if (ZSTD_getFrameHeader_advanced(&header, stored + 1, size - 1, ZSTD_f_zstd1_magicless) != 0
        || header.frameContentSize > largestBody) {
        sqlite3_result_error_code(context, SQLITE_CORRUPT);
        return;
    }
    tool.buffer.resize(header.frameContentSize);
    const auto plain = ZSTD_decompressDCtx(tool.expand.get(), tool.buffer.data(), tool.buffer.size(), stored + 1, size - 1);
    if (ZSTD_isError(plain) || plain != header.frameContentSize) sqlite3_result_error_code(context, SQLITE_CORRUPT);
    else sqlite3_result_blob64(context, tool.buffer.data(), plain, SQLITE_TRANSIENT);
}

} // namespace

int installRecordPacking(sqlite3 *connection)
{
    constexpr int flags = SQLITE_UTF8 | SQLITE_DETERMINISTIC | SQLITE_INNOCUOUS;
    if (const int status = sqlite3_create_function_v2(connection, "mzt_pack", 1, flags, nullptr, pack, nullptr, nullptr, nullptr))
        return status;
    if (const int status = sqlite3_create_function_v2(connection, "mzt_unpack", 1, flags, nullptr, unpack, nullptr, nullptr, nullptr))
        return status;
    return viewPackedRecords(connection);
}

int viewPackedRecords(sqlite3 *connection)
{
    if (sqlite3_table_column_metadata(connection, "main", "ops_file_capture", nullptr, nullptr, nullptr, nullptr, nullptr, nullptr)
        != SQLITE_OK)
        return SQLITE_OK;
    return sqlite3_exec(connection, R"(
        CREATE TEMP VIEW IF NOT EXISTS record AS SELECT rid,kind,mzt_unpack(body) AS body FROM main.record;
        CREATE TEMP VIEW IF NOT EXISTS ops_source_group AS SELECT canonical,mzt_unpack(body) AS body FROM main.ops_source_group;
        CREATE TEMP VIEW IF NOT EXISTS ops_file_capture AS SELECT file_rid,version,byte_size,mtime_seconds,mtime_nanoseconds,recording,track,
            mzt_unpack(assignments) AS assignments,evidence,archive,archive_size,comparable,
            mzt_unpack(subject_evidence) AS subject_evidence,observed_at FROM main.ops_file_capture;)",
        nullptr, nullptr, nullptr);
}

int defineSchema(sqlite3 *connection, const char *statements)
{
    const std::string_view text(statements);
    const bool onPacked = text.contains("ON ops_file_capture") || text.contains("ON record") || text.contains("ON ops_source_group");
    if (!onPacked || (!text.contains("CREATE INDEX") && !text.contains("CREATE TRIGGER")))
        return sqlite3_exec(connection, statements, nullptr, nullptr, nullptr);
    sqlite3_exec(connection, "DROP VIEW IF EXISTS temp.record; DROP VIEW IF EXISTS temp.ops_source_group;"
        "DROP VIEW IF EXISTS temp.ops_file_capture", nullptr, nullptr, nullptr);
    const int status = sqlite3_exec(connection, statements, nullptr, nullptr, nullptr);
    return status != SQLITE_OK ? status : viewPackedRecords(connection);
}

} // namespace muzaiten::domain::detail
