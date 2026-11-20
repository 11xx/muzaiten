The three short audio files encode three seconds of mono silence as FLAC,
MP3 and Opus. They share the synthetic recording UUID
`00000000-0000-4000-8000-000000000001` in their MusicBrainz track ID tags.
The runner copies them into its private fixtures and verifies the raw tags
through TagLib. The filenames and codec fields distinguish the physical files.

The files can be generated with FFmpeg's `anullsrc=r=8000:cl=mono`,
`-t 3 -map_metadata -1`, and the `flac`, `libmp3lame`, or
`libopus` encoder. Set `MUSICBRAINZ_TRACKID` to the UUID above.
