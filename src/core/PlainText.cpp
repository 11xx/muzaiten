#include "core/PlainText.h"

#include "native/Utf8.h"

std::string PlainText::normalize(std::string_view text)
{
    std::string out;
    out.reserve(text.size());
    std::size_t offset = 0;
    char32_t cp = 0;
    while (offset < text.size()) {
        const std::size_t step = muzaiten::native::decodeUtf8(text, offset, cp);
        if (cp == 0x00A0u) {
            out.push_back(' ');
        } else if (cp == 0x2028u || cp == 0x2029u) {
            out.push_back('\n');
        } else {
            out.append(text.data() + offset, step);
        }
        offset += step;
    }
    return out;
}
