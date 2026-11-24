#include "TransformRecords.h"

#include <algorithm>

namespace muzaiten::musicdata {
namespace {

using enum RecordKind;

}

DocumentWriter::DocumentWriter(std::ostream &output, Carrier format) : writer(output, format) {}

void DocumentWriter::add(RecordKind kind, ByteView raw)
{
    writer.writeRecord(raw);
    decoded += raw.size();
    hash.add(raw);
    ++counts[static_cast<unsigned>(kind)];
}

Digest DocumentWriter::finish()
{
    auto countsMap = object();
    for (unsigned i = 0; i < counts.size(); ++i) {
        if (counts[i] != 0)
            setMember(countsMap, recordName(static_cast<RecordKind>(i)), Value{counts[i]});
    }
    auto trailer = object();
    setMember(trailer, "counts", std::move(countsMap));
    const auto digest = hash.finish();
    setMember(trailer, "sha256", Value{Bytes(digest.begin(), digest.end())});
    const auto raw = encodeNamed(Trailer, trailer);
    writer.writeRecord(raw);
    decoded += raw.size();
    writer.finish();
    return digest;
}

Value *editMember(Value &body, std::string_view key)
{
    return const_cast<Value *>(member(body, key));
}

void setMember(Value &body, std::string_view key, Value value)
{
    if (auto *held = editMember(body, key))
        *held = std::move(value);
    else
        std::get<Value::Map>(body.data).emplace_back(stringValue(key), std::move(value));
}

void eraseMember(Value &body, std::string_view key)
{
    std::erase_if(std::get<Value::Map>(body.data), [&](const auto &entry) { return asText(entry.first) == key; });
}

Bytes encodeNamed(RecordKind kind, Value &body)
{
    auto record = object();
    setMember(record, recordName(kind), std::move(body));
    auto encoded = encodeRecord(record);
    body = std::move(std::get<Value::Map>(record.data).front().second);
    return encoded;
}

std::pair<RecordKind, Value> decodeNamed(ByteView raw, const TransformContext &context)
{
    auto record = decodeRecord(raw, context.options.reader.structure.recordValueBudget);
    auto *map = std::get_if<Value::Map>(&record.data);
    requireRule(map && map->size() == 1, "REC-KIND");
    return {recordKind(asText(map->front().first)), std::move(map->front().second)};
}

void CapturedDocument::record(Carrier carrier, RecordKind kind, const Value &body, ByteView raw)
{
    context.checkpoint();
    if (kind == Trailer)
        return;
    if (kind == Header) {
        header.assign(raw.begin(), raw.end());
        inSection = takeSection = false;
        return;
    }
    if (kind == Section) {
        inSection = true;
        takeSection = textMember(body, "playlist") == requested;
        if (takeSection) {
            section.assign(raw.begin(), raw.end());
            places.clear();
            auto &times = sectionTimes[valueDigest(*member(body, "revision"))];
            constexpr std::array keys{"created_at", "updated_at"};
            for (std::size_t i = 0; i < keys.size(); ++i) {
                if (const auto *value = get<std::uint64_t>(member(body, keys[i])); !times[i] && value)
                    times[i] = *value;
            }
        }
        return;
    }
    if (inSection) {
        if (takeSection)
            places.emplace_back(kind, raw, &context.memory);
        return;
    }
    if (carrier == Carrier::Mlb && kind == Ext && items(member(body, "about")).empty())
        return;
    shared.emplace_back(kind, raw, &context.memory);
}

void sortExtensions(TransformRecords &records, TransformContext &context)
{
    // ext is a suffix in both target carriers. Redaction can change its raw sort key.
    const auto start = std::ranges::find(records, Ext, &TransformRecord::kind);
    const auto end = std::find_if(start, records.end(), [](const auto &entry) { return entry.kind != RecordKind::Ext; });
    struct Key {
        std::size_t index;
        std::pmr::string name;
        bool anonymous;
    };
    std::pmr::vector<Key> keys(&context.memory);
    for (auto it = start; it != end; ++it) {
        context.checkpoint();
        const auto &[kind, body] = decodeNamed(it->bytes, context);
        keys.push_back({static_cast<std::size_t>(it - records.begin()),
            std::pmr::string(textMember(body, "kind"), &context.memory), !member(body, "id")});
    }
    std::ranges::sort(keys, [&](const Key &a, const Key &b) {
        if (a.name != b.name)
            return a.name < b.name;
        return records[a.index].bytes < records[b.index].bytes;
    });
    TransformRecords sorted(&context.memory);
    sorted.reserve(keys.size());
    for (const auto &key : keys) {
        auto &record = records[key.index];
        if (key.anonymous && !sorted.empty() && sorted.back().bytes == record.bytes) {
            ++context.report.omittedRecords;
            continue;
        }
        sorted.push_back(std::move(record));
    }
    const auto position = records.erase(start, end);
    records.insert(position, std::make_move_iterator(sorted.begin()), std::make_move_iterator(sorted.end()));
}

void writeCheckedDocument(Carrier carrier, Value &header, const TransformRecords &records,
    const std::filesystem::path &destination, TransformContext &context, bool coreRecipient)
{
    requireRule(!destination.empty(), "TRANSFORM-IO");
    if (carrier == Carrier::Mzt && get<Bytes>(member(header, "revision"))) {
        Sha256 hash;
        for (const auto &record : records) {
            context.checkpoint();
            hash.add(record.bytes);
        }
        const auto digest = hash.finish();
        setMember(header, "revision", Value{Bytes(digest.begin(), digest.end())});
    }
    OutputStage stage(destination, context);
    DocumentWriter writer(stage.output(), carrier);
    writer.add(Header, encodeNamed(Header, header));
    for (const auto &record : records)
        writer.add(record.kind, record.bytes);
    writer.finish();
    (void)readDocument(stage.rewind(), context.options.reader);
    if (coreRecipient && context.options.reader.structure.profile != ValueProfile::Core) {
        auto core = context.options.reader;
        core.structure.profile = ValueProfile::Core;
        (void)readDocument(stage.rewind(), core);
    }
    stage.publish();
}

}
