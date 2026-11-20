#pragma once

#include "AdapterDatabase.h"
#include "TransformRecords.h"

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
void ensureHoldingIndex(AdapterDatabase &db, TransformContext &context);

}
