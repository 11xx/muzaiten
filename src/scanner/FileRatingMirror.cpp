#include "scanner/FileRatingMirror.h"

#include "core/ScanReadWitness.h"
#include "scanner/FileRatingContainer.h"
#include "scanner/TagReader.h"

#include <QCryptographicHash>
#include <QFile>
#include <QFileInfo>

#include <fcntl.h>
#include <unistd.h>

namespace muzaiten::scanner {
namespace {

using Code = FileRatingMirrorFailure::Code;
using detail::RatingLayoutError;
using detail::RatingContainerHeader;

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
    return QFileInfo(QString::fromStdString(path)).suffix().toLower();
}

bool adopt(QFile &file, int fd, QIODevice::OpenMode mode)
{
    if (fd < 0) return false;
    if (file.open(fd, mode, QFileDevice::AutoCloseHandle)) return true;
    close(fd);
    return false;
}

std::optional<ScanReadWitness> openedWitness(const QFile &file)
{
    struct stat info {};
    return fstat(file.handle(), &info) == 0 ? scanReadWitness(info) : std::nullopt;
}

bool stillSelected(const QFile &file, const std::string &path, const ScanReadWitness &witness)
{
    return openedWitness(file) == witness && scanPathWitness(path) == witness;
}

bool openSelected(QFile &file, const std::string &path, const ScanReadWitness &witness)
{
    return absolutePath(path) && scanPathWitness(path) == witness
        && adopt(file, open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK), QIODevice::ReadOnly)
        && stillSelected(file, path, witness);
}

struct StagingFile {
    explicit StagingFile(const std::string &name) : path(name) {}

    const std::string &path;
    QFile file;
    bool keep = false;

    ~StagingFile()
    {
        if (keep || !file.isOpen()) return;
        const auto opened = openedWitness(file);
        const auto named = scanPathWitness(path);
        if (opened && named && opened->device == named->device && opened->inode == named->inode)
            unlink(path.c_str());
    }

    bool create()
    {
        const int fd = open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
        if (fd < 0) return false;
        if (adopt(file, fd, QIODevice::WriteOnly | QIODevice::Unbuffered)) return true;
        unlink(path.c_str());
        return false;
    }
};

std::expected<RatingFileBytes, RatingLayoutError> hashFile(QFile &file, const RatingContainerHeader &header,
    QFile *output = nullptr)
{
    QCryptographicHash whole(QCryptographicHash::Sha256), tail(QCryptographicHash::Sha256);
    whole.addData(header.original);
    if (output && output->write(header.replacement) != header.replacement.size())
        return std::unexpected(RatingLayoutError::Io);
    const auto streamed = detail::streamRatingTail(file, header, whole, tail, output);
    if (!streamed) return std::unexpected(streamed.error());
    return RatingFileBytes{whole.result(), QCryptographicHash::hash(header.preserved, QCryptographicHash::Sha256), tail.result()};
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

    FileRatingFields fields{QStringList{QString::number(value)}, {}};
    if (before.fmps) {
        const auto fraction = QString::number(100 + value % 100).last(2);
        fields.fmps = QStringList{QString::number(value / 100) + u'.' + fraction};
    }
    return fields;
}

std::expected<RatingMirrorSource, FileRatingMirrorFailure> captureRatingMirrorSource(const std::string &nativePath,
    const ScanReadWitness &witness, const MetadataBlob::FullMetadata &capture)
{
    QFile selected;
    if (!openSelected(selected, nativePath, witness)) return refuse(Code::StaleSource);
    const auto header = detail::readRatingContainer(selected, extension(nativePath), true);
    if (!header) return refuse(header.error());

    if (!capture.rawRatingFields) return refuse(Code::UnsupportedLayout, header->fields);
    Track track;
    MetadataBlob::FullMetadata checked;
    if (TagReader().readObserved(nativePath, witness.signature, track, checked) != witness
        || checked != capture || observeFileRating(capture).fields != header->fields)
        return refuse(Code::StaleSource, header->fields);

    auto hashes = hashFile(selected, *header);
    if (!hashes) return refuse(hashes.error());
    if (!stillSelected(selected, nativePath, witness)) return refuse(Code::StaleSource);
    return RatingMirrorSource({nativePath, witness, header->fields, std::move(*hashes)});
}

std::expected<VerifiedRatingFile, FileRatingMirrorFailure> verifyRatingMirrorOutput(const RatingMirrorSource &source,
    const FileRatingEdit &edit, const std::string &outputPath, const ScanReadWitness &outputWitness)
{
    const auto &before = source.file();
    const auto intended = projectFileRating(before.fields, edit);
    if (!intended) return std::unexpected(intended.error());
    const auto suffix = extension(outputPath);
    QFile output;
    if (suffix != extension(before.nativePath) || !openSelected(output, outputPath, outputWitness))
        return refuse(Code::WrongOutput);
    const auto header = detail::readRatingContainer(output, suffix, true);
    if (!header) return refuse(header.error());
    if (header->fields != *intended) return refuse(Code::RatingMismatch, header->fields);

    Track track;
    MetadataBlob::FullMetadata observed;
    if (TagReader().readObserved(outputPath, outputWitness.signature, track, observed) != outputWitness)
        return refuse(Code::WrongOutput, header->fields);
    if (!observed.rawRatingFields || observeFileRating(observed).fields != *intended)
        return refuse(Code::RatingMismatch, header->fields);

    auto hashes = hashFile(output, *header);
    if (!hashes) return refuse(hashes.error());
    if (!stillSelected(output, outputPath, outputWitness)) return refuse(Code::WrongOutput);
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
    QFile selected;
    if (!openSelected(selected, before.nativePath, before.witness)) return refuse(Code::StaleSource);
    if (*intended == before.fields)
        return PreparedRatingMirror{PreparedRatingMirror::Status::AlreadyMatching, before, *intended};

    const auto suffix = extension(before.nativePath);
    if (!absolutePath(stagePath) || extension(stagePath) != suffix) return refuse(Code::StageUnavailable);
    const auto header = detail::readRatingContainer(selected, suffix, true, &*intended);
    if (!header) return refuse(header.error());
    if (header->fields != before.fields) return refuse(Code::StaleSource, header->fields);

    StagingFile stage(stagePath);
    if (!stage.create()) return refuse(Code::StageUnavailable);
    const auto hashes = hashFile(selected, *header, &stage.file);
    if (!hashes || !stage.file.flush()) return hashes ? refuse(Code::Io) : refuse(hashes.error());
    if (hashes->whole != before.bytes.whole || !stillSelected(selected, before.nativePath, before.witness))
        return refuse(Code::StaleSource);

    const auto witness = openedWitness(stage.file);
    if (!witness) return refuse(Code::WrongOutput);
    auto verified = verifyRatingMirrorOutput(source, edit, stagePath, *witness);
    if (!verified) return std::unexpected(verified.error());
    if (!stillSelected(selected, before.nativePath, before.witness)) return refuse(Code::StaleSource);
    stage.keep = true;
    return PreparedRatingMirror{PreparedRatingMirror::Status::VerifiedStage, std::move(*verified), *intended};
}

}
