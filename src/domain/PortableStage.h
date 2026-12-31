#pragma once

#include "domain/CoreSql.h"
#include "domain/PortableCommands.h"
#include "musicdata/PortableInput.h"

namespace muzaiten::domain {

namespace detail {

using PortableStop = std::function<bool()>;

class PortableStage final : private musicdata::RecordVisitor {
public:
    explicit PortableStage(const ImportPortable &command, const PortableStop &stop);

    using VerifiedRead = std::function<void(musicdata::RecordVisitor &)>;
    PortableStage(const VerifiedRead &read, std::uint64_t scratchBytes,
        const std::filesystem::path &scratchFile = {});

    const Database &rows() const { return staging; }
    musicdata::Carrier carrier() const { return format; }
    const musicdata::Digest &digest() const { return tip; }
    // Reports staged records as they enter the destination pair.
    std::function<void(std::uint64_t done, std::uint64_t total)> onAdmitted;

private:
    void begin(musicdata::Carrier carrier) override;
    void record(musicdata::Carrier carrier, musicdata::RecordKind kind,
        const musicdata::Value &body, musicdata::ByteView raw) override;
    void finish(const musicdata::Digest &digest) override;
    void historyMeaning(std::string_view id, const musicdata::Digest &meaning) override;
    void charge(std::size_t bytes);
    void flush();

    const bool ownCheckpoint = false;
    Database staging{{}, true};
    std::optional<Transaction> batch;
    musicdata::Carrier format = musicdata::Carrier::Mzt;
    musicdata::Digest tip{};
    RowId segment = 0, position = 0, section = 0;
    std::size_t count = 0, bytes = 0;
};

}
}
