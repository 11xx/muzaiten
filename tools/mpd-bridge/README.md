# MPD bridge

An experiment that lets MPD clients control muzaiten. It is a separate
program that speaks the MPD protocol to clients and the [player's own
interface](../../docs/internals/runtime-ipc.md) to a running muzaiten. It needs
Python 3.10 or later and nothing else. The player does not change.

```sh
tools/mpd-bridge/muzaiten-mpd
mpc status
```

## Reaching it from a phone

By default the bridge listens on `127.0.0.1:6600`, where every user of this
computer can reach it. For other computers, name an address and a file that
holds a password:

```sh
tools/mpd-bridge/muzaiten-mpd --listen 192.168.1.20:6600 --password-file ~/.mpd-password
```

The MPD protocol sends the password and everything else without
encryption. Use it only on a network that you trust, or through a VPN or an
SSH tunnel. Anyone with the password can change the queue, start playback
and see the names and folders of your songs. They can't delete songs,
change settings or read other files.

## What works

- Playing, pausing, seeking, volume, repeat, single and shuffle
- Reading and changing the queue
- Browsing by folder or tag, searching and cover art
- Listing playlists and adding them to the queue
- Waiting for changes, so that clients stay up to date without asking

`random` turns on **Shuffle queue**. Songs from extensions appear only in the
queue. Genres, saving playlists, stickers, priorities, crossfade and several
outputs are missing. Clients that need one of them get MPD's usual answer
for an unknown command.
