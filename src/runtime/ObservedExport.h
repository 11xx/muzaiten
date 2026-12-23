#pragma once

#include "musicdata/DocumentReader.h"
#include "musicdata/TransformIO.h"
#include "native/Crypto.h"
#include "native/Json.h"
#include "native/Utf8.h"

#include <filesystem>
#include <string>
#include <string_view>

namespace ObservedExport {
inline bool publish(const muzaiten::native::Json &result, const std::string &file)
{
    namespace md = muzaiten::musicdata;
    if (file.empty() || file.front() != '/' || file.find('\0') != std::string::npos || file.size() > 4096
        || file.size() < 4 || !muzaiten::native::equalsIgnoreCaseAscii(std::string_view(file).substr(file.size() - 4), ".mzt"))
        return false;
    const std::filesystem::path filePath(file);
    std::string normalized = filePath.lexically_normal().string();
    while (normalized.size() > 1 && normalized.back() == '/') normalized.pop_back();
    if (normalized != file) return false;
    const std::filesystem::path parent = filePath.parent_path();
    std::error_code ec;
    const std::filesystem::path canonicalParent = std::filesystem::canonical(parent, ec);
    if (ec || canonicalParent != parent) return false;
    try {
        const auto bytes = muzaiten::native::fromBase64(muzaiten::native::getString(result, "mzt_base64"), true);
        if (!bytes || bytes->empty()) return false;
        md::TransformContext context({});
        md::OutputStage stage(file.c_str(), context);
        stage.output().write(reinterpret_cast<const char *>(bytes->data()), static_cast<std::streamsize>(bytes->size()));
        if (md::readDocument(stage.rewind()).carrier != md::Carrier::Mzt) return false;
        stage.publish();
        return true;
    } catch (const md::CodecError &) {
        return false;
    } catch (const std::system_error &) {
        return false;
    }
}
} // namespace ObservedExport
