#pragma once

#include <QByteArrayView>
#include <QtEndian>
#include <bit>
#include <optional>

namespace muzaiten::domain::detail {

struct WalChecksum {
    bool bigEndian;
    quint32 first = 0;
    quint32 second = 0;

    void add(QByteArrayView bytes)
    {
        const auto word = [&](qsizetype offset) {
            return bigEndian ? qFromBigEndian<quint32>(bytes.data() + offset)
                             : qFromLittleEndian<quint32>(bytes.data() + offset);
        };
        for (qsizetype offset = 0; offset < bytes.size(); offset += 8) {
            first += word(offset) + second;
            second += word(offset + 4) + first;
        }
    }

    bool matches(const char *bytes) const
    {
        return first == qFromBigEndian<quint32>(bytes) && second == qFromBigEndian<quint32>(bytes + 4);
    }
};

struct SqliteWalHeader {
    static constexpr qsizetype size = 32;
    quint32 pageSize;
    WalChecksum checksum;

    static std::optional<SqliteWalHeader> parse(QByteArrayView bytes)
    {
        if (bytes.size() != size) return std::nullopt;
        const auto magic = qFromBigEndian<quint32>(bytes.data());
        const auto pageSize = qFromBigEndian<quint32>(bytes.data() + 8);
        if ((magic != 0x377f0682 && magic != 0x377f0683)
            || qFromBigEndian<quint32>(bytes.data() + 4) != 3007000
            || pageSize < 512 || pageSize > 65536 || !std::has_single_bit(pageSize))
            return std::nullopt;
        WalChecksum checksum{bool(magic & 1)};
        checksum.add(bytes.first(24));
        if (!checksum.matches(bytes.data() + 24)) return std::nullopt;
        return SqliteWalHeader{pageSize, checksum};
    }
};

}
