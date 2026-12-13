#pragma once

#include "ReaderRules.h"

namespace muzaiten::musicdata {

enum class ReferenceSlot { Required, Alias, Connection, Binding, Recording, Source, Attribution, MarkSource };

inline bool catalogueEntity(std::string_view kind)
{
    return oneOf(kind, "artist|work|release_group|release|recording|track|listing");
}

inline bool historyRecordKind(std::string_view kind)
{
    return catalogueEntity(kind) || oneOf(kind, "connection|file|artwork|mark|history|listen|evidence|link|annotation|ext");
}

template<class Visit>
void releaseTracks(const Value &body, const Visit &visit)
{
    for (const auto &medium : items(member(body, "media")))
        for (const auto &track : items(member(medium, "tracks")))
            visit(track);
}

// Only typed wire positions are references. In particular, an arbitrary ID
// inside a claim, an extension payload or a rating context is opaque.
template<class Visit>
void recordReferences(Carrier carrier, RecordKind kind, const Value &body, const Visit &visit)
{
    using enum RecordKind;
    const auto field = [&](const Value *object, std::string_view key, ReferenceSlot slot = ReferenceSlot::Required) {
        if (const auto *id = get<std::string>(member(object, key)))
            visit(*id, slot);
    };
    const auto list = [&](const Value *object, std::string_view key) {
        for (const auto &entry : items(member(object, key)))
            visit(asText(entry), ReferenceSlot::Required);
    };
    switch (kind) {
    case Release:
        releaseTracks(body, [&](const Value &track) {
            for (const auto &credit : items(member(track, "credits")))
                field(&credit, "artist");
        });
        break;
    case History:
    case Collection:
        field(&body, "connection", ReferenceSlot::Connection);
        break;
    case Listen:
        field(&body, "history");
        field(&body, "recording", ReferenceSlot::Recording);
        for (const auto name : {"file", "listing", "connection"})
            field(member(body, "source"), name, ReferenceSlot::Source);
        if (carrier == Carrier::Mlb)
            field(&body, "occurrence");
        break;
    case Mark:
        field(&body, "subject");
        field(member(body, "span"), "source", ReferenceSlot::MarkSource);
        break;
    case Evidence: {
        field(&body, "subject");
        field(member(body, "attribution"), "ref", ReferenceSlot::Attribution);
        const auto name = textMember(body, "kind");
        const auto *value = member(body, "value");
        if (name == "audio-match/1")
            field(value, "other");
        if (name == "playback/1")
            field(value, "previous");
        if (name == "aggregate-count/1")
            field(value, "recording");
        if (name == "interpretation/1")
            for (const auto &entry : items(member(value, "inputs")))
                field(&entry, "ref");
        if (oneOf(name, "catalogue-metadata/1|private-metadata/1")) {
            const auto *source = member(value, "source");
            for (const auto key : {"file", "listing"}) {
                if (const auto *id = get<std::string>(member(source, key))) {
                    requireRule(prefix(*id) == key, "ID-KIND");
                    visit(*id, ReferenceSlot::Required);
                }
            }
            for (const auto key : {"credits", "contributors"})
                for (const auto &credit : items(member(member(value, "fields"), key)))
                    field(&credit, "artist");
        }
        if (oneOf(name, "catalogue-image/1|private-image/1")) {
            if (const auto *id = get<std::string>(member(member(member(value, "source"), "embedded"), "file"))) {
                requireRule(prefix(*id) == "file", "ID-KIND");
                visit(*id, ReferenceSlot::Required);
            }
        }
        if (carrier == Carrier::Mlb && name == "collection-reading/1")
            list(value, "members");
        break;
    }
    case Link: {
        const auto relation = textMember(body, "relation");
        const auto slot = aliasRelation(relation) ? ReferenceSlot::Alias : ReferenceSlot::Required;
        field(&body, "from", slot);
        if (referenceRelation(relation))
            field(&body, "to", slot);
        break;
    }
    case Annotation:
        field(&body, "subject");
        if (carrier == Carrier::Mlb && textMember(body, "kind") == "membership/1")
            field(member(body, "value"), "reading");
        break;
    case Ext:
        list(&body, "about");
        break;
    case Occurrence:
    case Former:
        field(&body, "recording"); // MZT occurrence recording is a non-markable witness.
        field(&body, "bound_to", ReferenceSlot::Binding);
        field(&body, "connection", ReferenceSlot::Connection);
        break;
    case Member:
        field(&body, "collection");
        field(&body, "subject");
        break;
    default:
        break;
    }
}

}
