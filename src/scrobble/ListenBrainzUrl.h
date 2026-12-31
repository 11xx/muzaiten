#pragma once

#include <string>
#include <string_view>

// Strict, dependency-free normalization of a user-entered base URL for a
// ListenBrainz-compatible server (listenbrainz.org itself, Koito, or any other
// implementation of the same HTTP API).
//
// The user may type the server root (`https://koito.example`) or the API root
// including its `/1` version segment (`https://koito.example/1`); both denote
// the same server, so both normalize to the same canonical API root. A path
// prefix is preserved, because a compatible server is often mounted under one
// (`https://example/music` serves its API at `https://example/music/1`).
//
// Everything that could silently change where a token is sent is rejected
// rather than repaired: a non-HTTP(S) scheme, embedded credentials, a query
// string, or a fragment. Endpoints are then built by appending a single path
// segment to the canonical root, never by string-substituting a template.
namespace ListenBrainzUrl {

struct Normalized {
    bool valid = false;
    std::string error;    // user-facing reason, set only when invalid
    std::string apiRoot;  // canonical `scheme://host[:port][/prefix]/1`, no trailing slash
};

Normalized normalizeBase(std::string_view input);

// True when a canonical API root sends its token over a network in clear text:
// plain http to anything but this computer. Only `localhost`, an address in
// 127.0.0.0/8 written as four decimal parts, and ::1 name this computer. Every
// other spelling counts as a network address.
bool isUnencrypted(std::string_view apiRoot);

std::string submitListensUrl(std::string_view apiRoot);
std::string validateTokenUrl(std::string_view apiRoot);

// The API root of the official ListenBrainz service, in canonical form.
std::string officialApiRoot();

}   // namespace ListenBrainzUrl
