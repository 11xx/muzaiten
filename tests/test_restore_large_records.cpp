#include "domain/PortableStage.h"
#include "musicdata/TransformRecords.h"
#include "native_test/NativeTest.h"

#include <cstddef>
#include <optional>
#include <string>

using namespace muzaiten::domain;
using namespace muzaiten::musicdata;

// A restore stages every record of a published checkpoint, so it has to accept
// each size that a checkpoint can hold. Frames end at 4 MiB.
class RestoreLargeRecordsTest final {
public:
    NT_SUITE(RestoreLargeRecordsTest)
        NT_DATA_CASE(stagesWhatACheckpointHolds)
    NT_END_SUITE()

    void stagesWhatACheckpointHolds_data()
    {
        nt::addRow("half a MiB", 512 * 1024, true);
        nt::addRow("two MiB", 2 * 1024 * 1024, true);
        nt::addRow("over a frame", 4 * 1024 * 1024, false);
    }

    void stagesWhatACheckpointHolds()
    {
        const auto [size, accepted] = nt::fetch<int, bool>();
        auto record = object();
        setMember(record, "kind", stringValue("org.example.large/1"));
        setMember(record, "class", stringValue("private"));
        setMember(record, "data", stringValue(std::string(static_cast<std::size_t>(size), 'a')));
        const auto raw = encodeRecord(record);
        std::string refusal;
        try {
            const detail::PortableStage stage([&](RecordVisitor &visitor) {
                visitor.begin(Carrier::Mlb);
                visitor.record(Carrier::Mlb, RecordKind::Ext, record, raw);
                visitor.finish({});
            }, 64 * 1024 * 1024);
            detail::Query held(stage.rows(), "SELECT length(body) FROM incoming");
            NT_VERIFY(held.next());
            NT_COMPARE(static_cast<std::size_t>(held.integer(0)), raw.size());
        } catch (const detail::Failure &failure) {
            refusal = failure.error.detail;
        }
        NT_VERIFY2(refusal.empty() == accepted, refusal.empty() ? "The record was accepted" : refusal);
    }
};

NT_MAIN(RestoreLargeRecordsTest)
