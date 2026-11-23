#pragma once

#include "TransformIO.h"
#include <map>

namespace muzaiten::musicdata {

inline Value stringValue(std::string_view text) { return {std::string(text)}; }
inline Value object() { return {Value::Map{}}; }

Value *editMember(Value &body, std::string_view key);
void setMember(Value &body, std::string_view key, Value value);
void eraseMember(Value &body, std::string_view key);
Bytes encodeNamed(RecordKind kind, Value &body);
std::pair<RecordKind, Value> decodeNamed(ByteView raw, const TransformContext &context);

class DocumentWriter {
public:
    DocumentWriter(std::ostream &output, Carrier format);
    void add(RecordKind kind, ByteView raw);
    Digest finish();
    std::uint64_t decodedBytes() const { return decoded; }

private:
    FrameWriter writer;
    Sha256 hash;
    std::uint64_t decoded = 0;
    std::array<std::uint64_t, static_cast<unsigned>(RecordKind::Count)> counts{};
};

struct TransformRecord {
    TransformRecord(RecordKind recordKind, ByteView data, std::pmr::memory_resource *memory)
        : kind(recordKind), bytes(data.begin(), data.end(), memory) {}

    void replace(ByteView data) { bytes.assign(data.begin(), data.end()); }
    RecordKind kind;
    std::pmr::vector<std::uint8_t> bytes;
};

using TransformRecords = std::pmr::vector<TransformRecord>;

class CapturedDocument final : public RecordVisitor {
public:
    explicit CapturedDocument(TransformContext &owner, std::string_view playlist = {})
        : header(&owner.memory), section(&owner.memory), shared(&owner.memory), places(&owner.memory),
          sectionTimes(&owner.memory), context(owner), requested(playlist) {}

    void record(Carrier carrier, RecordKind kind, const Value &body, ByteView raw) override;
    void finish(const Digest &) override {}

    std::pmr::vector<std::uint8_t> header, section;
    TransformRecords shared, places;
    using Times = std::array<std::optional<std::uint64_t>, 2>;
    std::pmr::map<Digest, Times> sectionTimes;

private:
    TransformContext &context;
    std::string_view requested;
    bool inSection = false;
    bool takeSection = false;
};

void writeCheckedDocument(Carrier carrier, Value &header, const TransformRecords &records,
    const std::filesystem::path &destination, TransformContext &context, bool coreRecipient);
void sortExtensions(TransformRecords &records, TransformContext &context);

}
