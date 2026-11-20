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
