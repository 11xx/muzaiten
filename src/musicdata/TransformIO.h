#pragma once

#include "DocumentReadInternal.h"
#include "DocumentTransform.h"
#include "ReaderRules.h"

#include <array>
#include <cstdio>
#include <fstream>

namespace muzaiten::musicdata {

struct TransformContext {
    explicit TransformContext(const TransformOptions &settings);

    void checkpoint() const;
    TransformReport result();

    TransformOptions options;
    TransformReport report;
    RetainedBudget memory;
};

class CountedInput final : public std::streambuf {
public:
    CountedInput(std::streambuf &source, std::uint64_t &bytes, std::uint64_t limit,
        const std::function<bool()> &cancelled);
    void restrictTo(std::uint64_t maximum);
private:
    int_type underflow() override;

    std::streambuf &source;
    std::uint64_t &count;
    std::uint64_t limit;
    bool first = true;
    const std::function<bool()> &cancelled;
    std::array<char, 16384> buffer;
};

class TransformInput {
public:
    explicit TransformInput(TransformContext &owner) : context(owner) {}
    std::istream &open(const std::filesystem::path &path);
    void restrictTo(std::uint64_t maximum) { buffer->restrictTo(maximum); }
    DocumentRead read(const std::filesystem::path &path, std::span<const std::filesystem::path> bases,
        RecordVisitor *observer, bool bundle = false);
private:
    TransformContext &context;
    std::ifstream file;
    std::optional<CountedInput> buffer;
    std::istream stream{nullptr};
};

class OutputStage final : private std::streambuf {
public:
    struct DescriptorIdentity {
        std::uint64_t device = 0;
        std::uint64_t inode = 0;
        std::uint64_t size = 0;
        std::uint64_t owner = 0;
        std::uint64_t mode = 0;

        bool operator==(const DescriptorIdentity &) const = default;
    };

    OutputStage(const std::filesystem::path &destination, TransformContext &context);
    ~OutputStage() override;
    std::ostream &output() { return stream; }
    std::istream &rewind();
    DescriptorIdentity descriptorIdentity() const;
    void publish(std::ostream *destinationStream = nullptr);

private:
    std::streamsize xsputn(const char *data, std::streamsize size) override;
    int_type overflow(int_type ch) override;
    int_type underflow() override;
    void seal();

    TransformContext &context;
    std::filesystem::path destination, temporary;
    std::FILE *file = nullptr;
    std::ostream stream{this};
    std::istream staged{this};
    bool sealed = false;
    // Owner and permissions that the filesystem gave the stage.
    std::uint64_t createdOwner = 0;
    std::uint64_t createdMode = 0;
    std::uint64_t ownStagedBytes = 0;
    std::array<char, 16384> buffer;
};

}
