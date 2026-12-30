# Music-data codec vectors

The synthetic inputs under `fixtures/` come from the music-data project at
commit `97289a2f6435d9b8385aafc75f88a07a6d38d3fc`. Each manifest path is also
its original path in that tree. The music-data vectors are distributed under
the accompanying [Unlicense](fixtures/UNLICENSE). The CBOR examples identify
[RFC 8949 Appendix A](https://www.rfc-editor.org/rfc/rfc8949.html#appendix-A)
as their source. The Jetify TypeID 0.3.0 parsing vectors come from commit
`be8ff0daf5dc1f6d40c62a03cfc89945263a69af` and include their
[source notice](fixtures/third_party/typeid/SOURCE) and
[Apache 2.0 license](fixtures/third_party/typeid/LICENSE).

The fixture set covers TypeID representation, a sample of RFC CBOR, three
carrier labels with their record twins and canonical stream digests, and
failures in the CBOR and framing layers. The tests verify every manifest
digest and exercise the fixture copies directly.

To verify the pin, set `music_data_objects` to a repository containing the
music-data commit, then run from the Muzaiten root:

~~~bash
set -o pipefail
pin=97289a2f6435d9b8385aafc75f88a07a6d38d3fc
while read -r digest path; do
    actual=$(git -C "$music_data_objects" show "$pin:$path" | sha256sum) || exit
    test "$digest" = "${actual%% *}" || exit 1
done < tests/musicdata/fixtures/SHA256SUMS
~~~

## Draft 6 contract inputs

`contract.tar.gz` is a Git archive of the music-data revision in
[`music-data.pin`](../../cmake/music-data.pin). It holds the schema, registry,
core conformance vectors and scenarios, optional Muzaiten profile, migration
examples and their source licenses. The core and application profile have
separate checksums. The pin test verifies the actual member bytes and source
revision offline. The [codec guide](../../docs/internals/music-data-codec.md) lists the
implemented operations.

`test_musicdata_structure` runs the native document checker against the
valid and diagnostic carrier vectors under each profile. It tests framing,
trailer integrity, typed record rejections and prior-draft refusals, and
reports the semantic rejection cases that still pass a structural scan.
Synthetic carriers test exhaustion, resource refusal, opaque payloads and
section-local ordering.

From Muzaiten's root, with `upstream` set to a local music-data checkout,
reproduce the archive using:

```sh
revision=$(sed -n '1s/^music-data //p' cmake/music-data.pin)
git -C "$upstream" archive --format=tar.gz "$revision" UNLICENSE conformance \
    migration/draft3 migration/draft4 migration/draft5 profiles/org.muzaiten registry schema third_party/typeid vectors \
    > tests/musicdata/contract.tar.gz
```
