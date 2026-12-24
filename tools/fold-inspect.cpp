#include "search/fold/Fold.h"

#include <cstdint>
#include <cstdio>
#include <iostream>
#include <string>
#include <string_view>

namespace {

void writeJsonString(std::ostream &out, std::string_view text)
{
    out.put('"');
    for (const char ch : text) {
        const unsigned char byte = static_cast<unsigned char>(ch);
        switch (byte) {
        case '\\': out << "\\\\"; break;
        case '"': out << "\\\""; break;
        case '\b': out << "\\b"; break;
        case '\f': out << "\\f"; break;
        case '\n': out << "\\n"; break;
        case '\r': out << "\\r"; break;
        case '\t': out << "\\t"; break;
        default:
            if (byte < 0x20) {
                char buf[8];
                std::snprintf(buf, sizeof(buf), "\\u%04x", static_cast<unsigned>(byte));
                out << buf;
            } else {
                out.put(ch);
            }
            break;
        }
    }
    out.put('"');
}

} // namespace

int main(int argc, char **argv)
{
    const bool census = argc == 2 && std::string_view(argv[1]) == "--census";
    if (argc != 1 && !census) {
        std::cerr << "usage: fold-inspect [--census]\n";
        return 2;
    }
    std::int64_t values = 0;
    std::int64_t positions = 0;
    std::int64_t variants = 0;
    std::int64_t capHits = 0;
    std::int64_t alternateUnits = 0;
    std::string line;
    while (std::getline(std::cin, line)) {
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        if (census) {
            const auto count = Search::Fold::census(line);
            ++values;
            positions += count.positions;
            variants += count.variants;
            capHits += count.capped ? 1 : 0;
            alternateUnits += static_cast<std::int64_t>(count.alternateUnits);
            std::cout << "{\"alternateUnits\":" << count.alternateUnits
                      << ",\"capped\":" << (count.capped ? "true" : "false")
                      << ",\"positions\":" << count.positions
                      << ",\"product\":\"" << count.product << "\""
                      << ",\"value\":";
            writeJsonString(std::cout, line);
            std::cout << ",\"variants\":" << count.variants << "}\n";
            continue;
        }
        const std::string folded = Search::Fold::foldSegments(line);
        std::cout.write(folded.data(), static_cast<std::streamsize>(folded.size()));
        std::cout.put('\n');
    }
    if (census) {
        std::cerr << "{\"alternateUnits\":" << alternateUnits
                  << ",\"capHits\":" << capHits
                  << ",\"positions\":" << positions
                  << ",\"values\":" << values
                  << ",\"variants\":" << variants << "}\n";
    }
    return std::cin.bad() || !std::cout ? 1 : 0;
}
