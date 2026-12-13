#pragma once

#include "DocumentStructure.h"

namespace muzaiten::musicdata {

enum class RecordKind {
    Header, Artist, Work, ReleaseGroup, Release, Recording, Listing, Connection, File,
    Artwork, Mark, Collection, Member, History, Listen, Evidence, Link, Annotation, Ext,
    Section, Occurrence, Former, Version, Revision, Trace, Baseline, Proposal, Binding,
    Trailer, Count
};

[[nodiscard]] std::string_view recordName(RecordKind kind);
[[nodiscard]] RecordKind recordKind(std::string_view name);
[[nodiscard]] const Value *member(const Value &value, std::string_view key);
[[nodiscard]] std::string_view asText(const Value &value);
[[nodiscard]] std::string_view textMember(const Value &body, std::string_view key);
[[nodiscard]] bool isWithheld(const Value &value);
[[nodiscard]] bool isKindName(std::string_view text);
[[nodiscard]] bool isOwnedToken(std::string_view text);
[[nodiscard]] bool isReorderSort(const Value &value);
enum class MemberDisposition { Required, Optional, Withhold };
MemberDisposition memberDisposition(RecordKind kind, Carrier carrier, std::string_view path);
void checkRecordShape(RecordKind kind, const Value &body, Carrier carrier, ValueProfile profile);
std::string_view registeredValueClass(RecordKind kind, std::string_view name, ValueProfile profile);

}
