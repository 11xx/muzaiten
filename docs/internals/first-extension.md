# Write a first extension

An extension is a program that reads and writes lines of JSON. This guide
gets one of your own songs into the queue with Python 3 and no other
packages. The [protocol reference](extension-protocol.md) has everything
an extension can do, and works with any language.

## Start

```sh
tools/extension-kit/extension-dev new example.radio radio
tools/extension-kit/extension-dev run radio
```

`new` writes three files. `example.radio.extension.json` is the manifest,
which says what the extension offers. `helper.py` is the part to edit.
`muzaiten_extension.py` handles the protocol and stays with your helper.

`run` starts the helper as the player would, in empty private directories.
It calls every action, resolves the first songs, and shows whatever the
helper prints or raises. The player itself discards that output, so use
`run` first when something goes wrong.

```text
ok   hello
ok   action stations: 2 songs
ok   resolve groove: https://radio.example/groove.mp3
ok   resolve drone: https://radio.example/drone.mp3
```

## Edit

An action returns songs or a message. Each song has a key of your choice.
When the song is about to play, the resolve handler turns its key into an
address.

```python
@ext.action("stations")
def stations(input):
    return [item("groove", title="Groove Salad", artist="Radio")]


@ext.resolve
def resolve(key, purpose):
    return stream("https://radio.example/groove.mp3", codec="mp3")
```

Keep keys stable, because a saved queue remembers them. An address can be
short-lived. It is HTTPS, HTTP on this computer, or a file inside
`ext.directory("data")`, `"state"` or `"cache"`.

Every action needs an entry in the manifest. `extension-dev check radio`
lists what is wrong there, with the name of each field.

To hear what was played from your extension, add `playback.report` to
`capabilities` and register a handler with `@ext.report`. An event is
acknowledged after the handler returns, and comes again if it raises.

## Try it in the player

Put in an address that plays, and use a separate profile while you develop.

```sh
export MUZAITEN_EXTENSIONS_PATH=$PWD/radio
muzaiten --state-root /tmp/radio-test runtime start
muzaiten --state-root /tmp/radio-test extensions enable example.radio
muzaiten --state-root /tmp/radio-test extensions invoke example.radio stations
muzaiten --state-root /tmp/radio-test jump 0
```

Approval covers the manifest and the program. After an edit to either,
run `extensions update example.radio` with the same profile.

When it works, [publish a release](extension-protocol.md#publishing).
