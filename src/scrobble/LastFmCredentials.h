#pragma once

#include <string>

// Embedded default Last.fm application credentials.
//
// These are the last-resort default API key and shared secret, used when the
// user has not provided their own via the settings dialog or the
// LASTFM_API_KEY / LASTFM_SHARED_SECRET environment variables. The values are
// supplied at configure time through environment variables (see
// cmake/LastFmBuildCredentials.cmake, which writes them to the owner-only
// private/LastFmBuildCredentials.h header consumed exclusively by
// muzaiten_lastfm_credentials) so real secrets never enter the source tree or
// CMakeCache.txt; empty defaults leave Last.fm inactive until a key is
// configured.
//
// The literals are XOR-obfuscated at compile time (consteval) in
// LastFmCredentials.cpp so the plaintext never appears in a `strings` dump of
// the binary and is only reconstructed in memory at runtime. IMPORTANT: this is
// obfuscation, not security. A client binary cannot truly hide a shared secret
// from a determined reverse-engineer, since the XOR pad lives in the same
// binary; this only defeats casual scraping. See docs/internals/releasing.md for the
// full threat model.

namespace LastFmCredentials {

[[nodiscard]] bool hasEmbeddedDefaults();
[[nodiscard]] std::string defaultApiKey();
[[nodiscard]] std::string defaultSharedSecret();

} // namespace LastFmCredentials
