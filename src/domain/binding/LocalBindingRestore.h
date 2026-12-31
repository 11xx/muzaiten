#pragma once

#include "domain/CoreTypes.h"

namespace muzaiten::domain::binding {

struct RestoredSource {
    std::string file, target, recording, evidence, root, relative, rootDevice, rootInode, digest;
    std::vector<std::string> heads, playHeads;
};

class LocalBindingRestore {
public:
    const std::string &destination() const { return m_destination; }
    const std::string &generation() const { return m_generation; }
    const std::string &origin() const { return m_origin; }
    const std::string &stamp() const { return m_stamp; }
    const std::string &bundleDigest() const { return m_digest; }
    std::span<const RestoredSource> sources() const { return m_sources; }

private:
    friend class muzaiten::domain::CoreStore;
    LocalBindingRestore() = default;
    std::string m_destination, m_generation, m_origin, m_stamp, m_digest;
    std::vector<RestoredSource> m_sources;
};

}
