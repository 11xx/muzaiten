#pragma once

#include "AdapterDatabase.h"
#include "SharingProjection.h"

namespace muzaiten::musicdata {

enum class HoldingRole : sqlite3_int64 {
    OwnedHistory, ListenIn, AnnotationOf, ListenerAlias, SelectedDependent, ContextDependent,
    AudioObservation, ExtensionAbout, LinkRevision, PrivateOrigin
};

class HoldingIndex {
public:
    explicit HoldingIndex(AdapterDatabase &db);
    void update(RecordKind kind, ByteView raw, TransformContext &context);

private:
    AdapterQuery remove, insert;
};

void createHoldingIndex(AdapterDatabase &db);
// The caller holds a write transaction.
void upgradeHoldingIndex(AdapterDatabase &db, TransformContext &context);
void ensureHoldingIndex(AdapterDatabase &db, TransformContext &context);
ExportNames knownPrivateOrigins(AdapterDatabase &db, Carrier carrier, const TransformRecords &records,
    TransformContext &context);

}
