#include "scanner/FileRatingMirror.h"

#include "core/ScanReadWitness.h"
#include "native/Crypto.h"
#include "scanner/FileRatingContainer.h"
#include "scanner/TagReader.h"

#include <cerrno>
#include <fcntl.h>
#include <filesystem>
#include <sys/stat.h>
#include <unistd.h>

namespace muzaiten::scanner {
namespace {

using Code = FileRatingMirrorFailure::Code;
using detail::RatingLayoutError;
using detail::RatingContainerHeader;
using detail::RawFdReader;
using detail::Sha256Stream;

auto refuse(Code code, std::optional<FileRatingFields> realized = {})
{
    return std::unexpected(FileRatingMirrorFailure{code, std::move(realized)});
}

auto refuse(RatingLayoutError error)
{
    switch (error) {
    case RatingLayoutError::Unsupported: return refuse(Code::UnsupportedLayout);
    case RatingLayoutError::Malformed: return refuse(Code::MalformedContainer);
    case RatingLayoutError::TooLarge: return refuse(Code::ResourceLimit);
    case RatingLayoutError::Io: return refuse(Code::Io);
    }
    return refuse(Code::Io);
}

bool absolutePath(const std::string &path)
{
    return !path.empty() && path.front() == '/' && path.find('\0') == path.npos;
}

QString extension(const std::string &path)
{
    const std::string name = std::filesystem::path(path).filename().string();
    const std::size_t dot = name.rfind('.');
    if (dot == std::string::npos) {
        return {};
    }
    return QString::fromUtf8(name.data() + dot + 1, static_cast<qsizetype>(name.size() - dot - 1)).toLower();
}

struct OwnedFd {
    int fd = -1;

    OwnedFd() = default;
    explicit OwnedFd(int descriptor) : fd(descriptor) {}
    ~OwnedFd() { closeFd(); }

    OwnedFd(const OwnedFd &) = delete;
    OwnedFd &operator=(const OwnedFd &) = delete;

    void reset(int descriptor = -1)
    {
        closeFd();
        fd = descriptor;
    }

    void closeFd()
    {
        if (fd >= 0) {
            ::close(fd);
            fd = -1;
        }
    }

    bool isOpen() const noexcept { return fd >= 0; }
};

std::optional<ScanReadWitness> openedWitness(int fd)
{
    if (fd < 0) return std::nullopt;
    struct stat info {};
    return ::fstat(fd, &info) == 0 ? scanReadWitness(info) : std::nullopt;
}

bool stillSelected(int fd, const std::string &path, const ScanReadWitness &witness)
{
    return openedWitness(fd) == witness && scanPathWitness(path) == witness;
}

bool openSelected(OwnedFd &file, const std::string &path, const ScanReadWitness &witness)
{
    if (!absolutePath(path) || scanPathWitness(path) != witness) {
        return false;
    }
    file.reset(::open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK));
    return file.isOpen() && stillSelected(file.fd, path, witness);
}

bool writeAllFd(int fd, QByteArrayView bytes)
{
    qsizetype offset = 0;
    while (offset < bytes.size()) {
        const ssize_t n = ::write(fd, bytes.data() + offset,
                                  static_cast<std::size_t>(bytes.size() - offset));
        if (n < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (n == 0) return false;
        offset += static_cast<qsizetype>(n);
    }
    return true;
}

struct StagingFile {
    explicit StagingFile(const std::string &name) : path(name) {}

    const std::string &path;
    OwnedFd file;
    bool keep = false;

    ~StagingFile()
    {
        if (keep || !file.isOpen()) return;
        const auto opened = openedWitness(file.fd);
        const auto named = scanPathWitness(path);
        if (opened && named && opened->device == named->device && opened->inode == named->inode)
            ::unlink(path.c_str());
    }

    bool create()
    {
        const int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
        if (fd < 0) return false;
        file.reset(fd);
        return true;
    }
};

QByteArray sha256OneShot(QByteArrayView data)
{
    const auto digest = muzaiten::native::sha256Bytes(
        std::span<const uint8_t>(reinterpret_cast<const uint8_t *>(data.data()),
                                 static_cast<std::size_t>(data.size())));
    return QByteArray(reinterpret_cast<const char *>(digest.data()), static_cast<qsizetype>(digest.size()));
}

std::expected<RatingFileBytes, RatingLayoutError> hashFile(RawFdReader &file, const RatingContainerHeader &header,
    int outputFd = -1)
{
    Sha256Stream whole, tail;
    whole.addData(header.original);
    if (outputFd >= 0 && !writeAllFd(outputFd, header.replacement))
        return std::unexpected(RatingLayoutError::Io);
    const auto streamed = detail::streamRatingTail(file, header, whole, tail, outputFd);
    if (!streamed) return std::unexpected(streamed.error());
    return RatingFileBytes{whole.result(), sha256OneShot(header.preserved), tail.result()};
}

}

std::expected<FileRatingFields, FileRatingMirrorFailure> projectFileRating(const FileRatingFields &before,
    const FileRatingEdit &edit)
{
    if (std::holds_alternative<ClearFileRating>(edit)) return FileRatingFields{};
    if (const auto *restore = std::get_if<RestoreFileRating>(&edit)) {
        const auto observed = observeRatingFields(restore->fields);
        if (observed.state != FileRatingObservation::State::Exact && observed.state != FileRatingObservation::State::Missing)
            return refuse(Code::RatingMismatch);
        return restore->fields;
    }
    const auto value = std::get<SetFileRating>(edit).value;
    if (value < 0 || value > 100) return refuse(Code::InvalidEdit);
    if (before.rating && before.rating->size() == 1 && (!before.fmps || before.fmps->size() == 1)
        && observeRatingFields(before).value == value)
        return before;

    FileRatingFields fields{std::vector<std::string>{std::to_string(value)}, {}};
    if (before.fmps) {
        const std::string frac = std::to_string(100 + value % 100).substr(1, 2);
        fields.fmps = std::vector<std::string>{std::to_string(value / 100) + "." + frac};
    }
    return fields;
}

std::expected<RatingMirrorSource, FileRatingMirrorFailure> captureRatingMirrorSource(const std::string &nativePath,
    const ScanReadWitness &witness, const MetadataBlob::FullMetadata &capture)
{
    OwnedFd selected;
    if (!openSelected(selected, nativePath, witness)) return refuse(Code::StaleSource);
    RawFdReader reader(selected.fd);
    const auto header = detail::readRatingContainer(reader, extension(nativePath), true);
    if (!header) return refuse(header.error());

    if (!capture.rawRatingFields) return refuse(Code::UnsupportedLayout, header->fields);
    Track track;
    MetadataBlob::FullMetadata checked;
    if (TagReader().readObserved(nativePath, witness.signature, track, checked) != witness
        || checked != capture || observeFileRating(capture).fields != header->fields)
        return refuse(Code::StaleSource, header->fields);

    auto hashes = hashFile(reader, *header);
    if (!hashes) return refuse(hashes.error());
    if (!stillSelected(selected.fd, nativePath, witness)) return refuse(Code::StaleSource);
    return RatingMirrorSource({nativePath, witness, header->fields, std::move(*hashes)});
}

std::expected<VerifiedRatingFile, FileRatingMirrorFailure> verifyRatingMirrorOutput(const RatingMirrorSource &source,
    const FileRatingEdit &edit, const std::string &outputPath, const ScanReadWitness &outputWitness)
{
    const auto &before = source.file();
    const auto intended = projectFileRating(before.fields, edit);
    if (!intended) return std::unexpected(intended.error());
    const auto suffix = extension(outputPath);
    OwnedFd output;
    if (suffix != extension(before.nativePath) || !openSelected(output, outputPath, outputWitness))
        return refuse(Code::WrongOutput);
    RawFdReader reader(output.fd);
    const auto header = detail::readRatingContainer(reader, suffix, true);
    if (!header) return refuse(header.error());
    if (header->fields != *intended) return refuse(Code::RatingMismatch, header->fields);

    Track track;
    MetadataBlob::FullMetadata observed;
    if (TagReader().readObserved(outputPath, outputWitness.signature, track, observed) != outputWitness)
        return refuse(Code::WrongOutput, header->fields);
    if (!observed.rawRatingFields || observeFileRating(observed).fields != *intended)
        return refuse(Code::RatingMismatch, header->fields);

    auto hashes = hashFile(reader, *header);
    if (!hashes) return refuse(hashes.error());
    if (!stillSelected(output.fd, outputPath, outputWitness)) return refuse(Code::WrongOutput);
    if (hashes->nonRatingHeader != before.bytes.nonRatingHeader || hashes->tail != before.bytes.tail)
        return refuse(Code::PreservationMismatch, header->fields);
    return VerifiedRatingFile{outputPath, outputWitness, header->fields, std::move(*hashes)};
}

std::expected<PreparedRatingMirror, FileRatingMirrorFailure> prepareRatingMirror(const RatingMirrorSource &source,
    const FileRatingEdit &edit, const std::string &stagePath)
{
    const auto &before = source.file();
    const auto intended = projectFileRating(before.fields, edit);
    if (!intended) return std::unexpected(intended.error());
    OwnedFd selected;
    if (!openSelected(selected, before.nativePath, before.witness)) return refuse(Code::StaleSource);
    if (*intended == before.fields)
        return PreparedRatingMirror{PreparedRatingMirror::Status::AlreadyMatching, before, *intended};

    const auto suffix = extension(before.nativePath);
    if (!absolutePath(stagePath) || extension(stagePath) != suffix) return refuse(Code::StageUnavailable);
    RawFdReader reader(selected.fd);
    const auto header = detail::readRatingContainer(reader, suffix, true, &*intended);
    if (!header) return refuse(header.error());
    if (header->fields != before.fields) return refuse(Code::StaleSource, header->fields);

    StagingFile stage(stagePath);
    if (!stage.create()) return refuse(Code::StageUnavailable);
    const auto hashes = hashFile(reader, *header, stage.file.fd);
    if (!hashes) return refuse(hashes.error());
    if (hashes->whole != before.bytes.whole || !stillSelected(selected.fd, before.nativePath, before.witness))
        return refuse(Code::StaleSource);

    const auto witness = openedWitness(stage.file.fd);
    if (!witness) return refuse(Code::WrongOutput);
    auto verified = verifyRatingMirrorOutput(source, edit, stagePath, *witness);
    if (!verified) return std::unexpected(verified.error());
    if (!stillSelected(selected.fd, before.nativePath, before.witness)) return refuse(Code::StaleSource);
    stage.keep = true;
    return PreparedRatingMirror{PreparedRatingMirror::Status::VerifiedStage, std::move(*verified), *intended};
}

}
