#include "scanner/TagRatingWriter.h"
#include "core/MediaRef.h"

#include "scanner/TagRating.h"
#include "scanner/TagReader.h"

#include <taglib/fileref.h>

TagRatingWriteResult TagRatingWriter::writeRating(const QString &path, int rating0To100) const
{
    TagRatingWriteResult result;
    if (isExtensionMedia(path)) {
        result.error = QStringLiteral("Extension media has no writable local tags");
        return result;
    }
    const int normalized = Rating::normalized0To100(rating0To100);
    if (!Rating::isValidStoredValue(normalized) || normalized < 0) {
        result.error = QStringLiteral("Invalid rating");
        return result;
    }

    TagLib::FileRef file(path.toUtf8().constData(), false);
    if (file.isNull() || file.file() == nullptr) {
        result.error = QStringLiteral("TagLib could not open file");
        return result;
    }

    TagLib::PropertyMap properties = file.file()->properties();
    setMusicBeeRating(properties, normalized);
    file.file()->setProperties(properties);
    if (!file.file()->save()) {
        result.error = QStringLiteral("TagLib could not save file");
        return result;
    }

    const Track reread = TagReader().read(path);
    if (reread.rating0To100 != normalized) {
        result.error = QStringLiteral("Written rating was not present after re-read");
        return result;
    }

    result.ok = true;
    return result;
}
