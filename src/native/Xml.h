#pragma once

#include <cctype>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace muzaiten::native {

// Minimal pull-based XML 1.0 reader for UTF-8 documents (Last.fm API responses,
// XSPF playlists). Validates element nesting, decodes standard and numeric XML
// entities, handles CDATA, comments, processing instructions, and self-closing
// elements.
class XmlReader {
public:
    enum class Token {
        None,
        StartElement,
        EndElement,
        Characters,
        EndDocument,
        Invalid,
    };

    struct Attribute {
        std::string name;
        std::string value;
    };

    explicit XmlReader(std::string_view input)
        : input_(input)
    {
        if (input_.size() >= 3
            && static_cast<unsigned char>(input_[0]) == 0xEFu
            && static_cast<unsigned char>(input_[1]) == 0xBBu
            && static_cast<unsigned char>(input_[2]) == 0xBFu) {
            pos_ = 3;
        }
    }

    [[nodiscard]] bool atEnd() const noexcept
    {
        return token_ == Token::EndDocument || token_ == Token::Invalid;
    }

    [[nodiscard]] bool hasError() const noexcept { return !error_.empty(); }
    [[nodiscard]] const std::string &errorString() const noexcept { return error_; }
    [[nodiscard]] Token tokenType() const noexcept { return token_; }
    [[nodiscard]] bool isStartElement() const noexcept { return token_ == Token::StartElement; }
    [[nodiscard]] bool isEndElement() const noexcept { return token_ == Token::EndElement; }

    [[nodiscard]] std::string_view name() const noexcept
    {
        const size_t colon = currentName_.rfind(':');
        if (colon != std::string::npos) {
            return std::string_view(currentName_).substr(colon + 1);
        }
        return currentName_;
    }

    [[nodiscard]] std::string_view text() const noexcept { return currentText_; }

    [[nodiscard]] const std::vector<Attribute> &attributes() const noexcept { return attributes_; }

    [[nodiscard]] std::optional<std::string_view> attribute(std::string_view attrName) const noexcept
    {
        for (const auto &attr : attributes_) {
            const size_t colon = attr.name.rfind(':');
            const std::string_view local = (colon != std::string::npos)
                ? std::string_view(attr.name).substr(colon + 1)
                : std::string_view(attr.name);
            if (local == attrName || attr.name == attrName) {
                return attr.value;
            }
        }
        return std::nullopt;
    }

    Token readNext()
    {
        if (token_ == Token::Invalid || token_ == Token::EndDocument) {
            return token_;
        }

        if (pendingSelfClose_) {
            pendingSelfClose_ = false;
            currentText_.clear();
            attributes_.clear();
            if (!stack_.empty()) {
                currentName_ = std::move(stack_.back());
                stack_.pop_back();
            }
            token_ = Token::EndElement;
            return token_;
        }

        currentText_.clear();
        attributes_.clear();

        while (pos_ < input_.size()) {
            if (input_[pos_] != '<') {
                const size_t nextLt = input_.find('<', pos_);
                const std::string_view raw = (nextLt == std::string_view::npos)
                    ? input_.substr(pos_)
                    : input_.substr(pos_, nextLt - pos_);
                pos_ = (nextLt == std::string_view::npos) ? input_.size() : nextLt;
                if (!decodeEntities(raw, currentText_)) {
                    return fail("Invalid entity reference");
                }
                if (stack_.empty()) {
                    bool onlySpace = true;
                    for (const char ch : currentText_) {
                        if (!isXmlSpace(ch)) {
                            onlySpace = false;
                            break;
                        }
                    }
                    if (!onlySpace) {
                        return fail("Unexpected text outside root element");
                    }
                    currentText_.clear();
                    continue;
                }
                token_ = Token::Characters;
                return token_;
            }

            if (input_.substr(pos_).starts_with("<!--")) {
                const size_t end = input_.find("-->", pos_ + 4);
                if (end == std::string_view::npos) {
                    return fail("Unterminated XML comment");
                }
                pos_ = end + 3;
                continue;
            }

            if (input_.substr(pos_).starts_with("<?")) {
                const size_t end = input_.find("?>", pos_ + 2);
                if (end == std::string_view::npos) {
                    return fail("Unterminated processing instruction");
                }
                pos_ = end + 2;
                continue;
            }

            if (input_.substr(pos_).starts_with("<![CDATA[")) {
                const size_t end = input_.find("]]>", pos_ + 9);
                if (end == std::string_view::npos) {
                    return fail("Unterminated CDATA section");
                }
                currentText_.assign(input_.substr(pos_ + 9, end - (pos_ + 9)));
                pos_ = end + 3;
                token_ = Token::Characters;
                return token_;
            }

            if (input_.substr(pos_).starts_with("<!")) {
                if (!skipDeclaration()) {
                    return fail("Unterminated XML declaration");
                }
                continue;
            }

            if (input_.substr(pos_).starts_with("</")) {
                return readEndTag();
            }

            return readStartTag();
        }

        if (!stack_.empty()) {
            return fail("Unexpected end of document with unclosed element");
        }
        if (!seenRoot_) {
            return fail("Empty XML document");
        }
        token_ = Token::EndDocument;
        return token_;
    }

    // Consumes tokens until the matching EndElement of the current StartElement
    // and returns concatenated direct text/CDATA content.
    std::string readElementText(bool skipChildElements = true)
    {
        if (token_ != Token::StartElement) {
            return {};
        }
        std::string result;
        int depth = 0;
        while (!atEnd()) {
            const Token tok = readNext();
            if (tok == Token::Characters) {
                if (depth == 0) {
                    result += currentText_;
                }
            } else if (tok == Token::StartElement) {
                if (!skipChildElements) {
                    fail("Unexpected child element");
                    return {};
                }
                ++depth;
            } else if (tok == Token::EndElement) {
                if (depth == 0) {
                    return result;
                }
                --depth;
            } else if (tok == Token::Invalid || tok == Token::EndDocument) {
                return {};
            }
        }
        return result;
    }

private:
    static bool isXmlSpace(char ch) noexcept
    {
        return ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n';
    }

    static bool isNameChar(char ch) noexcept
    {
        const unsigned char u = static_cast<unsigned char>(ch);
        if (u >= 0x80u) {
            return true;
        }
        return std::isalnum(u) != 0 || ch == '_' || ch == '-' || ch == '.' || ch == ':';
    }

    void skipSpace() noexcept
    {
        while (pos_ < input_.size() && isXmlSpace(input_[pos_])) {
            ++pos_;
        }
    }

    Token fail(std::string msg)
    {
        error_ = std::move(msg);
        token_ = Token::Invalid;
        return token_;
    }

    bool skipDeclaration() noexcept
    {
        pos_ += 2;
        int bracketDepth = 0;
        char quote = 0;
        while (pos_ < input_.size()) {
            const char ch = input_[pos_++];
            if (quote != 0) {
                if (ch == quote) {
                    quote = 0;
                }
                continue;
            }
            if (ch == '"' || ch == '\'') {
                quote = ch;
            } else if (ch == '[') {
                ++bracketDepth;
            } else if (ch == ']' && bracketDepth > 0) {
                --bracketDepth;
            } else if (ch == '>' && bracketDepth == 0) {
                return true;
            }
        }
        return false;
    }

    std::string_view readName() noexcept
    {
        const size_t start = pos_;
        while (pos_ < input_.size() && isNameChar(input_[pos_])) {
            ++pos_;
        }
        return input_.substr(start, pos_ - start);
    }

    Token readStartTag()
    {
        ++pos_; // skip '<'
        const std::string_view tagName = readName();
        if (tagName.empty()) {
            return fail("Expected element name");
        }
        currentName_.assign(tagName);
        attributes_.clear();

        for (;;) {
            skipSpace();
            if (pos_ >= input_.size()) {
                return fail("Unterminated start tag");
            }
            if (input_[pos_] == '>') {
                ++pos_;
                stack_.push_back(currentName_);
                seenRoot_ = true;
                token_ = Token::StartElement;
                return token_;
            }
            if (input_[pos_] == '/' && pos_ + 1 < input_.size() && input_[pos_ + 1] == '>') {
                pos_ += 2;
                stack_.push_back(currentName_);
                pendingSelfClose_ = true;
                seenRoot_ = true;
                token_ = Token::StartElement;
                return token_;
            }

            const std::string_view attrName = readName();
            if (attrName.empty()) {
                return fail("Expected attribute name");
            }
            skipSpace();
            if (pos_ >= input_.size() || input_[pos_] != '=') {
                return fail("Expected '=' after attribute name");
            }
            ++pos_;
            skipSpace();
            if (pos_ >= input_.size() || (input_[pos_] != '"' && input_[pos_] != '\'')) {
                return fail("Expected quoted attribute value");
            }
            const char quote = input_[pos_++];
            const size_t valStart = pos_;
            const size_t valEnd = input_.find(quote, valStart);
            if (valEnd == std::string_view::npos) {
                return fail("Unterminated attribute value");
            }
            const std::string_view rawVal = input_.substr(valStart, valEnd - valStart);
            pos_ = valEnd + 1;

            std::string decoded;
            if (!decodeEntities(rawVal, decoded)) {
                return fail("Invalid entity in attribute value");
            }
            attributes_.push_back(Attribute{std::string(attrName), std::move(decoded)});
        }
    }

    Token readEndTag()
    {
        pos_ += 2; // skip "</"
        const std::string_view tagName = readName();
        skipSpace();
        if (tagName.empty() || pos_ >= input_.size() || input_[pos_] != '>') {
            return fail("Malformed end tag");
        }
        ++pos_;
        if (stack_.empty() || stack_.back() != tagName) {
            return fail("Mismatched closing tag");
        }
        currentName_ = std::move(stack_.back());
        stack_.pop_back();
        token_ = Token::EndElement;
        return token_;
    }

    static void appendUtf8CodePoint(std::string &out, uint32_t cp)
    {
        if (cp <= 0x7Fu) {
            out.push_back(static_cast<char>(cp));
        } else if (cp <= 0x7FFu) {
            out.push_back(static_cast<char>(0xC0u | (cp >> 6u)));
            out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
        } else if (cp <= 0xFFFFu) {
            out.push_back(static_cast<char>(0xE0u | (cp >> 12u)));
            out.push_back(static_cast<char>(0x80u | ((cp >> 6u) & 0x3Fu)));
            out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
        } else if (cp <= 0x10FFFFu) {
            out.push_back(static_cast<char>(0xF0u | (cp >> 18u)));
            out.push_back(static_cast<char>(0x80u | ((cp >> 12u) & 0x3Fu)));
            out.push_back(static_cast<char>(0x80u | ((cp >> 6u) & 0x3Fu)));
            out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
        }
    }

    static bool decodeEntities(std::string_view raw, std::string &out)
    {
        size_t i = 0;
        while (i < raw.size()) {
            const size_t amp = raw.find('&', i);
            if (amp == std::string_view::npos) {
                out.append(raw.substr(i));
                return true;
            }
            out.append(raw.substr(i, amp - i));
            const size_t semi = raw.find(';', amp + 1);
            if (semi == std::string_view::npos) {
                return false;
            }
            const std::string_view ent = raw.substr(amp + 1, semi - (amp + 1));
            if (ent == "amp") {
                out.push_back('&');
            } else if (ent == "lt") {
                out.push_back('<');
            } else if (ent == "gt") {
                out.push_back('>');
            } else if (ent == "quot") {
                out.push_back('"');
            } else if (ent == "apos") {
                out.push_back('\'');
            } else if (ent.size() >= 2 && ent[0] == '#') {
                uint32_t cp = 0;
                bool hex = false;
                size_t start = 1;
                if (ent[1] == 'x' || ent[1] == 'X') {
                    hex = true;
                    start = 2;
                }
                if (start >= ent.size()) {
                    return false;
                }
                for (size_t k = start; k < ent.size(); ++k) {
                    const char ch = ent[k];
                    uint32_t digit = 0;
                    if (ch >= '0' && ch <= '9') {
                        digit = static_cast<uint32_t>(ch - '0');
                    } else if (hex && ch >= 'a' && ch <= 'f') {
                        digit = static_cast<uint32_t>(10 + ch - 'a');
                    } else if (hex && ch >= 'A' && ch <= 'F') {
                        digit = static_cast<uint32_t>(10 + ch - 'A');
                    } else {
                        return false;
                    }
                    cp = cp * (hex ? 16u : 10u) + digit;
                    if (cp > 0x10FFFFu) {
                        return false;
                    }
                }
                if (cp == 0 || (cp >= 0xD800u && cp <= 0xDFFFu)) {
                    return false;
                }
                appendUtf8CodePoint(out, cp);
            } else {
                return false;
            }
            i = semi + 1;
        }
        return true;
    }

    std::string_view input_;
    size_t pos_ = 0;
    Token token_ = Token::None;
    std::string currentName_;
    std::string currentText_;
    std::vector<Attribute> attributes_;
    std::vector<std::string> stack_;
    bool pendingSelfClose_ = false;
    bool seenRoot_ = false;
    std::string error_;
};

} // namespace muzaiten::native
